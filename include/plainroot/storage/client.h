/**
 * @file
 * @brief Typed client for the local storage service, its snapshots, and device operations.
 *
 * Poll the borrowed event descriptor and dispatch on the client's creating
 * thread. Treat device and operation IDs as opaque identifiers scoped to
 * their service.
 */

#ifndef PLAINROOT_STORAGE_CLIENT_H
#define PLAINROOT_STORAGE_CLIENT_H

#include <plainroot/storage/client_export.h>
#include <plainroot/storage/storage.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct plainroot_storage_client plainroot_storage_client;
typedef struct plainroot_storage_client_snapshot
    plainroot_storage_client_snapshot;

typedef enum plainroot_storage_client_bus_v1 {
  PLAINROOT_STORAGE_CLIENT_SYSTEM_BUS = 0,
  /** Intended for isolated tests and development services. */
  PLAINROOT_STORAGE_CLIENT_SESSION_BUS = 1,
} plainroot_storage_client_bus_v1;

typedef struct plainroot_storage_client_options_v1 {
  uint32_t struct_size;
  uint32_t bus;
} plainroot_storage_client_options_v1;

typedef void (*plainroot_storage_client_snapshot_callback_v1)(
    const plainroot_storage_client_snapshot *snapshot, uint32_t change_flags,
    void *user_data);

typedef enum plainroot_storage_operation_kind_v1 {
  PLAINROOT_STORAGE_OPERATION_MOUNT = 0,
  PLAINROOT_STORAGE_OPERATION_UNMOUNT = 1,
  PLAINROOT_STORAGE_OPERATION_UNKNOWN = 2,
} plainroot_storage_operation_kind_v1;

typedef enum plainroot_storage_operation_state_v1 {
  PLAINROOT_STORAGE_OPERATION_ACCEPTED = 0,
  PLAINROOT_STORAGE_OPERATION_AUTHORIZING = 1,
  PLAINROOT_STORAGE_OPERATION_REFRESHING_SNAPSHOT = 2,
  PLAINROOT_STORAGE_OPERATION_VALIDATING = 3,
  PLAINROOT_STORAGE_OPERATION_STARTING_UNIT = 4,
  PLAINROOT_STORAGE_OPERATION_AWAITING_JOB = 5,
  PLAINROOT_STORAGE_OPERATION_RECONCILING = 6,
  PLAINROOT_STORAGE_OPERATION_SUCCEEDED = 7,
  PLAINROOT_STORAGE_OPERATION_FAILED = 8,
  PLAINROOT_STORAGE_OPERATION_CANCELLED = 9,
  PLAINROOT_STORAGE_OPERATION_INDETERMINATE = 10,
} plainroot_storage_operation_state_v1;

typedef enum plainroot_storage_operation_error_v1 {
  PLAINROOT_STORAGE_OPERATION_ERROR_NONE = 0,
  PLAINROOT_STORAGE_OPERATION_ERROR_INVALID_REQUEST = 1,
  PLAINROOT_STORAGE_OPERATION_ERROR_AUTHORIZATION_DENIED = 2,
  PLAINROOT_STORAGE_OPERATION_ERROR_INCOMPLETE_SNAPSHOT = 3,
  PLAINROOT_STORAGE_OPERATION_ERROR_STALE_ENTITY = 4,
  PLAINROOT_STORAGE_OPERATION_ERROR_UNSUPPORTED_FILESYSTEM = 5,
  PLAINROOT_STORAGE_OPERATION_ERROR_ALREADY_MOUNTED = 6,
  PLAINROOT_STORAGE_OPERATION_ERROR_MOUNT_NOT_OWNED = 7,
  /** Normal unmount cannot proceed while a process is using the mount. */
  PLAINROOT_STORAGE_OPERATION_ERROR_BUSY = 8,
  PLAINROOT_STORAGE_OPERATION_ERROR_SYSTEMD_FAILED = 9,
  PLAINROOT_STORAGE_OPERATION_ERROR_CANCELLED = 10,
  PLAINROOT_STORAGE_OPERATION_ERROR_AUTHORIZATION_UNAVAILABLE = 11,
  PLAINROOT_STORAGE_OPERATION_ERROR_CATALOG_FAILED = 12,
  PLAINROOT_STORAGE_OPERATION_ERROR_OUTCOME_UNKNOWN = 13,
  PLAINROOT_STORAGE_OPERATION_ERROR_MOUNTPOINT_UNAVAILABLE = 14,
} plainroot_storage_operation_error_v1;

typedef enum plainroot_storage_client_operation_event_type_v1 {
  PLAINROOT_STORAGE_CLIENT_OPERATION_REQUEST_COMPLETED = 1,
  PLAINROOT_STORAGE_CLIENT_OPERATION_STATUS_CHANGED = 2,
} plainroot_storage_client_operation_event_type_v1;

typedef enum plainroot_storage_client_operation_request_kind_v1 {
  PLAINROOT_STORAGE_CLIENT_OPERATION_MOUNT_REQUEST = 1,
  PLAINROOT_STORAGE_CLIENT_OPERATION_UNMOUNT_REQUEST = 2,
  PLAINROOT_STORAGE_CLIENT_OPERATION_GET_REQUEST = 3,
  PLAINROOT_STORAGE_CLIENT_OPERATION_CANCEL_REQUEST = 4,
} plainroot_storage_client_operation_request_kind_v1;

typedef struct plainroot_storage_client_operation_event_v1 {
  uint32_t struct_size;
  uint32_t type;
  uint32_t request_kind;
  /** UNKNOWN when the request has not established an operation type. */
  uint32_t operation_kind;
  uint32_t operation_state;
  uint32_t operation_error;
  plainroot_storage_result_v1 result;
  int32_t native_code;
  uint64_t request_id;
  uint64_t object_revision;
  /** Borrowed for the duration of the callback. IDs are opaque byte strings. */
  plainroot_storage_bytes_v1 operation_id;
  plainroot_storage_bytes_v1 object_id;
} plainroot_storage_client_operation_event_v1;

typedef void (*plainroot_storage_client_operation_callback_v1)(
    const plainroot_storage_client_operation_event_v1 *event,
    void *user_data);

/** Starts an sd-bus worker, subscribes to SnapshotChanged, and asynchronously
 * requests the initial snapshot. A null options pointer selects the system
 * bus. No GIO or GLib dependency is used. The output is initialized to null
 * and remains null on failure. Bus/service errors are reported by dispatch().
 * If the bus connection itself terminates, the worker stops and the client
 * must be destroyed and recreated after the bus becomes available again. */
PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_create_v1(
    const plainroot_storage_client_options_v1 *options,
    plainroot_storage_client **output,
    plainroot_storage_error_v1 *error);

/** Borrowed pollable eventfd. It becomes readable when a snapshot, operation
 * completion/status event, or service error is ready for dispatch. Do not read
 * or close it; consume it by calling dispatch(). */
PLAINROOT_STORAGE_CLIENT_API int
plainroot_storage_client_notification_fd_v1(
    const plainroot_storage_client *client);

/** Requests a fresh full snapshot. Thread-safe while the handle is alive;
 * requests coalesce. This does not ask the service to rescan host devices. */
PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_request_snapshot_v1(
    plainroot_storage_client *client,
    plainroot_storage_error_v1 *error);

/** Dispatches the latest coalesced snapshot on the creating thread. The
 * snapshot callback runs at most once and receives a borrowed immutable
 * snapshot; retain it to keep it. If an operation callback is registered,
 * dispatch also delivers queued request completions and the latest coalesced
 * status for each changed operation. `dispatched` counts all callbacks
 * invoked. A service method error, including service-owner loss, is returned
 * with no snapshot callback; explicitly request another snapshot to retry.
 * A replacement service owner triggers an automatic full-snapshot request.
 * Calling with no pending notification succeeds with dispatched set to zero. */
PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_dispatch_v1(
    plainroot_storage_client *client,
    plainroot_storage_client_snapshot_callback_v1 callback,
    void *user_data, size_t *dispatched,
    plainroot_storage_error_v1 *error);

/** Registers the operation-event callback. It must be called on the thread
 * that created the client. Dispatch invokes it on that thread. Passing a null
 * callback disables operation-event delivery; pending operation events remain
 * queued and keep the notification fd readable. */
PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_set_operation_callback_v1(
    plainroot_storage_client *client,
    plainroot_storage_client_operation_callback_v1 callback,
    void *user_data, plainroot_storage_error_v1 *error);

/** Operation requests are queued to the client's sd-bus worker and never block
 * the caller. On success, request_id is nonzero; completion and status changes
 * arrive through the registered operation callback when dispatch() runs.
 * Entity IDs are opaque byte strings borrowed from a storage snapshot. */
PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_mount_volume_v1(
    plainroot_storage_client *client, plainroot_storage_bytes_v1 volume_id,
    int read_only, uint64_t *request_id,
    plainroot_storage_error_v1 *error);

PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_unmount_mount_v1(
    plainroot_storage_client *client, plainroot_storage_bytes_v1 mount_id,
    uint64_t *request_id, plainroot_storage_error_v1 *error);

PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_get_operation_v1(
    plainroot_storage_client *client, plainroot_storage_bytes_v1 operation_id,
    uint64_t *request_id, plainroot_storage_error_v1 *error);

PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_cancel_operation_v1(
    plainroot_storage_client *client, plainroot_storage_bytes_v1 operation_id,
    uint64_t *request_id, plainroot_storage_error_v1 *error);

/** Returns the latest immutable snapshot without performing I/O, or
 * PLAINROOT_STORAGE_NOT_READY until the first successful service reply. */
PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_get_snapshot_v1(
    plainroot_storage_client *client,
    plainroot_storage_client_snapshot **output,
    plainroot_storage_error_v1 *error);

/** Do not overlap destruction with API calls using the same handle. Pending
 * operation request callbacks/events are discarded when the client is
 * destroyed. */
PLAINROOT_STORAGE_CLIENT_API void
plainroot_storage_client_destroy_v1(plainroot_storage_client *client);

PLAINROOT_STORAGE_CLIENT_API void
plainroot_storage_client_snapshot_retain_v1(
    plainroot_storage_client_snapshot *snapshot);
PLAINROOT_STORAGE_CLIENT_API void
plainroot_storage_client_snapshot_release_v1(
    plainroot_storage_client_snapshot *snapshot);
PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_snapshot_get_info_v1(
    const plainroot_storage_client_snapshot *snapshot,
    plainroot_storage_snapshot_info_v1 *output);
PLAINROOT_STORAGE_CLIENT_API size_t
plainroot_storage_client_snapshot_drive_count_v1(
    const plainroot_storage_client_snapshot *snapshot);
PLAINROOT_STORAGE_CLIENT_API size_t
plainroot_storage_client_snapshot_block_device_count_v1(
    const plainroot_storage_client_snapshot *snapshot);
PLAINROOT_STORAGE_CLIENT_API size_t
plainroot_storage_client_snapshot_volume_count_v1(
    const plainroot_storage_client_snapshot *snapshot);
PLAINROOT_STORAGE_CLIENT_API size_t
plainroot_storage_client_snapshot_mount_count_v1(
    const plainroot_storage_client_snapshot *snapshot);
PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_snapshot_get_drive_v1(
    const plainroot_storage_client_snapshot *snapshot, size_t index,
    plainroot_storage_drive_v1 *output);
PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_snapshot_get_block_device_v1(
    const plainroot_storage_client_snapshot *snapshot, size_t index,
    plainroot_storage_block_device_v1 *output);
PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_snapshot_get_volume_v1(
    const plainroot_storage_client_snapshot *snapshot, size_t index,
    plainroot_storage_volume_v1 *output);
PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_snapshot_get_mount_v1(
    const plainroot_storage_client_snapshot *snapshot, size_t index,
    plainroot_storage_mount_v1 *output);

#ifdef __cplusplus
}
#endif

#endif
