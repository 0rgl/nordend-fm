#include "nordend/platform/launcher.hpp"

#include <array>
#include <poll.h>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

#include "nordend/core/log.hpp"
#include "nordend/core/spawn.hpp"

extern char** environ;  // NOLINT(readability-redundant-declaration): unistd.h hides it in C++

namespace nordend::platform {
namespace {

// Nordend's environment with env's variables replacing or added to it.
std::vector<std::string> child_environment(std::span<const std::string> env) {
    const auto name_of = [](std::string_view variable) {
        return variable.substr(0, variable.find('='));
    };
    std::vector<std::string> out;
    for (char** variable = environ; variable != nullptr && *variable != nullptr; ++variable) {
        const std::string_view own{*variable};
        bool replaced = false;
        for (const std::string& added : env) {
            replaced = replaced || name_of(added) == name_of(own);
        }
        if (!replaced) {
            out.emplace_back(own);
        }
    }
    out.insert(out.end(), env.begin(), env.end());
    return out;
}

// A NULL-terminated array of pointers into strings, as exec wants it.
std::vector<char*> c_array(std::vector<std::string>& strings) {
    std::vector<char*> out;
    out.reserve(strings.size() + 1);
    for (std::string& string : strings) {
        out.push_back(string.data());
    }
    out.push_back(nullptr);
    return out;
}

// Closes a pidfd that never reached Launcher::watch (the launcher or the lanes went away first).
struct OwnedFd {
    explicit OwnedFd(int descriptor = -1) : fd{descriptor} {}

    ~OwnedFd() {
        if (fd >= 0) {
            close(fd);
        }
    }

    OwnedFd(const OwnedFd&) = delete;
    OwnedFd& operator=(const OwnedFd&) = delete;
    OwnedFd(OwnedFd&&) = delete;
    OwnedFd& operator=(OwnedFd&&) = delete;

    int release() noexcept { return std::exchange(fd, -1); }

    int fd{-1};
};

struct Spawned {
    std::error_code error;
    std::shared_ptr<OwnedFd> pidfd;
    Launcher::Clock::time_point started;
};

// The mount lane that runs spawn: directory when given, unless it is on "/" while program is a
// path on another mount (a share or removable disk).
std::filesystem::path lane_path(fs::ProbeLanes& lanes, const std::string& program,
                                const std::filesystem::path& directory) {
    const bool has_slash = program.find('/') != std::string::npos;
    if (directory.empty()) {
        return has_slash ? std::filesystem::path{program} : std::filesystem::path{"/"};
    }
    if (has_slash && lanes.mount_of(directory) == "/" && lanes.mount_of(program) != "/") {
        return program;
    }
    return directory;
}

Spawned run_spawn(std::vector<std::string>& args, std::vector<std::string>& environment,
                  const std::filesystem::path& directory) {
    const std::vector<char*> c_args = c_array(args);
    const std::vector<char*> c_env = c_array(environment);
    const std::array<core::ChildFd, 3> fds{
        {
            {.target = STDIN_FILENO},
            {.target = STDOUT_FILENO},
            {.target = STDERR_FILENO},
        },
    };
    auto holder = std::make_shared<OwnedFd>();
    core::Child child;
    const std::error_code error = core::spawn(
        {
            .program = c_args.front(),
            .argv = c_args.data(),
            .envp = c_env.data(),
            .fds = fds,
            .directory = directory.empty() ? nullptr : directory.c_str(),
            .search_path = true,
            .new_session = true,
            .pidfd = true,
        },
        child);
    if (error) {
        return {.error = error, .pidfd = {}, .started = {}};
    }
    holder->fd = child.pidfd;
    return {.error = {}, .pidfd = std::move(holder), .started = Launcher::Clock::now()};
}

}  // namespace

Launcher::Launcher(core::EventLoop& loop) : loop_{loop} {}

Launcher::~Launcher() {
    *alive_ = false;
    for (auto& [id, token] : starting_) {
        token.cancel();
    }
    // The children go on; Nordend only stops listening.
    for (auto& [pidfd, child] : children_) {
        loop_.remove(child.source);
        close(pidfd);
    }
}

std::error_code Launcher::spawn(const std::vector<std::string>& argv,
                                const std::filesystem::path& directory,
                                std::span<const std::string> env,
                                std::function<void(Exit)> on_exit) {
    if (argv.empty()) {
        return std::make_error_code(std::errc::invalid_argument);
    }
    std::vector<std::string> args = argv;
    std::vector<std::string> environment = child_environment(env);
    Spawned result = run_spawn(args, environment, directory);
    if (result.error) {
        return result.error;
    }
    const int pidfd = result.pidfd->fd;
    log::debug("launcher: started {} (pidfd {})", argv.front(), pidfd);
    watch(pidfd, result.started, std::move(on_exit));
    result.pidfd->release();
    return {};
}

void Launcher::spawn(fs::ProbeLanes& lanes, std::vector<std::string> argv,
                     std::filesystem::path directory, std::span<const std::string> env,
                     std::function<void(std::error_code)> on_started,
                     std::function<void(Exit)> on_exit) {
    if (argv.empty()) {
        if (on_started) {
            on_started(std::make_error_code(std::errc::invalid_argument));
        }
        return;
    }
    std::string program = argv.front();
    const std::filesystem::path route = lane_path(lanes, program, directory);
    std::vector<std::string> environment = child_environment(env);
    const std::uint64_t id = next_start_++;
    const core::CancelToken token = lanes.submit(
        route,
        [args = std::move(argv), environment = std::move(environment),
         directory = std::move(directory)](const core::CancelToken& /*token*/) mutable {
            return run_spawn(args, environment, directory);
        },
        [this, alive = alive_, id, program = std::move(program), on_started = std::move(on_started),
         on_exit = std::move(on_exit)](const Spawned& result) mutable {
            if (!*alive) {
                return;
            }
            starting_.erase(id);
            if (result.error) {
                if (on_started) {
                    on_started(result.error);
                }
                return;
            }
            const int pidfd = result.pidfd->fd;
            log::debug("launcher: started {} (pidfd {})", program, pidfd);
            watch(pidfd, result.started, std::move(on_exit));
            result.pidfd->release();
            if (on_started) {
                on_started({});
            }
        });
    starting_.emplace(id, token);
}

void Launcher::watch(int pidfd, Clock::time_point started, std::function<void(Exit)> on_exit) {
    const core::EventLoop::SourceId source =
        loop_.add_fd(pidfd, POLLIN, [this, pidfd](short /*revents*/) { reap(pidfd); });
    try {
        children_.emplace(pidfd, Child{.pidfd = pidfd,
                                       .source = source,
                                       .started = started,
                                       .on_exit = std::move(on_exit)});
    } catch (...) {
        loop_.remove(source);
        throw;
    }
}

void Launcher::reap(int pidfd) {
    const auto it = children_.find(pidfd);
    if (it == children_.end()) {
        return;
    }
    Child child = std::move(it->second);
    children_.erase(it);
    loop_.remove(child.source);

    siginfo_t info{};
    Exit exit{.lifetime = Clock::now() - child.started};
    if (waitid(P_PIDFD, static_cast<id_t>(pidfd), &info, WEXITED) == 0) {
        if (info.si_code == CLD_EXITED) {
            exit.status = info.si_status;
        } else {
            exit.signal = info.si_status;
        }
    }
    close(pidfd);
    log::debug("launcher: pidfd {} ended, status {} signal {}", pidfd, exit.status, exit.signal);
    if (child.on_exit) {
        child.on_exit(exit);
    }
}

}  // namespace nordend::platform
