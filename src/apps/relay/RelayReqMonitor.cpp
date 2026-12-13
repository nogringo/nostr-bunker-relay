#include "RelayServer.h"

#include "ActiveMonitors.h"



void RelayServer::runReqMonitor(ThreadPool<MsgReqMonitor>::Thread &thr) {
    ActiveMonitors monitors;
    uint64_t currSeq = 0; // last event this thread has processed

    while (1) {
        auto newMsgs = thr.inbox.pop_all();

        for (auto &newMsg : newMsgs) {
            if (auto msg = std::get_if<MsgReqMonitor::NewSub>(&newMsg.msg)) {
                auto &sub = msg->sub;
                auto connId = sub.connId;

                // Events added after the initial query, that this thread processed before the subscription arrived
                for (const auto &ev : remoteSigningStore.getRange(sub.latestSeq, currSeq)) {
                    if (sub.filterGroup.doesMatch(ev->packed())) sendEvent(connId, sub.subId, ev->jsonStr);
                }

                sub.latestSeq = std::max(sub.latestSeq, currSeq);

                if (!monitors.addSub(std::move(sub))) {
                    sendNoticeError(connId, std::string("too many concurrent REQs"));
                }
            } else if (auto msg = std::get_if<MsgReqMonitor::RemoveSub>(&newMsg.msg)) {
                monitors.removeSub(msg->connId, msg->subId);
            } else if (auto msg = std::get_if<MsgReqMonitor::CloseConn>(&newMsg.msg)) {
                monitors.closeConn(msg->connId);
            } else if (auto msg = std::get_if<MsgReqMonitor::NewEvent>(&newMsg.msg)) {
                const auto &ev = *msg->ev;
                auto recipients = monitors.process(ev.packed(), ev.seq);
                if (recipients.size()) sendEventToBatch(std::move(recipients), std::string(ev.jsonStr));

                currSeq = ev.seq;
            }
        }
    }
}
