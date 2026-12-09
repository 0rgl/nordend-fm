#include "nordend/core/memory.hpp"

#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/mman.h>
#include <vector>

#include <doctest/doctest.h>

namespace {

// The "Swap:" line of /proc/self/smaps_rollup, for the message when a check fails: memory swapped
// out is not counted as the process's anonymous memory.
std::string swap_line() {
    std::ifstream in{"/proc/self/smaps_rollup"};
    std::string line;
    while (std::getline(in, line)) {
        if (line.starts_with("Swap:")) {
            return line;
        }
    }
    return "Swap: ?";
}

}  // namespace

TEST_CASE("memory report: the process, malloc and the lines for the log") {
    const nordend::core::MemoryReport before = nordend::core::read_memory_report();
    CHECK(before.rss > 0);
    CHECK(before.anonymous > 0);
    CHECK(before.anonymous <= before.rss);
    REQUIRE_FALSE(before.mappings.empty());
    for (std::size_t i = 1; i < before.mappings.size(); ++i) {
        CHECK(before.mappings[i - 1].rss >= before.mappings[i].rss);  // largest first
    }

    // 64 MB from malloc: malloc counts it. Whether the process grows by it depends on what malloc
    // kept from earlier tests (once on Fedora it reused resident pages: the process's anonymous
    // memory came out the same to the byte, *to be verified*), so the process is checked below
    // with a mapping of its own.
    constexpr std::size_t size = std::size_t{64} << 20U;
    std::vector<std::uint8_t> block(size, 1);
    asm volatile("" : : "r"(block.data()) : "memory");  // NOLINT(hicpp-no-assembler)
    const nordend::core::MemoryReport during = nordend::core::read_memory_report();
#if defined(__GLIBC__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
    // glibc's counters (mallinfo2): musl has none, and under a sanitizer malloc is its own.
    CHECK(during.heap_in_use >= before.heap_in_use + size);
#endif

    // 64 MB mapped and touched here: new pages, which the process's anonymous memory must show.
    const nordend::core::MemoryReport unmapped = nordend::core::read_memory_report();
    void* const mapped =
        ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    REQUIRE(mapped != MAP_FAILED);  // NOLINT(performance-no-int-to-ptr)
    std::memset(mapped, 1, size);
    asm volatile("" : : "r"(mapped) : "memory");  // NOLINT(hicpp-no-assembler)
    const nordend::core::MemoryReport touched = nordend::core::read_memory_report();
    ::munmap(mapped, size);
    INFO("anonymous " << unmapped.anonymous << " before the mapping, " << touched.anonymous
                      << " with it; malloc's arena " << during.heap_arena << ", mmapped "
                      << during.heap_mmapped << "; " << swap_line());
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
    // Other threads (earlier tests' pools, malloc's arenas) may give pages back between the two
    // reads (124 KB short of the block once in the CI): a margin.
    constexpr std::size_t margin = std::size_t{4} << 20U;
    CHECK(touched.anonymous + margin >= unmapped.anonymous + size);
#else
    // The sanitizer's allocator gives freed memory back on its own, between the two reads too
    // (135 MB once in the CI, more than the block): no difference holds, only that the process
    // holds the mapping.
    CHECK(touched.anonymous >= size);
#endif

    const std::vector<std::string> lines = nordend::core::describe(during);
    REQUIRE(lines.size() >= 3);
    CHECK(lines[0].starts_with("process: rss "));
    CHECK(lines.at(1).starts_with("malloc: "));
    CHECK(lines[2].starts_with("gpu: "));  // "?" without a GPU client in the tests
    CHECK(block.back() == 1);
}

TEST_CASE("memory: large blocks go back to the system once freed") {
#if defined(__GLIBC__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
    nordend::core::give_back_large_blocks();
    const nordend::core::MemoryReport before = nordend::core::read_memory_report();
    for (int i = 0; i < 8; ++i) {
        // 20 MB, as a decoded photo preview: over the threshold, so a mapping of its own.
        std::vector<std::uint8_t> block(std::size_t{20} << 20U, static_cast<std::uint8_t>(i));
        CHECK(block.back() == i);
    }
    const nordend::core::MemoryReport after = nordend::core::read_memory_report();
    // malloc's own counters, not the process's anonymous memory: another thread still running
    // from an earlier test (Mesa's software renderer keeps some) may allocate meanwhile.
    CHECK(after.heap_free < before.heap_free + (std::size_t{4} << 20U));    // nothing kept free
    CHECK(after.heap_mmapped <= before.heap_mmapped);                       // each unmapped
    CHECK(after.heap_arena < before.heap_arena + (std::size_t{4} << 20U));  // none in the heap
#endif
}
