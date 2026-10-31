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
  /* Intended for isolated tests and development services. */
  PLAINROOT_STORAGE_CLIENT_SESSION_BUS = 1,
} plainroot_storage_client_bus_v1;

typedef struct plainroot_storage_client_options_v1 {
  uint32_t struct_size;
  uint32_t bus;
} plainroot_storage_client_options_v1;

typedef void (*plainroot_storage_client_snapshot_callback_v1)(
    const plainroot_storage_client_snapshot *snapshot, uint32_t change_flags,
    void *user_data);

/* Starts an sd-bus worker, subscribes to SnapshotChanged, and asynchronously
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

/* Borrowed pollable eventfd. It becomes readable when a snapshot or service
 * error is ready for dispatch. Do not read or close it; consume it by calling
 * dispatch(). */
PLAINROOT_STORAGE_CLIENT_API int
plainroot_storage_client_notification_fd_v1(
    const plainroot_storage_client *client);

/* Requests a fresh full snapshot. Thread-safe while the handle is alive;
 * requests coalesce. This does not ask the service to rescan host devices. */
PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_request_snapshot_v1(
    plainroot_storage_client *client,
    plainroot_storage_error_v1 *error);

/* Dispatches the latest coalesced snapshot on the creating thread. The
 * callback runs at most once and receives a borrowed immutable snapshot;
 * retain it to keep it. A service method error is returned with no callback;
 * explicitly request another snapshot to retry. A replacement service owner
 * triggers an automatic full-snapshot request. Calling with no pending
 * notification succeeds with dispatched set to zero. */
PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_dispatch_v1(
    plainroot_storage_client *client,
    plainroot_storage_client_snapshot_callback_v1 callback,
    void *user_data, size_t *dispatched,
    plainroot_storage_error_v1 *error);

/* Returns the latest immutable snapshot without performing I/O, or
 * PLAINROOT_STORAGE_NOT_READY until the first successful service reply. */
PLAINROOT_STORAGE_CLIENT_API plainroot_storage_result_v1
plainroot_storage_client_get_snapshot_v1(
    plainroot_storage_client *client,
    plainroot_storage_client_snapshot **output,
    plainroot_storage_error_v1 *error);

/* Do not overlap destruction with API calls using the same handle. */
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
