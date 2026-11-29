#include <cstddef>
#include <string>

#include <doctest/doctest.h>

#include "nordend/ui/text.hpp"

using nordend::ui::Ellipsis;
using nordend::ui::FontSystem;
using nordend::ui::TextLayout;
using nordend::ui::Typeface;

TEST_CASE("layout cache: a hit is the same layout; another size, width or style is not") {
    FontSystem fonts;
    const TextLayout* const first = &fonts.layout("a long file name.txt", 13.0F, 1.0F, 60.0F);
    CHECK(fonts.layouts_shaped() == 1);
    CHECK(&fonts.layout("a long file name.txt", 13.0F, 1.0F, 60.0F) == first);
    CHECK(fonts.layouts_shaped() == 1);

    fonts.layout("a long file name.txt", 14.0F, 1.0F, 60.0F);
    fonts.layout("a long file name.txt", 13.0F, 1.25F, 60.0F);
    fonts.layout("a long file name.txt", 13.0F, 1.0F, 61.0F);
    fonts.layout("a long file name.txt", 13.0F, 1.0F, 60.0F, Ellipsis::middle);
    fonts.layout("a long file name.txt", 13.0F, 1.0F, 60.0F, Ellipsis::end, Typeface::monospace);
    fonts.layout("a long file name.tx", 13.0F, 1.0F, 60.0F);
    CHECK(fonts.layouts_shaped() == 7);
    CHECK(fonts.layout("a long file name.txt", 13.0F, 1.0F, 60.0F).truncated);
    CHECK(fonts.layouts_shaped() == 7);
}

TEST_CASE("layout cache: what is still drawn survives a full generation, the rest goes") {
    FontSystem fonts;
    constexpr std::size_t generation = FontSystem::kLayoutsPerGeneration;
    fonts.layout("drawn every frame", 13.0F, 1.0F);
    fonts.layout("drawn once", 13.0F, 1.0F);
    for (std::size_t i = 0; i < (2 * generation) + 1; ++i) {
        fonts.layout(std::to_string(i), 13.0F, 1.0F);
        if (i % 100 == 0) {
            fonts.layout("drawn every frame", 13.0F, 1.0F);
        }
    }
    const std::size_t shaped = fonts.layouts_shaped();
    CHECK(shaped == 2 + (2 * generation) + 1);
    fonts.layout("drawn every frame", 13.0F, 1.0F);
    CHECK(fonts.layouts_shaped() == shaped);
    fonts.layout("drawn once", 13.0F, 1.0F);
    CHECK(fonts.layouts_shaped() == shaped + 1);
}
