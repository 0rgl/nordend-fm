#include "nordend/fs/probe_lanes.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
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

std::filesystem::path ProbeLanes::mount_of(const std::filesystem::path& path) {
    if (!mounts_read_ && mountinfo_fd_ >= 0) {
        mounts_ = every_mount_point(read_proc_file(mountinfo_));
        std::ranges::sort(mounts_, std::ranges::greater{},
                          [](const std::filesystem::path& point) { return point.native().size(); });
        mounts_read_ = true;
    }
    const std::filesystem::path normal = path.lexically_normal();
    for (const std::filesystem::path& point : mounts_) {
        const std::filesystem::path inside = normal.lexically_relative(point);
        if (!inside.empty() && *inside.begin() != "..") {
            return point;
        }
    }
    return "/";
}

void ProbeLanes::enqueue(const std::filesystem::path& path, std::function<void(Lane&)> job) {
    std::shared_ptr<Lane>& lane = lanes_[mount_of(path).native()];
    if (!lane) {
        lane = std::make_shared<Lane>();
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
        log::warn("probes: no thread for {}: {}", mount_of(path).string(), error.what());
    }
}

void ProbeLanes::serve(const std::shared_ptr<Lane>& lane) {
    std::unique_lock lock{lane->mutex};
    while (lane->wake.wait_for(lock, kIdle, [&] {
        return lane->stopping || !lane->jobs.empty();
    }) && !lane->stopping) {
        std::function<void(Lane&)> job = std::move(lane->jobs.front());
        lane->jobs.pop_front();
        lock.unlock();
        job(*lane);
        job = nullptr;  // what it holds goes on this thread, before the next wait
        lock.lock();
    }
    lane->running = false;
}

}  // namespace nordend::fs
