#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace nordend::ui {

// An RGBA image on the GPU, with mipmaps so that it stays smooth when drawn smaller. Made from
// premultiplied pixels, as the renderer blends: filtering then never bleeds the color of
// transparent pixels into the edges (picture::premultiply, on a worker). Requires the GL context to
// be current for construction and destruction, like the Renderer: create textures while drawing.
class Texture {
public:
    // premultiplied_rgba: width * height * 4 bytes, rows top to bottom.
    Texture(std::uint32_t width, std::uint32_t height,
            std::span<const std::uint8_t> premultiplied_rgba);
    ~Texture();

    Texture(const Texture&) = delete;
    Texture& operator=(const Texture&) = delete;
    Texture(Texture&&) = delete;
    Texture& operator=(Texture&&) = delete;

    [[nodiscard]] std::uint32_t width() const noexcept { return width_; }

    [[nodiscard]] std::uint32_t height() const noexcept { return height_; }

    [[nodiscard]] unsigned id() const noexcept { return id_; }

    // Unique in the process, unlike id(), which GL hands out again once a texture is gone.
    [[nodiscard]] std::uint64_t serial() const noexcept { return serial_; }

    // GPU memory, mipmaps included (about 4/3 of the image).
    [[nodiscard]] std::size_t bytes() const noexcept;

private:
    unsigned id_{0};
    std::uint64_t serial_;
    std::uint32_t width_;
    std::uint32_t height_;
};

}  // namespace nordend::ui
