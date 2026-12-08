// Interactive Disk Usage overlay (Treemap + GPU Sunburst) over the browser window.
// Layout, scanner and sunburst SDF shader adapted from noctalia-dev/luciole (MIT),
// Copyright (c) 2026 noctalia-dev.

#include "nordend/views/disk_usage_panel.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "draw_helpers.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/views/format.hpp"

namespace nordend::views {
namespace {

constexpr float kCardMargin = 28.0F;
constexpr float kMaxCardWidth = 1120.0F;
constexpr float kMaxCardHeight = 760.0F;
constexpr float kCardRadius = 12.0F;
constexpr float kHeaderHeight = 46.0F;
constexpr float kCrumbHeight = 30.0F;
constexpr float kFooterHeight = 48.0F;
constexpr float kPadding = 14.0F;
constexpr float kRowHeight = 32.0F;
constexpr float kTitleSize = 15.0F;
constexpr float kTextSize = 13.0F;
// draw_centered keeps 12 px free on each side of a label, so a button needs 24 px beyond its
// text (and a little more for rounding) or the label is cut with an ellipsis.
constexpr float kButtonPadding = 26.0F;
constexpr float kSmallSize = 11.5F;
constexpr float kButtonHeight = 28.0F;
constexpr float kIconSize = 16.0F;

std::string percent_text(std::uint64_t part, std::uint64_t total) {
    if (total == 0) {
        return "0%";
    }
    const double pct = (static_cast<double>(part) * 100.0) / static_cast<double>(total);
    if (pct > 0.0 && pct < 0.1) {
        return "<0.1%";
    }
    if (pct >= 10.0) {
        return std::format("{:.0f}%", pct);
    }
    return std::format("{:.1f}%", pct);
}

std::optional<std::uint32_t> find_path_node(const fs::DiskUsageTree& tree,
                                            const std::filesystem::path& target) {
    const std::filesystem::path root = tree.root.lexically_normal();
    const std::filesystem::path norm = target.lexically_normal();
    if (norm == root) {
        return 0;
    }
    std::error_code error;
    const std::filesystem::path rel = std::filesystem::relative(norm, root, error);
    if (error || rel.empty() || rel.begin()->string() == "..") {
        return std::nullopt;
    }
    std::uint32_t node = 0;
    for (const std::filesystem::path& part : rel) {
        const std::string wanted = part.string();
        if (wanted.empty() || wanted == ".") {
            continue;
        }
        bool found = false;
        for (const std::uint32_t child : tree.children_of(node)) {
            if (tree.nodes[child].name() == wanted) {
                node = child;
                found = true;
                break;
            }
        }
        if (!found) {
            return node;  // closest surviving ancestor
        }
    }
    return node;
}

}  // namespace

DiskUsagePanel::DiskUsagePanel(core::EventLoop& loop, core::WorkerPool& pool,
                               std::function<void()> redraw, Actions actions)
    : loop_{loop}, pool_{pool}, redraw_{std::move(redraw)}, actions_{std::move(actions)} {}

DiskUsagePanel::~DiskUsagePanel() {
    *alive_ = false;
    scan_token_.cancel();
}

void DiskUsagePanel::open(const std::filesystem::path& folder) {
    open_ = true;
    root_path_ = folder;
    current_node_ = 0;
    selected_node_.reset();
    hovered_node_.reset();
    hovered_aggregated_.reset();
    hovered_hub_ = false;
    hovered_button_.reset();
    hovered_crumb_.reset();
    history_.clear();
    history_index_ = 0;
    scroller_.jump_to(0.0F);
    layout_tree_ = nullptr;
    start_scan(folder);
    redraw_();
}

void DiskUsagePanel::close() {
    if (!open_) {
        return;
    }
    open_ = false;
    scan_token_.cancel();
    ++scan_generation_;
    snapshot_ = {};
    treemap_rects_.clear();
    sunburst_layout_ = {};
    layout_tree_ = nullptr;
    card_ = {};
    redraw_();
}

void DiskUsagePanel::rescan() {
    if (!open_ || root_path_.empty()) {
        return;
    }
    std::optional<std::filesystem::path> restore;
    if (snapshot_.tree && current_node_ < snapshot_.tree->nodes.size()) {
        restore = snapshot_.tree->path_of(current_node_);
    }
    start_scan(root_path_, std::move(restore));
}

void DiskUsagePanel::set_chart_mode(ChartMode mode) {
    if (chart_mode_ == mode) {
        return;
    }
    chart_mode_ = mode;
    hovered_node_.reset();
    hovered_aggregated_.reset();
    hovered_hub_ = false;
    layout_tree_ = nullptr;
    redraw_();
}

void DiskUsagePanel::start_scan(const std::filesystem::path& folder,
                                std::optional<std::filesystem::path> restore_subpath) {
    scan_token_.cancel();
    const std::uint64_t generation = ++scan_generation_;
    snapshot_ = {};
    snapshot_.phase = fs::DiskUsagePhase::running;
    snapshot_.root = folder;
    selected_node_.reset();
    hovered_node_.reset();
    hovered_aggregated_.reset();
    hovered_hub_ = false;
    layout_tree_ = nullptr;
    treemap_rects_.clear();
    sunburst_layout_ = {};

    auto last_post = std::make_shared<std::chrono::steady_clock::time_point>(
        std::chrono::steady_clock::now() - std::chrono::milliseconds{200});
    scan_token_ = pool_.submit(
        core::Priority::visible,
        [this, alive = alive_, generation, folder,
         last_post](const core::CancelToken& token) -> fs::DiskUsageSnapshot {
            return fs::walk_disk_usage(folder, token, [&](const fs::DiskUsageSnapshot& snap) {
                if (snap.phase != fs::DiskUsagePhase::running) {
                    return;
                }
                const auto now = std::chrono::steady_clock::now();
                if (now - *last_post < std::chrono::milliseconds{100}) {
                    return;
                }
                *last_post = now;
                loop_.post([this, alive, generation, snap] {
                    if (!*alive || !open_ || generation != scan_generation_) {
                        return;
                    }
                    snapshot_ = snap;
                    redraw_();
                });
            });
        },
        [this, alive = alive_, generation,
         restore = std::move(restore_subpath)](fs::DiskUsageSnapshot done) {
            if (!*alive || !open_ || generation != scan_generation_) {
                return;
            }
            snapshot_ = std::move(done);
            current_node_ = 0;
            if (snapshot_.tree && restore) {
                if (const std::optional<std::uint32_t> found =
                        find_path_node(*snapshot_.tree, *restore);
                    found && snapshot_.tree->nodes[*found].is_directory()) {
                    current_node_ = *found;
                }
            }
            history_ = {current_node_};
            history_index_ = 0;
            selected_node_.reset();
            scroller_.jump_to(0.0F);
            layout_tree_ = nullptr;
            redraw_();
        });
}

void DiskUsagePanel::navigate_to(std::uint32_t node, bool record_history,
                                 std::optional<std::uint32_t> select) {
    if (!snapshot_.tree || node >= snapshot_.tree->nodes.size() ||
        !snapshot_.tree->nodes[node].is_directory()) {
        return;
    }
    if (record_history && (history_.empty() || history_[history_index_] != node)) {
        if (!history_.empty()) {
            history_.resize(history_index_ + 1);
        }
        history_.push_back(node);
        history_index_ = history_.size() - 1;
    }
    current_node_ = node;
    selected_node_ = select;
    hovered_node_.reset();
    hovered_aggregated_.reset();
    hovered_hub_ = false;
    scroller_.jump_to(0.0F);
    if (selected_node_) {
        ensure_selected_visible();
    }
    layout_tree_ = nullptr;
    redraw_();
}

void DiskUsagePanel::navigate_up() {
    if (!snapshot_.tree || current_node_ >= snapshot_.tree->nodes.size()) {
        return;
    }
    const std::uint32_t parent = snapshot_.tree->nodes[current_node_].parent;
    if (parent == fs::kDiskUsageNoParent) {
        return;
    }
    navigate_to(parent, true, current_node_);
}

void DiskUsagePanel::go_history(int step) {
    if (history_.empty()) {
        return;
    }
    if (step < 0 && history_index_ > 0) {
        --history_index_;
        navigate_to(history_[history_index_], false);
    } else if (step > 0 && history_index_ + 1 < history_.size()) {
        ++history_index_;
        navigate_to(history_[history_index_], false);
    }
}

void DiskUsagePanel::activate_node(std::uint32_t node) {
    if (!snapshot_.tree || node >= snapshot_.tree->nodes.size()) {
        return;
    }
    if (snapshot_.tree->nodes[node].is_directory()) {
        const std::span<const std::uint32_t> children = snapshot_.tree->children_of(node);
        navigate_to(
            node, true,
            children.empty() ? std::nullopt : std::optional<std::uint32_t>{children.front()});
        return;
    }
    const std::filesystem::path full = snapshot_.tree->path_of(node);
    const std::filesystem::path parent = full.parent_path();
    const std::string name = full.filename().string();
    close();
    if (actions_.open_folder) {
        actions_.open_folder(parent, name);
    }
}

void DiskUsagePanel::ensure_selected_visible() {
    if (!snapshot_.tree || !selected_node_ || list_area_.empty()) {
        return;
    }
    const std::span<const std::uint32_t> children = snapshot_.tree->children_of(current_node_);
    const auto it = std::ranges::find(children, *selected_node_);
    if (it == children.end()) {
        return;
    }
    const auto row = static_cast<float>(it - children.begin());
    const float top = row * kRowHeight;
    const float bottom = top + kRowHeight;
    const float offset = scroller_.offset();
    if (top < offset) {
        scroller_.jump_to(top);
    } else if (bottom > offset + list_area_.height) {
        scroller_.jump_to(bottom - list_area_.height);
    }
}

void DiskUsagePanel::rebuild_chart_layout() {
    if (!snapshot_.tree || chart_area_.empty()) {
        treemap_rects_.clear();
        sunburst_layout_ = {};
        layout_tree_ = nullptr;
        return;
    }
    if (layout_tree_ == snapshot_.tree.get() && layout_node_ == current_node_ &&
        layout_mode_ == chart_mode_ && std::abs(layout_width_ - chart_area_.width) < 0.5F &&
        std::abs(layout_height_ - chart_area_.height) < 0.5F) {
        return;
    }
    layout_tree_ = snapshot_.tree.get();
    layout_node_ = current_node_;
    layout_mode_ = chart_mode_;
    layout_width_ = chart_area_.width;
    layout_height_ = chart_area_.height;
    if (chart_mode_ == ChartMode::treemap) {
        treemap_rects_ = compute_treemap_layout(*snapshot_.tree, current_node_, chart_area_.width,
                                                chart_area_.height);
        sunburst_layout_ = {};
    } else {
        sunburst_layout_ = compute_sunburst_layout(*snapshot_.tree, current_node_,
                                                   chart_area_.width, chart_area_.height);
        treemap_rects_.clear();
    }
}

bool DiskUsagePanel::key(const ui::KeyEvent& event, Clock::time_point /*now*/) {
    if (!open_) {
        return false;
    }
    const ui::Modifiers mods = event.modifiers;
    if (event.keysym == XKB_KEY_Escape && mods == ui::Modifiers{}) {
        if (selected_node_) {
            selected_node_.reset();
            redraw_();
        } else {
            close();
        }
        return true;
    }
    if (event.keysym == XKB_KEY_F5 && mods == ui::Modifiers{}) {
        rescan();
        return true;
    }
    if (mods.alt && event.keysym == XKB_KEY_Left) {
        go_history(-1);
        return true;
    }
    if (mods.alt && event.keysym == XKB_KEY_Right) {
        go_history(1);
        return true;
    }
    if ((mods.alt && event.keysym == XKB_KEY_Up) ||
        (mods == ui::Modifiers{} &&
         (event.keysym == XKB_KEY_BackSpace || event.keysym == XKB_KEY_Left))) {
        navigate_up();
        return true;
    }
    if (mods.ctrl && mods.shift && (event.keysym == XKB_KEY_C || event.keysym == XKB_KEY_c)) {
        if (snapshot_.tree && actions_.copy_path) {
            const std::uint32_t target = selected_node_.value_or(current_node_);
            if (target < snapshot_.tree->nodes.size()) {
                actions_.copy_path(snapshot_.tree->path_of(target));
            }
        }
        return true;
    }
    if (event.keysym == XKB_KEY_Delete && mods == ui::Modifiers{}) {
        if (snapshot_.tree && selected_node_ && *selected_node_ < snapshot_.tree->nodes.size() &&
            actions_.trash_item) {
            actions_.trash_item(snapshot_.tree->path_of(*selected_node_));
        }
        return true;
    }

    if (!snapshot_.tree) {
        return true;
    }
    const std::span<const std::uint32_t> children = snapshot_.tree->children_of(current_node_);
    if (children.empty()) {
        return true;
    }
    const auto current_index = [&]() -> std::optional<std::size_t> {
        if (!selected_node_) {
            return std::nullopt;
        }
        const auto it = std::ranges::find(children, *selected_node_);
        if (it == children.end()) {
            return std::nullopt;
        }
        return static_cast<std::size_t>(it - children.begin());
    };
    const auto select_at = [&](std::size_t idx) {
        idx = std::min(idx, children.size() - 1);
        selected_node_ = children[idx];
        ensure_selected_visible();
        redraw_();
    };

    if (mods == ui::Modifiers{}) {
        switch (event.keysym) {
            case XKB_KEY_Down: {
                const std::optional<std::size_t> idx = current_index();
                select_at(idx ? std::min(*idx + 1, children.size() - 1) : 0);
                return true;
            }
            case XKB_KEY_Up: {
                const std::optional<std::size_t> idx = current_index();
                select_at(idx ? (*idx > 0 ? *idx - 1 : 0) : children.size() - 1);
                return true;
            }
            case XKB_KEY_Home:
                select_at(0);
                return true;
            case XKB_KEY_End:
                select_at(children.size() - 1);
                return true;
            case XKB_KEY_Page_Down: {
                const auto step = static_cast<std::size_t>(
                    std::max(1.0F, std::floor(list_area_.height / kRowHeight)));
                const std::optional<std::size_t> idx = current_index();
                select_at(idx ? std::min(*idx + step, children.size() - 1) : 0);
                return true;
            }
            case XKB_KEY_Page_Up: {
                const auto step = static_cast<std::size_t>(
                    std::max(1.0F, std::floor(list_area_.height / kRowHeight)));
                const std::optional<std::size_t> idx = current_index();
                select_at(idx ? (*idx > step ? *idx - step : 0) : 0);
                return true;
            }
            case XKB_KEY_Return:
            case XKB_KEY_KP_Enter:
            case XKB_KEY_Right:
                if (selected_node_) {
                    activate_node(*selected_node_);
                }
                return true;
            default:
                break;
        }
    }
    return true;
}

std::optional<DiskUsagePanel::Button> DiskUsagePanel::button_at(float x, float y) const {
    for (const auto& [rect, btn] :
         {std::pair{up_button_, Button::up}, std::pair{treemap_button_, Button::treemap},
          std::pair{sunburst_button_, Button::sunburst}, std::pair{rescan_button_, Button::rescan},
          std::pair{close_button_, Button::close}, std::pair{open_button_, Button::open_folder},
          std::pair{trash_button_, Button::trash}}) {
        if (!rect.empty() && rect.contains(x, y)) {
            return btn;
        }
    }
    return std::nullopt;
}

std::optional<std::size_t> DiskUsagePanel::crumb_at(float x, float y) const {
    for (std::size_t i = 0; i < crumb_rects_.size(); ++i) {
        if (crumb_rects_[i].second.contains(x, y)) {
            return i;
        }
    }
    return std::nullopt;
}

std::optional<std::size_t> DiskUsagePanel::list_row_at(float x, float y) const {
    if (!snapshot_.tree || !list_area_.contains(x, y)) {
        return std::nullopt;
    }
    const std::span<const std::uint32_t> children = snapshot_.tree->children_of(current_node_);
    const float local_y = y - list_area_.y + scroller_.offset();
    if (local_y < 0.0F) {
        return std::nullopt;
    }
    const auto row = static_cast<std::size_t>(local_y / kRowHeight);
    return row < children.size() ? std::optional<std::size_t>{row} : std::nullopt;
}

bool DiskUsagePanel::clickable_at(float x, float y) const {
    if (!open_) {
        return false;
    }
    if (button_at(x, y) || crumb_at(x, y) || list_row_at(x, y)) {
        return true;
    }
    if (snapshot_.tree && chart_area_.contains(x, y)) {
        const float lx = x - chart_area_.x;
        const float ly = y - chart_area_.y;
        if (chart_mode_ == ChartMode::treemap) {
            return hit_test_treemap(treemap_rects_, lx, ly).has_value();
        }
        const SunburstHit hit = hit_test_sunburst(sunburst_layout_, lx, ly);
        return hit.in_hub || hit.sector_index.has_value();
    }
    return false;
}

void DiskUsagePanel::pointer(const ui::PointerEvent& event, Clock::time_point now) {
    if (!open_) {
        return;
    }
    using Kind = ui::PointerEvent::Kind;
    if (event.kind == Kind::motion && scroll_bar_.drag(event.x, event.y, scroller_)) {
        redraw_();
        return;
    }
    if ((event.kind == Kind::release || event.kind == Kind::leave) && scroll_bar_.release()) {
        redraw_();
        return;
    }
    if (scroll_bar_.set_hovered(event.kind != Kind::leave &&
                                scroll_bar_.claims(event.x, event.y))) {
        redraw_();
    }
    if (event.kind == Kind::press && event.button == ui::PointerButton::left &&
        scroll_bar_.press(event.x, event.y, scroller_, now)) {
        redraw_();
        return;
    }
    if (event.kind == Kind::scroll && list_area_.contains(event.x, event.y)) {
        if (event.wheel_y != 0.0F) {
            scroller_.wheel(event.wheel_y, now);
        } else if (event.scroll_finger) {
            if (event.scroll_y != 0.0F) {
                scroller_.finger(event.scroll_y, now);
            }
            if (event.scroll_stop) {
                scroller_.release(now);
            }
        } else if (event.scroll_y != 0.0F) {
            scroller_.wheel(event.scroll_y / ui::Scroller::kWheelStep, now);
        }
        redraw_();
        return;
    }
    if (event.kind == Kind::press && event.button == ui::PointerButton::back) {
        go_history(-1);
        return;
    }
    if (event.kind == Kind::press && event.button == ui::PointerButton::forward) {
        go_history(1);
        return;
    }

    const std::optional<Button> over_btn =
        event.kind == Kind::leave ? std::nullopt : button_at(event.x, event.y);
    const std::optional<std::size_t> over_crumb =
        event.kind == Kind::leave ? std::nullopt : crumb_at(event.x, event.y);
    std::optional<std::uint32_t> over_node;
    std::optional<std::string> over_agg;
    bool over_hub = false;

    if (event.kind != Kind::leave && snapshot_.tree) {
        if (const std::optional<std::size_t> row = list_row_at(event.x, event.y)) {
            const std::span<const std::uint32_t> children =
                snapshot_.tree->children_of(current_node_);
            if (*row < children.size()) {
                over_node = children[*row];
            }
        } else if (chart_area_.contains(event.x, event.y)) {
            const float lx = event.x - chart_area_.x;
            const float ly = event.y - chart_area_.y;
            if (chart_mode_ == ChartMode::treemap) {
                if (const std::optional<std::size_t> hit =
                        hit_test_treemap(treemap_rects_, lx, ly)) {
                    const TreemapRect& r = treemap_rects_[*hit];
                    if (r.aggregated) {
                        over_agg = core::trnf("{} smaller item · {}", "{} smaller items · {}",
                                              r.aggregated_count, r.aggregated_count,
                                              format_size(r.bytes));
                    } else {
                        over_node = r.node_index;
                    }
                }
            } else {
                const SunburstHit hit = hit_test_sunburst(sunburst_layout_, lx, ly);
                over_hub = hit.in_hub;
                if (hit.sector_index && *hit.sector_index < sunburst_layout_.sectors.size()) {
                    over_node = sunburst_layout_.sectors[*hit.sector_index].node_index;
                }
            }
        }
    }

    if (over_btn != hovered_button_ || over_crumb != hovered_crumb_ || over_node != hovered_node_ ||
        over_agg != hovered_aggregated_ || over_hub != hovered_hub_) {
        hovered_button_ = over_btn;
        hovered_crumb_ = over_crumb;
        hovered_node_ = over_node;
        hovered_aggregated_ = std::move(over_agg);
        hovered_hub_ = over_hub;
        redraw_();
    }

    if (event.kind != Kind::press || event.button != ui::PointerButton::left) {
        return;
    }
    if (!card_.contains(event.x, event.y)) {
        close();
        return;
    }
    if (over_btn) {
        switch (*over_btn) {
            case Button::up:
                navigate_up();
                break;
            case Button::treemap:
                set_chart_mode(ChartMode::treemap);
                break;
            case Button::sunburst:
                set_chart_mode(ChartMode::sunburst);
                break;
            case Button::rescan:
                rescan();
                break;
            case Button::close:
                close();
                break;
            case Button::open_folder:
                if (snapshot_.tree && current_node_ < snapshot_.tree->nodes.size()) {
                    const std::filesystem::path target = snapshot_.tree->path_of(current_node_);
                    close();
                    if (actions_.open_folder) {
                        actions_.open_folder(target, {});
                    }
                }
                break;
            case Button::trash:
                if (snapshot_.tree && selected_node_ &&
                    *selected_node_ < snapshot_.tree->nodes.size() && actions_.trash_item) {
                    actions_.trash_item(snapshot_.tree->path_of(*selected_node_));
                }
                break;
        }
        return;
    }
    if (over_crumb && *over_crumb < crumb_rects_.size()) {
        navigate_to(crumb_rects_[*over_crumb].first);
        return;
    }
    if (!snapshot_.tree) {
        return;
    }
    if (const std::optional<std::size_t> row = list_row_at(event.x, event.y)) {
        const std::span<const std::uint32_t> children = snapshot_.tree->children_of(current_node_);
        if (*row < children.size()) {
            const std::uint32_t node = children[*row];
            if (event.click_count >= 2) {
                activate_node(node);
            } else {
                selected_node_ = node;
                redraw_();
            }
        }
        return;
    }
    if (chart_area_.contains(event.x, event.y)) {
        if (over_hub) {
            navigate_up();
            return;
        }
        if (over_node) {
            const fs::DiskUsageNode& node = snapshot_.tree->nodes[*over_node];
            if (node.is_directory()) {
                navigate_to(*over_node);
            } else if (event.click_count >= 2) {
                activate_node(*over_node);
            } else {
                selected_node_ = *over_node;
                ensure_selected_visible();
                redraw_();
            }
        }
    }
}

void DiskUsagePanel::draw(ui::Renderer& renderer, const ui::Rect& bounds,
                          const theme::Palette& palette, ui::IconSet& icons,
                          Clock::time_point now) {
    if (!open_) {
        card_ = {};
        return;
    }

    // Dimmed backdrop behind the card.
    renderer.fill_rect(bounds, palette.shadow.with_alpha(0.45F));

    const float card_w =
        std::min(kMaxCardWidth, std::max(420.0F, bounds.width - (2.0F * kCardMargin)));
    const float card_h =
        std::min(kMaxCardHeight, std::max(320.0F, bounds.height - (2.0F * kCardMargin)));
    card_ = {bounds.x + ((bounds.width - card_w) * 0.5F),
             bounds.y + ((bounds.height - card_h) * 0.5F), card_w, card_h};

    renderer.draw_shadow({card_.x, card_.y + 6.0F, card_.width, card_.height},
                         ui::Corners::all(kCardRadius), 18.0F, palette.shadow.with_alpha(0.35F));
    renderer.draw_box(card_, {.fill = palette.surface_container,
                              .radius = ui::Corners::all(kCardRadius),
                              .border_width = 1.0F,
                              .border = palette.outline_variant});

    renderer.push_clip(card_);

    // --- Header ---
    const float header_y = card_.y;
    const float btn_y = header_y + ((kHeaderHeight - kButtonHeight) * 0.5F);
    const float header_text_y = header_y + ((kHeaderHeight - kTitleSize) * 0.5F) - 1.0F;
    renderer.draw_text(core::tr("Disk Usage"), card_.x + kPadding, header_text_y, kTitleSize,
                       palette.on_surface);

    const auto draw_btn = [&](const ui::Rect& rect, Button id, std::string_view label, bool active,
                              bool enabled = true, bool destructive = false) {
        const bool hovered = enabled && hovered_button_ == id;
        ui::Color fill = palette.surface_container_high;
        ui::Color fg = palette.on_surface;
        if (active) {
            fill = palette.primary;
            fg = palette.on_primary;
        } else if (destructive && enabled) {
            fill = hovered ? palette.error : palette.error_container;
            fg = hovered ? palette.on_error : palette.on_error_container;
        } else if (hovered) {
            fill = palette.surface_container_highest;
        }
        if (!enabled) {
            fg = palette.on_surface_variant.with_alpha(0.45F);
        }
        renderer.draw_box(rect, {.fill = fill, .radius = ui::Corners::all(7.0F)});
        draw_centered(renderer, label, rect, rect.y + ((rect.height - kTextSize) * 0.5F) - 1.0F,
                      kTextSize, fg);
    };

    float right = card_.right() - kPadding;
    close_button_ = {right - kButtonHeight, btn_y, kButtonHeight, kButtonHeight};
    {
        const bool hov = hovered_button_ == Button::close;
        renderer.draw_box(close_button_,
                          {.fill = hov ? palette.surface_container_highest : ui::Color{},
                           .radius = ui::Corners::all(7.0F)});
        icons.draw(renderer, "x", close_button_.x + ((kButtonHeight - kIconSize) * 0.5F),
                   close_button_.y + ((kButtonHeight - kIconSize) * 0.5F), kIconSize,
                   palette.on_surface_variant);
    }
    right = close_button_.x - 8.0F;

    const std::string rescan_label = core::tr("Rescan");
    const float rescan_w = text_width(renderer, rescan_label, kTextSize) + kButtonPadding;
    rescan_button_ = {right - rescan_w, btn_y, rescan_w, kButtonHeight};
    draw_btn(rescan_button_, Button::rescan, rescan_label, false, !scanning());
    right = rescan_button_.x - 10.0F;

    const std::string sun_label = core::tr("Sunburst");
    const std::string tree_label = core::tr("Treemap");
    const float sun_w = text_width(renderer, sun_label, kTextSize) + kButtonPadding;
    const float tree_w = text_width(renderer, tree_label, kTextSize) + kButtonPadding;
    sunburst_button_ = {right - sun_w, btn_y, sun_w, kButtonHeight};
    treemap_button_ = {sunburst_button_.x - 4.0F - tree_w, btn_y, tree_w, kButtonHeight};
    draw_btn(treemap_button_, Button::treemap, tree_label, chart_mode_ == ChartMode::treemap);
    draw_btn(sunburst_button_, Button::sunburst, sun_label, chart_mode_ == ChartMode::sunburst);

    renderer.fill_rect({card_.x, header_y + kHeaderHeight, card_.width, 1.0F / renderer.scale()},
                       palette.outline_variant);

    // --- Breadcrumb strip ---
    const float crumb_y = header_y + kHeaderHeight + 1.0F;
    const bool can_up = snapshot_.tree && current_node_ < snapshot_.tree->nodes.size() &&
                        snapshot_.tree->nodes[current_node_].parent != fs::kDiskUsageNoParent;
    up_button_ = {card_.x + kPadding, crumb_y + 3.0F, 24.0F, 24.0F};
    renderer.draw_box(up_button_, {.fill = (can_up && hovered_button_ == Button::up)
                                               ? palette.surface_container_high
                                               : ui::Color{},
                                   .radius = ui::Corners::all(6.0F)});
    icons.draw(renderer, "chevron-up", up_button_.x + 4.0F, up_button_.y + 4.0F, 16.0F,
               can_up ? palette.on_surface : palette.on_surface_variant.with_alpha(0.35F));

    crumb_rects_.clear();
    float cx = up_button_.right() + 6.0F;
    const float crumb_text_y = crumb_y + ((kCrumbHeight - kTextSize) * 0.5F) - 1.0F;
    if (snapshot_.tree && current_node_ < snapshot_.tree->nodes.size()) {
        const std::vector<std::uint32_t> chain = snapshot_.tree->path_indices(current_node_);
        for (std::size_t i = 0; i < chain.size(); ++i) {
            if (i > 0) {
                icons.draw(renderer, "chevron-right", cx, crumb_y + 8.0F, 14.0F,
                           palette.on_surface_variant);
                cx += 16.0F;
            }
            const std::string_view part = snapshot_.tree->nodes[chain[i]].name();
            const float w = std::min(180.0F, text_width(renderer, part, kTextSize) + 12.0F);
            if (cx + w > card_.right() - kPadding) {
                break;
            }
            const ui::Rect rect{cx, crumb_y + 3.0F, w, 24.0F};
            crumb_rects_.emplace_back(chain[i], rect);
            if (hovered_crumb_ == i) {
                renderer.draw_box(rect, {.fill = palette.surface_container_high,
                                         .radius = ui::Corners::all(6.0F)});
            }
            const bool last = i + 1 == chain.size();
            renderer.draw_text(part, rect.x + 6.0F, crumb_text_y, kTextSize,
                               last ? palette.on_surface : palette.on_surface_variant,
                               std::max(1.0F, w - 12.0F), ui::Ellipsis::middle);
            cx += w + 2.0F;
        }
    } else {
        renderer.draw_text(root_path_.string(), cx, crumb_text_y, kTextSize,
                           palette.on_surface_variant,
                           std::max(1.0F, card_.right() - kPadding - cx), ui::Ellipsis::middle);
    }

    const float body_y = crumb_y + kCrumbHeight;
    const float footer_y = card_.bottom() - kFooterHeight;
    const float body_h = std::max(1.0F, footer_y - body_y);
    renderer.fill_rect({card_.x, body_y, card_.width, 1.0F / renderer.scale()},
                       palette.outline_variant);

    // --- Body ---
    const float list_w = std::clamp(card_.width * 0.36F, 240.0F, 390.0F);
    list_area_ = {card_.x, body_y + 1.0F, list_w, std::max(1.0F, body_h - 2.0F)};
    chart_area_ = {list_area_.right() + kPadding, body_y + kPadding,
                   std::max(1.0F, card_.right() - list_area_.right() - (2.0F * kPadding)),
                   std::max(1.0F, body_h - (2.0F * kPadding))};
    renderer.fill_rect({list_area_.right(), body_y, 1.0F / renderer.scale(), body_h},
                       palette.outline_variant);

    if (snapshot_.phase == fs::DiskUsagePhase::running) {
        const std::string msg =
            core::trf("Scanning… {} · {} files, {} folders", format_size(snapshot_.bytes),
                      snapshot_.files, snapshot_.folders);
        draw_centered(renderer, msg, {card_.x, body_y, card_.width, body_h},
                      body_y + (body_h * 0.5F) - 8.0F, kTextSize, palette.on_surface_variant);
    } else if (snapshot_.phase == fs::DiskUsagePhase::error ||
               snapshot_.phase == fs::DiskUsagePhase::unsupported || !snapshot_.tree) {
        const std::string msg =
            snapshot_.error.empty() ? core::tr("Unable to analyze this folder") : snapshot_.error;
        draw_centered(renderer, msg, {card_.x, body_y, card_.width, body_h},
                      body_y + (body_h * 0.5F) - 8.0F, kTextSize, palette.error);
    } else {
        const fs::DiskUsageTree& tree = *snapshot_.tree;
        const std::span<const std::uint32_t> children = tree.children_of(current_node_);
        const std::uint64_t parent_bytes = tree.nodes[current_node_].bytes;

        // Left list.
        scroller_.set_extent(static_cast<float>(children.size()) * kRowHeight, list_area_.height);
        scroller_.advance(now);
        const float offset = scroller_.offset();
        renderer.push_clip(list_area_);
        if (children.empty()) {
            draw_centered(renderer, core::tr("This folder is empty"), list_area_,
                          list_area_.y + (list_area_.height * 0.5F) - 8.0F, kTextSize,
                          palette.on_surface_variant);
        } else {
            const RowRange range =
                visible_rows(children.size(), kRowHeight, offset, list_area_.height);
            for (std::size_t row = range.first; row < range.last; ++row) {
                const std::uint32_t node_idx = children[row];
                const fs::DiskUsageNode& node = tree.nodes[node_idx];
                const float y = list_area_.y + (static_cast<float>(row) * kRowHeight) - offset;
                const bool selected = selected_node_ == node_idx;
                const bool hovered = hovered_node_ == node_idx;
                if (selected || hovered) {
                    renderer.draw_box({list_area_.x + 6.0F, y + 2.0F, list_area_.width - 14.0F,
                                       kRowHeight - 4.0F},
                                      {.fill = selected ? palette.primary_container
                                                        : palette.surface_container_high,
                                       .radius = ui::Corners::all(6.0F)});
                }
                const ui::Color fg = selected ? palette.on_primary_container : palette.on_surface;
                const ui::Color sub = selected ? palette.on_primary_container.with_alpha(0.75F)
                                               : palette.on_surface_variant;
                icons.draw(renderer, node.is_directory() ? "folder" : "file", list_area_.x + 12.0F,
                           y + ((kRowHeight - kIconSize) * 0.5F), kIconSize,
                           node.is_directory() ? palette.primary : sub);

                const std::string right_text = std::format("{}  {}", format_size(node.bytes),
                                                           percent_text(node.bytes, parent_bytes));
                const float right_w = text_width(renderer, right_text, kSmallSize);
                const float name_x = list_area_.x + 34.0F;
                const float name_w =
                    std::max(1.0F, list_area_.right() - 16.0F - right_w - 8.0F - name_x);
                renderer.draw_text(node.name(), name_x, y + 6.0F, kTextSize, fg, name_w,
                                   ui::Ellipsis::middle);
                renderer.draw_text(right_text, list_area_.right() - 14.0F - right_w, y + 7.0F,
                                   kSmallSize, sub);

                // Share bar along the bottom of the row.
                const float share =
                    parent_bytes > 0
                        ? std::clamp(static_cast<float>(static_cast<double>(node.bytes) /
                                                        static_cast<double>(parent_bytes)),
                                     0.0F, 1.0F)
                        : 0.0F;
                const float bar_w = std::max(0.0F, list_area_.width - 48.0F);
                if (share > 0.0F && bar_w > 4.0F) {
                    const ui::Color bar_color = disk_usage_slot_color(
                        palette, static_cast<std::uint8_t>(row % kDiskUsageSlotCount), 0);
                    renderer.draw_box(
                        {name_x, y + kRowHeight - 5.0F, std::max(2.0F, bar_w * share), 2.0F},
                        {.fill = bar_color, .radius = ui::Corners::all(1.0F)});
                }
            }
        }
        scroll_bar_.place(list_area_, scroller_, now);
        scroll_bar_.draw(renderer, palette);
        renderer.pop_clip();

        // Right chart.
        rebuild_chart_layout();
        renderer.push_clip(chart_area_);
        const std::optional<std::uint32_t> focus = hovered_node_ ? hovered_node_ : selected_node_;
        if (chart_mode_ == ChartMode::treemap) {
            for (const TreemapRect& rect : treemap_rects_) {
                const ui::Rect box{chart_area_.x + rect.x, chart_area_.y + rect.y, rect.width,
                                   rect.height};
                const bool active = !rect.aggregated && focus == rect.node_index;
                const bool dim =
                    focus.has_value() && !active && (!rect.container || rect.depth > 0);
                ui::Color fill = disk_usage_slot_color(palette, rect.color_slot, rect.depth);
                if (rect.aggregated) {
                    fill = palette.surface_container_highest;
                }
                if (dim) {
                    fill = fill.with_alpha(0.45F);
                }
                renderer.draw_box(box, {.fill = fill,
                                        .radius = ui::Corners::all(4.0F),
                                        .border_width = active ? 2.0F : 0.0F,
                                        .border = palette.on_surface});

                const ui::Color label_color =
                    rect.aggregated ? palette.on_surface_variant
                                    : disk_usage_slot_text_color(palette, rect.color_slot);
                const std::string label =
                    rect.aggregated ? core::trnf("{} smaller item", "{} smaller items",
                                                 rect.aggregated_count, rect.aggregated_count)
                                    : std::string{tree.nodes[rect.node_index].name()};
                if (rect.width >= 48.0F && rect.height >= 20.0F) {
                    renderer.draw_text(label, box.x + 6.0F, box.y + 4.0F, kSmallSize, label_color,
                                       std::max(1.0F, box.width - 12.0F), ui::Ellipsis::middle);
                }
                if (!rect.container && rect.width >= 60.0F && rect.height >= 36.0F) {
                    renderer.draw_text(format_size(rect.bytes), box.x + 6.0F, box.y + 19.0F,
                                       kSmallSize, label_color.with_alpha(0.85F),
                                       std::max(1.0F, box.width - 12.0F), ui::Ellipsis::end);
                }
            }
        } else {
            // Sunburst GPU SDF rings.
            std::vector<ui::SunburstSectorDraw> draw_sectors;
            draw_sectors.reserve(sunburst_layout_.sectors.size());
            for (const SunburstSector& sector : sunburst_layout_.sectors) {
                const bool active = focus == sector.node_index;
                const bool dim = focus.has_value() && !active;
                ui::Color fill = disk_usage_slot_color(palette, sector.color_slot, sector.depth);
                if (dim) {
                    fill = fill.with_alpha(0.40F);
                }
                draw_sectors.push_back(
                    {.inner_radius = sector.inner_radius,
                     .outer_radius = sector.outer_radius,
                     .start_angle = sector.start_angle,
                     .sweep_angle = sector.sweep_angle,
                     .fill = fill,
                     .border = active ? palette.on_surface : palette.surface_container,
                     .border_width = active ? 2.0F : 1.0F});
            }
            const float scx = chart_area_.x + sunburst_layout_.center_x;
            const float scy = chart_area_.y + sunburst_layout_.center_y;
            renderer.draw_sunburst_sectors(scx, scy, draw_sectors);

            // Center hub (click goes up).
            if (sunburst_layout_.hub_radius > 16.0F) {
                const float r = sunburst_layout_.hub_radius - 2.0F;
                renderer.draw_box(
                    {scx - r, scy - r, r * 2.0F, r * 2.0F},
                    {.fill = hovered_hub_ && can_up ? palette.surface_container_highest
                                                    : palette.surface_container_high,
                     .radius = ui::Corners::all(r)});
                const ui::Rect hub_box{scx - r + 6.0F, scy - r, std::max(1.0F, (r * 2.0F) - 12.0F),
                                       r * 2.0F};
                draw_centered(renderer, format_size(parent_bytes), hub_box, scy - 12.0F, kTextSize,
                              palette.on_surface);
                draw_centered(renderer, std::string{tree.nodes[current_node_].name()}, hub_box,
                              scy + 4.0F, kSmallSize, palette.on_surface_variant);
            }
        }
        renderer.pop_clip();
    }

    // --- Footer ---
    renderer.fill_rect({card_.x, footer_y, card_.width, 1.0F / renderer.scale()},
                       palette.outline_variant);
    const float fbtn_y = footer_y + ((kFooterHeight - kButtonHeight) * 0.5F);
    const std::string open_label = core::tr("Open Folder");
    const std::string trash_label = core::tr("Move to Trash");
    const float open_w = text_width(renderer, open_label, kTextSize) + kButtonPadding;
    const float trash_w = text_width(renderer, trash_label, kTextSize) + kButtonPadding;
    open_button_ = {card_.right() - kPadding - open_w, fbtn_y, open_w, kButtonHeight};
    trash_button_ = {open_button_.x - 8.0F - trash_w, fbtn_y, trash_w, kButtonHeight};
    const bool has_tree = snapshot_.tree != nullptr;
    const bool can_trash = has_tree && selected_node_.has_value() && actions_.trash_item;
    draw_btn(trash_button_, Button::trash, trash_label, false, can_trash, true);
    draw_btn(open_button_, Button::open_folder, open_label, true, has_tree);

    std::string status;
    if (hovered_aggregated_) {
        status = *hovered_aggregated_;
    } else if (snapshot_.tree) {
        const std::uint32_t shown_node =
            hovered_node_.value_or(selected_node_.value_or(current_node_));
        if (shown_node < snapshot_.tree->nodes.size()) {
            const fs::DiskUsageNode& node = snapshot_.tree->nodes[shown_node];
            if (const fs::DiskUsageFolder* folder = snapshot_.tree->folder_of(shown_node)) {
                status = core::trf("{} · {} · {} files, {} folders", std::string{node.name()},
                                   format_size(node.bytes), folder->files, folder->folders);
            } else {
                status = std::format("{} · {}", node.name(), format_size(node.bytes));
            }
        }
        if (snapshot_.partial() && !hovered_node_) {
            status += " · ";
            if (snapshot_.limited) {
                status += core::tr("limit reached");
            } else if (snapshot_.skipped_mounts > 0) {
                status += core::trnf("{} mount skipped", "{} mounts skipped",
                                     snapshot_.skipped_mounts, snapshot_.skipped_mounts);
            } else if (snapshot_.unavailable > 0) {
                status += core::trnf("{} unreadable", "{} unreadable", snapshot_.unavailable,
                                     snapshot_.unavailable);
            } else {
                status += core::tr("partial result");
            }
        }
    }
    const float status_w = std::max(1.0F, trash_button_.x - 12.0F - (card_.x + kPadding));
    renderer.draw_text(status, card_.x + kPadding,
                       footer_y + ((kFooterHeight - kTextSize) * 0.5F) - 1.0F, kTextSize,
                       palette.on_surface_variant, status_w, ui::Ellipsis::end);

    renderer.pop_clip();
}

}  // namespace nordend::views
