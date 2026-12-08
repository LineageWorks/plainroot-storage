/**
 * @file
 * @brief Typed client for user-session network mounts, places, and asynchronous operations.
 *
 * Dispatch on the creating thread to deliver completion, operation, and
 * mount-list events. Releasing the client frees local state. Active Networkd
 * mounts follow the service's lifecycle.
 */

#ifndef PLAINROOT_STORAGE_NETWORK_CLIENT_H
#define PLAINROOT_STORAGE_NETWORK_CLIENT_H

#include <plainroot/storage/network_client_export.h>
#include <plainroot/storage/storage.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct plainroot_storage_network_client
    plainroot_storage_network_client;
typedef struct plainroot_storage_network_mount_snapshot
    plainroot_storage_network_mount_snapshot;

typedef enum plainroot_storage_network_request_kind_v1 {
  PLAINROOT_STORAGE_NETWORK_REQUEST_CONNECT = 1,
  PLAINROOT_STORAGE_NETWORK_REQUEST_DISCONNECT = 2,
  PLAINROOT_STORAGE_NETWORK_REQUEST_GET_OPERATION = 3,
  PLAINROOT_STORAGE_NETWORK_REQUEST_CANCEL_OPERATION = 4,
  PLAINROOT_STORAGE_NETWORK_REQUEST_GET_MOUNTS = 5,
} plainroot_storage_network_request_kind_v1;

typedef enum plainroot_storage_network_event_type_v1 {
  PLAINROOT_STORAGE_NETWORK_EVENT_REQUEST_COMPLETED = 1,
  PLAINROOT_STORAGE_NETWORK_EVENT_OPERATION_CHANGED = 2,
  PLAINROOT_STORAGE_NETWORK_EVENT_MOUNTS_CHANGED = 3,
  PLAINROOT_STORAGE_NETWORK_EVENT_ERROR = 4,
} plainroot_storage_network_event_type_v1;

typedef enum plainroot_storage_network_operation_kind_v1 {
  PLAINROOT_STORAGE_NETWORK_OPERATION_CONNECT = 0,
  PLAINROOT_STORAGE_NETWORK_OPERATION_DISCONNECT = 1,
} plainroot_storage_network_operation_kind_v1;

typedef enum plainroot_storage_network_operation_state_v1 {
  PLAINROOT_STORAGE_NETWORK_OPERATION_ACCEPTED = 0,
  PLAINROOT_STORAGE_NETWORK_OPERATION_CONNECTING = 1,
  PLAINROOT_STORAGE_NETWORK_OPERATION_UNMOUNTING = 2,
  PLAINROOT_STORAGE_NETWORK_OPERATION_STOPPING = 3,
  PLAINROOT_STORAGE_NETWORK_OPERATION_SUCCEEDED = 4,
  PLAINROOT_STORAGE_NETWORK_OPERATION_FAILED = 5,
  PLAINROOT_STORAGE_NETWORK_OPERATION_CANCELLED = 6,
  PLAINROOT_STORAGE_NETWORK_OPERATION_INDETERMINATE = 7,
} plainroot_storage_network_operation_state_v1;

typedef enum plainroot_storage_network_operation_error_v1 {
  PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_NONE = 0,
  PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_INVALID_REQUEST = 1,
  PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_DEPENDENCY_UNAVAILABLE = 2,
  PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_MOUNTPOINT_UNAVAILABLE = 3,
  PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_SYSTEMD_FAILED = 4,
  PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_CONNECTION_FAILED = 5,
  PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_UNMOUNT_FAILED = 6,
  PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_CANCELLED = 7,
  PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_OUTCOME_UNKNOWN = 8,
  /** SSHFS did not establish the mount. This can include remote-side and local
   * FUSE failures; the service does not expose subprocess diagnostics. */
  PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_MOUNT_FAILED = 9,
  /** A disconnect was refused because the SSHFS mount remains in use. */
  PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_BUSY = 10,
} plainroot_storage_network_operation_error_v1;

typedef struct plainroot_storage_network_event_v1 {
  uint32_t struct_size;
  uint32_t type;
  uint32_t request_kind;
  uint32_t operation_kind;
  uint32_t operation_state;
  uint32_t operation_error;
  plainroot_storage_result_v1 result;
  /** errno-style detail for request failures; ENODEV indicates that Networkd
   * found no usable FUSE mount capability in the current session. */
  int32_t native_code;
  uint64_t request_id;
  uint64_t mount_revision;
  /** Borrowed strings remain valid for the duration of the callback. */
  plainroot_storage_bytes_v1 operation_id;
  plainroot_storage_bytes_v1 mount_id;
  plainroot_storage_bytes_v1 mount_path;
} plainroot_storage_network_event_v1;

typedef struct plainroot_storage_network_mount_v1 {
  uint32_t struct_size;
  uint32_t reserved;
  /** Borrowed strings remain valid while the snapshot is retained. */
  plainroot_storage_bytes_v1 id;
  plainroot_storage_bytes_v1 path;
  plainroot_storage_bytes_v1 host;
  plainroot_storage_bytes_v1 username;
  plainroot_storage_bytes_v1 remote_path;
} plainroot_storage_network_mount_v1;

typedef void (*plainroot_storage_network_callback_v1)(
    const plainroot_storage_network_event_v1 *event, void *user_data);

/** Creates an asynchronous user-bus client. It starts a worker and requests
 * the initial network-mount snapshot. No GIO or GLib dependency is used. The
 * output is null on failure. */
PLAINROOT_STORAGE_NETWORK_CLIENT_API plainroot_storage_result_v1
plainroot_storage_network_client_create_v1(
    plainroot_storage_network_client **output,
    plainroot_storage_error_v1 *error);

/** Borrowed eventfd; consume notifications through dispatch(). */
PLAINROOT_STORAGE_NETWORK_CLIENT_API int
plainroot_storage_network_client_notification_fd_v1(
    const plainroot_storage_network_client *client);

/** Queues a connect, disconnect, status query, cancel, or mount-snapshot
 * request. Calls are thread-safe while the client is alive and never block on
 * D-Bus. `request_id` is nonzero on success. Endpoint strings are copied. */
PLAINROOT_STORAGE_NETWORK_CLIENT_API plainroot_storage_result_v1
plainroot_storage_network_client_connect_sftp_v1(
    plainroot_storage_network_client *client, const char *host,
    const char *username, uint16_t port, const char *remote_path,
    uint64_t *request_id, plainroot_storage_error_v1 *error);
PLAINROOT_STORAGE_NETWORK_CLIENT_API plainroot_storage_result_v1
plainroot_storage_network_client_disconnect_v1(
    plainroot_storage_network_client *client,
    plainroot_storage_bytes_v1 mount_id, uint64_t *request_id,
    plainroot_storage_error_v1 *error);
PLAINROOT_STORAGE_NETWORK_CLIENT_API plainroot_storage_result_v1
plainroot_storage_network_client_get_operation_v1(
    plainroot_storage_network_client *client,
    plainroot_storage_bytes_v1 operation_id, uint64_t *request_id,
    plainroot_storage_error_v1 *error);
PLAINROOT_STORAGE_NETWORK_CLIENT_API plainroot_storage_result_v1
plainroot_storage_network_client_cancel_operation_v1(
    plainroot_storage_network_client *client,
    plainroot_storage_bytes_v1 operation_id, uint64_t *request_id,
    plainroot_storage_error_v1 *error);
PLAINROOT_STORAGE_NETWORK_CLIENT_API plainroot_storage_result_v1
plainroot_storage_network_client_request_mounts_v1(
    plainroot_storage_network_client *client, uint64_t *request_id,
    plainroot_storage_error_v1 *error);

/** Dispatches queued completions, operation updates, mount updates, and service
 * errors on the creating thread. `dispatched` counts invoked callbacks. */
PLAINROOT_STORAGE_NETWORK_CLIENT_API plainroot_storage_result_v1
plainroot_storage_network_client_dispatch_v1(
    plainroot_storage_network_client *client,
    plainroot_storage_network_callback_v1 callback, void *user_data,
    size_t *dispatched, plainroot_storage_error_v1 *error);

/** Returns the latest immutable network mount list, or NOT_READY until a
 * snapshot has arrived and whenever the service owner is unavailable. A new
 * service owner triggers an automatic refresh. */
PLAINROOT_STORAGE_NETWORK_CLIENT_API plainroot_storage_result_v1
plainroot_storage_network_client_get_mounts_v1(
    plainroot_storage_network_client *client,
    plainroot_storage_network_mount_snapshot **output,
    plainroot_storage_error_v1 *error);
PLAINROOT_STORAGE_NETWORK_CLIENT_API void
plainroot_storage_network_mount_snapshot_retain_v1(
    plainroot_storage_network_mount_snapshot *snapshot);
PLAINROOT_STORAGE_NETWORK_CLIENT_API void
plainroot_storage_network_mount_snapshot_release_v1(
    plainroot_storage_network_mount_snapshot *snapshot);
PLAINROOT_STORAGE_NETWORK_CLIENT_API uint64_t
plainroot_storage_network_mount_snapshot_revision_v1(
    const plainroot_storage_network_mount_snapshot *snapshot);
PLAINROOT_STORAGE_NETWORK_CLIENT_API size_t
plainroot_storage_network_mount_snapshot_count_v1(
    const plainroot_storage_network_mount_snapshot *snapshot);
PLAINROOT_STORAGE_NETWORK_CLIENT_API plainroot_storage_result_v1
plainroot_storage_network_mount_snapshot_get_v1(
    const plainroot_storage_network_mount_snapshot *snapshot, size_t index,
    plainroot_storage_network_mount_v1 *output);

/** Destroys this client's local workers, requests, and snapshots. It does not
 * disconnect or otherwise change any network mounts; those persist until an
 * explicit disconnect request or service-side cleanup. Do not overlap
 * destruction with API calls using the same handle. */
PLAINROOT_STORAGE_NETWORK_CLIENT_API void
plainroot_storage_network_client_destroy_v1(
    plainroot_storage_network_client *client);

#ifdef __cplusplus
}
#endif

#endif
