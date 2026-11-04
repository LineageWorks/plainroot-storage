#include <plainroot/storage/client.h>

#include <systemd/sd-bus-vtable.h>
#include <systemd/sd-bus.h>

#include <poll.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr char kBusName[] = "org.plainroot.Storaged";
constexpr char kObjectPath[] = "/org/plainroot/Storaged";
constexpr char kInterface[] = "org.plainroot.Storaged1";

struct MockService {
  sd_bus *bus = nullptr;
  sd_bus_slot *slot = nullptr;
  uint64_t revision = 1;
  unsigned int calls = 0;
  unsigned int mount_calls = 0;
  unsigned int unmount_calls = 0;
  unsigned int get_operation_calls = 0;
  unsigned int cancel_calls = 0;
  uint32_t operation_kind = PLAINROOT_STORAGE_OPERATION_MOUNT;
  uint32_t operation_state = PLAINROOT_STORAGE_OPERATION_AUTHORIZING;
  uint32_t operation_error = PLAINROOT_STORAGE_OPERATION_ERROR_NONE;
  uint64_t operation_revision = 4;
  bool last_mount_read_only = false;
  std::string last_volume_id;
  std::string last_mount_id;
  std::string operation_destination;
  const std::string operation_id = "operation-1";
  const std::string unmount_operation_id = "operation-2";
  bool fail_next_snapshot = false;
};

struct SeenSnapshots {
  unsigned int count = 0;
  uint64_t revisions[8]{};
  uint32_t change_flags[8]{};
  bool records_valid = true;
  bool callback_on_owner_thread = true;
  std::thread::id owner_thread = std::this_thread::get_id();
};

struct SeenOperationEvent {
  uint32_t type = 0;
  uint32_t request_kind = 0;
  uint32_t operation_kind = 0;
  uint32_t operation_state = 0;
  uint32_t operation_error = 0;
  plainroot_storage_result_v1 result = PLAINROOT_STORAGE_OK;
  int32_t native_code = 0;
  uint64_t request_id = 0;
  uint64_t object_revision = 0;
  std::string operation_id;
  std::string object_id;
};

struct SeenOperations {
  std::vector<SeenOperationEvent> events;
  bool callback_on_owner_thread = true;
  bool event_structures_valid = true;
  std::thread::id owner_thread = std::this_thread::get_id();
};

bool append_bytes(sd_bus_message *message, const std::string &value) {
  return sd_bus_message_append_array(message, SD_BUS_TYPE_BYTE, value.data(),
                                     value.size()) >= 0;
}

template <typename Append>
bool append_records(sd_bus_message *message, const char *signature,
                    Append append) {
  const std::string element_signature = std::string("(") + signature + ")";
  if (sd_bus_message_open_container(message, SD_BUS_TYPE_ARRAY,
                                    element_signature.c_str()) < 0)
    return false;
  if (sd_bus_message_open_container(message, SD_BUS_TYPE_STRUCT, signature) < 0)
    return false;
  if (!append(message))
    return false;
  if (sd_bus_message_close_container(message) < 0)
    return false;
  return sd_bus_message_close_container(message) >= 0;
}

bool append_snapshot(sd_bus_message *reply, uint64_t revision) {
  constexpr int64_t captured_nanoseconds = 123456789;
  if (sd_bus_message_append(reply, "txuu", revision, captured_nanoseconds, 0U,
                            1U) < 0)
    return false;

  if (!append_records(reply, "ayayayayu", [](sd_bus_message *message) {
        return append_bytes(message, "drive-1") &&
               append_bytes(message, "/sys/class/block/sdz") &&
               append_bytes(message, "Acme") &&
               append_bytes(message, "Sample disk") &&
               sd_bus_message_append(message, "u", 1U) >= 0;
      }))
    return false;

  if (!append_records(reply, "ayayayaytuuu", [](sd_bus_message *message) {
        return append_bytes(message, "block-1") &&
               append_bytes(message, "drive-1") &&
               append_bytes(message, "/dev/sdz") &&
               append_bytes(message, "/sys/class/block/sdz") &&
               sd_bus_message_append(message, "tuuu", 4096ULL, 8U, 16U, 9U) >=
                   0;
      }))
    return false;

  if (!append_records(reply, "ayayayayayu", [](sd_bus_message *message) {
        const std::string label("Disk-\xff", 6);
        return append_bytes(message, "volume-1") &&
               append_bytes(message, "block-1") &&
               append_bytes(message, "ext4") &&
               append_bytes(message, "uuid-1") &&
               append_bytes(message, label) &&
               sd_bus_message_append(message, "u", 1U) >= 0;
      }))
    return false;

  return append_records(reply, "ayayayayttuuu", [](sd_bus_message *message) {
    return append_bytes(message, "mount-1") &&
           append_bytes(message, "/dev/sdz") &&
           append_bytes(message, "/mnt/sample") &&
           append_bytes(message, "ext4") &&
           sd_bus_message_append(message, "ttuuu", 33ULL, 1ULL, 8U, 16U, 4U) >=
               0;
  });
}

int get_snapshot(sd_bus_message *call, void *userdata, sd_bus_error *) {
  auto &service = *static_cast<MockService *>(userdata);
  ++service.calls;
  if (service.fail_next_snapshot) {
    service.fail_next_snapshot = false;
    const int error = sd_bus_reply_method_errorf(
        call, "org.plainroot.Storaged.Error.NotReady", "catalog not ready");
    return error < 0 ? error : 1;
  }
  sd_bus_message *reply = nullptr;
  int result = sd_bus_message_new_method_return(call, &reply);
  if (result >= 0 && !append_snapshot(reply, service.revision))
    result = -EIO;
  if (result >= 0)
    result = sd_bus_send(service.bus, reply, nullptr);
  sd_bus_message_unref(reply);
  return result < 0 ? result : 1;
}

bool read_byte_array(sd_bus_message *message, std::string &output) {
  const void *data = nullptr;
  size_t size = 0;
  const int result =
      sd_bus_message_read_array(message, SD_BUS_TYPE_BYTE, &data, &size);
  if (result < 0 || (size != 0 && data == nullptr))
    return false;
  output.assign(static_cast<const char *>(data), size);
  return true;
}

int reply_operation_id(sd_bus_message *call, MockService &service,
                       const std::string &operation_id) {
  sd_bus_message *reply = nullptr;
  int result = sd_bus_message_new_method_return(call, &reply);
  if (result >= 0)
    result = sd_bus_message_append_array(reply, SD_BUS_TYPE_BYTE,
                                         operation_id.data(),
                                         operation_id.size());
  if (result >= 0)
    result = sd_bus_send(service.bus, reply, nullptr);
  sd_bus_message_unref(reply);
  return result < 0 ? result : 1;
}

int emit_operation_changed(MockService &service, const std::string &destination,
                           const std::string &operation_id,
                           const std::string &object_id, uint32_t kind,
                           uint32_t state, uint32_t error,
                           uint64_t revision) {
  sd_bus_message *message = nullptr;
  int result = sd_bus_message_new_signal(service.bus, &message, kObjectPath,
                                         kInterface, "OperationChanged");
  if (result >= 0)
    result = sd_bus_message_append_array(message, SD_BUS_TYPE_BYTE,
                                         operation_id.data(),
                                         operation_id.size());
  if (result >= 0)
    result = sd_bus_message_append_array(message, SD_BUS_TYPE_BYTE,
                                         object_id.data(), object_id.size());
  if (result >= 0)
    result = sd_bus_message_append(message, "uuut", kind, state, error,
                                   revision);
  if (result >= 0)
    result = sd_bus_message_set_destination(message, destination.c_str());
  if (result >= 0)
    result = sd_bus_send(service.bus, message, nullptr);
  sd_bus_message_unref(message);
  return result;
}

int emit_operation_changed_for_call(sd_bus_message *call,
                                    MockService &service,
                                    const std::string &operation_id,
                                    const std::string &object_id,
                                    uint32_t kind, uint32_t state,
                                    uint32_t error, uint64_t revision) {
  const char *sender = sd_bus_message_get_sender(call);
  if (sender == nullptr)
    return -EINVAL;
  service.operation_destination = sender;
  return emit_operation_changed(service, service.operation_destination,
                                operation_id, object_id, kind, state, error,
                                revision);
}

int mount_volume(sd_bus_message *call, void *userdata, sd_bus_error *) {
  auto &service = *static_cast<MockService *>(userdata);
  int read_only = 0;
  if (!read_byte_array(call, service.last_volume_id) ||
      sd_bus_message_read(call, "b", &read_only) <= 0)
    return sd_bus_reply_method_errorf(call,
                                      "org.freedesktop.DBus.Error.InvalidArgs",
                                      "invalid mount request");
  ++service.mount_calls;
  service.last_mount_read_only = read_only != 0;
  service.operation_kind = PLAINROOT_STORAGE_OPERATION_MOUNT;
  service.operation_state = PLAINROOT_STORAGE_OPERATION_AUTHORIZING;
  service.operation_error = PLAINROOT_STORAGE_OPERATION_ERROR_NONE;
  int result = emit_operation_changed_for_call(
      call, service, service.operation_id, service.last_volume_id,
      service.operation_kind, service.operation_state, service.operation_error,
      service.operation_revision);
  if (result >= 0)
    result = reply_operation_id(call, service, service.operation_id);
  return result;
}

int unmount_mount(sd_bus_message *call, void *userdata, sd_bus_error *) {
  auto &service = *static_cast<MockService *>(userdata);
  if (!read_byte_array(call, service.last_mount_id))
    return sd_bus_reply_method_errorf(call,
                                      "org.freedesktop.DBus.Error.InvalidArgs",
                                      "invalid unmount request");
  ++service.unmount_calls;
  service.operation_kind = PLAINROOT_STORAGE_OPERATION_UNMOUNT;
  service.operation_state = PLAINROOT_STORAGE_OPERATION_AUTHORIZING;
  service.operation_error = PLAINROOT_STORAGE_OPERATION_ERROR_NONE;
  int result = emit_operation_changed_for_call(
      call, service, service.unmount_operation_id, service.last_mount_id,
      service.operation_kind, service.operation_state, service.operation_error,
      service.operation_revision + 1);
  if (result >= 0)
    result = reply_operation_id(call, service, service.unmount_operation_id);
  return result;
}

int get_operation(sd_bus_message *call, void *userdata, sd_bus_error *) {
  auto &service = *static_cast<MockService *>(userdata);
  std::string operation_id;
  if (!read_byte_array(call, operation_id))
    return sd_bus_reply_method_errorf(call,
                                      "org.freedesktop.DBus.Error.InvalidArgs",
                                      "invalid operation ID");
  ++service.get_operation_calls;
  if (operation_id != service.operation_id &&
      operation_id != service.unmount_operation_id)
    return sd_bus_reply_method_errorf(
        call, "org.plainroot.Storaged.Error.NotFound", "unknown operation");
  return sd_bus_reply_method_return(
      call, "uuut", service.operation_kind, service.operation_state,
      service.operation_error, service.operation_revision);
}

int cancel_operation(sd_bus_message *call, void *userdata, sd_bus_error *) {
  auto &service = *static_cast<MockService *>(userdata);
  std::string operation_id;
  if (!read_byte_array(call, operation_id))
    return sd_bus_reply_method_errorf(call,
                                      "org.freedesktop.DBus.Error.InvalidArgs",
                                      "invalid operation ID");
  ++service.cancel_calls;
  if (operation_id != service.operation_id &&
      operation_id != service.unmount_operation_id)
    return sd_bus_reply_method_errorf(
        call, "org.plainroot.Storaged.Error.NotFound", "unknown operation");
  if (operation_id == service.operation_id &&
      service.operation_state == PLAINROOT_STORAGE_OPERATION_SUCCEEDED)
    return sd_bus_reply_method_errorf(
        call, "org.plainroot.Storaged.Error.TooLate",
        "operation has already completed");
  service.operation_state = PLAINROOT_STORAGE_OPERATION_CANCELLED;
  service.operation_error = PLAINROOT_STORAGE_OPERATION_ERROR_CANCELLED;
  const int signal_result = emit_operation_changed_for_call(
      call, service, operation_id,
      operation_id == service.operation_id ? service.last_volume_id
                                           : service.last_mount_id,
      service.operation_kind, service.operation_state, service.operation_error,
      service.operation_revision);
  if (signal_result < 0)
    return signal_result;
  return sd_bus_reply_method_return(call, "");
}

const sd_bus_vtable kVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD(
        "GetSnapshot", "",
        "txuua(ayayayayu)a(ayayayaytuuu)a(ayayayayayu)a(ayayayayttuuu)",
        get_snapshot, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("MountVolume", "ayb", "ay", mount_volume,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("UnmountMount", "ay", "ay", unmount_mount,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetOperation", "ay", "uuut", get_operation,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("CancelOperation", "ay", "", cancel_operation,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("SnapshotChanged", "tu", 0),
    SD_BUS_SIGNAL("OperationChanged", "ayayuuut", 0),
    SD_BUS_VTABLE_END,
};

bool start_mock(MockService &service) {
  if (sd_bus_open_user(&service.bus) < 0)
    return false;
  if (sd_bus_add_object_vtable(service.bus, &service.slot, kObjectPath,
                               kInterface, kVtable, &service) < 0)
    return false;
  return sd_bus_request_name(service.bus, kBusName, 0) >= 0;
}

void stop_mock(MockService &service) {
  sd_bus_slot_unref(service.slot);
  sd_bus_flush_close_unref(service.bus);
  service.slot = nullptr;
  service.bus = nullptr;
}

bool require(bool condition, const char *message) {
  if (condition)
    return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

void record_snapshot(const plainroot_storage_client_snapshot *snapshot,
                     uint32_t change_flags, void *userdata) {
  auto &seen = *static_cast<SeenSnapshots *>(userdata);
  seen.callback_on_owner_thread &=
      std::this_thread::get_id() == seen.owner_thread;
  if (seen.count < 8) {
    plainroot_storage_snapshot_info_v1 info{};
    info.struct_size = sizeof(info);
    if (plainroot_storage_client_snapshot_get_info_v1(snapshot, &info) !=
        PLAINROOT_STORAGE_OK) {
      seen.records_valid = false;
    } else {
      seen.revisions[seen.count] = info.revision;
      seen.change_flags[seen.count] = change_flags;
    }
  }

  if (plainroot_storage_client_snapshot_drive_count_v1(snapshot) != 1 ||
      plainroot_storage_client_snapshot_block_device_count_v1(snapshot) != 1 ||
      plainroot_storage_client_snapshot_volume_count_v1(snapshot) != 1 ||
      plainroot_storage_client_snapshot_mount_count_v1(snapshot) != 1) {
    seen.records_valid = false;
    ++seen.count;
    return;
  }

  plainroot_storage_drive_v1 drive{};
  drive.struct_size = sizeof(drive);
  plainroot_storage_block_device_v1 block{};
  block.struct_size = sizeof(block);
  plainroot_storage_volume_v1 volume{};
  volume.struct_size = sizeof(volume);
  plainroot_storage_mount_v1 mount{};
  mount.struct_size = sizeof(mount);
  seen.records_valid &=
      plainroot_storage_client_snapshot_get_drive_v1(snapshot, 0, &drive) ==
          PLAINROOT_STORAGE_OK &&
      plainroot_storage_client_snapshot_get_block_device_v1(
          snapshot, 0, &block) == PLAINROOT_STORAGE_OK &&
      plainroot_storage_client_snapshot_get_volume_v1(snapshot, 0, &volume) ==
          PLAINROOT_STORAGE_OK &&
      plainroot_storage_client_snapshot_get_mount_v1(snapshot, 0, &mount) ==
          PLAINROOT_STORAGE_OK;

  const std::string label(volume.label.data, volume.label.size);
  seen.records_valid &= std::string(drive.id.data, drive.id.size) == "drive-1";
  seen.records_valid &=
      std::string(block.device_node.data, block.device_node.size) == "/dev/sdz";
  seen.records_valid &= label == std::string("Disk-\xff", 6);
  seen.records_valid &= mount.mount_id == 33 && mount.device_minor == 16;
  ++seen.count;
}

void record_operation_event(
    const plainroot_storage_client_operation_event_v1 *event,
    void *userdata) {
  auto &seen = *static_cast<SeenOperations *>(userdata);
  seen.callback_on_owner_thread &=
      std::this_thread::get_id() == seen.owner_thread;
  if (event == nullptr || event->struct_size < sizeof(*event) ||
      (event->operation_id.size != 0 && event->operation_id.data == nullptr) ||
      (event->object_id.size != 0 && event->object_id.data == nullptr)) {
    seen.event_structures_valid = false;
    return;
  }
  SeenOperationEvent copy{};
  copy.type = event->type;
  copy.request_kind = event->request_kind;
  copy.operation_kind = event->operation_kind;
  copy.operation_state = event->operation_state;
  copy.operation_error = event->operation_error;
  copy.result = event->result;
  copy.native_code = event->native_code;
  copy.request_id = event->request_id;
  copy.object_revision = event->object_revision;
  if (event->operation_id.size != 0)
    copy.operation_id.assign(event->operation_id.data,
                             event->operation_id.size);
  if (event->object_id.size != 0)
    copy.object_id.assign(event->object_id.data, event->object_id.size);
  seen.events.push_back(std::move(copy));
}

bool pump_until_operation_events(MockService &service,
                                 plainroot_storage_client *client,
                                 SeenSnapshots &snapshots,
                                 SeenOperations &operations,
                                 size_t expected_count) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < deadline) {
    int result;
    do {
      result = sd_bus_process(service.bus, nullptr);
    } while (result > 0);
    if (result < 0)
      return false;
    if (operations.events.size() >= expected_count)
      return true;

    pollfd descriptor{plainroot_storage_client_notification_fd_v1(client),
                      POLLIN, 0};
    result = poll(&descriptor, 1, 10);
    if (result < 0)
      return false;
    if (result == 0 || (descriptor.revents & POLLIN) == 0)
      continue;
    size_t dispatched = 0;
    const auto dispatch_result = plainroot_storage_client_dispatch_v1(
        client, record_snapshot, &snapshots, &dispatched, nullptr);
    if (dispatch_result != PLAINROOT_STORAGE_OK) {
      std::cerr << "FAIL: operation client dispatch returned "
                << dispatch_result << '\n';
      return false;
    }
  }
  std::cerr << "FAIL: timed out waiting for " << expected_count
            << " operation events, saw " << operations.events.size() << '\n';
  return false;
}

bool pump_until(MockService &service, plainroot_storage_client *client,
                SeenSnapshots &seen, unsigned int expected_count,
                bool allow_not_ready = false) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < deadline) {
    int result;
    do {
      result = sd_bus_process(service.bus, nullptr);
    } while (result > 0);
    if (result < 0)
      return false;
    if (seen.count >= expected_count)
      return true;

    pollfd descriptor{plainroot_storage_client_notification_fd_v1(client),
                      POLLIN, 0};
    result = poll(&descriptor, 1, 10);
    if (result < 0)
      return false;
    if (result == 0 || (descriptor.revents & POLLIN) == 0)
      continue;
    size_t dispatched = 0;
    const auto dispatch_result = plainroot_storage_client_dispatch_v1(
        client, record_snapshot, &seen, &dispatched, nullptr);
    if (dispatch_result == PLAINROOT_STORAGE_NOT_READY && allow_not_ready)
      continue;
    if (dispatch_result != PLAINROOT_STORAGE_OK) {
      std::cerr << "FAIL: client dispatch returned " << dispatch_result << '\n';
      return false;
    }
  }
  std::cerr << "FAIL: timed out waiting for " << expected_count
            << " snapshots, saw " << seen.count << '\n';
  return false;
}

bool pump_until_not_ready(MockService &service,
                          plainroot_storage_client *client,
                          SeenSnapshots &seen) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < deadline) {
    int result;
    do {
      result = sd_bus_process(service.bus, nullptr);
    } while (result > 0);
    if (result < 0)
      return false;

    pollfd descriptor{plainroot_storage_client_notification_fd_v1(client),
                      POLLIN, 0};
    result = poll(&descriptor, 1, 10);
    if (result < 0)
      return false;
    if (result == 0 || (descriptor.revents & POLLIN) == 0)
      continue;

    size_t dispatched = 0;
    plainroot_storage_error_v1 error{};
    error.struct_size = sizeof(error);
    const auto dispatch_result = plainroot_storage_client_dispatch_v1(
        client, record_snapshot, &seen, &dispatched, &error);
    if (dispatch_result == PLAINROOT_STORAGE_NOT_READY)
      return require(dispatched == 0 && error.native_code == ENOENT,
                     "service not-ready error is returned without callback");
    if (dispatch_result != PLAINROOT_STORAGE_OK) {
      std::cerr << "FAIL: expected not-ready, got " << dispatch_result << '\n';
      return false;
    }
  }
  std::cerr << "FAIL: timed out waiting for service not-ready error\n";
  return false;
}

bool pump_until_owner_lost(plainroot_storage_client *client,
                           SeenSnapshots &seen) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  const int fd = plainroot_storage_client_notification_fd_v1(client);
  while (std::chrono::steady_clock::now() < deadline) {
    pollfd descriptor{fd, POLLIN, 0};
    const int poll_result = poll(&descriptor, 1, 20);
    if (poll_result < 0)
      return false;
    if (poll_result == 0 || (descriptor.revents & POLLIN) == 0)
      continue;

    size_t dispatched = 0;
    plainroot_storage_error_v1 error{};
    error.struct_size = sizeof(error);
    const auto dispatch_result = plainroot_storage_client_dispatch_v1(
        client, record_snapshot, &seen, &dispatched, &error);
    if (dispatch_result == PLAINROOT_STORAGE_NOT_READY)
      return require(dispatched == 0 && error.native_code == ENOENT,
                     "service loss is dispatched as not-ready");
    if (dispatch_result != PLAINROOT_STORAGE_OK) {
      std::cerr << "FAIL: expected owner-loss not-ready, got "
                << dispatch_result << '\n';
      return false;
    }
  }
  std::cerr << "FAIL: timed out waiting for service owner loss\n";
  return false;
}

bool pump_service_until_calls(MockService &service, unsigned int expected) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < deadline) {
    int result;
    do {
      result = sd_bus_process(service.bus, nullptr);
    } while (result > 0);
    if (result < 0 || service.calls > expected)
      return false;
    if (service.calls == expected)
      return true;

    const int fd = sd_bus_get_fd(service.bus);
    const int events = sd_bus_get_events(service.bus);
    if (fd < 0 || events < 0)
      return false;
    pollfd descriptor{fd, static_cast<short>(events), 0};
    if (poll(&descriptor, 1, 10) < 0)
      return false;
  }
  std::cerr << "FAIL: timed out waiting for " << expected
            << " service calls, saw " << service.calls << '\n';
  return false;
}

bool wait_for_client_notification(plainroot_storage_client *client) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  pollfd descriptor{plainroot_storage_client_notification_fd_v1(client), POLLIN,
                    0};
  while (std::chrono::steady_clock::now() < deadline) {
    const int result = poll(&descriptor, 1, 10);
    if (result < 0)
      return false;
    if (result > 0 && (descriptor.revents & POLLIN) != 0)
      return true;
  }
  std::cerr << "FAIL: timed out waiting for client notification\n";
  return false;
}

bool pump_until_snapshot_and_not_ready(MockService &service,
                                       plainroot_storage_client *client,
                                       SeenSnapshots &seen,
                                       unsigned int expected_calls,
                                       unsigned int expected_snapshots) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  bool saw_not_ready = false;
  while (std::chrono::steady_clock::now() < deadline) {
    int result;
    do {
      result = sd_bus_process(service.bus, nullptr);
    } while (result > 0);
    if (result < 0 || service.calls > expected_calls)
      return false;

    pollfd descriptor{plainroot_storage_client_notification_fd_v1(client),
                      POLLIN, 0};
    result = poll(&descriptor, 1, 10);
    if (result < 0)
      return false;
    if (result == 0 || (descriptor.revents & POLLIN) == 0)
      continue;

    size_t dispatched = 0;
    plainroot_storage_error_v1 error{};
    error.struct_size = sizeof(error);
    const auto dispatch_result = plainroot_storage_client_dispatch_v1(
        client, record_snapshot, &seen, &dispatched, &error);
    if (dispatch_result == PLAINROOT_STORAGE_NOT_READY) {
      if (dispatched != 0 || error.native_code != ENOENT)
        return false;
      saw_not_ready = true;
    } else if (dispatch_result != PLAINROOT_STORAGE_OK) {
      return false;
    }

    if (saw_not_ready && seen.count == expected_snapshots)
      return true;
  }
  std::cerr << "FAIL: timed out waiting for snapshot and service error; calls="
            << service.calls << " snapshots=" << seen.count
            << " saw_error=" << saw_not_ready << '\n';
  return false;
}

bool operation_client_checks(MockService &service,
                             plainroot_storage_client *client,
                             SeenSnapshots &snapshots,
                             SeenOperations &operations) {
  plainroot_storage_error_v1 error{};
  error.struct_size = sizeof(error);
  uint64_t request_id = 0;
  const std::string volume_id = "volume-1";
  const plainroot_storage_bytes_v1 volume_bytes{
      volume_id.data(), volume_id.size()};
  if (!require(plainroot_storage_client_mount_volume_v1(
                   client, volume_bytes, 1, &request_id, &error) ==
                   PLAINROOT_STORAGE_OK &&
                   request_id != 0,
               "queue typed read-only mount request") ||
      !pump_until_operation_events(service, client, snapshots, operations, 2))
    return false;

  if (!require(service.mount_calls == 1 && service.last_volume_id == volume_id &&
                   service.last_mount_read_only,
               "mount request sends only the volume ID and typed read-only flag") ||
      !require(operations.events[0].type ==
                       PLAINROOT_STORAGE_CLIENT_OPERATION_REQUEST_COMPLETED &&
                   operations.events[0].request_kind ==
                       PLAINROOT_STORAGE_CLIENT_OPERATION_MOUNT_REQUEST &&
                   operations.events[0].request_id == request_id &&
                   operations.events[0].result == PLAINROOT_STORAGE_OK &&
                   operations.events[0].operation_id == service.operation_id,
               "mount completion returns the service operation ID") ||
      !require(operations.events[1].type ==
                       PLAINROOT_STORAGE_CLIENT_OPERATION_STATUS_CHANGED &&
                   operations.events[1].operation_id == service.operation_id &&
                   operations.events[1].object_id == volume_id &&
                   operations.events[1].operation_state ==
                       PLAINROOT_STORAGE_OPERATION_AUTHORIZING,
               "initial status is delivered after the operation ID callback") ||
      !require(operations.callback_on_owner_thread &&
                   operations.event_structures_valid,
               "operation events use valid data on the client owner thread"))
    return false;

  service.operation_state = PLAINROOT_STORAGE_OPERATION_SUCCEEDED;
  service.operation_revision = 5;
  if (!require(emit_operation_changed(
                   service, service.operation_destination,
                   service.operation_id, volume_id,
                   PLAINROOT_STORAGE_OPERATION_MOUNT,
                   PLAINROOT_STORAGE_OPERATION_SUCCEEDED,
                   PLAINROOT_STORAGE_OPERATION_ERROR_NONE,
                   service.operation_revision) >= 0,
               "emit completed mount status") ||
      !pump_until_operation_events(service, client, snapshots, operations, 3) ||
      !require(operations.events[2].operation_state ==
                       PLAINROOT_STORAGE_OPERATION_SUCCEEDED &&
                   operations.events[2].object_revision == 5,
               "operation status changes preserve state and object revision"))
    return false;

  request_id = 0;
  const plainroot_storage_bytes_v1 operation_bytes{
      service.operation_id.data(), service.operation_id.size()};
  if (!require(plainroot_storage_client_get_operation_v1(
                   client, operation_bytes, &request_id, &error) ==
                   PLAINROOT_STORAGE_OK &&
                   request_id != 0,
               "queue typed operation status query") ||
      !pump_until_operation_events(service, client, snapshots, operations, 4) ||
      !require(operations.events[3].type ==
                       PLAINROOT_STORAGE_CLIENT_OPERATION_REQUEST_COMPLETED &&
                   operations.events[3].request_kind ==
                       PLAINROOT_STORAGE_CLIENT_OPERATION_GET_REQUEST &&
                   operations.events[3].request_id == request_id &&
                   operations.events[3].result == PLAINROOT_STORAGE_OK &&
                   operations.events[3].operation_id == service.operation_id &&
                   operations.events[3].operation_state ==
                       PLAINROOT_STORAGE_OPERATION_SUCCEEDED,
               "operation query returns typed current status"))
    return false;

  request_id = 0;
  if (!require(plainroot_storage_client_cancel_operation_v1(
                   client, operation_bytes, &request_id, &error) ==
                   PLAINROOT_STORAGE_OK &&
                   request_id != 0,
               "queue typed operation cancellation") ||
      !pump_until_operation_events(service, client, snapshots, operations, 5) ||
      !require(operations.events[4].request_kind ==
                       PLAINROOT_STORAGE_CLIENT_OPERATION_CANCEL_REQUEST &&
                   operations.events[4].request_id == request_id &&
                   operations.events[4].result == PLAINROOT_STORAGE_TOO_LATE,
               "late cancellation is returned as a typed result"))
    return false;
  if (!require(service.cancel_calls == 1,
               "service receives the typed cancellation request"))
    return false;

  request_id = 0;
  const std::string mount_id = "mount-1";
  const plainroot_storage_bytes_v1 mount_bytes{mount_id.data(), mount_id.size()};
  if (!require(plainroot_storage_client_unmount_mount_v1(
                   client, mount_bytes, &request_id, &error) ==
                   PLAINROOT_STORAGE_OK &&
                   request_id != 0,
               "queue typed unmount request") ||
      !pump_until_operation_events(service, client, snapshots, operations, 7) ||
      !require(service.unmount_calls == 1 && service.last_mount_id == mount_id &&
                   operations.events[5].type ==
                       PLAINROOT_STORAGE_CLIENT_OPERATION_REQUEST_COMPLETED &&
                   operations.events[5].operation_id ==
                       service.unmount_operation_id &&
                   operations.events[5].operation_kind ==
                       PLAINROOT_STORAGE_OPERATION_UNMOUNT &&
                   operations.events[6].type ==
                       PLAINROOT_STORAGE_CLIENT_OPERATION_STATUS_CHANGED &&
                   operations.events[6].operation_kind ==
                       PLAINROOT_STORAGE_OPERATION_UNMOUNT,
               "unmount returns an ID and receives its initial status"))
    return false;

  request_id = 0;
  const plainroot_storage_bytes_v1 unmount_operation_bytes{
      service.unmount_operation_id.data(),
      service.unmount_operation_id.size()};
  if (!require(plainroot_storage_client_cancel_operation_v1(
                   client, unmount_operation_bytes, &request_id, &error) ==
                   PLAINROOT_STORAGE_OK &&
                   request_id != 0,
               "queue cancellation before unmount dispatch") ||
      !pump_until_operation_events(service, client, snapshots, operations, 9))
    return false;
  const auto cancel_completion = std::find_if(
      operations.events.begin() + 7, operations.events.end(),
      [request_id](const SeenOperationEvent &event) {
        return event.type ==
                   PLAINROOT_STORAGE_CLIENT_OPERATION_REQUEST_COMPLETED &&
               event.request_kind ==
                   PLAINROOT_STORAGE_CLIENT_OPERATION_CANCEL_REQUEST &&
               event.request_id == request_id;
      });
  const auto cancelled_status = std::find_if(
      operations.events.begin() + 7, operations.events.end(),
      [](const SeenOperationEvent &event) {
        return event.type ==
                   PLAINROOT_STORAGE_CLIENT_OPERATION_STATUS_CHANGED &&
               event.operation_state ==
                   PLAINROOT_STORAGE_OPERATION_CANCELLED;
      });
  if (!require(service.cancel_calls == 2 &&
                   cancel_completion != operations.events.end() &&
                   cancel_completion->result == PLAINROOT_STORAGE_OK &&
                   cancel_completion->operation_kind ==
                       PLAINROOT_STORAGE_OPERATION_UNKNOWN &&
                   cancelled_status != operations.events.end() &&
                   cancelled_status->operation_error ==
                       PLAINROOT_STORAGE_OPERATION_ERROR_CANCELLED,
               "successful cancellation and terminal status are delivered"))
    return false;

  request_id = 0;
  const std::string missing_id = "missing-operation";
  const plainroot_storage_bytes_v1 missing_bytes{missing_id.data(),
                                                 missing_id.size()};
  if (!require(plainroot_storage_client_get_operation_v1(
                   client, missing_bytes, &request_id, &error) ==
                   PLAINROOT_STORAGE_OK &&
                   request_id != 0,
               "queue query for an unknown operation") ||
      !pump_until_operation_events(service, client, snapshots, operations, 10) ||
      !require(operations.events[9].result == PLAINROOT_STORAGE_NOT_FOUND &&
                   operations.events[9].native_code == ENOENT,
               "operation errors map to typed client results"))
    return false;

  request_id = 99;
  if (!require(plainroot_storage_client_mount_volume_v1(
                   client, volume_bytes, 2, &request_id, &error) ==
                   PLAINROOT_STORAGE_INVALID_ARGUMENT &&
                   request_id == 0 && error.native_code == EINVAL,
               "mount API rejects an invalid boolean option"))
    return false;

  return true;
}

} // namespace

int main() {
  MockService service;
  if (!require(start_mock(service), "start mock storaged service")) {
    stop_mock(service);
    return 1;
  }

  plainroot_storage_client_options_v1 options{};
  options.struct_size = sizeof(options);
  options.bus = PLAINROOT_STORAGE_CLIENT_SESSION_BUS;
  plainroot_storage_client *client = nullptr;
  plainroot_storage_error_v1 error{};
  error.struct_size = sizeof(error);
  const auto create_result =
      plainroot_storage_client_create_v1(&options, &client, &error);
  if (!require(create_result == PLAINROOT_STORAGE_OK && client != nullptr,
               "create storage client")) {
    plainroot_storage_client_destroy_v1(client);
    stop_mock(service);
    return 1;
  }

  SeenSnapshots seen;
  SeenOperations operations;
  const auto callback_result =
      plainroot_storage_client_set_operation_callback_v1(
          client, record_operation_event, &operations, &error);
  bool passed = require(callback_result == PLAINROOT_STORAGE_OK,
                        "register operation event callback") &&
      pump_until(service, client, seen, 1) &&
      require(seen.revisions[0] == 1,
              "initial service snapshot reaches callback") &&
      require(seen.change_flags[0] == PLAINROOT_STORAGE_CHANGE_RESCAN,
              "initial snapshot is marked as a full rescan") &&
      require(seen.records_valid,
              "snapshot records preserve typed and arbitrary bytes") &&
      require(seen.callback_on_owner_thread,
              "snapshot callback runs on client owner thread");

  if (passed) {
    service.revision = 2;
    passed =
        require(sd_bus_emit_signal(service.bus, kObjectPath, kInterface,
                                   "SnapshotChanged", "tu", 2ULL,
                                   static_cast<uint32_t>(
                                       PLAINROOT_STORAGE_CHANGE_MOUNTS)) >= 0,
                "emit service snapshot change") &&
        pump_until(service, client, seen, 2) &&
        require(seen.revisions[1] == 2,
                "change signal fetches the latest full snapshot") &&
        require(seen.change_flags[1] == PLAINROOT_STORAGE_CHANGE_MOUNTS,
                "snapshot notification preserves its change category");
  }

  if (passed) {
    passed = require(plainroot_storage_client_request_snapshot_v1(
                         client, &error) == PLAINROOT_STORAGE_OK,
                     "request a fresh snapshot") &&
             pump_until(service, client, seen, 3) &&
             require(seen.revisions[2] == 2,
                     "explicit request returns a coherent snapshot") &&
             require(seen.change_flags[2] == PLAINROOT_STORAGE_CHANGE_RESCAN,
                     "explicit snapshot request is marked as a rescan");
  }

  if (passed) {
    service.fail_next_snapshot = true;
    passed = require(plainroot_storage_client_request_snapshot_v1(
                         client, &error) == PLAINROOT_STORAGE_OK,
                     "request a snapshot while service is not ready") &&
             pump_until_not_ready(service, client, seen) &&
             require(service.calls == 4,
                     "failed request does not trigger a retry loop") &&
             require(seen.count == 3,
                     "service error does not invoke the snapshot callback");
  }

  if (passed) {
    passed = require(plainroot_storage_client_request_snapshot_v1(
                         client, &error) == PLAINROOT_STORAGE_OK,
                     "retry after service becomes ready") &&
             pump_until(service, client, seen, 4) &&
             require(seen.revisions[3] == 2,
                     "client recovers after an explicit retry");
  }

  plainroot_storage_client_snapshot *snapshot = nullptr;
  if (passed) {
    service.revision = 3;
    passed = require(plainroot_storage_client_request_snapshot_v1(
                         client, &error) == PLAINROOT_STORAGE_OK,
                     "queue snapshot before a later service error") &&
             pump_service_until_calls(service, 6) &&
             wait_for_client_notification(client);
  }

  if (passed) {
    service.fail_next_snapshot = true;
    passed =
        require(plainroot_storage_client_request_snapshot_v1(client, &error) ==
                    PLAINROOT_STORAGE_OK,
                "queue a service error while a snapshot awaits dispatch") &&
        pump_service_until_calls(service, 7) &&
        pump_until_snapshot_and_not_ready(service, client, seen, 7, 5) &&
        require(seen.revisions[4] == 3,
                "ready snapshot is delivered before a later error") &&
        require(seen.change_flags[4] == PLAINROOT_STORAGE_CHANGE_RESCAN,
                "coalesced snapshot keeps its rescan flag") &&
        require(service.calls == 7,
                "queued service error does not trigger automatic retries");
  }

  if (passed) {
    passed = operation_client_checks(service, client, seen, operations);
  }

  if (passed) {
    service.revision = 1;
    service.calls = 0;
    stop_mock(service);
    passed = require(start_mock(service),
                     "restart service with a fresh catalog revision") &&
             pump_until(service, client, seen, 6, true) &&
             require(seen.revisions[5] == 1,
                     "service restart accepts a reset catalog revision") &&
             require(seen.change_flags[5] == PLAINROOT_STORAGE_CHANGE_RESCAN,
                     "service restart delivers a full rescan snapshot");
  }

  if (passed) {
    passed = require(plainroot_storage_client_get_snapshot_v1(
                         client, &snapshot, &error) == PLAINROOT_STORAGE_OK,
                     "get the cached immutable snapshot");
  }
  plainroot_storage_client_snapshot_release_v1(snapshot);

  if (passed) {
    stop_mock(service);
    passed = pump_until_owner_lost(client, seen) &&
             require(seen.count == 6,
                     "service loss does not publish a stale snapshot");
  }

  if (passed) {
    service.revision = 4;
    passed = require(start_mock(service),
                     "restore service after owner loss") &&
             pump_until(service, client, seen, 7, true) &&
             require(seen.revisions[6] == 4,
                     "client refreshes after service returns");
  }
  plainroot_storage_client_destroy_v1(client);
  stop_mock(service);
  if (!passed)
    return 1;
  std::cout << "plainroot-storage-client: passed\n";
  return 0;
}
