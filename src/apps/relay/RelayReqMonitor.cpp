#include "RelayServer.h"

#include "ActiveMonitors.h"
#include "ReadRestrictor.h"



void RelayServer::runReqMonitor(ThreadPool<MsgReqMonitor>::Thread &thr) {
    auto dbChangeWatcher = hoytech::file_change_monitor(dbDir + "/data.mdb");

    dbChangeWatcher.setDebounce(100);

    dbChangeWatcher.run([&](){
        tpReqMonitor.dispatchToAll([]{ return MsgReqMonitor{MsgReqMonitor::DBChange{}}; });
    });


    Decompressor decomp;
    ActiveMonitors monitors;
    flat_hash_map<uint64_t, Bytes32> connIdToAuthedPubkey;
    uint64_t currEventId = MAX_U64;
    uint64_t currRemoteSigningSeq = 0;

    auto removeRestricted = [&](PackedEventView packed, RecipientList &&recipients){
        if (!ReadRestrictor::restrictedKinds().contains(packed.kind())) return std::move(recipients);

        RecipientList filteredRecipients;
        for (const auto &recipient : recipients) {
            auto it = connIdToAuthedPubkey.find(recipient.connId);
            Bytes32 authedPubkey = it == connIdToAuthedPubkey.end() ? Bytes32() : it->second;
            if (ReadRestrictor::shouldSendToSubscriber(packed, authedPubkey)) {
                filteredRecipients.emplace_back(recipient);
            }
        }
        return filteredRecipients;
    };

    while (1) {
        auto newMsgs = thr.inbox.pop_all();

        auto txn = env.txn_ro();

        uint64_t latestEventId = getMostRecentLevId(txn);
        if (currEventId > latestEventId) currEventId = latestEventId;

        for (auto &newMsg : newMsgs) {
            if (auto msg = std::get_if<MsgReqMonitor::NewSub>(&newMsg.msg)) {
                auto connId = msg->sub.connId;
                auto it = connIdToAuthedPubkey.find(connId);
                Bytes32 connAuthedPubkey = it == connIdToAuthedPubkey.end() ? Bytes32() : it->second;

                env.foreach_Event(txn, [&](auto &ev){
                    PackedEventView packed(ev.buf);
                    if (msg->sub.filterGroup.doesMatch(packed)) {
                        if (ReadRestrictor::shouldSendToSubscriber(packed, connAuthedPubkey)) {
                            sendEvent(connId, msg->sub.subId, getEventJson(txn, decomp, ev.primaryKeyId));
                        }
                    }

                    return true;
                }, false, msg->sub.latestEventId + 1);

                msg->sub.latestEventId = latestEventId;

                for (const auto &ev : remoteSigningStore.getRange(msg->sub.latestRemoteSigningSeq, currRemoteSigningSeq)) {
                    if (msg->sub.filterGroup.doesMatch(ev->packed()) && ReadRestrictor::shouldSendToSubscriber(ev->packed(), connAuthedPubkey)) {
                        sendEvent(connId, msg->sub.subId, ev->jsonStr);
                    }
                }

                msg->sub.latestRemoteSigningSeq = std::max(msg->sub.latestRemoteSigningSeq, currRemoteSigningSeq);

                if (!monitors.addSub(txn, std::move(msg->sub), latestEventId)) {
                    sendNoticeError(connId, std::string("too many concurrent REQs"));
                }
            } else if (auto msg = std::get_if<MsgReqMonitor::SetAuth>(&newMsg.msg)) {
                connIdToAuthedPubkey[msg->connId] = msg->authed;
            } else if (auto msg = std::get_if<MsgReqMonitor::RemoveSub>(&newMsg.msg)) {
                monitors.removeSub(msg->connId, msg->subId);
            } else if (auto msg = std::get_if<MsgReqMonitor::CloseConn>(&newMsg.msg)) {
                connIdToAuthedPubkey.erase(msg->connId);
                monitors.closeConn(msg->connId);
            } else if (std::get_if<MsgReqMonitor::DBChange>(&newMsg.msg)) {
                env.foreach_Event(txn, [&](auto &ev){
                    monitors.process(txn, ev, [&](RecipientList &&recipients, uint64_t levId){
                        auto allowed = removeRestricted(PackedEventView(ev.buf), std::move(recipients));
                        if (allowed.size()) sendEventToBatch(std::move(allowed), std::string(getEventJson(txn, decomp, levId)));
                    });
                    return true;
                }, false, currEventId + 1);

                currEventId = latestEventId;
            } else if (auto msg = std::get_if<MsgReqMonitor::NewRemoteSigningEvent>(&newMsg.msg)) {
                const auto &ev = *msg->ev;
                auto allowed = removeRestricted(ev.packed(), monitors.processRemoteSigningEvent(ev.packed(), ev.seq));
                if (allowed.size()) sendEventToBatch(std::move(allowed), std::string(ev.jsonStr));

                currRemoteSigningSeq = ev.seq;
            }
        }
    }
}
