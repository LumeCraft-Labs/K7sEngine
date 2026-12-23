#ifndef K7SENGINE_IMAGE_IO_HPP
#define K7SENGINE_IMAGE_IO_HPP

#include "k7sengine/k7sengine.h"

#include <cstdint>
#include <string>
#include <vector>

namespace k7e::image {

struct DecodedImage {
    int32_t pixel_format = K7SENGINE_PIXEL_FORMAT_RGB24;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> data;
};

bool IsSupportedImagePath(const std::string &path);
DecodedImage ReadImage(const std::string &path);
void WriteImage(
    const std::string &path,
    const K7sEngine_ProcessedImage &image);

}  // namespace k7e::image

#endif

