#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/probe_lanes.hpp"

namespace nordend::platform {

// Starts programs detached from Nordend and reports when they end, without threads or zombies.
//
// A child runs in a session of its own, with the default signal mask and dispositions (Nordend
// blocks SIGINT and SIGTERM for its signalfd), stdin, stdout and stderr on /dev/null and no other
// inherited descriptor. Its pidfd sits in the event loop: when the child exits it is reaped there
// and on_exit learns how. Closing Nordend leaves the children running.
//
// Loop thread only.
class Launcher {
public:
    using Clock = std::chrono::steady_clock;

    // How a child ended: its exit status, or the signal that killed it; and how long it ran.
    struct Exit {
        int status{0};
        int signal{0};  // nonzero when killed by a signal
        Clock::duration lifetime{};
    };

    explicit Launcher(core::EventLoop& loop);
    ~Launcher();

    Launcher(const Launcher&) = delete;
    Launcher& operator=(const Launcher&) = delete;
    Launcher(Launcher&&) = delete;
    Launcher& operator=(Launcher&&) = delete;

    // Starts argv (argv[0] looked up in the PATH) in directory (empty: Nordend's), with env added
    // to Nordend's environment ("NAME=value", replacing a variable of the same name). An error
    // when the program cannot be started (not found, not executable); on_exit is then not called.
    std::error_code spawn(const std::vector<std::string>& argv,
                          const std::filesystem::path& directory, std::span<const std::string> env,
                          std::function<void(Exit)> on_exit);

    // The same, run on the mount thread of directory (or argv[0] when directory is empty or on
    // "/" while argv[0] is on another mount), so a dead network share never stalls the loop thread.
    // on_started(error) runs on the loop thread once the child started (empty error) or failed;
    // on_exit follows when it ends, never after an error. Neither runs after ~Launcher().
    void spawn(fs::ProbeLanes& lanes, std::vector<std::string> argv,
               std::filesystem::path directory, std::span<const std::string> env,
               std::function<void(std::error_code)> on_started, std::function<void(Exit)> on_exit);

    // Children started and not yet reaped (tests).
    [[nodiscard]] std::size_t running() const noexcept { return children_.size(); }

    // Children being started off the loop thread (tests).
    [[nodiscard]] std::size_t starting() const noexcept { return starting_.size(); }

private:
    struct Child {
        int pidfd{-1};
        core::EventLoop::SourceId source{0};
        Clock::time_point started;
        std::function<void(Exit)> on_exit;
    };

    void watch(int pidfd, Clock::time_point started, std::function<void(Exit)> on_exit);
    void reap(int pidfd);

    core::EventLoop& loop_;
    std::unordered_map<int, Child> children_;  // by pidfd
    std::unordered_map<std::uint64_t, core::CancelToken> starting_;
    std::uint64_t next_start_{1};
    // False once destroyed: spawns still on their way find out here and close their pidfd.
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

}  // namespace nordend::platform
