#include "nordend/views/undo.hpp"

#include <format>
#include <sys/stat.h>

#include "nordend/core/i18n.hpp"

namespace nordend::views {

std::string describe(const FileOperation& operation) {
    const std::size_t count = operation.items.size();
    std::string what = count == 1
                           ? std::format("“{}”", operation.items.front().to.filename().string())
                           : core::trnf("{} item", "{} items", count, count);
    switch (operation.kind) {
        case FileOperation::Kind::rename:
            if (count == 1) {
                return core::trf("“{}” is “{}” again",
                                 operation.items.front().from.filename().string(),
                                 operation.items.front().to.filename().string());
            }
            return core::trnf("{} item renamed", "{} items renamed", count, count);
        case FileOperation::Kind::trash:
            if (count == 1) {
                return core::trf("“{}” moved to the trash",
                                 operation.items.front().from.filename().string());
            }
            return core::trf("{} moved to the trash", what);
        case FileOperation::Kind::restore:
            return core::trf("{} restored", what);
        case FileOperation::Kind::copy:
        case FileOperation::Kind::move:
            if (count > 0) {
                return core::trf("{} back in {}", what,
                                 operation.items.front().to.parent_path().filename().string());
            }
            break;
        case FileOperation::Kind::create:
            return core::trf("{} made", what);
        case FileOperation::Kind::erase:
            break;
        case FileOperation::Kind::permissions: {
            const bool runs =
                !operation.modes.empty() && (operation.modes.front().after & S_IXUSR) != 0;
            if (count == 1) {
                return runs ? core::trf("{} can run as a program", what)
                            : core::trf("{} can no longer run as a program", what);
            }
            return runs ? core::trf("{} can run as programs", what)
                        : core::trf("{} can no longer run as programs", what);
        }
    }
    return what;
}

}  // namespace nordend::views
