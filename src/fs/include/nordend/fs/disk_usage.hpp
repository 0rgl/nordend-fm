#pragma once

// Disk usage tree representation and parallel native scanner.
// Adapted from noctalia-dev/luciole (src/fs/disk_usage.h), MIT License,
// Copyright (c) 2026 noctalia-dev.

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "nordend/core/worker_pool.hpp"

namespace nordend::fs {

inline constexpr std::uint32_t kDiskUsageNoParent = std::numeric_limits<std::uint32_t>::max();
inline constexpr std::uint32_t kDiskUsageNoFolder = std::numeric_limits<std::uint32_t>::max();

enum class DiskUsagePhase : std::uint8_t { idle, running, complete, cancelled, unsupported, error };

// One item of a scanned tree. What only a folder needs lives in DiskUsageTree::folders, so files
// take 24 bytes each.
struct DiskUsageNode {
    // Packed by DiskUsageNames::keep(): 16-bit byte length followed by raw bytes.
    const char* text{nullptr};
    std::uint64_t bytes{0};
    std::uint32_t parent{kDiskUsageNoParent};
    // Index into DiskUsageTree::folders, or kDiskUsageNoFolder for non-folders.
    std::uint32_t folder{kDiskUsageNoFolder};

    [[nodiscard]] std::string_view name() const;

    [[nodiscard]] bool is_directory() const noexcept { return folder != kDiskUsageNoFolder; }
};

struct DiskUsageFolder {
    // Regular files and folders anywhere below this folder.
    std::uint32_t files{0};
    std::uint32_t folders{0};
    // Direct children's node indices, largest first, in DiskUsageTree::children.
    std::uint32_t first_child{0};
    std::uint32_t child_count{0};
    bool unreadable{false};
};

// Node names packed into stable blocks, each prefixed by a 16-bit length.
class DiskUsageNames {
public:
    const char* keep(std::string_view name);
    void move_into(std::vector<std::unique_ptr<char[]>>& blocks);

private:
    std::vector<std::unique_ptr<char[]>> blocks_;
    char* next_{nullptr};
    std::size_t free_{0};
};

// Lock-free writeable power-of-two block array: items never move as the tree grows, so worker
// threads can store distinct indices concurrently without copying.
template <class Item>
class DiskUsageBlocks {
    static_assert(std::is_trivially_destructible_v<Item>,
                  "blocks are released without running destructors");

public:
    DiskUsageBlocks() = default;

    DiskUsageBlocks(std::initializer_list<Item> items) {
        for (const Item& item : items) {
            store(size_++, item);
        }
    }

    DiskUsageBlocks(const DiskUsageBlocks&) = delete;
    DiskUsageBlocks& operator=(const DiskUsageBlocks&) = delete;

    DiskUsageBlocks(DiskUsageBlocks&& other) noexcept { *this = std::move(other); }

    DiskUsageBlocks& operator=(DiskUsageBlocks&& other) noexcept {
        if (this != &other) {
            release();
            for (unsigned block = 0; block < kBlockCount; ++block) {
                blocks_[block].store(other.blocks_[block].exchange(nullptr));
            }
            size_ = std::exchange(other.size_, 0);
        }
        return *this;
    }

    ~DiskUsageBlocks() { release(); }

    Item& operator[](std::size_t index) {
        const Slot slot = block_slot(index);
        return blocks_[slot.block].load(std::memory_order_relaxed)[slot.offset];
    }

    const Item& operator[](std::size_t index) const {
        const Slot slot = block_slot(index);
        return blocks_[slot.block].load(std::memory_order_relaxed)[slot.offset];
    }

    [[nodiscard]] std::size_t size() const noexcept { return size_; }

    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }

    void store(std::size_t index, const Item& item) {
        const Slot slot = block_slot(index);
        std::atomic<Item*>& block = blocks_[slot.block];
        Item* items = block.load(std::memory_order_acquire);
        if (items == nullptr) {
            auto* fresh = static_cast<Item*>(
                ::operator new((std::size_t{1} << (kFirstBlockBits + slot.block)) * sizeof(Item)));
            if (block.compare_exchange_strong(items, fresh, std::memory_order_acq_rel)) {
                items = fresh;
            } else {
                ::operator delete(fresh);
            }
        }
        new (items + slot.offset) Item(item);
    }

    void set_size(std::size_t size) noexcept { size_ = size; }

private:
    static constexpr unsigned kFirstBlockBits = 10;
    static constexpr unsigned kBlockCount = 33 - kFirstBlockBits;

    struct Slot {
        unsigned block;
        std::size_t offset;
    };

    static Slot block_slot(std::size_t index) noexcept {
        const std::uint64_t shifted =
            static_cast<std::uint64_t>(index) + (std::uint64_t{1} << kFirstBlockBits);
        const auto block = static_cast<unsigned>(std::bit_width(shifted)) - 1U - kFirstBlockBits;
        return {block, static_cast<std::size_t>(shifted -
                                                (std::uint64_t{1} << (kFirstBlockBits + block)))};
    }

    void release() noexcept {
        for (std::atomic<Item*>& block : blocks_) {
            ::operator delete(block.exchange(nullptr));
        }
        size_ = 0;
    }

    std::array<std::atomic<Item*>, kBlockCount> blocks_{};
    std::size_t size_{0};
};

struct DiskUsageTree {
    std::filesystem::path root{"/"};
    DiskUsageBlocks<DiskUsageNode> nodes;
    DiskUsageBlocks<DiskUsageFolder> folders;
    std::vector<std::uint32_t> children;
    std::vector<std::unique_ptr<char[]>> names;
    std::optional<std::uint64_t> filesystem_total_bytes;
    std::optional<std::uint64_t> filesystem_free_bytes;

    [[nodiscard]] const DiskUsageFolder* folder_of(std::uint32_t index) const noexcept;
    [[nodiscard]] std::span<const std::uint32_t> children_of(std::uint32_t index) const noexcept;
    [[nodiscard]] std::filesystem::path path_of(std::uint32_t index) const;
    [[nodiscard]] std::vector<std::uint32_t> path_indices(std::uint32_t index) const;
};

struct DiskUsageLimits {
    std::size_t items{2'000'000};
    std::size_t depth{128};
};

struct DiskUsageSnapshot {
    DiskUsagePhase phase{DiskUsagePhase::idle};
    std::filesystem::path root;
    std::uint64_t bytes{0};
    std::uint64_t files{0};
    std::uint64_t folders{0};
    std::uint64_t unavailable{0};
    std::uint64_t skipped_mounts{0};
    std::uint64_t changed{0};
    bool limited{false};
    bool overflow{false};
    std::string error;
    std::shared_ptr<const DiskUsageTree> tree;

    [[nodiscard]] bool partial() const noexcept {
        return unavailable != 0 || skipped_mounts != 0 || changed != 0 || limited || overflow ||
               phase == DiskUsagePhase::cancelled;
    }
};

// Scans root's allocated disk space (st_blocks * 512) on one filesystem, deduplicating hard links
// deterministically under their lexicographically first path. Blocking: call on a worker.
[[nodiscard]] DiskUsageSnapshot walk_disk_usage(
    const std::filesystem::path& root, const core::CancelToken& token,
    const std::function<void(const DiskUsageSnapshot&)>& progress = {},
    DiskUsageLimits limits = {});

}  // namespace nordend::fs
