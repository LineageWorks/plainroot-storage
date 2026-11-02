#include <plainroot/storage/storage.h>

#include <poll.h>
#include <sys/mount.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kWaitLimit = std::chrono::seconds(8);

struct Observation {
  std::string_view target;
  uint64_t revision = 0;
  uint32_t change_flags = 0;
  size_t mount_count = 0;
  bool callback_seen = false;
  bool callback_failed = false;
  bool revalidation_contract_valid = false;
  bool target_present = false;
  bool target_is_tmpfs = false;
  bool target_is_block_backed = false;
  bool target_is_network = false;
  bool target_has_source = false;
};

struct CatalogGuard {
  plainroot_storage_catalog *catalog = nullptr;

  ~CatalogGuard() {
    if (catalog != nullptr)
      (void)plainroot_storage_catalog_release_v1(catalog);
  }
};

struct MountGuard {
  const char *target = nullptr;
  bool mounted = false;

  ~MountGuard() {
    if (mounted && umount(target) != 0)
      std::fprintf(stderr, "cleanup: unable to unmount test tmpfs: %s\n",
                   std::strerror(errno));
  }

  bool unmount() {
    if (!mounted)
      return true;
    if (umount(target) != 0) {
      std::fprintf(stderr, "FAIL: unmount test tmpfs: %s\n",
                   std::strerror(errno));
      return false;
    }
    mounted = false;
    return true;
  }
};

bool same_bytes(plainroot_storage_bytes_v1 value, std::string_view expected) {
  return value.size == expected.size() &&
         (value.size == 0 ||
          (value.data != nullptr &&
           std::memcmp(value.data, expected.data(), value.size) == 0));
}

void observe_snapshot(const plainroot_storage_snapshot *snapshot,
                      uint32_t change_flags, void *user_data) {
  auto &observation = *static_cast<Observation *>(user_data);
  observation.callback_seen = true;
  observation.callback_failed = false;
  observation.change_flags = change_flags;
  observation.target_present = false;
  observation.target_is_tmpfs = false;
  observation.target_is_block_backed = false;
  observation.target_is_network = false;
  observation.target_has_source = false;

  plainroot_storage_snapshot_info_v1 info{};
  info.struct_size = sizeof(info);
  if (plainroot_storage_snapshot_get_info_v1(snapshot, &info) !=
      PLAINROOT_STORAGE_OK) {
    observation.callback_failed = true;
    return;
  }
  observation.revision = info.revision;
  plainroot_storage_error_v1 revalidation_error{};
  revalidation_error.struct_size = sizeof(revalidation_error);
  constexpr char missing_volume_id[] = "not-a-volume";
  const auto revalidation_result =
      plainroot_storage_snapshot_revalidate_volume_v1(
          snapshot, {missing_volume_id, sizeof(missing_volume_id) - 1},
          &revalidation_error);
  const auto expected_revalidation_result =
      (info.flags & PLAINROOT_STORAGE_SNAPSHOT_PARTIAL) != 0U
          ? PLAINROOT_STORAGE_INCOMPLETE
          : PLAINROOT_STORAGE_STALE;
  observation.revalidation_contract_valid =
      revalidation_result == expected_revalidation_result;
  observation.mount_count = plainroot_storage_snapshot_mount_count_v1(snapshot);
  for (size_t index = 0; index < observation.mount_count; ++index) {
    plainroot_storage_mount_v1 mount{};
    mount.struct_size = sizeof(mount);
    if (plainroot_storage_snapshot_get_mount_v1(snapshot, index, &mount) !=
        PLAINROOT_STORAGE_OK) {
      observation.callback_failed = true;
      return;
    }
    if (!same_bytes(mount.target, observation.target))
      continue;

    observation.target_present = true;
    observation.target_is_tmpfs = same_bytes(mount.filesystem_type, "tmpfs");
    observation.target_is_block_backed =
        (mount.flags & PLAINROOT_STORAGE_MOUNT_BLOCK_BACKED) != 0U;
    observation.target_is_network =
        (mount.flags & PLAINROOT_STORAGE_MOUNT_NETWORK) != 0U;
    observation.target_has_source = mount.source.size != 0U;
    break;
  }
}

bool dispatch_until(plainroot_storage_catalog *catalog, int notification_fd,
                    Observation &observation, uint64_t after_revision,
                    bool target_present, const char *stage) {
  const auto deadline = Clock::now() + kWaitLimit;
  while (Clock::now() < deadline) {
    if (observation.callback_failed) {
      std::fprintf(stderr, "FAIL: invalid storage snapshot during %s\n", stage);
      return false;
    }
    if (observation.callback_seen && observation.revision > after_revision &&
        observation.target_present == target_present)
      return true;

    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                              Clock::now());
    const auto timeout =
        static_cast<int>(std::clamp<int64_t>(remaining.count(), 1, 1000));
    pollfd descriptor{notification_fd, POLLIN, 0};
    int result;
    do {
      result = poll(&descriptor, 1, timeout);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
      std::fprintf(stderr, "FAIL: poll storage notifications: %s\n",
                   std::strerror(errno));
      return false;
    }
    if (result == 0)
      continue;
    if ((descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      std::fprintf(stderr, "FAIL: storage notification descriptor failed\n");
      return false;
    }
    if ((descriptor.revents & POLLIN) == 0)
      continue;

    size_t dispatched = 0;
    plainroot_storage_error_v1 error{};
    error.struct_size = sizeof(error);
    const auto status = plainroot_storage_catalog_dispatch_v1(
        catalog, observe_snapshot, &observation, &dispatched, &error);
    if (status != PLAINROOT_STORAGE_OK) {
      std::fprintf(
          stderr,
          "FAIL: dispatch storage snapshot during %s: result=%u errno=%d\n",
          stage, static_cast<unsigned int>(status), error.native_code);
      return false;
    }
    if (dispatched > 1U) {
      std::fprintf(stderr, "FAIL: catalog dispatched more than one snapshot\n");
      return false;
    }
  }

  std::fprintf(stderr,
               "FAIL: timed out waiting for storage snapshot during %s "
               "(revision=%llu target_present=%u)\n",
               stage, static_cast<unsigned long long>(observation.revision),
               observation.target_present ? 1U : 0U);
  return false;
}

bool require_mount_change(const Observation &observation, const char *stage) {
  if ((observation.change_flags & PLAINROOT_STORAGE_CHANGE_MOUNTS) == 0U) {
    std::fprintf(stderr,
                 "FAIL: %s snapshot did not include MOUNTS change flag\n",
                 stage);
    return false;
  }
  return true;
}

} // namespace

int main(int argc, char **argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s MOUNT_TARGET\n", argv[0]);
    return 2;
  }
  const std::string_view target(argv[1]);
  struct stat target_status{};
  if (stat(argv[1], &target_status) != 0 || !S_ISDIR(target_status.st_mode)) {
    std::fprintf(stderr, "FAIL: mount target is not an existing directory\n");
    return 1;
  }

  if (mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) {
    std::fprintf(stderr,
                 "SKIP: cannot make the private namespace private: %s\n",
                 std::strerror(errno));
    return errno == EPERM || errno == EACCES ? 77 : 1;
  }

  CatalogGuard owner;
  plainroot_storage_error_v1 error{};
  error.struct_size = sizeof(error);
  const auto create_result =
      plainroot_storage_catalog_create_v1(&owner.catalog, &error);
  if (create_result != PLAINROOT_STORAGE_OK) {
    std::fprintf(stderr, "FAIL: create storage catalog: result=%u errno=%d\n",
                 static_cast<unsigned int>(create_result), error.native_code);
    return 1;
  }

  const int notification_fd =
      plainroot_storage_catalog_notification_fd_v1(owner.catalog);
  if (notification_fd < 0) {
    std::fprintf(stderr, "FAIL: catalog has no notification descriptor\n");
    return 1;
  }
  Observation observation{target};
  if (!dispatch_until(owner.catalog, notification_fd, observation, 0U, false,
                      "initial scan"))
    return 1;
  if (!observation.revalidation_contract_valid) {
    std::fprintf(stderr,
                 "FAIL: volume revalidation did not reject an unknown id "
                 "according to snapshot completeness\n");
    return 1;
  }
  const auto initial_revision = observation.revision;
  std::printf("initial revision=%llu mounts=%zu\n",
              static_cast<unsigned long long>(initial_revision),
              observation.mount_count);

  MountGuard mount_guard{argv[1]};
  if (mount("tmpfs", argv[1], "tmpfs", MS_NODEV | MS_NOSUID, "size=64k") != 0) {
    const int native = errno;
    if (native == EPERM || native == EACCES) {
      std::fprintf(stderr, "SKIP: private tmpfs mount is unavailable: %s\n",
                   std::strerror(native));
      return 77;
    }
    std::fprintf(stderr, "FAIL: mount private tmpfs: %s\n",
                 std::strerror(native));
    return 1;
  }
  mount_guard.mounted = true;

  if (!dispatch_until(owner.catalog, notification_fd, observation,
                      initial_revision, true, "mount addition"))
    return 1;
  if (!require_mount_change(observation, "mount addition"))
    return 1;
  if (!observation.target_is_tmpfs || observation.target_is_block_backed ||
      observation.target_is_network || observation.target_has_source) {
    std::fprintf(stderr,
                 "FAIL: tmpfs mount was misclassified or exposed a source\n");
    return 1;
  }
  const auto mounted_revision = observation.revision;
  std::printf("mounted revision=%llu\n",
              static_cast<unsigned long long>(mounted_revision));

  if (!mount_guard.unmount())
    return 1;
  if (!dispatch_until(owner.catalog, notification_fd, observation,
                      mounted_revision, false, "mount removal") ||
      !require_mount_change(observation, "mount removal"))
    return 1;
  std::printf("unmounted revision=%llu\n",
              static_cast<unsigned long long>(observation.revision));
  return 0;
}
