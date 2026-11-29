#include "nordend/views/thumbnails.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/picture/image.hpp"
#include "nordend/thumbs/cache.hpp"
#include "nordend/ui/offscreen.hpp"
#include "temp_dir.hpp"

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

const fs::path kData = fs::path{NORDEND_TEST_DATA} / "image";

bool run_until(nordend::core::EventLoop& loop, const std::function<bool()>& done) {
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

}  // namespace

TEST_CASE("picture: premultiply multiplies the color by alpha, rounded, and keeps alpha") {
    nordend::picture::Image image{
        .width = 4,
        .height = 1,
        .rgba = {200, 100, 50, 255, 200, 100, 50, 128, 255, 255, 255, 0, 255, 1, 254, 1}};
    nordend::picture::premultiply(image);
    CHECK(image.rgba ==
          std::vector<std::uint8_t>{200, 100, 50, 255, 100, 50, 25, 128, 0, 0, 0, 0, 1, 0, 1, 1});
}

TEST_CASE("thumbnails: a frame uploads up to its budget, the rest comes in the next frames") {
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(16, 16);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }
    nordend::test::TempDir dir;
    const std::array files{dir.path / "a.png", dir.path / "b.png"};
    for (const fs::path& file : files) {
        fs::copy_file(kData / "blocks.png", file);
    }
    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    int arrived = 0;
    nordend::views::Thumbnails thumbnails{
        pool, std::make_shared<nordend::thumbs::Cache>(dir.path / "cache", "nordend-test"),
        [&arrived] { ++arrived; }, 1};
    const auto get = [&](const fs::path& file) {
        return thumbnails.get(file, 0, nordend::thumbs::Size::normal);
    };

    CHECK(get(files[0]) == nullptr);
    CHECK(get(files[1]) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 2; }));
    CHECK(thumbnails.loading());

    // Over the budget of one byte, a frame still uploads one; the other asks for a frame.
    CHECK(get(files[0]) != nullptr);
    CHECK(get(files[1]) == nullptr);
    CHECK(arrived == 3);
    thumbnails.end_frame();
    CHECK(thumbnails.loading());
    CHECK(thumbnails.usage().textures == 1);

    CHECK(get(files[0]) != nullptr);
    CHECK(get(files[1]) != nullptr);
    thumbnails.end_frame();
    CHECK_FALSE(thumbnails.loading());
    CHECK(thumbnails.usage().textures == 2);
    CHECK(thumbnails.usage().pixel_bytes == 0);
}
