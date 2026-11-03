#include <plainroot/storage/storage.h>

#include "device_events.hpp"

#include <libmount/libmount.h>
#include <libudev.h>

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <fcntl.h>
#include <sys/poll.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

constexpr uint32_t kAllChangeFlags =
    PLAINROOT_STORAGE_CHANGE_BLOCK_DEVICES |
    PLAINROOT_STORAGE_CHANGE_MOUNTS | PLAINROOT_STORAGE_CHANGE_RESCAN;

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
  uint32_t major_number = 0;
  uint32_t minor_number = 0;
  uint64_t initialized_usec = 0;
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
  uint32_t major_number = 0;
  uint32_t minor_number = 0;
  uint32_t flags = 0;
};

struct DeviceOwner {
  explicit DeviceOwner(udev_device *value = nullptr) : value(value) {}
  ~DeviceOwner() {
    if (value != nullptr) udev_device_unref(value);
  }
  DeviceOwner(const DeviceOwner &) = delete;
  DeviceOwner &operator=(const DeviceOwner &) = delete;
  DeviceOwner(DeviceOwner &&other) noexcept : value(other.value) {
    other.value = nullptr;
  }
  DeviceOwner &operator=(DeviceOwner &&other) noexcept {
    if (this == &other) return *this;
    if (value != nullptr) udev_device_unref(value);
    value = other.value;
    other.value = nullptr;
    return *this;
  }
  udev_device *value;
};

struct UdevOwner {
  explicit UdevOwner(udev *value = nullptr) : value(value) {}
  ~UdevOwner() {
    if (value != nullptr) udev_unref(value);
  }
  UdevOwner(const UdevOwner &) = delete;
  UdevOwner &operator=(const UdevOwner &) = delete;
  udev *value;
};

struct TableOwner {
  explicit TableOwner(libmnt_table *value = nullptr) : value(value) {}
  ~TableOwner() {
    if (value != nullptr) mnt_unref_table(value);
  }
  libmnt_table *value;
};

struct IterOwner {
  explicit IterOwner(libmnt_iter *value = nullptr) : value(value) {}
  ~IterOwner() {
    if (value != nullptr) mnt_free_iter(value);
  }
  libmnt_iter *value;
};

struct EnumerateOwner {
  explicit EnumerateOwner(udev_enumerate *value = nullptr) : value(value) {}
  ~EnumerateOwner() {
    if (value != nullptr) udev_enumerate_unref(value);
  }
  udev_enumerate *value;
};

std::string value_or_empty(const char *value) {
  return value == nullptr ? std::string{} : std::string(value);
}

bool parse_u64(const char *text, uint64_t &value) {
  if (text == nullptr || *text == '\0') return false;
  const char *end = text + std::strlen(text);
  const auto parsed = std::from_chars(text, end, value);
  return parsed.ec == std::errc{} && parsed.ptr == end;
}

uint64_t initialized_timestamp_usec(udev_device *device) {
  uint64_t timestamp = 0;
  (void)plainroot::storage::detail::parse_initialized_timestamp(
      value_or_empty(udev_device_get_property_value(device,
                                                     "USEC_INITIALIZED")),
      timestamp);
  return timestamp;
}

std::string entity_identity(char kind, std::string_view identity) {
  std::string key(1, kind);
  key.push_back('|');
  key.append(identity);
  return key;
}

std::string device_identity(udev_device *device) {
  return plainroot::storage::detail::device_identity(
      udev_device_get_devnum(device), initialized_timestamp_usec(device));
}

void append_part(std::string &key, std::string_view part) {
  key.push_back('|');
  key += std::to_string(part.size());
  key.push_back(':');
  key.append(part);
}

bool has_mount_option(std::string_view options, std::string_view wanted) {
  size_t begin = 0;
  while (begin <= options.size()) {
    const size_t end = options.find(',', begin);
    const auto token = options.substr(
        begin, end == std::string_view::npos ? options.size() - begin
                                             : end - begin);
    if (token == wanted) return true;
    if (end == std::string_view::npos) break;
    begin = end + 1;
  }
  return false;
}

std::string stable_mount_identity(const MountRecord &mount) {
  std::string key = std::to_string(mount.mount_id);
  key.push_back('|');
  key += std::to_string(mount.parent_mount_id);
  key.push_back('|');
  key += std::to_string(mount.major_number);
  key.push_back(':');
  key += std::to_string(mount.minor_number);
  append_part(key, mount.filesystem_type);
  return key;
}

plainroot_storage_bytes_v1 bytes(const std::string &value) {
  return {value.empty() ? nullptr : value.data(), value.size()};
}

}  // namespace

struct plainroot_storage_snapshot {
  std::atomic<uint32_t> references{1};
  plainroot_storage_snapshot_info_v1 info{};
  std::vector<DriveRecord> drives;
  std::vector<BlockRecord> block_devices;
  std::vector<VolumeRecord> volumes;
  std::vector<MountRecord> mounts;
};

struct plainroot_storage_catalog {
  std::thread::id owner_thread = std::this_thread::get_id();
  udev *udev_context = nullptr;
  udev_monitor *udev_monitor_handle = nullptr;
  libmnt_monitor *mount_monitor = nullptr;
  int worker_wakeup_fd = -1;
  int notification_fd = -1;
  std::thread worker;
  std::mutex mutex;
  bool stopping = false;
  bool worker_alive = false;
  bool worker_failed = false;
  int worker_error = 0;
  uint32_t pending_change_flags = 0;
  uint64_t next_revision = 0;
  plainroot_storage_snapshot *latest_snapshot = nullptr;
  plainroot::storage::detail::IdRegistry ids;
};

namespace {

void set_error(plainroot_storage_error_v1 *error, int native_code) {
  if (error == nullptr || error->struct_size < sizeof(*error)) return;
  error->native_code = native_code;
}

void release_snapshot(plainroot_storage_snapshot *snapshot) {
  if (snapshot == nullptr) return;
  if (snapshot->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete snapshot;
}

std::string id_for(plainroot_storage_catalog *catalog, char kind,
                   std::string_view identity) {
  return catalog->ids.get(entity_identity(kind, identity), kind);
}

void ensure_drive(plainroot_storage_catalog *catalog,
                  plainroot_storage_snapshot *snapshot,
                  udev_device *disk_device,
                  std::unordered_map<std::string, std::string> &drive_ids) {
  const char *syspath_value = udev_device_get_syspath(disk_device);
  if (syspath_value == nullptr) return;
  const std::string syspath(syspath_value);
  if (drive_ids.find(syspath) != drive_ids.end()) return;

  const std::string identity = device_identity(disk_device);
  DriveRecord drive;
  drive.id = id_for(catalog, 'D', identity);
  drive.sysfs_path = syspath;
  drive.vendor = value_or_empty(
      udev_device_get_property_value(disk_device, "ID_VENDOR_FROM_DATABASE"));
  if (drive.vendor.empty())
    drive.vendor = value_or_empty(udev_device_get_sysattr_value(disk_device,
                                                                 "vendor"));
  drive.model = value_or_empty(
      udev_device_get_property_value(disk_device, "ID_MODEL_FROM_DATABASE"));
  if (drive.model.empty())
    drive.model = value_or_empty(udev_device_get_sysattr_value(disk_device,
                                                                "model"));
  if (value_or_empty(udev_device_get_sysattr_value(disk_device, "removable")) ==
      "1")
    drive.flags |= PLAINROOT_STORAGE_DRIVE_REMOVABLE;
  if (value_or_empty(udev_device_get_property_value(disk_device,
                                                    "ID_CDROM")) == "1")
    drive.flags |= PLAINROOT_STORAGE_DRIVE_OPTICAL;
  drive_ids.emplace(syspath, drive.id);
  snapshot->drives.push_back(std::move(drive));
}

bool parse_mounts(plainroot_storage_snapshot *snapshot,
                  plainroot_storage_catalog *catalog) {
  TableOwner table(mnt_new_table());
  if (table.value == nullptr ||
      mnt_table_parse_file(table.value, "/proc/self/mountinfo") != 0) {
    snapshot->info.flags |= PLAINROOT_STORAGE_SNAPSHOT_PARTIAL;
    ++snapshot->info.warning_count;
    return false;
  }

  IterOwner iterator(mnt_new_iter(MNT_ITER_FORWARD));
  if (iterator.value == nullptr) {
    snapshot->info.flags |= PLAINROOT_STORAGE_SNAPSHOT_PARTIAL;
    ++snapshot->info.warning_count;
    return false;
  }

  libmnt_fs *fs = nullptr;
  int next_result = 0;
  while ((next_result =
              mnt_table_next_fs(table.value, iterator.value, &fs)) == 0) {
    MountRecord mount;
    mount.mount_id = static_cast<uint64_t>(mnt_fs_get_id(fs));
    mount.parent_mount_id =
        static_cast<uint64_t>(mnt_fs_get_parent_id(fs));
    const dev_t devnum = mnt_fs_get_devno(fs);
    mount.major_number = static_cast<uint32_t>(major(devnum));
    mount.minor_number = static_cast<uint32_t>(minor(devnum));
    mount.target = value_or_empty(mnt_fs_get_target(fs));
    mount.filesystem_type = value_or_empty(mnt_fs_get_fstype(fs));
    const char *options = mnt_fs_get_vfs_options(fs);
    if (has_mount_option(value_or_empty(options), "ro"))
      mount.flags |= PLAINROOT_STORAGE_MOUNT_READ_ONLY;
    if (mnt_fs_is_netfs(fs) == 1)
      mount.flags |= PLAINROOT_STORAGE_MOUNT_NETWORK;
    mount.id = id_for(catalog, 'M', stable_mount_identity(mount));
    snapshot->mounts.push_back(std::move(mount));
  }
  if (next_result != 1) {
    snapshot->info.flags |= PLAINROOT_STORAGE_SNAPSHOT_PARTIAL;
    ++snapshot->info.warning_count;
    return false;
  }
  return true;
}

std::unique_ptr<plainroot_storage_snapshot> build_snapshot(
    plainroot_storage_catalog *catalog) {
  auto snapshot = std::make_unique<plainroot_storage_snapshot>();
  snapshot->info.struct_size = sizeof(snapshot->info);
  snapshot->info.revision = ++catalog->next_revision;
  timespec now{};
  if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
    snapshot->info.captured_unix_nanoseconds =
        static_cast<int64_t>(now.tv_sec) * 1000000000LL + now.tv_nsec;
  } else {
    snapshot->info.flags |= PLAINROOT_STORAGE_SNAPSHOT_PARTIAL;
    ++snapshot->info.warning_count;
  }

  bool devices_complete = false;
  std::unordered_map<uint64_t, size_t> block_by_devnum;
  EnumerateOwner enumerate(udev_enumerate_new(catalog->udev_context));
  if (enumerate.value == nullptr) {
    snapshot->info.flags |= PLAINROOT_STORAGE_SNAPSHOT_PARTIAL;
    ++snapshot->info.warning_count;
  } else {
    const int filter_result =
        udev_enumerate_add_match_subsystem(enumerate.value, "block");
    const int scan_result = filter_result == 0
                                ? udev_enumerate_scan_devices(enumerate.value)
                                : -1;
    if (scan_result < 0) {
      snapshot->info.flags |= PLAINROOT_STORAGE_SNAPSHOT_PARTIAL;
      ++snapshot->info.warning_count;
    } else {
      devices_complete = true;
      std::unordered_map<std::string, std::string> drive_ids;
      udev_list_entry *entry = nullptr;
      udev_list_entry_foreach(entry,
                              udev_enumerate_get_list_entry(enumerate.value)) {
        const char *syspath = udev_list_entry_get_name(entry);
        if (syspath == nullptr) {
          devices_complete = false;
          snapshot->info.flags |= PLAINROOT_STORAGE_SNAPSHOT_PARTIAL;
          ++snapshot->info.warning_count;
          continue;
        }
        DeviceOwner device(
            udev_device_new_from_syspath(catalog->udev_context, syspath));
        if (device.value == nullptr) {
          devices_complete = false;
          snapshot->info.flags |= PLAINROOT_STORAGE_SNAPSHOT_PARTIAL;
          ++snapshot->info.warning_count;
          continue;
        }
        const char *devnode = udev_device_get_devnode(device.value);
        const char *devtype = udev_device_get_devtype(device.value);
        if (value_or_empty(devtype) != "disk" &&
            value_or_empty(devtype) != "partition")
          continue;
        if (devnode == nullptr) {
          devices_complete = false;
          snapshot->info.flags |= PLAINROOT_STORAGE_SNAPSHOT_PARTIAL;
          ++snapshot->info.warning_count;
          continue;
        }

        udev_device *drive_device = device.value;
        if (value_or_empty(devtype) == "partition") {
          udev_device *parent = udev_device_get_parent_with_subsystem_devtype(
              device.value, "block", "disk");
          if (parent == nullptr) {
            drive_device = nullptr;
            snapshot->info.flags |= PLAINROOT_STORAGE_SNAPSHOT_PARTIAL;
            ++snapshot->info.warning_count;
          } else {
            drive_device = parent;
          }
        }
        if (drive_device != nullptr)
          ensure_drive(catalog, snapshot.get(), drive_device, drive_ids);

        BlockRecord block;
        const std::string identity = device_identity(device.value);
        block.id = id_for(catalog, 'B', identity);
        const char *drive_syspath = drive_device == nullptr
                                        ? nullptr
                                        : udev_device_get_syspath(drive_device);
        if (drive_syspath != nullptr) {
          const auto found = drive_ids.find(drive_syspath);
          if (found != drive_ids.end()) block.drive_id = found->second;
        }
        block.device_node = devnode;
        block.sysfs_path = value_or_empty(udev_device_get_syspath(device.value));
        block.major_number = static_cast<uint32_t>(major(udev_device_get_devnum(
            device.value)));
        block.minor_number = static_cast<uint32_t>(minor(udev_device_get_devnum(
            device.value)));
        block.initialized_usec = initialized_timestamp_usec(device.value);
        if (value_or_empty(devtype) == "partition")
          block.flags |= PLAINROOT_STORAGE_BLOCK_PARTITION;
        if (value_or_empty(udev_device_get_sysattr_value(device.value, "ro")) ==
            "1")
          block.flags |= PLAINROOT_STORAGE_BLOCK_READ_ONLY;
        if (drive_device != nullptr &&
            value_or_empty(udev_device_get_sysattr_value(drive_device,
                                                         "removable")) == "1")
          block.flags |= PLAINROOT_STORAGE_BLOCK_REMOVABLE;
        uint64_t sectors = 0;
        if (parse_u64(udev_device_get_sysattr_value(device.value, "size"),
                      sectors) &&
            sectors <= UINT64_MAX / 512u)
          block.size_bytes = sectors * 512u;

        std::string fs_type = value_or_empty(
            udev_device_get_property_value(device.value, "ID_FS_TYPE"));
        std::string fs_uuid = value_or_empty(
            udev_device_get_property_value(device.value, "ID_FS_UUID"));
        std::string fs_label = value_or_empty(
            udev_device_get_property_value(device.value, "ID_FS_LABEL"));
        /* udev's blkid rules provide these cached properties. Do not open raw
         * device nodes in the scanner: a slow device must not block catalog
         * shutdown or the application's event loop. */
        const bool recognized = !fs_type.empty();
        if (recognized)
          block.flags |= PLAINROOT_STORAGE_BLOCK_FILESYSTEM_RECOGNIZED;
        else
          block.flags |=
              PLAINROOT_STORAGE_BLOCK_FILESYSTEM_METADATA_UNAVAILABLE;
        const uint64_t dev_key =
            (static_cast<uint64_t>(block.major_number) << 32) |
            block.minor_number;
        const size_t block_index = snapshot->block_devices.size();
        block_by_devnum[dev_key] = block_index;
        snapshot->block_devices.push_back(std::move(block));
        if (recognized) {
          VolumeRecord volume;
          const std::string volume_identity =
              plainroot::storage::detail::filesystem_volume_identity(
                  identity, fs_type, fs_uuid);
          volume.id = id_for(catalog, 'V', volume_identity);
          volume.block_device_id = snapshot->block_devices.back().id;
          volume.filesystem_type = std::move(fs_type);
          volume.filesystem_uuid = std::move(fs_uuid);
          volume.label = std::move(fs_label);
          if ((snapshot->block_devices.back().flags &
               PLAINROOT_STORAGE_BLOCK_READ_ONLY) != 0)
            volume.flags |= PLAINROOT_STORAGE_VOLUME_READ_ONLY;
          snapshot->volumes.push_back(std::move(volume));
        }
      }
    }
  }

  const bool mounts_complete = parse_mounts(snapshot.get(), catalog);
  for (auto &mount : snapshot->mounts) {
    const uint64_t key =
        (static_cast<uint64_t>(mount.major_number) << 32) |
        mount.minor_number;
    const auto found = block_by_devnum.find(key);
    if (found == block_by_devnum.end()) continue;
    auto &block = snapshot->block_devices[found->second];
    mount.flags |= PLAINROOT_STORAGE_MOUNT_BLOCK_BACKED;
    mount.source = block.device_node;
    block.flags |= PLAINROOT_STORAGE_BLOCK_MOUNTED;
    for (auto &volume : snapshot->volumes) {
      if (volume.block_device_id == block.id)
        volume.flags |= PLAINROOT_STORAGE_VOLUME_MOUNTED;
    }
  }

  std::sort(snapshot->drives.begin(), snapshot->drives.end(),
            [](const auto &a, const auto &b) { return a.id < b.id; });
  std::sort(snapshot->block_devices.begin(), snapshot->block_devices.end(),
            [](const auto &a, const auto &b) { return a.id < b.id; });
  std::sort(snapshot->volumes.begin(), snapshot->volumes.end(),
            [](const auto &a, const auto &b) { return a.id < b.id; });
  std::sort(snapshot->mounts.begin(), snapshot->mounts.end(),
            [](const auto &a, const auto &b) {
              return a.target < b.target;
            });
  catalog->ids.finish_scan(devices_complete, mounts_complete);
  return snapshot;
}

void signal_eventfd(int fd) {
  if (fd < 0) return;
  const uint64_t value = 1;
  ssize_t result;
  do {
    result = write(fd, &value, sizeof(value));
  } while (result < 0 && errno == EINTR);
}

void drain_eventfd(int fd) {
  uint64_t value = 0;
  ssize_t result;
  do {
    result = read(fd, &value, sizeof(value));
  } while (result < 0 && errno == EINTR);
}

void publish_snapshot(plainroot_storage_catalog *catalog,
                      std::unique_ptr<plainroot_storage_snapshot> snapshot,
                      uint32_t change_flags) {
  plainroot_storage_snapshot *previous = nullptr;
  {
    std::lock_guard lock(catalog->mutex);
    if (catalog->stopping) return;
    previous = catalog->latest_snapshot;
    catalog->latest_snapshot = snapshot.release();
    catalog->pending_change_flags |= change_flags;
    catalog->worker_failed = false;
    catalog->worker_error = 0;
  }
  release_snapshot(previous);
  signal_eventfd(catalog->notification_fd);
}

void report_worker_failure(plainroot_storage_catalog *catalog, int error,
                           bool terminal = false) {
  {
    std::lock_guard lock(catalog->mutex);
    if (catalog->stopping) return;
    catalog->worker_failed = true;
    catalog->worker_error = error;
    if (terminal) catalog->worker_alive = false;
    catalog->pending_change_flags |= PLAINROOT_STORAGE_CHANGE_RESCAN;
  }
  signal_eventfd(catalog->notification_fd);
}

uint32_t drain_udev_events(plainroot_storage_catalog *catalog) {
  uint32_t flags = 0;
  for (;;) {
    udev_device *device =
        udev_monitor_receive_device(catalog->udev_monitor_handle);
    if (device == nullptr)
      break;
    const char *event_action = udev_device_get_action(device);
    const std::string_view action = event_action == nullptr ? "" : event_action;
    const std::string identity =
        action == "remove" ? device_identity(device) : "";
    flags |= plainroot::storage::detail::process_device_event(action, identity,
                                                              catalog->ids);
    udev_device_unref(device);
  }
  return flags;
}

uint32_t drain_mount_events(plainroot_storage_catalog *catalog) {
  uint32_t flags = 0;
  const int wait_result = mnt_monitor_wait(catalog->mount_monitor, 0);
  if (wait_result > 0) {
    const char *filename = nullptr;
    int type = 0;
    int change_result = 0;
    while ((change_result = mnt_monitor_next_change(
                catalog->mount_monitor, &filename, &type)) == 0) {
      (void)filename;
      (void)type;
      flags |= PLAINROOT_STORAGE_CHANGE_MOUNTS;
    }
    if (change_result < 0)
      flags |= PLAINROOT_STORAGE_CHANGE_RESCAN;
    if (flags == 0) flags |= PLAINROOT_STORAGE_CHANGE_MOUNTS;
  } else if (wait_result < 0) {
    flags |= PLAINROOT_STORAGE_CHANGE_MOUNTS |
             PLAINROOT_STORAGE_CHANGE_RESCAN;
  }
  return flags;
}

void scanner_loop(plainroot_storage_catalog *catalog) {
  pollfd descriptors[3]{};
  descriptors[0].fd = udev_monitor_get_fd(catalog->udev_monitor_handle);
  descriptors[0].events = POLLIN;
  descriptors[1].fd = mnt_monitor_get_fd(catalog->mount_monitor);
  descriptors[1].events = POLLIN | POLLPRI;
  descriptors[2].fd = catalog->worker_wakeup_fd;
  descriptors[2].events = POLLIN;
  uint32_t next_flags = kAllChangeFlags;

  for (;;) {
    int ready;
    do {
      ready = poll(descriptors, 3, -1);
    } while (ready < 0 && errno == EINTR);
    if (ready < 0) {
      report_worker_failure(catalog, errno, true);
      return;
    }

    if ((descriptors[2].revents & POLLIN) != 0) {
      drain_eventfd(catalog->worker_wakeup_fd);
      std::lock_guard lock(catalog->mutex);
      if (catalog->stopping) return;
      next_flags |= PLAINROOT_STORAGE_CHANGE_RESCAN;
    }
    if ((descriptors[0].revents & POLLIN) != 0) {
      const uint32_t udev_flags = drain_udev_events(catalog);
      next_flags |= udev_flags;
      if (udev_flags == 0)
        next_flags |= PLAINROOT_STORAGE_CHANGE_BLOCK_DEVICES |
                      PLAINROOT_STORAGE_CHANGE_RESCAN;
    }
    if ((descriptors[1].revents & (POLLIN | POLLPRI)) != 0) {
      const uint32_t mount_flags = drain_mount_events(catalog);
      next_flags |= mount_flags;
      if (mount_flags == 0)
        next_flags |= PLAINROOT_STORAGE_CHANGE_MOUNTS |
                      PLAINROOT_STORAGE_CHANGE_RESCAN;
    }

    for (const auto &descriptor : descriptors) {
      if ((descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
        report_worker_failure(catalog, EIO, true);
        return;
      }
    }
    for (auto &descriptor : descriptors) descriptor.revents = 0;
    if (next_flags == 0) continue;

    try {
      auto snapshot = build_snapshot(catalog);
      publish_snapshot(catalog, std::move(snapshot), next_flags);
      next_flags = 0;
    } catch (const std::bad_alloc &) {
      report_worker_failure(catalog, ENOMEM);
      next_flags = PLAINROOT_STORAGE_CHANGE_RESCAN;
    } catch (...) {
      report_worker_failure(catalog, EIO);
      next_flags = PLAINROOT_STORAGE_CHANGE_RESCAN;
    }
  }
}

void scanner_thread(plainroot_storage_catalog *catalog) {
  try {
    scanner_loop(catalog);
  } catch (const std::bad_alloc &) {
    report_worker_failure(catalog, ENOMEM, true);
  } catch (...) {
    report_worker_failure(catalog, EIO, true);
  }
}

bool thread_matches_owner(const plainroot_storage_catalog *catalog) {
  return catalog != nullptr &&
         catalog->owner_thread == std::this_thread::get_id();
}

void cleanup_catalog(plainroot_storage_catalog *catalog) {
  if (catalog->worker.joinable()) catalog->worker.join();
  if (catalog->latest_snapshot != nullptr)
    release_snapshot(catalog->latest_snapshot);
  if (catalog->udev_monitor_handle != nullptr)
    udev_monitor_unref(catalog->udev_monitor_handle);
  if (catalog->udev_context != nullptr) udev_unref(catalog->udev_context);
  if (catalog->mount_monitor != nullptr)
    mnt_unref_monitor(catalog->mount_monitor);
  if (catalog->worker_wakeup_fd >= 0) close(catalog->worker_wakeup_fd);
  if (catalog->notification_fd >= 0) close(catalog->notification_fd);
  delete catalog;
}

template <typename Struct>
bool prepare_output(Struct *output) {
  return output != nullptr && output->struct_size >= sizeof(Struct);
}

const VolumeRecord *find_unique_volume(
    const plainroot_storage_snapshot *snapshot, std::string_view id) {
  const VolumeRecord *found = nullptr;
  for (const auto &volume : snapshot->volumes) {
    if (volume.id != id) continue;
    if (found != nullptr) return nullptr;
    found = &volume;
  }
  return found;
}

const BlockRecord *find_unique_block(
    const plainroot_storage_snapshot *snapshot, std::string_view id) {
  const BlockRecord *found = nullptr;
  for (const auto &block : snapshot->block_devices) {
    if (block.id != id) continue;
    if (found != nullptr) return nullptr;
    found = &block;
  }
  return found;
}

bool is_missing_device_error(int error) {
  return error == ENOENT || error == ENODEV || error == ENXIO ||
         error == ENOTDIR;
}

}  // namespace

extern "C" {

plainroot_storage_result_v1 plainroot_storage_catalog_create_v1(
    plainroot_storage_catalog **output, plainroot_storage_error_v1 *error) {
  set_error(error, 0);
  if (output == nullptr) {
    set_error(error, EINVAL);
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  *output = nullptr;
  try {
    auto catalog = std::make_unique<plainroot_storage_catalog>();
    catalog->udev_context = udev_new();
    if (catalog->udev_context == nullptr) {
      set_error(error, errno == 0 ? ENOMEM : errno);
      cleanup_catalog(catalog.release());
      return PLAINROOT_STORAGE_IO_ERROR;
    }
    catalog->udev_monitor_handle =
        udev_monitor_new_from_netlink(catalog->udev_context, "udev");
    const int filter_result =
        catalog->udev_monitor_handle == nullptr
            ? -ENOMEM
            : udev_monitor_filter_add_match_subsystem_devtype(
                  catalog->udev_monitor_handle, "block", nullptr);
    const int update_result =
        filter_result < 0 ? filter_result
                          : udev_monitor_filter_update(
                                catalog->udev_monitor_handle);
    const int receive_result =
        update_result < 0
            ? update_result
            : udev_monitor_enable_receiving(catalog->udev_monitor_handle);
    if (receive_result < 0) {
      const int native = errno == 0 ? EIO : errno;
      set_error(error, native);
      cleanup_catalog(catalog.release());
      return PLAINROOT_STORAGE_IO_ERROR;
    }
    catalog->mount_monitor = mnt_new_monitor();
    const int mount_enable_result =
        catalog->mount_monitor == nullptr
            ? -ENOMEM
            : mnt_monitor_enable_mountinfo(catalog->mount_monitor, 1);
    const int mount_fd = mount_enable_result == 0
                             ? mnt_monitor_get_fd(catalog->mount_monitor)
                             : -1;
    if (mount_enable_result != 0 || mount_fd < 0) {
      const int native = mount_enable_result != 0
                             ? -mount_enable_result
                             : -mount_fd;
      set_error(error, native == 0 ? ENOTSUP : native);
      cleanup_catalog(catalog.release());
      return PLAINROOT_STORAGE_NOT_SUPPORTED;
    }
    const int udev_fd = udev_monitor_get_fd(catalog->udev_monitor_handle);
    if (udev_fd < 0) {
      set_error(error, errno == 0 ? EIO : errno);
      cleanup_catalog(catalog.release());
      return PLAINROOT_STORAGE_IO_ERROR;
    }
    const int fd_flags = fcntl(udev_fd, F_GETFL, 0);
    if (fd_flags < 0 || fcntl(udev_fd, F_SETFL, fd_flags | O_NONBLOCK) < 0) {
      set_error(error, errno);
      cleanup_catalog(catalog.release());
      return PLAINROOT_STORAGE_IO_ERROR;
    }
    catalog->worker_wakeup_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    catalog->notification_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (catalog->worker_wakeup_fd < 0 || catalog->notification_fd < 0) {
      const int native = errno;
      set_error(error, native);
      cleanup_catalog(catalog.release());
      return PLAINROOT_STORAGE_IO_ERROR;
    }
    auto *raw = catalog.release();
    try {
      raw->worker_alive = true;
      raw->worker = std::thread(scanner_thread, raw);
    } catch (...) {
      cleanup_catalog(raw);
      set_error(error, EAGAIN);
      return PLAINROOT_STORAGE_IO_ERROR;
    }
    signal_eventfd(raw->worker_wakeup_fd);
    *output = raw;
    return PLAINROOT_STORAGE_OK;
  } catch (const std::bad_alloc &) {
    set_error(error, ENOMEM);
    return PLAINROOT_STORAGE_OUT_OF_MEMORY;
  } catch (...) {
    set_error(error, EIO);
    return PLAINROOT_STORAGE_IO_ERROR;
  }
}

int plainroot_storage_catalog_notification_fd_v1(
    const plainroot_storage_catalog *catalog) {
  return catalog == nullptr ? -1 : catalog->notification_fd;
}

plainroot_storage_result_v1 plainroot_storage_catalog_dispatch_v1(
    plainroot_storage_catalog *catalog,
    plainroot_storage_snapshot_callback_v1 callback, void *user_data,
    size_t *dispatched, plainroot_storage_error_v1 *error) {
  set_error(error, 0);
  if (dispatched != nullptr) *dispatched = 0;
  if (catalog == nullptr) {
    set_error(error, EINVAL);
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  if (!thread_matches_owner(catalog)) return PLAINROOT_STORAGE_WRONG_THREAD;
  drain_eventfd(catalog->notification_fd);
  plainroot_storage_snapshot *snapshot = nullptr;
  uint32_t change_flags = 0;
  bool worker_failed = false;
  int worker_error = 0;
  {
    std::lock_guard lock(catalog->mutex);
    change_flags = catalog->pending_change_flags;
    catalog->pending_change_flags = 0;
    worker_failed = catalog->worker_failed;
    worker_error = catalog->worker_error;
    snapshot = catalog->latest_snapshot;
    if (snapshot != nullptr)
      snapshot->references.fetch_add(1, std::memory_order_relaxed);
  }
  if (!worker_failed && snapshot != nullptr && change_flags != 0 &&
      callback != nullptr) {
    try {
      callback(snapshot, change_flags, user_data);
      if (dispatched != nullptr) *dispatched = 1;
    } catch (...) {
      release_snapshot(snapshot);
      set_error(error, EFAULT);
      return PLAINROOT_STORAGE_IO_ERROR;
    }
  }
  release_snapshot(snapshot);
  if (worker_failed) {
    set_error(error, worker_error);
    return PLAINROOT_STORAGE_IO_ERROR;
  }
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1 plainroot_storage_catalog_request_refresh_v1(
    plainroot_storage_catalog *catalog) {
  if (catalog == nullptr) return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  {
    std::lock_guard lock(catalog->mutex);
    if (catalog->stopping) return PLAINROOT_STORAGE_SHUTTING_DOWN;
    if (!catalog->worker_alive) return PLAINROOT_STORAGE_IO_ERROR;
  }
  signal_eventfd(catalog->worker_wakeup_fd);
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1 plainroot_storage_catalog_get_snapshot_v1(
    plainroot_storage_catalog *catalog,
    plainroot_storage_snapshot **output) {
  if (output == nullptr) return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  *output = nullptr;
  if (catalog == nullptr) return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  std::lock_guard lock(catalog->mutex);
  if (catalog->worker_failed) return PLAINROOT_STORAGE_IO_ERROR;
  if (catalog->latest_snapshot == nullptr) {
    return PLAINROOT_STORAGE_NOT_READY;
  }
  catalog->latest_snapshot->references.fetch_add(1, std::memory_order_relaxed);
  *output = catalog->latest_snapshot;
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1 plainroot_storage_catalog_release_v1(
    plainroot_storage_catalog *catalog) {
  if (catalog == nullptr) return PLAINROOT_STORAGE_OK;
  if (!thread_matches_owner(catalog)) return PLAINROOT_STORAGE_WRONG_THREAD;
  {
    std::lock_guard lock(catalog->mutex);
    catalog->stopping = true;
  }
  signal_eventfd(catalog->worker_wakeup_fd);
  cleanup_catalog(catalog);
  return PLAINROOT_STORAGE_OK;
}

void plainroot_storage_snapshot_retain_v1(
    plainroot_storage_snapshot *snapshot) {
  if (snapshot != nullptr)
    snapshot->references.fetch_add(1, std::memory_order_relaxed);
}

void plainroot_storage_snapshot_release_v1(
    plainroot_storage_snapshot *snapshot) {
  release_snapshot(snapshot);
}

plainroot_storage_result_v1 plainroot_storage_snapshot_get_info_v1(
    const plainroot_storage_snapshot *snapshot,
    plainroot_storage_snapshot_info_v1 *output) {
  if (snapshot == nullptr || !prepare_output(output))
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  *output = snapshot->info;
  return PLAINROOT_STORAGE_OK;
}

size_t plainroot_storage_snapshot_drive_count_v1(
    const plainroot_storage_snapshot *snapshot) {
  return snapshot == nullptr ? 0 : snapshot->drives.size();
}

size_t plainroot_storage_snapshot_block_device_count_v1(
    const plainroot_storage_snapshot *snapshot) {
  return snapshot == nullptr ? 0 : snapshot->block_devices.size();
}

size_t plainroot_storage_snapshot_volume_count_v1(
    const plainroot_storage_snapshot *snapshot) {
  return snapshot == nullptr ? 0 : snapshot->volumes.size();
}

size_t plainroot_storage_snapshot_mount_count_v1(
    const plainroot_storage_snapshot *snapshot) {
  return snapshot == nullptr ? 0 : snapshot->mounts.size();
}

plainroot_storage_result_v1 plainroot_storage_snapshot_get_drive_v1(
    const plainroot_storage_snapshot *snapshot, size_t index,
    plainroot_storage_drive_v1 *output) {
  if (snapshot == nullptr || !prepare_output(output))
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  if (index >= snapshot->drives.size())
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  const auto &drive = snapshot->drives[index];
  const uint32_t caller_size = output->struct_size;
  *output = {};
  output->struct_size = caller_size;
  output->flags = drive.flags;
  output->id = bytes(drive.id);
  output->sysfs_path = bytes(drive.sysfs_path);
  output->vendor = bytes(drive.vendor);
  output->model = bytes(drive.model);
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1 plainroot_storage_snapshot_get_block_device_v1(
    const plainroot_storage_snapshot *snapshot, size_t index,
    plainroot_storage_block_device_v1 *output) {
  if (snapshot == nullptr || !prepare_output(output))
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  if (index >= snapshot->block_devices.size())
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  const auto &block = snapshot->block_devices[index];
  const uint32_t caller_size = output->struct_size;
  *output = {};
  output->struct_size = caller_size;
  output->flags = block.flags;
  output->id = bytes(block.id);
  output->drive_id = bytes(block.drive_id);
  output->device_node = bytes(block.device_node);
  output->sysfs_path = bytes(block.sysfs_path);
  output->size_bytes = block.size_bytes;
  output->device_major = block.major_number;
  output->device_minor = block.minor_number;
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1 plainroot_storage_snapshot_get_volume_v1(
    const plainroot_storage_snapshot *snapshot, size_t index,
    plainroot_storage_volume_v1 *output) {
  if (snapshot == nullptr || !prepare_output(output))
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  if (index >= snapshot->volumes.size())
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  const auto &volume = snapshot->volumes[index];
  const uint32_t caller_size = output->struct_size;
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

plainroot_storage_result_v1
plainroot_storage_snapshot_revalidate_volume_v1(
    const plainroot_storage_snapshot *snapshot,
    plainroot_storage_bytes_v1 volume_id,
    plainroot_storage_error_v1 *error) {
  set_error(error, 0);
  if (snapshot == nullptr || volume_id.data == nullptr || volume_id.size == 0) {
    set_error(error, EINVAL);
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  if ((snapshot->info.flags & PLAINROOT_STORAGE_SNAPSHOT_PARTIAL) != 0)
    return PLAINROOT_STORAGE_INCOMPLETE;

  try {
    const std::string_view requested_id(volume_id.data, volume_id.size);
    const VolumeRecord *volume = find_unique_volume(snapshot, requested_id);
    if (volume == nullptr) return PLAINROOT_STORAGE_STALE;
    const BlockRecord *block =
        find_unique_block(snapshot, volume->block_device_id);
    if (block == nullptr || block->initialized_usec == 0 ||
        (block->flags & PLAINROOT_STORAGE_BLOCK_FILESYSTEM_RECOGNIZED) == 0 ||
        (block->flags &
         PLAINROOT_STORAGE_BLOCK_FILESYSTEM_METADATA_UNAVAILABLE) != 0 ||
        block->device_node.compare(0, 5, "/dev/") != 0)
      return PLAINROOT_STORAGE_STALE;

    const dev_t expected_devnum =
        makedev(block->major_number, block->minor_number);
    if (static_cast<uint32_t>(major(expected_devnum)) != block->major_number ||
        static_cast<uint32_t>(minor(expected_devnum)) != block->minor_number)
      return PLAINROOT_STORAGE_STALE;

    UdevOwner context(udev_new());
    if (context.value == nullptr) {
      set_error(error, errno == 0 ? ENOMEM : errno);
      return PLAINROOT_STORAGE_IO_ERROR;
    }
    DeviceOwner current(
        udev_device_new_from_devnum(context.value, 'b', expected_devnum));
    if (current.value == nullptr) return PLAINROOT_STORAGE_STALE;

    const dev_t current_devnum = udev_device_get_devnum(current.value);
    if (current_devnum != expected_devnum)
      return PLAINROOT_STORAGE_STALE;

    const char *read_only =
        udev_device_get_sysattr_value(current.value, "ro");
    if (read_only == nullptr ||
        (std::strcmp(read_only, "0") != 0 && std::strcmp(read_only, "1") != 0)) {
      set_error(error, EIO);
      return PLAINROOT_STORAGE_IO_ERROR;
    }
    const bool expected_read_only =
        (block->flags & PLAINROOT_STORAGE_BLOCK_READ_ONLY) != 0;
    if ((std::strcmp(read_only, "1") == 0) != expected_read_only)
      return PLAINROOT_STORAGE_STALE;

    struct stat node_status {};
    if (stat(block->device_node.c_str(), &node_status) < 0) {
      const int native = errno;
      if (is_missing_device_error(native)) {
        set_error(error, native);
        return PLAINROOT_STORAGE_STALE;
      }
      set_error(error, native);
      return PLAINROOT_STORAGE_IO_ERROR;
    }
    if (!S_ISBLK(node_status.st_mode) ||
        major(node_status.st_rdev) != block->major_number ||
        minor(node_status.st_rdev) != block->minor_number)
      return PLAINROOT_STORAGE_STALE;

    const std::string current_node =
        value_or_empty(udev_device_get_devnode(current.value));
    const std::string current_syspath =
        value_or_empty(udev_device_get_syspath(current.value));
    const std::string current_filesystem_type = value_or_empty(
        udev_device_get_property_value(current.value, "ID_FS_TYPE"));
    const std::string current_filesystem_uuid = value_or_empty(
        udev_device_get_property_value(current.value, "ID_FS_UUID"));
    const auto expected_metadata =
        plainroot::storage::detail::VolumeMetadataIdentity{
            block->major_number,
            block->minor_number,
            block->initialized_usec,
            block->device_node,
            block->sysfs_path,
            volume->filesystem_type,
            volume->filesystem_uuid,
            expected_read_only};
    const auto current_metadata =
        plainroot::storage::detail::VolumeMetadataIdentity{
            static_cast<uint32_t>(major(current_devnum)),
            static_cast<uint32_t>(minor(current_devnum)),
            initialized_timestamp_usec(current.value),
            current_node,
            current_syspath,
            current_filesystem_type,
            current_filesystem_uuid,
            std::strcmp(read_only, "1") == 0};
    if (!plainroot::storage::detail::same_volume_metadata(expected_metadata,
                                                         current_metadata))
      return PLAINROOT_STORAGE_STALE;

    return PLAINROOT_STORAGE_OK;
  } catch (const std::bad_alloc &) {
    set_error(error, ENOMEM);
    return PLAINROOT_STORAGE_OUT_OF_MEMORY;
  } catch (...) {
    set_error(error, EIO);
    return PLAINROOT_STORAGE_IO_ERROR;
  }
}

plainroot_storage_result_v1 plainroot_storage_snapshot_get_mount_v1(
    const plainroot_storage_snapshot *snapshot, size_t index,
    plainroot_storage_mount_v1 *output) {
  if (snapshot == nullptr || !prepare_output(output))
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  if (index >= snapshot->mounts.size())
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  const auto &mount = snapshot->mounts[index];
  const uint32_t caller_size = output->struct_size;
  *output = {};
  output->struct_size = caller_size;
  output->flags = mount.flags;
  output->id = bytes(mount.id);
  output->source = bytes(mount.source);
  output->target = bytes(mount.target);
  output->filesystem_type = bytes(mount.filesystem_type);
  output->mount_id = mount.mount_id;
  output->parent_mount_id = mount.parent_mount_id;
  output->device_major = mount.major_number;
  output->device_minor = mount.minor_number;
  return PLAINROOT_STORAGE_OK;
}

}  // extern "C"
