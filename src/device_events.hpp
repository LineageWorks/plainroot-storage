#pragma once

#include <plainroot/storage/storage.h>

#include <sys/sysmacros.h>
#include <sys/types.h>

#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace plainroot::storage::detail {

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

inline uint32_t process_device_event(std::string_view action,
                                     std::string_view identity,
                                     IdRegistry &registry) {
  if (action == "remove")
    registry.invalidate_device(identity);
  return PLAINROOT_STORAGE_CHANGE_BLOCK_DEVICES;
}

} // namespace plainroot::storage::detail
