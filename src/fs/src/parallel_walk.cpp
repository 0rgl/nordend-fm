// Parallel local directory tree traversal using Linux getdents64 + fstatat.
// Adapted from noctalia-dev/luciole (src/fs/parallel_tree_walk.cpp), MIT License,
// Copyright (c) 2026 noctalia-dev.

#include "nordend/fs/parallel_walk.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <system_error>
#include <unistd.h>

namespace nordend::fs {
namespace {

// Small folders finish before a helper thread could start, so only trees past this size are shared.
constexpr std::size_t kParallelAfterItems = 4096;
// Each queued folder pins its parent's descriptor; past this a thread walks the next folder itself.
constexpr std::size_t kMaxQueuedFolders = 256;
// Warm trees are bound by kernel CPU time. One thread per physical core keeps CPU time low.
constexpr unsigned kMaxPerCoreThreads = 8;
// On a cold cache most threads wait for metadata reads; solid-state storage benefits from overlap.
constexpr unsigned kMaxOverlapThreads = 32;
// Same size glibc's readdir() uses, reused per depth instead of allocated per folder.
constexpr std::size_t kListingBufferBytes = 32 * 1024;
// With 64-bit file offsets, Linux getdents64 matches dirent record layout.
static_assert(offsetof(dirent, d_reclen) == 16 && offsetof(dirent, d_name) == 19);

unsigned walk_threads(WalkThreads threads) {
    const unsigned logical = std::max(std::thread::hardware_concurrency(), 1U);
    switch (threads) {
        case WalkThreads::one:
            return 1;
        case WalkThreads::per_core:
            return std::clamp(logical / 2U, 1U, kMaxPerCoreThreads);
        case WalkThreads::overlap_disk_reads:
            return std::min(logical * 2U, kMaxOverlapThreads);
    }
    return 1;
}

}  // namespace

OwnedFd::~OwnedFd() noexcept { reset(); }

OwnedFd& OwnedFd::operator=(OwnedFd&& other) noexcept {
    if (this != &other) {
        reset();
        fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
}

void OwnedFd::reset() noexcept {
    if (fd_ >= 0) {
        ::close(std::exchange(fd_, -1));
    }
}

bool same_stat_identity(const struct stat& a, const struct stat& b) noexcept {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

bool same_folder_stamp(const struct stat& a, const struct stat& b) noexcept {
    return same_stat_identity(a, b) && a.st_mtim.tv_sec == b.st_mtim.tv_sec &&
           a.st_mtim.tv_nsec == b.st_mtim.tv_nsec && a.st_ctim.tv_sec == b.st_ctim.tv_sec &&
           a.st_ctim.tv_nsec == b.st_ctim.tv_nsec && a.st_size == b.st_size;
}

OpenFolder::~OpenFolder() {
    struct stat current{};
    if (changes_ != nullptr &&
        (::fstat(fd_.get(), &current) != 0 || !same_folder_stamp(baseline_, current))) {
        changes_->fetch_add(1, std::memory_order_relaxed);
    }
}

std::size_t ParallelTreeWalk::DirectoryKeyHash::operator()(
    const std::pair<dev_t, ino_t>& key) const noexcept {
    return std::hash<std::uint64_t>{}(static_cast<std::uint64_t>(key.second) ^
                                      (static_cast<std::uint64_t>(key.first) << 32U));
}

ParallelTreeWalk::ParallelTreeWalk(TreeWalkVisitor& visitor, const core::CancelToken& token,
                                   ParallelTreeWalkLimits limits)
    : visitor_{visitor},
      token_{token},
      limits_{limits},
      max_helpers_{walk_threads(limits.threads) - 1U} {}

ParallelTreeWalk::~ParallelTreeWalk() {
    failed_.store(true, std::memory_order_relaxed);
    stop_helpers();
}

void ParallelTreeWalk::finish() {
    stop_helpers();
    directories_ = {};
    for (const std::unique_ptr<WalkThread>& thread : helper_threads_) {
        thread->buffers_.clear();
    }
    if (failure_) {
        std::rethrow_exception(failure_);
    }
}

bool ParallelTreeWalk::interrupted() {
    if (token_.cancelled() || failed_.load(std::memory_order_relaxed)) {
        return true;
    }
    if (limits_.deadline && std::chrono::steady_clock::now() >= *limits_.deadline) {
        mark_limited();
        return true;
    }
    return false;
}

bool ParallelTreeWalk::stopped() {
    if (interrupted()) {
        return true;
    }
    if (items_.load(std::memory_order_relaxed) >= limits_.items) {
        mark_limited();
        return true;
    }
    return false;
}

std::optional<std::size_t> ParallelTreeWalk::reserve_item() {
    const std::size_t item = items_.fetch_add(1, std::memory_order_relaxed);
    if (item < limits_.items) {
        return item;
    }
    mark_limited();
    return std::nullopt;
}

bool ParallelTreeWalk::first_visit(const struct stat& value) {
    const std::scoped_lock lock{directories_mutex_};
    return directories_.emplace(value.st_dev, value.st_ino).second;
}

void ParallelTreeWalk::schedule(WalkThread& thread, FolderTask task) {
    if (task.depth >= limits_.depth) {
        mark_limited();
        return;
    }
    if (task.depth != 0 && max_helpers_ > 0 &&
        items_.load(std::memory_order_relaxed) >= kParallelAfterItems) {
        std::unique_lock lock{queue_mutex_};
        if (queue_.size() < kMaxQueuedFolders) {
            queue_.push_back(std::move(task));
            add_helper(lock);
            lock.unlock();
            queue_changed_.notify_one();
            return;
        }
    }
    list_children(thread, task);
}

void ParallelTreeWalk::add_helper(const std::unique_lock<std::mutex>& /*queue_lock*/) {
    if (finished_ || helpers_.size() >= max_helpers_ || queue_.size() <= idle_helpers_) {
        return;
    }
    WalkThread& thread = *helper_threads_.emplace_back(visitor_.start_thread());
    try {
        helpers_.emplace_back([this, &thread] { help(thread); });
    } catch (const std::system_error&) {
        helper_threads_.pop_back();
        max_helpers_ = helpers_.size();
    }
}

void ParallelTreeWalk::list_children(WalkThread& thread, const FolderTask& task) {
    if (interrupted()) {
        return;
    }
    const int raw_fd = ::openat(task.parent->get(), task.name.c_str(),
                                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (raw_fd < 0) {
        visitor_.failed(thread, &task, errno);
        return;
    }
    OwnedFd opened{raw_fd};
    struct stat opened_stat{};
    if (::fstat(opened.get(), &opened_stat) != 0) {
        visitor_.failed(thread, &task, errno);
        return;
    }
    // Refuse to count whatever replaced the folder between fstatat() and openat().
    if (!same_stat_identity(task.baseline, opened_stat)) {
        changes_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const auto folder =
        std::make_shared<const OpenFolder>(std::move(opened), task.baseline, &changes_);
    if (thread.buffers_.size() <= thread.level_) {
        thread.buffers_.push_back(std::make_unique<std::byte[]>(kListingBufferBytes));
    }
    std::byte* const buffer = thread.buffers_[thread.level_].get();
    ++thread.level_;

    const struct LevelGuard {
        std::size_t& level;

        ~LevelGuard() { --level; }
    } guard{thread.level_};

    while (!interrupted()) {
        const long filled = ::syscall(SYS_getdents64, folder->get(), buffer, kListingBufferBytes);
        if (filled <= 0) {
            if (filled < 0) {
                visitor_.failed(thread, &task, errno);
            }
            break;
        }
        for (long offset = 0; offset < filled;) {
            const auto* const item =
                reinterpret_cast<const struct dirent*>(buffer + offset);  // NOLINT
            offset += item->d_reclen;
            const std::string_view name{static_cast<const char*>(item->d_name)};
            if (name == "." || name == "..") {
                continue;
            }
            if (stopped()) {
                return;
            }
            struct stat value{};
            if (::fstatat(folder->get(), item->d_name, &value,
                          AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT) != 0) {
                visitor_.failed(thread, nullptr, errno);
                continue;
            }
            visitor_.visit(thread, task, folder, name, value);
        }
    }
}

void ParallelTreeWalk::drain(WalkThread& thread) {
    std::unique_lock lock{queue_mutex_};
    for (;;) {
        if (queue_.empty()) {
            if (active_ == 0) {
                queue_changed_.notify_all();
                return;
            }
            ++idle_helpers_;
            queue_changed_.wait(lock, [this] { return !queue_.empty() || active_ == 0; });
            --idle_helpers_;
            continue;
        }
        FolderTask task = std::move(queue_.back());
        queue_.pop_back();
        ++active_;
        lock.unlock();
        list_children(thread, task);
        lock.lock();
        --active_;
    }
}

void ParallelTreeWalk::help(WalkThread& thread) {
    try {
        std::unique_lock lock{queue_mutex_};
        while (!finished_) {
            if (queue_.empty()) {
                ++idle_helpers_;
                queue_changed_.wait(lock, [this] { return finished_ || !queue_.empty(); });
                --idle_helpers_;
                continue;
            }
            FolderTask task = std::move(queue_.back());
            queue_.pop_back();
            ++active_;
            lock.unlock();
            list_children(thread, task);
            lock.lock();
            if (queue_.empty()) {
                lock.unlock();
                visitor_.idle(thread);
                lock.lock();
            }
            if (--active_ == 0 && queue_.empty()) {
                queue_changed_.notify_all();
            }
        }
    } catch (...) {
        const std::scoped_lock lock{queue_mutex_};
        if (!failure_) {
            failure_ = std::current_exception();
        }
        failed_.store(true, std::memory_order_relaxed);
        --active_;
        queue_changed_.notify_all();
    }
}

void ParallelTreeWalk::stop_helpers() {
    std::vector<std::jthread> helpers;
    {
        const std::scoped_lock lock{queue_mutex_};
        finished_ = true;
        helpers = std::move(helpers_);
    }
    queue_changed_.notify_all();
    // Joined outside the lock, which the finishing helpers still take.
}

}  // namespace nordend::fs
