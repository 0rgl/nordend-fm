#include <GLES3/gl3.h>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/ui/color.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/text.hpp"

namespace ui = nordend::ui;

namespace {

constexpr std::int32_t kWidth = 240;
constexpr std::int32_t kHeight = 40;

std::unique_ptr<ui::Offscreen> offscreen(std::int32_t width = kWidth,
                                         std::int32_t height = kHeight) {
    try {
        return std::make_unique<ui::Offscreen>(width, height);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return nullptr;
    }
}

}  // namespace

TEST_CASE("renderer: a line in several colours, by the bytes each glyph comes from") {
    const std::unique_ptr<ui::Offscreen> gl = offscreen();
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    renderer.begin_frame(kWidth, kHeight, 1.0F, ui::Color::rgb(0x000000));
    // "MMMM" white, "éééé" (two bytes each: bytes 4 to 12) red.
    const std::array runs{ui::ColorRun{.start = 4, .end = 12, .color = ui::Color::rgb(0xFF0000)}};
    const float width =
        renderer.draw_text_runs("MMMMéééé", 4.0F, 4.0F, 24.0F, ui::Color::rgb(0xFFFFFF), runs, 0.0F,
                                ui::Ellipsis::end, ui::Typeface::monospace);
    renderer.end_frame();
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kWidth) * kHeight * 4);
    glReadPixels(0, 0, kWidth, kHeight, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());

    // Monospace: the colour changes halfway along the text.
    const float half = 4.0F + (width / 2.0F);
    int white_left = 0;
    int white_right = 0;
    int red_left = 0;
    int red_right = 0;
    for (std::int32_t y = 0; y < kHeight; ++y) {
        for (std::int32_t x = 0; x < kWidth; ++x) {
            const std::size_t at =
                ((static_cast<std::size_t>(y) * kWidth) + static_cast<std::size_t>(x)) * 4;
            const bool white = pixels[at] > 128 && pixels[at + 1] > 128;
            const bool red = pixels[at] > 128 && pixels[at + 1] < 64;
            const bool left = static_cast<float>(x) < half - 2.0F;
            const bool right = static_cast<float>(x) > half + 2.0F;
            white_left += white && left ? 1 : 0;
            white_right += white && right ? 1 : 0;
            red_left += red && left ? 1 : 0;
            red_right += red && right ? 1 : 0;
        }
    }
    CHECK(white_left > 50);
    CHECK(red_right > 50);
    CHECK(white_right == 0);
    CHECK(red_left == 0);
}

TEST_CASE("renderer: background alpha does not accumulate or fade foreground content") {
    for (const float scale : {1.0F, 1.25F, 1.5F, 2.0F}) {
        CAPTURE(scale);
        const auto physical = [scale](float value) {
            return static_cast<int>(std::lround(value * scale));
        };
        const auto gl = offscreen(physical(kWidth), physical(kHeight));
        if (!gl) {
            return;
        }
        ui::FontSystem fonts;
        ui::Renderer renderer{fonts};
        const std::array<std::uint8_t, 4> texel{255, 0, 0, 255};
        ui::Texture texture{1, 1, texel};
        for (const float opacity : {0.0F, 0.7F, 1.0F}) {
            CAPTURE(opacity);
            renderer.begin_frame(physical(kWidth), physical(kHeight), scale,
                                 ui::Color::rgb(0xFFFFFF), 0.0F, opacity);
            renderer.fill_background({0, 0, 80, 40}, ui::Color::rgb(0x00FF00));
            renderer.push_clip({0, 0, 40, 40});
            renderer.fill_background({0, 0, 80, 40}, ui::Color::rgb(0x0000FF));
            renderer.pop_clip();
            renderer.draw_image(texture, {80, 0, 40, 40});
            renderer.fill_rect({120, 0, 40, 40}, ui::Color::rgb(0xFF0000));
            renderer.draw_text("M", 165, 0, 32, ui::Color::rgb(0xFFFFFF));
            renderer.end_frame();
            const auto pixel = [&](float x) {
                std::array<std::uint8_t, 4> rgba{};
                glReadPixels(physical(x), physical(20), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE,
                             rgba.data());
                return rgba;
            };
            const auto blue = pixel(20);
            const auto green = pixel(60);
            const auto clear = pixel(230);
            for (const auto rgba : {blue, green, clear}) {
                CHECK(static_cast<float>(rgba[3]) ==
                      doctest::Approx(static_cast<double>(opacity) * 255).epsilon(0.005));
            }
            CHECK(blue[0] == 0);
            CHECK(blue[1] == 0);
            CHECK(blue[2] == blue[3]);
            CHECK(green[0] == 0);
            CHECK(green[1] == green[3]);
            CHECK(green[2] == 0);
            CHECK(clear[0] == clear[3]);
            CHECK(clear[1] == clear[3]);
            CHECK(clear[2] == clear[3]);
            CHECK(pixel(100) == texel);
            CHECK(pixel(140) == texel);
            std::vector<std::uint8_t> glyph(static_cast<std::size_t>(physical(40) * physical(40)) *
                                            4);
            glReadPixels(physical(160), 0, physical(40), physical(40), GL_RGBA, GL_UNSIGNED_BYTE,
                         glyph.data());
            int solid_glyph_pixels = 0;
            for (std::size_t i = 0; i < glyph.size(); i += 4) {
                if (glyph[i] == 255 && glyph[i + 3] == 255) {
                    ++solid_glyph_pixels;
                }
            }
            CHECK(solid_glyph_pixels > 20);
            CHECK(glGetError() == GL_NO_ERROR);
        }
    }
}

TEST_CASE("renderer: adjacent translucent panels meet at fractional pixel boundaries") {
    const auto gl = offscreen();
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    for (const float scale : {1.25F, 1.5F}) {
        CAPTURE(scale);
        renderer.begin_frame(kWidth, kHeight, scale, ui::Color::rgb(0xFF0000), 0.0F, 0.7F);
        renderer.fill_background({0, 0, 39, 30}, ui::Color::rgb(0x00FF00));
        renderer.fill_background({39, 0, 40, 30}, ui::Color::rgb(0x0000FF));
        renderer.end_frame();
        const int boundary = static_cast<int>(std::lround(39 * scale));
        for (int x = boundary - 2; x <= boundary + 2; ++x) {
            std::array<std::uint8_t, 4> rgba{};
            glReadPixels(x, kHeight - 10, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
            CHECK(rgba[0] == 0);  // no uncovered red seam
            CHECK(rgba[3] == doctest::Approx(0.7 * 255).epsilon(0.005));
            // Green left of the boundary, blue from it on.
            const bool left = x < boundary;
            CHECK((left ? rgba[1] : rgba[2]) == rgba[3]);
            CHECK((left ? rgba[2] : rgba[1]) == 0);
        }
    }
}

TEST_CASE("renderer: the text atlas starts small and grows once; the color one comes when needed") {
    const std::unique_ptr<ui::Offscreen> gl = offscreen();
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    constexpr std::size_t mib = std::size_t{1} << 20;
    const auto draw = [&](const char* text, float size) {
        renderer.begin_frame(kWidth, kHeight, 1.0F, ui::Color::rgb(0x000000));
        renderer.draw_text(text, 4.0F, 4.0F, size, ui::Color::rgb(0xFFFFFF));
        renderer.end_frame();
        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kWidth) * kHeight * 4);
        glReadPixels(0, 0, kWidth, kHeight, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        return pixels;
    };
    CHECK(ui::Renderer::atlas_bytes() == mib);
    const std::vector<std::uint8_t> before = draw("Atlas", 24.0F);
    CHECK(ui::Renderer::atlas_bytes() == mib);

    // Large glyphs fill 1024x1024: it starts over at 2048x2048, and draws the same.
    draw("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789", 240.0F);
    CHECK(ui::Renderer::atlas_bytes() == 4 * mib);
    CHECK(draw("Atlas", 24.0F) == before);

    // A color glyph, when a color font is installed, makes the color atlas.
    const ui::TextLayout& emoji = fonts.layout("\U0001F600", 24.0F, 1.0F);
    REQUIRE_FALSE(emoji.glyphs.empty());
    const ui::GlyphBitmap bitmap =
        fonts.rasterize(emoji.glyphs.front().font, emoji.glyphs.front().glyph, 24.0F);
    const bool color = bitmap.color && bitmap.width > 0 && bitmap.height > 0;
    draw("\U0001F600", 24.0F);
    CHECK(ui::Renderer::atlas_bytes() == (color ? 8 * mib : 4 * mib));
}

TEST_CASE("renderer: damage is what changed since the last frame, by tiles") {
    constexpr std::int32_t width = 256;
    constexpr std::int32_t height = 128;
    const std::unique_ptr<ui::Offscreen> gl = offscreen(width, height);
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    const std::array<std::uint8_t, 4> red{255, 0, 0, 255};
    const ui::Texture first{1, 1, red};
    const ui::Texture second{1, 1, red};

    struct Scene {
        std::uint32_t clear{0xFFFFFF};
        std::uint32_t box{0x000000};
        std::uint32_t clipped{0x000000};
        const ui::Texture* image{nullptr};
    };

    const auto draw = [&](const Scene& scene) {
        renderer.begin_frame(width, height, 1.0F, ui::Color::rgb(scene.clear));
        renderer.fill_rect({10, 10, 20, 20}, ui::Color::rgb(scene.box));
        renderer.push_clip({128, 64, 64, 64});
        renderer.fill_rect({0, 0, 256, 128}, ui::Color::rgb(scene.clipped));
        renderer.pop_clip();
        renderer.draw_text("Tiles", 70, 4, 13, ui::Color::rgb(0x000000));
        renderer.draw_image(*scene.image, {200, 70, 40, 40});
        renderer.end_frame();
        return std::vector<ui::PixelRect>{renderer.damage().begin(), renderer.damage().end()};
    };
    const ui::PixelRect whole{.x = 0, .y = 0, .width = width, .height = height};
    Scene scene{.image = &first};
    CHECK(draw(scene) == std::vector{whole});  // the first frame
    CHECK(draw(scene).empty());

    scene.box = 0x0000FF;  // a box in the first tile
    CHECK(draw(scene) == std::vector{ui::PixelRect{.x = 0, .y = 0, .width = 64, .height = 64}});
    CHECK(draw(scene).empty());

    scene.clipped = 0x00FF00;  // a box over everything, clipped to one tile
    CHECK(draw(scene) == std::vector{ui::PixelRect{.x = 128, .y = 64, .width = 64, .height = 64}});

    scene.image = &second;  // another texture, the same pixels: GL may reuse ids, not serials
    CHECK(draw(scene) == std::vector{ui::PixelRect{.x = 192, .y = 64, .width = 64, .height = 64}});

    scene.clear = 0xEEEEEE;  // the clear: everything
    CHECK(draw(scene) == std::vector{whole});

    // A drag icon drawn in between, of another size, leaves the window's damage alone.
    renderer.track_damage(false);
    renderer.begin_frame(32, 32, 1.0F, ui::Color::rgb(0x000000));
    renderer.end_frame();
    renderer.track_damage(true);
    CHECK(draw(scene).empty());

    // A frame that never reached the screen: the next one is whole.
    renderer.forget_damage();
    CHECK(draw(scene) == std::vector{whole});
}
