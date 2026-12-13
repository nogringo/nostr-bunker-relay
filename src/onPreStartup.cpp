#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <iostream>

#include "golpe.h"

#include "app_git_version.h"



void onPreStartup(int argc, char **argv) {
    if (getuid() == 0) {
        if (isatty(fileno(stderr))) {
            std::cerr << "\x1b[1;35mWARNING: Running as root is not recommended\x1b[0m" << std::endl;
        } else {
            std::cerr << "WARNING: Running as root is not recommended" << std::endl;
        }
    }

    if (argc > 1) return;

    std::cout << "nostr-bunker-relay is a nostr relay dedicated to NIP-46 remote signing\n\n";

    std::cout << "  Website: https://github.com/nogringo/nostr-bunker-relay\n";
    std::cout << "  Version: " << APP_GIT_VERSION << "\n";

    std::cout << "\n";

    std::cout << "To start the relay, run: bunker-relay relay\n";

    std::cout << "\n";

    ::exit(1);
}
