#include "RelayServer.h"
#include "jsonParseUtils.h"


static std::string getEventIdForReply(const tao::json::value &event) {
    return event.is_object() && event.at("id").is_string() ? event.at("id").get_string() : "?";
}

void RelayServer::runIngester(ThreadPool<MsgIngester>::Thread &thr) {
    IngesterCtx ctx;

    while(1) {
        auto newMsgs = thr.inbox.pop_all();

        for (auto &newMsg : newMsgs) {
            if (auto msg = std::get_if<MsgIngester::ClientMessage>(&newMsg.msg)) {
                auto rejectWithNotice = [&](std::string &&reason){
                    if (rateLimiter.hasTooManyRejections(msg->ipAddr)) {
                        PrometheusMetrics::getInstance().rateLimitedIpTotal.inc();
                        return;
                    }

                    rateLimiter.addRejection(msg->ipAddr, msg->payload.size());
                    sendNoticeError(msg->connId, std::move(reason));
                };

                try {
                    if (msg->payload.starts_with('[')) {
                        auto payload = tao::json::from_string(msg->payload);

                        if (cfg().relay__logging__dumpInAll) LI << "[" << msg->connId << "] dumpInAll: " << msg->payload;

                        auto &arr = jsonGetArray(payload, "message is not an array");
                        if (arr.size() < 2) throw herr("too few array elements");

                        auto &cmd = jsonGetString(arr[0], "first element not a command like REQ");

                        if (cmd == "EVENT" && rateLimiter.hasTooManyRejections(msg->ipAddr)) {
                            PROM_INC_CLIENT_MSG(cmd);
                            PrometheusMetrics::getInstance().rateLimitedIpTotal.inc();
                            sendOKResponse(msg->connId, getEventIdForReply(arr[1]), false, "rate-limited: too many rejected messages from your IP");
                        } else if (cmd == "EVENT") {
                            PROM_INC_CLIENT_MSG(cmd);
                            if (cfg().relay__logging__dumpInEvents) LI << "[" << msg->connId << "] dumpInEvent: " << msg->payload;

                            bool accepted = false;

                            try {
                                accepted = ingesterProcessEvent(ctx, msg->connId, msg->ipAddr, arr[1]);
                            } catch (std::exception &e) {
                                sendOKResponse(msg->connId, getEventIdForReply(arr[1]),
                                               false, std::string("invalid: ") + e.what());
                                if (cfg().relay__logging__invalidEvents) LI << "Rejected invalid event: " << e.what();
                            }

                            if (!accepted) rateLimiter.addRejection(msg->ipAddr, msg->payload.size());
                        } else if (cmd == "REQ") {
                            PROM_INC_CLIENT_MSG(cmd);
                            if (cfg().relay__logging__dumpInReqs) LI << "[" << msg->connId << "] dumpInReq: " << msg->payload;

                            std::string subIdStr;

                            try {
                                if (!rateLimiter.allowRequest(msg->ipAddr, msg->payload.size())) {
                                    PrometheusMetrics::getInstance().rateLimitedIpTotal.inc();
                                    if (arr[1].is_string()) sendClosedRateLimited(msg->connId, arr[1].get_string(), "rate-limited: too many messages from your IP");
                                    continue;
                                }

                                ingesterProcessReq(ctx, msg->connId, msg->ipAddr, arr, subIdStr);
                            } catch (std::exception &e) {
                                if (subIdStr.size()) sendClosedError(msg->connId, subIdStr, std::string("bad req: ") + e.what());
                                else sendNoticeError(msg->connId, std::string("bad req: ") + e.what());
                            }
                        } else if (cmd == "CLOSE") {
                            PROM_INC_CLIENT_MSG(cmd);
                            if (cfg().relay__logging__dumpInReqs) LI << "[" << msg->connId << "] dumpInReq: " << msg->payload;

                            try {
                                ingesterProcessClose(msg->connId, arr);
                            } catch (std::exception &e) {
                                rejectWithNotice(std::string("bad close: ") + e.what());
                            }
                        } else {
                            throw herr("unknown cmd");
                        }
                    } else if (msg->payload == "\n") {
                        // Do nothing.
                        // This is for when someone is just sending newlines on websocat for debugging purposes.
                    } else {
                        throw herr("unparseable message");
                    }
                } catch (std::exception &e) {
                    rejectWithNotice(std::string("bad msg: ") + e.what());
                }
            } else if (auto msg = std::get_if<MsgIngester::CloseConn>(&newMsg.msg)) {
                auto connId = msg->connId;
                tpReqMonitor.dispatch(connId, MsgReqMonitor{MsgReqMonitor::CloseConn{connId}});
            }
        }
    }
}

// Returns false if the event was rejected
bool RelayServer::ingesterProcessEvent(IngesterCtx &ctx, uint64_t connId, const std::string &ipAddr, const tao::json::value &origJson) {
    std::string packedStr = nostrJsonToPackedEvent(origJson);
    PackedEventView packed(packedStr);
    auto idHex = to_hex(packed.id());

    // Before verifying the signature, so that other kinds cost as little as possible
    if (packed.kind() != NIP46_KIND) {
        sendOKResponse(connId, idHex, false, "blocked: event kind not accepted by this relay");
        return false;
    }

    if (isProtectedEvent(packed)) {
        sendOKResponse(connId, idHex, false, "blocked: event marked as protected");
        return false;
    }

    verifyEventTimestamp(packed);
    verifyNostrEvent(ctx.secpCtx, packed, origJson);
    std::string jsonStr = normalizeEventJson(origJson);
    auto recipient = getRemoteSigningRecipient(packed);

    if (remoteSigningStore.contains(packed.id())) {
        LI << "[" << connId << "] Duplicate event, skipping: " << idHex;
        PrometheusMetrics::getInstance().dupEventsTotal.inc();
        sendOKResponse(connId, idHex, true, "duplicate: have this event");
        return false;
    }

    auto verdict = rateLimiter.allowRemoteSigningEvent(ipAddr, packed.pubkey(), recipient, jsonStr.size());

    if (verdict == RateLimiter::Verdict::IpLimited) {
        PrometheusMetrics::getInstance().rateLimitedIpTotal.inc();
        sendOKResponse(connId, idHex, false, "rate-limited: too many messages from your IP");
        return false;
    } else if (verdict == RateLimiter::Verdict::RecipientLimited) {
        PrometheusMetrics::getInstance().rateLimitedRecipientTotal.inc();
        sendOKResponse(connId, idHex, false, "rate-limited: recipient is getting too many messages from unknown keys");
        return false;
    }

    auto ev = remoteSigningStore.add(std::move(packedStr), std::move(jsonStr), [&](const RemoteSigningStore::EventPtr &added){
        tpReqMonitor.dispatchToAll([&]{ return MsgReqMonitor{MsgReqMonitor::NewEvent{added}}; });
    });

    if (!ev) {
        PrometheusMetrics::getInstance().dupEventsTotal.inc();
        sendOKResponse(connId, idHex, true, "duplicate: have this event");
        return false;
    }

    PrometheusMetrics::getInstance().writtenEventsTotal.inc();
    sendOKResponse(connId, idHex, true, "");
    return true;
}

void RelayServer::ingesterProcessReq(IngesterCtx &ctx, uint64_t connId, const std::string &ipAddr, const tao::json::value &arr, std::string &outSubIdStr) {
    if (arr.get_array().size() < 2 + 1) throw herr("arr too small");
    outSubIdStr = jsonGetString(arr[1], "subscription id was not a string");
    if (arr.get_array().size() > 2 + cfg().relay__maxReqFilterSize) throw herr("arr too big");

    Subscription sub(connId, outSubIdStr, NostrFilterGroup::fromReq(arr));

    try {
        ctx.filterValidator.validate(sub.filterGroup);
    } catch (std::exception &e) {
        throw herr("filter validation failed: ", e.what());
    }

    auto stored = remoteSigningStore.query(sub.filterGroup);
    sub.latestSeq = stored.latestSeq;

    uint64_t storedBytes = 0;
    for (const auto &ev : stored.events) storedBytes += ev->jsonStr.size();

    if (!rateLimiter.allowStoredEvents(ipAddr, stored.events.size(), storedBytes)) {
        PrometheusMetrics::getInstance().rateLimitedIpTotal.inc();
        sendClosedRateLimited(connId, outSubIdStr, "rate-limited: too many stored events sent to your IP, try again later");
        return;
    }

    for (const auto &ev : stored.events) sendEvent(connId, sub.subId, ev->jsonStr);

    PROM_INC_RELAY_MSG("EOSE");
    sendToConn(connId, tao::json::to_string(tao::json::value::array({ "EOSE", sub.subId.str() })));

    tpReqMonitor.dispatch(connId, MsgReqMonitor{MsgReqMonitor::NewSub{std::move(sub)}});
}

void RelayServer::ingesterProcessClose(uint64_t connId, const tao::json::value &arr) {
    if (arr.get_array().size() != 2) throw herr("arr too small/big");

    tpReqMonitor.dispatch(connId, MsgReqMonitor{MsgReqMonitor::RemoveSub{connId, SubId(jsonGetString(arr[1], "CLOSE subscription id was not a string"))}});
}
