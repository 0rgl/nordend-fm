#include "nordend/fs/probe_lanes.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <poll.h>
#include <string_view>
#include <system_error>
#include <thread>
#include <unistd.h>

#include "nordend/core/log.hpp"
#include "nordend/fs/places.hpp"

namespace nordend::fs {

ProbeLanes::ProbeLanes(core::EventLoop& loop, std::filesystem::path mountinfo)
    : loop_{loop},
      mountinfo_{std::move(mountinfo)},
      // The mount table signals a mount or an unmount as a priority event (proc(5)).
      mountinfo_fd_{open(mountinfo_.c_str(), O_RDONLY | O_CLOEXEC)} {
    if (mountinfo_fd_ >= 0) {
        mountinfo_source_ = loop_.add_fd(mountinfo_fd_, POLLPRI,
                                         [this](short /*revents*/) { mounts_read_ = false; });
    } else {
        log::warn("probes: cannot open {}: {}: every path looked at on one thread",
                  mountinfo_.string(), std::strerror(errno));  // NOLINT(concurrency-mt-unsafe)
    }
}

ProbeLanes::~ProbeLanes() {
    alive_->store(false);
    for (const auto& [point, lane] : lanes_) {
        const std::scoped_lock lock{lane->mutex};
        lane->stopping = true;
        lane->jobs.clear();
        lane->wake.notify_all();
    }
    if (mountinfo_fd_ >= 0) {
        loop_.remove(mountinfo_source_);
        close(mountinfo_fd_);
    }
}

namespace {

constexpr int kMostForwards = 8;  // links leading from mount to mount and back
constexpr int kMostLinks = 40;    // as the kernel's ELOOP

std::filesystem::path longest_holding(const std::vector<std::filesystem::path>& mounts,
                                      const std::filesystem::path& path) {
    const std::filesystem::path normal = path.lexically_normal();
    for (const std::filesystem::path& point : mounts) {
        const std::filesystem::path inside = normal.lexically_relative(point);
        if (!inside.empty() && *inside.begin() != "..") {
            return point;
        }
    }
    return "/";
}

}  // namespace

ProbeLanes::Mounts ProbeLanes::mounts() {
    if ((!mounts_read_ && mountinfo_fd_ >= 0) || !mounts_) {
        std::vector<std::filesystem::path> points =
            mountinfo_fd_ >= 0 ? every_mount_point(read_proc_file(mountinfo_))
                               : std::vector<std::filesystem::path>{};
        std::ranges::sort(points, std::ranges::greater{},
                          [](const std::filesystem::path& point) { return point.native().size(); });
        mounts_ = std::make_shared<const std::vector<std::filesystem::path>>(std::move(points));
        mounts_read_ = true;
    }
    return mounts_;
}

std::filesystem::path ProbeLanes::mount_of(const std::filesystem::path& path) {
    return longest_holding(*mounts(), path);
}

ProbeLanes::Resume ProbeLanes::start(const std::filesystem::path& path,
                                     const std::filesystem::path& point) {
    // The folders down to a mount point are those mountinfo names, no links: only below it is
    // anything followed. A ".." is left to the walk, which goes up from what a link leads to.
    const bool plain =
        std::ranges::none_of(path, [](const std::filesystem::path& part) { return part == ".."; });
    const std::filesystem::path below = path.lexically_relative(point);
    if (plain && point.is_absolute() && !below.empty() && *below.begin() != "..") {
        return {.done = point, .rest = below == "." ? std::filesystem::path{} : below};
    }
    return {.done = path.root_path(), .rest = path.relative_path()};
}

std::optional<ProbeLanes::Resume> ProbeLanes::leaves_mount(
    const Resume& at, const std::filesystem::path& point,
    const std::vector<std::filesystem::path>& mounts) {
    if (!at.done.is_absolute()) {
        return std::nullopt;
    }
    std::deque<std::filesystem::path> rest{at.rest.begin(), at.rest.end()};
    std::filesystem::path done = at.done;
    if (done.has_filename()) {
        // Where another lane left off: that name is read here, on the mount it is on.
        rest.push_front(done.filename());
        done = done.parent_path();
    }
    std::array<char, 4096> target{};
    for (int links = 0; !rest.empty();) {
        const std::filesystem::path part = std::move(rest.front());
        rest.pop_front();
        if (part.empty() || part == ".") {
            continue;
        }
        if (part == "..") {
            done = done.parent_path();
            continue;
        }
        std::filesystem::path next = done / part;
        if (longest_holding(mounts, next) != point) {
            std::filesystem::path left;
            for (const std::filesystem::path& piece : rest) {
                left /= piece;
            }
            return Resume{
                .done = std::move(next),  // read on the lane of the mount it is on
                .rest = std::move(left),
            };
        }
        const ssize_t length = readlink(next.c_str(), target.data(), target.size());
        if (length < 0 || static_cast<std::size_t>(length) >= target.size() ||
            ++links > kMostLinks) {
            done = std::move(next);  // not a link, or not there: the look itself says so
            continue;
        }
        const std::filesystem::path to{
            std::string_view{target.data(), static_cast<std::size_t>(length)}};
        const std::filesystem::path inside = to.relative_path();
        rest.insert(rest.begin(), inside.begin(), inside.end());
        if (to.is_absolute()) {
            done = to.root_path();
        }
    }
    return std::nullopt;
}

void ProbeLanes::enqueue(Job job) {
    const std::filesystem::path point =
        longest_holding(*job.mounts, job.done.empty() ? job.path : job.done);
    std::shared_ptr<Lane>& lane = lanes_[point.native()];
    if (!lane) {
        lane = std::make_shared<Lane>();
        lane->point = point;
        lane->forward = [this, alive = alive_, &loop = loop_](Job moved) {
            loop.post([this, alive, moved = std::move(moved)]() mutable {
                if (alive->load()) {
                    enqueue(std::move(moved));
                }
            });
        };
    }
    const std::scoped_lock lock{lane->mutex};
    lane->jobs.push_back(std::move(job));
    if (lane->running) {
        lane->wake.notify_one();
        return;
    }
    try {
        // Detached: a look stuck in the kernel must not hold the window when it closes.
        std::thread{[lane] { serve(lane); }}.detach();
        lane->running = true;
    } catch (const std::system_error& error) {
        // No thread left (stuck ones on dead mounts count): the job waits for the next look here.
        log::warn("probes: no thread for {}: {}", point.string(), error.what());
    }
}

void ProbeLanes::serve(const std::shared_ptr<Lane>& lane) {
    std::unique_lock lock{lane->mutex};
    while (lane->wake.wait_for(lock, kIdle, [&] {
        return lane->stopping || !lane->jobs.empty();
    }) && !lane->stopping) {
        Job job = std::move(lane->jobs.front());
        lane->jobs.pop_front();
        lock.unlock();
        if (job.token.cancelled()) {
            job.run = nullptr;  // what it holds goes on this thread
            lock.lock();
            continue;
        }
        const Resume at = job.done.empty() ? start(job.path, lane->point)
                                           : Resume{.done = job.done, .rest = job.rest};
        if (std::optional<Resume> elsewhere = job.forwards < kMostForwards
                                                  ? leaves_mount(at, lane->point, *job.mounts)
                                                  : std::nullopt) {
            job.done = std::move(elsewhere->done);
            job.rest = std::move(elsewhere->rest);
            ++job.forwards;
            lock.lock();
            if (!lane->stopping) {
                lane->forward(std::move(job));  // posted: the lanes live while this holds
            }
            continue;
        }
        job.run(*lane);
        job.run = nullptr;  // what it holds goes on this thread, before the next wait
        lock.lock();
    }
    lane->running = false;
}

}  // namespace nordend::fs
