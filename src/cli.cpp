#include "k7sengine/k7sengine.h"
#include "image_io.hpp"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

struct CliOptions {
    std::string model;
    std::string runtime;
    int32_t backend = K7SENGINE_BACKEND_DML;
    int32_t device = 0;
    int32_t threads = 1;
    int32_t input_format = K7SENGINE_PIXEL_FORMAT_RGB24;
    int32_t output_format = 0;
    int32_t quality = K7SENGINE_QUALITY_AUTO;
    int32_t color_range = K7SENGINE_COLOR_RANGE_FULL;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct InputImage {
    int32_t format = K7SENGINE_PIXEL_FORMAT_RGB24;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> data;
};

struct FormatInfo {
    bool packed = false;
    bool yuv = false;
    bool alpha = false;
    int planes = 0;
    int bits = 0;
    int component_bytes = 0;
    int chroma_shift_x = 0;
    int chroma_shift_y = 0;
    int packed_bytes = 0;
};

FormatInfo getFormatInfo(int32_t format) {
    switch (format) {
    case K7SENGINE_PIXEL_FORMAT_RGB24:
        return {true, false, false, 1, 8, 1, 0, 0, 3};
    case K7SENGINE_PIXEL_FORMAT_RGBA32:
        return {true, false, true, 1, 8, 1, 0, 0, 4};
    case K7SENGINE_PIXEL_FORMAT_RGBA64:
        return {true, false, true, 1, 16, 2, 0, 0, 8};
    case K7SENGINE_PIXEL_FORMAT_RGB48:
        return {true, false, false, 1, 16, 2, 0, 0, 6};
    case K7SENGINE_PIXEL_FORMAT_GBRP8:
        return {false, false, false, 3, 8, 1, 0, 0, 0};
    case K7SENGINE_PIXEL_FORMAT_GBRP10:
        return {false, false, false, 3, 10, 2, 0, 0, 0};
    case K7SENGINE_PIXEL_FORMAT_GBRP16:
        return {false, false, false, 3, 16, 2, 0, 0, 0};
    case K7SENGINE_PIXEL_FORMAT_YUVA32:
        return {true, true, true, 1, 8, 1, 0, 0, 4};
    case K7SENGINE_PIXEL_FORMAT_YUVA444P8:
        return {false, true, true, 4, 8, 1, 0, 0, 0};
    case K7SENGINE_PIXEL_FORMAT_YUV444P16:
        return {false, true, false, 3, 16, 2, 0, 0, 0};
    case K7SENGINE_PIXEL_FORMAT_YUVA444P16:
        return {false, true, true, 4, 16, 2, 0, 0, 0};
    case K7SENGINE_PIXEL_FORMAT_YUV420P8:
        return {false, true, false, 3, 8, 1, 1, 1, 0};
    case K7SENGINE_PIXEL_FORMAT_YUV420P10:
        return {false, true, false, 3, 10, 2, 1, 1, 0};
    case K7SENGINE_PIXEL_FORMAT_YUV420P16:
        return {false, true, false, 3, 16, 2, 1, 1, 0};
    case K7SENGINE_PIXEL_FORMAT_YUV422P8:
        return {false, true, false, 3, 8, 1, 1, 0, 0};
    case K7SENGINE_PIXEL_FORMAT_YUV422P10:
        return {false, true, false, 3, 10, 2, 1, 0, 0};
    case K7SENGINE_PIXEL_FORMAT_YUV422P16:
        return {false, true, false, 3, 16, 2, 1, 0, 0};
    case K7SENGINE_PIXEL_FORMAT_YUV444P8:
        return {false, true, false, 3, 8, 1, 0, 0, 0};
    case K7SENGINE_PIXEL_FORMAT_YUV444P10:
        return {false, true, false, 3, 10, 2, 0, 0, 0};
    default:
        throw std::runtime_error("unsupported pixel format");
    }
}

void usage() {
    std::cout
        << "K7sEngine " << K7sEngine_GetVersion() << "\n\n"
        << "用法：\n"
        << "  k7se version\n"
        << "  k7se inspect --model MODEL.onnx [选项]\n"
        << "  k7se prepare --model MODEL.onnx --width W --height H [选项]\n"
        << "  k7se upscale INPUT OUTPUT --model MODEL.onnx [选项]\n\n"
        << "选项：\n"
        << "  --backend dml|cuda|trt\n"
        << "  --device 编号\n"
        << "  --threads 线程数\n"
        << "  --runtime 路径\n"
        << "  --input-format FORMAT\n"
        << "  --output-format FORMAT\n"
        << "  --quality auto|standard|high|efficient\n"
        << "  --color-range full|limited\n"
        << "  --width 像素宽度（动态 raw ONNX 输入必填）\n"
        << "  --height 像素高度（动态 raw ONNX 输入必填）\n"
        << "FORMAT: rgb24,rgb48,gbrp8/10/16,rgba32,rgba64,yuv420p8/10/16,"
           "yuv422p8/10/16,yuv444p8/10/16,yuva444p8/16,yuva32\n"
        << "图片输入/输出支持：jpg, jpeg, png, webp\n";
}

int32_t parseInteger(const char *value, const char *name) {
    char *end = nullptr;
    errno = 0;
    const long result = std::strtol(value, &end, 10);
    if (errno || !end || *end || result < INT32_MIN || result > INT32_MAX) {
        throw std::runtime_error(std::string("invalid value for ") + name);
    }
    return static_cast<int32_t>(result);
}

int32_t parseBackend(const std::string &value) {
    if (value == "dml") {
        return K7SENGINE_BACKEND_DML;
    }
    if (value == "cuda") {
        return K7SENGINE_BACKEND_CUDA;
    }
    if (value == "trt") {
        return K7SENGINE_BACKEND_TENSORRT;
    }
    throw std::runtime_error("backend must be dml, cuda, or trt");
}

const char *backendName(int32_t backend) {
    switch (backend) {
    case K7SENGINE_BACKEND_DML:
        return "dml";
    case K7SENGINE_BACKEND_CUDA:
        return "cuda";
    case K7SENGINE_BACKEND_TENSORRT:
        return "trt";
    default:
        return "unknown";
    }
}

int32_t parsePixelFormat(const std::string &value) {
    if (value == "rgb24") {
        return K7SENGINE_PIXEL_FORMAT_RGB24;
    }
    if (value == "rgba" || value == "rgba32") {
        return K7SENGINE_PIXEL_FORMAT_RGBA32;
    }
    if (value == "yuva" || value == "yuva32") {
        return K7SENGINE_PIXEL_FORMAT_YUVA32;
    }
    if (value == "yuva444p" || value == "yuva444p8") {
        return K7SENGINE_PIXEL_FORMAT_YUVA444P8;
    }
    if (value == "rgba64") {
        return K7SENGINE_PIXEL_FORMAT_RGBA64;
    }
    if (value == "rgb48") {
        return K7SENGINE_PIXEL_FORMAT_RGB48;
    }
    if (value == "gbrp" || value == "gbrp8") {
        return K7SENGINE_PIXEL_FORMAT_GBRP8;
    }
    if (value == "gbrp10") {
        return K7SENGINE_PIXEL_FORMAT_GBRP10;
    }
    if (value == "gbrp16") {
        return K7SENGINE_PIXEL_FORMAT_GBRP16;
    }
    if (value == "yuv444p16") {
        return K7SENGINE_PIXEL_FORMAT_YUV444P16;
    }
    if (value == "yuva444p16") {
        return K7SENGINE_PIXEL_FORMAT_YUVA444P16;
    }
    if (value == "yuv420p8") {
        return K7SENGINE_PIXEL_FORMAT_YUV420P8;
    }
    if (value == "yuv420p10") {
        return K7SENGINE_PIXEL_FORMAT_YUV420P10;
    }
    if (value == "yuv420p16") {
        return K7SENGINE_PIXEL_FORMAT_YUV420P16;
    }
    if (value == "yuv422p8") {
        return K7SENGINE_PIXEL_FORMAT_YUV422P8;
    }
    if (value == "yuv422p10") {
        return K7SENGINE_PIXEL_FORMAT_YUV422P10;
    }
    if (value == "yuv422p16") {
        return K7SENGINE_PIXEL_FORMAT_YUV422P16;
    }
    if (value == "yuv444p8") {
        return K7SENGINE_PIXEL_FORMAT_YUV444P8;
    }
    if (value == "yuv444p10") {
        return K7SENGINE_PIXEL_FORMAT_YUV444P10;
    }
    throw std::runtime_error(
        "不支持的输入或输出像素格式");
}

int32_t parseQuality(const std::string &value) {
    if (value == "auto") {
        return K7SENGINE_QUALITY_AUTO;
    }
    if (value == "standard") {
        return K7SENGINE_QUALITY_STANDARD;
    }
    if (value == "high") {
        return K7SENGINE_QUALITY_HIGH;
    }
    if (value == "efficient") {
        return K7SENGINE_QUALITY_EFFICIENT;
    }
    throw std::runtime_error(
        "quality 必须是 auto、standard、high 或 efficient");
}

int32_t parseColorRange(const std::string &value) {
    if (value == "full") {
        return K7SENGINE_COLOR_RANGE_FULL;
    }
    if (value == "limited") {
        return K7SENGINE_COLOR_RANGE_LIMITED;
    }
    throw std::runtime_error("color-range 必须是 full 或 limited");
}

CliOptions parseOptions(
    int argc, char **argv, int start,
    int32_t default_backend = K7SENGINE_BACKEND_DML) {
    CliOptions result;
    result.backend = default_backend;
    for (int index = start; index < argc; ++index) {
        const std::string option = argv[index];
        if (option == "--model" && index + 1 < argc) {
            result.model = argv[++index];
        } else if (option == "--runtime" && index + 1 < argc) {
            result.runtime = argv[++index];
        } else if (option == "--backend" && index + 1 < argc) {
            result.backend = parseBackend(argv[++index]);
        } else if (option == "--device" && index + 1 < argc) {
            result.device = parseInteger(argv[++index], "device");
        } else if (option == "--threads" && index + 1 < argc) {
            result.threads = parseInteger(argv[++index], "threads");
        } else if (option == "--input-format" && index + 1 < argc) {
            result.input_format = parsePixelFormat(argv[++index]);
        } else if (option == "--output-format" && index + 1 < argc) {
            result.output_format = parsePixelFormat(argv[++index]);
        } else if (option == "--quality" && index + 1 < argc) {
            result.quality = parseQuality(argv[++index]);
        } else if (option == "--color-range" && index + 1 < argc) {
            result.color_range = parseColorRange(argv[++index]);
        } else if (option == "--width" && index + 1 < argc) {
            const int32_t value = parseInteger(argv[++index], "width");
            if (value < 1) {
                throw std::runtime_error("width must be positive");
            }
            result.width = static_cast<uint32_t>(value);
        } else if (option == "--height" && index + 1 < argc) {
            const int32_t value = parseInteger(argv[++index], "height");
            if (value < 1) {
                throw std::runtime_error("height must be positive");
            }
            result.height = static_cast<uint32_t>(value);
        } else {
            throw std::runtime_error("unknown or incomplete option: " + option);
        }
    }
    if (result.model.empty()) {
        throw std::runtime_error("--model is required");
    }
    if (result.device < 0) {
        throw std::runtime_error("device must not be negative");
    }
    if (result.threads < 1) {
        throw std::runtime_error("threads must be positive");
    }
    return result;
}

std::vector<char> readFile(const std::string &path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        throw std::runtime_error("cannot open input file: " + path);
    }
    file.seekg(0, std::ios::end);
    const std::streamoff length = file.tellg();
    if (length <= 0 || length > 1'000'000'000) {
        throw std::runtime_error("invalid input file size: " + path);
    }
    file.seekg(0);
    std::vector<char> data(static_cast<size_t>(length));
    file.read(data.data(), length);
    if (!file) {
        throw std::runtime_error("failed to read input file: " + path);
    }
    return data;
}

std::string readToken(
    const std::vector<char> &data,
    size_t &position) {
    while (position < data.size()) {
        const unsigned char value =
            static_cast<unsigned char>(data[position]);
        if (value == '#') {
            while (position < data.size() && data[position] != '\n') {
                ++position;
            }
        } else if (value <= 32 || value == 127) {
            ++position;
        } else {
            break;
        }
    }

    const size_t begin = position;
    while (position < data.size()) {
        const unsigned char value =
            static_cast<unsigned char>(data[position]);
        if (value <= 32 || value == 127 || value == '#') {
            break;
        }
        ++position;
    }
    if (begin == position) {
        throw std::runtime_error("truncated PPM header");
    }
    return std::string(data.data() + begin, position - begin);
}

uint32_t parsePositiveDimension(const std::string &value) {
    const unsigned long result = std::stoul(value);
    if (!result || result > UINT32_MAX) {
        throw std::runtime_error("invalid PPM dimension");
    }
    return static_cast<uint32_t>(result);
}

InputImage readPpm(const std::string &path) {
    const std::vector<char> data = readFile(path);
    size_t position = 0;
    if (readToken(data, position) != "P6") {
        throw std::runtime_error("only binary P6 PPM images are supported");
    }
    InputImage image;
    image.format = K7SENGINE_PIXEL_FORMAT_RGB24;
    image.width = parsePositiveDimension(readToken(data, position));
    image.height = parsePositiveDimension(readToken(data, position));
    if (readToken(data, position) != "255") {
        throw std::runtime_error("PPM samples must have max value 255");
    }
    if (position >= data.size()) {
        throw std::runtime_error("PPM raster is missing");
    }
    if (data[position] == '\r' && position + 1 < data.size() &&
        data[position + 1] == '\n') {
        position += 2;
    } else if (static_cast<unsigned char>(data[position]) <= 32) {
        ++position;
    } else {
        throw std::runtime_error("invalid PPM raster separator");
    }

    const size_t available = data.size() - position;
    if (image.width > available / 3 / image.height) {
        throw std::runtime_error("PPM raster is truncated");
    }
    const size_t pixel_bytes =
        static_cast<size_t>(image.width) * image.height * 3;
    image.data.assign(
        reinterpret_cast<const uint8_t *>(data.data() + position),
        reinterpret_cast<const uint8_t *>(data.data() + position + pixel_bytes));
    return image;
}

InputImage readRawImage(
    const std::string &path,
    int32_t format,
    uint32_t width,
    uint32_t height) {
    if (!width || !height) {
        throw std::runtime_error(
            "原始输入尺寸无法从模型推断；"
            "请为动态 ONNX 输入指定 --width 和 --height");
    }
    const std::vector<char> data = readFile(path);
    if (width > std::numeric_limits<size_t>::max() / height) {
        throw std::runtime_error("RGBA/YUVA 原始输入尺寸过大");
    }
    const size_t pixel_count = static_cast<size_t>(width) * height;
    size_t expected = 0;
    const FormatInfo info = getFormatInfo(format);
    if (info.packed) {
        expected = pixel_count * info.packed_bytes;
    } else {
        for (int plane = 0; plane < info.planes; ++plane) {
            const int shift_x =
                plane == 0 ? 0 : info.chroma_shift_x;
            const int shift_y =
                plane == 0 ? 0 : info.chroma_shift_y;
            const size_t plane_width =
                (width + (1u << shift_x) - 1) >> shift_x;
            const size_t plane_height =
                (height + (1u << shift_y) - 1) >> shift_y;
            expected +=
                plane_width * plane_height * info.component_bytes;
        }
    }
    if (data.size() != expected) {
        throw std::runtime_error(
            "原始输入大小与像素格式、宽高不匹配");
    }
    InputImage image;
    image.format = format;
    image.width = width;
    image.height = height;
    image.data.assign(
        reinterpret_cast<const uint8_t *>(data.data()),
        reinterpret_cast<const uint8_t *>(data.data() + data.size()));
    return image;
}

InputImage readInputImage(
    const std::string &path,
    const CliOptions &options,
    int64_t static_width,
    int64_t static_height) {
    if (k7e::image::IsSupportedImagePath(path)) {
        const k7e::image::DecodedImage decoded =
            k7e::image::ReadImage(path);
        return InputImage{
            decoded.pixel_format,
            decoded.width,
            decoded.height,
            decoded.data,
        };
    }
    if (options.input_format == K7SENGINE_PIXEL_FORMAT_RGB24) {
        return readPpm(path);
    }
    const uint32_t width =
        options.width
            ? options.width
            : (static_width > 0 &&
                       static_width <= UINT32_MAX
                   ? static_cast<uint32_t>(static_width)
                   : 0);
    const uint32_t height =
        options.height
            ? options.height
            : (static_height > 0 &&
                       static_height <= UINT32_MAX
                   ? static_cast<uint32_t>(static_height)
                   : 0);
    return readRawImage(
        path, options.input_format, width, height);
}

void writePpm(
    const std::string &path,
    const K7sEngine_ProcessedImage &image) {
    if (image.pixel_format != K7SENGINE_PIXEL_FORMAT_RGB24) {
        throw std::runtime_error("PPM 输出仅支持 rgb24");
    }
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) {
        throw std::runtime_error("cannot open output file: " + path);
    }
    file << "P6\n" << image.width << ' ' << image.height << "\n255\n";
    for (uint32_t y = 0; y < image.height; ++y) {
        file.write(
            reinterpret_cast<const char *>(
                image.planes[0] +
                static_cast<size_t>(y) * image.strides[0]),
            static_cast<std::streamsize>(image.width * 3));
    }
    if (!file) {
        throw std::runtime_error("failed to write output file: " + path);
    }
}

void writeRawImage(
    const std::string &path,
    const K7sEngine_ProcessedImage &image) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) {
        throw std::runtime_error("cannot open output file: " + path);
    }
    const FormatInfo info = getFormatInfo(image.pixel_format);
    for (int plane = 0; plane < info.planes; ++plane) {
        const int shift_x =
            info.packed || plane == 0 ? 0 : info.chroma_shift_x;
        const int shift_y =
            info.packed || plane == 0 ? 0 : info.chroma_shift_y;
        const uint32_t plane_width =
            (image.width + (1u << shift_x) - 1) >> shift_x;
        const uint32_t plane_height =
            (image.height + (1u << shift_y) - 1) >> shift_y;
        const size_t row_size =
            static_cast<size_t>(plane_width) *
            (info.packed
                 ? info.packed_bytes
                 : info.component_bytes);
        for (uint32_t y = 0; y < plane_height; ++y) {
            file.write(
                reinterpret_cast<const char *>(
                    image.planes[plane] +
                    static_cast<size_t>(y) * image.strides[plane]),
                static_cast<std::streamsize>(row_size));
        }
    }
    if (!file) {
        throw std::runtime_error("failed to write output file: " + path);
    }
}

std::mutex cli_progress_mutex;

void printTensorRtProgress(
    void *, const char *message) {
    if (!message || !message[0]) {
        return;
    }
    std::lock_guard lock(cli_progress_mutex);
    std::cerr << "[TRT] " << message << '\n';
}

K7sEngine_Session *createSession(
    const CliOptions &options,
    uint32_t input_width = 0,
    uint32_t input_height = 0,
    bool show_progress = false) {
    const K7sEngine_CreateOptions create_options{
        sizeof(K7sEngine_CreateOptions),
        options.model.c_str(),
        options.runtime.empty() ? nullptr : options.runtime.c_str(),
        options.backend,
        options.device,
        options.threads,
        input_width,
        input_height,
    };
    K7sEngine_Session *session = nullptr;
    const int status = show_progress
        ? K7sEngine_CreateWithProgress(
              &create_options, &session,
              printTensorRtProgress, nullptr)
        : K7sEngine_Create(&create_options, &session);
    if (status != K7SENGINE_OK) {
        throw std::runtime_error(
            std::string("session creation failed: ") +
            K7sEngine_GetLastError());
    }
    return session;
}

int prepare(const CliOptions &options) {
    if (options.backend != K7SENGINE_BACKEND_TENSORRT) {
        throw std::runtime_error(
            "prepare currently supports --backend trt only");
    }
    if ((options.width == 0) != (options.height == 0)) {
        throw std::runtime_error(
            "prepare requires both --width and --height, or neither");
    }

    uint32_t width = options.width;
    uint32_t height = options.height;
    if (!width && !height) {
        K7sEngine_Session *metadata_session =
            createSession(options);
        K7sEngine_ModelInfo info{};
        info.struct_size = sizeof(K7sEngine_ModelInfo);
        if (K7sEngine_GetModelInfo(
                metadata_session, &info) != K7SENGINE_OK) {
            K7sEngine_Destroy(metadata_session);
            throw std::runtime_error(
                std::string("model metadata failed: ") +
                K7sEngine_GetLastError());
        }
        K7sEngine_Destroy(metadata_session);
        if (info.static_input_width <= 0 ||
            info.static_input_height <= 0 ||
            info.static_input_width > UINT32_MAX ||
            info.static_input_height > UINT32_MAX) {
            throw std::runtime_error(
                "dynamic model requires --width and --height for prepare");
        }
        width = static_cast<uint32_t>(info.static_input_width);
        height = static_cast<uint32_t>(info.static_input_height);
    }

    std::cout
        << "Preparing TensorRT engine: model=" << options.model
        << " input=" << width << 'x' << height
        << " device=" << options.device << '\n'
        << std::flush;
    const auto started = std::chrono::steady_clock::now();
    K7sEngine_Session *session =
        createSession(options, width, height, true);
    K7sEngine_Destroy(session);
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started);
    std::cout
        << "TensorRT engine ready; elapsed="
        << (elapsed.count() / 1000.0) << "s\n";
    return 0;
}

int inspect(const CliOptions &options) {
    K7sEngine_Session *session = createSession(options);
    K7sEngine_ModelInfo info{};
    info.struct_size = sizeof(K7sEngine_ModelInfo);
    const int status = K7sEngine_GetModelInfo(session, &info);
    if (status != K7SENGINE_OK) {
        K7sEngine_Destroy(session);
        throw std::runtime_error(
            std::string("model metadata failed: ") +
            K7sEngine_GetLastError());
    }
    std::cout
        << "model=" << options.model << '\n'
        << "backend=" << backendName(options.backend) << '\n'
        << "input_channels=" << info.input_channels << '\n'
        << "output_channels=" << info.output_channels << '\n'
        << "temporal_frames=" << info.temporal_frames << '\n'
        << "input_tensor=" << (info.input_tensor_type ==
                                       K7SENGINE_TENSOR_FP16
                                   ? "fp16"
                                   : "fp32")
        << '\n'
        << "output_tensor=" << (info.output_tensor_type ==
                                        K7SENGINE_TENSOR_FP16
                                    ? "fp16"
                                    : "fp32")
        << '\n'
        << "static_input=" << info.static_input_width << 'x'
        << info.static_input_height << '\n'
        << "static_output=" << info.static_output_width << 'x'
        << info.static_output_height << '\n';
    K7sEngine_Destroy(session);
    return 0;
}

int upscale(
    const std::string &input_path,
    const std::string &output_path,
    const CliOptions &options) {
    K7sEngine_Session *session = createSession(options);
    K7sEngine_ModelInfo info{};
    info.struct_size = sizeof(K7sEngine_ModelInfo);
    if (K7sEngine_GetModelInfo(session, &info) != K7SENGINE_OK) {
        K7sEngine_Destroy(session);
        throw std::runtime_error(
            std::string("model metadata failed: ") +
            K7sEngine_GetLastError());
    }
    InputImage input;
    try {
        input = readInputImage(
            input_path, options,
            info.static_input_width,
            info.static_input_height);
    } catch (...) {
        K7sEngine_Destroy(session);
        throw;
    }

    std::vector<K7sEngine_Frame> frames(
        static_cast<size_t>(info.temporal_frames));
    for (auto &frame : frames) {
        frame.struct_size = sizeof(K7sEngine_Frame);
        frame.pixel_format = input.format;
        frame.width = input.width;
        frame.height = input.height;
        frame.color_range = options.color_range;
        frame.chroma_location = K7SENGINE_CHROMA_UNKNOWN;
        frame.frame_id = 0;
        const FormatInfo format_info = getFormatInfo(input.format);
        if (!format_info.packed) {
            size_t offset = 0;
            for (int plane = 0; plane < format_info.planes; ++plane) {
                const int shift_x =
                    plane == 0 ? 0 : format_info.chroma_shift_x;
                const int shift_y =
                    plane == 0 ? 0 : format_info.chroma_shift_y;
                const size_t plane_width =
                    (input.width + (1u << shift_x) - 1) >> shift_x;
                const size_t plane_height =
                    (input.height + (1u << shift_y) - 1) >> shift_y;
                const size_t stride =
                    plane_width * format_info.component_bytes;
                frame.planes[plane] =
                    input.data.data() + offset;
                frame.strides[plane] =
                    static_cast<int32_t>(stride);
                offset += stride * plane_height;
            }
        } else {
            frame.planes[0] = input.data.data();
            frame.strides[0] =
                static_cast<int32_t>(
                    input.width * format_info.packed_bytes);
        }
    }

    const FormatInfo input_info = getFormatInfo(input.format);
    const bool explicit_high_output =
        options.output_format &&
        getFormatInfo(options.output_format).bits > 8;
    const int32_t quality =
        explicit_high_output &&
                options.quality != K7SENGINE_QUALITY_EFFICIENT
            ? K7SENGINE_QUALITY_HIGH
            : (options.quality == K7SENGINE_QUALITY_AUTO
                   ? (input_info.bits > 8
                          ? K7SENGINE_QUALITY_HIGH
                          : K7SENGINE_QUALITY_STANDARD)
                   : options.quality);
    const bool high_quality =
        quality == K7SENGINE_QUALITY_HIGH;
    const bool efficient =
        quality == K7SENGINE_QUALITY_EFFICIENT;
    const bool common_output =
        k7e::image::IsSupportedImagePath(output_path);
    int32_t output_format = options.output_format;
    if (common_output) {
        if (output_format &&
            output_format != K7SENGINE_PIXEL_FORMAT_RGB24 &&
            output_format != K7SENGINE_PIXEL_FORMAT_RGBA32) {
            throw std::runtime_error(
                "JPEG/PNG/WebP 输出仅支持 rgb24 或 rgba32；"
                "高位深请使用原始输出格式");
        }
        const std::string output_extension =
            output_path.substr(output_path.find_last_of('.'));
        const bool jpeg =
            output_extension == ".jpg" ||
            output_extension == ".jpeg" ||
            output_extension == ".JPG" ||
            output_extension == ".JPEG";
        output_format =
            output_format
                ? output_format
                : (efficient
                       ? K7SENGINE_PIXEL_FORMAT_RGB24
                       : (!jpeg && input_info.alpha
                              ? K7SENGINE_PIXEL_FORMAT_RGBA32
                              : K7SENGINE_PIXEL_FORMAT_RGB24));
    } else if (!output_format) {
        output_format =
            efficient
                ? (info.output_channels == 1
                       ? K7SENGINE_PIXEL_FORMAT_YUV444P8
                       : K7SENGINE_PIXEL_FORMAT_RGB24)
                : (high_quality
                       ? (info.output_channels == 1
                              ? (input_info.alpha
                                     ? K7SENGINE_PIXEL_FORMAT_YUVA444P16
                                     : K7SENGINE_PIXEL_FORMAT_YUV444P16)
                              : (input_info.alpha
                                     ? K7SENGINE_PIXEL_FORMAT_RGBA64
                                     : K7SENGINE_PIXEL_FORMAT_RGB48))
                       : input.format);
    }
    const K7sEngine_OutputOptions output_options{
        sizeof(K7sEngine_OutputOptions),
        output_format,
        quality,
        options.color_range,
    };
    K7sEngine_ProcessedImage output{};
    output.struct_size = sizeof(K7sEngine_ProcessedImage);
    const int status = K7sEngine_Process(
        session, frames.data(), static_cast<uint32_t>(frames.size()),
        &output_options, &output);
    K7sEngine_Destroy(session);
    if (status != K7SENGINE_OK) {
        throw std::runtime_error(
            std::string("inference failed: ") + K7sEngine_GetLastError());
    }

    try {
        if (common_output) {
            k7e::image::WriteImage(output_path, output);
        } else if (output_format == K7SENGINE_PIXEL_FORMAT_RGB24) {
            writePpm(output_path, output);
        } else {
            writeRawImage(output_path, output);
        }
        K7sEngine_FreeProcessedImage(&output);
    } catch (...) {
        K7sEngine_FreeProcessedImage(&output);
        throw;
    }
    return 0;
}

}  // namespace

int main(int argc, char **argv) {
    try {
        if (argc == 2 && std::string(argv[1]) == "version") {
            std::cout << "K7sEngine " << K7sEngine_GetVersion()
                      << " ABI " << K7sEngine_GetAbiVersion() << '\n';
            return 0;
        }
        if (argc < 2) {
            usage();
            return 2;
        }
        const std::string command = argv[1];
        if (command == "inspect") {
            return inspect(parseOptions(argc, argv, 2));
        }
        if (command == "prepare") {
            return prepare(parseOptions(
                argc, argv, 2, K7SENGINE_BACKEND_TENSORRT));
        }
        if (command == "upscale" && argc >= 4) {
            return upscale(
                argv[2], argv[3], parseOptions(argc, argv, 4));
        }
        usage();
        return 2;
    } catch (const std::exception &error) {
        std::cerr << "error: " << error.what() << '\n';
        return 1;
    }
}

