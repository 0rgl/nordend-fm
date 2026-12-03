#pragma once

#include <memory>
#include <string>
#include <vector>

#include "nordend/fs/entry.hpp"
#include "nordend/fs/mime.hpp"

namespace nordend::fs {

// A file chooser's filter, as an application asks for it through the portal (a label and a list
// of glob patterns and MIME types): "Images", {"*.jpg", "image/*"}.
struct FileFilter {
    std::string label;
    std::vector<std::string> globs;  // "*.jpg"
    std::vector<std::string> types;  // "image/jpeg", "image/*"

    [[nodiscard]] bool operator==(const FileFilter&) const = default;
};

// Whether a file passes a filter: its name matches one of the globs (case aside, as in GTK 4: a
// "*.jpg" filter shows PHOTO.JPG), or its type, from the name as a file chooser knows it, is
// one of the types or a subtype of one ("image/*": every image type; "text/plain": source code
// too). A name that says nothing is application/octet-stream, as for GLib. Folders are not
// asked: what to do with them is the chooser's.
class FileFilterMatch {
public:
    FileFilterMatch(const FileFilter& filter, std::shared_ptr<const MimeDatabase> mime);

    [[nodiscard]] bool passes(const Entry& entry) const;

private:
    std::vector<std::string> globs_;
    std::vector<MimeId> types_;       // exact types and their subtypes
    std::vector<std::string> media_;  // "image/" for "image/*"
    std::shared_ptr<const MimeDatabase> mime_;
};

// Concrete ".ext" suffix extracted from a glob pattern such as "*.png", "*.tar.gz" or
// "*.[pP][nN][gG]"; empty for wildcards ("*", "*.*", "*.jp?") or invalid patterns.
// Adapted from noctalia-dev/luciole (MIT).
[[nodiscard]] std::string glob_extension(std::string_view pattern);

// Preferred ".ext" extension for saving under filter (glob patterns first, then MIME types through
// mime); empty for catch-all filters ("*", "*.*", "image/*", "*/*") or when none is concrete.
[[nodiscard]] std::string primary_extension(const FileFilter& filter, const MimeDatabase* mime);

// Byte length of the longest extension in filter that ends name (case aside, leaving a non-empty
// stem); 0 when none matches or filter is a catch-all.
[[nodiscard]] std::size_t matched_extension_length(const FileFilter& filter, std::string_view name,
                                                   const MimeDatabase* mime);

// Byte length of a recognised extension at the end of name (compound ".tar.*" or a known suffix in
// mime, leaving a non-empty stem); 0 when none is recognised.
[[nodiscard]] std::size_t known_extension_length(std::string_view name, const MimeDatabase* mime);

}  // namespace nordend::fs
