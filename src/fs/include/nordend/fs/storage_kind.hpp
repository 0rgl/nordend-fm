#pragma once

// Storage kind detection (solid-state vs spinning block device).
// Adapted from noctalia-dev/luciole (src/fs/storage_kind.h), MIT License,
// Copyright (c) 2026 noctalia-dev.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>

namespace nordend::fs {

enum class StorageKind : std::uint8_t { unknown, solid_state, spinning };

struct MountDevice {
    dev_t device{0};
    std::string source;
};

// Parses one entry matching mount_id from /proc/self/mountinfo's text.
[[nodiscard]] std::optional<MountDevice> mount_device(std::string_view mountinfo,
                                                      std::uint64_t mount_id);

// Reads queue/rotational for device under sysfs (defaults to /sys).
[[nodiscard]] StorageKind block_storage_kind(dev_t device,
                                             const std::filesystem::path& sysfs = "/sys");

// Detects whether path resides on solid-state or spinning storage.
[[nodiscard]] StorageKind storage_kind(const std::filesystem::path& path);

}  // namespace nordend::fs
