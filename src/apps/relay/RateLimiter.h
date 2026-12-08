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

struct RateLimiter : NonCopyable {
    enum class Verdict { Allowed, IpLimited, RecipientLimited };

  private:
    static constexpr size_t MAX_CONVERSATIONS_PER_GENERATION = 500'000;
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

        void removeFull(uint64_t now) {
            for (auto it = fullAt.begin(); it != fullAt.end(); ) {
                if (it->second <= now) it = fullAt.erase(it);
                else ++it;
            }
        }
    };

    // (from, to) -> prepaid units. Exists if "to" has recently written to "from".
    // Two generations approximate an LRU with bounded memory.

    struct Conversations {
        using Key = std::pair<Bytes32, Bytes32>;
        btree_map<Key, uint64_t> recent, older;

        uint64_t *find(const Key &key) {
            if (auto it = recent.find(key); it != recent.end()) return &it->second;

            auto it = older.find(key);
            if (it == older.end()) return nullptr;

            uint64_t prepaid = it->second;
            older.erase(it);
            return &insert(key, prepaid);
        }

        uint64_t &insert(const Key &key, uint64_t prepaid) {
            if (recent.size() >= MAX_CONVERSATIONS_PER_GENERATION) {
                older.clear();
                std::swap(recent, older);
            }

            return recent[key] = prepaid;
        }
    };

    std::mutex mutex;
    Buckets ips, recipients, storedEventDownloads;
    Conversations conversations;
    uint64_t lastSweep = 0;

    static uint64_t getCost(size_t numBytes) {
        return 1 + numBytes / 4096;
    }

    uint64_t sweepAndGetTime() {
        uint64_t now = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();

        if (now - lastSweep > SWEEP_INTERVAL_US) {
            ips.removeFull(now);
            recipients.removeFull(now);
            storedEventDownloads.removeFull(now);
            lastSweep = now;
        }

        return now;
    }

    bool consumeIp(std::string_view ip, uint64_t cost, uint64_t now) {
        return ips.consume(getIpKey(ip), cost, cfg().relay__rateLimit__ipPerMinute, cfg().relay__rateLimit__ipBurst, now);
    }

  public:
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

    // Without this, a tiny REQ could trigger megabytes of stored events, over and over. This has its own
    // budget so that a signer with lots of pending requests can still open all its subscriptions.
    bool allowStoredEvent(std::string_view ip, size_t numBytes) {
        std::lock_guard<std::mutex> lock(mutex);
        return storedEventDownloads.consume(getIpKey(ip), getCost(numBytes), cfg().relay__rateLimit__ipPerMinute, cfg().relay__rateLimit__ipBurst, sweepAndGetTime());
    }

    // The event's signature must have been verified, otherwise anyone could spend a signer's prepaid units
    Verdict allowRemoteSigningEvent(std::string_view ip, const Bytes32 &from, const Bytes32 &to, size_t numBytes) {
        if (cfg().relay__rateLimit__ipPerMinute == 0 && cfg().relay__rateLimit__strangersPerMinute == 0) return Verdict::Allowed;

        std::lock_guard<std::mutex> lock(mutex);

        uint64_t now = sweepAndGetTime();
        uint64_t cost = getCost(numBytes);
        uint64_t prepaidForResponse = 0;

        auto *prepaid = conversations.find({ from, to });

        if (prepaid && *prepaid >= cost) {
            *prepaid -= cost;
        } else {
            if (!consumeIp(ip, cost, now)) return Verdict::IpLimited;

            if (!prepaid && !recipients.consume(to.str(), cost, cfg().relay__rateLimit__strangersPerMinute, cfg().relay__rateLimit__strangersBurst, now)) {
                return Verdict::RecipientLimited;
            }

            // Doubled because responses can be larger than requests, or come in two parts (auth_url)
            prepaidForResponse = 2 * cost;
        }

        if (auto *reverse = conversations.find({ to, from })) *reverse += prepaidForResponse;
        else conversations.insert({ to, from }, prepaidForResponse);

        return Verdict::Allowed;
    }
};
