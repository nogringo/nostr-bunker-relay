#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/resource.h>

#include <docopt.h>

#include "RelayServer.h"


static const char USAGE[] =
R"(
    Usage:
      relay
)";



static void checkConfig() {
    if (cfg().relay__info__pubkey.size()) {
        try {
            if (!cfg().relay__info__pubkey.starts_with("npub1")) {
                auto p = from_hex(cfg().relay__info__pubkey);
                if (p.size() != 32) throw herr("bad size");
            }
        } catch (std::exception &e) {
            LW << "Your relay.info.pubkey is incorrectly formatted. It should be an npub or 64 hex digits.";
        }
    }

    if (cfg().events__rejectEphemeralEventsOlderThanSeconds >= cfg().events__ephemeralEventsLifetimeSeconds) {
        LW << "rejectEphemeralEventsOlderThanSeconds is >= ephemeralEventsLifetimeSeconds, so some events will expire as soon as they are accepted";
    }

    std::string_view bind = cfg().relay__bind;
    bool isLoopback = bind.starts_with("127.") || bind == "::1" || bind == "localhost";

    if (cfg().relay__realIpHeader.size() && !isLoopback) {
        LW << "relay.bind is " << bind << " and relay.realIpHeader is " << cfg().relay__realIpHeader
           << ": a client that reaches this port without going through the reverse proxy can put any IP in this header, and bypass the rate limits."
           << " Make sure that only the proxy can reach this port, or set relay.realIpHeader to an empty string";
    }
}

static void setRLimits() {
    if (!cfg().relay__nofiles) return;
    struct rlimit curr;

    if (getrlimit(RLIMIT_NOFILE, &curr)) throw herr("couldn't call getrlimit: ", strerror(errno));

#if defined(__FreeBSD__) || defined(__APPLE__)
    LI << "getrlimit NOFILES limit current " <<  curr.rlim_cur << " with max of " <<  curr.rlim_max;
    if (cfg().relay__nofiles > curr.rlim_max) {
        LI << "Unable to set NOFILES limit to " << cfg().relay__nofiles << ", exceeds max of " << curr.rlim_max;
        if (curr.rlim_cur < curr.rlim_max) {
            LI << "Setting NOFILES limit to max of " << curr.rlim_max;
            curr.rlim_cur = curr.rlim_max;
        }
    }
    else curr.rlim_cur = cfg().relay__nofiles;
    LI << "setrlimit NOFILES limit to " <<  curr.rlim_cur;
#else
    if (cfg().relay__nofiles > curr.rlim_max) throw herr("Unable to set NOFILES limit to ", cfg().relay__nofiles, ", exceeds max of ", curr.rlim_max);

    curr.rlim_cur = cfg().relay__nofiles;
#endif

    if (setrlimit(RLIMIT_NOFILE, &curr)) throw herr("Failed setting NOFILES limit to ", cfg().relay__nofiles, ": ", strerror(errno));
}


void cmd_relay(const std::vector<std::string> &subArgs) {
    docopt::docopt(USAGE, subArgs, true, "");

    setRLimits();

    RelayServer s;
    s.run();
}

void RelayServer::run() {
    {
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGUSR1);
        int s = pthread_sigmask(SIG_BLOCK, &set, NULL);
        if (s != 0) throw herr("Unable to set sigmask: ", strerror(errno));
    }

    tpWebsocket.init("Websocket", 1, [this](auto &thr){
        runWebsocket(thr);
    });

    tpIngester.init("Ingester", cfg().relay__numThreads__ingester, [this](auto &thr){
        runIngester(thr);
    });

    tpReqMonitor.init("ReqMonitor", cfg().relay__numThreads__reqMonitor, [this](auto &thr){
        runReqMonitor(thr);
    });

    cronThread = std::thread([this]{
        runCron();
    });

    signalHandlerThread = std::thread([this]{
        runSignalHandler();
    });

    // Monitor for config file reloads

    checkConfig();

    auto configFileChangeWatcher = hoytech::file_change_monitor(configFile);

    configFileChangeWatcher.setDebounce(100);

    configFileChangeWatcher.run([&](){
        try {
            loadConfig(configFile);
            checkConfig();
        } catch (std::exception &e) {
            LE << "Error parsing config file, continuing with previous config: " << e.what();
        }
    });


    tpWebsocket.join();
}
