#include <cstdint>

#include "nordend/picture/image.hpp"

namespace nordend::picture {

void premultiply(Image& image) noexcept {
    // On pointers: the hardening's index checks would cost more than the arithmetic.
    std::uint8_t* const end = image.rgba.data() + (image.rgba.size() / 4 * 4);
    for (std::uint8_t* pixel = image.rgba.data(); pixel != end; pixel += 4) {
        const unsigned alpha = pixel[3];
        if (alpha != 255) {
            for (std::uint8_t* channel = pixel; channel != pixel + 3; ++channel) {
                *channel = static_cast<std::uint8_t>(((*channel * alpha) + 127U) / 255U);
            }
        }
    }
}

}  // namespace nordend::picture
