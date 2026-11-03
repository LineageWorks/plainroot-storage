#include "device_events.hpp"

#include <plainroot/storage/storage.h>

#include <cerrno>
#include <sys/sysmacros.h>

#include <cstdio>
#include <string>

namespace {

#define CHECK(expression)                                                      \
  do {                                                                         \
    if (!(expression)) {                                                       \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__,  \
                   #expression);                                               \
      return 1;                                                                \
    }                                                                          \
  } while (false)

} // namespace

int main() {
  using plainroot::storage::detail::device_identity;
  using plainroot::storage::detail::filesystem_volume_identity;
  using plainroot::storage::detail::IdRegistry;
  using plainroot::storage::detail::process_device_event;
  using plainroot::storage::detail::parse_initialized_timestamp;
  using plainroot::storage::detail::same_volume_metadata;
  using plainroot::storage::detail::VolumeMetadataIdentity;

  uint64_t initialized_timestamp = 0;
  CHECK(parse_initialized_timestamp("892224580941", initialized_timestamp));
  CHECK(initialized_timestamp == 892224580941ULL);
  CHECK(!parse_initialized_timestamp("", initialized_timestamp));
  CHECK(!parse_initialized_timestamp("892224580941x", initialized_timestamp));
  CHECK(!parse_initialized_timestamp("-1", initialized_timestamp));

  const std::string old_identity = device_identity(makedev(8, 7), 1000);
  const std::string other_identity = device_identity(makedev(8, 8), 1000);
  const std::string new_incarnation = device_identity(makedev(8, 7), 2000);

  CHECK(old_identity == "8:7|1000");
  CHECK(other_identity != old_identity);
  CHECK(new_incarnation != old_identity);

  CHECK(filesystem_volume_identity(old_identity, "vfat", "1234") ==
        filesystem_volume_identity(old_identity, "vfat", "1234"));
  CHECK(filesystem_volume_identity(old_identity, "vfat", "1234") !=
        filesystem_volume_identity(old_identity, "vfat", "5678"));
  CHECK(filesystem_volume_identity(old_identity, "vfat", "1234") !=
        filesystem_volume_identity(old_identity, "exfat", "1234"));

  const VolumeMetadataIdentity original{
      8, 7, 1000, "/dev/sdg1", "/sys/devices/block/sdg/sdg1", "vfat",
      "1234", false};
  CHECK(same_volume_metadata(original, original));
  CHECK(!same_volume_metadata(
      original, VolumeMetadataIdentity{8, 7, 2000, "/dev/sdg1",
                                       "/sys/devices/block/sdg/sdg1", "vfat",
                                       "1234", false}));
  CHECK(!same_volume_metadata(
      original, VolumeMetadataIdentity{8, 8, 1000, "/dev/sdg1",
                                       "/sys/devices/block/sdg/sdg1", "vfat",
                                       "1234", false}));
  CHECK(!same_volume_metadata(
      original, VolumeMetadataIdentity{8, 7, 1000, "/dev/sdh1",
                                       "/sys/devices/block/sdg/sdg1", "vfat",
                                       "1234", false}));
  CHECK(!same_volume_metadata(
      original, VolumeMetadataIdentity{8, 7, 1000, "/dev/sdg1",
                                       "/sys/devices/block/sdh/sdg1", "vfat",
                                       "1234", false}));
  CHECK(!same_volume_metadata(
      original, VolumeMetadataIdentity{8, 7, 1000, "/dev/sdg1",
                                       "/sys/devices/block/sdg/sdg1", "vfat",
                                       "5678", false}));
  CHECK(!same_volume_metadata(
      original, VolumeMetadataIdentity{8, 7, 1000, "/dev/sdg1",
                                       "/sys/devices/block/sdg/sdg1", "exfat",
                                       "1234", false}));
  CHECK(!same_volume_metadata(
      original, VolumeMetadataIdentity{8, 7, 1000, "/dev/sdg1",
                                       "/sys/devices/block/sdg/sdg1", "vfat",
                                       "1234", true}));

  plainroot_storage_error_v1 error{};
  error.struct_size = sizeof(error);
  CHECK(plainroot_storage_snapshot_revalidate_volume_v1(
            nullptr, {"volume", 6}, &error) ==
        PLAINROOT_STORAGE_INVALID_ARGUMENT);
  CHECK(error.native_code == EINVAL);

  IdRegistry registry;
  const std::string drive_key = "D|" + old_identity;
  const std::string block_key = "B|" + old_identity;
  const std::string volume_key =
      "V|" + filesystem_volume_identity(old_identity, "ext4", "uuid-1");
  const std::string other_key = "B|" + other_identity;
  const std::string new_incarnation_key = "B|" + new_incarnation;
  const std::string drive_id = registry.get(drive_key, 'D');
  const std::string block_id = registry.get(block_key, 'B');
  const std::string volume_id = registry.get(volume_key, 'V');
  const std::string other_id = registry.get(other_key, 'B');
  const std::string new_incarnation_id = registry.get(new_incarnation_key, 'B');

  CHECK(process_device_event("add", old_identity, registry) ==
        PLAINROOT_STORAGE_CHANGE_BLOCK_DEVICES);
  CHECK(registry.get(block_key, 'B') == block_id);
  CHECK(process_device_event("change", old_identity, registry) ==
        PLAINROOT_STORAGE_CHANGE_BLOCK_DEVICES);
  CHECK(registry.get(block_key, 'B') == block_id);

  CHECK(process_device_event("remove", old_identity, registry) ==
        PLAINROOT_STORAGE_CHANGE_BLOCK_DEVICES);
  CHECK(registry.get(drive_key, 'D') != drive_id);
  CHECK(registry.get(block_key, 'B') != block_id);
  CHECK(registry.get(volume_key, 'V') != volume_id);
  CHECK(registry.get(other_key, 'B') == other_id);
  CHECK(registry.get(new_incarnation_key, 'B') == new_incarnation_id);

  IdRegistry partial_devices;
  const std::string partial_drive_key = "D|" + old_identity;
  const std::string partial_block_key = "B|" + old_identity;
  const std::string partial_volume_key =
      "V|" + filesystem_volume_identity(old_identity, "ext4", "uuid-1");
  const std::string partial_drive_id =
      partial_devices.get(partial_drive_key, 'D');
  const std::string partial_block_id =
      partial_devices.get(partial_block_key, 'B');
  const std::string partial_volume_id =
      partial_devices.get(partial_volume_key, 'V');
  partial_devices.finish_scan(true, true);
  partial_devices.finish_scan(false, true);
  CHECK(partial_devices.get(partial_drive_key, 'D') == partial_drive_id);
  CHECK(partial_devices.get(partial_block_key, 'B') == partial_block_id);
  CHECK(partial_devices.get(partial_volume_key, 'V') == partial_volume_id);
  partial_devices.finish_scan(true, true);
  partial_devices.finish_scan(true, true);
  CHECK(partial_devices.get(partial_drive_key, 'D') != partial_drive_id);
  CHECK(partial_devices.get(partial_block_key, 'B') != partial_block_id);
  CHECK(partial_devices.get(partial_volume_key, 'V') != partial_volume_id);

  IdRegistry partial_mounts;
  const std::string mount_key = "M|31|1|0:1|tmpfs";
  const std::string mount_id = partial_mounts.get(mount_key, 'M');
  partial_mounts.finish_scan(true, true);
  partial_mounts.finish_scan(true, false);
  CHECK(partial_mounts.get(mount_key, 'M') == mount_id);
  partial_mounts.finish_scan(true, true);
  partial_mounts.finish_scan(true, true);
  CHECK(partial_mounts.get(mount_key, 'M') != mount_id);

  std::puts("plainroot-storage device event handling: passed");
  return 0;
}
