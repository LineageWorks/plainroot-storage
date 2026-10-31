#!/bin/bash
set -euo pipefail

binary=${1:?usage: run_storage_client_test.sh CLIENT_TEST_BINARY}
dbus-run-session -- "$binary"
