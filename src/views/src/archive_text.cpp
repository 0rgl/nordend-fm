#include "archive_text.hpp"

#include "nordend/core/i18n.hpp"
#include "nordend/views/format.hpp"

namespace nordend::views {
namespace {

// "1 file", "3 files"; empty for none.
std::string files_of(std::uint64_t count) {
    return count == 0 ? std::string{} : core::trnf("{} file", "{} files", count, count);
}

}  // namespace

ArchiveRows archive_rows(const preview::Archive& archive) {
    const fs::ArchiveTotals& totals = archive.totals;
    ArchiveRows rows;
    const auto add = [&](const std::string& text) {
        if (!text.empty()) {
            rows.contains += (rows.contains.empty() ? "" : ", ") + text;
        }
    };
    add(files_of(totals.files));
    add(totals.folders == 0
            ? std::string{}
            : core::trnf("{} folder", "{} folders", totals.folders, totals.folders));
    add(totals.links == 0 ? std::string{}
                          : core::trnf("{} link", "{} links", totals.links, totals.links));
    add(totals.others == 0 ? std::string{}
                           : core::trnf("{} other", "{} others", totals.others, totals.others));
    if (rows.contains.empty() && archive.failure == archive::Failure::none) {
        rows.contains = core::tr("Nothing");
    }
    if (totals.files > 0) {
        rows.unpacked = format_size(totals.bytes);
    }
    rows.encrypted = files_of(totals.encrypted);
    rows.unsupported = files_of(totals.unsupported);
    return rows;
}

std::string archive_problem(const preview::Archive& archive) {
    if (archive.failure != archive::Failure::none) {
        const bool partly = archive.top_count > 0 || archive.totals.files > 0;
        const char* const detail = core::tr(archive.detail.c_str());
        return partly ? core::trf("damaged: {}", detail) : std::string{detail};
    }
    if (archive.left_out > 0) {
        return core::trnf("{} entry with unsafe names left out",
                          "{} entries with unsafe names left out", archive.left_out,
                          archive.left_out);
    }
    return {};
}

}  // namespace nordend::views
