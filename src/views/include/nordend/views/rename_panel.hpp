#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/batch_rename.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/ui/text_field.hpp"

namespace nordend::views {

// Batch renaming (#20): a card over the window for the entries selected in one folder. Find and
// replace (plain text or a regular expression, case matched or not, in the name, the extension or
// both), then numbering through a template ("{n}" the number, "{name}" the name so far) with a
// start, a step and zero padding. The list below shows each old name and its new one, as the
// fields are typed, with what is in the way; Rename works only when something changes and
// nothing is in the way. The plan is made on a worker, the last one asked for shown.
//
// While open it takes every key and click. Tab and Shift+Tab go from field to field, Enter
// renames, Escape closes; Alt+R regular expression, Alt+C match case, Alt+N, Alt+E, Alt+B the
// name, the extension or both; Page Up and Page Down scroll the list, as the wheel does.
//
// Loop thread only.
class RenamePanel {
public:
    using Rename = std::function<void(std::vector<fs::NameChange> changes)>;

    RenamePanel(core::WorkerPool& pool, std::function<void()> redraw);
    ~RenamePanel();

    RenamePanel(const RenamePanel&) = delete;
    RenamePanel& operator=(const RenamePanel&) = delete;
    RenamePanel(RenamePanel&&) = delete;
    RenamePanel& operator=(RenamePanel&&) = delete;

    // items: the selected entries in the view's order; entries: every name in their folder.
    // rename gets the changes when Rename is chosen, after the panel has closed.
    void open(std::vector<fs::RenameItem> items, std::vector<std::string> entries, Rename rename);
    void close();

    [[nodiscard]] bool is_open() const noexcept { return rename_ != nullptr; }

    // Every key while open: true.
    bool key(const ui::KeyEvent& event);

    void pointer(const ui::PointerEvent& event);

    void draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette);

    [[nodiscard]] bool clickable_at(float x, float y) const;
    [[nodiscard]] bool editable_at(float x, float y) const;

    // The field with the keyboard, for Ctrl+C, Ctrl+X and Ctrl+V.
    [[nodiscard]] const ui::TextField& field() const { return at(focus_); }

    std::string cut();
    void paste(std::string_view text);
    void end_field_drag();

    // What the fields say now, and the last plan made for it (tests).
    [[nodiscard]] fs::RenameRules rules() const;

    [[nodiscard]] const fs::RenamePlan& plan() const noexcept { return plan_; }

    [[nodiscard]] bool planning() const noexcept { return planned_ != asked_; }

    // Something changes, nothing is in the way, and the plan is the fields'.
    [[nodiscard]] bool ready() const { return !planning() && plan_.ready(); }

    enum class Field : std::uint8_t { find, replace, numbering, start, step, digits };
    static constexpr std::size_t kFields = 6;

    void focus(Field field);

private:
    enum class Button : std::uint8_t {
        regex,
        match_case,
        name,
        extension,
        both,
        before,
        after,
        only,
        cancel,
        rename,
    };

    [[nodiscard]] ui::TextField& at(Field field) {
        return fields_.at(static_cast<std::size_t>(field));
    }

    [[nodiscard]] const ui::TextField& at(Field field) const {
        return fields_.at(static_cast<std::size_t>(field));
    }

    // The fields changed: a new plan is asked for.
    void replan();
    void toggle(Button button);
    void apply();
    [[nodiscard]] std::optional<Button> button_at(float x, float y) const;
    [[nodiscard]] std::size_t list_rows() const;
    void scroll(std::ptrdiff_t rows);

    core::WorkerPool& pool_;
    std::function<void()> redraw_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    Rename rename_;
    std::shared_ptr<const std::vector<fs::RenameItem>> items_;
    std::shared_ptr<const std::vector<std::string>> entries_;
    std::array<ui::TextField, kFields> fields_;
    Field focus_{Field::find};
    bool regex_{false};
    bool match_case_{true};
    fs::RenameRules::Part part_{fs::RenameRules::Part::name};
    fs::RenamePlan plan_;
    std::uint64_t asked_{0};    // plans asked for
    std::uint64_t planned_{0};  // the one plan_ is
    std::size_t first_row_{0};  // of the list, scrolled
    float scroll_rest_{0.0F};   // rows a touchpad or a fine wheel has not made whole yet
    core::CancelToken planning_;
    bool rename_when_planned_{false};  // Enter came before the plan for what was typed
    // As last drawn.
    std::vector<std::pair<Button, ui::Rect>> buttons_;
    ui::Rect card_{};
    ui::Rect list_{};
    std::optional<Button> hovered_;
};

}  // namespace nordend::views
