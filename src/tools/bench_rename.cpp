// Renaming plans benchmark (F2 on several entries, the batch rename card). Not installed.
//
//   nordend-bench-rename [--runs N] COUNT...
//
// For each COUNT, a folder of COUNT photos (P000000.ORF...), each with its darktable sidecar and
// every fourth with a duplicate's (P000000_01.ORF.xmp), all photos selected, named in memory:
// plan_one_name() and plan_renames() with numbering, and the sidecars of every photo looked up
// through one SidecarIndex, as moving, copying and deleting them do. The best of N runs.
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "nordend/fs/batch_rename.hpp"
#include "nordend/fs/operations.hpp"

namespace {

// A positive number, or nothing.
std::optional<int> count_of(std::string_view text) {
    int value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value <= 0) {
        return std::nullopt;
    }
    return value;
}

template <typename Run>
double best_of(int runs, const Run& run) {
    double best = 0.0;
    for (int i = 0; i < runs; ++i) {
        const auto start = std::chrono::steady_clock::now();
        run();
        const double took =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count();
        best = i == 0 ? took : std::min(best, took);
    }
    return best;
}

}  // namespace

int main(int argc, char** argv) {
    int runs = 3;
    std::vector<int> counts;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const std::optional<int> number =
            count_of(arg == "--runs" && i + 1 < argc ? std::string_view{argv[++i]} : arg);
        if (!number) {
            counts.clear();
            break;
        }
        if (arg == "--runs") {
            runs = *number;
        } else {
            counts.push_back(*number);
        }
    }
    if (counts.empty()) {
        std::fputs("usage: nordend-bench-rename [--runs N] COUNT...\n", stderr);
        return 2;
    }
    std::printf("%8s %8s %14s %14s %14s\n", "photos", "entries", "plan_one_name", "plan_renames",
                "sidecars");
    for (const int count : counts) {
        std::vector<std::string> entries;
        std::vector<nordend::fs::RenameItem> items;
        for (int i = 0; i < count; ++i) {
            std::string photo = std::format("P{:06}.ORF", i);
            entries.push_back(photo + ".xmp");
            if (i % 4 == 0) {
                entries.push_back(std::format("P{:06}_01.ORF.xmp", i));
            }
            items.push_back({.name = photo, .folder = false});
            entries.push_back(std::move(photo));
        }
        nordend::fs::RenameRules rules;
        rules.numbering = "{name} {n}";
        std::size_t found = 0;
        const double one = best_of(runs, [&] {
            found += nordend::fs::plan_one_name(items, "Trip", entries).items.size();
        });
        const double several = best_of(
            runs, [&] { found += nordend::fs::plan_renames(items, rules, entries).items.size(); });
        const double sidecars = best_of(runs, [&] {
            const nordend::fs::SidecarIndex index{entries};
            for (const nordend::fs::RenameItem& item : items) {
                found += index.of(item.name).size();
            }
        });
        std::printf("%8d %8zu %11.1f ms %11.1f ms %11.1f ms\n", count, entries.size(), one, several,
                    sidecars);
        if (found == 0) {
            return 1;
        }
    }
    return 0;
}
