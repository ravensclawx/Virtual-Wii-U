// WritePng: libpng's simplified writer.
#include "app/png.h"
#include <png.h>
#include <string>

namespace app {

bool WritePng(const std::string& path, const uint8_t* rgba, uint32_t width, uint32_t height) {
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    image.width = width;
    image.height = height;
    image.format = PNG_FORMAT_RGB;   // the fourth byte is ignored, as png.mm's kCGImageAlphaNoneSkipLast does
    // libpng's row stride counts components of the format, so the unused fourth byte is dropped here first.
    std::string rgb(size_t(width) * height * 3, '\0');
    for (size_t i = 0, n = size_t(width) * height; i < n; i++) {
        rgb[3 * i] = char(rgba[4 * i]); rgb[3 * i + 1] = char(rgba[4 * i + 1]); rgb[3 * i + 2] = char(rgba[4 * i + 2]);
    }
    const bool ok = png_image_write_to_file(&image, path.c_str(), 0, rgb.data(), 0, nullptr) != 0;
    png_image_free(&image);
    return ok;
}

}
