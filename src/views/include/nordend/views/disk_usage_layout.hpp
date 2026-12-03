#pragma once

// Squarified treemap and adaptive-ring sunburst layouts for Disk Usage.
// Adapted from noctalia-dev/luciole (src/ui/controls/disk_usage_layout.h), MIT License,
// Copyright (c) 2026 noctalia-dev.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "nordend/fs/disk_usage.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/color.hpp"

namespace nordend::views {

inline constexpr std::uint8_t kDiskUsageSlotCount = 3;

struct TreemapRect {
    std::uint32_t node_index{0};
    float x{0.0F};
    float y{0.0F};
    float width{0.0F};
    float height{0.0F};
    std::uint8_t depth{0};
    std::uint8_t color_slot{0};
    bool aggregated{false};
    bool container{false};
    std::uint64_t bytes{0};
    std::uint32_t aggregated_count{0};
};

struct SunburstSector {
    std::uint32_t node_index{0};
    float start_angle{0.0F};
    float sweep_angle{0.0F};
    float inner_radius{0.0F};
    float outer_radius{0.0F};
    std::uint8_t depth{0};
    std::uint8_t color_slot{0};
};

struct SunburstLayout {
    float center_x{0.0F};
    float center_y{0.0F};
    float hub_radius{0.0F};
    float max_radius{0.0F};
    std::vector<SunburstSector> sectors;
};

struct SunburstHit {
    bool in_hub{false};
    std::optional<std::size_t> sector_index;
};

[[nodiscard]] ui::Color disk_usage_slot_color(const theme::Palette& palette,
                                              std::uint8_t color_slot, std::uint8_t depth);
[[nodiscard]] ui::Color disk_usage_slot_text_color(const theme::Palette& palette,
                                                   std::uint8_t color_slot);

[[nodiscard]] std::vector<TreemapRect> compute_treemap_layout(const fs::DiskUsageTree& tree,
                                                              std::uint32_t root_index, float width,
                                                              float height,
                                                              std::uint8_t max_depth = 3);

[[nodiscard]] std::optional<std::size_t> hit_test_treemap(std::span<const TreemapRect> rects,
                                                          float x, float y);

[[nodiscard]] SunburstLayout compute_sunburst_layout(const fs::DiskUsageTree& tree,
                                                     std::uint32_t root_index, float width,
                                                     float height, std::uint8_t max_depth = 4);

[[nodiscard]] SunburstHit hit_test_sunburst(const SunburstLayout& layout, float x, float y);

}  // namespace nordend::views
