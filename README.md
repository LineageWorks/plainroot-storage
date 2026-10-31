# plainroot-storage

`plainroot-storage` provides an in-process, read-only catalog of block devices,
recognized filesystems, and the current process's mount namespace. It is the
first storage milestone for PlainrootDE and does not mount or unmount anything.

## Phase 2 boundary

- `libudev` discovers drives and block devices.
- Filesystem metadata comes from udev's cached `ID_FS_*` properties. The
  scanner does not open raw device nodes, so a stalled device cannot hold up
  catalog shutdown. Missing udev metadata is not treated as proof that a device
  has no filesystem. Direct probing is deferred until it can run behind a
  bounded storage-service lifecycle. A block device with no cached
  `ID_FS_TYPE` is marked with `FILESYSTEM_METADATA_UNAVAILABLE`; it is not
  reported as a confirmed filesystem-free device.
- `libmount` parses and monitors `/proc/self/mountinfo`.
- A scanner thread reconciles device and mount change hints into immutable,
  revisioned snapshots. Applications poll a borrowed eventfd and dispatch
  notifications on their creating thread.
- The public API is a versioned C ABI. Backend library types stay private.
- There is no GIO, D-Bus, UDisks, privileged broker, network provider, mount,
  unmount, eject, format, repair, or partition-editing code in this phase.

Already-mounted remote filesystems are reported as mount instances when
libmount can classify their filesystem type. Their presence does not imply a
saved connection or an available mount operation.

## Identity, privacy, and incomplete data

IDs are opaque and catalog-scoped. They remain useful across snapshots for an
observed object incarnation, become stale after it disappears, and must not be
persisted. They are not derived from user-facing labels, filesystem UUIDs, or
mount paths. Native path and metadata fields are byte spans and may not be
UTF-8.

Mount options and arbitrary mount-source strings are deliberately not
collected or exposed because they can contain credentials. A mount's `source`
is populated only when its device number matches a discovered block device;
then it contains that device's udev-provided node path. Network, FUSE, and
unmatched mount sources are empty. A snapshot marked `PARTIAL` carries a
warning count for incomplete device enumeration, a missing partition-parent
relationship, or mount-table parsing. A partition whose disk parent is
unavailable is reported without a drive relationship; it is never presented
as its own drive.
`/proc/self/mountinfo` describes only the caller's mount namespace. Device and
mount notifications are hints; the latest full snapshot is the reconciled
state.

## Build

The private build dependencies are libudev, libmount, and the C++ thread
library. Public consumers need only the installed header and
`plainroot-storage` pkg-config module:

```sh
meson setup build --prefix=/usr
meson compile -C build
meson test -C build --print-errorlogs
meson install -C build
pkg-config --cflags --libs plainroot-storage
```

The catalog watcher test creates and removes a temporary `tmpfs` mount in a
private user and mount namespace. The host mount namespace is not changed. The
test is skipped when unprivileged user or mount namespaces are unavailable;
physical removable-device hotplug still needs separate runtime verification.
The device-event unit test covers identity construction, add/change handling,
removal invalidation, and preservation of unrelated or newer device
incarnations. It does not test udev monitor delivery or replace physical
hotplug verification.

## Read-only inspection

`plainroot-storage-inspect list` prints one JSON snapshot. `watch` prints a
JSON snapshot after each reconciled change:

```sh
plainroot-storage-inspect list
plainroot-storage-inspect watch
```

The output uses schema version 1. The inspection executable has no D-Bus or
GIO dependency and performs no privileged operation. Malformed native byte
sequences are represented by per-byte `\\u00XX` escapes so output remains
valid JSON; use the C API byte spans when exact native path bytes are needed.

## API lifecycle

Create a catalog on the event-loop thread. Its first snapshot arrives
asynchronously. Poll `plainroot_storage_catalog_notification_fd_v1()` and call
`plainroot_storage_catalog_dispatch_v1()` on the creating thread. Dispatch
calls back once with the latest snapshot and combined change flags. Retain the
snapshot if it must outlive the callback. `get_snapshot` is thread-safe and
does not perform I/O; the scanner owns enumeration and uses cached udev
properties. If scanning fails, snapshot retrieval and dispatch report
`IO_ERROR` instead of presenting the previous snapshot as current. A recoverable
scan failure can be retried while the worker is alive; a terminal worker failure
requires recreating the catalog. Synchronize all requests with catalog release.

See `include/plainroot/storage/storage.h` for the complete ownership, threading,
and result contracts.
