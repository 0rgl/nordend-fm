#pragma once

#include <chrono>
#include <cstdint>
#include <functional>

#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/scroller.hpp"

namespace nordend::views {

// The scrollbar of one scrolling area along one axis: a thin thumb on the area's right edge
// (vertical) or bottom edge (horizontal), shown only when there is something to scroll. Under the
// pointer it widens; a press on the thumb drags it (the content follows, the thumb held where it
// was taken), a press beside it on the track brings the thumb's middle there.
//
// The owner places it at every draw, after the scroller has its extent (place()), draws it over
// the content (draw()), and offers it a left press before its own targets (press()); while
// dragging() the motion and the release are the bar's too.
//
// Unless set_always_visible(true), the bar shows only while used: kLinger after the user scrolls
// (ui::Scroller::moved_by_user()), the pointer leaves it or a drag ends, then it fades out in
// kFadeSteps steps of kFadeStep. Under the pointer and while dragged it stays; where it would be,
// the pointer still finds it. The frames that takes are asked of set_wake()'s callback: one for
// each step, none while it stays or lingers.
//
// Loop thread only.
class ScrollBar {
public:
    using Clock = ui::Scroller::Clock;

    enum class Axis : std::uint8_t { vertical, horizontal };

    static constexpr float kThin = 4.0F;    // at rest
    static constexpr float kWide = 8.0F;    // under the pointer and while dragged
    static constexpr float kReach = 14.0F;  // from the edge inwards, where the pointer finds it
    static constexpr float kMinThumb = 24.0F;
    static constexpr std::chrono::milliseconds kLinger{1000};
    static constexpr std::chrono::milliseconds kFadeStep{50};
    static constexpr int kFadeSteps = 3;  // in sight less and less, gone at the last

    // [view] scrollbar_always_visible, for every bar of the window (off unless set).
    static void set_always_visible(bool always) noexcept;
    [[nodiscard]] static bool always_visible() noexcept;
    // wake(when): a frame wanted at when (now or before: the next one). Empty: none asked for.
    static void set_wake(std::function<void(Clock::time_point)> wake);

    // inset: the gap between the bar and the area's edge.
    explicit ScrollBar(Axis axis = Axis::vertical, float inset = 2.0F) noexcept
        : axis_{axis}, inset_{inset}, switches_{switches()} {}

    // The bar runs along track (its y range for a vertical bar, x range for a horizontal one) at
    // track's right or bottom edge; the scroller gives the range and the offset.
    void place(const ui::Rect& track, const ui::Scroller& scroller, Clock::time_point now);

    // Something to scroll, as last placed.
    [[nodiscard]] bool shown() const noexcept { return max_ > 0.0F && length() > 0.0F; }

    // The point is near enough to the bar to take it.
    [[nodiscard]] bool claims(float x, float y) const noexcept;

    // claims(), and the bar is in sight or about to be (under the pointer, dragged): a faded one
    // leaves the point to what is under it, for a drop or a menu.
    [[nodiscard]] bool covers(float x, float y) const noexcept {
        return claims(x, y) && (visibility_ > 0.0F || hovered_ || dragging_);
    }

    // Widened while hovered or dragged; returns true if that changed.
    bool set_hovered(bool hovered) noexcept;

    [[nodiscard]] bool hovered() const noexcept { return hovered_; }

    // Neither hovered nor dragged, and not used: what was shown went away (a card closed).
    void reset() noexcept;

    // A left press at (x, y): taken (true) when the bar covers the point. On the thumb the drag
    // starts there; on the track the scroller glides so the thumb's middle comes under the
    // pointer, and the drag goes on from that middle.
    bool press(float x, float y, ui::Scroller& scroller, Clock::time_point now);

    // Pointer motion while dragging: the scroller jumps to follow. Returns true when dragging.
    bool drag(float x, float y, ui::Scroller& scroller);

    // The button went up (or the pointer left): ends a drag. Returns true if one was running.
    bool release() noexcept;

    [[nodiscard]] bool dragging() const noexcept { return dragging_; }

    // The thumb, as last placed (empty when not shown).
    [[nodiscard]] ui::Rect thumb() const noexcept;

    // How much of the bar shows, as last placed: 1 in use, down to 0 once faded out.
    [[nodiscard]] float visibility() const noexcept { return visibility_; }

    // fade multiplies the colour's alpha (Quick Look fades in).
    void draw(ui::Renderer& renderer, const theme::Palette& palette, float fade = 1.0F) const;

private:
    [[nodiscard]] static std::uint32_t switches() noexcept;

    [[nodiscard]] float length() const noexcept {
        return axis_ == Axis::vertical ? track_.height : track_.width;
    }

    [[nodiscard]] float start() const noexcept {
        return axis_ == Axis::vertical ? track_.y : track_.x;
    }

    [[nodiscard]] float thumb_length() const noexcept;

    // The offset that puts the thumb's start at position (along the axis).
    [[nodiscard]] float offset_for(float thumb_start) const noexcept;

    Axis axis_;
    float inset_;
    ui::Rect track_{};
    float max_{0.0F};     // the scroller's max_offset()
    float offset_{0.0F};  // the scroller's offset when placed
    bool hovered_{false};
    bool dragging_{false};
    float grab_{0.0F};  // pointer position minus the thumb's start, along the axis
    bool used_{false};  // hovered or dragged: it lingers from the first place() after
    Clock::time_point linger_until_;
    std::uint32_t switches_{0};  // set_always_visible()'s changes seen
    float visibility_{1.0F};
};

}  // namespace nordend::views
