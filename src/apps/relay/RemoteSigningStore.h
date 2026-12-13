#pragma once

#include <algorithm>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <hoytech/time.h>

#include "golpe.h"

#include "Bytes32.h"
#include "PackedEvent.h"
#include "PrometheusMetrics.h"
#include "filters.h"


inline Bytes32 getRemoteSigningRecipient(PackedEventView packed) {
    Bytes32 recipient;
    size_t numRecipients = 0;

    packed.foreachTag([&](char tagName, std::string_view tagVal){
        if (tagName == 'p') {
            recipient = Bytes32(tagVal);
            numRecipients++;
        }
        return true;
    });

    if (numRecipients != 1) throw herr("NIP-46 events must have exactly one p tag");
    return recipient;
}


// Keeps NIP-46 events in memory, so that a recipient that is briefly offline can still get them.
//
// Each event gets an increasing seq. Subscriptions remember the last seq they have seen, so that
// nothing is lost or sent twice in between the initial query (Ingester) and live delivery (ReqMonitor).

struct RemoteSigningStore : NonCopyable {
    struct Event {
        std::string packedStr;
        std::string jsonStr;
        Bytes32 recipient;
        uint64_t expiresAt;
        uint64_t seq;

        PackedEventView packed() const {
            return PackedEventView(packedStr);
        }

        size_t memoryUsed() const {
            constexpr size_t indexOverhead = 400;
            return packedStr.size() + jsonStr.size() + indexOverhead;
        }
    };

    using EventPtr = std::shared_ptr<const Event>;

    struct QueryResult {
        std::vector<EventPtr> events; // newest first
        uint64_t latestSeq;
    };

  private:
    static constexpr size_t MAX_SCANNED_PER_QUERY = 10'000;
    static constexpr size_t SEEN_ID_MEMORY = 150;

    struct SeenId {
        Bytes32 id;
        uint64_t forgetAt;
    };

    // Trees instead of hash tables because keys are chosen by untrusted clients (hash flooding)

    std::mutex mutex;
    btree_map<uint64_t, EventPtr> events; // seq -> event
    btree_map<std::pair<Bytes32, uint64_t>, EventPtr> byRecipient; // (recipient, seq) -> event
    btree_set<std::pair<uint64_t, uint64_t>> byExpiration; // (expiresAt, seq)

    // Ids outlive their events, so that a replay is caught for as long as verifyEventTimestamp accepts it
    btree_map<Bytes32, uint64_t> idToSeq;
    btree_map<uint64_t, SeenId> seenIds; // seq -> id
    btree_set<std::pair<uint64_t, uint64_t>> seenIdsByExpiration; // (forgetAt, seq)

    uint64_t latestSeq = 0;
    size_t numBytes = 0;

    void remove(EventPtr ev) {
        events.erase(ev->seq);
        byRecipient.erase({ ev->recipient, ev->seq });
        byExpiration.erase({ ev->expiresAt, ev->seq });
        numBytes -= ev->memoryUsed();
    }

    void forget(uint64_t seq) {
        if (auto it = events.find(seq); it != events.end()) remove(it->second);

        const auto &seen = seenIds.at(seq);
        idToSeq.erase(seen.id);
        seenIdsByExpiration.erase({ seen.forgetAt, seq });
        seenIds.erase(seq);
        numBytes -= SEEN_ID_MEMORY;
    }

    static bool isNewer(const EventPtr &a, const EventPtr &b) {
        return std::pair(a->packed().created_at(), a->seq) > std::pair(b->packed().created_at(), b->seq);
    }

  public:
    bool contains(std::string_view id) {
        std::lock_guard<std::mutex> lock(mutex);
        return idToSeq.contains(Bytes32(id));
    }

    // Returns nullptr if the event is a duplicate. onAdded runs under the lock, so that it sees events in seq order.
    EventPtr add(std::string packedStr, std::string jsonStr, const std::function<void(const EventPtr &)> &onAdded) {
        PackedEventView packed(packedStr);
        Bytes32 id(packed.id());
        auto recipient = getRemoteSigningRecipient(packed);
        // Not from created_at alone, otherwise events dated in the future would be kept longer
        uint64_t expiresAt = std::min(packed.created_at(), hoytech::curr_time_s()) + cfg().events__ephemeralEventsLifetimeSeconds;
        uint64_t forgetIdAt = std::max(expiresAt, packed.created_at() + cfg().events__rejectEphemeralEventsOlderThanSeconds + 1);

        std::lock_guard<std::mutex> lock(mutex);

        if (!idToSeq.try_emplace(id, latestSeq + 1).second) return nullptr;

        uint64_t seq = ++latestSeq;
        auto ev = std::make_shared<const Event>(Event{ std::move(packedStr), std::move(jsonStr), recipient, expiresAt, seq });

        events.try_emplace(seq, ev);
        byRecipient.try_emplace({ recipient, seq }, ev);
        byExpiration.emplace(expiresAt, seq);
        seenIds.try_emplace(seq, SeenId{ id, forgetIdAt });
        seenIdsByExpiration.emplace(forgetIdAt, seq);
        numBytes += ev->memoryUsed() + SEEN_ID_MEMORY;

        onAdded(ev);

        while (numBytes > cfg().relay__remoteSigning__maxMemoryBytes && seenIds.size()) forget(seenIds.begin()->first);

        PrometheusMetrics::getInstance().remoteSigningStoredBytes.set(numBytes);
        return ev;
    }

    void removeExpired() {
        std::lock_guard<std::mutex> lock(mutex);

        uint64_t now = hoytech::curr_time_s();
        while (byExpiration.size() && byExpiration.begin()->first <= now) remove(events.at(byExpiration.begin()->second));
        while (seenIdsByExpiration.size() && seenIdsByExpiration.begin()->first <= now) forget(seenIdsByExpiration.begin()->second);

        PrometheusMetrics::getInstance().remoteSigningStoredBytes.set(numBytes);
    }

    // Only filters with a #p get stored events. Others would need a full scan, and have no use in NIP-46.
    QueryResult query(const NostrFilterGroup &filterGroup) {
        std::lock_guard<std::mutex> lock(mutex);

        uint64_t now = hoytech::curr_time_s();
        size_t scansLeft = MAX_SCANNED_PER_QUERY;
        std::vector<EventPtr> output;

        for (const auto &f : filterGroup.filters) {
            auto pTags = f.tags.find('p');
            if (pTags == f.tags.end()) continue;

            std::vector<EventPtr> found;

            for (size_t i = 0; i < pTags->second.size(); i++) {
                Bytes32 recipient(pTags->second.at(i));
                uint64_t numFound = 0;

                auto it = byRecipient.lower_bound({ recipient, MAX_U64 });

                while (it != byRecipient.begin() && numFound < f.limit && scansLeft > 0) {
                    --it;
                    if (!(it->first.first == recipient)) break;
                    scansLeft--;

                    if (it->second->expiresAt > now && f.doesMatch(it->second->packed())) {
                        found.push_back(it->second);
                        numFound++;
                    }
                }
            }

            std::sort(found.begin(), found.end(), isNewer);
            if (found.size() > f.limit) found.resize(f.limit);
            output.insert(output.end(), found.begin(), found.end());
        }

        std::sort(output.begin(), output.end(), isNewer);
        output.erase(std::unique(output.begin(), output.end()), output.end());

        return { std::move(output), latestSeq };
    }

    std::vector<EventPtr> getRange(uint64_t afterSeq, uint64_t lastSeq) {
        std::lock_guard<std::mutex> lock(mutex);

        std::vector<EventPtr> output;
        for (auto it = events.upper_bound(afterSeq); it != events.end() && it->first <= lastSeq; ++it) output.push_back(it->second);
        return output;
    }
};
