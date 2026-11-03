#pragma once

#include <plainroot/storage/storage.h>

#include <charconv>
#include <sys/sysmacros.h>
#include <sys/types.h>

#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace plainroot::storage::detail {

inline bool parse_initialized_timestamp(std::string_view value,
                                        uint64_t &timestamp) noexcept {
  if (value.empty()) return false;
  uint64_t parsed = 0;
  const auto [end, error] =
      std::from_chars(value.data(), value.data() + value.size(), parsed);
  if (error != std::errc{} || end != value.data() + value.size()) return false;
  timestamp = parsed;
  return true;
}

struct IdRegistry {
  uint64_t next = 0;
  std::unordered_map<std::string, std::string> ids;
  std::unordered_set<std::string> active;

  std::string get(std::string key, char prefix) {
    active.insert(key);
    const auto found = ids.find(key);
    if (found != ids.end())
      return found->second;
    std::string id(1, prefix);
    id.push_back('-');
    id += std::to_string(++next);
    ids.emplace(std::move(key), id);
    return id;
  }

  void invalidate_device(std::string_view identity) {
    for (char kind : {'D', 'B', 'V'}) {
      std::string prefix(1, kind);
      prefix.push_back('|');
      prefix.append(identity);
      for (auto it = ids.begin(); it != ids.end();) {
        if (it->first.starts_with(prefix)) {
          active.erase(it->first);
          it = ids.erase(it);
        } else {
          ++it;
        }
      }
    }
  }

  void finish_scan(bool devices_complete, bool mounts_complete) {
    for (auto it = ids.begin(); it != ids.end();) {
      const bool device_entity =
          !it->first.empty() &&
          (it->first.front() == 'D' || it->first.front() == 'B' ||
           it->first.front() == 'V');
      const bool mount_entity = !it->first.empty() && it->first.front() == 'M';
      const bool can_prune = (device_entity && devices_complete) ||
                             (mount_entity && mounts_complete);
      if (can_prune && active.find(it->first) == active.end())
        it = ids.erase(it);
      else
        ++it;
    }
    active.clear();
  }
};

inline std::string device_identity(dev_t devnum, uint64_t initialized) {
  std::string key = std::to_string(major(devnum));
  key.push_back(':');
  key += std::to_string(minor(devnum));
  key.push_back('|');
  key += std::to_string(initialized);
  return key;
}

inline void append_identity_part(std::string &key, std::string_view part) {
  key.push_back('|');
  key += std::to_string(part.size());
  key.push_back(':');
  key.append(part);
}

inline std::string filesystem_volume_identity(
    std::string_view block_identity, std::string_view filesystem_type,
    std::string_view filesystem_uuid) {
  std::string key(block_identity);
  append_identity_part(key, filesystem_type);
  append_identity_part(key, filesystem_uuid);
  return key;
}

struct VolumeMetadataIdentity {
  uint32_t device_major = 0;
  uint32_t device_minor = 0;
  uint64_t initialized_usec = 0;
  std::string_view device_node;
  std::string_view sysfs_path;
  std::string_view filesystem_type;
  std::string_view filesystem_uuid;
  bool read_only = false;
};

inline bool same_volume_metadata(const VolumeMetadataIdentity &left,
                                 const VolumeMetadataIdentity &right) {
  return left.device_major == right.device_major &&
         left.device_minor == right.device_minor &&
         left.initialized_usec == right.initialized_usec &&
         left.device_node == right.device_node &&
         left.sysfs_path == right.sysfs_path &&
         left.filesystem_type == right.filesystem_type &&
         left.filesystem_uuid == right.filesystem_uuid &&
         left.read_only == right.read_only;
}

inline uint32_t process_device_event(std::string_view action,
                                     std::string_view identity,
                                     IdRegistry &registry) {
  if (action == "remove")
    registry.invalidate_device(identity);
  return PLAINROOT_STORAGE_CHANGE_BLOCK_DEVICES;
}

} // namespace plainroot::storage::detail
