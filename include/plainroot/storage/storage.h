/**
 * @file
 * @brief Local disk and mount metadata, provider snapshots, and storage operations.
 *
 * The catalog worker reconciles device and mount hints into immutable
 * snapshots. Retain a snapshot before storing a view borrowed by a callback.
 * Dispatch notifications on the creating thread.
 */

#ifndef PLAINROOT_STORAGE_STORAGE_H
#define PLAINROOT_STORAGE_STORAGE_H

#include <plainroot/storage/export.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum plainroot_storage_result_v1 {
  PLAINROOT_STORAGE_OK = 0,
  PLAINROOT_STORAGE_INVALID_ARGUMENT = 1,
  PLAINROOT_STORAGE_OUT_OF_MEMORY = 2,
  PLAINROOT_STORAGE_IO_ERROR = 3,
  PLAINROOT_STORAGE_NOT_SUPPORTED = 4,
  PLAINROOT_STORAGE_WRONG_THREAD = 5,
  PLAINROOT_STORAGE_NOT_READY = 6,
  PLAINROOT_STORAGE_SHUTTING_DOWN = 7,
  /** The snapshot is partial and cannot authorize an operation. */
  PLAINROOT_STORAGE_INCOMPLETE = 8,
  /** The requested entity no longer matches its current device metadata. */
  PLAINROOT_STORAGE_STALE = 9,
  PLAINROOT_STORAGE_BUSY = 10,
  PLAINROOT_STORAGE_NOT_FOUND = 11,
  PLAINROOT_STORAGE_TOO_LATE = 12,
  PLAINROOT_STORAGE_PERMISSION_DENIED = 13,
} plainroot_storage_result_v1;

typedef struct plainroot_storage_error_v1 {
  /** Optional output; initialize struct_size to sizeof this struct before use. */
  uint32_t struct_size;
  /** errno value, or zero when the error has no native errno. */
  int32_t native_code;
} plainroot_storage_error_v1;

/** Byte strings are not necessarily UTF-8. Their data is borrowed from the
 * snapshot and remains valid until that snapshot is released. */
typedef struct plainroot_storage_bytes_v1 {
  const char *data;
  size_t size;
} plainroot_storage_bytes_v1;

/* Every entity id is opaque and valid only in the catalog that produced the
 * snapshot. It may remain stable across snapshots for the same observed
 * object incarnation. Never persist an id or treat it as a device path. */

typedef struct plainroot_storage_catalog plainroot_storage_catalog;
typedef struct plainroot_storage_snapshot plainroot_storage_snapshot;

typedef enum plainroot_storage_snapshot_flags_v1 {
  PLAINROOT_STORAGE_SNAPSHOT_PARTIAL = 1u << 0,
} plainroot_storage_snapshot_flags_v1;

typedef enum plainroot_storage_change_flags_v1 {
  PLAINROOT_STORAGE_CHANGE_BLOCK_DEVICES = 1u << 0,
  PLAINROOT_STORAGE_CHANGE_MOUNTS = 1u << 1,
  /** An explicit refresh or a notification error/overflow made the event
   * categories incomplete. Reconcile from the full snapshot. */
  PLAINROOT_STORAGE_CHANGE_RESCAN = 1u << 2,
} plainroot_storage_change_flags_v1;

typedef enum plainroot_storage_drive_flags_v1 {
  PLAINROOT_STORAGE_DRIVE_REMOVABLE = 1u << 0,
  PLAINROOT_STORAGE_DRIVE_OPTICAL = 1u << 1,
} plainroot_storage_drive_flags_v1;

typedef enum plainroot_storage_block_device_flags_v1 {
  PLAINROOT_STORAGE_BLOCK_PARTITION = 1u << 0,
  PLAINROOT_STORAGE_BLOCK_READ_ONLY = 1u << 1,
  PLAINROOT_STORAGE_BLOCK_REMOVABLE = 1u << 2,
  PLAINROOT_STORAGE_BLOCK_FILESYSTEM_RECOGNIZED = 1u << 3,
  PLAINROOT_STORAGE_BLOCK_MOUNTED = 1u << 4,
  /** No cached ID_FS_TYPE is available. This does not prove the device has no
   * filesystem; mount eligibility requires service-side revalidation. */
  PLAINROOT_STORAGE_BLOCK_FILESYSTEM_METADATA_UNAVAILABLE = 1u << 5,
} plainroot_storage_block_device_flags_v1;

typedef enum plainroot_storage_volume_flags_v1 {
  PLAINROOT_STORAGE_VOLUME_MOUNTED = 1u << 0,
  PLAINROOT_STORAGE_VOLUME_READ_ONLY = 1u << 1,
} plainroot_storage_volume_flags_v1;

typedef enum plainroot_storage_mount_flags_v1 {
  PLAINROOT_STORAGE_MOUNT_READ_ONLY = 1u << 0,
  PLAINROOT_STORAGE_MOUNT_NETWORK = 1u << 1,
  PLAINROOT_STORAGE_MOUNT_BLOCK_BACKED = 1u << 2,
} plainroot_storage_mount_flags_v1;

typedef struct plainroot_storage_snapshot_info_v1 {
  uint32_t struct_size;
  uint32_t flags;
  uint64_t revision;
  /** CLOCK_REALTIME nanoseconds at the start of this catalog scan. */
  int64_t captured_unix_nanoseconds;
  uint32_t warning_count;
  uint32_t reserved;
} plainroot_storage_snapshot_info_v1;

typedef struct plainroot_storage_drive_v1 {
  uint32_t struct_size;
  uint32_t flags;
  plainroot_storage_bytes_v1 id;
  plainroot_storage_bytes_v1 sysfs_path;
  plainroot_storage_bytes_v1 vendor;
  plainroot_storage_bytes_v1 model;
} plainroot_storage_drive_v1;

typedef struct plainroot_storage_block_device_v1 {
  uint32_t struct_size;
  uint32_t flags;
  plainroot_storage_bytes_v1 id;
  plainroot_storage_bytes_v1 drive_id;
  plainroot_storage_bytes_v1 device_node;
  plainroot_storage_bytes_v1 sysfs_path;
  uint64_t size_bytes;
  uint32_t device_major;
  uint32_t device_minor;
  uint32_t reserved;
} plainroot_storage_block_device_v1;

typedef struct plainroot_storage_volume_v1 {
  uint32_t struct_size;
  uint32_t flags;
  plainroot_storage_bytes_v1 id;
  plainroot_storage_bytes_v1 block_device_id;
  plainroot_storage_bytes_v1 filesystem_type;
  plainroot_storage_bytes_v1 filesystem_uuid;
  plainroot_storage_bytes_v1 label;
} plainroot_storage_volume_v1;

typedef struct plainroot_storage_mount_v1 {
  uint32_t struct_size;
  uint32_t flags;
  plainroot_storage_bytes_v1 id;
  /** Populated only when mountinfo's device number matches a discovered block
   * device. Other raw mount-source strings are intentionally omitted. */
  plainroot_storage_bytes_v1 source;
  plainroot_storage_bytes_v1 target;
  plainroot_storage_bytes_v1 filesystem_type;
  uint64_t mount_id;
  uint64_t parent_mount_id;
  uint32_t device_major;
  uint32_t device_minor;
} plainroot_storage_mount_v1;

typedef void (*plainroot_storage_snapshot_callback_v1)(
    const plainroot_storage_snapshot *snapshot, uint32_t change_flags,
    void *user_data);

/** Creates a read-only catalog and starts its scanner thread. The first
 * snapshot is delivered asynchronously. Filesystem metadata comes from udev's
 * cached ID_FS_* properties; the scanner does not open raw device nodes.
 * Device and mount changes are hints; the scanner publishes reconciled full
 * snapshots. */
PLAINROOT_STORAGE_API plainroot_storage_result_v1
plainroot_storage_catalog_create_v1(plainroot_storage_catalog **output,
                                    plainroot_storage_error_v1 *error);

/** Borrowed pollable Linux eventfd, valid until catalog release. Do not read or
 * close it; consume notifications with dispatch(). */
PLAINROOT_STORAGE_API int
plainroot_storage_catalog_notification_fd_v1(
    const plainroot_storage_catalog *catalog);

/** Dispatch coalesced scanner notifications on the creating thread. The
 * callback runs once with the latest immutable snapshot and combined change
 * flags. The snapshot is borrowed for the callback; retain it to keep it.
 * callback may be null to consume the pending notification without invoking
 * application code. If the latest scan failed, returns IO_ERROR and does not
 * call back with an older, stale snapshot. */
PLAINROOT_STORAGE_API plainroot_storage_result_v1
plainroot_storage_catalog_dispatch_v1(
    plainroot_storage_catalog *catalog,
    plainroot_storage_snapshot_callback_v1 callback, void *user_data,
    size_t *dispatched, plainroot_storage_error_v1 *error);

/** Requests a coalesced full rescan. Safe from any thread while the catalog is
 * alive; callers must synchronize requests with release. Returns IO_ERROR if
 * the scanner has terminated. */
PLAINROOT_STORAGE_API plainroot_storage_result_v1
plainroot_storage_catalog_request_refresh_v1(
    plainroot_storage_catalog *catalog);

/** Returns the latest snapshot, NOT_READY before the initial scan finishes, or
 * IO_ERROR when the latest scan failed or the scanner terminated. A previously
 * retained snapshot remains valid. This does not perform I/O. */
PLAINROOT_STORAGE_API plainroot_storage_result_v1
plainroot_storage_catalog_get_snapshot_v1(
    plainroot_storage_catalog *catalog,
    plainroot_storage_snapshot **output);

PLAINROOT_STORAGE_API plainroot_storage_result_v1
plainroot_storage_catalog_release_v1(plainroot_storage_catalog *catalog);

PLAINROOT_STORAGE_API void plainroot_storage_snapshot_retain_v1(
    plainroot_storage_snapshot *snapshot);
PLAINROOT_STORAGE_API void plainroot_storage_snapshot_release_v1(
    plainroot_storage_snapshot *snapshot);
PLAINROOT_STORAGE_API plainroot_storage_result_v1
plainroot_storage_snapshot_get_info_v1(
    const plainroot_storage_snapshot *snapshot,
    plainroot_storage_snapshot_info_v1 *output);
PLAINROOT_STORAGE_API size_t plainroot_storage_snapshot_drive_count_v1(
    const plainroot_storage_snapshot *snapshot);
PLAINROOT_STORAGE_API size_t
plainroot_storage_snapshot_block_device_count_v1(
    const plainroot_storage_snapshot *snapshot);
PLAINROOT_STORAGE_API size_t plainroot_storage_snapshot_volume_count_v1(
    const plainroot_storage_snapshot *snapshot);
PLAINROOT_STORAGE_API size_t plainroot_storage_snapshot_mount_count_v1(
    const plainroot_storage_snapshot *snapshot);
PLAINROOT_STORAGE_API plainroot_storage_result_v1
plainroot_storage_snapshot_get_drive_v1(
    const plainroot_storage_snapshot *snapshot, size_t index,
    plainroot_storage_drive_v1 *output);
PLAINROOT_STORAGE_API plainroot_storage_result_v1
plainroot_storage_snapshot_get_block_device_v1(
    const plainroot_storage_snapshot *snapshot, size_t index,
    plainroot_storage_block_device_v1 *output);
PLAINROOT_STORAGE_API plainroot_storage_result_v1
plainroot_storage_snapshot_get_volume_v1(
    const plainroot_storage_snapshot *snapshot, size_t index,
    plainroot_storage_volume_v1 *output);
/** Rechecks a volume against current udev metadata and the current /dev block
 * node. Requires a complete snapshot. Returns STALE if the volume or its
 * block-device incarnation, device node, read-only state, filesystem type, or
 * filesystem UUID differs from the snapshot. This performs metadata lookups
 * only; it does not read raw filesystem contents and is not a substitute for
 * requesting a fresh catalog snapshot. Callers performing privileged actions
 * should refresh, obtain the resulting complete snapshot, then revalidate
 * immediately before the operation. */
PLAINROOT_STORAGE_API plainroot_storage_result_v1
plainroot_storage_snapshot_revalidate_volume_v1(
    const plainroot_storage_snapshot *snapshot,
    plainroot_storage_bytes_v1 volume_id,
    plainroot_storage_error_v1 *error);
PLAINROOT_STORAGE_API plainroot_storage_result_v1
plainroot_storage_snapshot_get_mount_v1(
    const plainroot_storage_snapshot *snapshot, size_t index,
    plainroot_storage_mount_v1 *output);

#ifdef __cplusplus
}
#endif

#endif
