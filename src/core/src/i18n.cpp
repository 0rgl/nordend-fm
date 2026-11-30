#include "nordend/core/i18n.hpp"

#include <clocale>
#include <filesystem>
#include <libintl.h>
#include <string>
#include <system_error>

namespace nordend::core {
namespace {

constexpr const char* kDomain = "nordend";

}  // namespace

void init_translations(const std::filesystem::path& folder) {
    std::setlocale(LC_MESSAGES, "");
    bindtextdomain(kDomain, folder.c_str());
    bind_textdomain_codeset(kDomain, "UTF-8");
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
const char* tr(const char* text) { return *text == '\0' ? text : dgettext(kDomain, text); }

const char* trc(const char* context, const char* text) {
    if (*text == '\0') {
        return text;
    }
    // pgettext's "context\004text", without the macro (it needs a literal).
    const std::string key = std::string{context} + '\004' + text;
    const char* const translated = dgettext(kDomain, key.c_str());
    return translated == key.c_str() ? text : translated;
}

const char* trn(const char* singular, const char* plural, unsigned long count) {
    if (*singular == '\0') {
        return count == 1 ? singular : plural;
    }
    return dngettext(kDomain, singular, plural, count);
}

}  // namespace nordend::core
