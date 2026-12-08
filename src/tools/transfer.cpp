// Copy and move engine from the command line (ROADMAP 6.3). Not installed.
//
//   nordend-transfer [--move] [--force-copy] [--threads N] SOURCE_DIR DESTINATION_DIR [NAME...]
//   nordend-transfer --trash SOURCE_DIR NAME...
//   nordend-transfer --erase SOURCE_DIR NAME...
//
// Copies (or moves) NAMEs (default: everything in SOURCE_DIR) as Ctrl+V does, conflicts
// skipped, and prints files, bytes, time and rate. Compare with: time cp -a SOURCE_DIR/. DEST.
// --threads N: how many threads copy a folder's files (default: Nordend's choice).
// --trash moves NAMEs to the trash as Delete does (ROADMAP 6.4): the real one, from
// $XDG_DATA_HOME or $HOME. --erase deletes NAMEs for good as Shift+Delete does (ROADMAP 6.4d),
// sidecars along: compare with time rm -rf. A SOURCE_DIR inside an archive ("x.tar.gz" or
// "x.zip/docs") extracts, by the engine in its cage as Ctrl+V does (0.9.0): compare with tar x.
// --zip NAME / --tar-gz NAME compress NAMEs into DESTINATION_DIR/NAME as "Compress" does (0.9.0):
// compare with zip -r and tar czf.
// --progress prints, on stderr, the time and the bytes done whenever the engine reports, at most
// every 0.25 s; --cancel-after S cancels the operation after S seconds; --sync then waits until
// the destination's disk has it all (syncfs) and says when. With a disk slowed down
// (podman --device-write-bps), they show whether the progress follows the disk and how soon a
// cancel stops (docs/benchmarks.md).
#include "nordend/fs/transfer.hpp"

#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <vector>

#include "nordend/core/worker_pool.hpp"
#include "nordend/engines/engines.hpp"
#include "nordend/fs/archive_folder.hpp"
#include "nordend/fs/compress.hpp"
#include "nordend/fs/erase.hpp"
#include "nordend/fs/extract.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/isolate/helpers.hpp"

namespace fs = nordend::fs;

int main(int argc, char** argv) {
    const std::span args{argv + 1, static_cast<std::size_t>(argc > 0 ? argc - 1 : 0)};
    fs::TransferRequest request;
    std::vector<std::string> positional;
    bool show_progress = false;
    bool wait_for_disk = false;
    double cancel_after = 0.0;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const char* const arg = args[i];
        const std::string_view option{arg};
        if (option == "--threads" && i + 1 < args.size()) {
            const std::string_view count{args[++i]};
            std::size_t threads = 0;
            const auto [end, failed] =
                std::from_chars(count.data(), count.data() + count.size(), threads);
            if (failed != std::errc{} || end != count.data() + count.size() || threads == 0 ||
                threads > 64) {
                std::fputs("nordend-transfer: --threads wants a number from 1 to 64\n", stderr);
                return 2;
            }
            request.threads = threads;
        } else if (option == "--move") {
            request.kind = fs::TransferKind::move;
        } else if (option == "--trash") {
            request.kind = fs::TransferKind::trash;
        } else if (option == "--erase") {
            request.kind = fs::TransferKind::erase;
        } else if ((option == "--zip" || option == "--tar-gz") && i + 1 < args.size()) {
            request.kind = fs::TransferKind::compress;
            request.tar_gz = option == "--tar-gz";
            request.archive_name = args[++i];
        } else if (option == "--force-copy") {
            request.force_copy = true;
        } else if (option == "--progress") {
            show_progress = true;
        } else if (option == "--sync") {
            wait_for_disk = true;
        } else if (option == "--cancel-after" && i + 1 < args.size()) {
            const std::string_view seconds{args[++i]};
            const auto [end, failed] =
                std::from_chars(seconds.data(), seconds.data() + seconds.size(), cancel_after);
            if (failed != std::errc{} || end != seconds.data() + seconds.size() ||
                !std::isfinite(cancel_after) || cancel_after <= 0.0) {
                std::fputs("nordend-transfer: --cancel-after wants seconds, above 0\n", stderr);
                return 2;
            }
        } else {
            positional.emplace_back(arg);
        }
    }
    const bool trash = request.kind == fs::TransferKind::trash;
    const bool erase = request.kind == fs::TransferKind::erase;
    if (positional.size() < 2) {
        std::fputs(
            "usage: nordend-transfer [--move] [--force-copy] [--threads N] [--progress] "
            "[--cancel-after S] [--sync] SOURCE_DIR DESTINATION_DIR [NAME...]\n"
            "       nordend-transfer --trash SOURCE_DIR NAME...\n"
            "       nordend-transfer --erase SOURCE_DIR NAME...\n",
            stderr);
        return 2;
    }
    if (trash) {
        // No destination: the home trash; every name is given.
        positional.insert(positional.begin() + 1, fs::home_trash().string());
    } else if (erase) {
        positional.insert(positional.begin() + 1, std::string{});  // no destination
    }
    try {
        request.source = positional[0];
        request.destination = positional[1];
        request.names.assign(positional.begin() + 2, positional.end());
        const std::optional<fs::ArchiveLocation> archive = fs::find_archive(request.source);
        if (archive) {
            // The engines read it, as in Nordend; the names default to the folder's in it.
            auto registry =
                std::make_shared<const nordend::engines::Registry>(nordend::engines::Registry::load(
                    nordend::engines::default_directory(), nordend::engines::locate_program));
            nordend::isolate::use_engines(*registry);
            nordend::engines::set_installed(std::move(registry));
            if (request.names.empty()) {
                const auto tree = fs::archive_tree(archive->archive, nullptr);
                if (const auto* entries = tree->folder(archive->inner); entries != nullptr) {
                    for (const fs::Entry& entry : *entries) {
                        request.names.push_back(entry.name);
                    }
                }
            }
        } else if (request.names.empty()) {
            for (const auto& entry : std::filesystem::directory_iterator{request.source}) {
                request.names.push_back(entry.path().filename().string());
            }
        }
        using Clock = std::chrono::steady_clock;
        const auto start = Clock::now();
        const auto since = [start] {
            return std::chrono::duration<double>(Clock::now() - start).count();
        };
        double reported = -1.0;
        const auto report = [&](const fs::TransferProgress& progress) {
            const double now = since();
            if (now - reported < 0.25 && progress.bytes_done < progress.bytes_total) {
                return;
            }
            reported = now;
            std::fprintf(stderr, "%8.3f s  %8.1f / %.1f MB  %zu / %zu files\n", now,
                         static_cast<double>(progress.bytes_done) / 1e6,
                         static_cast<double>(progress.bytes_total) / 1e6, progress.files_done,
                         progress.files_total);
        };
        const fs::TransferCallbacks callbacks{
            .progress =
                show_progress ? std::function<void(const fs::TransferProgress&)>{report} : nullptr,
            .resolve = [](const fs::Conflict&) { return fs::Resolution::skip; }};
        const nordend::core::CancelToken token;
        const std::jthread canceller{[&token, cancel_after](const std::stop_token& stop) {
            if (cancel_after <= 0.0) {
                return;
            }
            const auto due = Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                                std::chrono::duration<double>(cancel_after));
            while (!stop.stop_requested() && Clock::now() < due) {
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            if (!stop.stop_requested()) {
                token.cancel();
            }
        }};
        fs::TransferResult result;
        if (trash) {
            result = fs::run_trash(request, token, callbacks);
        } else if (erase) {
            result = fs::run_erase(request, token, callbacks);
        } else if (request.kind == fs::TransferKind::compress) {
            result = fs::run_compress(request, token, callbacks);
        } else if (archive) {
            result = fs::run_extract(request, token, callbacks);
        } else {
            result = fs::run_transfer(request, token, callbacks);
        }
        const double seconds = since();
        if (!result.refused.empty()) {
            std::fprintf(stderr, "refused: %s\n", result.refused.c_str());
            return 1;
        }
        for (const std::string& error : result.errors) {
            std::fprintf(stderr, "error: %s\n", error.c_str());
        }
        if (trash) {
            std::printf("%zu items to the trash in %.3f s\n", result.files_done, seconds);
            return result.errors.empty() ? 0 : 1;
        }
        if (erase) {
            std::printf("%zu files and folders (%.1f MB) deleted in %.3f s\n", result.files_done,
                        static_cast<double>(result.bytes_done) / 1e6, seconds);
            return result.errors.empty() ? 0 : 1;
        }
        std::printf("%zu files, %.1f MB in %.3f s: %.0f MB/s\n", result.files_done,
                    static_cast<double>(result.bytes_done) / 1e6, seconds,
                    static_cast<double>(result.bytes_done) / 1e6 / seconds);
        if (wait_for_disk) {
            // What the engine left in the page cache: how long its disk still writes after it.
            const int folder =
                open(request.destination.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            const bool synced = folder >= 0 && syncfs(folder) == 0;
            if (folder >= 0) {
                close(folder);
            }
            if (!synced) {
                std::perror("nordend-transfer: syncfs");
                return 1;
            }
            const double on_disk = since();
            std::printf("on the disk %.3f s after the start, %.3f s after the end\n", on_disk,
                        on_disk - seconds);
        }
        return result.errors.empty() ? 0 : 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "nordend-transfer: %s\n", e.what());
        return 1;
    }
}
