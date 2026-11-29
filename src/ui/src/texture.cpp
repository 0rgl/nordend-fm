#include "nordend/ui/texture.hpp"

#include <GLES3/gl3.h>
#include <atomic>

namespace nordend::ui {
namespace {

std::atomic<std::uint64_t> g_next_serial{1};

}  // namespace

Texture::Texture(std::uint32_t width, std::uint32_t height,
                 std::span<const std::uint8_t> premultiplied_rgba)
    : serial_{g_next_serial++}, width_{width}, height_{height} {
    glGenTextures(1, &id_);
    glBindTexture(GL_TEXTURE_2D, id_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(width),
                 static_cast<GLsizei>(height), 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 premultiplied_rgba.data());
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

Texture::~Texture() { glDeleteTextures(1, &id_); }

std::size_t Texture::bytes() const noexcept { return std::size_t{width_} * height_ * 4 * 4 / 3; }

}  // namespace nordend::ui
