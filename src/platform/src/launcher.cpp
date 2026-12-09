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

}  // namespace

Launcher::Launcher(core::EventLoop& loop) : loop_{loop} {}

Launcher::~Launcher() {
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
    const std::vector<char*> c_args = c_array(args);
    const std::vector<char*> c_env = c_array(environment);
    const std::array<core::ChildFd, 3> fds{
        {
            {.target = STDIN_FILENO},
            {.target = STDOUT_FILENO},
            {.target = STDERR_FILENO},
        },
    };
    core::Child child;
    if (const std::error_code error = core::spawn(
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
            child)) {
        return error;
    }
    const int pidfd = child.pidfd;
    log::debug("launcher: started {} (pidfd {})", argv.front(), pidfd);
    const core::EventLoop::SourceId source =
        loop_.add_fd(pidfd, POLLIN, [this, pidfd](short /*revents*/) { reap(pidfd); });
    children_.emplace(pidfd, Child{.pidfd = pidfd,
                                   .source = source,
                                   .started = Clock::now(),
                                   .on_exit = std::move(on_exit)});
    return {};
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
