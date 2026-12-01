#pragma once

#include <cstddef>
#include <fcntl.h>
#include <format>
#include <random>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <utility>

namespace nordend::fs {

// "photo.ORF" -> {"photo", ".ORF"}; no dot (or only a leading one) -> {name, ""}.
inline std::pair<std::string_view, std::string_view> split_extension(std::string_view name) {
    const std::size_t dot = name.rfind('.');
    if (dot == std::string_view::npos || dot == 0) {
        return {name, {}};
    }
    return {name.substr(0, dot), name.substr(dot)};
}

// A hidden name an entry takes on its way to another one: ".nordend-rename-1a2b3c4d".
inline std::string hidden_name(std::random_device& random) {
    return std::format(".nordend-rename-{:08x}", random());
}

// a and b are one name in another case ("a.JPG", "a.jpg"; "Ärger", "ärger"), by Unicode's case
// folding (PCRE2). A trailing dot or space, which FAT also ignores, is another name.
bool only_case_differs(std::string_view a, std::string_view b);

// from and to find the same file: two hard links, or one entry spelled otherwise where case does
// not count (FAT, exFAT, casefold), which only the folder's listing tells apart.
inline bool same_file(int dir, const char* from, const char* to) {
    struct stat a{};
    struct stat b{};
    return fstatat(dir, from, &a, AT_SYMLINK_NOFOLLOW) == 0 &&
           fstatat(dir, to, &b, AT_SYMLINK_NOFOLLOW) == 0 && a.st_dev == b.st_dev &&
           a.st_ino == b.st_ino;
}

}  // namespace nordend::fs
