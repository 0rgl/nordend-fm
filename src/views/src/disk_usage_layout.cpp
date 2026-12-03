// Squarified treemap and adaptive-ring sunburst layouts for Disk Usage.
// Adapted from noctalia-dev/luciole (src/ui/controls/disk_usage_layout.cpp), MIT License,
// Copyright (c) 2026 noctalia-dev.

#include "nordend/views/disk_usage_layout.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>

namespace nordend::views {
namespace {

constexpr float kTwoPi = 2.0F * std::numbers::pi_v<float>;
constexpr float kTileGap = 3.0F;
constexpr float kNestedTileGap = 2.0F;
constexpr float kHeaderStripHeight = 22.0F;
constexpr float kMinNestedParentWidth = 72.0F;
constexpr float kMinNestedParentHeight = 56.0F;
constexpr float kMinSubtileSide = 6.0F;
constexpr float kMinNestedSubtileSide = 14.0F;
constexpr double kOtherThreshold = 0.005;
constexpr float kRingGap = 1.5F;
constexpr float kMinSectorArc = 5.0F;
constexpr float kMinSectorAngle = 0.012F;

struct LayoutItem {
    std::uint32_t node_index{0};
    double value{0.0};
    std::uint64_t bytes{0};
    std::uint8_t color_slot{0};
    bool aggregated{false};
    std::uint32_t aggregated_count{0};
};

ui::Color lerp_color(ui::Color a, ui::Color b, float t) noexcept {
    return {.r = a.r + ((b.r - a.r) * t),
            .g = a.g + ((b.g - a.g) * t),
            .b = a.b + ((b.b - a.b) * t),
            .a = a.a + ((b.a - a.a) * t)};
}

float worst_aspect(std::span<const double> areas, float short_side) {
    if (areas.empty() || short_side <= 0.0F) {
        return std::numeric_limits<float>::infinity();
    }
    double sum = 0.0;
    double min_area = areas.front();
    double max_area = areas.front();
    for (const double a : areas) {
        sum += a;
        min_area = std::min(min_area, a);
        max_area = std::max(max_area, a);
    }
    if (sum <= 0.0 || min_area <= 0.0) {
        return std::numeric_limits<float>::infinity();
    }
    const double s2 = static_cast<double>(short_side) * static_cast<double>(short_side);
    const double sum2 = sum * sum;
    return static_cast<float>(std::max((s2 * max_area) / sum2, sum2 / (s2 * min_area)));
}

// NOLINTNEXTLINE(misc-no-recursion): bounded by max_depth (<= 4)
void squarify_into(const fs::DiskUsageTree& tree, std::vector<LayoutItem> items, float x, float y,
                   float w, float h, std::uint8_t depth, std::uint8_t max_depth,
                   std::vector<TreemapRect>& out) {
    if (items.empty() || w <= 0.0F || h <= 0.0F) {
        return;
    }
    double total_value = 0.0;
    for (const LayoutItem& item : items) {
        total_value += item.value;
    }
    if (total_value <= 0.0) {
        return;
    }

    const double total_area = static_cast<double>(w) * static_cast<double>(h);
    std::vector<double> scaled_areas;
    scaled_areas.reserve(items.size());
    for (const LayoutItem& item : items) {
        scaled_areas.push_back((item.value / total_value) * total_area);
    }

    float rx = x;
    float ry = y;
    float rw = w;
    float rh = h;
    std::size_t index = 0;

    while (index < items.size() && rw > 0.0F && rh > 0.0F) {
        const float short_side = std::min(rw, rh);
        std::size_t row_end = index + 1;
        double row_sum = scaled_areas[index];
        float best_worst =
            worst_aspect(std::span<const double>{scaled_areas}.subspan(index, 1), short_side);

        while (row_end < items.size()) {
            const float candidate = worst_aspect(
                std::span<const double>{scaled_areas}.subspan(index, row_end - index + 1),
                short_side);
            if (candidate <= best_worst) {
                best_worst = candidate;
                row_sum += scaled_areas[row_end];
                ++row_end;
            } else {
                break;
            }
        }

        const bool horizontal_strip = rw >= rh;
        const float strip_thickness =
            short_side > 0.0F ? static_cast<float>(row_sum / static_cast<double>(short_side))
                              : 0.0F;
        float cursor = horizontal_strip ? ry : rx;

        for (std::size_t i = index; i < row_end; ++i) {
            const float frac = row_sum > 0.0 ? static_cast<float>(scaled_areas[i] / row_sum) : 0.0F;
            float tx = 0.0F;
            float ty = 0.0F;
            float tw = 0.0F;
            float th = 0.0F;
            if (horizontal_strip) {
                tx = rx;
                ty = cursor;
                tw = std::min(strip_thickness, rw);
                th = frac * rh;
                cursor += th;
            } else {
                tx = cursor;
                ty = ry;
                tw = frac * rw;
                th = std::min(strip_thickness, rh);
                cursor += tw;
            }

            const float inset = (depth == 0 ? kTileGap : kNestedTileGap) * 0.5F;
            const float ix = tx + inset;
            const float iy = ty + inset;
            const float iw = tw - (inset * 2.0F);
            const float ih = th - (inset * 2.0F);
            const float min_side = depth == 0 ? kMinSubtileSide : kMinNestedSubtileSide;
            if (iw >= min_side && ih >= min_side) {
                const LayoutItem& item = items[i];
                const std::size_t emitted = out.size();
                out.push_back({.node_index = item.node_index,
                               .x = ix,
                               .y = iy,
                               .width = iw,
                               .height = ih,
                               .depth = depth,
                               .color_slot = item.color_slot,
                               .aggregated = item.aggregated,
                               .container = false,
                               .bytes = item.bytes,
                               .aggregated_count = item.aggregated_count});

                if (!item.aggregated && depth + 1 < max_depth && iw >= kMinNestedParentWidth &&
                    ih >= kMinNestedParentHeight) {
                    const fs::DiskUsageNode& node = tree.nodes[item.node_index];
                    const std::span<const std::uint32_t> nested = tree.children_of(item.node_index);
                    if (!nested.empty()) {
                        std::vector<LayoutItem> child_items;
                        std::uint64_t other_bytes = 0;
                        std::uint32_t other_count = 0;
                        std::uint32_t first_other = 0;
                        const auto parent_bytes = static_cast<double>(node.bytes);
                        for (const std::uint32_t child_idx : nested) {
                            const fs::DiskUsageNode& child = tree.nodes[child_idx];
                            if (child.bytes == 0) {
                                continue;
                            }
                            if (parent_bytes > 0.0 &&
                                static_cast<double>(child.bytes) / parent_bytes < kOtherThreshold &&
                                child_items.size() >= 6) {
                                if (other_count == 0) {
                                    first_other = child_idx;
                                }
                                other_bytes += child.bytes;
                                ++other_count;
                            } else {
                                child_items.push_back({.node_index = child_idx,
                                                       .value = static_cast<double>(child.bytes),
                                                       .bytes = child.bytes,
                                                       .color_slot = item.color_slot});
                            }
                        }
                        if (other_count > 0 && other_bytes > 0) {
                            child_items.push_back({.node_index = first_other,
                                                   .value = static_cast<double>(other_bytes),
                                                   .bytes = other_bytes,
                                                   .color_slot = item.color_slot,
                                                   .aggregated = true,
                                                   .aggregated_count = other_count});
                        }
                        constexpr float kInnerPad = 3.0F;
                        const float inner_w = iw - (kInnerPad * 2.0F);
                        const float inner_h = ih - kHeaderStripHeight - kInnerPad;
                        if (!child_items.empty() && inner_w >= kMinSubtileSide * 2.0F &&
                            inner_h >= kMinSubtileSide * 2.0F) {
                            squarify_into(tree, std::move(child_items), ix + kInnerPad,
                                          iy + kHeaderStripHeight, inner_w, inner_h,
                                          static_cast<std::uint8_t>(depth + 1), max_depth, out);
                            out[emitted].container = out.size() > emitted + 1;
                        }
                    }
                }
            }
        }

        if (horizontal_strip) {
            rx += strip_thickness;
            rw = std::max(0.0F, rw - strip_thickness);
        } else {
            ry += strip_thickness;
            rh = std::max(0.0F, rh - strip_thickness);
        }
        index = row_end;
    }
}

// NOLINTNEXTLINE(misc-no-recursion): bounded by max_depth (<= 4)
void build_sunburst_ring(const fs::DiskUsageTree& tree, std::uint32_t parent_index,
                         float start_angle, float sweep_angle, std::uint8_t depth,
                         std::uint8_t max_depth, std::uint8_t inherited_slot,
                         std::uint8_t& max_seen_depth, std::vector<SunburstSector>& out) {
    if (depth >= max_depth || parent_index >= tree.nodes.size() || sweep_angle < kMinSectorAngle) {
        return;
    }
    const fs::DiskUsageNode& parent = tree.nodes[parent_index];
    const std::span<const std::uint32_t> children = tree.children_of(parent_index);
    if (children.empty()) {
        return;
    }
    std::uint64_t children_total = 0;
    for (const std::uint32_t child : children) {
        children_total += tree.nodes[child].bytes;
    }
    if (children_total == 0) {
        return;
    }
    const auto denom = static_cast<double>(std::max(parent.bytes, children_total));

    float angle = start_angle;
    for (std::uint32_t i = 0; i < children.size(); ++i) {
        const std::uint32_t child_idx = children[i];
        const fs::DiskUsageNode& child = tree.nodes[child_idx];
        if (child.bytes == 0) {
            continue;
        }
        const auto child_sweep = static_cast<float>((static_cast<double>(child.bytes) / denom) *
                                                    static_cast<double>(sweep_angle));
        if (child_sweep < kMinSectorAngle) {
            angle += child_sweep;
            continue;
        }
        const std::uint8_t slot =
            depth == 0 ? static_cast<std::uint8_t>(i % kDiskUsageSlotCount) : inherited_slot;
        max_seen_depth = std::max(max_seen_depth, depth);
        out.push_back({.node_index = child_idx,
                       .start_angle = angle,
                       .sweep_angle = child_sweep,
                       .inner_radius = 0.0F,
                       .outer_radius = 0.0F,
                       .depth = depth,
                       .color_slot = slot});
        if (!tree.children_of(child_idx).empty() && depth + 1 < max_depth) {
            build_sunburst_ring(tree, child_idx, angle, child_sweep,
                                static_cast<std::uint8_t>(depth + 1), max_depth, slot,
                                max_seen_depth, out);
        }
        angle += child_sweep;
    }
}

}  // namespace

ui::Color disk_usage_slot_color(const theme::Palette& palette, std::uint8_t color_slot,
                                std::uint8_t depth) {
    const std::array<ui::Color, kDiskUsageSlotCount> bases{palette.primary, palette.secondary,
                                                           palette.tertiary};
    const ui::Color base = bases[color_slot % kDiskUsageSlotCount];
    const float step = static_cast<float>(std::min<std::uint8_t>(depth, 4)) * 0.07F;
    return step > 0.0F ? lerp_color(base, disk_usage_slot_text_color(palette, color_slot), step)
                       : base;
}

ui::Color disk_usage_slot_text_color(const theme::Palette& palette, std::uint8_t color_slot) {
    const std::array<ui::Color, kDiskUsageSlotCount> text{palette.on_primary, palette.on_secondary,
                                                          palette.on_tertiary};
    return text[color_slot % kDiskUsageSlotCount];
}

std::vector<TreemapRect> compute_treemap_layout(const fs::DiskUsageTree& tree,
                                                std::uint32_t root_index, float width, float height,
                                                std::uint8_t max_depth) {
    std::vector<TreemapRect> result;
    if (tree.nodes.empty() || root_index >= tree.nodes.size() || width <= 0.0F || height <= 0.0F ||
        max_depth == 0) {
        return result;
    }
    const fs::DiskUsageNode& root = tree.nodes[root_index];
    const std::span<const std::uint32_t> children = tree.children_of(root_index);
    if (children.empty()) {
        return result;
    }

    std::vector<LayoutItem> items;
    std::uint64_t other_bytes = 0;
    std::uint32_t other_count = 0;
    std::uint32_t first_other = 0;
    const auto root_bytes = static_cast<double>(root.bytes);

    for (std::uint32_t i = 0; i < children.size(); ++i) {
        const std::uint32_t child_idx = children[i];
        const fs::DiskUsageNode& child = tree.nodes[child_idx];
        if (child.bytes == 0) {
            continue;
        }
        if (root_bytes > 0.0 && static_cast<double>(child.bytes) / root_bytes < kOtherThreshold &&
            items.size() >= 12) {
            if (other_count == 0) {
                first_other = child_idx;
            }
            other_bytes += child.bytes;
            ++other_count;
        } else {
            items.push_back({.node_index = child_idx,
                             .value = static_cast<double>(child.bytes),
                             .bytes = child.bytes,
                             .color_slot = static_cast<std::uint8_t>(i % kDiskUsageSlotCount)});
        }
    }
    if (other_count > 0 && other_bytes > 0) {
        items.push_back(
            {.node_index = first_other,
             .value = static_cast<double>(other_bytes),
             .bytes = other_bytes,
             .color_slot = static_cast<std::uint8_t>(items.size() % kDiskUsageSlotCount),
             .aggregated = true,
             .aggregated_count = other_count});
    }

    squarify_into(tree, std::move(items), 0.0F, 0.0F, width, height, 0, max_depth, result);
    return result;
}

std::optional<std::size_t> hit_test_treemap(std::span<const TreemapRect> rects, float x, float y) {
    for (std::size_t i = rects.size(); i-- > 0;) {
        const TreemapRect& r = rects[i];
        if (x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height) {
            return i;
        }
    }
    return std::nullopt;
}

SunburstLayout compute_sunburst_layout(const fs::DiskUsageTree& tree, std::uint32_t root_index,
                                       float width, float height, std::uint8_t max_depth) {
    SunburstLayout layout;
    layout.center_x = width * 0.5F;
    layout.center_y = height * 0.5F;
    layout.max_radius = std::max(0.0F, (std::min(width, height) * 0.5F) - 6.0F);
    layout.hub_radius = layout.max_radius * 0.20F;
    if (tree.nodes.empty() || root_index >= tree.nodes.size() || layout.max_radius <= 8.0F ||
        max_depth == 0) {
        return layout;
    }

    std::uint8_t max_seen_depth = 0;
    build_sunburst_ring(tree, root_index, 0.0F, kTwoPi, 0, max_depth, 0, max_seen_depth,
                        layout.sectors);
    if (layout.sectors.empty()) {
        return layout;
    }

    const float total_span = layout.max_radius - layout.hub_radius;
    std::size_t used_rings = static_cast<std::size_t>(max_seen_depth) + 1U;
    std::vector<float> inner_r;
    std::vector<float> outer_r;
    for (int pass = 0; pass < 4 && !layout.sectors.empty(); ++pass) {
        std::vector<float> coverage(used_rings, 0.0F);
        for (const SunburstSector& s : layout.sectors) {
            coverage[s.depth] += s.sweep_angle / kTwoPi;
        }
        std::vector<float> weights(used_rings);
        float weight_sum = 0.0F;
        float weight = 1.0F;
        for (std::size_t d = 0; d < used_rings; ++d) {
            weights[d] = weight * (0.25F + (0.75F * std::min(coverage[d], 1.0F)));
            weight_sum += weights[d];
            weight *= 0.78F;
        }
        inner_r.assign(used_rings, 0.0F);
        outer_r.assign(used_rings, 0.0F);
        float cursor = layout.hub_radius;
        for (std::size_t d = 0; d < used_rings; ++d) {
            const float band = (weights[d] / weight_sum) * total_span;
            inner_r[d] = cursor + kRingGap;
            outer_r[d] = cursor + band;
            cursor += band;
        }

        std::optional<std::uint8_t> dropped_depth;
        const std::size_t before = layout.sectors.size();
        std::erase_if(layout.sectors, [&](const SunburstSector& s) {
            if (dropped_depth && s.depth > *dropped_depth) {
                return true;
            }
            dropped_depth.reset();
            const std::size_t d = s.depth;
            if (outer_r[d] <= inner_r[d] ||
                s.sweep_angle * (inner_r[d] + outer_r[d]) * 0.5F < kMinSectorArc) {
                dropped_depth = s.depth;
                return true;
            }
            return false;
        });
        if (layout.sectors.size() == before) {
            break;
        }
        std::uint8_t deepest = 0;
        for (const SunburstSector& s : layout.sectors) {
            deepest = std::max(deepest, s.depth);
        }
        used_rings = static_cast<std::size_t>(deepest) + 1U;
    }
    for (SunburstSector& s : layout.sectors) {
        s.inner_radius = inner_r[s.depth];
        s.outer_radius = outer_r[s.depth];
    }
    return layout;
}

SunburstHit hit_test_sunburst(const SunburstLayout& layout, float x, float y) {
    const float dx = x - layout.center_x;
    const float dy = y - layout.center_y;
    const float r = std::hypot(dx, dy);
    if (r <= layout.hub_radius) {
        return {.in_hub = true, .sector_index = std::nullopt};
    }
    if (r > layout.max_radius) {
        return {};
    }
    float angle = std::atan2(dx, -dy);
    if (angle < 0.0F) {
        angle += kTwoPi;
    }
    for (std::size_t i = 0; i < layout.sectors.size(); ++i) {
        const SunburstSector& s = layout.sectors[i];
        if (r >= s.inner_radius && r <= s.outer_radius && angle >= s.start_angle &&
            angle < s.start_angle + s.sweep_angle) {
            return {.in_hub = false, .sector_index = i};
        }
    }
    return {};
}

}  // namespace nordend::views
