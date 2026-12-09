#include "nordend/core/i18n.hpp"

#include <atomic>
#include <clocale>
#include <filesystem>
#include <libintl.h>
#include <string>
#include <system_error>

namespace nordend::core {
namespace {

constexpr const char* kDomain = "nordend";

// A catalog for the user's language was found. Without one (English, a language Nordend has no
// catalog for) every text is its own: gettext would look for the missing catalog at each call,
// about 450 ns each, so it is not asked at all.
std::atomic<bool> active{false};

}  // namespace

void init_translations(const std::filesystem::path& folder) {
    std::setlocale(LC_MESSAGES, "");
    // What gettext found for the language before is forgotten: glibc's setlocale does that
    // itself, musl's does not tell GNU libintl.
    textdomain(textdomain(nullptr));
    bindtextdomain(kDomain, folder.c_str());
    bind_textdomain_codeset(kDomain, "UTF-8");
    // gettext answers "" with the catalog's header when it found a catalog, else with "".
    active.store(*dgettext(kDomain, "") != '\0', std::memory_order_relaxed);
}

void init_translations() {
    std::error_code error;
    const std::filesystem::path self = std::filesystem::read_symlink("/proc/self/exe", error);
    const std::filesystem::path here = error ? std::filesystem::path{} : self.parent_path();
    for (const std::filesystem::path& folder :
         {here / "locale", (here / NORDEND_LOCALE_FROM_BIN).lexically_normal()}) {
        if (!here.empty() && std::filesystem::is_directory(folder, error)) {
            init_translations(folder);
            return;
        }
    }
    init_translations(NORDEND_LOCALE_DIR);
}

// gettext answers an empty text with its catalog's header: empty stays empty.
const char* tr(const char* text) {
    return *text == '\0' || !active.load(std::memory_order_relaxed) ? text
                                                                    : dgettext(kDomain, text);
}

const char* trc(const char* context, const char* text) {
    if (*text == '\0' || !active.load(std::memory_order_relaxed)) {
        return text;
    }
    // pgettext's "context\004text", without the macro (it needs a literal).
    const std::string key = std::string{context} + '\004' + text;
    const char* const translated = dgettext(kDomain, key.c_str());
    return translated == key.c_str() ? text : translated;
}

const char* trn(const char* singular, const char* plural, unsigned long count) {
    if (*singular == '\0' || !active.load(std::memory_order_relaxed)) {
        return count == 1 ? singular : plural;
    }
    return dngettext(kDomain, singular, plural, count);
}

}  // namespace nordend::core
