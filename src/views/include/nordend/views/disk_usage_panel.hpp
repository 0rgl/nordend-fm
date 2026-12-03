#pragma once

// Interactive Disk Usage overlay (Treemap + GPU Sunburst) over the browser window.
// Layout, scanner and sunburst SDF shader adapted from noctalia-dev/luciole (MIT),
// Copyright (c) 2026 noctalia-dev.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/disk_usage.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/scroller.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/views/disk_usage_layout.hpp"
#include "nordend/views/scroll_bar.hpp"

namespace nordend::views {

class DiskUsagePanel {
public:
    using Clock = ui::Scroller::Clock;

    enum class ChartMode : std::uint8_t { treemap, sunburst };

    struct Actions {
        // Opens folder in the browser (select_name non-empty: put cursor on that item).
        std::function<void(const std::filesystem::path& folder, const std::string& select_name)>
            open_folder;
        // Moves path to Trash; panel triggers rescan once trashed.
        std::function<void(const std::filesystem::path& path)> trash_item;
        std::function<void(const std::filesystem::path& path)> copy_path;
    };

    DiskUsagePanel(core::EventLoop& loop, core::WorkerPool& pool, std::function<void()> redraw,
                   Actions actions);
    ~DiskUsagePanel();

    DiskUsagePanel(const DiskUsagePanel&) = delete;
    DiskUsagePanel& operator=(const DiskUsagePanel&) = delete;
    DiskUsagePanel(DiskUsagePanel&&) = delete;
    DiskUsagePanel& operator=(DiskUsagePanel&&) = delete;

    void open(const std::filesystem::path& folder);
    void close();
    void rescan();

    [[nodiscard]] bool is_open() const noexcept { return open_; }

    [[nodiscard]] bool scanning() const noexcept {
        return snapshot_.phase == fs::DiskUsagePhase::running;
    }

    [[nodiscard]] bool animating() const noexcept { return scroller_.animating(); }

    [[nodiscard]] ChartMode chart_mode() const noexcept { return chart_mode_; }

    void set_chart_mode(ChartMode mode);

    [[nodiscard]] const fs::DiskUsageSnapshot& snapshot() const noexcept { return snapshot_; }

    [[nodiscard]] std::uint32_t current_node() const noexcept { return current_node_; }

    [[nodiscard]] std::optional<std::uint32_t> selected_node() const noexcept {
        return selected_node_;
    }

    bool key(const ui::KeyEvent& event, Clock::time_point now);
    void pointer(const ui::PointerEvent& event, Clock::time_point now);
    void draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
              ui::IconSet& icons, Clock::time_point now);

    [[nodiscard]] bool clickable_at(float x, float y) const;

private:
    enum class Button : std::uint8_t {
        up,
        treemap,
        sunburst,
        rescan,
        close,
        open_folder,
        trash,
    };

    void start_scan(const std::filesystem::path& folder,
                    std::optional<std::filesystem::path> restore_subpath = std::nullopt);
    void navigate_to(std::uint32_t node, bool record_history = true,
                     std::optional<std::uint32_t> select = std::nullopt);
    void navigate_up();
    void go_history(int step);
    void activate_node(std::uint32_t node);
    void ensure_selected_visible();
    void rebuild_chart_layout();
    [[nodiscard]] std::optional<Button> button_at(float x, float y) const;
    [[nodiscard]] std::optional<std::size_t> crumb_at(float x, float y) const;
    [[nodiscard]] std::optional<std::size_t> list_row_at(float x, float y) const;

    core::EventLoop& loop_;
    core::WorkerPool& pool_;
    std::function<void()> redraw_;
    Actions actions_;
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
    core::CancelToken scan_token_;
    std::uint64_t scan_generation_{0};

    bool open_{false};
    std::filesystem::path root_path_;
    fs::DiskUsageSnapshot snapshot_;
    ChartMode chart_mode_{ChartMode::treemap};

    std::uint32_t current_node_{0};
    std::optional<std::uint32_t> selected_node_;
    std::optional<std::uint32_t> hovered_node_;
    std::optional<std::string> hovered_aggregated_;
    bool hovered_hub_{false};
    std::vector<std::uint32_t> history_;
    std::size_t history_index_{0};

    // Cached chart geometry for the current node and chart area.
    std::uint32_t layout_node_{fs::kDiskUsageNoParent};
    const fs::DiskUsageTree* layout_tree_{nullptr};
    ChartMode layout_mode_{ChartMode::treemap};
    float layout_width_{0.0F};
    float layout_height_{0.0F};
    std::vector<TreemapRect> treemap_rects_;
    SunburstLayout sunburst_layout_;

    // Last-drawn bounds for hit testing.
    ui::Rect card_{};
    ui::Rect list_area_{};
    ui::Rect chart_area_{};
    ui::Rect up_button_{};
    ui::Rect treemap_button_{};
    ui::Rect sunburst_button_{};
    ui::Rect rescan_button_{};
    ui::Rect close_button_{};
    ui::Rect open_button_{};
    ui::Rect trash_button_{};
    std::vector<std::pair<std::uint32_t, ui::Rect>> crumb_rects_;
    std::optional<Button> hovered_button_;
    std::optional<std::size_t> hovered_crumb_;

    ui::Scroller scroller_;
    ScrollBar scroll_bar_;
};

}  // namespace nordend::views
