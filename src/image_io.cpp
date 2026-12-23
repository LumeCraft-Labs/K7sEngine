#include "image_io.hpp"

#include <jpeglib.h>
#include <png.h>
#include <webp/decode.h>
#include <webp/encode.h>

#include <windows.h>

#include <algorithm>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace k7e::image {
namespace {

std::string lowerExtension(const std::string &path) {
    const size_t dot = path.find_last_of('.');
    std::string result =
        dot == std::string::npos ? "" : path.substr(dot);
    std::transform(
        result.begin(), result.end(), result.begin(),
        [](unsigned char value) {
            if (value >= 'A' && value <= 'Z') {
                return static_cast<char>(value + ('a' - 'A'));
            }
            return static_cast<char>(value);
        });
    return result;
}

std::wstring utf8ToWide(const std::string &value) {
    const int length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0);
    if (length <= 0) {
        throw std::runtime_error("图片路径不是有效 UTF-8");
    }
    std::wstring result(static_cast<size_t>(length), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
            static_cast<int>(value.size()), result.data(), length) != length) {
        throw std::runtime_error("转换图片路径失败");
    }
    return result;
}

std::vector<uint8_t> readFile(const std::string &path) {
    const std::wstring wide_path = utf8ToWide(path);
    FILE *file = _wfopen(wide_path.c_str(), L"rb");
    if (!file) {
        throw std::runtime_error("无法打开输入图片: " + path);
    }
    fseek(file, 0, SEEK_END);
    const long length = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (length <= 0) {
        fclose(file);
        throw std::runtime_error("输入图片为空: " + path);
    }
    std::vector<uint8_t> result(static_cast<size_t>(length));
    const size_t read =
        fread(result.data(), 1, result.size(), file);
    fclose(file);
    if (read != result.size()) {
        throw std::runtime_error("读取输入图片失败: " + path);
    }
    return result;
}

void writeFile(
    const std::string &path,
    const uint8_t *data,
    size_t size) {
    const std::wstring wide_path = utf8ToWide(path);
    FILE *file = _wfopen(wide_path.c_str(), L"wb");
    if (!file) {
        throw std::runtime_error("无法创建输出图片: " + path);
    }
    const size_t written = fwrite(data, 1, size, file);
    fclose(file);
    if (written != size) {
        throw std::runtime_error("写入输出图片失败: " + path);
    }
}

struct JpegErrorState {
    jpeg_error_mgr public_error;
    std::jmp_buf jump;
    char message[JMSG_LENGTH_MAX];
};

void jpegErrorExit(j_common_ptr info) {
    auto *state =
        reinterpret_cast<JpegErrorState *>(info->err);
    (*info->err->format_message)(info, state->message);
    std::longjmp(state->jump, 1);
}

DecodedImage readJpeg(const std::string &path) {
    const std::wstring wide_path = utf8ToWide(path);
    FILE *file = _wfopen(wide_path.c_str(), L"rb");
    if (!file) {
        throw std::runtime_error("无法打开 JPEG: " + path);
    }

    jpeg_decompress_struct decoder{};
    JpegErrorState error{};
    decoder.err = jpeg_std_error(&error.public_error);
    error.public_error.error_exit = jpegErrorExit;
    if (setjmp(error.jump)) {
        jpeg_destroy_decompress(&decoder);
        fclose(file);
        throw std::runtime_error(
            std::string("JPEG 解码失败: ") + error.message);
    }

    jpeg_create_decompress(&decoder);
    jpeg_stdio_src(&decoder, file);
    jpeg_read_header(&decoder, TRUE);
    decoder.out_color_space = JCS_RGB;
    jpeg_start_decompress(&decoder);

    DecodedImage image;
    image.pixel_format = K7SENGINE_PIXEL_FORMAT_RGB24;
    image.width = decoder.output_width;
    image.height = decoder.output_height;
    if (decoder.output_components != 3) {
        jpeg_destroy_decompress(&decoder);
        fclose(file);
        throw std::runtime_error("JPEG RGB 转换失败");
    }
    image.data.resize(
        static_cast<size_t>(image.width) * image.height * 3);
    const size_t row_stride =
        static_cast<size_t>(image.width) * 3;
    while (decoder.output_scanline < decoder.output_height) {
        JSAMPROW row =
            image.data.data() +
            static_cast<size_t>(decoder.output_scanline) * row_stride;
        jpeg_read_scanlines(&decoder, &row, 1);
    }
    jpeg_finish_decompress(&decoder);
    jpeg_destroy_decompress(&decoder);
    fclose(file);
    return image;
}

DecodedImage readPng(const std::string &path) {
    const std::wstring wide_path = utf8ToWide(path);
    FILE *file = _wfopen(wide_path.c_str(), L"rb");
    if (!file) {
        throw std::runtime_error("无法打开 PNG: " + path);
    }
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_stdio(&image, file)) {
        const std::string error = image.message;
        fclose(file);
        png_image_free(&image);
        throw std::runtime_error("PNG 解码失败: " + error);
    }
    const bool alpha =
        (image.format & PNG_FORMAT_FLAG_ALPHA) != 0;
    image.format = alpha ? PNG_FORMAT_RGBA : PNG_FORMAT_RGB;
    DecodedImage decoded;
    decoded.pixel_format =
        alpha
            ? K7SENGINE_PIXEL_FORMAT_RGBA32
            : K7SENGINE_PIXEL_FORMAT_RGB24;
    decoded.width = image.width;
    decoded.height = image.height;
    decoded.data.resize(PNG_IMAGE_SIZE(image));
    if (!png_image_finish_read(
            &image, nullptr, decoded.data.data(), 0, nullptr)) {
        const std::string error = image.message;
        fclose(file);
        png_image_free(&image);
        throw std::runtime_error("PNG 像素读取失败: " + error);
    }
    fclose(file);
    return decoded;
}

DecodedImage readWebp(const std::string &path) {
    const std::vector<uint8_t> encoded = readFile(path);
    WebPBitstreamFeatures features{};
    if (WebPGetFeatures(
            encoded.data(), encoded.size(), &features) !=
        VP8_STATUS_OK) {
        throw std::runtime_error("WebP 元数据读取失败");
    }
    const bool alpha = features.has_alpha != 0;
    DecodedImage image;
    image.pixel_format =
        alpha
            ? K7SENGINE_PIXEL_FORMAT_RGBA32
            : K7SENGINE_PIXEL_FORMAT_RGB24;
    image.width = static_cast<uint32_t>(features.width);
    image.height = static_cast<uint32_t>(features.height);
    const size_t bytes =
        static_cast<size_t>(image.width) *
        image.height * (alpha ? 4 : 3);
    image.data.resize(bytes);
    uint8_t *decoded =
        alpha
            ? WebPDecodeRGBAInto(
                  encoded.data(), encoded.size(), image.data.data(),
                  image.data.size(), image.width * 4)
            : WebPDecodeRGBInto(
                  encoded.data(), encoded.size(), image.data.data(),
                  image.data.size(), image.width * 3);
    if (!decoded) {
        throw std::runtime_error("WebP 解码失败");
    }
    return image;
}

void writeJpeg(
    const std::string &path,
    const K7sEngine_ProcessedImage &image) {
    if (image.pixel_format != K7SENGINE_PIXEL_FORMAT_RGB24) {
        throw std::runtime_error("JPEG 输出需要 RGB24");
    }
    const std::wstring wide_path = utf8ToWide(path);
    FILE *file = _wfopen(wide_path.c_str(), L"wb");
    if (!file) {
        throw std::runtime_error("无法创建 JPEG: " + path);
    }

    jpeg_compress_struct encoder{};
    JpegErrorState error{};
    encoder.err = jpeg_std_error(&error.public_error);
    error.public_error.error_exit = jpegErrorExit;
    if (setjmp(error.jump)) {
        jpeg_destroy_compress(&encoder);
        fclose(file);
        throw std::runtime_error(
            std::string("JPEG 编码失败: ") + error.message);
    }
    jpeg_create_compress(&encoder);
    jpeg_stdio_dest(&encoder, file);
    encoder.image_width = image.width;
    encoder.image_height = image.height;
    encoder.input_components = 3;
    encoder.in_color_space = JCS_RGB;
    jpeg_set_defaults(&encoder);
    jpeg_set_quality(&encoder, 95, TRUE);
    jpeg_start_compress(&encoder, TRUE);
    while (encoder.next_scanline < encoder.image_height) {
        JSAMPROW row =
            image.planes[0] +
            static_cast<size_t>(encoder.next_scanline) *
                image.strides[0];
        jpeg_write_scanlines(&encoder, &row, 1);
    }
    jpeg_finish_compress(&encoder);
    jpeg_destroy_compress(&encoder);
    fclose(file);
}

void writePng(
    const std::string &path,
    const K7sEngine_ProcessedImage &image) {
    if (image.pixel_format != K7SENGINE_PIXEL_FORMAT_RGB24 &&
        image.pixel_format != K7SENGINE_PIXEL_FORMAT_RGBA32) {
        throw std::runtime_error("PNG 输出需要 RGB24 或 RGBA32");
    }
    const std::wstring wide_path = utf8ToWide(path);
    FILE *file = _wfopen(wide_path.c_str(), L"wb");
    if (!file) {
        throw std::runtime_error("无法创建 PNG: " + path);
    }
    png_image output{};
    output.version = PNG_IMAGE_VERSION;
    output.width = image.width;
    output.height = image.height;
    output.format =
        image.pixel_format == K7SENGINE_PIXEL_FORMAT_RGBA32
            ? PNG_FORMAT_RGBA
            : PNG_FORMAT_RGB;
    const size_t stride =
        image.pixel_format == K7SENGINE_PIXEL_FORMAT_RGBA32
            ? image.width * 4
            : image.width * 3;
    std::vector<uint8_t> tight(
        static_cast<size_t>(stride) * image.height);
    for (uint32_t y = 0; y < image.height; ++y) {
        std::memcpy(
            tight.data() + static_cast<size_t>(y) * stride,
            image.planes[0] +
                static_cast<size_t>(y) * image.strides[0],
            stride);
    }
    if (!png_image_write_to_stdio(
            &output, file, 0, tight.data(), 0, nullptr)) {
        const std::string error = output.message;
        fclose(file);
        png_image_free(&output);
        throw std::runtime_error("PNG 编码失败: " + error);
    }
    fclose(file);
}

void writeWebp(
    const std::string &path,
    const K7sEngine_ProcessedImage &image) {
    if (image.pixel_format != K7SENGINE_PIXEL_FORMAT_RGB24 &&
        image.pixel_format != K7SENGINE_PIXEL_FORMAT_RGBA32) {
        throw std::runtime_error("WebP 输出需要 RGB24 或 RGBA32");
    }
    const size_t channels =
        image.pixel_format == K7SENGINE_PIXEL_FORMAT_RGBA32 ? 4 : 3;
    const size_t stride =
        static_cast<size_t>(image.width) * channels;
    std::vector<uint8_t> tight(
        stride * image.height);
    for (uint32_t y = 0; y < image.height; ++y) {
        std::memcpy(
            tight.data() + static_cast<size_t>(y) * stride,
            image.planes[0] +
                static_cast<size_t>(y) * image.strides[0],
            stride);
    }
    uint8_t *encoded = nullptr;
    const size_t encoded_size =
        channels == 4
            ? WebPEncodeRGBA(
                  tight.data(), image.width, image.height,
                  static_cast<int>(stride), 90.0f, &encoded)
            : WebPEncodeRGB(
                  tight.data(), image.width, image.height,
                  static_cast<int>(stride), 90.0f, &encoded);
    if (!encoded_size || !encoded) {
        throw std::runtime_error("WebP 编码失败");
    }
    try {
        writeFile(path, encoded, encoded_size);
    } catch (...) {
        WebPFree(encoded);
        throw;
    }
    WebPFree(encoded);
}

}  // namespace

bool IsSupportedImagePath(const std::string &path) {
    const std::string extension = lowerExtension(path);
    return extension == ".jpg" ||
           extension == ".jpeg" ||
           extension == ".png" ||
           extension == ".webp";
}

DecodedImage ReadImage(const std::string &path) {
    const std::string extension = lowerExtension(path);
    if (extension == ".jpg" || extension == ".jpeg") {
        return readJpeg(path);
    }
    if (extension == ".png") {
        return readPng(path);
    }
    if (extension == ".webp") {
        return readWebp(path);
    }
    throw std::runtime_error("不支持的输入图片格式");
}

void WriteImage(
    const std::string &path,
    const K7sEngine_ProcessedImage &image) {
    const std::string extension = lowerExtension(path);
    if (extension == ".jpg" || extension == ".jpeg") {
        writeJpeg(path, image);
    } else if (extension == ".png") {
        writePng(path, image);
    } else if (extension == ".webp") {
        writeWebp(path, image);
    } else {
        throw std::runtime_error("不支持的输出图片格式");
    }
}

}  // namespace k7e::image

