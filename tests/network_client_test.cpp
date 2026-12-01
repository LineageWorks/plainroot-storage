#include <plainroot/storage/network_client.h>

#include <systemd/sd-bus-vtable.h>
#include <systemd/sd-bus.h>

#include <poll.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr char kBusName[] = "org.plainroot.Networkd";
constexpr char kObjectPath[] = "/org/plainroot/Networkd";
constexpr char kInterface[] = "org.plainroot.Networkd1";
constexpr char kConnectId[] = "11111111111111111111111111111111";
constexpr char kDisconnectId[] = "22222222222222222222222222222222";
constexpr char kMountId[] = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr char kMountPath[] =
    "/run/user/1000/plainroot/network/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

#define CHECK(expression)                                                      \
  do {                                                                         \
    if (!(expression)) {                                                       \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,          \
                   __LINE__, #expression);                                     \
      return false;                                                            \
    }                                                                          \
  } while (false)

struct MountRecord {
  std::string id;
  std::string path;
  std::string host;
  std::string username;
  std::string remote_path;
};

struct MockNetworkService {
  ~MockNetworkService();

  sd_bus *bus = nullptr;
  sd_bus_slot *object_slot = nullptr;
  std::thread worker;
  std::atomic<bool> stopping{false};
  std::mutex mutex;
  std::vector<MountRecord> mounts;
  uint64_t revision = 1;
  bool mounts_signal_pending = false;
  unsigned int connect_calls = 0;
  unsigned int disconnect_calls = 0;
  unsigned int operation_calls = 0;
  unsigned int cancel_calls = 0;
  unsigned int mounts_calls = 0;
  std::string host;
  std::string username;
  std::string remote_path;
  uint16_t port = 0;
};

struct SeenEvent {
  uint32_t type = 0;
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

struct EventLog {
  std::vector<SeenEvent> events;
  std::thread::id owner_thread = std::this_thread::get_id();
  bool callbacks_on_owner = true;
  bool event_structures_valid = true;
};

std::string copy_bytes(plainroot_storage_bytes_v1 bytes) {
  if (bytes.data == nullptr || bytes.size == 0U) return {};
  return {bytes.data, bytes.size};
}

void on_event(const plainroot_storage_network_event_v1 *event,
              void *user_data) {
  auto &log = *static_cast<EventLog *>(user_data);
  if (event == nullptr || event->struct_size < sizeof(*event)) {
    log.event_structures_valid = false;
    return;
  }
  log.callbacks_on_owner &= std::this_thread::get_id() == log.owner_thread;
  SeenEvent copied{};
  copied.type = event->type;
  copied.request_kind = event->request_kind;
  copied.operation_kind = event->operation_kind;
  copied.operation_state = event->operation_state;
  copied.operation_error = event->operation_error;
  copied.result = event->result;
  copied.native_code = event->native_code;
  copied.request_id = event->request_id;
  copied.mount_revision = event->mount_revision;
  copied.operation_id = copy_bytes(event->operation_id);
  copied.mount_id = copy_bytes(event->mount_id);
  copied.mount_path = copy_bytes(event->mount_path);
  log.events.push_back(std::move(copied));
}

bool has_event(const EventLog &log,
               const std::function<bool(const SeenEvent &)> &predicate) {
  for (const auto &event : log.events)
    if (predicate(event)) return true;
  return false;
}

bool pump_until(plainroot_storage_network_client *client, EventLog &log,
                const std::function<bool()> &predicate,
                std::chrono::milliseconds timeout =
                    std::chrono::milliseconds(2500)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  const int fd =
      plainroot_storage_network_client_notification_fd_v1(client);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) return true;
    pollfd descriptor{fd, POLLIN, 0};
    (void)poll(&descriptor, 1, 20);
    size_t dispatched = 0;
    plainroot_storage_error_v1 error{};
    const auto result = plainroot_storage_network_client_dispatch_v1(
        client, on_event, &log, &dispatched, &error);
    if (result != PLAINROOT_STORAGE_OK) return false;
  }
  return predicate();
}

int get_mounts(sd_bus_message *call, void *userdata, sd_bus_error *) {
  auto &service = *static_cast<MockNetworkService *>(userdata);
  sd_bus_message *reply = nullptr;
  uint64_t revision = 0;
  std::vector<MountRecord> mounts;
  {
    std::lock_guard lock(service.mutex);
    ++service.mounts_calls;
    revision = service.revision;
    mounts = service.mounts;
  }
  int result = sd_bus_message_new_method_return(call, &reply);
  if (result >= 0) result = sd_bus_message_append(reply, "t", revision);
  if (result >= 0)
    result = sd_bus_message_open_container(reply, SD_BUS_TYPE_ARRAY,
                                           "(sssss)");
  for (const auto &mount : mounts) {
    if (result >= 0)
      result = sd_bus_message_open_container(reply, SD_BUS_TYPE_STRUCT,
                                             "sssss");
    if (result >= 0)
      result = sd_bus_message_append(reply, "sssss", mount.id.c_str(),
                                     mount.path.c_str(), mount.host.c_str(),
                                     mount.username.c_str(),
                                     mount.remote_path.c_str());
    if (result >= 0) result = sd_bus_message_close_container(reply);
  }
  if (result >= 0) result = sd_bus_message_close_container(reply);
  if (result >= 0) result = sd_bus_send(service.bus, reply, nullptr);
  sd_bus_message_unref(reply);
  return result < 0 ? result : 1;
}

int connect_sftp(sd_bus_message *call, void *userdata, sd_bus_error *) {
  auto &service = *static_cast<MockNetworkService *>(userdata);
  const char *host = nullptr;
  const char *username = nullptr;
  uint16_t port = 0;
  const char *remote_path = nullptr;
  const int read_result =
      sd_bus_message_read(call, "ssqs", &host, &username, &port, &remote_path);
  if (read_result <= 0 || host == nullptr || username == nullptr ||
      remote_path == nullptr)
    return sd_bus_reply_method_errorf(
        call, "org.plainroot.Networkd.Error.InvalidRequest", "bad endpoint");
  if (std::strcmp(host, "unavailable.example") == 0)
    return sd_bus_reply_method_errorf(
        call, "org.plainroot.Networkd.Error.DependencyUnavailable",
        "sshfs unavailable");
  if (std::strcmp(host, "fuse-unavailable.example") == 0)
    return sd_bus_reply_method_errorf(
        call, "org.plainroot.Networkd.Error.FuseUnavailable",
        "FUSE mounting unavailable");
  if (std::strcmp(host, "owner-change.example") == 0) {
    // The client receives NameOwnerChanged before this connection's late reply.
    const int result = sd_bus_release_name(service.bus, kBusName);
    if (result < 0) return result;
    return sd_bus_reply_method_return(call, "s", kConnectId);
  }
  {
    std::lock_guard lock(service.mutex);
    ++service.connect_calls;
    service.host = host;
    service.username = username;
    service.port = port;
    service.remote_path = remote_path;
  }
  int result = sd_bus_reply_method_return(call, "s", kConnectId);
  if (result >= 0)
    result = sd_bus_emit_signal(service.bus, kObjectPath, kInterface,
                                "OperationChanged", "ssuuus", kConnectId,
                                kMountId,
                                PLAINROOT_STORAGE_NETWORK_OPERATION_CONNECT,
                                PLAINROOT_STORAGE_NETWORK_OPERATION_CONNECTING,
                                PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_NONE,
                                kMountPath);
  if (result >= 0 && std::strcmp(host, "mount-failed.example") == 0)
    result = sd_bus_emit_signal(
        service.bus, kObjectPath, kInterface, "OperationChanged", "ssuuus",
        kConnectId, kMountId, PLAINROOT_STORAGE_NETWORK_OPERATION_CONNECT,
        PLAINROOT_STORAGE_NETWORK_OPERATION_FAILED,
        PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_MOUNT_FAILED, kMountPath);
  return result < 0 ? result : 1;
}

int disconnect(sd_bus_message *call, void *userdata, sd_bus_error *) {
  auto &service = *static_cast<MockNetworkService *>(userdata);
  const char *mount_id = nullptr;
  if (sd_bus_message_read(call, "s", &mount_id) <= 0 || mount_id == nullptr)
    return sd_bus_reply_method_errorf(
        call, "org.plainroot.Networkd.Error.InvalidRequest", "bad mount ID");
  if (std::strcmp(mount_id, kMountId) != 0)
    return sd_bus_reply_method_errorf(
        call, "org.plainroot.Networkd.Error.NotFound", "unknown mount");
  {
    std::lock_guard lock(service.mutex);
    ++service.disconnect_calls;
  }
  int result = sd_bus_reply_method_return(call, "s", kDisconnectId);
  if (result >= 0)
    result = sd_bus_emit_signal(service.bus, kObjectPath, kInterface,
                                "OperationChanged", "ssuuus", kDisconnectId,
                                kMountId,
                                PLAINROOT_STORAGE_NETWORK_OPERATION_DISCONNECT,
                                PLAINROOT_STORAGE_NETWORK_OPERATION_UNMOUNTING,
                                PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_NONE,
                                kMountPath);
  if (result >= 0)
    result = sd_bus_emit_signal(
        service.bus, kObjectPath, kInterface, "OperationChanged", "ssuuus",
        kDisconnectId, kMountId,
        PLAINROOT_STORAGE_NETWORK_OPERATION_DISCONNECT,
        PLAINROOT_STORAGE_NETWORK_OPERATION_FAILED,
        PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_BUSY, kMountPath);
  return result < 0 ? result : 1;
}

int get_operation(sd_bus_message *call, void *userdata, sd_bus_error *) {
  auto &service = *static_cast<MockNetworkService *>(userdata);
  const char *id = nullptr;
  if (sd_bus_message_read(call, "s", &id) <= 0 || id == nullptr)
    return sd_bus_reply_method_errorf(
        call, "org.plainroot.Networkd.Error.InvalidRequest", "bad operation ID");
  if (std::strcmp(id, kConnectId) != 0 &&
      std::strcmp(id, kDisconnectId) != 0)
    return sd_bus_reply_method_errorf(
        call, "org.plainroot.Networkd.Error.NotFound", "unknown operation");
  {
    std::lock_guard lock(service.mutex);
    ++service.operation_calls;
  }
  const bool is_disconnect = std::strcmp(id, kDisconnectId) == 0;
  return sd_bus_reply_method_return(
      call, "uuuss",
      is_disconnect ? PLAINROOT_STORAGE_NETWORK_OPERATION_DISCONNECT
                    : PLAINROOT_STORAGE_NETWORK_OPERATION_CONNECT,
      is_disconnect ? PLAINROOT_STORAGE_NETWORK_OPERATION_UNMOUNTING
                    : PLAINROOT_STORAGE_NETWORK_OPERATION_CONNECTING,
      PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_NONE, kMountId, kMountPath);
}

int cancel_operation(sd_bus_message *call, void *userdata, sd_bus_error *) {
  auto &service = *static_cast<MockNetworkService *>(userdata);
  const char *id = nullptr;
  if (sd_bus_message_read(call, "s", &id) <= 0 || id == nullptr)
    return sd_bus_reply_method_errorf(
        call, "org.plainroot.Networkd.Error.InvalidRequest", "bad operation ID");
  if (std::strcmp(id, kConnectId) != 0)
    return sd_bus_reply_method_errorf(
        call, "org.plainroot.Networkd.Error.NotFound", "unknown operation");
  {
    std::lock_guard lock(service.mutex);
    ++service.cancel_calls;
  }
  return sd_bus_reply_method_return(call, "");
}

const sd_bus_vtable kNetworkVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("ConnectSftp", "ssqs", "s", connect_sftp,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("DisconnectSftp", "s", "s", disconnect,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetOperation", "s", "uuuss", get_operation,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("CancelOperation", "s", "", cancel_operation,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetMounts", "", "ta(sssss)", get_mounts,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("OperationChanged", "ssuuus", 0),
    SD_BUS_SIGNAL("MountsChanged", "t", 0),
    SD_BUS_VTABLE_END,
};

bool start_mock_service(MockNetworkService &service) {
  service.stopping.store(false);
  if (sd_bus_open_user(&service.bus) < 0) return false;
  if (sd_bus_add_object_vtable(service.bus, &service.object_slot, kObjectPath,
                               kInterface, kNetworkVtable, &service) < 0)
    return false;
  if (sd_bus_request_name(service.bus, kBusName, 0) < 0) return false;
  service.worker = std::thread([&service] {
    while (!service.stopping.load()) {
      bool emit_mounts = false;
      uint64_t revision = 0;
      {
        std::lock_guard lock(service.mutex);
        emit_mounts = std::exchange(service.mounts_signal_pending, false);
        revision = service.revision;
      }
      if (emit_mounts)
        (void)sd_bus_emit_signal(service.bus, kObjectPath, kInterface,
                                 "MountsChanged", "t", revision);
      for (;;) {
        const int result = sd_bus_process(service.bus, nullptr);
        if (result <= 0) break;
      }
      (void)sd_bus_wait(service.bus, 10'000U);
    }
  });
  return true;
}

void stop_mock_service(MockNetworkService &service) {
  service.stopping.store(true);
  if (service.worker.joinable()) service.worker.join();
  service.object_slot = sd_bus_slot_unref(service.object_slot);
  service.bus = sd_bus_flush_close_unref(service.bus);
}

MockNetworkService::~MockNetworkService() { stop_mock_service(*this); }

void set_mounts(MockNetworkService &service, std::vector<MountRecord> mounts,
                uint64_t revision) {
  std::lock_guard lock(service.mutex);
  service.mounts = std::move(mounts);
  service.revision = revision;
  service.mounts_signal_pending = true;
}

bool test_network_client() {
  MockNetworkService service;
  if (!start_mock_service(service)) {
    stop_mock_service(service);
    return false;
  }

  plainroot_storage_network_client *client = nullptr;
  plainroot_storage_error_v1 error{};
  CHECK(plainroot_storage_network_client_create_v1(&client, &error) ==
        PLAINROOT_STORAGE_OK);
  CHECK(client != nullptr);
  const auto destroy_client = [](plainroot_storage_network_client *value) {
    plainroot_storage_network_client_destroy_v1(value);
  };
  std::unique_ptr<plainroot_storage_network_client, decltype(destroy_client)>
      client_owner(client, destroy_client);
  EventLog log;
  CHECK(pump_until(client, log, [&] {
    plainroot_storage_network_mount_snapshot *snapshot = nullptr;
    const auto result = plainroot_storage_network_client_get_mounts_v1(
        client, &snapshot, &error);
    if (result != PLAINROOT_STORAGE_OK) return false;
    const bool ready =
        plainroot_storage_network_mount_snapshot_revision_v1(snapshot) == 1U &&
        plainroot_storage_network_mount_snapshot_count_v1(snapshot) == 0U;
    plainroot_storage_network_mount_snapshot_release_v1(snapshot);
    return ready;
  }));

  uint64_t request_id = 0;
  std::string endpoint_host = "files.example";
  std::string endpoint_username = "alex";
  std::string endpoint_path = "/docs";
  CHECK(plainroot_storage_network_client_connect_sftp_v1(
            client, endpoint_host.c_str(), endpoint_username.c_str(), 2222,
            endpoint_path.c_str(), &request_id,
            &error) == PLAINROOT_STORAGE_OK);
  endpoint_host.assign("changed.example");
  endpoint_username.assign("changed-user");
  endpoint_path.assign("/changed");
  CHECK(request_id != 0U);
  CHECK(pump_until(client, log, [&] {
    return has_event(log, [&](const SeenEvent &event) {
      return event.type == PLAINROOT_STORAGE_NETWORK_EVENT_REQUEST_COMPLETED &&
             event.request_kind == PLAINROOT_STORAGE_NETWORK_REQUEST_CONNECT &&
             event.request_id == request_id;
    });
  }));
  CHECK(has_event(log, [&](const SeenEvent &event) {
    return event.type == PLAINROOT_STORAGE_NETWORK_EVENT_REQUEST_COMPLETED &&
           event.request_id == request_id && event.result == PLAINROOT_STORAGE_OK &&
           event.operation_id == kConnectId;
  }));
  CHECK(pump_until(client, log, [&] {
    return has_event(log, [](const SeenEvent &event) {
      return event.type == PLAINROOT_STORAGE_NETWORK_EVENT_OPERATION_CHANGED &&
             event.operation_id == kConnectId;
    });
  }));
  CHECK(has_event(log, [](const SeenEvent &event) {
    return event.type == PLAINROOT_STORAGE_NETWORK_EVENT_OPERATION_CHANGED &&
           event.operation_id == kConnectId && event.mount_id == kMountId &&
           event.operation_kind ==
               PLAINROOT_STORAGE_NETWORK_OPERATION_CONNECT &&
           event.operation_state ==
               PLAINROOT_STORAGE_NETWORK_OPERATION_CONNECTING &&
           event.mount_path == kMountPath;
  }));
  {
    std::lock_guard lock(service.mutex);
    CHECK(service.connect_calls == 1U && service.host == "files.example" &&
          service.username == "alex" && service.port == 2222U &&
          service.remote_path == "/docs");
  }

  const plainroot_storage_bytes_v1 operation_id{kConnectId,
                                                 sizeof(kConnectId) - 1U};
  request_id = 0;
  CHECK(plainroot_storage_network_client_get_operation_v1(
            client, operation_id, &request_id, &error) == PLAINROOT_STORAGE_OK);
  const uint64_t status_request = request_id;
  CHECK(pump_until(client, log, [&] {
    return has_event(log, [&](const SeenEvent &event) {
      return event.type == PLAINROOT_STORAGE_NETWORK_EVENT_REQUEST_COMPLETED &&
             event.request_kind ==
                 PLAINROOT_STORAGE_NETWORK_REQUEST_GET_OPERATION &&
             event.request_id == status_request;
    });
  }));
  CHECK(has_event(log, [&](const SeenEvent &event) {
    return event.request_id == status_request &&
           event.operation_kind ==
               PLAINROOT_STORAGE_NETWORK_OPERATION_CONNECT &&
           event.operation_state ==
               PLAINROOT_STORAGE_NETWORK_OPERATION_CONNECTING &&
           event.mount_id == kMountId && event.mount_path == kMountPath;
  }));

  request_id = 0;
  CHECK(plainroot_storage_network_client_cancel_operation_v1(
            client, operation_id, &request_id, &error) == PLAINROOT_STORAGE_OK);
  const uint64_t cancel_request = request_id;
  CHECK(pump_until(client, log, [&] {
    return has_event(log, [&](const SeenEvent &event) {
      return event.type == PLAINROOT_STORAGE_NETWORK_EVENT_REQUEST_COMPLETED &&
             event.request_kind ==
                 PLAINROOT_STORAGE_NETWORK_REQUEST_CANCEL_OPERATION &&
             event.request_id == cancel_request &&
             event.result == PLAINROOT_STORAGE_OK;
    });
  }));

  set_mounts(service,
             {{kMountId, kMountPath, "files.example", "alex", "/docs"}},
             2U);
  CHECK(pump_until(client, log, [&] {
    plainroot_storage_network_mount_snapshot *snapshot = nullptr;
    if (plainroot_storage_network_client_get_mounts_v1(client, &snapshot,
                                                       &error) !=
        PLAINROOT_STORAGE_OK)
      return false;
    const bool ready =
        plainroot_storage_network_mount_snapshot_revision_v1(snapshot) == 2U &&
        plainroot_storage_network_mount_snapshot_count_v1(snapshot) == 1U;
    plainroot_storage_network_mount_snapshot_release_v1(snapshot);
    return ready;
  }));
  plainroot_storage_network_mount_snapshot *snapshot = nullptr;
  CHECK(plainroot_storage_network_client_get_mounts_v1(client, &snapshot,
                                                       &error) ==
        PLAINROOT_STORAGE_OK);
  CHECK(plainroot_storage_network_mount_snapshot_count_v1(snapshot) == 1U);
  plainroot_storage_network_mount_v1 mount{};
  mount.struct_size = sizeof(mount);
  CHECK(plainroot_storage_network_mount_snapshot_get_v1(snapshot, 0, &mount) ==
        PLAINROOT_STORAGE_OK);
  CHECK(copy_bytes(mount.id) == kMountId && copy_bytes(mount.path) == kMountPath &&
        copy_bytes(mount.host) == "files.example" &&
        copy_bytes(mount.username) == "alex" &&
        copy_bytes(mount.remote_path) == "/docs");
  plainroot_storage_network_mount_snapshot_release_v1(snapshot);
  CHECK(has_event(log, [](const SeenEvent &event) {
    return event.type == PLAINROOT_STORAGE_NETWORK_EVENT_MOUNTS_CHANGED &&
           event.mount_revision == 2U;
  }));

  const plainroot_storage_bytes_v1 mount_id{kMountId, sizeof(kMountId) - 1U};
  request_id = 0;
  CHECK(plainroot_storage_network_client_disconnect_v1(
            client, mount_id, &request_id, &error) == PLAINROOT_STORAGE_OK);
  const uint64_t disconnect_request = request_id;
  CHECK(pump_until(client, log, [&] {
    return has_event(log, [&](const SeenEvent &event) {
      return event.type == PLAINROOT_STORAGE_NETWORK_EVENT_REQUEST_COMPLETED &&
             event.request_kind ==
                 PLAINROOT_STORAGE_NETWORK_REQUEST_DISCONNECT &&
             event.request_id == disconnect_request;
    });
  }));
  CHECK(has_event(log, [&](const SeenEvent &event) {
    return event.request_id == disconnect_request &&
           event.result == PLAINROOT_STORAGE_OK &&
           event.operation_id == kDisconnectId;
  }));
  // Operation status updates are coalesced by ID. The immediate BUSY result
  // can replace the transient UNMOUNTING state before the owner thread polls.
  CHECK(pump_until(client, log, [&] {
    return has_event(log, [](const SeenEvent &event) {
      return event.type == PLAINROOT_STORAGE_NETWORK_EVENT_OPERATION_CHANGED &&
             event.operation_id == kDisconnectId &&
             event.operation_kind ==
                 PLAINROOT_STORAGE_NETWORK_OPERATION_DISCONNECT &&
             event.operation_state ==
                 PLAINROOT_STORAGE_NETWORK_OPERATION_FAILED &&
             event.operation_error ==
                 PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_BUSY;
    });
  }));

  request_id = 0;
  CHECK(plainroot_storage_network_client_connect_sftp_v1(
            client, "unavailable.example", "alex", 22, "/docs", &request_id,
            &error) == PLAINROOT_STORAGE_OK);
  const uint64_t failed_request = request_id;
  CHECK(pump_until(client, log, [&] {
    return has_event(log, [&](const SeenEvent &event) {
      return event.type == PLAINROOT_STORAGE_NETWORK_EVENT_REQUEST_COMPLETED &&
             event.request_kind == PLAINROOT_STORAGE_NETWORK_REQUEST_CONNECT &&
             event.request_id == failed_request;
    });
  }));
  CHECK(has_event(log, [&](const SeenEvent &event) {
    return event.request_id == failed_request &&
           event.result == PLAINROOT_STORAGE_NOT_SUPPORTED &&
           event.native_code == ENOSYS;
  }));

  request_id = 0;
  CHECK(plainroot_storage_network_client_connect_sftp_v1(
            client, "fuse-unavailable.example", "alex", 22, "/docs",
            &request_id, &error) == PLAINROOT_STORAGE_OK);
  const uint64_t fuse_unavailable_request = request_id;
  CHECK(pump_until(client, log, [&] {
    return has_event(log, [&](const SeenEvent &event) {
      return event.type == PLAINROOT_STORAGE_NETWORK_EVENT_REQUEST_COMPLETED &&
             event.request_kind == PLAINROOT_STORAGE_NETWORK_REQUEST_CONNECT &&
             event.request_id == fuse_unavailable_request;
    });
  }));
  CHECK(has_event(log, [&](const SeenEvent &event) {
    return event.request_id == fuse_unavailable_request &&
           event.result == PLAINROOT_STORAGE_NOT_SUPPORTED &&
           event.native_code == ENODEV;
  }));

  request_id = 0;
  CHECK(plainroot_storage_network_client_connect_sftp_v1(
            client, "mount-failed.example", "alex", 22, "/docs",
            &request_id, &error) == PLAINROOT_STORAGE_OK);
  CHECK(pump_until(client, log, [&] {
    return has_event(log, [&](const SeenEvent &event) {
      return event.type == PLAINROOT_STORAGE_NETWORK_EVENT_OPERATION_CHANGED &&
             event.operation_id == kConnectId &&
             event.operation_state ==
                 PLAINROOT_STORAGE_NETWORK_OPERATION_FAILED &&
             event.operation_error ==
                 PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_MOUNT_FAILED;
    });
  }));

  // A consumer can close while a share is active. Destroying its observer
  // must release local client resources without requesting a disconnect.
  set_mounts(service,
             {{kMountId, kMountPath, "files.example", "alex", "/docs"}},
             3U);
  plainroot_storage_network_client *observer = nullptr;
  CHECK(plainroot_storage_network_client_create_v1(&observer, &error) ==
        PLAINROOT_STORAGE_OK);
  CHECK(observer != nullptr);
  EventLog observer_log;
  CHECK(pump_until(observer, observer_log, [&] {
    plainroot_storage_network_mount_snapshot *active = nullptr;
    if (plainroot_storage_network_client_get_mounts_v1(observer, &active,
                                                       &error) !=
        PLAINROOT_STORAGE_OK)
      return false;
    const bool ready =
        plainroot_storage_network_mount_snapshot_revision_v1(active) == 3U &&
        plainroot_storage_network_mount_snapshot_count_v1(active) == 1U;
    plainroot_storage_network_mount_snapshot_release_v1(active);
    return ready;
  }));
  plainroot_storage_network_client_destroy_v1(observer);
  {
    std::lock_guard lock(service.mutex);
    CHECK(service.disconnect_calls == 1U && service.mounts.size() == 1U &&
          service.mounts.front().id == kMountId);
  }

  CHECK(log.callbacks_on_owner && log.event_structures_valid);
  {
    std::lock_guard lock(service.mutex);
    CHECK(service.disconnect_calls == 1U && service.operation_calls == 1U &&
          service.cancel_calls == 1U && service.mounts_calls >= 2U);
  }

  const size_t events_before_loss = log.events.size();
  uint64_t pending_request = 0;
  CHECK(plainroot_storage_network_client_connect_sftp_v1(
            client, "owner-change.example", "alex", 22, "/docs",
            &pending_request, &error) == PLAINROOT_STORAGE_OK);
  CHECK(pump_until(client, log, [&] {
    return has_event(log, [&](const SeenEvent &event) {
      return event.type == PLAINROOT_STORAGE_NETWORK_EVENT_REQUEST_COMPLETED &&
             event.request_kind == PLAINROOT_STORAGE_NETWORK_REQUEST_CONNECT &&
             event.request_id == pending_request &&
             event.result == PLAINROOT_STORAGE_NOT_READY &&
             event.native_code == ENOENT;
    });
  }));
  CHECK(pump_until(client, log, [&] {
    for (size_t index = events_before_loss; index < log.events.size(); ++index) {
      const SeenEvent &event = log.events[index];
      if (event.type == PLAINROOT_STORAGE_NETWORK_EVENT_ERROR &&
          event.result == PLAINROOT_STORAGE_NOT_READY &&
          event.native_code == ENOENT)
        return true;
    }
    return false;
  }));
  plainroot_storage_network_mount_snapshot *unavailable_snapshot = nullptr;
  CHECK(plainroot_storage_network_client_get_mounts_v1(
            client, &unavailable_snapshot, &error) ==
        PLAINROOT_STORAGE_NOT_READY);
  CHECK(unavailable_snapshot == nullptr);

  stop_mock_service(service);
  CHECK(start_mock_service(service));
  CHECK(pump_until(client, log, [&] {
    plainroot_storage_network_mount_snapshot *restored = nullptr;
    if (plainroot_storage_network_client_get_mounts_v1(client, &restored,
                                                       &error) !=
        PLAINROOT_STORAGE_OK)
      return false;
    const bool ready =
        plainroot_storage_network_mount_snapshot_revision_v1(restored) == 3U &&
        plainroot_storage_network_mount_snapshot_count_v1(restored) == 1U;
    plainroot_storage_network_mount_snapshot_release_v1(restored);
    return ready;
  }));
  return true;
}

} // namespace

int main() {
  if (!test_network_client()) return 1;
  return 0;
}
