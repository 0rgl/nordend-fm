#include "nordend/views/confirm_dialog.hpp"

#include <algorithm>
#include <format>
#include <string_view>
#include <utility>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "draw_helpers.hpp"
#include "nordend/core/i18n.hpp"

namespace nordend::views {
namespace {

constexpr float kCardWidth = 480.0F;
constexpr float kMaxCardWidth = 640.0F;
constexpr float kMargin = 24.0F;
constexpr float kPadding = 24.0F;
constexpr float kTitleSize = 16.0F;
constexpr float kTextSize = 13.0F;
constexpr float kButtonHeight = 34.0F;
constexpr float kButtonGap = 8.0F;
constexpr float kButtonPad = 28.0F;
constexpr float kCancelWidth = 116.0F;
constexpr float kActionWidth = 116.0F;

bool contains(const ui::Rect& rect, float x, float y) {
    return x >= rect.x && x < rect.right() && y >= rect.y && y < rect.bottom();
}

}  // namespace

ConfirmDialog::ConfirmDialog(std::function<void()> redraw) : redraw_{std::move(redraw)} {}

void ConfirmDialog::open(std::string title, std::string detail, std::string action, Answer answer,
                         std::string note, Default default_button) {
    note_ = std::move(note);
    title_ = std::move(title);
    detail_ = std::move(detail);
    action_ = std::move(action);
    default_ = default_button;
    answer_ = std::move(answer);
    buttons_.fill({});
    hovered_.reset();
    redraw_();
}

void ConfirmDialog::set_title(std::string title) {
    if (title_ == title) {
        return;
    }
    title_ = std::move(title);
    redraw_();
}

void ConfirmDialog::set_detail(std::string detail) {
    if (detail_ == detail) {
        return;
    }
    detail_ = std::move(detail);
    redraw_();
}

void ConfirmDialog::close() {
    buttons_.fill({});
    if (answer_) {
        answer_ = nullptr;
        redraw_();
    }
}

void ConfirmDialog::confirm() {
    if (is_open()) {
        choose(true);
    }
}

void ConfirmDialog::choose(bool confirmed) {
    buttons_.fill({});
    Answer answer = std::exchange(answer_, nullptr);
    redraw_();
    if (answer) {
        answer(confirmed);
    }
}

bool ConfirmDialog::key(const ui::KeyEvent& event) {
    if (!is_open()) {
        return false;
    }
    if (event.modifiers.ctrl || event.modifiers.alt) {
        return true;
    }
    switch (event.keysym) {
        case XKB_KEY_Return:
        case XKB_KEY_KP_Enter:
            choose(default_ == Default::action);
            break;
        case XKB_KEY_Escape:
            choose(false);
            break;
        default:
            break;
    }
    return true;
}

void ConfirmDialog::pointer(const ui::PointerEvent& event) {
    if (!is_open()) {
        return;
    }
    using Kind = ui::PointerEvent::Kind;
    std::optional<std::size_t> over;
    if (event.kind != Kind::leave) {
        for (std::size_t i = 0; i < buttons_.size(); ++i) {
            if (contains(buttons_.at(i), event.x, event.y)) {
                over = i;
            }
        }
    }
    if (over != hovered_) {
        hovered_ = over;
        redraw_();
    }
    if (event.kind == Kind::press && event.button == ui::PointerButton::left && over) {
        choose(*over == kAction);
    }
}

void ConfirmDialog::draw(ui::Renderer& renderer, const ui::Rect& bounds,
                         const theme::Palette& palette) {
    if (!is_open()) {
        return;
    }
    renderer.fill_rect(bounds, palette.scrim.with_alpha(0.55F));
    const float wanted = std::max(kCardWidth, std::max(text_width(renderer, title_, kTitleSize),
                                                       text_width(renderer, note_, kTextSize)) +
                                                  (2.0F * kPadding));
    const float width =
        std::min({wanted, kMaxCardWidth, std::max(1.0F, bounds.width - (2.0F * kMargin))});
    const float height = kPadding + 30.0F + 22.0F + 36.0F + kButtonHeight + kPadding;
    const ui::Rect card{
        bounds.x + ((bounds.width - width) / 2.0F),
        bounds.y + ((bounds.height - height) / 2.0F),
        width,
        height,
    };
    renderer.draw_box(card, {
                                .fill = palette.surface_container_high,
                                .radius = ui::Corners::all(14.0F),
                                .border_width = 1.0F,
                                .border = palette.outline_variant,
                            });
    renderer.push_clip(card);
    const float left = card.x + kPadding;
    const float room = std::max(0.0F, width - (2.0F * kPadding));
    float y = card.y + kPadding;
    renderer.draw_text(title_, left, y, kTitleSize, palette.on_surface, room, ui::Ellipsis::middle);
    y += 30.0F;
    renderer.draw_text(detail_, left, y, kTextSize, palette.on_surface, room);
    y += 22.0F;
    renderer.draw_text(note_, left, y, kTextSize, palette.on_surface_variant, room);
    y += 36.0F;

    // TRANSLATORS: a button; the key after the spaces presses it, keep it
    const std::string cancel_label{core::tr("Cancel   Esc")};
    const std::string action_label =
        default_ == Default::action ? std::format("{}   ↵", action_) : action_;
    float cancel_w =
        std::max(kCancelWidth, text_width(renderer, cancel_label, kTextSize) + kButtonPad);
    float action_w =
        std::max(kActionWidth, text_width(renderer, action_label, kTextSize) + kButtonPad);
    const float available = std::max(0.0F, room - kButtonGap);
    if (cancel_w + action_w > available) {
        if (available <= 0.0F) {
            cancel_w = 0.0F;
            action_w = 0.0F;
        } else {
            const float scale = available / (cancel_w + action_w);
            cancel_w *= scale;
            action_w *= scale;
        }
    }
    buttons_.at(kAction) = {card.right() - kPadding - action_w, y, action_w, kButtonHeight};
    buttons_.at(kCancel) = {
        buttons_.at(kAction).x - kButtonGap - cancel_w,
        y,
        cancel_w,
        kButtonHeight,
    };
    for (std::size_t i = 0; i < kButtons; ++i) {
        const ui::Rect& button = buttons_.at(i);
        const bool action = i == kAction;
        ui::Color fill = action ? palette.error : palette.surface_container_highest;
        ui::Color text = action ? palette.on_error : palette.on_surface;
        if (hovered_ == i) {
            fill = action ? palette.error_container : palette.surface_bright;
            text = action ? palette.on_error_container : palette.on_surface;
        }
        renderer.draw_box(button, {.fill = fill, .radius = ui::Corners::all(8.0F)});
        const std::string& label = action ? action_label : cancel_label;
        const float text_x = button.x + std::min(14.0F, button.width / 4.0F);
        const float text_room = std::max(0.0F, button.right() - text_x - 6.0F);
        if (text_room > 0.0F) {
            renderer.draw_text(label, text_x,
                               button.y + ((kButtonHeight - kTextSize) / 2.0F) - 2.0F, kTextSize,
                               text, text_room);
        }
    }
    renderer.pop_clip();
}

}  // namespace nordend::views
