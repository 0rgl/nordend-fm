#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/file.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/operations.hpp"
#include "temp_dir.hpp"

using nordend::core::CancelToken;
using nordend::fs::image_extension;
using nordend::fs::save_stream;
using nordend::fs::save_text;
using nordend::fs::Saved;
using nordend::fs::SaveLimits;
using nordend::fs::SaveProblem;
using nordend::fs::Saving;
using nordend::test::TempDir;
using namespace std::chrono_literals;
using namespace std::string_view_literals;
namespace fs = std::filesystem;

namespace {

constexpr std::string_view kPng = "\x89PNG\r\n\x1a\n\0\0\0\rIHDR"sv;

std::vector<std::string> listing(const fs::path& directory) {
    std::vector<std::string> names;
    for (const fs::directory_entry& entry : fs::directory_iterator{directory}) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

// A pipe, its reading end non-blocking as a drop's; both ends closed with it.
struct Pipe {
    int reader{-1};
    int writer{-1};

    Pipe() {
        std::array<int, 2> fds{-1, -1};
        REQUIRE(pipe2(fds.data(), O_CLOEXEC) == 0);
        reader = fds.front();
        writer = fds.back();
        REQUIRE(fcntl(reader, F_SETFL, O_NONBLOCK) == 0);
    }

    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;
    Pipe(Pipe&&) = delete;
    Pipe& operator=(Pipe&&) = delete;

    ~Pipe() {
        close(reader);
        close_writer();
    }

    void put(std::string_view bytes) const {
        REQUIRE(write(writer, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
    }

    void close_writer() {
        if (writer >= 0) {
            close(std::exchange(writer, -1));
        }
    }
};

Saved save(const fs::path& directory, std::string_view bytes, Saving kind,
           const SaveLimits& limits = {}) {
    Pipe pipe;
    pipe.put(bytes);
    pipe.close_writer();
    const CancelToken token;
    return save_stream(directory, pipe.reader, "Dropped", kind, token, limits);
}

std::span<const std::byte> bytes_of(std::string_view text) {
    return std::as_bytes(std::span{text});
}

}  // namespace

TEST_CASE("image_extension: the picture's type from its first bytes") {
    CHECK(image_extension(bytes_of(kPng)) == ".png");
    CHECK(image_extension(bytes_of("\xff\xd8\xff\xe0\0\x10JFIF\0"sv)) == ".jpg");
    CHECK(image_extension(bytes_of("GIF89a\x01\0\x01\0"sv)) == ".gif");
    CHECK(image_extension(bytes_of("RIFF\x24\0\0\0WEBPVP8 "sv)) == ".webp");
    CHECK(image_extension(bytes_of("\0\0\0\x1c"
                                   "ftypavif"sv)) == ".avif");
    CHECK(image_extension(bytes_of("\xff\x0a\xfa"sv)) == ".jxl");
    CHECK(image_extension(bytes_of("\0\0\0\x0cJXL \r\n\x87\n"sv)) == ".jxl");
    CHECK(image_extension(bytes_of("II*\0\x08\0\0\0"sv)) == ".tif");
    CHECK(image_extension(bytes_of("MM\0*\0\0\0\x08"sv)) == ".tif");
    CHECK(image_extension(bytes_of("<svg xmlns=\"http://www.w3.org/2000/svg\">"sv)).empty());
    CHECK(image_extension(bytes_of("RIFF\x24\0\0\0WAVE"sv)).empty());
    CHECK(image_extension(bytes_of("\x89PN"sv)).empty());
    CHECK(image_extension({}).empty());
}

TEST_CASE("save_stream: a picture takes its type's extension and a free name") {
    const TempDir dir;
    std::ofstream{dir.path / "Dropped.png"} << "taken";
    // More than a pipe holds: written as it is read.
    const std::string png = std::string{kPng} + std::string(200'000, 'x');
    Pipe pipe;
    std::jthread writer{[&png, &pipe] {
        CHECK(write(pipe.writer, png.data(), png.size()) == static_cast<ssize_t>(png.size()));
        pipe.close_writer();
    }};
    const CancelToken token;
    const Saved saved = save_stream(dir.path, pipe.reader, "Dropped", Saving::image, token);
    writer.join();
    CHECK(saved.problem == SaveProblem::none);
    CHECK(saved.name == "Dropped 2.png");
    CHECK(nordend::core::read_text_file(dir.path / "Dropped 2.png").text == png);
    CHECK(nordend::core::read_text_file(dir.path / "Dropped.png").text == "taken");
    CHECK(listing(dir.path) == std::vector<std::string>{"Dropped 2.png", "Dropped.png"});
}

TEST_CASE("save_stream: text is saved as it came, a short picture too") {
    const TempDir dir;
    Saved saved = save(dir.path, "zażółć\n", Saving::text);
    CHECK(saved.name == "Dropped.txt");
    CHECK(nordend::core::read_text_file(dir.path / "Dropped.txt").text == "zażółć\n");
    saved = save(dir.path, "\xff\xd8\xff"sv, Saving::image);  // fewer bytes than a head
    CHECK(saved.name == "Dropped.jpg");
}

TEST_CASE("save_stream: nothing stays behind a problem") {
    const TempDir dir;
    CHECK(save(dir.path, "", Saving::text).problem == SaveProblem::empty);
    CHECK(save(dir.path, "<svg></svg> and more bytes", Saving::image).problem ==
          SaveProblem::not_a_picture);
    CHECK(save(dir.path, "\x89PN"sv, Saving::image).problem == SaveProblem::not_a_picture);
    CHECK(save(dir.path, std::string(5000, 't'), Saving::text, {.max_bytes = 4096, .time = 10s})
              .problem == SaveProblem::too_large);

    const CancelToken token;
    {
        Pipe pipe;
        pipe.put("still coming");
        CHECK(save_stream(dir.path, pipe.reader, "Dropped", Saving::text, token,
                          {.max_bytes = 4096, .time = 50ms})
                  .problem == SaveProblem::too_slow);
    }
    CHECK(save(dir.path / "missing", "text", Saving::text).problem == SaveProblem::failed);
    CHECK(listing(dir.path).empty());
}

TEST_CASE("save_stream: a cancelled token gives up") {
    const TempDir dir;
    const CancelToken token;
    token.cancel();
    Pipe pipe;
    pipe.put("text");
    const Saved saved = save_stream(dir.path, pipe.reader, "Dropped", Saving::text, token);
    CHECK(saved.problem == SaveProblem::failed);
    CHECK(saved.error == std::errc::operation_canceled);
    CHECK(listing(dir.path).empty());
}

TEST_CASE("save_text: a new text file, numbered when the name is taken") {
    const TempDir dir;
    CHECK(save_text(dir.path, "https://example.com/\n", "Dropped").name == "Dropped.txt");
    CHECK(save_text(dir.path, "two", "Dropped").name == "Dropped 2.txt");
    CHECK(nordend::core::read_text_file(dir.path / "Dropped.txt").text == "https://example.com/\n");
    CHECK(save_text(dir.path, "", "Dropped").problem == SaveProblem::empty);
    CHECK(listing(dir.path) == std::vector<std::string>{"Dropped 2.txt", "Dropped.txt"});
}
