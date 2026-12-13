# Tests

Tests should be run from the *root* of the project, after building the relay:

    (cd test && npm ci)
    ./test/runTests.sh

`bunkerTest.js` starts the relay with the `bunker-relay.conf` of this repo, so that config regressions are caught too. The relay listens on port 40554 during the tests.

To test the parsing of subscription ids:

    make test-subid
