#include <plainroot/storage/client.h>

#include <systemd/sd-bus-vtable.h>
#include <systemd/sd-bus.h>

#include <poll.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

namespace {

constexpr char kBusName[] = "org.plainroot.Storaged";
constexpr char kObjectPath[] = "/org/plainroot/Storaged";
constexpr char kInterface[] = "org.plainroot.Storaged1";

struct MockService {
  sd_bus *bus = nullptr;
  sd_bus_slot *slot = nullptr;
  uint64_t revision = 1;
  unsigned int calls = 0;
  bool fail_next_snapshot = false;
};

struct SeenSnapshots {
  unsigned int count = 0;
  uint64_t revisions[6]{};
  uint32_t change_flags[6]{};
  bool records_valid = true;
  bool callback_on_owner_thread = true;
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

const sd_bus_vtable kVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD(
        "GetSnapshot", "",
        "txuua(ayayayayu)a(ayayayaytuuu)a(ayayayayayu)a(ayayayayttuuu)",
        get_snapshot, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("SnapshotChanged", "tu", 0),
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
  if (seen.count < 6) {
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

bool pump_until(MockService &service, plainroot_storage_client *client,
                SeenSnapshots &seen, unsigned int expected_count) {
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
  bool passed =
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
    service.revision = 1;
    service.calls = 0;
    stop_mock(service);
    passed = require(start_mock(service),
                     "restart service with a fresh catalog revision") &&
             pump_until(service, client, seen, 6) &&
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
  plainroot_storage_client_destroy_v1(client);
  stop_mock(service);
  if (!passed)
    return 1;
  std::cout << "plainroot-storage-client: passed\n";
  return 0;
}
