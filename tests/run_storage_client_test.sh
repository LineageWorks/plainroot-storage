#!/bin/bash
set -euo pipefail

binary=${1:?usage: run_storage_client_test.sh CLIENT_TEST_BINARY}
binary_dir=$(dirname -- "$binary")
LD_LIBRARY_PATH="$binary_dir${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
  dbus-run-session -- "$binary"
