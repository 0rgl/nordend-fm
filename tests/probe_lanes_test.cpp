#include "nordend/fs/probe_lanes.hpp"

#include <chrono>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/fs/places.hpp"
#include "temp_dir.hpp"

using nordend::core::CancelToken;
using nordend::core::EventLoop;
using nordend::fs::ProbeLanes;
using nordend::test::TempDir;
using namespace std::chrono_literals;

namespace {

// Runs the loop until done() holds or 5 s pass.
bool run_until(EventLoop& loop, const std::function<bool()>& done) {
    bool ok = false;
    const auto poll = loop.add_timer(1ms, 1ms, [&] {
        if (done()) {
            ok = true;
            loop.quit(0);
        }
    });
    const auto watchdog = loop.add_timer(5s, 0ms, [&loop] { loop.quit(1); });
    loop.run();
    loop.remove(poll);
    loop.remove(watchdog);
    return ok;
}

void run_for(EventLoop& loop, std::chrono::milliseconds time) {
    loop.add_timer(time, 0ms, [&loop] { loop.quit(0); });
    loop.run();
}

constexpr std::string_view kMounts =
    "22 1 0:21 / / rw,relatime - ext4 /dev/a rw\n"
    "40 22 0:40 / /mnt/dead rw,relatime - nfs4 host:/x rw\n"
    "41 22 0:41 / /mnt/my\\040disk rw,relatime - ext4 /dev/b rw\n";

}  // namespace

TEST_CASE("probes: every mount point, network ones too, escapes decoded") {
    const auto points = nordend::fs::every_mount_point(kMounts);
    REQUIRE(points.size() == 3);
    CHECK(points[1] == "/mnt/dead");
    CHECK(points[2] == "/mnt/my disk");
}

TEST_CASE("probes: a path goes to the longest mount point that holds it") {
    const TempDir dir;
    EventLoop loop;
    ProbeLanes lanes{loop, dir.write("mountinfo", kMounts)};
    CHECK(lanes.mount_of("/mnt/dead") == "/mnt/dead");
    CHECK(lanes.mount_of("/mnt/dead/a/../b") == "/mnt/dead");
    CHECK(lanes.mount_of("/mnt/my disk/x") == "/mnt/my disk");
    CHECK(lanes.mount_of("/mnt/deadline") == "/");
    CHECK(lanes.mount_of("/mnt/dead/..") == "/");
    CHECK(lanes.mount_of("trash:///") == "/");
}

TEST_CASE("probes: a stuck mount holds only its own looks, and going away waits for none") {
    const TempDir dir;
    EventLoop loop;
    auto lanes = std::make_unique<ProbeLanes>(loop, dir.write("mountinfo", kMounts));
    std::promise<void> answer;
    const std::shared_future<void> answered = answer.get_future().share();
    bool stuck_done = false;
    bool local_done = false;
    lanes->submit(
        "/mnt/dead/photos",
        [answered](const CancelToken& /*token*/) {
            answered.wait();  // a server that stopped answering
            return 1;
        },
        [&](int /*value*/) { stuck_done = true; });
    lanes->submit(
        "/home/u", [](const CancelToken& /*token*/) { return 2; },
        [&](int /*value*/) { local_done = true; });
    REQUIRE(run_until(loop, [&] { return local_done; }));
    CHECK_FALSE(stuck_done);

    const auto before = std::chrono::steady_clock::now();
    lanes.reset();  // the stuck look is left behind
    CHECK(std::chrono::steady_clock::now() - before < 1s);
    answer.set_value();
    run_for(loop, 50ms);
    CHECK_FALSE(stuck_done);  // nothing delivered once the lanes are gone
}

TEST_CASE("probes: looks on one mount come back in order, a cancelled one not at all") {
    EventLoop loop;
    ProbeLanes lanes{loop};
    std::vector<int> got;
    for (int i = 0; i < 5; ++i) {
        const CancelToken token = lanes.submit(
            "/", [i](const CancelToken& /*token*/) { return i; },
            [&](int value) { got.push_back(value); });
        if (i == 2) {
            token.cancel();
        }
    }
    REQUIRE(run_until(loop, [&] { return got.size() == 4; }));
    CHECK(got == std::vector<int>{0, 1, 3, 4});
}
