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

IDs are opaque and catalog-scoped. Drive and block-device IDs track the
observed kernel device number and udev initialization time. Volume IDs also
include filesystem type and UUID, so reformatting a device produces a different
volume ID even when the block-device incarnation remains the same. IDs must
not be persisted. They are not derived from user-facing labels or mount paths.
Native path and metadata fields are byte spans and may not be UTF-8.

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

The private build dependencies are libudev, libmount, libsystemd, and the C++
thread library. The catalog, local-storage D-Bus client, and user-network D-Bus
client are separate shared libraries.
The client parses `plainroot-storaged` snapshots over `sd-bus`, without GIO or
GLib. Public consumers use the matching headers and pkg-config modules:

```sh
meson setup build --prefix=/usr
meson compile -C build
meson test -C build --print-errorlogs
meson install -C build
pkg-config --cflags --libs plainroot-storage
pkg-config --cflags --libs plainroot-storage-client
pkg-config --cflags --libs plainroot-storage-network-client
```

The `plainroot-storage-client` module offers an asynchronous typed client for
`plainroot-storaged`. It owns an `sd-bus` worker thread and exposes a borrowed
pollable eventfd. Call `plainroot_storage_client_dispatch_v1()` on the thread
that created the client to deliver snapshot callbacks and registered operation
events there. Snapshot callbacks receive an immutable snapshot, which can be
retained independently. Mount, unmount, operation-query, and cancellation
requests are queued without blocking; each returns a client-local request ID.
Register an operation callback to receive request completions and the latest
coalesced status for each operation. Operation IDs and entity IDs remain
opaque byte strings. Service errors map to typed storage results such as busy,
not found, too late, and permission denied. Explicit refresh requests ask the
service for another full snapshot without performing a host-device rescan.
Service method errors do not cause a tight retry loop; explicitly request
another snapshot to retry. A replacement service owner triggers a full rescan
request and can start a fresh catalog revision sequence. The isolated test
covers snapshot delivery, service restart with a reset revision, operation
request and status delivery, callback ordering, cancellation, and typed method
errors. If the bus connection itself terminates, recreate the client after the
bus is available again. See `include/plainroot/storage/client.h` for the
threading and ownership contract.

The `plainroot-storage-network-client` module asynchronously talks to
`plainroot-networkd` on the user bus. It queues typed SFTP connect, disconnect,
operation-query, cancellation, and mount-snapshot requests. Its worker emits a
borrowed eventfd; dispatch delivers request completions, coalesced operation
updates, mount-list changes, and service errors on the creating thread. Network
mount snapshots are immutable and retainable. Endpoint inputs are copied by
the request API; mount and operation IDs are opaque byte spans. See
`include/plainroot/storage/network_client.h` for the ownership contract. The
client is an observer/operation handle, not the owner of connected shares:
destroying it releases local resources but leaves Networkd mounts active until
an explicit disconnect or service-side cleanup. A private D-Bus regression
verifies this lifecycle contract. The client and daemon build without GIO. Live
checks verified user-systemd
activation, a strict-host-key SFTP handshake, and failure cleanup when the
host's FUSE setup denied an SSHFS mount. The production service also mounted
`localhost:/etc`, read `/etc/os-release`, and disconnected successfully in an
isolated user and mount namespace using a fake user-systemd manager. A normal
host-session SSHFS mount remains blocked by the host's `fusermount3` policy;
see the storage roadmap for the complete evidence and remaining acceptance.

The isolated network-client D-Bus test uses a mock `org.plainroot.Networkd`
service. It covers the method signatures and copied SFTP endpoint inputs,
request completions, operation-change signals, mount revision refresh and
snapshot ownership, disconnect and cancellation requests, typed dependency
errors, callback delivery on the creating thread, and client destruction while
a managed mount remains active. It validates the client contract; it does not
exercise `plainroot-networkd` or a user systemd manager.
Separate service-level checks cover the production daemon and a user-systemd
manager, including a real SSHFS mount in an isolated namespace.

The catalog watcher test creates and removes a temporary `tmpfs` mount in a
private user and mount namespace. The host mount namespace is not changed. The
test is skipped when unprivileged user or mount namespaces are unavailable;
physical removable-device hotplug was verified on 2026-11-02 with an unmounted
USB stick. The live watcher published a complete snapshot without the device
after removal, then a complete snapshot with its VFAT partition and volume
after reinsertion. No host mount changed, and the partition remained unmounted.
The device-event unit test covers identity construction, add/change handling,
removal invalidation, and preservation of unrelated or newer device
incarnations. It also verifies that incomplete scans preserve device and mount
IDs while later complete scans prune absent entries. The unit test does not
exercise udev monitor delivery; the separate live check verifies that path.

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

Storaged may call `plainroot_storage_snapshot_revalidate_volume_v1()` after a
fresh complete scan and immediately before requesting a mount. It compares the
selected volume with current udev identity and filesystem metadata, read-only
state, sysfs path, and the `/dev` block node's current major/minor number. A
partial snapshot returns `INCOMPLETE`; a missing or changed entity returns
`STALE`. This revalidation performs metadata lookups only: it does not probe or
read raw filesystem contents. It cannot detect an on-device reformat if udev's
cached filesystem properties have not yet been refreshed, so callers must not
treat it as a raw filesystem signature check. The normal operation path must
request a fresh catalog snapshot, require it to be complete, then revalidate
immediately before acting.

See `include/plainroot/storage/storage.h` for the complete ownership, threading,
and result contracts.
