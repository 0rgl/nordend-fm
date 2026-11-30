#include "nordend/fs/batch_rename.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <map>
#include <optional>
#include <set>

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include "names.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/fs/operations.hpp"

namespace nordend::fs {
namespace {

// A name is at most 255 bytes: patterns that need more than this on one give up on it.
constexpr std::uint32_t kMatchLimit = 100'000;
constexpr std::uint32_t kDepthLimit = 10'000;
constexpr std::uint32_t kHeapLimit = 1024;  // KiB
constexpr std::int64_t kMaxCount = 1'000'000'000;
constexpr int kMaxPadding = 9;

PCRE2_SPTR bytes(std::string_view text) {
    return reinterpret_cast<PCRE2_SPTR>(text.data());  // NOLINT(*-reinterpret-cast): PCRE2's type
}

std::string message(int code) {
    std::array<PCRE2_UCHAR, 256> buffer{};
    const int length = pcre2_get_error_message(code, buffer.data(), buffer.size());
    return length < 0 ? std::string{} : std::string(buffer.begin(), buffer.begin() + length);
}

// The template with "{n}" and "{name}" filled in.
std::string numbered(std::string_view numbering, std::string_view name, std::string_view number) {
    std::string filled;
    while (!numbering.empty()) {
        if (numbering.starts_with("{n}")) {
            filled += number;
            numbering.remove_prefix(3);
        } else if (numbering.starts_with("{name}")) {
            filled += name;
            numbering.remove_prefix(6);
        } else {
            filled += numbering.front();
            numbering.remove_prefix(1);
        }
    }
    return filled;
}

}  // namespace

struct NamePattern::Compiled {
    std::unique_ptr<pcre2_code, decltype(&pcre2_code_free)> code{nullptr, &pcre2_code_free};
    std::unique_ptr<pcre2_match_context, decltype(&pcre2_match_context_free)> context{
        nullptr, &pcre2_match_context_free};
};

NamePattern NamePattern::compile(std::string_view pattern, Options options) {
    NamePattern made;
    made.regex_ = options.regex;
    if (pattern.empty()) {
        return made;
    }
    if (pattern.size() > kMaxLength) {
        made.error_ = core::trf("The pattern is too long ({} bytes at most)", kMaxLength);
        return made;
    }
    // UTF-8, names that are not valid UTF-8 searched too; \w and the like Unicode's. Plain text
    // takes no UCP (PCRE2_LITERAL refuses it); its case is folded by Unicode all the same.
    std::uint32_t flags = PCRE2_MATCH_INVALID_UTF;
    flags |= options.regex ? PCRE2_UCP : PCRE2_LITERAL;
    if (options.ignore_case) {
        flags |= PCRE2_CASELESS;
    }
    auto compiled = std::make_shared<Compiled>();
    int code = 0;
    PCRE2_SIZE offset = 0;
    compiled->code.reset(
        pcre2_compile(bytes(pattern), pattern.size(), flags, &code, &offset, nullptr));
    if (!compiled->code) {
        // Counted in characters, not bytes.
        const auto at = std::ranges::count_if(pattern.substr(0, offset), [](char c) {
            return (static_cast<unsigned char>(c) & 0xC0U) != 0x80U;
        });
        made.error_ =
            core::trf("The pattern is not valid at character {}: {}", at + 1, message(code));
        return made;
    }
    compiled->context.reset(pcre2_match_context_create(nullptr));
    if (!compiled->context) {
        made.error_ = message(PCRE2_ERROR_NOMEMORY);
        return made;
    }
    pcre2_set_match_limit(compiled->context.get(), kMatchLimit);
    pcre2_set_depth_limit(compiled->context.get(), kDepthLimit);
    pcre2_set_heap_limit(compiled->context.get(), kHeapLimit);
    made.compiled_ = std::move(compiled);
    return made;
}

NamePattern::Replaced NamePattern::replace(std::string_view text,
                                           std::string_view replacement) const {
    if (!compiled_) {
        return {.text = std::string{text}, .problem = {}};
    }
    std::uint32_t options = PCRE2_SUBSTITUTE_GLOBAL | PCRE2_SUBSTITUTE_OVERFLOW_LENGTH;
    // A group that took no part in the match ("(IMG)?") inserts nothing, as in sed and Perl.
    options |= regex_ ? PCRE2_SUBSTITUTE_UNSET_EMPTY : PCRE2_SUBSTITUTE_LITERAL;
    std::vector<PCRE2_UCHAR> out(text.size() + replacement.size() + 1);
    PCRE2_SIZE length = 0;
    int result = PCRE2_ERROR_NOMEMORY;
    for (int attempt = 0; attempt < 2 && result == PCRE2_ERROR_NOMEMORY; ++attempt) {
        out.resize(std::max<std::size_t>(out.size(), length));
        length = out.size();
        result = pcre2_substitute(compiled_->code.get(), bytes(text), text.size(), 0, options,
                                  nullptr, compiled_->context.get(), bytes(replacement),
                                  replacement.size(), out.data(), &length);
    }
    switch (result) {
        case PCRE2_ERROR_MATCHLIMIT:
        case PCRE2_ERROR_DEPTHLIMIT:
        case PCRE2_ERROR_HEAPLIMIT:
            return {.text = {}, .problem = core::tr("The pattern takes too long on this name")};
        default:
            break;
    }
    if (result < 0) {
        return {.text = {},
                .problem = core::trf("The replacement is not valid: {}", message(result))};
    }
    return {.text = std::string(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(length)),
            .problem = {}};
}

bool RenamePlan::ready() const {
    return error.empty() &&
           std::ranges::any_of(items,
                               [](const PlannedRename& item) { return item.to != item.from; }) &&
           std::ranges::all_of(items,
                               [](const PlannedRename& item) { return item.problem.empty(); });
}

RenamePlan plan_renames(std::span<const RenameItem> items, const RenameRules& rules,
                        std::span<const std::string> entries) {
    RenamePlan plan;
    const NamePattern pattern =
        NamePattern::compile(rules.find, {.regex = rules.regex, .ignore_case = rules.ignore_case});
    if (!pattern.error().empty()) {
        plan.error = pattern.error();
        return plan;
    }

    // Find and replace, keeping the name and the extension apart for the numbering.
    struct Draft {
        const RenameItem* item{nullptr};
        std::string stem;
        std::string extension;
        std::vector<std::string> sidecars;
        std::string problem;
    };

    std::vector<Draft> drafts;
    drafts.reserve(items.size());
    for (const RenameItem& item : items) {
        const auto split = [&item](std::string_view name) {
            return item.folder ? std::pair{name, std::string_view{}} : split_extension(name);
        };
        const auto [stem, extension] = split(item.name);
        Draft draft{.item = &item,
                    .stem = std::string{stem},
                    .extension = std::string{extension},
                    .sidecars = {},
                    .problem = {}};
        if (!rules.find.empty()) {
            NamePattern::Replaced replaced;
            switch (rules.part) {
                case RenameRules::Part::name:
                    replaced = pattern.replace(stem, rules.replace);
                    draft.stem = replaced.text;
                    break;
                case RenameRules::Part::extension:
                    if (!extension.empty()) {
                        replaced = pattern.replace(extension.substr(1), rules.replace);
                        draft.extension = replaced.text.empty() ? "" : "." + replaced.text;
                    }
                    break;
                case RenameRules::Part::both: {
                    replaced = pattern.replace(item.name, rules.replace);
                    const auto [new_stem, new_extension] = split(replaced.text);
                    draft.stem = new_stem;
                    draft.extension = new_extension;
                    break;
                }
            }
            draft.problem = std::move(replaced.problem);
        }
        if (!item.folder) {
            draft.sidecars = sidecars_of(entries, item.name);
        }
        drafts.push_back(std::move(draft));
    }
    // A photo that gets a new name takes its sidecars along, those selected too: they are not
    // renamed on their own.
    std::set<std::string_view> followers;
    for (const Draft& draft : drafts) {
        if (!draft.problem.empty() ||
            (rules.numbering.empty() && draft.stem + draft.extension == draft.item->name)) {
            continue;
        }
        for (const std::string& sidecar : draft.sidecars) {
            if (const auto it = std::ranges::find(items, sidecar, &RenameItem::name);
                it != items.end()) {
                followers.insert(it->name);
            }
        }
    }
    const std::int64_t step = std::clamp(rules.step, -kMaxCount, kMaxCount);
    const int padding = std::clamp(rules.padding, 0, kMaxPadding);
    std::int64_t number = std::clamp(rules.start, -kMaxCount, kMaxCount);
    for (Draft& draft : drafts) {
        const std::string& from = draft.item->name;
        if (followers.contains(from)) {
            continue;
        }
        PlannedRename planned{.from = from, .to = from, .sidecars = {}, .problem = draft.problem};
        if (!rules.numbering.empty()) {
            const std::string digits =
                padding == 0 ? std::to_string(number) : std::format("{:0{}}", number, padding);
            draft.stem = numbered(rules.numbering, draft.stem, digits);
            number += step;
        }
        if (planned.problem.empty()) {
            planned.to = draft.stem + draft.extension;
        }
        if (planned.problem.empty() && planned.to != from) {
            if (draft.stem.empty()) {
                planned.problem = core::tr("A name cannot be empty");  // not ".jpg", a hidden file
            } else if (const std::optional<std::string> why = name_problem(planned.to)) {
                planned.problem = *why;
            } else {
                for (const std::string& sidecar : draft.sidecars) {
                    planned.sidecars.emplace_back(sidecar, sidecar_name(sidecar, from, planned.to));
                }
            }
        }
        plan.items.push_back(std::move(planned));
    }
    // What is in the way, until nothing new is: a blocked item keeps its name and its sidecars
    // theirs, which may block another one.
    const std::set<std::string_view> present(entries.begin(), entries.end());
    for (bool changed = true; changed;) {
        changed = false;
        std::set<std::string_view> leaving;
        std::map<std::string_view, int> taken;
        for (const PlannedRename& planned : plan.items) {
            if (planned.problem.empty() && planned.to != planned.from) {
                leaving.insert(planned.from);
                ++taken[planned.to];
                for (const auto& [from, to] : planned.sidecars) {
                    leaving.insert(from);
                    ++taken[to];
                }
            }
        }
        const auto blocked = [&](const std::string& name) -> std::string {
            if (const std::optional<std::string> why = name_problem(name)) {
                return *why;
            }
            if (present.contains(name) && !leaving.contains(name)) {
                return core::trf("{} already exists", name);
            }
            if (taken[name] > 1) {
                return core::tr("Another item would get this name");
            }
            return {};
        };
        for (PlannedRename& planned : plan.items) {
            if (!planned.problem.empty() || planned.to == planned.from) {
                continue;
            }
            planned.problem = blocked(planned.to);
            for (const auto& [from, to] : planned.sidecars) {
                if (planned.problem.empty()) {
                    planned.problem = blocked(to);
                }
            }
            changed = changed || !planned.problem.empty();
        }
    }
    return plan;
}

}  // namespace nordend::fs
