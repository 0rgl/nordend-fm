#pragma once

#include <cstddef>
#include <string_view>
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

}  // namespace nordend::fs
