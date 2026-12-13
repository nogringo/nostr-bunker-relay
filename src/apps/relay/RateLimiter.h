#pragma once

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "golpe.h"

#include "Bytes32.h"


// Limits are counted in units of 4 KiB, so that large messages cost more.
//
// Each message paid for by the sender's IP budget also prepays the response. This is what lets a
// hosted signer answer thousands of users from one IP.
//
// Recipients have a budget too, but only for strangers: keys they haven't written to recently.
// Otherwise, anyone could cut a signer off from its existing clients by using up its budget.
//
// Strangers that get an answer are refunded. After a restart all clients are strangers again, and this
// lets a hosted signer get them back as fast as it can answer.

struct RateLimiter : NonCopyable {
    enum class Verdict { Allowed, IpLimited, RecipientLimited };

    static constexpr size_t MAX_CONVERSATIONS_PER_GENERATION = 500'000;

  private:
    static constexpr uint64_t SWEEP_INTERVAL_US = 60'000'000;

    // Trees instead of hash tables because keys are chosen by untrusted clients (hash flooding)

    struct Buckets {
        btree_map<std::string, uint64_t> fullAt; // key -> time when the bucket will be full again

        bool consume(const std::string &key, uint64_t cost, uint64_t perMinute, uint64_t burst, uint64_t now) {
            if (perMinute == 0) return true;

            uint64_t unitTime = 60'000'000 / perMinute;
            auto &t = fullAt[key];
            uint64_t next = std::max(t, now) + cost * unitTime;
            if (next - now > burst * unitTime) return false;

            t = next;
            return true;
        }

        bool isEmpty(const std::string &key, uint64_t perMinute, uint64_t burst, uint64_t now) const {
            if (perMinute == 0) return false;

            auto it = fullAt.find(key);
            uint64_t unitTime = 60'000'000 / perMinute;
            return it != fullAt.end() && it->second + unitTime > now + burst * unitTime;
        }

        // Can go below empty, so that a large message can't avoid being counted
        void charge(const std::string &key, uint64_t cost, uint64_t perMinute, uint64_t now) {
            if (perMinute == 0) return;

            auto &t = fullAt[key];
            t = std::max(t, now) + cost * (60'000'000 / perMinute);
        }

        void refund(const std::string &key, uint64_t cost, uint64_t perMinute) {
            if (perMinute == 0 || cost == 0) return;

            auto it = fullAt.find(key);
            if (it != fullAt.end()) it->second -= std::min(it->second, cost * (60'000'000 / perMinute));
        }

        void removeFull(uint64_t now) {
            for (auto it = fullAt.begin(); it != fullAt.end(); ) {
                if (it->second <= now) it = fullAt.erase(it);
                else ++it;
            }
        }
    };

    struct Conversation {
        uint64_t prepaid = 0;
        uint64_t unanswered = 0; // what "to" has used of the strangers budget of "from"
    };

    // Keyed by (from, to). Exists if "to" has recently written to "from".
    // Two generations approximate an LRU with bounded memory.

    struct Conversations {
        using Key = std::pair<Bytes32, Bytes32>;
        btree_map<Key, Conversation> recent, older;

        Conversation *find(const Key &key) {
            if (auto it = recent.find(key); it != recent.end()) return &it->second;

            auto it = older.find(key);
            if (it == older.end()) return nullptr;

            auto conversation = it->second;
            older.erase(it);
            return &insert(key, conversation);
        }

        Conversation &insert(const Key &key, const Conversation &conversation) {
            if (recent.size() >= MAX_CONVERSATIONS_PER_GENERATION) {
                older.clear();
                std::swap(recent, older);
            }

            return recent[key] = conversation;
        }
    };

    std::mutex mutex;
    Buckets ips, rejections, recipients, strangerIps, storedEventDownloads;
    Conversations conversations;
    uint64_t lastSweep = 0;

    static uint64_t getCost(size_t numBytes) {
        return 1 + numBytes / 4096;
    }

    uint64_t sweepAndGetTime() {
        uint64_t now = getTimeUs();

        if (now - lastSweep > SWEEP_INTERVAL_US) {
            for (auto *buckets : { &ips, &rejections, &recipients, &strangerIps, &storedEventDownloads }) buckets->removeFull(now);
            lastSweep = now;
        }

        return now;
    }

    bool consumeIp(std::string_view ip, uint64_t cost, uint64_t now) {
        return ips.consume(getIpKey(ip), cost, cfg().relay__rateLimit__ipPerMinute, cfg().relay__rateLimit__ipBurst, now);
    }

    // Half of the budget is only for IPs that send little to this recipient. Otherwise, a single IP
    // could use it all up and prevent a signer from getting new clients.
    bool consumeStranger(std::string_view ip, const Bytes32 &to, uint64_t cost, uint64_t now) {
        uint64_t perMinute = cfg().relay__rateLimit__strangersPerMinute;
        uint64_t burst = cfg().relay__rateLimit__strangersBurst;
        if (perMinute == 0) return true;

        std::string key = to.str() + getIpKey(ip).substr(0, 6); // a /48 for IPv6, since those are easy to get
        bool sendsLittle = strangerIps.consume(key, cost, std::max<uint64_t>(perMinute / 60, 1), std::max<uint64_t>(burst / 50, 1), now);

        return recipients.consume(to.str(), cost, perMinute, sendsLittle ? burst : burst / 2, now);
    }

  public:
    uint64_t (*getTimeUs)() = []{
        return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };

    static std::string getIpKey(std::string_view ip) {
        static constexpr std::string_view v4MappedPrefix("\0\0\0\0\0\0\0\0\0\0\xff\xff", 12);

        if (ip.size() != 16) return std::string(ip);
        if (ip.starts_with(v4MappedPrefix)) return std::string(ip.substr(12));
        return std::string(ip.substr(0, 8)); // a single IPv6 user usually controls a whole /64
    }

    bool allowRequest(std::string_view ip, size_t numBytes) {
        std::lock_guard<std::mutex> lock(mutex);
        return consumeIp(ip, getCost(numBytes), sweepAndGetTime());
    }

    // Rejecting a message costs CPU and log space too. This has its own budget because it must be checked
    // before verifying signatures, when it's not known yet if an event is a prepaid response.
    bool hasTooManyRejections(std::string_view ip) {
        std::lock_guard<std::mutex> lock(mutex);
        return rejections.isEmpty(getIpKey(ip), cfg().relay__rateLimit__ipPerMinute, cfg().relay__rateLimit__ipBurst, sweepAndGetTime());
    }

    void addRejection(std::string_view ip, size_t numBytes) {
        std::lock_guard<std::mutex> lock(mutex);
        rejections.charge(getIpKey(ip), getCost(numBytes), cfg().relay__rateLimit__ipPerMinute, sweepAndGetTime());
    }

    // Without this, a tiny REQ could trigger megabytes of stored events, over and over. This has its own
    // budget so that a signer with lots of pending requests can still open all its subscriptions.
    //
    // All or nothing, so that a client knows when it didn't get every stored event, and can try again later.
    bool allowStoredEvents(std::string_view ip, uint64_t numEvents, uint64_t numBytes) {
        if (numEvents == 0) return true;

        std::lock_guard<std::mutex> lock(mutex);

        // Capped, otherwise a backlog larger than the burst could never be fetched
        uint64_t cost = std::min(numEvents + numBytes / 4096, cfg().relay__rateLimit__ipBurst);

        return storedEventDownloads.consume(getIpKey(ip), cost, cfg().relay__rateLimit__ipPerMinute, cfg().relay__rateLimit__ipBurst, sweepAndGetTime());
    }

    // The event's signature must have been verified, otherwise anyone could spend a signer's prepaid units
    Verdict allowRemoteSigningEvent(std::string_view ip, const Bytes32 &from, const Bytes32 &to, size_t numBytes) {
        if (cfg().relay__rateLimit__ipPerMinute == 0 && cfg().relay__rateLimit__strangersPerMinute == 0) return Verdict::Allowed;

        std::lock_guard<std::mutex> lock(mutex);

        uint64_t now = sweepAndGetTime();
        uint64_t cost = getCost(numBytes);
        Conversation added;

        auto *conversation = conversations.find({ from, to });

        if (conversation) {
            recipients.refund(from.str(), conversation->unanswered, cfg().relay__rateLimit__strangersPerMinute);
            conversation->unanswered = 0;
        }

        if (conversation && conversation->prepaid >= cost) {
            conversation->prepaid -= cost;
        } else {
            if (!consumeIp(ip, cost, now)) return Verdict::IpLimited;

            if (!conversation) {
                if (!consumeStranger(ip, to, cost, now)) return Verdict::RecipientLimited;
                added.unanswered = cost;
            }

            // Doubled because responses can be larger than requests, or come in two parts (auth_url)
            added.prepaid = 2 * cost;
        }

        if (auto *reverse = conversations.find({ to, from })) {
            reverse->prepaid += added.prepaid;
            reverse->unanswered += added.unanswered;
        } else {
            conversations.insert({ to, from }, added);
        }

        return Verdict::Allowed;
    }
};
