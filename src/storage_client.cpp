#include <plainroot/storage/client.h>

#include <systemd/sd-bus.h>

#include <poll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

constexpr char kBusName[] = "org.plainroot.Storaged";
constexpr char kObjectPath[] = "/org/plainroot/Storaged";
constexpr char kInterface[] = "org.plainroot.Storaged1";

struct DriveRecord {
  std::string id;
  std::string sysfs_path;
  std::string vendor;
  std::string model;
  uint32_t flags = 0;
};

struct BlockRecord {
  std::string id;
  std::string drive_id;
  std::string device_node;
  std::string sysfs_path;
  uint64_t size_bytes = 0;
  uint32_t device_major = 0;
  uint32_t device_minor = 0;
  uint32_t flags = 0;
};

struct VolumeRecord {
  std::string id;
  std::string block_device_id;
  std::string filesystem_type;
  std::string filesystem_uuid;
  std::string label;
  uint32_t flags = 0;
};

struct MountRecord {
  std::string id;
  std::string source;
  std::string target;
  std::string filesystem_type;
  uint64_t mount_id = 0;
  uint64_t parent_mount_id = 0;
  uint32_t device_major = 0;
  uint32_t device_minor = 0;
  uint32_t flags = 0;
};

} // namespace

struct plainroot_storage_client_snapshot {
  std::atomic<uint32_t> references{1};
  plainroot_storage_snapshot_info_v1 info{};
  std::vector<DriveRecord> drives;
  std::vector<BlockRecord> block_devices;
  std::vector<VolumeRecord> volumes;
  std::vector<MountRecord> mounts;
};

namespace {

void set_error(plainroot_storage_error_v1 *error, int native_code) {
  if (error != nullptr && error->struct_size >= sizeof(*error))
    error->native_code = native_code;
}

plainroot_storage_bytes_v1 bytes(const std::string &value) {
  return {value.empty() ? nullptr : value.data(), value.size()};
}

int read_bytes(sd_bus_message *message, std::string &output) {
  const void *data = nullptr;
  size_t size = 0;
  const int result =
      sd_bus_message_read_array(message, SD_BUS_TYPE_BYTE, &data, &size);
  if (result < 0)
    return result;
  if (size != 0 && data == nullptr)
    return -EBADMSG;
  if (size == 0)
    output.clear();
  else
    output.assign(static_cast<const char *>(data), size);
  return 0;
}

int read_u32(sd_bus_message *message, uint32_t &output) {
  const int result = sd_bus_message_read(message, "u", &output);
  return result > 0 ? 0 : result < 0 ? result : -EBADMSG;
}

int read_u64(sd_bus_message *message, uint64_t &output) {
  const int result = sd_bus_message_read(message, "t", &output);
  return result > 0 ? 0 : result < 0 ? result : -EBADMSG;
}

template <typename Record, typename Reader>
int read_records(sd_bus_message *message, const char *record_signature,
                 std::vector<Record> &output, Reader reader) {
  const std::string element_signature =
      std::string("(") + record_signature + ")";
  int result = sd_bus_message_enter_container(message, SD_BUS_TYPE_ARRAY,
                                              element_signature.c_str());
  if (result <= 0)
    return result < 0 ? result : -EBADMSG;

  for (;;) {
    result = sd_bus_message_enter_container(message, SD_BUS_TYPE_STRUCT,
                                            record_signature);
    if (result < 0)
      return result;
    if (result == 0)
      break;
    Record record{};
    result = reader(message, record);
    if (result < 0)
      return result;
    result = sd_bus_message_exit_container(message);
    if (result < 0)
      return result;
    output.push_back(std::move(record));
  }
  return sd_bus_message_exit_container(message);
}

int read_drive(sd_bus_message *message, DriveRecord &record) {
  int result = read_bytes(message, record.id);
  if (result >= 0)
    result = read_bytes(message, record.sysfs_path);
  if (result >= 0)
    result = read_bytes(message, record.vendor);
  if (result >= 0)
    result = read_bytes(message, record.model);
  if (result >= 0)
    result = read_u32(message, record.flags);
  return result;
}

int read_block(sd_bus_message *message, BlockRecord &record) {
  int result = read_bytes(message, record.id);
  if (result >= 0)
    result = read_bytes(message, record.drive_id);
  if (result >= 0)
    result = read_bytes(message, record.device_node);
  if (result >= 0)
    result = read_bytes(message, record.sysfs_path);
  if (result >= 0)
    result = read_u64(message, record.size_bytes);
  if (result >= 0)
    result = read_u32(message, record.device_major);
  if (result >= 0)
    result = read_u32(message, record.device_minor);
  if (result >= 0)
    result = read_u32(message, record.flags);
  return result;
}

int read_volume(sd_bus_message *message, VolumeRecord &record) {
  int result = read_bytes(message, record.id);
  if (result >= 0)
    result = read_bytes(message, record.block_device_id);
  if (result >= 0)
    result = read_bytes(message, record.filesystem_type);
  if (result >= 0)
    result = read_bytes(message, record.filesystem_uuid);
  if (result >= 0)
    result = read_bytes(message, record.label);
  if (result >= 0)
    result = read_u32(message, record.flags);
  return result;
}

int read_mount(sd_bus_message *message, MountRecord &record) {
  int result = read_bytes(message, record.id);
  if (result >= 0)
    result = read_bytes(message, record.source);
  if (result >= 0)
    result = read_bytes(message, record.target);
  if (result >= 0)
    result = read_bytes(message, record.filesystem_type);
  if (result >= 0)
    result = read_u64(message, record.mount_id);
  if (result >= 0)
    result = read_u64(message, record.parent_mount_id);
  if (result >= 0)
    result = read_u32(message, record.device_major);
  if (result >= 0)
    result = read_u32(message, record.device_minor);
  if (result >= 0)
    result = read_u32(message, record.flags);
  return result;
}

int parse_snapshot(sd_bus_message *message,
                   plainroot_storage_client_snapshot **output) {
  uint64_t revision = 0;
  int64_t captured_nanoseconds = 0;
  uint32_t flags = 0;
  uint32_t warning_count = 0;
  int result =
      sd_bus_message_read(message, "txuu", &revision, &captured_nanoseconds,
                          &flags, &warning_count);
  if (result <= 0)
    return result < 0 ? result : -EBADMSG;

  auto snapshot = std::make_unique<plainroot_storage_client_snapshot>();
  snapshot->info.struct_size = sizeof(snapshot->info);
  snapshot->info.flags = flags;
  snapshot->info.revision = revision;
  snapshot->info.captured_unix_nanoseconds = captured_nanoseconds;
  snapshot->info.warning_count = warning_count;

  try {
    result = read_records(message, "ayayayayu", snapshot->drives, read_drive);
    if (result >= 0)
      result = read_records(message, "ayayayaytuuu", snapshot->block_devices,
                            read_block);
    if (result >= 0)
      result =
          read_records(message, "ayayayayayu", snapshot->volumes, read_volume);
    if (result >= 0)
      result =
          read_records(message, "ayayayayttuuu", snapshot->mounts, read_mount);
  } catch (const std::bad_alloc &) {
    return -ENOMEM;
  }
  if (result < 0)
    return result;
  result = sd_bus_message_at_end(message, 1);
  if (result <= 0)
    return result < 0 ? result : -EBADMSG;
  *output = snapshot.release();
  return 0;
}

plainroot_storage_result_v1 map_bus_error(const sd_bus_error *error,
                                          int *native_code) {
  if (native_code != nullptr)
    *native_code = EIO;
  if (error == nullptr || !sd_bus_error_is_set(error))
    return PLAINROOT_STORAGE_IO_ERROR;
  if (error->name == nullptr)
    return PLAINROOT_STORAGE_IO_ERROR;

  if (std::strcmp(error->name, "org.freedesktop.DBus.Error.NoMemory") == 0) {
    if (native_code != nullptr)
      *native_code = ENOMEM;
    return PLAINROOT_STORAGE_OUT_OF_MEMORY;
  }
  if (std::strcmp(error->name, "org.freedesktop.DBus.Error.AccessDenied") ==
          0 ||
      std::strcmp(error->name, "org.freedesktop.DBus.Error.PermissionDenied") ==
          0) {
    if (native_code != nullptr)
      *native_code = EACCES;
    return PLAINROOT_STORAGE_IO_ERROR;
  }
  if (std::strcmp(error->name, "org.freedesktop.DBus.Error.ServiceUnknown") ==
          0 ||
      std::strcmp(error->name, "org.freedesktop.DBus.Error.NameHasNoOwner") ==
          0 ||
      std::strcmp(error->name, "org.freedesktop.DBus.Error.NoReply") == 0 ||
      std::strcmp(error->name, "org.plainroot.Storaged.Error.NotReady") == 0) {
    if (native_code != nullptr)
      *native_code = ENOENT;
    return PLAINROOT_STORAGE_NOT_READY;
  }
  if (std::strcmp(error->name, "org.freedesktop.DBus.Error.InvalidArgs") == 0) {
    if (native_code != nullptr)
      *native_code = EINVAL;
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  if (std::strcmp(error->name, "org.plainroot.Storaged.Error.Busy") == 0) {
    if (native_code != nullptr)
      *native_code = EBUSY;
    return PLAINROOT_STORAGE_BUSY;
  }
  if (std::strcmp(error->name, "org.plainroot.Storaged.Error.NotFound") == 0) {
    if (native_code != nullptr)
      *native_code = ENOENT;
    return PLAINROOT_STORAGE_NOT_FOUND;
  }
  if (std::strcmp(error->name, "org.plainroot.Storaged.Error.TooLate") == 0) {
    if (native_code != nullptr)
      *native_code = EALREADY;
    return PLAINROOT_STORAGE_TOO_LATE;
  }
  return PLAINROOT_STORAGE_IO_ERROR;
}

plainroot_storage_result_v1 map_operation_bus_error(const sd_bus_error *error,
                                                    int *native_code) {
  if (error != nullptr && error->name != nullptr &&
      (std::strcmp(error->name, "org.freedesktop.DBus.Error.AccessDenied") ==
           0 ||
       std::strcmp(error->name,
                   "org.freedesktop.DBus.Error.PermissionDenied") == 0)) {
    if (native_code != nullptr)
      *native_code = EACCES;
    return PLAINROOT_STORAGE_PERMISSION_DENIED;
  }
  return map_bus_error(error, native_code);
}

void signal_eventfd(int fd) {
  const uint64_t value = 1;
  ssize_t result;
  do {
    result = write(fd, &value, sizeof(value));
  } while (result < 0 && errno == EINTR);
}

void drain_eventfd(int fd) {
  uint64_t value = 0;
  for (;;) {
    ssize_t result;
    do {
      result = read(fd, &value, sizeof(value));
    } while (result < 0 && errno == EINTR);
    if (result == static_cast<ssize_t>(sizeof(value)))
      continue;
    return;
  }
}

bool prepare_output(const void *output, uint32_t struct_size,
                    size_t expected_size) {
  return output != nullptr && struct_size >= expected_size;
}

} // namespace

namespace {

enum class OperationRequestKind : uint32_t {
  mount = PLAINROOT_STORAGE_CLIENT_OPERATION_MOUNT_REQUEST,
  unmount = PLAINROOT_STORAGE_CLIENT_OPERATION_UNMOUNT_REQUEST,
  get = PLAINROOT_STORAGE_CLIENT_OPERATION_GET_REQUEST,
  cancel = PLAINROOT_STORAGE_CLIENT_OPERATION_CANCEL_REQUEST,
};

uint32_t operation_kind_for_request(OperationRequestKind kind) {
  if (kind == OperationRequestKind::mount)
    return PLAINROOT_STORAGE_OPERATION_MOUNT;
  if (kind == OperationRequestKind::unmount)
    return PLAINROOT_STORAGE_OPERATION_UNMOUNT;
  return PLAINROOT_STORAGE_OPERATION_UNKNOWN;
}

struct OperationCommand {
  uint64_t request_id = 0;
  OperationRequestKind kind = OperationRequestKind::mount;
  std::string object_id;
  bool read_only = false;
};

struct OwnedOperationEvent {
  uint32_t type = PLAINROOT_STORAGE_CLIENT_OPERATION_REQUEST_COMPLETED;
  OperationRequestKind request_kind = OperationRequestKind::mount;
  uint32_t operation_kind = PLAINROOT_STORAGE_OPERATION_UNKNOWN;
  uint32_t operation_state = PLAINROOT_STORAGE_OPERATION_ACCEPTED;
  uint32_t operation_error = PLAINROOT_STORAGE_OPERATION_ERROR_NONE;
  plainroot_storage_result_v1 result = PLAINROOT_STORAGE_OK;
  int32_t native_code = 0;
  uint64_t request_id = 0;
  uint64_t object_revision = 0;
  std::string operation_id;
  std::string object_id;
};

struct PendingOperationRequest {
  ::plainroot_storage_client *client = nullptr;
  OperationCommand command;
  sd_bus_slot *slot = nullptr;
};

} // namespace

struct plainroot_storage_client {
  std::thread::id owner_thread = std::this_thread::get_id();
  uint32_t bus_kind = PLAINROOT_STORAGE_CLIENT_SYSTEM_BUS;
  int notification_fd = -1;
  int worker_wakeup_fd = -1;
  std::atomic<bool> stopping{false};
  std::thread worker;
  mutable std::mutex mutex;
  bool worker_running = true;
  uint32_t requested_flags = PLAINROOT_STORAGE_CHANGE_RESCAN;
  uint32_t pending_change_flags = 0;
  plainroot_storage_result_v1 pending_error = PLAINROOT_STORAGE_OK;
  int pending_native_error = 0;
  plainroot_storage_client_snapshot *latest_snapshot = nullptr;
  plainroot_storage_client_operation_callback_v1 operation_callback = nullptr;
  void *operation_callback_user_data = nullptr;
  uint64_t next_operation_request_id = 1;
  std::deque<OperationCommand> queued_operation_commands;
  std::deque<OwnedOperationEvent> pending_operation_completions;
  std::unordered_map<std::string, OwnedOperationEvent>
      pending_operation_statuses;

  /* The following state is owned by the worker thread. */
  sd_bus *bus = nullptr;
  uint64_t latest_announced_revision = 0;
  uint64_t service_generation = 0;
  uint64_t request_generation = 0;
  uint64_t latest_snapshot_generation = 0;
  uint32_t worker_pending_flags = 0;
  bool snapshot_in_flight = false;
  std::unordered_map<uint64_t, std::unique_ptr<PendingOperationRequest>>
      in_flight_operation_requests;
  std::unordered_set<std::string> known_operation_ids;
  std::unordered_map<std::string, OwnedOperationEvent>
      operation_statuses_before_start_reply;
};

namespace {

void report_error(plainroot_storage_client *client,
                  plainroot_storage_result_v1 result, int native_code) {
  {
    std::lock_guard lock(client->mutex);
    if (client->stopping.load(std::memory_order_relaxed))
      return;
    client->pending_error = result;
    client->pending_native_error = native_code;
  }
  signal_eventfd(client->notification_fd);
}

void publish_snapshot(plainroot_storage_client *client,
                      plainroot_storage_client_snapshot *snapshot,
                      uint32_t change_flags) {
  plainroot_storage_client_snapshot *previous = nullptr;
  {
    std::lock_guard lock(client->mutex);
    if (client->stopping.load(std::memory_order_relaxed)) {
      plainroot_storage_client_snapshot_release_v1(snapshot);
      return;
    }
    if (client->latest_snapshot != nullptr &&
        client->latest_snapshot_generation == client->service_generation &&
        snapshot->info.revision < client->latest_snapshot->info.revision) {
      plainroot_storage_client_snapshot_release_v1(snapshot);
      return;
    }
    previous = client->latest_snapshot;
    client->latest_snapshot = snapshot;
    client->latest_snapshot_generation = client->service_generation;
    client->pending_change_flags |= change_flags;
    client->pending_error = PLAINROOT_STORAGE_OK;
    client->pending_native_error = 0;
  }
  plainroot_storage_client_snapshot_release_v1(previous);
  signal_eventfd(client->notification_fd);
}

uint32_t take_requested_flags(plainroot_storage_client *client) {
  std::lock_guard lock(client->mutex);
  const uint32_t flags = client->requested_flags;
  client->requested_flags = 0;
  return flags;
}

int request_snapshot_async(plainroot_storage_client *client);

int on_snapshot_reply(sd_bus_message *reply, void *userdata,
                      sd_bus_error *return_error) {
  auto &client = *static_cast<plainroot_storage_client *>(userdata);
  client.snapshot_in_flight = false;
  const bool service_changed =
      client.request_generation != client.service_generation;

  const sd_bus_error *message_error =
      reply != nullptr ? sd_bus_message_get_error(reply) : nullptr;
  if ((return_error != nullptr && sd_bus_error_is_set(return_error)) ||
      (message_error != nullptr && sd_bus_error_is_set(message_error))) {
    const sd_bus_error *error =
        return_error != nullptr && sd_bus_error_is_set(return_error)
            ? return_error
            : message_error;
    int native_code = 0;
    const auto result = map_bus_error(error, &native_code);
    if (service_changed)
      client.worker_pending_flags |= PLAINROOT_STORAGE_CHANGE_RESCAN;
    else
      client.worker_pending_flags = 0;
    report_error(&client, result, native_code);
    return 1;
  }
  if (reply == nullptr) {
    if (service_changed)
      client.worker_pending_flags |= PLAINROOT_STORAGE_CHANGE_RESCAN;
    else
      client.worker_pending_flags = 0;
    report_error(&client, PLAINROOT_STORAGE_IO_ERROR, EIO);
    return 1;
  }

  plainroot_storage_client_snapshot *snapshot = nullptr;
  int result = 0;
  try {
    result = parse_snapshot(reply, &snapshot);
  } catch (const std::bad_alloc &) {
    result = -ENOMEM;
  }
  if (result < 0) {
    if (service_changed)
      client.worker_pending_flags |= PLAINROOT_STORAGE_CHANGE_RESCAN;
    else
      client.worker_pending_flags = 0;
    report_error(&client,
                 result == -ENOMEM ? PLAINROOT_STORAGE_OUT_OF_MEMORY
                                   : PLAINROOT_STORAGE_IO_ERROR,
                 -result);
    return 1;
  }

  if (service_changed) {
    plainroot_storage_client_snapshot_release_v1(snapshot);
    client.worker_pending_flags |= PLAINROOT_STORAGE_CHANGE_RESCAN;
    return 1;
  }

  if (snapshot->info.revision < client.latest_announced_revision) {
    plainroot_storage_client_snapshot_release_v1(snapshot);
    client.worker_pending_flags |= PLAINROOT_STORAGE_CHANGE_RESCAN;
    (void)request_snapshot_async(&client);
    return 1;
  }

  uint32_t change_flags = client.worker_pending_flags;
  if (change_flags == 0)
    change_flags = PLAINROOT_STORAGE_CHANGE_RESCAN;
  client.worker_pending_flags = 0;
  publish_snapshot(&client, snapshot, change_flags);
  return 1;
}

int request_snapshot_async(plainroot_storage_client *client) {
  if (client->snapshot_in_flight)
    return 0;
  const int result = sd_bus_call_method_async(
      client->bus, nullptr, kBusName, kObjectPath, kInterface, "GetSnapshot",
      on_snapshot_reply, client, "");
  if (result < 0) {
    client->worker_pending_flags = 0;
    int native_code = -result;
    report_error(client,
                 result == -ENOMEM ? PLAINROOT_STORAGE_OUT_OF_MEMORY
                                   : PLAINROOT_STORAGE_IO_ERROR,
                 native_code);
    return result;
  }
  client->snapshot_in_flight = true;
  client->request_generation = client->service_generation;
  return 0;
}

int on_snapshot_changed(sd_bus_message *message, void *userdata,
                        sd_bus_error *) {
  auto &client = *static_cast<plainroot_storage_client *>(userdata);
  uint64_t revision = 0;
  uint32_t flags = 0;
  const int result = sd_bus_message_read(message, "tu", &revision, &flags);
  if (result <= 0)
    return result < 0 ? result : 0;
  client.latest_announced_revision =
      std::max(client.latest_announced_revision, revision);
  client.worker_pending_flags |= flags;
  if (!client.snapshot_in_flight)
    (void)request_snapshot_async(&client);
  return 1;
}

int on_name_owner_changed(sd_bus_message *message, void *userdata,
                          sd_bus_error *) {
  auto &client = *static_cast<plainroot_storage_client *>(userdata);
  const char *name = nullptr;
  const char *old_owner = nullptr;
  const char *new_owner = nullptr;
  const int result =
      sd_bus_message_read(message, "sss", &name, &old_owner, &new_owner);
  (void)old_owner;
  if (result <= 0)
    return result < 0 ? result : 0;
  if (name == nullptr || old_owner == nullptr || new_owner == nullptr ||
      std::strcmp(name, kBusName) != 0 ||
      (old_owner[0] == '\0' && new_owner[0] == '\0'))
    return 0;
  ++client.service_generation;
  client.latest_announced_revision = 0;
  client.known_operation_ids.clear();
  client.operation_statuses_before_start_reply.clear();
  {
    std::lock_guard lock(client.mutex);
    client.pending_operation_statuses.clear();
    if (old_owner[0] != '\0')
      client.pending_change_flags = 0;
  }
  if (old_owner[0] != '\0')
    report_error(&client, PLAINROOT_STORAGE_NOT_READY, ENOENT);
  if (new_owner[0] == '\0') {
    client.worker_pending_flags = 0;
  } else {
    client.worker_pending_flags |= PLAINROOT_STORAGE_CHANGE_RESCAN;
    if (!client.snapshot_in_flight)
      (void)request_snapshot_async(&client);
  }
  return 1;
}

void queue_operation_completion(plainroot_storage_client *client,
                                OwnedOperationEvent event) {
  try {
    {
      std::lock_guard lock(client->mutex);
      if (client->stopping.load(std::memory_order_relaxed))
        return;
      client->pending_operation_completions.push_back(std::move(event));
    }
    signal_eventfd(client->notification_fd);
  } catch (const std::bad_alloc &) {
    report_error(client, PLAINROOT_STORAGE_OUT_OF_MEMORY, ENOMEM);
  }
}

void queue_operation_status(plainroot_storage_client *client,
                            OwnedOperationEvent event) {
  try {
    {
      std::lock_guard lock(client->mutex);
      if (client->stopping.load(std::memory_order_relaxed))
        return;
      constexpr size_t kMaximumQueuedOperationStatuses = 256;
      if (!client->pending_operation_statuses.contains(event.operation_id) &&
          client->pending_operation_statuses.size() >=
              kMaximumQueuedOperationStatuses) {
        client->pending_error = PLAINROOT_STORAGE_IO_ERROR;
        client->pending_native_error = ENOBUFS;
      } else {
        std::string operation_id = event.operation_id;
        client->pending_operation_statuses.insert_or_assign(
            std::move(operation_id), std::move(event));
      }
    }
    signal_eventfd(client->notification_fd);
  } catch (const std::bad_alloc &) {
    report_error(client, PLAINROOT_STORAGE_OUT_OF_MEMORY, ENOMEM);
  }
}

int on_operation_changed(sd_bus_message *message, void *userdata,
                         sd_bus_error *) {
  auto &client = *static_cast<plainroot_storage_client *>(userdata);
  OwnedOperationEvent event{};
  event.type = PLAINROOT_STORAGE_CLIENT_OPERATION_STATUS_CHANGED;
  event.result = PLAINROOT_STORAGE_OK;
  int result = read_bytes(message, event.operation_id);
  if (result >= 0)
    result = read_bytes(message, event.object_id);
  if (result >= 0)
    result = read_u32(message, event.operation_kind);
  if (result >= 0)
    result = read_u32(message, event.operation_state);
  if (result >= 0)
    result = read_u32(message, event.operation_error);
  if (result >= 0)
    result = read_u64(message, event.object_revision);
  if (result < 0 || event.operation_id.empty() ||
      event.operation_kind > PLAINROOT_STORAGE_OPERATION_UNMOUNT ||
      event.operation_state > PLAINROOT_STORAGE_OPERATION_INDETERMINATE ||
      event.operation_error >
          PLAINROOT_STORAGE_OPERATION_ERROR_MOUNTPOINT_UNAVAILABLE)
    return 0;

  if (client.known_operation_ids.contains(event.operation_id)) {
    const std::string operation_id = event.operation_id;
    const bool terminal =
        event.operation_state >= PLAINROOT_STORAGE_OPERATION_SUCCEEDED;
    queue_operation_status(&client, std::move(event));
    if (terminal)
      client.known_operation_ids.erase(operation_id);
    return 1;
  }

  try {
    if (client.operation_statuses_before_start_reply.size() < 128 ||
        client.operation_statuses_before_start_reply.contains(
            event.operation_id)) {
      std::string operation_id = event.operation_id;
      client.operation_statuses_before_start_reply.insert_or_assign(
          std::move(operation_id), std::move(event));
    } else {
      report_error(&client, PLAINROOT_STORAGE_IO_ERROR, ENOBUFS);
    }
  } catch (const std::bad_alloc &) {
    report_error(&client, PLAINROOT_STORAGE_OUT_OF_MEMORY, ENOMEM);
  }
  return 1;
}

const char *operation_method(OperationRequestKind kind);
int on_operation_reply(sd_bus_message *reply, void *userdata,
                       sd_bus_error *return_error);

void send_operation_command(plainroot_storage_client *client,
                           OperationCommand command) {
  const uint64_t request_id = command.request_id;
  const OperationRequestKind request_kind = command.kind;
  sd_bus_message *message = nullptr;
  std::unique_ptr<PendingOperationRequest> pending_request;
  try {
    pending_request = std::make_unique<PendingOperationRequest>();
    pending_request->client = client;
    pending_request->command = std::move(command);
    const char *method = operation_method(pending_request->command.kind);
    int result = method == nullptr
                     ? -EINVAL
                     : sd_bus_message_new_method_call(
                           client->bus, &message, kBusName, kObjectPath,
                           kInterface, method);
    if (result >= 0) {
      result = sd_bus_message_append_array(
          message, SD_BUS_TYPE_BYTE,
          pending_request->command.object_id.data(),
          pending_request->command.object_id.size());
    }
    if (result >= 0 &&
        pending_request->command.kind == OperationRequestKind::mount)
      result = sd_bus_message_append(
          message, "b", pending_request->command.read_only ? 1 : 0);
    if (result < 0) {
      OwnedOperationEvent event{};
      event.request_id = pending_request->command.request_id;
      event.request_kind = pending_request->command.kind;
      event.operation_kind =
          operation_kind_for_request(pending_request->command.kind);
      event.result = result == -ENOMEM ? PLAINROOT_STORAGE_OUT_OF_MEMORY
                                       : PLAINROOT_STORAGE_IO_ERROR;
      event.native_code = -result;
      queue_operation_completion(client, std::move(event));
      sd_bus_message_unref(message);
      return;
    }

    auto *userdata = pending_request.get();
    client->in_flight_operation_requests.emplace(request_id,
                                                  std::move(pending_request));
    auto &stored = *client->in_flight_operation_requests.at(request_id);
    result = sd_bus_call_async(client->bus, &stored.slot, message,
                               on_operation_reply, userdata, 0);
    sd_bus_message_unref(message);
    if (result < 0) {
      OwnedOperationEvent event{};
      event.request_id = request_id;
      event.request_kind = stored.command.kind;
      event.operation_kind = operation_kind_for_request(stored.command.kind);
      event.result = result == -ENOMEM ? PLAINROOT_STORAGE_OUT_OF_MEMORY
                                       : PLAINROOT_STORAGE_IO_ERROR;
      event.native_code = -result;
      sd_bus_slot_unref(stored.slot);
      stored.slot = nullptr;
      client->in_flight_operation_requests.erase(request_id);
      queue_operation_completion(client, std::move(event));
    }
  } catch (const std::bad_alloc &) {
    sd_bus_message_unref(message);
    OwnedOperationEvent event{};
    event.request_id = request_id;
    event.request_kind = request_kind;
    event.operation_kind = operation_kind_for_request(request_kind);
    event.result = PLAINROOT_STORAGE_OUT_OF_MEMORY;
    event.native_code = ENOMEM;
    queue_operation_completion(client, std::move(event));
  }
}

void process_operation_commands(plainroot_storage_client *client) {
  std::deque<OperationCommand> commands;
  {
    std::lock_guard lock(client->mutex);
    commands.swap(client->queued_operation_commands);
  }
  for (auto &command : commands)
    send_operation_command(client, std::move(command));
}

void fail_worker_operation_requests(plainroot_storage_client *client,
                                    plainroot_storage_result_v1 result,
                                    int native_code) {
  if (client->stopping.load(std::memory_order_relaxed))
    return;
  std::deque<OperationCommand> queued;
  {
    std::lock_guard lock(client->mutex);
    queued.swap(client->queued_operation_commands);
  }
  for (const auto &command : queued) {
    OwnedOperationEvent event{};
    event.request_id = command.request_id;
    event.request_kind = command.kind;
    event.operation_kind = operation_kind_for_request(command.kind);
    event.result = result;
    event.native_code = native_code;
    queue_operation_completion(client, std::move(event));
  }
  for (const auto &[request_id, pending] :
       client->in_flight_operation_requests) {
    OwnedOperationEvent event{};
    event.request_id = request_id;
    event.request_kind = pending->command.kind;
    event.operation_kind =
        operation_kind_for_request(pending->command.kind);
    event.result = result;
    event.native_code = native_code;
    queue_operation_completion(client, std::move(event));
    sd_bus_slot_unref(pending->slot);
  }
  client->in_flight_operation_requests.clear();
}

const char *operation_method(OperationRequestKind kind) {
  switch (kind) {
  case OperationRequestKind::mount:
    return "MountVolume";
  case OperationRequestKind::unmount:
    return "UnmountMount";
  case OperationRequestKind::get:
    return "GetOperation";
  case OperationRequestKind::cancel:
    return "CancelOperation";
  }
  return nullptr;
}

int on_operation_reply(sd_bus_message *reply, void *userdata,
                       sd_bus_error *return_error) {
  auto *pending_request = static_cast<PendingOperationRequest *>(userdata);
  auto &client = *pending_request->client;
  const uint64_t request_id = pending_request->command.request_id;
  const auto pending = client.in_flight_operation_requests.find(request_id);
  if (pending == client.in_flight_operation_requests.end())
    return 1;

  OwnedOperationEvent event{};
  event.type = PLAINROOT_STORAGE_CLIENT_OPERATION_REQUEST_COMPLETED;
  event.request_kind = pending_request->command.kind;
  event.operation_kind =
      operation_kind_for_request(pending_request->command.kind);
  event.request_id = request_id;
  int parse_result = 0;
  try {
    if (event.request_kind == OperationRequestKind::mount ||
        event.request_kind == OperationRequestKind::unmount) {
      event.object_id = pending_request->command.object_id;
      event.operation_kind =
          event.request_kind == OperationRequestKind::mount
              ? PLAINROOT_STORAGE_OPERATION_MOUNT
              : PLAINROOT_STORAGE_OPERATION_UNMOUNT;
    } else {
      event.operation_id = pending_request->command.object_id;
    }

    const sd_bus_error *message_error =
        reply != nullptr ? sd_bus_message_get_error(reply) : nullptr;
    if ((return_error != nullptr && sd_bus_error_is_set(return_error)) ||
        (message_error != nullptr && sd_bus_error_is_set(message_error))) {
      const sd_bus_error *error =
          return_error != nullptr && sd_bus_error_is_set(return_error)
              ? return_error
              : message_error;
      event.result = map_operation_bus_error(error, &event.native_code);
    } else if (reply == nullptr) {
      event.result = PLAINROOT_STORAGE_IO_ERROR;
      event.native_code = EIO;
    } else if (event.request_kind == OperationRequestKind::mount ||
               event.request_kind == OperationRequestKind::unmount) {
      parse_result = read_bytes(reply, event.operation_id);
      if (parse_result >= 0 && event.operation_id.empty())
        parse_result = -EBADMSG;
      if (parse_result < 0) {
        event.result = parse_result == -ENOMEM
                           ? PLAINROOT_STORAGE_OUT_OF_MEMORY
                           : PLAINROOT_STORAGE_IO_ERROR;
        event.native_code = -parse_result;
      }
    } else if (event.request_kind == OperationRequestKind::get) {
      parse_result = sd_bus_message_read(
          reply, "uuut", &event.operation_kind, &event.operation_state,
          &event.operation_error, &event.object_revision);
      if (parse_result <= 0 ||
          event.operation_kind > PLAINROOT_STORAGE_OPERATION_UNMOUNT ||
          event.operation_state >
              PLAINROOT_STORAGE_OPERATION_INDETERMINATE ||
          event.operation_error >
              PLAINROOT_STORAGE_OPERATION_ERROR_MOUNTPOINT_UNAVAILABLE) {
        event.result = PLAINROOT_STORAGE_IO_ERROR;
        event.native_code = parse_result < 0 ? -parse_result : EBADMSG;
      }
    }
  } catch (const std::bad_alloc &) {
    event.result = PLAINROOT_STORAGE_OUT_OF_MEMORY;
    event.native_code = ENOMEM;
  }

  if ((event.request_kind == OperationRequestKind::mount ||
       event.request_kind == OperationRequestKind::unmount) &&
      event.result == PLAINROOT_STORAGE_OK && !event.operation_id.empty()) {
    try {
      const std::string operation_id = event.operation_id;
      client.known_operation_ids.insert(operation_id);
      queue_operation_completion(&client, std::move(event));
      auto status =
          client.operation_statuses_before_start_reply.find(operation_id);
      if (status != client.operation_statuses_before_start_reply.end()) {
        const bool terminal =
            status->second.operation_state >=
            PLAINROOT_STORAGE_OPERATION_SUCCEEDED;
        queue_operation_status(&client, std::move(status->second));
        client.operation_statuses_before_start_reply.erase(status);
        if (terminal)
          client.known_operation_ids.erase(operation_id);
      }
    } catch (const std::bad_alloc &) {
      OwnedOperationEvent failed{};
      failed.request_kind = pending_request->command.kind;
      failed.request_id = request_id;
      failed.result = PLAINROOT_STORAGE_OUT_OF_MEMORY;
      failed.native_code = ENOMEM;
      queue_operation_completion(&client, std::move(failed));
    }
  } else {
    queue_operation_completion(&client, std::move(event));
  }

  sd_bus_slot_unref(pending_request->slot);
  client.in_flight_operation_requests.erase(pending);
  return 1;
}

int poll_timeout_ms(sd_bus *bus) {
  uint64_t deadline = UINT64_MAX;
  int result = sd_bus_get_timeout(bus, &deadline);
  if (result < 0 || deadline == UINT64_MAX)
    return -1;
  timespec now{};
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
    return -1;
  const uint64_t now_usec = static_cast<uint64_t>(now.tv_sec) * 1000000U +
                            static_cast<uint64_t>(now.tv_nsec) / 1000U;
  if (deadline <= now_usec)
    return 0;
  const uint64_t remaining = deadline - now_usec;
  const uint64_t rounded_msec = (remaining + 999U) / 1000U;
  return static_cast<int>(std::min<uint64_t>(
      rounded_msec, static_cast<uint64_t>(std::numeric_limits<int>::max())));
}

void set_worker_stopped(plainroot_storage_client *client) {
  std::deque<OperationCommand> queued;
  {
    std::lock_guard lock(client->mutex);
    client->worker_running = false;
    queued.swap(client->queued_operation_commands);
  }
  for (const auto &command : queued) {
    OwnedOperationEvent event{};
    event.request_id = command.request_id;
    event.request_kind = command.kind;
    event.operation_kind = operation_kind_for_request(command.kind);
    event.result = PLAINROOT_STORAGE_IO_ERROR;
    event.native_code = EPIPE;
    queue_operation_completion(client, std::move(event));
  }
}

void worker_main(plainroot_storage_client *client) {
  int result = client->bus_kind == PLAINROOT_STORAGE_CLIENT_SESSION_BUS
                   ? sd_bus_open_user(&client->bus)
                   : sd_bus_open_system(&client->bus);
  if (result < 0) {
    client->worker_pending_flags = 0;
    report_error(client,
                 result == -ENOMEM ? PLAINROOT_STORAGE_OUT_OF_MEMORY
                                   : PLAINROOT_STORAGE_IO_ERROR,
                 -result);
    fail_worker_operation_requests(
        client,
        result == -ENOMEM ? PLAINROOT_STORAGE_OUT_OF_MEMORY
                          : PLAINROOT_STORAGE_IO_ERROR,
        -result);
    set_worker_stopped(client);
    return;
  }

  sd_bus_slot *snapshot_slot = nullptr;
  sd_bus_slot *owner_slot = nullptr;
  sd_bus_slot *operation_slot = nullptr;
  result = sd_bus_add_match(
      client->bus, &snapshot_slot,
      "type='signal',sender='org.plainroot.Storaged',"
      "path='/org/plainroot/Storaged',interface='org.plainroot.Storaged1',"
      "member='SnapshotChanged'",
      on_snapshot_changed, client);
  if (result >= 0)
    result = sd_bus_add_match(
        client->bus, &owner_slot,
        "type='signal',sender='org.freedesktop.DBus',"
        "path='/org/freedesktop/DBus',interface='org.freedesktop.DBus',"
        "member='NameOwnerChanged',arg0='org.plainroot.Storaged'",
        on_name_owner_changed, client);
  if (result >= 0)
    result = sd_bus_add_match(
        client->bus, &operation_slot,
        "type='signal',sender='org.plainroot.Storaged',"
        "path='/org/plainroot/Storaged',interface='org.plainroot.Storaged1',"
        "member='OperationChanged'",
        on_operation_changed, client);
  if (result < 0) {
    report_error(client,
                 result == -ENOMEM ? PLAINROOT_STORAGE_OUT_OF_MEMORY
                                   : PLAINROOT_STORAGE_IO_ERROR,
                 -result);
    sd_bus_slot_unref(snapshot_slot);
    sd_bus_slot_unref(owner_slot);
    sd_bus_slot_unref(operation_slot);
    sd_bus_flush_close_unref(client->bus);
    client->bus = nullptr;
    fail_worker_operation_requests(
        client,
        result == -ENOMEM ? PLAINROOT_STORAGE_OUT_OF_MEMORY
                          : PLAINROOT_STORAGE_IO_ERROR,
        -result);
    set_worker_stopped(client);
    return;
  }

  while (!client->stopping.load(std::memory_order_relaxed)) {
    do {
      result = sd_bus_process(client->bus, nullptr);
    } while (result > 0);
    if (result < 0) {
      report_error(client, PLAINROOT_STORAGE_IO_ERROR, -result);
      break;
    }

    client->worker_pending_flags |= take_requested_flags(client);
    if (client->worker_pending_flags != 0 && !client->snapshot_in_flight)
      (void)request_snapshot_async(client);
    process_operation_commands(client);

    const int bus_fd = sd_bus_get_fd(client->bus);
    const int bus_events = sd_bus_get_events(client->bus);
    if (bus_fd < 0 || bus_events < 0) {
      const int error = bus_fd < 0 ? bus_fd : bus_events;
      report_error(client, PLAINROOT_STORAGE_IO_ERROR, -error);
      break;
    }

    std::array<pollfd, 2> descriptors{{
        {bus_fd, static_cast<short>(bus_events), 0},
        {client->worker_wakeup_fd, POLLIN, 0},
    }};
    do {
      result = poll(descriptors.data(), descriptors.size(),
                    poll_timeout_ms(client->bus));
    } while (result < 0 && errno == EINTR &&
             !client->stopping.load(std::memory_order_relaxed));
    if (result < 0) {
      if (errno == EINTR && client->stopping.load(std::memory_order_relaxed))
        break;
      report_error(client, PLAINROOT_STORAGE_IO_ERROR, errno);
      break;
    }
    if ((descriptors[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      report_error(client, PLAINROOT_STORAGE_IO_ERROR, EIO);
      break;
    }
    if ((descriptors[1].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      report_error(client, PLAINROOT_STORAGE_IO_ERROR, EIO);
      break;
    }
    if ((descriptors[1].revents & POLLIN) != 0)
      drain_eventfd(client->worker_wakeup_fd);
  }

  fail_worker_operation_requests(client, PLAINROOT_STORAGE_IO_ERROR, EIO);
  client->in_flight_operation_requests.clear();
  sd_bus_slot_unref(snapshot_slot);
  sd_bus_slot_unref(owner_slot);
  sd_bus_slot_unref(operation_slot);
  sd_bus_flush_close_unref(client->bus);
  client->bus = nullptr;
  set_worker_stopped(client);
}

bool valid_client(const plainroot_storage_client *client) {
  return client != nullptr;
}

bool valid_snapshot_output(const void *output, uint32_t size, size_t expected) {
  return prepare_output(output, size, expected);
}

plainroot_storage_result_v1 enqueue_operation_command(
    plainroot_storage_client *client, OperationRequestKind kind,
    plainroot_storage_bytes_v1 object_id, int read_only,
    uint64_t *request_id, plainroot_storage_error_v1 *error) {
  if (request_id != nullptr)
    *request_id = 0;
  if (!valid_client(client) || request_id == nullptr || object_id.data == nullptr ||
      object_id.size == 0 || object_id.size > 64 ||
      std::memchr(object_id.data, '\0', object_id.size) != nullptr) {
    set_error(error, EINVAL);
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  if (kind == OperationRequestKind::mount && read_only != 0 && read_only != 1) {
    set_error(error, EINVAL);
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }

  OperationCommand command{};
  command.kind = kind;
  command.read_only = read_only != 0;
  try {
    command.object_id.assign(object_id.data, object_id.size);
  } catch (const std::bad_alloc &) {
    set_error(error, ENOMEM);
    return PLAINROOT_STORAGE_OUT_OF_MEMORY;
  }
  {
    std::lock_guard lock(client->mutex);
    if (client->stopping.load(std::memory_order_relaxed) ||
        !client->worker_running) {
      set_error(error, ESHUTDOWN);
      return PLAINROOT_STORAGE_SHUTTING_DOWN;
    }
    constexpr size_t kMaximumQueuedOperationCommands = 128;
    if (client->queued_operation_commands.size() >=
        kMaximumQueuedOperationCommands) {
      set_error(error, EBUSY);
      return PLAINROOT_STORAGE_BUSY;
    }
    if (client->next_operation_request_id == 0 ||
        client->next_operation_request_id == UINT64_MAX) {
      set_error(error, EOVERFLOW);
      return PLAINROOT_STORAGE_IO_ERROR;
    }
    command.request_id = client->next_operation_request_id;
    try {
      client->queued_operation_commands.push_back(std::move(command));
    } catch (const std::bad_alloc &) {
      set_error(error, ENOMEM);
      return PLAINROOT_STORAGE_OUT_OF_MEMORY;
    }
    ++client->next_operation_request_id;
    *request_id = client->queued_operation_commands.back().request_id;
  }
  signal_eventfd(client->worker_wakeup_fd);
  set_error(error, 0);
  return PLAINROOT_STORAGE_OK;
}

} // namespace

extern "C" {

plainroot_storage_result_v1 plainroot_storage_client_create_v1(
    const plainroot_storage_client_options_v1 *options,
    plainroot_storage_client **output, plainroot_storage_error_v1 *error) {
  if (output == nullptr) {
    set_error(error, EINVAL);
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  *output = nullptr;
  if (error != nullptr && error->struct_size >= sizeof(*error))
    error->native_code = 0;

  uint32_t bus_kind = PLAINROOT_STORAGE_CLIENT_SYSTEM_BUS;
  if (options != nullptr) {
    if (options->struct_size < sizeof(*options) ||
        (options->bus != PLAINROOT_STORAGE_CLIENT_SYSTEM_BUS &&
         options->bus != PLAINROOT_STORAGE_CLIENT_SESSION_BUS)) {
      set_error(error, EINVAL);
      return PLAINROOT_STORAGE_INVALID_ARGUMENT;
    }
    bus_kind = options->bus;
  }

  std::unique_ptr<plainroot_storage_client> client(
      new (std::nothrow) plainroot_storage_client());
  if (client == nullptr) {
    set_error(error, ENOMEM);
    return PLAINROOT_STORAGE_OUT_OF_MEMORY;
  }
  client->bus_kind = bus_kind;
  client->notification_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (client->notification_fd < 0) {
    set_error(error, errno);
    return errno == ENOMEM ? PLAINROOT_STORAGE_OUT_OF_MEMORY
                           : PLAINROOT_STORAGE_IO_ERROR;
  }
  client->worker_wakeup_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (client->worker_wakeup_fd < 0) {
    const int native_error = errno;
    close(client->notification_fd);
    client->notification_fd = -1;
    set_error(error, native_error);
    return native_error == ENOMEM ? PLAINROOT_STORAGE_OUT_OF_MEMORY
                                  : PLAINROOT_STORAGE_IO_ERROR;
  }
  try {
    client->worker = std::thread(worker_main, client.get());
  } catch (const std::bad_alloc &) {
    close(client->worker_wakeup_fd);
    close(client->notification_fd);
    client->worker_wakeup_fd = -1;
    client->notification_fd = -1;
    set_error(error, ENOMEM);
    return PLAINROOT_STORAGE_OUT_OF_MEMORY;
  } catch (...) {
    close(client->worker_wakeup_fd);
    close(client->notification_fd);
    client->worker_wakeup_fd = -1;
    client->notification_fd = -1;
    set_error(error, EAGAIN);
    return PLAINROOT_STORAGE_IO_ERROR;
  }
  *output = client.release();
  return PLAINROOT_STORAGE_OK;
}

int plainroot_storage_client_notification_fd_v1(
    const plainroot_storage_client *client) {
  return valid_client(client) ? client->notification_fd : -1;
}

plainroot_storage_result_v1 plainroot_storage_client_request_snapshot_v1(
    plainroot_storage_client *client, plainroot_storage_error_v1 *error) {
  if (!valid_client(client)) {
    set_error(error, EINVAL);
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  {
    std::lock_guard lock(client->mutex);
    if (client->stopping.load(std::memory_order_relaxed) ||
        !client->worker_running) {
      set_error(error, ESHUTDOWN);
      return PLAINROOT_STORAGE_SHUTTING_DOWN;
    }
    client->requested_flags |= PLAINROOT_STORAGE_CHANGE_RESCAN;
  }
  signal_eventfd(client->worker_wakeup_fd);
  set_error(error, 0);
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1 plainroot_storage_client_dispatch_v1(
    plainroot_storage_client *client,
    plainroot_storage_client_snapshot_callback_v1 callback, void *user_data,
    size_t *dispatched, plainroot_storage_error_v1 *error) {
  if (!valid_client(client)) {
    set_error(error, EINVAL);
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  if (std::this_thread::get_id() != client->owner_thread) {
    set_error(error, EPERM);
    return PLAINROOT_STORAGE_WRONG_THREAD;
  }
  if (dispatched != nullptr)
    *dispatched = 0;
  if (error != nullptr && error->struct_size >= sizeof(*error))
    error->native_code = 0;

  drain_eventfd(client->notification_fd);
  plainroot_storage_client_snapshot *snapshot = nullptr;
  uint32_t change_flags = 0;
  plainroot_storage_client_operation_callback_v1 operation_callback = nullptr;
  void *operation_user_data = nullptr;
  std::deque<OwnedOperationEvent> operation_completions;
  std::unordered_map<std::string, OwnedOperationEvent> operation_statuses;
  plainroot_storage_result_v1 result = PLAINROOT_STORAGE_OK;
  int native_code = 0;
  bool deferred_error = false;
  {
    std::lock_guard lock(client->mutex);
    if (client->pending_change_flags != 0 &&
        client->latest_snapshot != nullptr) {
      change_flags = client->pending_change_flags;
      client->pending_change_flags = 0;
      snapshot = client->latest_snapshot;
      plainroot_storage_client_snapshot_retain_v1(snapshot);
      deferred_error = client->pending_error != PLAINROOT_STORAGE_OK;
      if (deferred_error) {
        result = PLAINROOT_STORAGE_OK;
      } else {
        client->pending_native_error = 0;
      }
    } else {
      result = client->pending_error;
      native_code = client->pending_native_error;
      client->pending_error = PLAINROOT_STORAGE_OK;
      client->pending_native_error = 0;
    }
    operation_callback = client->operation_callback;
    operation_user_data = client->operation_callback_user_data;
    if (operation_callback != nullptr) {
      operation_completions.swap(client->pending_operation_completions);
      operation_statuses.swap(client->pending_operation_statuses);
    } else if (!client->pending_operation_completions.empty() ||
               !client->pending_operation_statuses.empty()) {
      deferred_error = true;
    }
  }
  if (deferred_error)
    signal_eventfd(client->notification_fd);
  size_t callbacks_dispatched = 0;
  if (snapshot != nullptr && callback != nullptr) {
    callback(snapshot, change_flags, user_data);
    ++callbacks_dispatched;
  }
  plainroot_storage_client_snapshot_release_v1(snapshot);

  const auto dispatch_operation_event = [&](const OwnedOperationEvent &owned) {
    plainroot_storage_client_operation_event_v1 event{};
    event.struct_size = sizeof(event);
    event.type = owned.type;
    event.request_kind = static_cast<uint32_t>(owned.request_kind);
    event.operation_kind = owned.operation_kind;
    event.operation_state = owned.operation_state;
    event.operation_error = owned.operation_error;
    event.result = owned.result;
    event.native_code = owned.native_code;
    event.request_id = owned.request_id;
    event.object_revision = owned.object_revision;
    event.operation_id = bytes(owned.operation_id);
    event.object_id = bytes(owned.object_id);
    operation_callback(&event, operation_user_data);
    ++callbacks_dispatched;
  };
  if (operation_callback != nullptr) {
    for (const auto &event : operation_completions)
      dispatch_operation_event(event);
    for (const auto &[id, event] : operation_statuses) {
      (void)id;
      dispatch_operation_event(event);
    }
  }
  if (dispatched != nullptr)
    *dispatched = callbacks_dispatched;
  if (result != PLAINROOT_STORAGE_OK) {
    set_error(error, native_code);
    return result;
  }
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1
plainroot_storage_client_set_operation_callback_v1(
    plainroot_storage_client *client,
    plainroot_storage_client_operation_callback_v1 callback,
    void *user_data, plainroot_storage_error_v1 *error) {
  if (!valid_client(client)) {
    set_error(error, EINVAL);
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  if (std::this_thread::get_id() != client->owner_thread) {
    set_error(error, EPERM);
    return PLAINROOT_STORAGE_WRONG_THREAD;
  }
  bool pending = false;
  {
    std::lock_guard lock(client->mutex);
    if (client->stopping.load(std::memory_order_relaxed)) {
      set_error(error, ESHUTDOWN);
      return PLAINROOT_STORAGE_SHUTTING_DOWN;
    }
    client->operation_callback = callback;
    client->operation_callback_user_data = user_data;
    pending = !client->pending_operation_completions.empty() ||
              !client->pending_operation_statuses.empty();
  }
  if (callback != nullptr && pending)
    signal_eventfd(client->notification_fd);
  set_error(error, 0);
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1 plainroot_storage_client_mount_volume_v1(
    plainroot_storage_client *client, plainroot_storage_bytes_v1 volume_id,
    int read_only, uint64_t *request_id,
    plainroot_storage_error_v1 *error) {
  return enqueue_operation_command(client, OperationRequestKind::mount,
                                   volume_id, read_only, request_id, error);
}

plainroot_storage_result_v1 plainroot_storage_client_unmount_mount_v1(
    plainroot_storage_client *client, plainroot_storage_bytes_v1 mount_id,
    uint64_t *request_id, plainroot_storage_error_v1 *error) {
  return enqueue_operation_command(client, OperationRequestKind::unmount,
                                   mount_id, 0, request_id, error);
}

plainroot_storage_result_v1 plainroot_storage_client_get_operation_v1(
    plainroot_storage_client *client,
    plainroot_storage_bytes_v1 operation_id, uint64_t *request_id,
    plainroot_storage_error_v1 *error) {
  return enqueue_operation_command(client, OperationRequestKind::get,
                                   operation_id, 0, request_id, error);
}

plainroot_storage_result_v1 plainroot_storage_client_cancel_operation_v1(
    plainroot_storage_client *client,
    plainroot_storage_bytes_v1 operation_id, uint64_t *request_id,
    plainroot_storage_error_v1 *error) {
  return enqueue_operation_command(client, OperationRequestKind::cancel,
                                   operation_id, 0, request_id, error);
}

plainroot_storage_result_v1 plainroot_storage_client_get_snapshot_v1(
    plainroot_storage_client *client,
    plainroot_storage_client_snapshot **output,
    plainroot_storage_error_v1 *error) {
  if (output == nullptr || !valid_client(client)) {
    set_error(error, EINVAL);
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  *output = nullptr;
  std::lock_guard lock(client->mutex);
  if (client->latest_snapshot == nullptr) {
    set_error(error, 0);
    return PLAINROOT_STORAGE_NOT_READY;
  }
  *output = client->latest_snapshot;
  plainroot_storage_client_snapshot_retain_v1(*output);
  set_error(error, 0);
  return PLAINROOT_STORAGE_OK;
}

void plainroot_storage_client_destroy_v1(plainroot_storage_client *client) {
  if (client == nullptr)
    return;
  client->stopping.store(true, std::memory_order_relaxed);
  signal_eventfd(client->worker_wakeup_fd);
  if (client->worker.joinable())
    client->worker.join();
  close(client->worker_wakeup_fd);
  close(client->notification_fd);
  plainroot_storage_client_snapshot_release_v1(client->latest_snapshot);
  delete client;
}

void plainroot_storage_client_snapshot_retain_v1(
    plainroot_storage_client_snapshot *snapshot) {
  if (snapshot != nullptr)
    snapshot->references.fetch_add(1, std::memory_order_relaxed);
}

void plainroot_storage_client_snapshot_release_v1(
    plainroot_storage_client_snapshot *snapshot) {
  if (snapshot != nullptr &&
      snapshot->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete snapshot;
}

plainroot_storage_result_v1 plainroot_storage_client_snapshot_get_info_v1(
    const plainroot_storage_client_snapshot *snapshot,
    plainroot_storage_snapshot_info_v1 *output) {
  if (snapshot == nullptr || output == nullptr ||
      output->struct_size < sizeof(*output))
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  *output = snapshot->info;
  return PLAINROOT_STORAGE_OK;
}

size_t plainroot_storage_client_snapshot_drive_count_v1(
    const plainroot_storage_client_snapshot *snapshot) {
  return snapshot == nullptr ? 0 : snapshot->drives.size();
}

size_t plainroot_storage_client_snapshot_block_device_count_v1(
    const plainroot_storage_client_snapshot *snapshot) {
  return snapshot == nullptr ? 0 : snapshot->block_devices.size();
}

size_t plainroot_storage_client_snapshot_volume_count_v1(
    const plainroot_storage_client_snapshot *snapshot) {
  return snapshot == nullptr ? 0 : snapshot->volumes.size();
}

size_t plainroot_storage_client_snapshot_mount_count_v1(
    const plainroot_storage_client_snapshot *snapshot) {
  return snapshot == nullptr ? 0 : snapshot->mounts.size();
}

plainroot_storage_result_v1 plainroot_storage_client_snapshot_get_drive_v1(
    const plainroot_storage_client_snapshot *snapshot, size_t index,
    plainroot_storage_drive_v1 *output) {
  if (snapshot == nullptr ||
      !valid_snapshot_output(output,
                             output == nullptr ? 0 : output->struct_size,
                             sizeof(*output)) ||
      index >= snapshot->drives.size())
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  const uint32_t caller_size = output->struct_size;
  const auto &drive = snapshot->drives[index];
  *output = {};
  output->struct_size = caller_size;
  output->flags = drive.flags;
  output->id = bytes(drive.id);
  output->sysfs_path = bytes(drive.sysfs_path);
  output->vendor = bytes(drive.vendor);
  output->model = bytes(drive.model);
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1
plainroot_storage_client_snapshot_get_block_device_v1(
    const plainroot_storage_client_snapshot *snapshot, size_t index,
    plainroot_storage_block_device_v1 *output) {
  if (snapshot == nullptr ||
      !valid_snapshot_output(output,
                             output == nullptr ? 0 : output->struct_size,
                             sizeof(*output)) ||
      index >= snapshot->block_devices.size())
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  const uint32_t caller_size = output->struct_size;
  const auto &block = snapshot->block_devices[index];
  *output = {};
  output->struct_size = caller_size;
  output->flags = block.flags;
  output->id = bytes(block.id);
  output->drive_id = bytes(block.drive_id);
  output->device_node = bytes(block.device_node);
  output->sysfs_path = bytes(block.sysfs_path);
  output->size_bytes = block.size_bytes;
  output->device_major = block.device_major;
  output->device_minor = block.device_minor;
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1 plainroot_storage_client_snapshot_get_volume_v1(
    const plainroot_storage_client_snapshot *snapshot, size_t index,
    plainroot_storage_volume_v1 *output) {
  if (snapshot == nullptr ||
      !valid_snapshot_output(output,
                             output == nullptr ? 0 : output->struct_size,
                             sizeof(*output)) ||
      index >= snapshot->volumes.size())
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  const uint32_t caller_size = output->struct_size;
  const auto &volume = snapshot->volumes[index];
  *output = {};
  output->struct_size = caller_size;
  output->flags = volume.flags;
  output->id = bytes(volume.id);
  output->block_device_id = bytes(volume.block_device_id);
  output->filesystem_type = bytes(volume.filesystem_type);
  output->filesystem_uuid = bytes(volume.filesystem_uuid);
  output->label = bytes(volume.label);
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1 plainroot_storage_client_snapshot_get_mount_v1(
    const plainroot_storage_client_snapshot *snapshot, size_t index,
    plainroot_storage_mount_v1 *output) {
  if (snapshot == nullptr ||
      !valid_snapshot_output(output,
                             output == nullptr ? 0 : output->struct_size,
                             sizeof(*output)) ||
      index >= snapshot->mounts.size())
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  const uint32_t caller_size = output->struct_size;
  const auto &mount = snapshot->mounts[index];
  *output = {};
  output->struct_size = caller_size;
  output->flags = mount.flags;
  output->id = bytes(mount.id);
  output->source = bytes(mount.source);
  output->target = bytes(mount.target);
  output->filesystem_type = bytes(mount.filesystem_type);
  output->mount_id = mount.mount_id;
  output->parent_mount_id = mount.parent_mount_id;
  output->device_major = mount.device_major;
  output->device_minor = mount.device_minor;
  return PLAINROOT_STORAGE_OK;
}

} // extern "C"
