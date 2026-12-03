// Disk usage tree representation and parallel native scanner.
// Adapted from noctalia-dev/luciole (src/fs/disk_usage.cpp, src/fs/disk_usage_walk.cpp),
// MIT License, Copyright (c) 2026 noctalia-dev.

#include "nordend/fs/disk_usage.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <system_error>
#include <utility>
#include <vector>

#include "nordend/core/i18n.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/parallel_walk.hpp"
#include "nordend/fs/storage_kind.hpp"

namespace nordend::fs {
namespace {

constexpr std::size_t kNameBlockBytes = 64 * 1024;
constexpr std::uint64_t kProgressInterval = 256;
constexpr std::size_t kMaxNodes = kDiskUsageNoParent;

std::uint64_t allocated_bytes(const struct stat& st) noexcept {
    if (st.st_blocks <= 0) {
        return 0;
    }
    const auto blocks = static_cast<std::uint64_t>(st.st_blocks);
    constexpr std::uint64_t kBlockSize = 512ULL;
    if (blocks > std::numeric_limits<std::uint64_t>::max() / kBlockSize) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    return blocks * kBlockSize;
}

void add_saturating(std::uint64_t& target, std::uint64_t value, bool& overflow) noexcept {
    if (value > std::numeric_limits<std::uint64_t>::max() - target) {
        target = std::numeric_limits<std::uint64_t>::max();
        overflow = true;
    } else {
        target += value;
    }
}

struct LinkedName {
    ino_t inode{0};
    std::uint32_t node{0};
};

struct SizedChild {
    std::uint64_t bytes{0};
    std::string_view name;
    std::uint32_t node{0};
};

struct ProgressTally {
    std::uint64_t bytes{0};
    std::uint64_t files{0};
    std::uint64_t folders{0};
    std::uint64_t unavailable{0};
    std::uint64_t skipped_mounts{0};
    std::uint64_t since_report{0};
    bool overflow{false};
    std::string error;
};

struct DiskUsageWorker final : WalkThread {
    ProgressTally tally;
    DiskUsageNames names;
    std::vector<LinkedName> links;
};

class DiskUsageWalker final : public TreeWalkVisitor {
public:
    DiskUsageWalker(std::filesystem::path root, const core::CancelToken& token,
                    const std::function<void(const DiskUsageSnapshot&)>& progress,
                    DiskUsageLimits limits, WalkThreads threads)
        : root_{std::move(root)},
          token_{token},
          progress_{progress},
          walk_{*this,
                token,
                {.items = std::min(limits.items, kMaxNodes),
                 .depth = limits.depth,
                 .threads = threads}} {
        result_.root = root_;
        result_.phase = DiskUsagePhase::running;
    }

    DiskUsageSnapshot run() {
        if (root_.empty() || !root_.is_absolute() || is_remote(root_)) {
            result_.phase = DiskUsagePhase::unsupported;
            result_.error = core::tr("Disk usage is only available for local folders");
            return result_;
        }

        if (progress_) {
            progress_(result_);
        }

        const int raw_root = ::open(root_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (raw_root < 0) {
            const int err = errno;
            result_.phase = token_.cancelled() ? DiskUsagePhase::cancelled : DiskUsagePhase::error;
            result_.error = std::error_code{err, std::generic_category()}.message();
            return result_;
        }
        OwnedFd root_fd{raw_root};
        struct stat root_stat{};
        if (::fstat(root_fd.get(), &root_stat) != 0) {
            const int err = errno;
            result_.phase = token_.cancelled() ? DiskUsagePhase::cancelled : DiskUsagePhase::error;
            result_.error = std::error_code{err, std::generic_category()}.message();
            return result_;
        }

        root_dev_ = root_stat.st_dev;
        auto tree = std::make_shared<DiskUsageTree>();
        tree->root = root_;
        struct statvfs vfs{};
        if (::fstatvfs(root_fd.get(), &vfs) == 0 && vfs.f_frsize > 0) {
            const auto frsize = static_cast<std::uint64_t>(vfs.f_frsize);
            tree->filesystem_total_bytes = static_cast<std::uint64_t>(vfs.f_blocks) * frsize;
            tree->filesystem_free_bytes = static_cast<std::uint64_t>(vfs.f_bavail) * frsize;
        }

        DiskUsageWorker worker;
        if (walk_.reserve_item()) {
            (void)walk_.first_visit(root_stat);
            const std::uint64_t bytes = allocated_bytes(root_stat);
            const std::string root_label =
                root_.has_filename() ? root_.filename().string() : root_.string();
            nodes_.store(0, {.text = worker.names.keep(root_label),
                             .bytes = bytes,
                             .parent = kDiskUsageNoParent,
                             .folder = folder_count_++});
            folders_.store(0, {});
            add_saturating(worker.tally.bytes, bytes, worker.tally.overflow);
            auto pinned =
                std::make_shared<const OpenFolder>(std::move(root_fd), root_stat, nullptr);
            walk_.schedule(worker, {.parent = std::move(pinned),
                                    .name = ".",
                                    .baseline = root_stat,
                                    .depth = 0,
                                    .node = 0});
            walk_.drain(worker);
        }
        walk_.finish();

        collect(worker, *tree);
        for (const std::unique_ptr<WalkThread>& helper : walk_.helper_threads()) {
            collect(static_cast<DiskUsageWorker&>(*helper), *tree);
        }
        nodes_.set_size(walk_.reserved_items());
        folders_.set_size(folder_count_.load(std::memory_order_relaxed));
        tree->nodes = std::move(nodes_);
        tree->folders = std::move(folders_);
        settle_hard_links(tree->nodes);
        roll_up(*tree);
        list_children(*tree);

        if (!tree->nodes.empty()) {
            result_.bytes = tree->nodes[0].bytes;
            result_.files = tree->folders[0].files;
            result_.folders = tree->folders[0].folders;
        }
        result_.changed = walk_.take_changes();
        result_.limited = walk_.limited();
        result_.tree = std::move(tree);
        result_.phase = token_.cancelled() ? DiskUsagePhase::cancelled : DiskUsagePhase::complete;
        if (progress_) {
            progress_(result_);
        }
        return result_;
    }

    std::unique_ptr<WalkThread> start_thread() override {
        return std::make_unique<DiskUsageWorker>();
    }

    void visit(WalkThread& thread, const FolderTask& listed,
               const std::shared_ptr<const OpenFolder>& folder, std::string_view name,
               const struct stat& value) override {
        auto& worker = static_cast<DiskUsageWorker&>(thread);
        ProgressTally& tally = worker.tally;
        if (value.st_dev != root_dev_) {
            ++tally.skipped_mounts;
            return;
        }
        const bool directory = S_ISDIR(value.st_mode);
        if (directory && !walk_.first_visit(value)) {
            ++tally.unavailable;  // directory alias or cycle
            return;
        }
        const std::optional<std::size_t> item = walk_.reserve_item();
        if (!item) {
            return;
        }
        const auto index = static_cast<std::uint32_t>(*item);
        DiskUsageNode node{
            .text = worker.names.keep(name),
            .bytes = allocated_bytes(value),
            .parent = listed.node,
        };
        DiskUsageFolder& parent = folders_[nodes_[listed.node].folder];
        std::uint64_t counted = node.bytes;
        if (directory) {
            node.folder = folder_count_++;
            folders_.store(node.folder, {});
            ++parent.folders;
            ++tally.folders;
        } else {
            if (S_ISREG(value.st_mode)) {
                ++parent.files;
                ++tally.files;
            }
            if (value.st_nlink > 1) {
                worker.links.push_back({.inode = value.st_ino, .node = index});
                counted /= value.st_nlink;
            }
        }
        nodes_.store(index, node);
        add_saturating(tally.bytes, counted, tally.overflow);
        if (directory) {
            walk_.schedule(worker, {.parent = folder,
                                    .name = std::string{name},
                                    .baseline = value,
                                    .depth = listed.depth + 1,
                                    .node = index});
        }
        if (++tally.since_report >= kProgressInterval) {
            report(tally);
        }
    }

    void failed(WalkThread& thread, const FolderTask* task, int err) override {
        auto& tally = static_cast<DiskUsageWorker&>(thread).tally;
        if (task != nullptr) {
            folders_[nodes_[task->node].folder].unreadable = true;
        }
        ++tally.unavailable;
        if (tally.error.empty()) {
            tally.error = std::error_code{err, std::generic_category()}.message().substr(0, 256);
        }
    }

    void idle(WalkThread& thread) override { report(static_cast<DiskUsageWorker&>(thread).tally); }

private:
    void report(ProgressTally& tally) {
        const std::scoped_lock lock{report_mutex_};
        add_saturating(result_.bytes, tally.bytes, result_.overflow);
        result_.files += tally.files;
        result_.folders += tally.folders;
        result_.unavailable += tally.unavailable;
        result_.skipped_mounts += tally.skipped_mounts;
        result_.overflow = result_.overflow || tally.overflow;
        if (result_.error.empty()) {
            result_.error = std::move(tally.error);
        }
        tally = {};
        if (progress_) {
            progress_(result_);
        }
    }

    void collect(DiskUsageWorker& worker, DiskUsageTree& tree) {
        report(worker.tally);
        worker.names.move_into(tree.names);
        std::ranges::move(worker.links, std::back_inserter(links_));
        worker.links.clear();
    }

    // Compares ancestors just below the deepest common folder so hard-link ownership is
    // deterministic regardless of thread traversal order.
    static bool path_before(const DiskUsageBlocks<DiskUsageNode>& nodes, std::uint32_t a,
                            std::uint32_t b) {
        const auto depth = [&nodes](std::uint32_t index) {
            std::size_t levels = 0;
            for (; nodes[index].parent != kDiskUsageNoParent; index = nodes[index].parent) {
                ++levels;
            }
            return levels;
        };
        std::size_t depth_a = depth(a);
        std::size_t depth_b = depth(b);
        for (; depth_a > depth_b; --depth_a) {
            a = nodes[a].parent;
        }
        for (; depth_b > depth_a; --depth_b) {
            b = nodes[b].parent;
        }
        while (nodes[a].parent != nodes[b].parent) {
            a = nodes[a].parent;
            b = nodes[b].parent;
        }
        return nodes[a].name() < nodes[b].name();
    }

    void settle_hard_links(DiskUsageBlocks<DiskUsageNode>& nodes) {
        std::ranges::sort(links_, {}, &LinkedName::inode);
        for (auto first = links_.begin(); first != links_.end();) {
            const auto last = std::find_if(
                first, links_.end(),
                [inode = first->inode](const LinkedName& link) { return link.inode != inode; });
            if (last - first > 1) {
                std::uint32_t owner = first->node;
                for (auto link = first + 1; link != last; ++link) {
                    if (path_before(nodes, link->node, owner)) {
                        owner = link->node;
                    }
                }
                for (auto link = first; link != last; ++link) {
                    if (link->node != owner) {
                        nodes[link->node].bytes = 0;
                    }
                }
            }
            first = last;
        }
        links_.clear();
    }

    void roll_up(DiskUsageTree& tree) {
        auto& nodes = tree.nodes;
        for (std::size_t i = nodes.size(); i-- > 1;) {
            const DiskUsageNode& node = nodes[i];
            DiskUsageNode& parent = nodes[node.parent];
            add_saturating(parent.bytes, node.bytes, result_.overflow);
            if (node.is_directory()) {
                const DiskUsageFolder& folder = tree.folders[node.folder];
                DiskUsageFolder& above = tree.folders[parent.folder];
                above.files += folder.files;
                above.folders += folder.folders;
            }
        }
    }

    static void list_children(DiskUsageTree& tree) {
        auto& nodes = tree.nodes;
        auto& folders = tree.folders;
        const std::size_t count = nodes.size();
        for (std::size_t i = 1; i < count; ++i) {
            ++folders[nodes[nodes[i].parent].folder].child_count;
        }
        std::uint32_t offset = 0;
        for (std::size_t f = 0; f < folders.size(); ++f) {
            offset += folders[f].child_count;
            folders[f].first_child = offset;
        }
        tree.children.resize(count > 0 ? count - 1 : 0);
        for (std::size_t i = count; i-- > 1;) {
            DiskUsageFolder& parent = folders[nodes[nodes[i].parent].folder];
            tree.children[--parent.first_child] = static_cast<std::uint32_t>(i);
        }
        std::vector<SizedChild> sorted;
        for (std::size_t f = 0; f < folders.size(); ++f) {
            const auto first =
                tree.children.begin() + static_cast<std::ptrdiff_t>(folders[f].first_child);
            const auto last = first + static_cast<std::ptrdiff_t>(folders[f].child_count);
            sorted.clear();
            for (auto child = first; child != last; ++child) {
                sorted.push_back(
                    {.bytes = nodes[*child].bytes, .name = nodes[*child].name(), .node = *child});
            }
            std::ranges::sort(sorted, [](const SizedChild& a, const SizedChild& b) {
                return a.bytes != b.bytes ? a.bytes > b.bytes : a.name < b.name;
            });
            std::ranges::transform(sorted, first, &SizedChild::node);
        }
    }

    std::filesystem::path root_;
    const core::CancelToken& token_;
    const std::function<void(const DiskUsageSnapshot&)>& progress_;
    dev_t root_dev_{0};
    DiskUsageBlocks<DiskUsageNode> nodes_;
    DiskUsageBlocks<DiskUsageFolder> folders_;
    std::atomic<std::uint32_t> folder_count_{0};
    std::vector<LinkedName> links_;
    std::mutex report_mutex_;
    DiskUsageSnapshot result_;
    ParallelTreeWalk walk_;
};

}  // namespace

std::string_view DiskUsageNode::name() const {
    if (text == nullptr) {
        return {};
    }
    std::uint16_t len = 0;
    std::memcpy(&len, text, sizeof(len));
    return {text + sizeof(len), len};
}

const char* DiskUsageNames::keep(std::string_view name) {
    const auto clamped = static_cast<std::uint16_t>(
        std::min<std::size_t>(name.size(), std::numeric_limits<std::uint16_t>::max()));
    const std::size_t needed = sizeof(std::uint16_t) + clamped;
    if (needed > free_) {
        const std::size_t block_size = std::max(kNameBlockBytes, needed);
        blocks_.push_back(std::make_unique<char[]>(block_size));
        next_ = blocks_.back().get();
        free_ = block_size;
    }
    char* const start = next_;
    std::memcpy(start, &clamped, sizeof(clamped));
    if (clamped > 0) {
        std::memcpy(start + sizeof(clamped), name.data(), clamped);
    }
    next_ += needed;
    free_ -= needed;
    return start;
}

void DiskUsageNames::move_into(std::vector<std::unique_ptr<char[]>>& blocks) {
    std::ranges::move(blocks_, std::back_inserter(blocks));
    blocks_.clear();
    next_ = nullptr;
    free_ = 0;
}

const DiskUsageFolder* DiskUsageTree::folder_of(std::uint32_t index) const noexcept {
    if (index >= nodes.size() || !nodes[index].is_directory()) {
        return nullptr;
    }
    return &folders[nodes[index].folder];
}

std::span<const std::uint32_t> DiskUsageTree::children_of(std::uint32_t index) const noexcept {
    const DiskUsageFolder* const folder = folder_of(index);
    if (folder == nullptr || folder->child_count == 0) {
        return {};
    }
    return std::span<const std::uint32_t>{children}.subspan(folder->first_child,
                                                            folder->child_count);
}

std::vector<std::uint32_t> DiskUsageTree::path_indices(std::uint32_t index) const {
    std::vector<std::uint32_t> chain;
    while (index < nodes.size()) {
        chain.push_back(index);
        if (nodes[index].parent == kDiskUsageNoParent) {
            break;
        }
        index = nodes[index].parent;
    }
    std::ranges::reverse(chain);
    return chain;
}

std::filesystem::path DiskUsageTree::path_of(std::uint32_t index) const {
    const std::vector<std::uint32_t> chain = path_indices(index);
    std::filesystem::path result = root;
    for (std::size_t i = 1; i < chain.size(); ++i) {
        result /= nodes[chain[i]].name();
    }
    return result;
}

DiskUsageSnapshot walk_disk_usage(const std::filesystem::path& root, const core::CancelToken& token,
                                  const std::function<void(const DiskUsageSnapshot&)>& progress,
                                  DiskUsageLimits limits) {
    const WalkThreads threads = storage_kind(root) == StorageKind::solid_state
                                    ? WalkThreads::overlap_disk_reads
                                    : WalkThreads::per_core;
    return DiskUsageWalker{root, token, progress, limits, threads}.run();
}

}  // namespace nordend::fs
