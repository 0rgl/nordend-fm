#include "nordend/views/scroll_bar.hpp"

#include <algorithm>
#include <cstdint>
#include <utility>

namespace nordend::views {

namespace {

struct Showing {
    bool always{false};
    std::uint32_t switches{0};  // how often always changed: each bar shows a while after
    std::function<void(ScrollBar::Clock::time_point)> wake;
};

Showing& showing() {
    static Showing shared;
    return shared;
}

}  // namespace

void ScrollBar::set_always_visible(bool always) noexcept {
    Showing& shared = showing();
    if (shared.always != always) {
        shared.always = always;
        ++shared.switches;
    }
}

std::uint32_t ScrollBar::switches() noexcept { return showing().switches; }

bool ScrollBar::always_visible() noexcept { return showing().always; }

void ScrollBar::set_wake(std::function<void(Clock::time_point)> wake) {
    showing().wake = std::move(wake);
}

void ScrollBar::place(const ui::Rect& track, const ui::Scroller& scroller, Clock::time_point now) {
    const bool moved = scroller.moved_by_user() && scroller.offset() != offset_;
    track_ = track;
    max_ = scroller.max_offset();
    offset_ = scroller.offset();
    if (!shown() && !dragging_) {
        hovered_ = false;
    }
    const Showing& shared = showing();
    if (switches_ != shared.switches) {
        switches_ = shared.switches;
        used_ = true;
    }
    if (shared.always) {
        visibility_ = 1.0F;
        return;
    }
    if (!shown()) {
        visibility_ = 1.0F;
        used_ = false;  // not carried over to what is shown next
        return;
    }
    if (hovered_ || dragging_) {
        visibility_ = 1.0F;
        used_ = true;
        return;  // stays, no frames wanted
    }
    if (moved || used_) {
        linger_until_ = now + kLinger;
        used_ = false;
    }
    if (now < linger_until_) {
        visibility_ = 1.0F;
        if (shared.wake) {
            shared.wake(linger_until_);
        }
        return;
    }
    // A few steps, each a frame of its own, rather than one for every frame the screen shows.
    const auto steps = ((now - linger_until_) / kFadeStep) + 1;
    visibility_ =
        std::max(0.0F, 1.0F - (static_cast<float>(steps) / static_cast<float>(kFadeSteps)));
    if (visibility_ > 0.0F && shared.wake) {
        shared.wake(linger_until_ + (steps * kFadeStep));
    }
}

float ScrollBar::thumb_length() const noexcept {
    const float content = max_ + length();
    return std::min(length(), std::max(kMinThumb, length() * length() / content));
}

float ScrollBar::offset_for(float thumb_start) const noexcept {
    const float travel = length() - thumb_length();
    if (travel <= 0.0F) {
        return 0.0F;
    }
    return std::clamp((thumb_start - start()) / travel, 0.0F, 1.0F) * max_;
}

ui::Rect ScrollBar::thumb() const noexcept {
    if (!shown()) {
        return {};
    }
    const float thickness = hovered_ || dragging_ ? kWide : kThin;
    const float along = thumb_length();
    const float at = start() + ((length() - along) * std::clamp(offset_ / max_, 0.0F, 1.0F));
    if (axis_ == Axis::vertical) {
        return {track_.right() - inset_ - thickness, at, thickness, along};
    }
    return {at, track_.bottom() - inset_ - thickness, along, thickness};
}

bool ScrollBar::claims(float x, float y) const noexcept {
    if (!shown()) {
        return false;
    }
    if (axis_ == Axis::vertical) {
        return y >= track_.y && y < track_.bottom() && x < track_.right() &&
               x >= track_.right() - inset_ - kReach;
    }
    return x >= track_.x && x < track_.right() && y < track_.bottom() &&
           y >= track_.bottom() - inset_ - kReach;
}

bool ScrollBar::set_hovered(bool hovered) noexcept {
    hovered = hovered && shown();
    if (hovered == hovered_) {
        return false;
    }
    hovered_ = hovered;
    used_ = true;
    return true;
}

void ScrollBar::reset() noexcept {
    hovered_ = false;
    dragging_ = false;
    used_ = false;
}

bool ScrollBar::press(float x, float y, ui::Scroller& scroller, Clock::time_point now) {
    if (!covers(x, y)) {
        return false;
    }
    const float along = axis_ == Axis::vertical ? y : x;
    const ui::Rect shown_thumb = thumb();
    const float thumb_start = axis_ == Axis::vertical ? shown_thumb.y : shown_thumb.x;
    const float thumb_end = thumb_start + thumb_length();
    dragging_ = true;
    hovered_ = true;
    if (along >= thumb_start && along < thumb_end) {
        grab_ = along - thumb_start;
    } else {
        // Beside the thumb: its middle comes here, and the drag carries on from there.
        grab_ = thumb_length() / 2.0F;
        scroller.glide_to(offset_for(along - grab_), now);
    }
    return true;
}

bool ScrollBar::drag(float x, float y, ui::Scroller& scroller) {
    if (!dragging_) {
        return false;
    }
    const float along = axis_ == Axis::vertical ? y : x;
    scroller.jump_to(offset_for(along - grab_));
    offset_ = scroller.offset();
    return true;
}

bool ScrollBar::release() noexcept {
    const bool was = dragging_;
    dragging_ = false;
    used_ = used_ || was;
    return was;
}

void ScrollBar::draw(ui::Renderer& renderer, const theme::Palette& palette, float fade) const {
    if (!shown() || visibility_ <= 0.0F) {
        return;
    }
    float alpha = 0.45F;
    if (dragging_) {
        alpha = 0.8F;
    } else if (hovered_) {
        alpha = 0.65F;
    }
    const ui::Rect box = thumb();
    const float thickness = axis_ == Axis::vertical ? box.width : box.height;
    renderer.draw_box(box,
                      {.fill = palette.on_surface_variant.with_alpha(alpha * fade * visibility_),
                       .radius = ui::Corners::all(thickness / 2.0F)});
}

}  // namespace nordend::views
