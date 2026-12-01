#include <plainroot/storage/network_client.h>

#include <systemd/sd-bus.h>

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <time.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

constexpr char kBusName[] = "org.plainroot.Networkd";
constexpr char kObjectPath[] = "/org/plainroot/Networkd";
constexpr char kInterface[] = "org.plainroot.Networkd1";
constexpr size_t kMaximumQueuedRequests = 128;
constexpr size_t kMaximumQueuedEvents = 1024;
constexpr size_t kIdentifierLength = 32;

struct MountRecord {
  std::string id;
  std::string path;
  std::string host;
  std::string username;
  std::string remote_path;
};

struct OwnedEvent {
  uint32_t type = PLAINROOT_STORAGE_NETWORK_EVENT_REQUEST_COMPLETED;
  uint32_t request_kind = 0;
  uint32_t operation_kind = 0;
  uint32_t operation_state = 0;
  uint32_t operation_error = 0;
  plainroot_storage_result_v1 result = PLAINROOT_STORAGE_OK;
  int32_t native_code = 0;
  uint64_t request_id = 0;
  uint64_t mount_revision = 0;
  std::string operation_id;
  std::string mount_id;
  std::string mount_path;
};

enum class RequestKind : uint32_t {
  connect = PLAINROOT_STORAGE_NETWORK_REQUEST_CONNECT,
  disconnect = PLAINROOT_STORAGE_NETWORK_REQUEST_DISCONNECT,
  get_operation = PLAINROOT_STORAGE_NETWORK_REQUEST_GET_OPERATION,
  cancel_operation = PLAINROOT_STORAGE_NETWORK_REQUEST_CANCEL_OPERATION,
  get_mounts = PLAINROOT_STORAGE_NETWORK_REQUEST_GET_MOUNTS,
};

struct Request {
  uint64_t id = 0;
  RequestKind kind = RequestKind::get_mounts;
  std::string host;
  std::string username;
  uint16_t port = 22;
  std::string remote_path;
  std::string object_id;
  bool internal = false;
};

struct PendingCall {
  plainroot_storage_network_client *client = nullptr;
  Request request;
  sd_bus_slot *slot = nullptr;
  uint64_t service_generation = 0;
};

} // namespace

struct plainroot_storage_network_mount_snapshot {
  std::atomic<uint32_t> references{1};
  uint64_t revision = 0;
  std::vector<MountRecord> mounts;
};

struct plainroot_storage_network_client {
  std::thread::id owner_thread = std::this_thread::get_id();
  int notification_fd = -1;
  int worker_wakeup_fd = -1;
  std::atomic<bool> stopping{false};
  std::thread worker;
  mutable std::mutex mutex;
  bool worker_running = true;
  uint64_t next_request_id = 1;
  std::deque<Request> queued_requests;
  std::deque<OwnedEvent> pending_events;
  std::unordered_map<std::string, OwnedEvent> pending_operation_statuses;
  bool pending_mounts_event = false;
  uint64_t pending_mounts_revision = 0;
  plainroot_storage_network_mount_snapshot *latest_mounts = nullptr;

  /* Bus state is private to the worker thread. */
  sd_bus *bus = nullptr;
  sd_bus_slot *operation_slot = nullptr;
  sd_bus_slot *mounts_slot = nullptr;
  sd_bus_slot *owner_slot = nullptr;
  std::unordered_map<PendingCall *, std::unique_ptr<PendingCall>> in_flight;
  uint64_t service_generation = 0;
  bool refresh_requested = false;
};

namespace {

plainroot_storage_bytes_v1 borrowed_bytes(const std::string &value) {
  return {value.empty() ? nullptr : value.data(), value.size()};
}

void set_error(plainroot_storage_error_v1 *error, int native_code) {
  if (error != nullptr && error->struct_size >= sizeof(*error))
    error->native_code = native_code;
}

void signal_eventfd(int fd) {
  if (fd < 0)
    return;
  const uint64_t value = 1;
  ssize_t result;
  do {
    result = write(fd, &value, sizeof(value));
  } while (result < 0 && errno == EINTR);
}

void drain_eventfd(int fd) {
  if (fd < 0)
    return;
  uint64_t value = 0;
  for (;;) {
    const ssize_t result = read(fd, &value, sizeof(value));
    if (result == static_cast<ssize_t>(sizeof(value)))
      continue;
    if (result < 0 && errno == EINTR)
      continue;
    return;
  }
}

void enqueue_event(plainroot_storage_network_client *client, OwnedEvent event) {
  if (client == nullptr || client->stopping.load(std::memory_order_relaxed))
    return;
  {
    std::lock_guard lock(client->mutex);
    if (client->pending_events.size() >= kMaximumQueuedEvents) {
      const auto status = std::find_if(
          client->pending_events.begin(), client->pending_events.end(),
          [](const OwnedEvent &queued) {
            return queued.type ==
                   PLAINROOT_STORAGE_NETWORK_EVENT_OPERATION_CHANGED;
          });
      if (status != client->pending_events.end())
        client->pending_events.erase(status);
      else if (event.type != PLAINROOT_STORAGE_NETWORK_EVENT_REQUEST_COMPLETED)
        return;
    }
    try {
      client->pending_events.push_back(std::move(event));
    } catch (...) {
      return;
    }
  }
  signal_eventfd(client->notification_fd);
}

void enqueue_status(plainroot_storage_network_client *client,
                    OwnedEvent event) {
  if (client == nullptr || event.operation_id.empty() ||
      client->stopping.load(std::memory_order_relaxed))
    return;
  {
    std::lock_guard lock(client->mutex);
    try {
      client->pending_operation_statuses.insert_or_assign(event.operation_id,
                                                          std::move(event));
    } catch (...) {
      return;
    }
  }
  signal_eventfd(client->notification_fd);
}

void report_error(plainroot_storage_network_client *client,
                  plainroot_storage_result_v1 result, int native_code) {
  OwnedEvent event{};
  event.type = PLAINROOT_STORAGE_NETWORK_EVENT_ERROR;
  event.result = result;
  event.native_code = native_code;
  enqueue_event(client, std::move(event));
}

bool valid_identifier(plainroot_storage_bytes_v1 identifier) {
  if (identifier.data == nullptr || identifier.size != kIdentifierLength ||
      std::memchr(identifier.data, '\0', identifier.size) != nullptr)
    return false;
  return std::all_of(
      identifier.data, identifier.data + identifier.size, [](char value) {
        return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
      });
}

plainroot_storage_result_v1 map_bus_error(const sd_bus_error *error,
                                          int *native_code) {
  if (native_code != nullptr)
    *native_code = EIO;
  if (error == nullptr || error->name == nullptr)
    return PLAINROOT_STORAGE_IO_ERROR;
  const std::string_view name(error->name);
  if (name.ends_with(".InvalidRequest")) {
    if (native_code != nullptr)
      *native_code = EINVAL;
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  if (name.ends_with(".AccessDenied")) {
    if (native_code != nullptr)
      *native_code = EACCES;
    return PLAINROOT_STORAGE_PERMISSION_DENIED;
  }
  if (name.ends_with(".Busy")) {
    if (native_code != nullptr)
      *native_code = EBUSY;
    return PLAINROOT_STORAGE_BUSY;
  }
  if (name.ends_with(".NotFound")) {
    if (native_code != nullptr)
      *native_code = ENOENT;
    return PLAINROOT_STORAGE_NOT_FOUND;
  }
  if (name.ends_with(".NotCancellable")) {
    if (native_code != nullptr)
      *native_code = EALREADY;
    return PLAINROOT_STORAGE_TOO_LATE;
  }
  if (name.ends_with(".DependencyUnavailable")) {
    if (native_code != nullptr)
      *native_code = ENOSYS;
    return PLAINROOT_STORAGE_NOT_SUPPORTED;
  }
  if (name.ends_with(".FuseUnavailable")) {
    if (native_code != nullptr)
      *native_code = ENODEV;
    return PLAINROOT_STORAGE_NOT_SUPPORTED;
  }
  if (name == "org.freedesktop.DBus.Error.ServiceUnknown" ||
      name == "org.freedesktop.DBus.Error.NameHasNoOwner" ||
      name == "org.freedesktop.DBus.Error.NoReply") {
    if (native_code != nullptr)
      *native_code = ENOENT;
    return PLAINROOT_STORAGE_NOT_READY;
  }
  if (name == "org.freedesktop.DBus.Error.NoMemory") {
    if (native_code != nullptr)
      *native_code = ENOMEM;
    return PLAINROOT_STORAGE_OUT_OF_MEMORY;
  }
  return PLAINROOT_STORAGE_IO_ERROR;
}

int parse_mount_snapshot(sd_bus_message *message,
                         plainroot_storage_network_mount_snapshot **output) {
  if (message == nullptr || output == nullptr)
    return -EINVAL;
  try {
    auto snapshot =
        std::make_unique<plainroot_storage_network_mount_snapshot>();
    int result = sd_bus_message_read(message, "t", &snapshot->revision);
    if (result <= 0)
      return result < 0 ? result : -EBADMSG;
    result =
        sd_bus_message_enter_container(message, SD_BUS_TYPE_ARRAY, "(sssss)");
    if (result <= 0)
      return result < 0 ? result : -EBADMSG;
    for (;;) {
      result =
          sd_bus_message_enter_container(message, SD_BUS_TYPE_STRUCT, "sssss");
      if (result < 0)
        return result;
      if (result == 0)
        break;
      const char *id = nullptr;
      const char *path = nullptr;
      const char *host = nullptr;
      const char *username = nullptr;
      const char *remote_path = nullptr;
      result = sd_bus_message_read(message, "sssss", &id, &path, &host,
                                   &username, &remote_path);
      if (result <= 0 || id == nullptr || path == nullptr || host == nullptr ||
          username == nullptr || remote_path == nullptr)
        return result < 0 ? result : -EBADMSG;
      MountRecord mount{};
      mount.id = id;
      mount.path = path;
      mount.host = host;
      mount.username = username;
      mount.remote_path = remote_path;
      snapshot->mounts.push_back(std::move(mount));
      result = sd_bus_message_exit_container(message);
      if (result < 0)
        return result;
    }
    result = sd_bus_message_exit_container(message);
    if (result < 0)
      return result;
    result = sd_bus_message_at_end(message, 1);
    if (result <= 0)
      return result < 0 ? result : -EBADMSG;
    *output = snapshot.release();
    return 0;
  } catch (const std::bad_alloc &) {
    return -ENOMEM;
  } catch (...) {
    return -EIO;
  }
}

void publish_mounts(plainroot_storage_network_client *client,
                    plainroot_storage_network_mount_snapshot *snapshot,
                    uint64_t request_id, bool internal) {
  plainroot_storage_network_mount_snapshot *previous = nullptr;
  {
    std::lock_guard lock(client->mutex);
    if (client->stopping.load(std::memory_order_relaxed)) {
      plainroot_storage_network_mount_snapshot_release_v1(snapshot);
      return;
    }
    previous = client->latest_mounts;
    client->latest_mounts = snapshot;
    client->pending_mounts_event = true;
    client->pending_mounts_revision = snapshot->revision;
    if (!internal) {
      OwnedEvent completed{};
      completed.type = PLAINROOT_STORAGE_NETWORK_EVENT_REQUEST_COMPLETED;
      completed.request_kind = PLAINROOT_STORAGE_NETWORK_REQUEST_GET_MOUNTS;
      completed.request_id = request_id;
      completed.mount_revision = snapshot->revision;
      try {
        client->pending_events.push_back(std::move(completed));
      } catch (...) {
        client->latest_mounts = previous;
        plainroot_storage_network_mount_snapshot_release_v1(snapshot);
        return;
      }
    }
  }
  plainroot_storage_network_mount_snapshot_release_v1(previous);
  signal_eventfd(client->notification_fd);
}

void complete_request(plainroot_storage_network_client *client,
                      const Request &request,
                      plainroot_storage_result_v1 result, int native_code,
                      OwnedEvent event = {}) {
  if (request.internal) {
    if (result != PLAINROOT_STORAGE_OK)
      report_error(client, result, native_code);
    return;
  }
  event.type = PLAINROOT_STORAGE_NETWORK_EVENT_REQUEST_COMPLETED;
  event.request_kind = static_cast<uint32_t>(request.kind);
  event.request_id = request.id;
  event.result = result;
  event.native_code = native_code;
  enqueue_event(client, std::move(event));
}

int start_request(plainroot_storage_network_client *client, Request request);

int on_method_reply(sd_bus_message *reply, void *userdata,
                    sd_bus_error *return_error) {
  auto *pending = static_cast<PendingCall *>(userdata);
  if (pending == nullptr || pending->client == nullptr)
    return 1;
  auto *client = pending->client;
  const Request &request = pending->request;
  pending->slot = sd_bus_slot_unref(pending->slot);

  if (pending->service_generation != client->service_generation) {
    if (request.internal)
      client->refresh_requested = true;
    else
      complete_request(client, request, PLAINROOT_STORAGE_NOT_READY, ENOENT);
    client->in_flight.erase(pending);
    return 1;
  }

  const sd_bus_error *error =
      return_error != nullptr && sd_bus_error_is_set(return_error)
          ? return_error
          : (reply != nullptr ? sd_bus_message_get_error(reply) : nullptr);
  if (reply == nullptr || error != nullptr) {
    int native_code = EIO;
    const auto result = map_bus_error(error, &native_code);
    complete_request(client, request, result, native_code);
    client->in_flight.erase(pending);
    return 1;
  }

  try {
    OwnedEvent event{};
    event.request_kind = static_cast<uint32_t>(request.kind);
    event.request_id = request.id;
    int result = 0;
    switch (request.kind) {
    case RequestKind::connect:
    case RequestKind::disconnect: {
      const char *operation_id = nullptr;
      result = sd_bus_message_read(reply, "s", &operation_id);
      if (result > 0 && operation_id != nullptr &&
          valid_identifier({operation_id, std::strlen(operation_id)})) {
        event.operation_id = operation_id;
        result = 0;
      } else if (result >= 0) {
        result = -EBADMSG;
      }
      if (result >= 0)
        complete_request(client, request, PLAINROOT_STORAGE_OK, 0,
                         std::move(event));
      else
        complete_request(client, request, PLAINROOT_STORAGE_IO_ERROR, -result);
      break;
    }
    case RequestKind::get_operation: {
      const char *mount_id = nullptr;
      const char *mount_path = nullptr;
      result = sd_bus_message_read(
          reply, "uuuss", &event.operation_kind, &event.operation_state,
          &event.operation_error, &mount_id, &mount_path);
      if (result > 0 && mount_id != nullptr && mount_path != nullptr) {
        event.operation_id = request.object_id;
        event.mount_id = mount_id;
        event.mount_path = mount_path;
        result = 0;
      } else if (result >= 0) {
        result = -EBADMSG;
      }
      if (result >= 0)
        complete_request(client, request, PLAINROOT_STORAGE_OK, 0,
                         std::move(event));
      else
        complete_request(client, request, PLAINROOT_STORAGE_IO_ERROR, -result);
      break;
    }
    case RequestKind::cancel_operation:
      complete_request(client, request, PLAINROOT_STORAGE_OK, 0,
                       std::move(event));
      break;
    case RequestKind::get_mounts: {
      plainroot_storage_network_mount_snapshot *snapshot = nullptr;
      result = parse_mount_snapshot(reply, &snapshot);
      if (result >= 0)
        publish_mounts(client, snapshot, request.id, request.internal);
      else
        complete_request(client, request,
                         result == -ENOMEM ? PLAINROOT_STORAGE_OUT_OF_MEMORY
                                           : PLAINROOT_STORAGE_IO_ERROR,
                         -result);
      break;
    }
    }
  } catch (const std::bad_alloc &) {
    complete_request(client, request, PLAINROOT_STORAGE_OUT_OF_MEMORY, ENOMEM);
  } catch (...) {
    complete_request(client, request, PLAINROOT_STORAGE_IO_ERROR, EIO);
  }
  client->in_flight.erase(pending);
  return 1;
}

int on_operation_changed(sd_bus_message *message, void *userdata,
                         sd_bus_error *) {
  auto *client = static_cast<plainroot_storage_network_client *>(userdata);
  if (client == nullptr)
    return 0;
  const char *operation_id = nullptr;
  const char *mount_id = nullptr;
  const char *mount_path = nullptr;
  OwnedEvent event{};
  event.type = PLAINROOT_STORAGE_NETWORK_EVENT_OPERATION_CHANGED;
  const int result = sd_bus_message_read(
      message, "ssuuus", &operation_id, &mount_id, &event.operation_kind,
      &event.operation_state, &event.operation_error, &mount_path);
  if (result <= 0 || operation_id == nullptr || mount_id == nullptr ||
      mount_path == nullptr)
    return result < 0 ? result : 0;
  if (!valid_identifier({operation_id, std::strlen(operation_id)}))
    return 0;
  try {
    event.operation_id = operation_id;
    event.mount_id = mount_id;
    event.mount_path = mount_path;
  } catch (...) {
    return -ENOMEM;
  }
  enqueue_status(client, std::move(event));
  return 1;
}

int on_mounts_changed(sd_bus_message *message, void *userdata, sd_bus_error *) {
  auto *client = static_cast<plainroot_storage_network_client *>(userdata);
  uint64_t revision = 0;
  const int result = sd_bus_message_read(message, "t", &revision);
  (void)revision;
  if (result <= 0)
    return result < 0 ? result : 0;
  client->refresh_requested = true;
  return 1;
}

int on_name_owner_changed(sd_bus_message *message, void *userdata,
                          sd_bus_error *) {
  auto *client = static_cast<plainroot_storage_network_client *>(userdata);
  const char *name = nullptr;
  const char *old_owner = nullptr;
  const char *new_owner = nullptr;
  const int result =
      sd_bus_message_read(message, "sss", &name, &old_owner, &new_owner);
  if (result <= 0 || name == nullptr || old_owner == nullptr ||
      new_owner == nullptr)
    return result < 0 ? result : 0;
  if (std::strcmp(name, kBusName) != 0 ||
      (old_owner[0] == '\0' && new_owner[0] == '\0'))
    return 0;
  ++client->service_generation;

  plainroot_storage_network_mount_snapshot *previous = nullptr;
  {
    std::lock_guard lock(client->mutex);
    previous = client->latest_mounts;
    client->latest_mounts = nullptr;
    client->pending_mounts_event = false;
    client->pending_mounts_revision = 0;
  }
  plainroot_storage_network_mount_snapshot_release_v1(previous);
  if (old_owner[0] != '\0')
    report_error(client, PLAINROOT_STORAGE_NOT_READY, ENOENT);
  if (new_owner[0] != '\0')
    client->refresh_requested = true;
  return 1;
}

int start_request(plainroot_storage_network_client *client, Request request) {
  const char *method = nullptr;
  switch (request.kind) {
  case RequestKind::connect:
    method = "ConnectSftp";
    break;
  case RequestKind::disconnect:
    method = "DisconnectSftp";
    break;
  case RequestKind::get_operation:
    method = "GetOperation";
    break;
  case RequestKind::cancel_operation:
    method = "CancelOperation";
    break;
  case RequestKind::get_mounts:
    method = "GetMounts";
    break;
  }
  sd_bus_message *message = nullptr;
  int result = sd_bus_message_new_method_call(client->bus, &message, kBusName,
                                              kObjectPath, kInterface, method);
  if (result >= 0) {
    switch (request.kind) {
    case RequestKind::connect:
      result = sd_bus_message_append(message, "ssqs", request.host.c_str(),
                                     request.username.c_str(), request.port,
                                     request.remote_path.c_str());
      break;
    case RequestKind::disconnect:
    case RequestKind::get_operation:
    case RequestKind::cancel_operation:
      result = sd_bus_message_append(message, "s", request.object_id.c_str());
      break;
    case RequestKind::get_mounts:
      break;
    }
  }
  if (result < 0) {
    sd_bus_message_unref(message);
    complete_request(client, request,
                     result == -ENOMEM ? PLAINROOT_STORAGE_OUT_OF_MEMORY
                                       : PLAINROOT_STORAGE_IO_ERROR,
                     -result);
    return result;
  }

  std::unique_ptr<PendingCall> pending;
  try {
    pending = std::make_unique<PendingCall>();
    pending->client = client;
    pending->request = std::move(request);
    pending->service_generation = client->service_generation;
  } catch (...) {
    sd_bus_message_unref(message);
    complete_request(client, request, PLAINROOT_STORAGE_OUT_OF_MEMORY, ENOMEM);
    return -ENOMEM;
  }
  PendingCall *raw = pending.get();
  result = sd_bus_call_async(client->bus, &raw->slot, message, on_method_reply,
                             raw, 30U * 1000000U);
  sd_bus_message_unref(message);
  if (result < 0) {
    raw->slot = sd_bus_slot_unref(raw->slot);
    complete_request(client, raw->request, PLAINROOT_STORAGE_IO_ERROR, -result);
    return result;
  }
  try {
    client->in_flight.emplace(raw, std::move(pending));
  } catch (...) {
    raw->slot = sd_bus_slot_unref(raw->slot);
    complete_request(client, raw->request, PLAINROOT_STORAGE_OUT_OF_MEMORY,
                     ENOMEM);
    return -ENOMEM;
  }
  return 0;
}

int process_bus(sd_bus *bus) {
  for (;;) {
    const int result = sd_bus_process(bus, nullptr);
    if (result <= 0)
      return result;
  }
}

uint64_t bus_timeout_usec(sd_bus *bus) {
  uint64_t deadline = UINT64_MAX;
  if (sd_bus_get_timeout(bus, &deadline) < 0 || deadline == UINT64_MAX)
    return 1000000U;
  timespec now{};
  if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
    return 1000000U;
  const uint64_t current = static_cast<uint64_t>(now.tv_sec) * 1000000U +
                           static_cast<uint64_t>(now.tv_nsec) / 1000U;
  return deadline <= current ? 0U
                             : std::min<uint64_t>(deadline - current, 1000000U);
}

bool dequeue_request(plainroot_storage_network_client *client,
                     Request *output) {
  std::lock_guard lock(client->mutex);
  if (client->queued_requests.empty())
    return false;
  *output = std::move(client->queued_requests.front());
  client->queued_requests.pop_front();
  return true;
}

void fail_worker_requests(plainroot_storage_network_client *client,
                          plainroot_storage_result_v1 result, int native_code) {
  std::deque<Request> queued;
  queued.swap(client->queued_requests);
  for (const auto &request : queued)
    complete_request(client, request, result, native_code);
  for (auto &[pending, owned] : client->in_flight) {
    (void)pending;
    complete_request(client, owned->request, result, native_code);
    owned->slot = sd_bus_slot_unref(owned->slot);
  }
  client->in_flight.clear();
}

void set_worker_stopped(plainroot_storage_network_client *client) {
  {
    std::lock_guard lock(client->mutex);
    client->worker_running = false;
  }
  signal_eventfd(client->notification_fd);
}

void network_worker(plainroot_storage_network_client *client) {
  int result = sd_bus_open_user(&client->bus);
  if (result >= 0)
    result = sd_bus_match_signal(client->bus, &client->operation_slot, kBusName,
                                 kObjectPath, kInterface, "OperationChanged",
                                 on_operation_changed, client);
  if (result >= 0)
    result = sd_bus_match_signal(client->bus, &client->mounts_slot, kBusName,
                                 kObjectPath, kInterface, "MountsChanged",
                                 on_mounts_changed, client);
  if (result >= 0)
    result = sd_bus_match_signal(
        client->bus, &client->owner_slot, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameOwnerChanged",
        on_name_owner_changed, client);
  if (result < 0) {
    report_error(client,
                 result == -ENOMEM ? PLAINROOT_STORAGE_OUT_OF_MEMORY
                                   : PLAINROOT_STORAGE_NOT_READY,
                 -result);
    fail_worker_requests(client, PLAINROOT_STORAGE_NOT_READY, -result);
    client->operation_slot = sd_bus_slot_unref(client->operation_slot);
    client->mounts_slot = sd_bus_slot_unref(client->mounts_slot);
    client->owner_slot = sd_bus_slot_unref(client->owner_slot);
    client->bus = sd_bus_flush_close_unref(client->bus);
    set_worker_stopped(client);
    return;
  }
  client->refresh_requested = true;

  while (!client->stopping.load(std::memory_order_relaxed)) {
    result = process_bus(client->bus);
    if (result < 0)
      break;

    if (client->refresh_requested) {
      client->refresh_requested = false;
      Request refresh{};
      refresh.kind = RequestKind::get_mounts;
      refresh.internal = true;
      (void)start_request(client, std::move(refresh));
    }

    Request request{};
    while (dequeue_request(client, &request))
      (void)start_request(client, std::move(request));

    const int bus_fd = sd_bus_get_fd(client->bus);
    const int bus_events = sd_bus_get_events(client->bus);
    if (bus_fd < 0 || bus_events < 0) {
      result = bus_fd < 0 ? bus_fd : bus_events;
      break;
    }
    pollfd descriptors[2] = {
        {bus_fd, static_cast<short>(bus_events), 0},
        {client->worker_wakeup_fd, POLLIN, 0},
    };
    const int timeout =
        static_cast<int>((bus_timeout_usec(client->bus) + 999U) / 1000U);
    const int polled = poll(descriptors, 2, timeout);
    if (polled < 0 && errno == EINTR)
      continue;
    if (polled < 0) {
      result = -errno;
      break;
    }
    if ((descriptors[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      result = -EIO;
      break;
    }
    if ((descriptors[1].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      result = -EIO;
      break;
    }
    if ((descriptors[1].revents & POLLIN) != 0)
      drain_eventfd(client->worker_wakeup_fd);
  }

  if (result < 0 && !client->stopping.load(std::memory_order_relaxed))
    report_error(client, PLAINROOT_STORAGE_IO_ERROR, -result);
  fail_worker_requests(client,
                       client->stopping.load(std::memory_order_relaxed)
                           ? PLAINROOT_STORAGE_SHUTTING_DOWN
                           : PLAINROOT_STORAGE_IO_ERROR,
                       result < 0 ? -result : ESHUTDOWN);
  client->operation_slot = sd_bus_slot_unref(client->operation_slot);
  client->mounts_slot = sd_bus_slot_unref(client->mounts_slot);
  client->owner_slot = sd_bus_slot_unref(client->owner_slot);
  client->bus = sd_bus_flush_close_unref(client->bus);
  set_worker_stopped(client);
}

plainroot_storage_result_v1
enqueue_request(plainroot_storage_network_client *client, Request request,
                uint64_t *request_id, plainroot_storage_error_v1 *error) {
  if (request_id != nullptr)
    *request_id = 0;
  if (client == nullptr || request_id == nullptr) {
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
    if (client->queued_requests.size() >= kMaximumQueuedRequests ||
        client->pending_events.size() >= kMaximumQueuedEvents) {
      set_error(error, EBUSY);
      return PLAINROOT_STORAGE_BUSY;
    }
    if (client->next_request_id == 0 || client->next_request_id == UINT64_MAX) {
      set_error(error, EOVERFLOW);
      return PLAINROOT_STORAGE_IO_ERROR;
    }
    request.id = client->next_request_id++;
    try {
      client->queued_requests.push_back(std::move(request));
    } catch (const std::bad_alloc &) {
      set_error(error, ENOMEM);
      return PLAINROOT_STORAGE_OUT_OF_MEMORY;
    }
    *request_id = client->next_request_id - 1U;
  }
  signal_eventfd(client->worker_wakeup_fd);
  set_error(error, 0);
  return PLAINROOT_STORAGE_OK;
}

bool valid_c_string(const char *value, size_t maximum, bool allow_empty) {
  if (value == nullptr)
    return false;
  const size_t length = strnlen(value, maximum + 1U);
  return length <= maximum && (allow_empty || length != 0U);
}

} // namespace

extern "C" {

plainroot_storage_result_v1 plainroot_storage_network_client_create_v1(
    plainroot_storage_network_client **output,
    plainroot_storage_error_v1 *error) {
  if (output == nullptr) {
    set_error(error, EINVAL);
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  *output = nullptr;
  auto *client = new (std::nothrow) plainroot_storage_network_client{};
  if (client == nullptr) {
    set_error(error, ENOMEM);
    return PLAINROOT_STORAGE_OUT_OF_MEMORY;
  }
  client->notification_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  client->worker_wakeup_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (client->notification_fd < 0 || client->worker_wakeup_fd < 0) {
    const int native_code = errno;
    if (client->notification_fd >= 0)
      close(client->notification_fd);
    if (client->worker_wakeup_fd >= 0)
      close(client->worker_wakeup_fd);
    delete client;
    set_error(error, native_code);
    return PLAINROOT_STORAGE_IO_ERROR;
  }
  try {
    client->worker = std::thread(network_worker, client);
  } catch (...) {
    close(client->notification_fd);
    close(client->worker_wakeup_fd);
    delete client;
    set_error(error, EAGAIN);
    return PLAINROOT_STORAGE_IO_ERROR;
  }
  *output = client;
  set_error(error, 0);
  return PLAINROOT_STORAGE_OK;
}

int plainroot_storage_network_client_notification_fd_v1(
    const plainroot_storage_network_client *client) {
  return client == nullptr ? -1 : client->notification_fd;
}

plainroot_storage_result_v1 plainroot_storage_network_client_connect_sftp_v1(
    plainroot_storage_network_client *client, const char *host,
    const char *username, uint16_t port, const char *remote_path,
    uint64_t *request_id, plainroot_storage_error_v1 *error) {
  if (!valid_c_string(host, 255, false) ||
      !valid_c_string(username, 64, true) ||
      !valid_c_string(remote_path, 4096, true) || port == 0U) {
    set_error(error, EINVAL);
    if (request_id != nullptr)
      *request_id = 0;
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  Request request{};
  request.kind = RequestKind::connect;
  try {
    request.host = host;
    request.username = username;
    request.remote_path = remote_path;
  } catch (...) {
    set_error(error, ENOMEM);
    return PLAINROOT_STORAGE_OUT_OF_MEMORY;
  }
  request.port = port;
  return enqueue_request(client, std::move(request), request_id, error);
}

plainroot_storage_result_v1 plainroot_storage_network_client_disconnect_v1(
    plainroot_storage_network_client *client,
    plainroot_storage_bytes_v1 mount_id, uint64_t *request_id,
    plainroot_storage_error_v1 *error) {
  if (!valid_identifier(mount_id)) {
    set_error(error, EINVAL);
    if (request_id != nullptr)
      *request_id = 0;
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  Request request{};
  request.kind = RequestKind::disconnect;
  try {
    request.object_id.assign(mount_id.data, mount_id.size);
  } catch (...) {
    set_error(error, ENOMEM);
    return PLAINROOT_STORAGE_OUT_OF_MEMORY;
  }
  return enqueue_request(client, std::move(request), request_id, error);
}

plainroot_storage_result_v1 plainroot_storage_network_client_get_operation_v1(
    plainroot_storage_network_client *client,
    plainroot_storage_bytes_v1 operation_id, uint64_t *request_id,
    plainroot_storage_error_v1 *error) {
  if (!valid_identifier(operation_id)) {
    set_error(error, EINVAL);
    if (request_id != nullptr)
      *request_id = 0;
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  Request request{};
  request.kind = RequestKind::get_operation;
  try {
    request.object_id.assign(operation_id.data, operation_id.size);
  } catch (...) {
    set_error(error, ENOMEM);
    return PLAINROOT_STORAGE_OUT_OF_MEMORY;
  }
  return enqueue_request(client, std::move(request), request_id, error);
}

plainroot_storage_result_v1
plainroot_storage_network_client_cancel_operation_v1(
    plainroot_storage_network_client *client,
    plainroot_storage_bytes_v1 operation_id, uint64_t *request_id,
    plainroot_storage_error_v1 *error) {
  if (!valid_identifier(operation_id)) {
    set_error(error, EINVAL);
    if (request_id != nullptr)
      *request_id = 0;
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  Request request{};
  request.kind = RequestKind::cancel_operation;
  try {
    request.object_id.assign(operation_id.data, operation_id.size);
  } catch (...) {
    set_error(error, ENOMEM);
    return PLAINROOT_STORAGE_OUT_OF_MEMORY;
  }
  return enqueue_request(client, std::move(request), request_id, error);
}

plainroot_storage_result_v1 plainroot_storage_network_client_request_mounts_v1(
    plainroot_storage_network_client *client, uint64_t *request_id,
    plainroot_storage_error_v1 *error) {
  Request request{};
  request.kind = RequestKind::get_mounts;
  return enqueue_request(client, std::move(request), request_id, error);
}

plainroot_storage_result_v1 plainroot_storage_network_client_dispatch_v1(
    plainroot_storage_network_client *client,
    plainroot_storage_network_callback_v1 callback, void *user_data,
    size_t *dispatched, plainroot_storage_error_v1 *error) {
  if (dispatched != nullptr)
    *dispatched = 0;
  if (client == nullptr || callback == nullptr) {
    set_error(error, EINVAL);
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  if (std::this_thread::get_id() != client->owner_thread) {
    set_error(error, EPERM);
    return PLAINROOT_STORAGE_WRONG_THREAD;
  }
  drain_eventfd(client->notification_fd);
  std::deque<OwnedEvent> events;
  std::unordered_map<std::string, OwnedEvent> statuses;
  bool mounts_changed = false;
  uint64_t revision = 0;
  {
    std::lock_guard lock(client->mutex);
    events.swap(client->pending_events);
    statuses.swap(client->pending_operation_statuses);
    mounts_changed = std::exchange(client->pending_mounts_event, false);
    revision = client->pending_mounts_revision;
  }

  size_t count = 0;
  const auto deliver = [&](const OwnedEvent &owned) {
    plainroot_storage_network_event_v1 event{};
    event.struct_size = sizeof(event);
    event.type = owned.type;
    event.request_kind = owned.request_kind;
    event.operation_kind = owned.operation_kind;
    event.operation_state = owned.operation_state;
    event.operation_error = owned.operation_error;
    event.result = owned.result;
    event.native_code = owned.native_code;
    event.request_id = owned.request_id;
    event.mount_revision = owned.mount_revision;
    event.operation_id = borrowed_bytes(owned.operation_id);
    event.mount_id = borrowed_bytes(owned.mount_id);
    event.mount_path = borrowed_bytes(owned.mount_path);
    callback(&event, user_data);
    ++count;
  };
  for (const auto &event : events)
    deliver(event);
  for (const auto &[id, event] : statuses) {
    (void)id;
    deliver(event);
  }
  if (mounts_changed) {
    OwnedEvent event{};
    event.type = PLAINROOT_STORAGE_NETWORK_EVENT_MOUNTS_CHANGED;
    event.mount_revision = revision;
    deliver(event);
  }
  if (dispatched != nullptr)
    *dispatched = count;
  set_error(error, 0);
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1 plainroot_storage_network_client_get_mounts_v1(
    plainroot_storage_network_client *client,
    plainroot_storage_network_mount_snapshot **output,
    plainroot_storage_error_v1 *error) {
  if (client == nullptr || output == nullptr) {
    set_error(error, EINVAL);
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  *output = nullptr;
  std::lock_guard lock(client->mutex);
  if (client->latest_mounts == nullptr) {
    set_error(error, 0);
    return PLAINROOT_STORAGE_NOT_READY;
  }
  *output = client->latest_mounts;
  plainroot_storage_network_mount_snapshot_retain_v1(*output);
  set_error(error, 0);
  return PLAINROOT_STORAGE_OK;
}

void plainroot_storage_network_mount_snapshot_retain_v1(
    plainroot_storage_network_mount_snapshot *snapshot) {
  if (snapshot != nullptr)
    snapshot->references.fetch_add(1, std::memory_order_relaxed);
}

void plainroot_storage_network_mount_snapshot_release_v1(
    plainroot_storage_network_mount_snapshot *snapshot) {
  if (snapshot != nullptr &&
      snapshot->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete snapshot;
}

uint64_t plainroot_storage_network_mount_snapshot_revision_v1(
    const plainroot_storage_network_mount_snapshot *snapshot) {
  return snapshot == nullptr ? 0 : snapshot->revision;
}

size_t plainroot_storage_network_mount_snapshot_count_v1(
    const plainroot_storage_network_mount_snapshot *snapshot) {
  return snapshot == nullptr ? 0 : snapshot->mounts.size();
}

plainroot_storage_result_v1 plainroot_storage_network_mount_snapshot_get_v1(
    const plainroot_storage_network_mount_snapshot *snapshot, size_t index,
    plainroot_storage_network_mount_v1 *output) {
  if (snapshot == nullptr || output == nullptr ||
      output->struct_size < sizeof(*output))
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  if (index >= snapshot->mounts.size())
    return PLAINROOT_STORAGE_NOT_FOUND;
  const auto &mount = snapshot->mounts[index];
  output->reserved = 0;
  output->id = borrowed_bytes(mount.id);
  output->path = borrowed_bytes(mount.path);
  output->host = borrowed_bytes(mount.host);
  output->username = borrowed_bytes(mount.username);
  output->remote_path = borrowed_bytes(mount.remote_path);
  return PLAINROOT_STORAGE_OK;
}

void plainroot_storage_network_client_destroy_v1(
    plainroot_storage_network_client *client) {
  if (client == nullptr)
    return;
  client->stopping.store(true, std::memory_order_relaxed);
  signal_eventfd(client->worker_wakeup_fd);
  if (client->worker.joinable())
    client->worker.join();
  plainroot_storage_network_mount_snapshot_release_v1(client->latest_mounts);
  if (client->notification_fd >= 0)
    close(client->notification_fd);
  if (client->worker_wakeup_fd >= 0)
    close(client->worker_wakeup_fd);
  delete client;
}

} // extern "C"
