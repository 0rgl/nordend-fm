#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "nordend/fs/directory_model.hpp"

namespace nordend::views {

// What is typed in a folder to go to an entry by the start of its name (issue #60). A pause
// since the last key starts a new text; so does another folder.
class TypeAhead {
public:
    using Clock = std::chrono::steady_clock;

    static constexpr std::chrono::milliseconds kPause{1000};

    // Adds text typed in folder at now; false when it is no character (empty, a control).
    bool type(const std::filesystem::path& folder, std::string_view text, Clock::time_point now);

    // Takes the last character off; false when nothing is being typed in folder. A key held
    // down (repeat) that began taking characters off goes on being taken once the text is
    // empty, so it does not run on into the parent folders.
    bool erase(const std::filesystem::path& folder, Clock::time_point now, bool repeat = false);

    void clear() noexcept {
        text_.clear();
        erasing_ = false;
    }

    // Something is being typed in folder: the pause has not run out.
    [[nodiscard]] bool active(const std::filesystem::path& folder, Clock::time_point now) const;

    [[nodiscard]] const std::string& text() const noexcept { return text_; }

private:
    std::filesystem::path folder_;
    std::string text_;
    Clock::time_point last_;
    bool erasing_{false};  // the last key took a character off
};

// The first of entries whose name starts with typed, case aside; nullopt when none does or
// nothing is typed.
[[nodiscard]] std::optional<std::size_t> first_starting(std::span<const fs::Entry> entries,
                                                        std::string_view typed);

}  // namespace nordend::views
