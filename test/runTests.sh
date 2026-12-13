#!/usr/bin/env bash

set -euo pipefail

make test-unit
node ./test/tests/bunkerTest.js
