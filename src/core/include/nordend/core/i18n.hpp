#pragma once

#include <filesystem>
#include <format>
#include <string>

// Translations: gettext's catalogs of the "nordend" domain, in the language of LC_MESSAGES
// (LANGUAGE before it). Only LC_MESSAGES leaves the C locale: numbers, sorting and dates stay as
// they are. Without init_translations() every text stays English.
namespace nordend::core {

// Takes LC_MESSAGES from the environment and binds the domain to the first catalogs found: the
// build tree's beside the program, then <prefix>/share/locale. Once, at start, before threads.
void init_translations();
// The same with the catalogs in folder (tests).
void init_translations(const std::filesystem::path& folder);

// Marks a text for the catalog where it is only stored (tables); tr() translates it when shown.
[[nodiscard]] constexpr const char* translatable(const char* text) { return text; }

// The text in the user's language, or text itself.
[[nodiscard]] const char* tr(const char* text);

// The text where the English word alone is ambiguous ("Open" a verb or an adjective).
[[nodiscard]] const char* trc(const char* context, const char* text);

// The form the language uses for count.
[[nodiscard]] const char* trn(const char* singular, const char* plural, unsigned long count);

namespace detail {
// A translated std::format string, formatted; the English one when the translation does not take
// these arguments (a broken catalog must not throw where the English text works).
template <class... Args>
std::string format_translated(const char* translated, std::string_view english, Args&... args) {
    if (translated != english.data()) {
        try {
            return std::vformat(translated, std::make_format_args(args...));
        } catch (const std::format_error&) {
        }
    }
    return std::vformat(english, std::make_format_args(args...));
}
}  // namespace detail

// tr() of a std::format string, then formatted.
template <class... Args>
[[nodiscard]] std::string trf(std::format_string<Args...> text, Args&&... args) {
    return detail::format_translated(tr(text.get().data()), text.get(), args...);
}

// trn() of two std::format strings, then formatted (count is usually among the arguments too).
template <class... Args>
[[nodiscard]] std::string trnf(std::format_string<Args...> singular,
                               std::format_string<Args...> plural, unsigned long count,
                               Args&&... args) {
    const char* const translated = trn(singular.get().data(), plural.get().data(), count);
    return detail::format_translated(translated, count == 1 ? singular.get() : plural.get(),
                                     args...);
}

}  // namespace nordend::core
