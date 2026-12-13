#include <hoytech/timer.h>

#include "RelayServer.h"


void RelayServer::runCron() {
    hoytech::timer cron;

    cron.setupCb = []{ setThreadName("cron"); };

    cron.repeat(9 * 1'000'000UL, [&]{
        remoteSigningStore.removeExpired();
    });

    cron.run();

    while (1) std::this_thread::sleep_for(std::chrono::seconds(1'000'000));
}
