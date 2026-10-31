#include <plainroot/storage/storage.h>

#include <poll.h>
#include <signal.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string_view>

namespace {

volatile sig_atomic_t stop_requested = 0;

void handle_signal(int) { stop_requested = 1; }

std::string_view view(plainroot_storage_bytes_v1 value) {
  if (value.data == nullptr) return {};
  return {value.data, value.size};
}

void write_json_string(std::string_view value) {
  std::cout.put('"');
  for (size_t i = 0; i < value.size();) {
    const unsigned char c = static_cast<unsigned char>(value[i]);
    if (c == '"') {
      std::cout << "\\\"";
      ++i;
    } else if (c == '\\') {
      std::cout << "\\\\";
      ++i;
    } else if (c == '\b') {
      std::cout << "\\b";
      ++i;
    } else if (c == '\f') {
      std::cout << "\\f";
      ++i;
    } else if (c == '\n') {
      std::cout << "\\n";
      ++i;
    } else if (c == '\r') {
      std::cout << "\\r";
      ++i;
    } else if (c == '\t') {
      std::cout << "\\t";
      ++i;
    } else if (c < 0x20) {
      constexpr char hex[] = "0123456789abcdef";
      std::cout << "\\u00" << hex[c >> 4] << hex[c & 0x0f];
      ++i;
    } else if (c < 0x80) {
      std::cout.put(static_cast<char>(c));
      ++i;
    } else {
      size_t length = 0;
      uint32_t codepoint = 0;
      if ((c & 0xe0) == 0xc0) {
        length = 2;
        codepoint = c & 0x1f;
      } else if ((c & 0xf0) == 0xe0) {
        length = 3;
        codepoint = c & 0x0f;
      } else if ((c & 0xf8) == 0xf0) {
        length = 4;
        codepoint = c & 0x07;
      }
      bool valid = length != 0 && i + length <= value.size();
      if (valid) {
        for (size_t j = 1; j < length; ++j) {
          const unsigned char next =
              static_cast<unsigned char>(value[i + j]);
          if ((next & 0xc0) != 0x80) {
            valid = false;
            break;
          }
          codepoint = (codepoint << 6) | (next & 0x3f);
        }
      }
      if (valid) {
        const uint32_t minimum = length == 2 ? 0x80
                                  : length == 3 ? 0x800
                                                : 0x10000;
        valid = codepoint >= minimum && codepoint <= 0x10ffff &&
                !(codepoint >= 0xd800 && codepoint <= 0xdfff);
      }
      if (valid) {
        std::cout.write(value.data() + i, static_cast<std::streamsize>(length));
        i += length;
      } else {
        constexpr char hex[] = "0123456789abcdef";
        std::cout << "\\u00" << hex[c >> 4] << hex[c & 0x0f];
        ++i;
      }
    }
  }
  std::cout.put('"');
}

void emit_string(std::string_view name, plainroot_storage_bytes_v1 value,
                 bool &first) {
  if (!first) std::cout << ',';
  first = false;
  write_json_string(name);
  std::cout << ':';
  write_json_string(view(value));
}

void emit_snapshot(const plainroot_storage_snapshot *snapshot) {
  plainroot_storage_snapshot_info_v1 info{};
  info.struct_size = sizeof(info);
  if (plainroot_storage_snapshot_get_info_v1(snapshot, &info) !=
      PLAINROOT_STORAGE_OK)
    return;

  std::cout << "{\"schema_version\":1,\"revision\":" << info.revision
            << ",\"captured_unix_nanoseconds\":"
            << info.captured_unix_nanoseconds << ",\"partial\":"
            << ((info.flags & PLAINROOT_STORAGE_SNAPSHOT_PARTIAL) ? "true"
                                                                  : "false")
            << ",\"warning_count\":" << info.warning_count;

  std::cout << ",\"drives\":[";
  for (size_t i = 0; i < plainroot_storage_snapshot_drive_count_v1(snapshot);
       ++i) {
    plainroot_storage_drive_v1 drive{};
    drive.struct_size = sizeof(drive);
    if (plainroot_storage_snapshot_get_drive_v1(snapshot, i, &drive) !=
        PLAINROOT_STORAGE_OK)
      continue;
    if (i != 0) std::cout << ',';
    std::cout << "{\"flags\":" << drive.flags;
    bool first = false;
    emit_string("id", drive.id, first);
    emit_string("sysfs_path", drive.sysfs_path, first);
    emit_string("vendor", drive.vendor, first);
    emit_string("model", drive.model, first);
    std::cout << '}';
  }

  std::cout << "],\"block_devices\":[";
  for (size_t i = 0;
       i < plainroot_storage_snapshot_block_device_count_v1(snapshot); ++i) {
    plainroot_storage_block_device_v1 block{};
    block.struct_size = sizeof(block);
    if (plainroot_storage_snapshot_get_block_device_v1(snapshot, i, &block) !=
        PLAINROOT_STORAGE_OK)
      continue;
    if (i != 0) std::cout << ',';
    std::cout << "{\"flags\":" << block.flags << ",\"size_bytes\":"
              << block.size_bytes << ",\"device_major\":"
              << block.device_major << ",\"device_minor\":"
              << block.device_minor;
    bool first = false;
    emit_string("id", block.id, first);
    emit_string("drive_id", block.drive_id, first);
    emit_string("device_node", block.device_node, first);
    emit_string("sysfs_path", block.sysfs_path, first);
    std::cout << '}';
  }

  std::cout << "],\"volumes\":[";
  for (size_t i = 0; i < plainroot_storage_snapshot_volume_count_v1(snapshot);
       ++i) {
    plainroot_storage_volume_v1 volume{};
    volume.struct_size = sizeof(volume);
    if (plainroot_storage_snapshot_get_volume_v1(snapshot, i, &volume) !=
        PLAINROOT_STORAGE_OK)
      continue;
    if (i != 0) std::cout << ',';
    std::cout << "{\"flags\":" << volume.flags;
    bool first = false;
    emit_string("id", volume.id, first);
    emit_string("block_device_id", volume.block_device_id, first);
    emit_string("filesystem_type", volume.filesystem_type, first);
    emit_string("filesystem_uuid", volume.filesystem_uuid, first);
    emit_string("label", volume.label, first);
    std::cout << '}';
  }

  std::cout << "],\"mounts\":[";
  for (size_t i = 0; i < plainroot_storage_snapshot_mount_count_v1(snapshot);
       ++i) {
    plainroot_storage_mount_v1 mount{};
    mount.struct_size = sizeof(mount);
    if (plainroot_storage_snapshot_get_mount_v1(snapshot, i, &mount) !=
        PLAINROOT_STORAGE_OK)
      continue;
    if (i != 0) std::cout << ',';
    std::cout << "{\"flags\":" << mount.flags << ",\"mount_id\":"
              << mount.mount_id << ",\"parent_mount_id\":"
              << mount.parent_mount_id << ",\"device_major\":"
              << mount.device_major << ",\"device_minor\":"
              << mount.device_minor;
    bool first = false;
    emit_string("id", mount.id, first);
    emit_string("source", mount.source, first);
    emit_string("target", mount.target, first);
    emit_string("filesystem_type", mount.filesystem_type, first);
    std::cout << '}';
  }
  std::cout << "]}\n";
  std::cout.flush();
}

void snapshot_ready(const plainroot_storage_snapshot *snapshot,
                    uint32_t, void *) {
  emit_snapshot(snapshot);
}

bool wait_for_notification(plainroot_storage_catalog *catalog) {
  pollfd descriptor{};
  descriptor.fd = plainroot_storage_catalog_notification_fd_v1(catalog);
  descriptor.events = POLLIN;
  for (;;) {
    /* A finite timeout avoids losing a stop signal delivered just before
     * poll begins waiting. */
    const int result = poll(&descriptor, 1, 500);
    if (result > 0) return (descriptor.revents & POLLIN) != 0;
    if (result == 0) {
      if (stop_requested) return false;
      continue;
    }
    if (result < 0 && errno == EINTR) {
      if (stop_requested) return false;
      continue;
    }
    return false;
  }
}

int report_result(plainroot_storage_result_v1 result,
                  const plainroot_storage_error_v1 &error) {
  std::cerr << "plainroot-storage-inspect: operation failed (result="
            << static_cast<int>(result) << ", errno=" << error.native_code
            << ")\n";
  return 1;
}

int run_list(plainroot_storage_catalog *catalog) {
  for (;;) {
    plainroot_storage_snapshot *snapshot = nullptr;
    const auto result =
        plainroot_storage_catalog_get_snapshot_v1(catalog, &snapshot);
    if (result == PLAINROOT_STORAGE_OK) {
      emit_snapshot(snapshot);
      plainroot_storage_snapshot_release_v1(snapshot);
      return std::cout ? 0 : 1;
    }
    if (result != PLAINROOT_STORAGE_NOT_READY) {
      plainroot_storage_error_v1 error{};
      error.struct_size = sizeof(error);
      return report_result(result, error);
    }
    if (!wait_for_notification(catalog)) return 1;
    plainroot_storage_error_v1 error{};
    error.struct_size = sizeof(error);
    const auto dispatch_result = plainroot_storage_catalog_dispatch_v1(
        catalog, nullptr, nullptr, nullptr, &error);
    if (dispatch_result != PLAINROOT_STORAGE_OK)
      return report_result(dispatch_result, error);
  }
}

int run_watch(plainroot_storage_catalog *catalog) {
  struct sigaction action {};
  action.sa_handler = handle_signal;
  sigemptyset(&action.sa_mask);
  sigaction(SIGINT, &action, nullptr);
  sigaction(SIGTERM, &action, nullptr);

  while (!stop_requested) {
    if (!wait_for_notification(catalog)) break;
    plainroot_storage_error_v1 error{};
    error.struct_size = sizeof(error);
    size_t dispatched = 0;
    const auto result = plainroot_storage_catalog_dispatch_v1(
        catalog, snapshot_ready, nullptr, &dispatched, &error);
    if (result != PLAINROOT_STORAGE_OK) return report_result(result, error);
  }
  return 0;
}

void usage() {
  std::cerr << "Usage: plainroot-storage-inspect [list|watch]\n";
}

}  // namespace

int main(int argc, char **argv) {
  const std::string_view command = argc > 1 ? argv[1] : "list";
  if (argc > 2 || (command != "list" && command != "watch")) {
    usage();
    return 2;
  }

  plainroot_storage_catalog *catalog = nullptr;
  plainroot_storage_error_v1 error{};
  error.struct_size = sizeof(error);
  const auto create_result =
      plainroot_storage_catalog_create_v1(&catalog, &error);
  if (create_result != PLAINROOT_STORAGE_OK)
    return report_result(create_result, error);

  const int result = command == "watch" ? run_watch(catalog)
                                         : run_list(catalog);
  const auto release_result = plainroot_storage_catalog_release_v1(catalog);
  if (release_result != PLAINROOT_STORAGE_OK) return 1;
  return result;
}
