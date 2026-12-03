#pragma once

// Parallel local directory tree traversal using Linux getdents64 + fstatat.
// Adapted from noctalia-dev/luciole (src/fs/parallel_tree_walk.h), MIT License,
// Copyright (c) 2026 noctalia-dev.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "nordend/core/worker_pool.hpp"

namespace nordend::fs {

// RAII POSIX file descriptor.
class OwnedFd {
public:
    OwnedFd() = default;

    explicit OwnedFd(int fd) noexcept : fd_{fd} {}

    ~OwnedFd() noexcept;

    OwnedFd(const OwnedFd&) = delete;
    OwnedFd& operator=(const OwnedFd&) = delete;

    OwnedFd(OwnedFd&& other) noexcept : fd_{std::exchange(other.fd_, -1)} {}

    OwnedFd& operator=(OwnedFd&& other) noexcept;

    [[nodiscard]] int get() const noexcept { return fd_; }

    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }

    void reset() noexcept;

private:
    int fd_{-1};
};

[[nodiscard]] bool same_stat_identity(const struct stat& a, const struct stat& b) noexcept;

// Same folder with the same listing: renaming, adding or removing a child changes its timestamps.
[[nodiscard]] bool same_folder_stamp(const struct stat& a, const struct stat& b) noexcept;

// A folder held open while it or any of its subfolders is being listed. Renaming or replacing a
// subfolder changes this folder's timestamps, so one check after the last subfolder finishes
// covers them all.
class OpenFolder {
public:
    // A null `changes` only pins the descriptor, for a root checked by path instead.
    OpenFolder(OwnedFd fd, const struct stat& baseline, std::atomic<std::uint64_t>* changes)
        : fd_{std::move(fd)}, baseline_{baseline}, changes_{changes} {}

    OpenFolder(const OpenFolder&) = delete;
    OpenFolder& operator=(const OpenFolder&) = delete;
    OpenFolder(OpenFolder&&) = delete;
    OpenFolder& operator=(OpenFolder&&) = delete;
    ~OpenFolder();

    [[nodiscard]] int get() const noexcept { return fd_.get(); }

private:
    OwnedFd fd_;
    struct stat baseline_{};
    std::atomic<std::uint64_t>* changes_;
};

// A folder still to be listed: `name` inside the pinned `parent`, opened only by the thread that
// lists it.
struct FolderTask {
    std::shared_ptr<const OpenFolder> parent;
    std::string name;
    struct stat baseline{};
    std::size_t depth{0};
    std::uint32_t node{0};
};

// What one thread of a walk owns; each walk extends it with what that thread gathers.
class WalkThread {
public:
    WalkThread() = default;
    WalkThread(const WalkThread&) = delete;
    WalkThread& operator=(const WalkThread&) = delete;
    WalkThread(WalkThread&&) = delete;
    WalkThread& operator=(WalkThread&&) = delete;
    virtual ~WalkThread() = default;

private:
    friend class ParallelTreeWalk;
    // One listing buffer per recursion depth, since a folder listed in place interrupts its
    // parent's listing.
    std::vector<std::unique_ptr<std::byte[]>> buffers_;
    std::size_t level_{0};
};

// What a walk does with the entries the traversal lists. Called from several threads at once, each
// passing its own WalkThread.
class TreeWalkVisitor {
public:
    TreeWalkVisitor() = default;
    TreeWalkVisitor(const TreeWalkVisitor&) = delete;
    TreeWalkVisitor& operator=(const TreeWalkVisitor&) = delete;
    TreeWalkVisitor(TreeWalkVisitor&&) = delete;
    TreeWalkVisitor& operator=(TreeWalkVisitor&&) = delete;

    // State for a helper thread that is about to start.
    virtual std::unique_ptr<WalkThread> start_thread() = 0;

    // One entry of the folder `listed`, which is open as `folder`. `value` is its fstatat() without
    // following links or triggering automounts.
    virtual void visit(WalkThread& thread, const FolderTask& listed,
                       const std::shared_ptr<const OpenFolder>& folder, std::string_view name,
                       const struct stat& value) = 0;

    // `task`'s folder could not be opened or fully listed, or, with a null `task`, one entry could
    // not be read. `err` is the errno value.
    virtual void failed(WalkThread& thread, const FolderTask* task, int err) = 0;

    // A helper ran out of shared folders. The walk can end before it gets another, so this is its
    // last chance to publish what it gathered.
    virtual void idle(WalkThread& thread) = 0;

protected:
    ~TreeWalkVisitor() = default;
};

// How many threads list a large tree.
enum class WalkThreads : std::uint8_t {
    // One thread, so a network server sees no burst of requests.
    one,
    // Half the logical CPUs (one per physical core with SMT), at most 8. On a warm cache this is as
    // fast as more threads, without their extra CPU time.
    per_core,
    // Two per logical CPU, at most 32, so solid-state storage stays busy while threads wait for
    // metadata reads on a cold cache.
    overlap_disk_reads,
};

struct ParallelTreeWalkLimits {
    std::size_t items{std::numeric_limits<std::size_t>::max()};
    std::size_t depth{128};
    // Reaching it stops the walk like the item limit does; unset walks without a time bound.
    std::optional<std::chrono::steady_clock::time_point> deadline{std::nullopt};
    WalkThreads threads{WalkThreads::per_core};
};

// Lists a local tree with one fstatat() per entry; folders are opened once and listed with
// getdents64(). Folders past the first few thousand items go to a shared stack that helper threads
// drain. The visitor decides what each entry means and which folders to schedule.
class ParallelTreeWalk {
public:
    ParallelTreeWalk(TreeWalkVisitor& visitor, const core::CancelToken& token,
                     ParallelTreeWalkLimits limits);
    ParallelTreeWalk(const ParallelTreeWalk&) = delete;
    ParallelTreeWalk& operator=(const ParallelTreeWalk&) = delete;
    ParallelTreeWalk(ParallelTreeWalk&&) = delete;
    ParallelTreeWalk& operator=(ParallelTreeWalk&&) = delete;
    // An escaping exception still stops and joins the helpers before the visitor goes away.
    ~ParallelTreeWalk();

    // Lists `task`'s folder on this thread, or shares it with helpers once the tree has proven
    // large. A folder at the depth limit is never listed and marks the walk limited.
    void schedule(WalkThread& thread, FolderTask task);

    // Lists shared folders on this thread too, until none are left and no thread can share more.
    void drain(WalkThread& thread);

    // Stops and joins the helpers and frees what only their listing needed, then rethrows any
    // non-filesystem exception a helper hit.
    void finish();

    // Helper thread states, complete once finish() returned.
    [[nodiscard]] const std::vector<std::unique_ptr<WalkThread>>& helper_threads() const noexcept {
        return helper_threads_;
    }

    // True when the walk should stop. Call it with an entry in hand: reaching the item limit marks
    // the walk limited.
    [[nodiscard]] bool stopped();

    // Claims the next item number below the item limit, so threads together never count more than
    // it allows.
    [[nodiscard]] std::optional<std::size_t> reserve_item();

    // False when this folder was already reached under another name, such as through a bind mount.
    [[nodiscard]] bool first_visit(const struct stat& value);

    // Items reserved so far, never more than the item limit.
    [[nodiscard]] std::size_t reserved_items() const noexcept {
        return std::min(items_.load(std::memory_order_relaxed), limits_.items);
    }

    void mark_limited() noexcept { limited_.store(true, std::memory_order_relaxed); }

    [[nodiscard]] bool limited() const noexcept { return limited_.load(std::memory_order_relaxed); }

    // Folders found renamed or replaced while they were listed, since the last call.
    [[nodiscard]] std::uint64_t take_changes() noexcept {
        return changes_.exchange(0, std::memory_order_relaxed);
    }

private:
    bool interrupted();
    void add_helper(const std::unique_lock<std::mutex>& queue_lock);
    void list_children(WalkThread& thread, const FolderTask& task);
    void help(WalkThread& thread);
    void stop_helpers();

    TreeWalkVisitor& visitor_;
    const core::CancelToken& token_;
    ParallelTreeWalkLimits limits_;
    std::atomic<std::size_t> items_{0};
    std::atomic<bool> limited_{false};
    std::atomic<bool> failed_{false};
    // Counted by OpenFolder on whichever thread releases a folder last; declared before the queue
    // that holds them.
    std::atomic<std::uint64_t> changes_{0};

    struct DirectoryKeyHash {
        std::size_t operator()(const std::pair<dev_t, ino_t>& key) const noexcept;
    };

    std::mutex directories_mutex_;
    std::unordered_set<std::pair<dev_t, ino_t>, DirectoryKeyHash> directories_;

    std::mutex queue_mutex_;
    std::condition_variable queue_changed_;
    std::vector<FolderTask> queue_;
    std::size_t active_{0};
    std::size_t idle_helpers_{0};
    bool finished_{false};
    std::exception_ptr failure_;
    std::size_t max_helpers_{0};
    std::vector<std::unique_ptr<WalkThread>> helper_threads_;
    // Last member: joining on destruction happens before anything the helpers use is destroyed.
    std::vector<std::jthread> helpers_;
};

}  // namespace nordend::fs
