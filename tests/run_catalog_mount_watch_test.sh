#!/usr/bin/env bash
set -Eeuo pipefail

if (($# != 1)); then
  printf 'usage: %s TEST_BINARY\n' "${0##*/}" >&2
  exit 2
fi

test_binary="$1"
mount_target="$(mktemp -d "${TMPDIR:-/tmp}/plainroot-storage-watch.XXXXXX")"
cleanup() {
  if ! rmdir -- "$mount_target"; then
    printf 'warning: unable to remove test mount directory: %s\n' \
      "$mount_target" >&2
  fi
}
trap cleanup EXIT

if ! command -v unshare >/dev/null 2>&1 ||
   ! unshare --user --map-root-user --mount /bin/true >/dev/null 2>&1; then
  printf 'SKIP: user and mount namespaces are unavailable\n' >&2
  exit 77
fi

unshare --user --map-root-user --mount -- "$test_binary" "$mount_target"
