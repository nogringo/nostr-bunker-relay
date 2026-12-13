#pragma once

#include <iostream>
#include <memory>
#include <algorithm>

#include <hoytech/time.h>
#include <hoytech/hex.h>
#include <hoytech/file_change_monitor.h>
#include <uWebSockets/src/uWS.h>
#include <tao/json.hpp>

#include "golpe.h"

#include "Subscription.h"
#include "ThreadPool.h"
#include "events.h"
#include "filters.h"
#include "jsonParseUtils.h"
#include "PrometheusMetrics.h"
#include "RateLimiter.h"
#include "RemoteSigningStore.h"




struct MsgWebsocket : NonCopyable {
    struct Send {
        uint64_t connId;
        std::string payload;
    };

    struct SendEventToBatch {
        RecipientList list;
        std::string evJson;
    };

    struct GracefulShutdown {
    };

    using Var = std::variant<Send, SendEventToBatch, GracefulShutdown>;
    Var msg;
    MsgWebsocket(Var &&msg_) : msg(std::move(msg_)) {}
};

struct MsgIngester : NonCopyable {
    struct ClientMessage {
        uint64_t connId;
        std::string ipAddr;
        std::string payload;
    };

    struct CloseConn {
        uint64_t connId;
    };

    using Var = std::variant<ClientMessage, CloseConn>;
    Var msg;
    MsgIngester(Var &&msg_) : msg(std::move(msg_)) {}
};

struct MsgReqMonitor : NonCopyable {
    struct NewSub {
        Subscription sub;
    };

    struct RemoveSub {
        uint64_t connId;
        SubId subId;
    };

    struct CloseConn {
        uint64_t connId;
    };

    struct NewEvent {
        RemoteSigningStore::EventPtr ev;
    };

    using Var = std::variant<NewSub, RemoveSub, CloseConn, NewEvent>;
    Var msg;
    MsgReqMonitor(Var &&msg_) : msg(std::move(msg_)) {}
};

struct IngesterCtx {
    secp256k1_context *secpCtx = secp256k1_context_create(SECP256K1_CONTEXT_VERIFY);
    FilterValidator filterValidator;
};

struct RelayServer {
    uS::Async *hubTrigger = nullptr;
    RateLimiter rateLimiter;
    RemoteSigningStore remoteSigningStore;

    // Thread Pools

    ThreadPool<MsgWebsocket> tpWebsocket;
    ThreadPool<MsgIngester> tpIngester;
    ThreadPool<MsgReqMonitor> tpReqMonitor;
    std::thread cronThread;
    std::thread signalHandlerThread;

    void run();

    void runWebsocket(ThreadPool<MsgWebsocket>::Thread &thr);

    void runIngester(ThreadPool<MsgIngester>::Thread &thr);
    bool ingesterProcessEvent(IngesterCtx &ctx, uint64_t connId, const std::string &ipAddr, const tao::json::value &origJson);
    void ingesterProcessReq(IngesterCtx &ctx, uint64_t connId, const std::string &ipAddr, const tao::json::value &arr, std::string &outSubIdStr);
    void ingesterProcessClose(uint64_t connId, const tao::json::value &arr);

    void runReqMonitor(ThreadPool<MsgReqMonitor>::Thread &thr);

    void runCron();

    void runSignalHandler();

    // Utils (can be called by any thread)

    void sendToConn(uint64_t connId, std::string &&payload) {
        tpWebsocket.dispatch(0, MsgWebsocket{MsgWebsocket::Send{connId, std::move(payload)}});
        hubTrigger->send();
    }

    void sendEvent(uint64_t connId, const SubId &subId, std::string_view evJson) {
        PROM_INC_RELAY_MSG("EVENT");
        auto subIdSv = subId.sv();

        std::string reply;
        reply.reserve(13 + subIdSv.size() + evJson.size());

        reply += "[\"EVENT\",\"";
        reply += subIdSv;
        reply += "\",";
        reply += evJson;
        reply += "]";

        sendToConn(connId, std::move(reply));
    }

    void sendEventToBatch(RecipientList &&list, std::string &&evJson) {
        tpWebsocket.dispatch(0, MsgWebsocket{MsgWebsocket::SendEventToBatch{std::move(list), std::move(evJson)}});
        hubTrigger->send();
    }

    void sendNoticeError(uint64_t connId, std::string &&payload) {
        PROM_INC_RELAY_MSG("NOTICE");
        LI << "sending error to [" << connId << "]: " << payload;
        auto reply = tao::json::value::array({ "NOTICE", std::string("ERROR: ") + payload });
        sendToConn(connId, tao::json::to_string(reply));
    }

    void sendClosedError(uint64_t connId, const std::string &subId, std::string &&payload) {
        PROM_INC_RELAY_MSG("CLOSED");
        LI << "sending closed to [" << connId << "]: " << payload;
        auto reply = tao::json::value::array({ "CLOSED", subId, payload });
        sendToConn(connId, tao::json::to_string(reply));
        removeSub(connId, subId);
    }

    // Not logged, otherwise a client over its limit could fill the disk
    void sendClosedRateLimited(uint64_t connId, const std::string &subId, const std::string &reason) {
        PROM_INC_RELAY_MSG("CLOSED");
        sendToConn(connId, tao::json::to_string(tao::json::value::array({ "CLOSED", subId, reason })));
        removeSub(connId, subId);
    }

    // After a CLOSED, the client considers the subscription closed, even if an earlier REQ opened it
    void removeSub(uint64_t connId, const std::string &subId) {
        try {
            tpReqMonitor.dispatch(connId, MsgReqMonitor{MsgReqMonitor::RemoveSub{connId, SubId(subId)}});
        } catch (std::exception &) {
            // An invalid id can't have been subscribed
        }
    }

    void sendOKResponse(uint64_t connId, std::string_view eventIdHex, bool written, std::string_view message) {
        PROM_INC_RELAY_MSG("OK");
        auto reply = tao::json::value::array({ "OK", eventIdHex, written, message });
        sendToConn(connId, tao::json::to_string(reply));
    }
};
