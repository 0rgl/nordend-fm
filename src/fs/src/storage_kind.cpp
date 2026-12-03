// Storage kind detection (solid-state vs spinning block device).
// Adapted from noctalia-dev/luciole (src/fs/storage_kind.cpp), MIT License,
// Copyright (c) 2026 noctalia-dev.

#include "nordend/fs/storage_kind.hpp"

#include <fcntl.h>
#include <format>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include "nordend/fs/places.hpp"

namespace nordend::fs {

std::optional<MountDevice> mount_device(std::string_view mountinfo, std::uint64_t mount_id) {
    const std::string prefix = std::to_string(mount_id) + ' ';
    while (!mountinfo.empty()) {
        const std::size_t end = mountinfo.find('\n');
        const std::string_view line = mountinfo.substr(0, end);
        mountinfo.remove_prefix(end == std::string_view::npos ? mountinfo.size() : end + 1);
        if (!line.starts_with(prefix)) {
            continue;
        }
        // "<id> <parent> <major>:<minor> <root> <mount point> <opts> [...] - <type> <source>
        // <opts>"
        const std::size_t separator = line.find(" - ");
        if (separator == std::string_view::npos) {
            return std::nullopt;
        }
        std::istringstream ids{std::string{line.substr(prefix.size(), separator - prefix.size())}};
        std::istringstream filesystem{std::string{line.substr(separator + 3)}};
        unsigned parent = 0;
        unsigned major_id = 0;
        unsigned minor_id = 0;
        char colon = 0;
        MountDevice result;
        std::string type;
        if (!(ids >> parent >> major_id >> colon >> minor_id) || colon != ':' ||
            !(filesystem >> type >> result.source)) {
            return std::nullopt;
        }
        result.device = makedev(major_id, minor_id);
        return result;
    }
    return std::nullopt;
}

StorageKind block_storage_kind(dev_t device, const std::filesystem::path& sysfs) {
    std::error_code error;
    std::filesystem::path block = std::filesystem::canonical(
        sysfs / "dev/block" / std::format("{}:{}", major(device), minor(device)), error);
    if (error) {
        return StorageKind::unknown;
    }
    if (std::filesystem::exists(block / "partition", error)) {
        block = block.parent_path();
    }
    // Device-mapper and RAID devices report rotational when any device below them is.
    std::ifstream file{block / "queue/rotational"};
    char flag = 0;
    file >> flag;
    if (flag == '1') {
        return StorageKind::spinning;
    }
    return flag == '0' ? StorageKind::solid_state : StorageKind::unknown;
}

StorageKind storage_kind(const std::filesystem::path& path) {
    struct statx mount{};
    if (::statx(AT_FDCWD, path.c_str(), AT_STATX_DONT_SYNC, STATX_MNT_ID, &mount) != 0 ||
        (mount.stx_mask & STATX_MNT_ID) == 0) {
        return StorageKind::unknown;
    }
    const std::string mountinfo = read_proc_file("/proc/self/mountinfo");
    const std::optional<MountDevice> entry = mount_device(mountinfo, mount.stx_mnt_id);
    if (!entry) {
        return StorageKind::unknown;
    }
    if (major(entry->device) != 0) {
        return block_storage_kind(entry->device);
    }
    // Btrfs reports an anonymous device number; its source still names one of its block devices.
    struct stat source{};
    if (!entry->source.starts_with("/dev/") || ::stat(entry->source.c_str(), &source) != 0 ||
        !S_ISBLK(source.st_mode)) {
        return StorageKind::unknown;
    }
    return block_storage_kind(source.st_rdev);
}

}  // namespace nordend::fs
