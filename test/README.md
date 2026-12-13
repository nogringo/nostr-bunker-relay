# Tests

Tests should be run from the *root* of the project, after building the relay:

    (cd test && npm ci)
    ./test/runTests.sh

`runTests.sh` first runs the C++ unit tests (`make test-unit`), then `bunkerTest.js`. The latter starts the relay with the `bunker-relay.conf` of this repo, so that config regressions are caught too. The relay listens on port 40554 during the tests.

To only run the unit tests, of the subscription id parsing and of the rate limiter:

    make test-unit
