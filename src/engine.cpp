#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include "k7sengine/k7sengine.h"

#include "onnxruntime_c_api.h"
#include "dml_provider_factory.h"
#include <zimg.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(__SSE2__) || defined(_M_X64)
#define K7SENGINE_SSE2 1
#include <emmintrin.h>
#else
#define K7SENGINE_SSE2 0
#endif

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <filesystem>
#else
#include <dlfcn.h>
#include <cstdlib>
#endif

namespace {

thread_local std::string g_last_error;

[[noreturn]] void throwError(const std::string &message) {
    throw std::runtime_error(message);
}

int setError(const char *message, int status) {
    g_last_error = message ? message : "unknown K7sEngine error";
    return status;
}

int setError(const std::exception &error, int status) {
    g_last_error = error.what();
    return status;
}

void clearError() {
    g_last_error.clear();
}

#ifdef _WIN32
using ModuleHandle = HMODULE;

std::wstring utf8ToWide(const std::string &value) {
    if (value.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0);
    if (length <= 0) {
        throwError("path is not valid UTF-8");
    }
    std::wstring result(static_cast<size_t>(length), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
            static_cast<int>(value.size()), result.data(), length) != length) {
        throwError("failed to convert path to UTF-16");
    }
    return result;
}

ModuleHandle loadModule(const std::wstring &path) {
    return LoadLibraryW(path.c_str());
}

void *resolveSymbol(ModuleHandle module, const char *name) {
    return reinterpret_cast<void *>(GetProcAddress(module, name));
}

void closeModule(ModuleHandle module) {
    if (module) {
        FreeLibrary(module);
    }
}

std::wstring moduleDirectory() {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&moduleDirectory), &module)) {
        return {};
    }

    std::vector<wchar_t> path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(
            module, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0) {
            return {};
        }
        if (length < path.size() - 1) {
            return std::filesystem::path(
                       std::wstring(path.data(), length))
                .parent_path()
                .wstring();
        }
        path.resize(path.size() * 2);
    }
}
#else
using ModuleHandle = void *;

ModuleHandle loadModule(const std::string &path) {
    return dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
}

void *resolveSymbol(ModuleHandle module, const char *name) {
    return dlsym(module, name);
}

void closeModule(ModuleHandle module) {
    if (module) {
        dlclose(module);
    }
}
#endif

ModuleHandle loadRuntime(const char *runtime_path) {
#ifdef _WIN32
    if (runtime_path && runtime_path[0]) {
        return loadModule(utf8ToWide(runtime_path));
    }

    const std::wstring directory = moduleDirectory();
    if (!directory.empty()) {
        const std::wstring sibling =
            (std::filesystem::path(directory) / L"onnxruntime.dll").wstring();
        if (ModuleHandle module = loadModule(sibling)) {
            return module;
        }
    }
    return loadModule(L"onnxruntime.dll");
#else
    const std::string path =
        runtime_path && runtime_path[0] ? runtime_path : "libonnxruntime.so";
    return loadModule(path);
#endif
}

bool isWindows11OrNewer() {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) {
        return false;
    }
    using RtlGetVersionFunction = LONG (WINAPI *)(void *);
    const auto rtl_get_version =
        reinterpret_cast<RtlGetVersionFunction>(
            GetProcAddress(ntdll, "RtlGetVersion"));
    if (!rtl_get_version) {
        return false;
    }
    struct OsVersionInfo {
        ULONG size;
        ULONG major;
        ULONG minor;
        ULONG build;
        ULONG platform;
        WCHAR service_pack[128];
    };
    OsVersionInfo version{};
    version.size = sizeof(version);
    if (rtl_get_version(&version) != 0) {
        return false;
    }
    return version.major > 10 ||
           (version.major == 10 && version.build >= 22000);
}

uint16_t floatToHalf(float value) {
    uint32_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));

    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int exponent = static_cast<int>((bits >> 23) & 0xffu);
    uint32_t mantissa = bits & 0x7fffffu;

    if (exponent == 255) {
        return static_cast<uint16_t>(
            sign | 0x7c00u | (mantissa ? 0x200u : 0u));
    }
    if (exponent == 0 && mantissa == 0) {
        return static_cast<uint16_t>(sign);
    }

    const int halfExponent = exponent - 127 + 15;
    if (halfExponent >= 31) {
        return static_cast<uint16_t>(sign | 0x7c00u);
    }

    if (halfExponent <= 0) {
        if (halfExponent < -10) {
            return static_cast<uint16_t>(sign);
        }
        mantissa |= 0x800000u;
        const int shift = 14 - halfExponent;
        uint32_t halfMantissa = mantissa >> shift;
        if (((mantissa >> (shift - 1)) & 1u) &&
            ((halfMantissa & 1u) ||
             (mantissa & ((1u << (shift - 1)) - 1u)))) {
            ++halfMantissa;
        }
        return static_cast<uint16_t>(sign | halfMantissa);
    }

    uint32_t halfMantissa = mantissa >> 13;
    if (((mantissa >> 12) & 1u) &&
        ((halfMantissa & 1u) || (mantissa & 0xfffu))) {
        ++halfMantissa;
    }
    if (halfMantissa == 0x400u) {
        halfMantissa = 0;
        return static_cast<uint16_t>(
            sign | static_cast<uint32_t>(halfExponent + 1) << 10);
    }
    return static_cast<uint16_t>(
        sign | static_cast<uint32_t>(halfExponent) << 10 | halfMantissa);
}

float halfToFloat(uint16_t value) {
    uint32_t sign = static_cast<uint32_t>(value & 0x8000u) << 16;
    uint32_t exponent = (value >> 10) & 0x1fu;
    uint32_t mantissa = value & 0x3ffu;
    uint32_t bits = 0;

    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else {
            int shift = 0;
            while ((mantissa & 0x400u) == 0) {
                mantissa <<= 1;
                ++shift;
            }
            mantissa &= 0x3ffu;
            bits = sign |
                   static_cast<uint32_t>(127 - 15 - shift) << 23 |
                   mantissa << 13;
        }
    } else if (exponent == 31) {
        bits = sign | 0x7f800000u | mantissa << 13;
    } else {
        bits = sign |
               static_cast<uint32_t>(exponent - 15 + 127) << 23 |
               mantissa << 13;
    }

    float result = 0;
    std::memcpy(&result, &bits, sizeof(result));
    return result;
}

const std::array<uint16_t, 256> &byteToHalfTable() {
    static const std::array<uint16_t, 256> table = [] {
        std::array<uint16_t, 256> result{};
        for (size_t n = 0; n < result.size(); ++n)
            result[n] = floatToHalf(
                static_cast<float>(n) / 255.0f);
        return result;
    }();
    return table;
}

#if K7SENGINE_SSE2
__m128 clampFiniteFloat4(__m128 value) {
    const __m128 absolute_value = _mm_and_ps(
        value,
        _mm_castsi128_ps(_mm_set1_epi32(0x7fffffffu)));
    const __m128 finite_mask = _mm_cmple_ps(
        absolute_value, _mm_set1_ps(
                            std::numeric_limits<float>::max()));
    value = _mm_and_ps(value, finite_mask);
    value = _mm_max_ps(value, _mm_setzero_ps());
    return _mm_min_ps(value, _mm_set1_ps(1.0f));
}

void quantizeFloat4Sse2(
    const float *source, float maximum, int32_t output[4]) {
    __m128 value = _mm_loadu_ps(source);
    value = clampFiniteFloat4(value);
    value = _mm_add_ps(
        _mm_mul_ps(value, _mm_set1_ps(maximum)),
        _mm_set1_ps(0.5f));
    _mm_storeu_si128(
        reinterpret_cast<__m128i *>(output),
        _mm_cvttps_epi32(value));
}
#else
void quantizeFloat4Sse2(
    const float *source, float maximum, int32_t output[4]) {
    for (int n = 0; n < 4; ++n) {
        output[n] = static_cast<int32_t>(
            std::lround(
                clampUnit(source[n]) * maximum));
    }
}
#endif

void quantizeFloat4(
    const float *source, uint32_t maximum,
    int32_t output[4]) {
    quantizeFloat4Sse2(
        source, static_cast<float>(maximum), output);
}

const std::array<float, 256> &byteToFloatTable() {
    static const std::array<float, 256> table = [] {
        std::array<float, 256> result{};
        for (size_t n = 0; n < result.size(); ++n) {
            result[n] =
                static_cast<float>(n) / 255.0f;
        }
        return result;
    }();
    return table;
}

const std::array<uint16_t, 1024> &tenBitToHalfTable() {
    static const std::array<uint16_t, 1024> table = [] {
        std::array<uint16_t, 1024> result{};
        for (size_t n = 0; n < result.size(); ++n)
            result[n] = floatToHalf(
                static_cast<float>(n) / 1023.0f);
        return result;
    }();
    return table;
}

const std::array<float, 1024> &tenBitToFloatTable() {
    static const std::array<float, 1024> table = [] {
        std::array<float, 1024> result{};
        for (size_t n = 0; n < result.size(); ++n) {
            result[n] =
                static_cast<float>(n) / 1023.0f;
        }
        return result;
    }();
    return table;
}

const std::array<uint16_t, 65536> &sixteenBitToHalfTable() {
    static const std::array<uint16_t, 65536> table = [] {
        std::array<uint16_t, 65536> result{};
        for (size_t n = 0; n < result.size(); ++n)
            result[n] = floatToHalf(
                static_cast<float>(n) / 65535.0f);
        return result;
    }();
    return table;
}

const std::array<float, 65536> &sixteenBitToFloatTable() {
    static const std::array<float, 65536> table = [] {
        std::array<float, 65536> result{};
        for (size_t n = 0; n < result.size(); ++n) {
            result[n] =
                static_cast<float>(n) / 65535.0f;
        }
        return result;
    }();
    return table;
}

struct TensorMetadata {
    std::vector<int64_t> dimensions;
    std::vector<std::string> symbolic_dimensions;
    ONNXTensorElementDataType type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
};

}  // namespace

struct AlignedBuffer {
    std::vector<uint8_t> storage;

    uint8_t *resize(size_t size) {
        if (size >
            std::numeric_limits<size_t>::max() - 63) {
            throwError("zimg working buffer is too large");
        }
        storage.resize(size + 63);
        return data();
    }

    uint8_t *data() {
        const uintptr_t address =
            reinterpret_cast<uintptr_t>(storage.data());
        const uintptr_t aligned =
            (address + 63) & ~static_cast<uintptr_t>(63);
        return reinterpret_cast<uint8_t *>(aligned);
    }
};

struct ZimgChromaScaler {
    zimg_filter_graph *graph = nullptr;
    uint32_t source_width = 0;
    uint32_t source_height = 0;
    uint32_t output_width = 0;
    uint32_t output_height = 0;
    uint32_t output_full_width = 0;
    uint32_t output_full_height = 0;
    int bits = 0;
    int chroma_shift_x = 0;
    int chroma_shift_y = 0;
    size_t source_stride = 0;
    size_t output_stride = 0;
    AlignedBuffer input_buffer;
    AlignedBuffer output_buffer;
    AlignedBuffer secondary_output_buffer;
    AlignedBuffer temporary_buffer;

    ~ZimgChromaScaler() {
        zimg_filter_graph_free(graph);
    }

    [[noreturn]] static void fail(
        const char *operation) {
        char detail[512]{};
        zimg_get_last_error(detail, sizeof(detail));
        throwError(
            std::string(operation) +
            (detail[0] ? ": " + std::string(detail) : ""));
    }

    static bool isAligned(
        const void *data, ptrdiff_t stride) {
        return (reinterpret_cast<uintptr_t>(data) & 63) == 0 &&
               (stride & 63) == 0;
    }

    static bool checkedStride(
        uint32_t width, int component_bytes,
        size_t &stride) {
        if (component_bytes <= 0 ||
            width >
                std::numeric_limits<size_t>::max() /
                    component_bytes) {
            return false;
        }
        stride =
            static_cast<size_t>(width) *
            component_bytes;
        return stride <= PTRDIFF_MAX;
    }

    bool matches(
        uint32_t reference_width,
        uint32_t reference_height,
        uint32_t result_width,
        uint32_t result_height,
        int component_bits,
        int shift_x,
        int shift_y) const {
        return graph &&
               source_width == reference_width &&
               source_height == reference_height &&
               output_full_width == result_width &&
               output_full_height == result_height &&
               bits == component_bits &&
               chroma_shift_x == shift_x &&
               chroma_shift_y == shift_y;
    }

    void configure(
        uint32_t reference_width,
        uint32_t reference_height,
        uint32_t result_width,
        uint32_t result_height,
        int component_bits,
        int shift_x,
        int shift_y) {
        if (matches(
                reference_width, reference_height,
                result_width, result_height,
                component_bits, shift_x, shift_y)) {
            return;
        }
        const uint32_t result_chroma_width =
            (result_width + (1u << shift_x) - 1) >>
            shift_x;
        const uint32_t result_chroma_height =
            (result_height + (1u << shift_y) - 1) >>
            shift_y;
        if (!reference_width || !reference_height ||
            !result_chroma_width || !result_chroma_height ||
            result_width <= 1 || result_height <= 1) {
            throwError(
                "zimg luma chroma scaling dimensions are invalid");
        }

        const double scale_x =
            (1u << shift_x) *
            static_cast<double>(reference_width - 1) /
            static_cast<double>(result_width - 1);
        const double scale_y =
            (1u << shift_y) *
            static_cast<double>(reference_height - 1) /
            static_cast<double>(result_height - 1);
        if (!std::isfinite(scale_x) ||
            !std::isfinite(scale_y) ||
            scale_x <= 0.0 || scale_y <= 0.0 ||
            scale_x > 1.0 + 1e-12 ||
            scale_y > 1.0 + 1e-12) {
            throwError(
                "zimg luma chroma coordinate scale is not supported");
        }

        zimg_image_format source_format{};
        zimg_image_format output_format{};
        zimg_image_format_default(
            &source_format, ZIMG_API_VERSION);
        zimg_image_format_default(
            &output_format, ZIMG_API_VERSION);
        source_format.width = reference_width;
        source_format.height = reference_height;
        source_format.pixel_type =
            component_bits == 8
                ? ZIMG_PIXEL_BYTE
                : ZIMG_PIXEL_WORD;
        source_format.color_family = ZIMG_COLOR_GREY;
        source_format.depth = component_bits;
        source_format.pixel_range = ZIMG_RANGE_FULL;
        source_format.active_region.left =
            0.5 * (1.0 - scale_x);
        source_format.active_region.top =
            0.5 * (1.0 - scale_y);
        source_format.active_region.width =
            result_chroma_width * scale_x;
        source_format.active_region.height =
            result_chroma_height * scale_y;
        output_format.width = result_chroma_width;
        output_format.height = result_chroma_height;
        output_format.pixel_type = source_format.pixel_type;
        output_format.color_family = ZIMG_COLOR_GREY;
        output_format.depth = component_bits;
        output_format.pixel_range = ZIMG_RANGE_FULL;

        zimg_graph_builder_params parameters{};
        zimg_graph_builder_params_default(
            &parameters, ZIMG_API_VERSION);
        parameters.resample_filter = ZIMG_RESIZE_BILINEAR;
        parameters.resample_filter_uv = ZIMG_RESIZE_BILINEAR;
        parameters.dither_type = ZIMG_DITHER_NONE;

        std::unique_ptr<
            zimg_filter_graph,
            decltype(&zimg_filter_graph_free)>
            new_graph(
                zimg_filter_graph_build(
                    &source_format, &output_format, &parameters),
                zimg_filter_graph_free);
        if (!new_graph) {
            fail("create zimg luma chroma graph");
        }

        size_t temporary_size = 0;
        if (zimg_filter_graph_get_tmp_size(
                new_graph.get(), &temporary_size)) {
            fail("read zimg luma chroma temporary size");
        }
        temporary_buffer.resize(temporary_size);
        const int component_bytes = component_bits == 8 ? 1 : 2;
        size_t natural_source_stride = 0;
        size_t natural_output_stride = 0;
        if (!checkedStride(
                reference_width, component_bytes,
                natural_source_stride) ||
            !checkedStride(
                result_chroma_width, component_bytes,
                natural_output_stride)) {
            throwError(
                "zimg luma chroma stride is too large");
        }
        source_stride =
            (natural_source_stride + 63) & ~size_t{63};
        output_stride =
            (natural_output_stride + 63) & ~size_t{63};
        size_t input_size = 0;
        size_t output_size = 0;
        if (source_stride >
                std::numeric_limits<size_t>::max() /
                    reference_height ||
            output_stride >
                std::numeric_limits<size_t>::max() /
                    result_chroma_height) {
            throwError(
                "zimg luma chroma working buffer is too large");
        }
        input_size = source_stride * reference_height;
        output_size =
            output_stride * result_chroma_height;
        input_buffer.resize(input_size);
        output_buffer.resize(output_size);
        secondary_output_buffer.resize(output_size);

        zimg_filter_graph_free(graph);
        graph = new_graph.release();
        source_width = reference_width;
        source_height = reference_height;
        output_width = result_chroma_width;
        output_height = result_chroma_height;
        output_full_width = result_width;
        output_full_height = result_height;
        bits = component_bits;
        chroma_shift_x = shift_x;
        chroma_shift_y = shift_y;
    }

    void copyRows(
        const uint8_t *source, ptrdiff_t source_row_stride,
        uint8_t *destination, ptrdiff_t destination_row_stride,
        uint32_t height, size_t row_bytes) {
        for (uint32_t y = 0; y < height; ++y) {
            std::memcpy(
                destination +
                    static_cast<size_t>(y) *
                        destination_row_stride,
                source +
                    static_cast<size_t>(y) *
                        static_cast<size_t>(source_row_stride),
                row_bytes);
        }
    }

    void resizePlane(
        const uint8_t *source, ptrdiff_t input_stride,
        uint8_t *destination, ptrdiff_t destination_stride) {
        uint8_t *const final_destination = destination;
        const ptrdiff_t final_stride = destination_stride;
        const int component_bytes = bits == 8 ? 1 : 2;
        const size_t source_row_bytes =
            static_cast<size_t>(source_width) *
            component_bytes;
        const size_t output_row_bytes =
            static_cast<size_t>(output_width) *
            component_bytes;
        const bool direct_input =
            isAligned(source, input_stride);
        const bool direct_output =
            isAligned(destination, destination_stride);
        if (!direct_input) {
            copyRows(
                source, input_stride,
                input_buffer.data(),
                static_cast<ptrdiff_t>(source_stride),
                source_height, source_row_bytes);
            source = input_buffer.data();
            input_stride =
                static_cast<ptrdiff_t>(source_stride);
        }
        uint8_t *zimg_destination =
            direct_output
                ? destination
                : output_buffer.data();
        if (!direct_output) {
            destination_stride =
                static_cast<ptrdiff_t>(output_stride);
        }

        zimg_image_buffer_const input{};
        input.version = ZIMG_API_VERSION;
        input.plane[0].data = source;
        input.plane[0].stride = input_stride;
        input.plane[0].mask = ZIMG_BUFFER_MAX;
        zimg_image_buffer output{};
        output.version = ZIMG_API_VERSION;
        output.plane[0].data = zimg_destination;
        output.plane[0].stride = destination_stride;
        output.plane[0].mask = ZIMG_BUFFER_MAX;
        if (zimg_filter_graph_process(
                graph, &input, &output,
                temporary_buffer.data(),
                nullptr, nullptr, nullptr, nullptr)) {
            fail("resize luma chroma plane with zimg");
        }
        if (!direct_output) {
            copyRows(
                zimg_destination, destination_stride,
                final_destination, final_stride,
                output_height, output_row_bytes);
        }
    }

    void resize(
        const K7sEngine_Frame &reference,
        uint8_t *u, ptrdiff_t u_stride,
        uint8_t *v, ptrdiff_t v_stride) {
        resizePlane(
            reference.planes[1],
            reference.strides[1], u, u_stride);
        resizePlane(
            reference.planes[2],
            reference.strides[2], v, v_stride);
    }

    void resizeToBuffers(
        const K7sEngine_Frame &reference) {
        resizePlane(
            reference.planes[1], reference.strides[1],
            output_buffer.data(),
            static_cast<ptrdiff_t>(output_stride));
        resizePlane(
            reference.planes[2], reference.strides[2],
            secondary_output_buffer.data(),
            static_cast<ptrdiff_t>(output_stride));
    }

    const uint8_t *uData() const {
        const uintptr_t address =
            reinterpret_cast<uintptr_t>(
                output_buffer.storage.data());
        return reinterpret_cast<const uint8_t *>(
            (address + 63) &
            ~static_cast<uintptr_t>(63));
    }

    const uint8_t *vData() const {
        const uintptr_t address =
            reinterpret_cast<uintptr_t>(
                secondary_output_buffer.storage.data());
        return reinterpret_cast<const uint8_t *>(
            (address + 63) &
            ~static_cast<uintptr_t>(63));
    }

    size_t alignedOutputStride() const {
        return output_stride;
    }
};

struct ZimgNativeYuvScaler {
    zimg_filter_graph *graph = nullptr;
    uint32_t source_width = 0;
    uint32_t source_height = 0;
    uint32_t output_width = 0;
    uint32_t output_height = 0;
    int bits = 0;
    int source_shift_x = 0;
    int source_shift_y = 0;
    int output_shift_x = 0;
    int output_shift_y = 0;
    int color_range = K7SENGINE_COLOR_RANGE_UNKNOWN;
    int chroma_location = K7SENGINE_CHROMA_UNKNOWN;
    std::array<size_t, 3> source_strides{};
    std::array<size_t, 3> output_strides{};
    AlignedBuffer source_y_buffer;
    AlignedBuffer source_u_buffer;
    AlignedBuffer source_v_buffer;
    AlignedBuffer output_y_buffer;
    AlignedBuffer output_u_buffer;
    AlignedBuffer output_v_buffer;
    AlignedBuffer temporary_buffer;

    ~ZimgNativeYuvScaler() {
        zimg_filter_graph_free(graph);
    }

    [[noreturn]] static void fail(
        const char *operation) {
        char detail[512]{};
        zimg_get_last_error(detail, sizeof(detail));
        throwError(
            std::string(operation) +
            (detail[0] ? ": " + std::string(detail) : ""));
    }

    static uint32_t planeWidth(
        uint32_t width, int shift, int plane) {
        return plane == 0
                   ? width
                   : (width + (1u << shift) - 1) >>
                         shift;
    }

    static uint32_t planeHeight(
        uint32_t height, int shift, int plane) {
        return plane == 0
                   ? height
                   : (height + (1u << shift) - 1) >>
                         shift;
    }

    static size_t alignedStride(
        uint32_t width, int component_bytes) {
        if (component_bytes <= 0 ||
            width >
                std::numeric_limits<size_t>::max() /
                    component_bytes) {
            throwError("zimg native YUV stride is too large");
        }
        const size_t stride =
            static_cast<size_t>(width) *
            component_bytes;
        if (stride > PTRDIFF_MAX ||
            stride >
                std::numeric_limits<size_t>::max() -
                    63) {
            throwError("zimg native YUV stride is too large");
        }
        return (stride + 63) & ~size_t{63};
    }

    static zimg_chroma_location_e zimgChromaLocation(
        int32_t location) {
        switch (location) {
        case K7SENGINE_CHROMA_CENTER:
            return ZIMG_CHROMA_CENTER;
        case K7SENGINE_CHROMA_TOP_LEFT:
            return ZIMG_CHROMA_TOP_LEFT;
        case K7SENGINE_CHROMA_TOP_CENTER:
            return ZIMG_CHROMA_TOP;
        case K7SENGINE_CHROMA_BOTTOM_LEFT:
            return ZIMG_CHROMA_BOTTOM_LEFT;
        case K7SENGINE_CHROMA_BOTTOM_CENTER:
            return ZIMG_CHROMA_BOTTOM;
        case K7SENGINE_CHROMA_UNKNOWN:
        case K7SENGINE_CHROMA_LEFT:
        default:
            return ZIMG_CHROMA_LEFT;
        }
    }

    bool matches(
        uint32_t reference_width,
        uint32_t reference_height,
        uint32_t result_width,
        uint32_t result_height,
        int component_bits,
        int input_shift_x,
        int input_shift_y,
        int result_shift_x,
        int result_shift_y,
        int32_t range,
        int32_t location) const {
        return graph &&
               source_width == reference_width &&
               source_height == reference_height &&
               output_width == result_width &&
               output_height == result_height &&
               bits == component_bits &&
               source_shift_x == input_shift_x &&
               source_shift_y == input_shift_y &&
               output_shift_x == result_shift_x &&
               output_shift_y == result_shift_y &&
               color_range == range &&
               chroma_location == location;
    }

    static size_t planeBytes(
        size_t stride, uint32_t height) {
        if (stride >
            std::numeric_limits<size_t>::max() / height) {
            throwError(
                "zimg native YUV plane is too large");
        }
        return stride * height;
    }

    void configure(
        uint32_t reference_width,
        uint32_t reference_height,
        uint32_t result_width,
        uint32_t result_height,
        int component_bits,
        int input_shift_x,
        int input_shift_y,
        int result_shift_x,
        int result_shift_y,
        int32_t range,
        int32_t location) {
        if (matches(
                reference_width, reference_height,
                result_width, result_height,
                component_bits,
                input_shift_x, input_shift_y,
                result_shift_x, result_shift_y,
                range, location)) {
            return;
        }
        zimg_image_format source_format{};
        zimg_image_format output_format{};
        zimg_image_format_default(
            &source_format, ZIMG_API_VERSION);
        zimg_image_format_default(
            &output_format, ZIMG_API_VERSION);
        const zimg_pixel_type_e pixel_type =
            component_bits == 8
                ? ZIMG_PIXEL_BYTE
                : ZIMG_PIXEL_WORD;
        const zimg_pixel_range_e pixel_range =
            range == K7SENGINE_COLOR_RANGE_LIMITED
                ? ZIMG_RANGE_LIMITED
                : ZIMG_RANGE_FULL;
        source_format.width = reference_width;
        source_format.height = reference_height;
        source_format.pixel_type = pixel_type;
        source_format.subsample_w = input_shift_x;
        source_format.subsample_h = input_shift_y;
        source_format.color_family = ZIMG_COLOR_YUV;
        source_format.matrix_coefficients =
            ZIMG_MATRIX_BT709;
        source_format.depth = component_bits;
        source_format.pixel_range = pixel_range;
        source_format.chroma_location =
            zimgChromaLocation(location);
        output_format.width = result_width;
        output_format.height = result_height;
        output_format.pixel_type = pixel_type;
        output_format.subsample_w = result_shift_x;
        output_format.subsample_h = result_shift_y;
        output_format.color_family = ZIMG_COLOR_YUV;
        output_format.matrix_coefficients =
            ZIMG_MATRIX_BT709;
        output_format.depth = component_bits;
        output_format.pixel_range = pixel_range;
        output_format.chroma_location =
            zimgChromaLocation(location);

        zimg_graph_builder_params parameters{};
        zimg_graph_builder_params_default(
            &parameters, ZIMG_API_VERSION);
        parameters.resample_filter = ZIMG_RESIZE_POINT;
        parameters.resample_filter_uv =
            ZIMG_RESIZE_BILINEAR;
        parameters.dither_type = ZIMG_DITHER_NONE;
        std::unique_ptr<
            zimg_filter_graph,
            decltype(&zimg_filter_graph_free)>
            new_graph(
                zimg_filter_graph_build(
                    &source_format, &output_format,
                    &parameters),
                zimg_filter_graph_free);
        if (!new_graph) {
            fail("create zimg native luma chroma graph");
        }
        size_t temporary_size = 0;
        if (zimg_filter_graph_get_tmp_size(
                new_graph.get(), &temporary_size)) {
            fail("read zimg native luma chroma temporary size");
        }
        temporary_buffer.resize(temporary_size);

        const int component_bytes =
            component_bits == 8 ? 1 : 2;
        for (int plane = 0; plane < 3; ++plane) {
            const uint32_t input_plane_width =
                planeWidth(
                    reference_width, input_shift_x, plane);
            const uint32_t input_plane_height =
                planeHeight(
                    reference_height, input_shift_y, plane);
            const uint32_t output_plane_width =
                planeWidth(
                    result_width, result_shift_x, plane);
            const uint32_t output_plane_height =
                planeHeight(
                    result_height, result_shift_y, plane);
            source_strides[plane] =
                alignedStride(
                    input_plane_width, component_bytes);
            output_strides[plane] =
                alignedStride(
                    output_plane_width, component_bytes);
            const size_t input_bytes =
                planeBytes(
                    source_strides[plane],
                    input_plane_height);
            const size_t output_bytes =
                planeBytes(
                    output_strides[plane],
                    output_plane_height);
            switch (plane) {
            case 0:
                source_y_buffer.resize(input_bytes);
                output_y_buffer.resize(output_bytes);
                break;
            case 1:
                source_u_buffer.resize(input_bytes);
                output_u_buffer.resize(output_bytes);
                break;
            default:
                source_v_buffer.resize(input_bytes);
                output_v_buffer.resize(output_bytes);
                break;
            }
        }

        zimg_filter_graph_free(graph);
        graph = new_graph.release();
        source_width = reference_width;
        source_height = reference_height;
        output_width = result_width;
        output_height = result_height;
        bits = component_bits;
        source_shift_x = input_shift_x;
        source_shift_y = input_shift_y;
        output_shift_x = result_shift_x;
        output_shift_y = result_shift_y;
        color_range = range;
        chroma_location = location;
    }

    static void copyRows(
        const uint8_t *source, ptrdiff_t source_stride,
        uint8_t *destination, ptrdiff_t destination_stride,
        uint32_t height, size_t row_bytes) {
        for (uint32_t y = 0; y < height; ++y) {
            std::memcpy(
                destination +
                    static_cast<size_t>(y) *
                        destination_stride,
                source +
                    static_cast<size_t>(y) *
                        static_cast<size_t>(source_stride),
                row_bytes);
        }
    }

    void resizeToBuffers(
        const K7sEngine_Frame &reference) {
        const int component_bytes = bits == 8 ? 1 : 2;
        const uint32_t input_chroma_width =
            planeWidth(
                source_width, source_shift_x, 1);
        const uint32_t input_chroma_height =
            planeHeight(
                source_height, source_shift_y, 1);
        const size_t input_row_bytes =
            static_cast<size_t>(input_chroma_width) *
            component_bytes;
        copyRows(
            reference.planes[1], reference.strides[1],
            source_u_buffer.data(),
            static_cast<ptrdiff_t>(source_strides[1]),
            input_chroma_height, input_row_bytes);
        copyRows(
            reference.planes[2], reference.strides[2],
            source_v_buffer.data(),
            static_cast<ptrdiff_t>(source_strides[2]),
            input_chroma_height, input_row_bytes);

        zimg_image_buffer_const input{};
        input.version = ZIMG_API_VERSION;
        input.plane[0].data = source_y_buffer.data();
        input.plane[0].stride =
            static_cast<ptrdiff_t>(source_strides[0]);
        input.plane[0].mask = ZIMG_BUFFER_MAX;
        input.plane[1].data = source_u_buffer.data();
        input.plane[1].stride =
            static_cast<ptrdiff_t>(source_strides[1]);
        input.plane[1].mask = ZIMG_BUFFER_MAX;
        input.plane[2].data = source_v_buffer.data();
        input.plane[2].stride =
            static_cast<ptrdiff_t>(source_strides[2]);
        input.plane[2].mask = ZIMG_BUFFER_MAX;
        zimg_image_buffer output{};
        output.version = ZIMG_API_VERSION;
        output.plane[0].data = output_y_buffer.data();
        output.plane[0].stride =
            static_cast<ptrdiff_t>(output_strides[0]);
        output.plane[0].mask = ZIMG_BUFFER_MAX;
        output.plane[1].data = output_u_buffer.data();
        output.plane[1].stride =
            static_cast<ptrdiff_t>(output_strides[1]);
        output.plane[1].mask = ZIMG_BUFFER_MAX;
        output.plane[2].data = output_v_buffer.data();
        output.plane[2].stride =
            static_cast<ptrdiff_t>(output_strides[2]);
        output.plane[2].mask = ZIMG_BUFFER_MAX;
        if (zimg_filter_graph_process(
                graph, &input, &output,
                temporary_buffer.data(),
                nullptr, nullptr, nullptr, nullptr)) {
            fail("resize native YUV luma chroma with zimg");
        }
    }

    void resize(
        const K7sEngine_Frame &reference,
        uint8_t *u, ptrdiff_t u_stride,
        uint8_t *v, ptrdiff_t v_stride) {
        resizeToBuffers(reference);
        const int component_bytes = bits == 8 ? 1 : 2;
        const uint32_t output_chroma_width =
            planeWidth(
                output_width, output_shift_x, 1);
        const uint32_t output_chroma_height =
            planeHeight(
                output_height, output_shift_y, 1);
        const size_t row_bytes =
            static_cast<size_t>(output_chroma_width) *
            component_bytes;
        copyRows(
            output_u_buffer.data(),
            static_cast<ptrdiff_t>(output_strides[1]),
            u, u_stride,
            output_chroma_height, row_bytes);
        copyRows(
            output_v_buffer.data(),
            static_cast<ptrdiff_t>(output_strides[2]),
            v, v_stride,
            output_chroma_height, row_bytes);
    }

    const uint8_t *uData() {
        return output_u_buffer.data();
    }

    const uint8_t *vData() {
        return output_v_buffer.data();
    }

    size_t alignedOutputStride() const {
        return output_strides[1];
    }
};

struct InputFrameIdentity {
    std::array<const uint8_t *, 4> planes{};
    std::array<int32_t, 4> strides{};
    uint32_t width = 0;
    uint32_t height = 0;
    int32_t pixel_format = 0;
    int32_t color_range = K7SENGINE_COLOR_RANGE_UNKNOWN;
    int32_t chroma_location = K7SENGINE_CHROMA_UNKNOWN;
    uint64_t frame_id = 0;

    static InputFrameIdentity from(
        const K7sEngine_Frame &frame) {
        InputFrameIdentity result;
        std::copy(
            std::begin(frame.planes),
            std::end(frame.planes),
            result.planes.begin());
        std::copy(
            std::begin(frame.strides),
            std::end(frame.strides),
            result.strides.begin());
        result.width = frame.width;
        result.height = frame.height;
        result.pixel_format = frame.pixel_format;
        result.color_range = frame.color_range;
        result.chroma_location = frame.chroma_location;
        result.frame_id = frame.frame_id;
        return result;
    }

    bool operator==(const InputFrameIdentity &other) const {
        return width == other.width &&
               height == other.height &&
               pixel_format == other.pixel_format &&
               color_range == other.color_range &&
               chroma_location == other.chroma_location &&
               frame_id == other.frame_id &&
               planes == other.planes &&
               strides == other.strides;
    }
};

struct K7sEngine_Session {
    ModuleHandle runtime = nullptr;
    const OrtApi *api = nullptr;
    OrtEnv *env = nullptr;
    OrtSessionOptions *session_options = nullptr;
    OrtSession *session = nullptr;
    OrtMemoryInfo *memory_info = nullptr;
    OrtAllocator *allocator = nullptr;
    OrtValue *cached_input_value = nullptr;
    OrtValue *cached_output_value = nullptr;
    std::vector<int64_t> cached_input_dimensions;
    std::vector<int64_t> cached_output_dimensions;
    std::vector<int64_t> specialized_input_dimensions;
    std::vector<int64_t> model_input_dimensions;
    std::vector<std::string> model_input_symbolic_dimensions;
    std::vector<int64_t> model_output_dimensions;
    std::vector<std::string> model_output_symbolic_dimensions;
    std::vector<InputFrameIdentity> cached_input_frames;
    ONNXTensorElementDataType cached_output_type =
        ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
    std::string input_name;
    std::string output_name;
    std::wstring model_path;
    TensorMetadata input_metadata;
    TensorMetadata output_metadata;
    int32_t backend = K7SENGINE_BACKEND_DML;
    int32_t device_id = 0;
    int32_t thread_count = 1;
    const OrtDmlApi *dml_api = nullptr;
    int32_t input_channels = 0;
    int32_t output_channels = 0;
    int32_t temporal_frames = 0;
    ZimgChromaScaler luma_chroma_scaler;
    ZimgNativeYuvScaler luma_native_yuv_scaler;
    std::mutex run_mutex;
    bool dml_initialized = false;

    void releaseTensorCache() {
        if (!api) {
            return;
        }
        if (cached_output_value) {
            api->ReleaseValue(cached_output_value);
            cached_output_value = nullptr;
        }
        if (cached_input_value) {
            api->ReleaseValue(cached_input_value);
            cached_input_value = nullptr;
        }
        cached_input_dimensions.clear();
        cached_output_dimensions.clear();
        cached_output_type =
            ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
        cached_input_frames.clear();
    }

    size_t reusableInputFramePrefix(
        const K7sEngine_Frame *frames,
        uint32_t frame_count) const {
        if (cached_input_frames.size() != frame_count) {
            return 0;
        }
        for (uint32_t n = 0; n < frame_count; ++n) {
            if (!frames[n].frame_id) {
                return 0;
            }
        }
        for (size_t reusable = frame_count;
             reusable > 0; --reusable) {
            bool matches = true;
            for (size_t n = 0; n < reusable; ++n) {
                if (!(cached_input_frames[
                          frame_count - reusable + n] ==
                      InputFrameIdentity::from(frames[n]))) {
                    matches = false;
                    break;
                }
            }
            if (matches) {
                return reusable;
            }
        }
        return 0;
    }

    void cacheInputFrames(
        const K7sEngine_Frame *frames,
        uint32_t frame_count) {
        cached_input_frames.resize(frame_count);
        for (uint32_t n = 0; n < frame_count; ++n) {
            cached_input_frames[n] =
                InputFrameIdentity::from(frames[n]);
        }
    }

    bool tensorCacheMatches(
        const int64_t *dimensions,
        size_t dimension_count) const {
        return cached_input_value &&
               cached_output_value &&
               cached_input_dimensions.size() == dimension_count &&
               std::equal(
                   cached_input_dimensions.begin(),
                   cached_input_dimensions.end(),
                   dimensions);
    }

    void status(OrtStatus *error, const char *operation) const {
        if (!error) {
            return;
        }
        std::string message(operation);
        message += ": ";
        message += api->GetErrorMessage(error);
        const auto code = api->GetErrorCode(error);
        api->ReleaseStatus(error);
        message += " (ORT status ";
        message += std::to_string(static_cast<int>(code));
        message += ")";
        throwError(message);
    }

    OrtSessionOptions *createSessionOptions(bool enable_dml) {
        OrtSessionOptions *options = nullptr;
        try {
            status(api->CreateSessionOptions(&options),
                   "create ONNX Runtime session options");
            if (thread_count > 0) {
                status(api->SetIntraOpNumThreads(
                           options, thread_count),
                       "set ONNX Runtime intra-op threads");
                status(api->SetInterOpNumThreads(
                           options, thread_count),
                       "set ONNX Runtime inter-op threads");
            }
            status(api->SetSessionExecutionMode(
                       options, ORT_SEQUENTIAL),
                   "set ONNX Runtime sequential execution");
            status(api->DisableMemPattern(options),
                   "disable ONNX Runtime memory pattern");
            if (enable_dml) {
                status(
                    dml_api->SessionOptionsAppendExecutionProvider_DML(
                        options, device_id),
                    "enable DirectML execution provider");
            } else {
                status(api->SetSessionGraphOptimizationLevel(
                           options, ORT_DISABLE_ALL),
                       "disable metadata session graph optimization");
            }
            return options;
        } catch (...) {
            if (options) {
                api->ReleaseSessionOptions(options);
            }
            throw;
        }
    }

    ~K7sEngine_Session() {
        if (!api) {
            closeModule(runtime);
            return;
        }
        releaseTensorCache();
        if (session) {
            api->ReleaseSession(session);
        }
        if (memory_info) {
            api->ReleaseMemoryInfo(memory_info);
        }
        if (session_options) {
            api->ReleaseSessionOptions(session_options);
        }
        if (env) {
            api->ReleaseEnv(env);
        }
        closeModule(runtime);
    }

    TensorMetadata inspectTypeInfo(OrtTypeInfo *type_info) const {
        const OrtTensorTypeAndShapeInfo *tensor_info = nullptr;
        status(api->CastTypeInfoToTensorInfo(type_info, &tensor_info),
               "read tensor type info");

        TensorMetadata metadata;
        status(api->GetTensorElementType(
                   tensor_info, &metadata.type),
               "read tensor element type");

        size_t dimension_count = 0;
        status(api->GetDimensionsCount(tensor_info, &dimension_count),
               "read tensor rank");
        metadata.dimensions.resize(dimension_count);
        if (dimension_count) {
            status(api->GetDimensions(
                       tensor_info, metadata.dimensions.data(), dimension_count),
                   "read tensor dimensions");
            std::vector<const char *> symbolic_dimensions(
                dimension_count);
            status(api->GetSymbolicDimensions(
                       tensor_info, symbolic_dimensions.data(),
                       dimension_count),
                   "read symbolic tensor dimensions");
            metadata.symbolic_dimensions.reserve(dimension_count);
            for (const char *value : symbolic_dimensions) {
                metadata.symbolic_dimensions.emplace_back(
                    value ? value : "");
            }
        }
        return metadata;
    }

    TensorMetadata inspectSessionInput() const {
        OrtTypeInfo *type_info = nullptr;
        status(api->SessionGetInputTypeInfo(session, 0, &type_info),
               "read input metadata");
        try {
            TensorMetadata result = inspectTypeInfo(type_info);
            api->ReleaseTypeInfo(type_info);
            return result;
        } catch (...) {
            api->ReleaseTypeInfo(type_info);
            throw;
        }
    }

    TensorMetadata inspectSessionOutput() const {
        OrtTypeInfo *type_info = nullptr;
        status(api->SessionGetOutputTypeInfo(session, 0, &type_info),
               "read output metadata");
        try {
            TensorMetadata result = inspectTypeInfo(type_info);
            api->ReleaseTypeInfo(type_info);
            return result;
        } catch (...) {
            api->ReleaseTypeInfo(type_info);
            throw;
        }
    }

    std::string readName(bool input) {
        char *value = nullptr;
        status(input
                   ? api->SessionGetInputName(session, 0, allocator, &value)
                   : api->SessionGetOutputName(session, 0, allocator, &value),
               input ? "read input name" : "read output name");
        if (!value) {
            throwError(input ? "model input name is empty"
                             : "model output name is empty");
        }
        std::string result(value);
        status(api->AllocatorFree(allocator, value), "release model name");
        return result;
    }

    void validateModel() {
        size_t input_count = 0;
        size_t output_count = 0;
        status(api->SessionGetInputCount(session, &input_count),
               "read input count");
        status(api->SessionGetOutputCount(session, &output_count),
               "read output count");
        if (input_count != 1 || output_count != 1) {
            throwError(
                "K7sEngine SR models must have exactly one input and one output");
        }

        input_metadata = inspectSessionInput();
        output_metadata = inspectSessionOutput();
        if (input_metadata.dimensions.size() != 4 ||
            output_metadata.dimensions.size() != 4) {
            throwError("model tensors must use NCHW rank-4 shapes");
        }
        if (input_metadata.dimensions[0] != -1 &&
            input_metadata.dimensions[0] != 1) {
            throwError("model batch dimension must be 1 or dynamic");
        }
        if (output_metadata.dimensions[0] != -1 &&
            output_metadata.dimensions[0] != 1) {
            throwError("model output batch dimension must be 1 or dynamic");
        }
        if (input_metadata.dimensions[1] <= 0 ||
            input_metadata.dimensions[1] > INT32_MAX ||
            output_metadata.dimensions[1] <= 0 ||
            output_metadata.dimensions[1] > INT32_MAX) {
            throwError("model channels must be static");
        }

        output_channels =
            static_cast<int32_t>(output_metadata.dimensions[1]);
        if (output_channels != 1 && output_channels != 3) {
            throwError("model output must contain 1 or 3 channels");
        }
        if (input_metadata.dimensions[1] % output_channels != 0) {
            throwError(
                "model input channels must be a temporal multiple of output channels");
        }
        temporal_frames =
            static_cast<int32_t>(input_metadata.dimensions[1] / output_channels);
        if (temporal_frames < 1 || (temporal_frames & 1) == 0) {
            throwError("temporal model window must be a positive odd number");
        }
        input_channels = static_cast<int32_t>(input_metadata.dimensions[1]);

        if (input_metadata.type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT &&
            input_metadata.type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16) {
            throwError("model input tensor must use fp32 or fp16");
        }
        if (output_metadata.type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT &&
            output_metadata.type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16) {
            throwError("model output tensor must use fp32 or fp16");
        }

        input_name = readName(true);
        output_name = readName(false);
    }

    bool tensorShapeChanged(uint32_t width, uint32_t height) const {
        return specialized_input_dimensions.size() == 4 &&
               (specialized_input_dimensions[3] != width ||
                specialized_input_dimensions[2] != height);
    }

    void readModelMetadata() {
        OrtSessionOptions *metadata_options =
            createSessionOptions(false);
        OrtSession *metadata_session = nullptr;
        try {
            status(api->CreateSession(
                       env, model_path.c_str(),
                       metadata_options, &metadata_session),
                   "load ONNX metadata");
            session = metadata_session;
            session_options = metadata_options;
            metadata_session = nullptr;
            metadata_options = nullptr;
            validateModel();
            model_input_dimensions = input_metadata.dimensions;
            model_input_symbolic_dimensions =
                input_metadata.symbolic_dimensions;
            model_output_dimensions = output_metadata.dimensions;
            model_output_symbolic_dimensions =
                output_metadata.symbolic_dimensions;
            api->ReleaseSession(session);
            session = nullptr;
            api->ReleaseSessionOptions(session_options);
            session_options = nullptr;
        } catch (...) {
            if (metadata_session) {
                api->ReleaseSession(metadata_session);
            }
            if (metadata_options) {
                api->ReleaseSessionOptions(metadata_options);
            }
            if (session) {
                api->ReleaseSession(session);
                session = nullptr;
            }
            if (session_options) {
                api->ReleaseSessionOptions(session_options);
                session_options = nullptr;
            }
            throw;
        }
    }

    void createStaticDmlSession(uint32_t width, uint32_t height) {
        OrtSessionOptions *new_options =
            createSessionOptions(true);
        OrtSession *new_session = nullptr;
        OrtValue *new_input_value = nullptr;
        OrtValue *new_output_value = nullptr;
        try {
            if (model_input_dimensions.size() != 4) {
                throwError("model input metadata is invalid");
            }
            const int64_t requested_input_dimensions[] = {
                1,
                model_input_dimensions[1],
                height,
                width,
            };
            std::vector<std::pair<std::string, int64_t>>
                overrides;
            const auto add_override =
                [&](const std::string &name, int64_t value) {
                    const auto existing = std::find_if(
                        overrides.begin(), overrides.end(),
                        [&](const auto &entry) {
                            return entry.first == name;
                        });
                    if (existing != overrides.end()) {
                        if (existing->second != value) {
                            throwError(
                                "model symbolic dimension has "
                                "inconsistent values");
                        }
                        return;
                    }
                    overrides.emplace_back(name, value);
                };
            for (size_t n = 0; n < 4; ++n) {
                const int64_t dimension =
                    model_input_dimensions[n];
                if (dimension > 0) {
                    if (n != 1 &&
                        dimension != requested_input_dimensions[n]) {
                        throwError(
                            "frame size does not match the static model input");
                    }
                    continue;
                }
                if (n >= model_input_symbolic_dimensions.size() ||
                    model_input_symbolic_dimensions[n].empty()) {
                    throwError(
                        "model has an unnamed dynamic input dimension");
                }
                add_override(
                    model_input_symbolic_dimensions[n],
                    requested_input_dimensions[n]);
            }
            if (model_output_dimensions.size() == 4 &&
                model_output_dimensions[0] < 0 &&
                !model_output_symbolic_dimensions.empty() &&
                !model_output_symbolic_dimensions[0].empty()) {
                add_override(
                    model_output_symbolic_dimensions[0], 1);
            }
            for (const auto &[name, value] : overrides) {
                status(api->AddFreeDimensionOverrideByName(
                           new_options,
                           name.c_str(), value),
                       "override ONNX input dimension");
            }
            status(api->CreateSession(
                       env, model_path.c_str(),
                       new_options, &new_session),
                   "load static DirectML ONNX model");

            releaseTensorCache();
            if (session) {
                api->ReleaseSession(session);
            }
            if (session_options) {
                api->ReleaseSessionOptions(session_options);
            }
            session = new_session;
            session_options = new_options;
            new_session = nullptr;
            new_options = nullptr;
            validateModel();

            if (input_metadata.dimensions.size() != 4 ||
                output_metadata.dimensions.size() != 4 ||
                input_metadata.dimensions[2] != height ||
                input_metadata.dimensions[3] != width ||
                output_metadata.dimensions[2] <= 0 ||
                output_metadata.dimensions[3] <= 0) {
                throwError(
                    "model shape could not be inferred statically");
            }
            status(api->CreateTensorAsOrtValue(
                       allocator, input_metadata.dimensions.data(),
                       input_metadata.dimensions.size(),
                       input_metadata.type, &new_input_value),
                   "create static input tensor");
            status(api->CreateTensorAsOrtValue(
                       allocator, output_metadata.dimensions.data(),
                       output_metadata.dimensions.size(),
                       output_metadata.type, &new_output_value),
                   "create static output tensor");
            cached_input_value = new_input_value;
            cached_output_value = new_output_value;
            cached_input_dimensions = input_metadata.dimensions;
            cached_output_dimensions = output_metadata.dimensions;
            cached_output_type = output_metadata.type;
            specialized_input_dimensions =
                input_metadata.dimensions;
            dml_initialized = true;
        } catch (...) {
            if (new_output_value) {
                api->ReleaseValue(new_output_value);
            }
            if (new_input_value) {
                api->ReleaseValue(new_input_value);
            }
            if (new_session) {
                api->ReleaseSession(new_session);
            }
            if (new_options) {
                api->ReleaseSessionOptions(new_options);
            }
            throw;
        }
    }

    void ensureDmlSession(uint32_t width, uint32_t height) {
        if (!dml_initialized || tensorShapeChanged(width, height)) {
            createStaticDmlSession(width, height);
        }
    }

    void initialize(const K7sEngine_CreateOptions &options) {
        backend = options.backend;
        if (backend == K7SENGINE_BACKEND_CUDA ||
            backend == K7SENGINE_BACKEND_TENSORRT) {
            throwError(
                "CUDA and TensorRT backends are not implemented in this build");
        }
        if (backend != K7SENGINE_BACKEND_DML) {
            throwError("unknown K7sEngine backend");
        }
#ifndef _WIN32
        throwError("the DirectML backend is available only on Windows");
#else
        if (!isWindows11OrNewer()) {
            throwError("K7sEngine requires Windows 11 x64");
        }
        runtime = loadRuntime(options.runtime_path);
        if (!runtime) {
            throwError("failed to load ONNX Runtime DirectML DLL");
        }

        const auto get_api_base = reinterpret_cast<
            const OrtApiBase *(ORT_API_CALL *)(void)>(
            resolveSymbol(runtime, "OrtGetApiBase"));
        if (!get_api_base) {
            throwError("onnxruntime.dll does not export OrtGetApiBase");
        }
        const OrtApiBase *base = get_api_base();
        api = base ? base->GetApi(ORT_API_VERSION) : nullptr;
        if (!api) {
            throwError("ONNX Runtime API version is incompatible");
        }

        status(api->GetExecutionProviderApi(
                   "DML", ORT_API_VERSION,
                   reinterpret_cast<const void **>(&dml_api)),
               "load ONNX Runtime DirectML provider API");
        if (!dml_api) {
            throwError(
                "ONNX Runtime was found, but it has no DirectML provider");
        }
        this->device_id = options.device_id;
        this->thread_count = options.thread_count;
        this->model_path = utf8ToWide(options.model_path);

        status(api->CreateEnv(
                   ORT_LOGGING_LEVEL_WARNING, "K7sEngine", &env),
               "create ONNX Runtime environment");
        status(api->CreateCpuMemoryInfo(
                   OrtArenaAllocator, OrtMemTypeDefault, &memory_info),
               "create CPU memory info");
        status(api->GetAllocatorWithDefaultOptions(&allocator),
               "get ONNX Runtime allocator");

        readModelMetadata();
        if (options.input_width || options.input_height) {
            if (!options.input_width || !options.input_height) {
                throwError(
                    "both static input width and height must be specified");
            }
            createStaticDmlSession(
                options.input_width, options.input_height);
        }
#endif
    }
};

namespace {

bool checkedMultiply(size_t a, size_t b, size_t &result) {
    if (a != 0 && b > std::numeric_limits<size_t>::max() / a) {
        return false;
    }
    result = a * b;
    return true;
}

uint8_t clampByte(float value) {
    if (!std::isfinite(value)) {
        value = 0.0f;
    }
    value = std::max(0.0f, std::min(1.0f, value));
    return static_cast<uint8_t>(std::lround(value * 255.0f));
}

float outputValue(
    const void *data,
    ONNXTensorElementDataType type,
    size_t index) {
    if (type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
        return static_cast<const float *>(data)[index];
    }
    return halfToFloat(static_cast<const uint16_t *>(data)[index]);
}

}  // namespace

K7SENGINE_API uint32_t K7sEngine_GetAbiVersion(void) {
    return K7SENGINE_ABI_VERSION;
}

K7SENGINE_API const char *K7sEngine_GetVersion(void) {
    return K7SENGINE_VERSION;
}

K7SENGINE_API const char *K7sEngine_GetLastError(void) {
    return g_last_error.c_str();
}

K7SENGINE_API int K7sEngine_Create(
    const K7sEngine_CreateOptions *options,
    K7sEngine_Session **session) {
    clearError();
    if (!session) {
        return setError("session output pointer is null",
                        K7SENGINE_INVALID_ARGUMENT);
    }
    *session = nullptr;
    if (!options) {
        return setError("create options are null",
                        K7SENGINE_INVALID_ARGUMENT);
    }
    if (options->struct_size != sizeof(*options)) {
        return setError("create options ABI size does not match",
                        K7SENGINE_ABI_MISMATCH);
    }
    if (!options->model_path || !options->model_path[0]) {
        return setError("model path is empty", K7SENGINE_INVALID_ARGUMENT);
    }

    try {
        auto result = std::make_unique<K7sEngine_Session>();
        result->initialize(*options);
        *session = result.release();
        return K7SENGINE_OK;
    } catch (const std::bad_alloc &error) {
        return setError(error, K7SENGINE_OUT_OF_MEMORY);
    } catch (const std::exception &error) {
        const int status =
            std::string(error.what()).find("not implemented") !=
                    std::string::npos ||
                    std::string(error.what()).find("available only on") !=
                    std::string::npos
                ? K7SENGINE_NOT_IMPLEMENTED
                : K7SENGINE_RUNTIME_ERROR;
        return setError(error, status);
    }
}

K7SENGINE_API void K7sEngine_Destroy(K7sEngine_Session *session) {
    delete session;
}

K7SENGINE_API int K7sEngine_GetModelInfo(
    const K7sEngine_Session *session,
    K7sEngine_ModelInfo *info) {
    clearError();
    if (!session || !info) {
        return setError("session or model info pointer is null",
                        K7SENGINE_INVALID_ARGUMENT);
    }
    if (info->struct_size != sizeof(*info)) {
        return setError("model info ABI size does not match",
                        K7SENGINE_ABI_MISMATCH);
    }
    *info = K7sEngine_ModelInfo{
        sizeof(K7sEngine_ModelInfo),
        session->input_channels,
        session->output_channels,
        session->temporal_frames,
        static_cast<int32_t>(session->input_metadata.type),
        static_cast<int32_t>(session->output_metadata.type),
        session->input_metadata.dimensions[3],
        session->input_metadata.dimensions[2],
        session->output_metadata.dimensions[3],
        session->output_metadata.dimensions[2],
    };
    return K7SENGINE_OK;
}

namespace {

struct RgbaSample {
    float red;
    float green;
    float blue;
    float alpha;
};

float clampUnit(float value) {
    if (!std::isfinite(value)) {
        return 0.0f;
    }
    return std::max(0.0f, std::min(1.0f, value));
}

struct PixelFormatInfo {
    bool supported = false;
    bool packed = false;
    bool yuv = false;
    bool planar_rgb = false;
    bool alpha = false;
    int planes = 0;
    int bits = 0;
    int component_bytes = 0;
    int chroma_shift_x = 0;
    int chroma_shift_y = 0;
    int packed_bytes = 0;
};

PixelFormatInfo pixelFormatInfo(int32_t format) {
    PixelFormatInfo info;
    info.supported = true;
    switch (format) {
    case K7SENGINE_PIXEL_FORMAT_RGB24:
        info.packed = true;
        info.planes = 1;
        info.bits = 8;
        info.component_bytes = 1;
        info.packed_bytes = 3;
        break;
    case K7SENGINE_PIXEL_FORMAT_RGBA32:
        info.packed = true;
        info.alpha = true;
        info.planes = 1;
        info.bits = 8;
        info.component_bytes = 1;
        info.packed_bytes = 4;
        break;
    case K7SENGINE_PIXEL_FORMAT_YUVA32:
        info.packed = true;
        info.yuv = true;
        info.alpha = true;
        info.planes = 1;
        info.bits = 8;
        info.component_bytes = 1;
        info.packed_bytes = 4;
        break;
    case K7SENGINE_PIXEL_FORMAT_YUVA444P8:
        info.yuv = true;
        info.alpha = true;
        info.planes = 4;
        info.bits = 8;
        info.component_bytes = 1;
        break;
    case K7SENGINE_PIXEL_FORMAT_RGBA64:
        info.packed = true;
        info.alpha = true;
        info.planes = 1;
        info.bits = 16;
        info.component_bytes = 2;
        info.packed_bytes = 8;
        break;
    case K7SENGINE_PIXEL_FORMAT_RGB48:
        info.packed = true;
        info.planes = 1;
        info.bits = 16;
        info.component_bytes = 2;
        info.packed_bytes = 6;
        break;
    case K7SENGINE_PIXEL_FORMAT_GBRP8:
        info.planar_rgb = true;
        info.planes = 3;
        info.bits = 8;
        info.component_bytes = 1;
        break;
    case K7SENGINE_PIXEL_FORMAT_GBRP10:
        info.planar_rgb = true;
        info.planes = 3;
        info.bits = 10;
        info.component_bytes = 2;
        break;
    case K7SENGINE_PIXEL_FORMAT_GBRP16:
        info.planar_rgb = true;
        info.planes = 3;
        info.bits = 16;
        info.component_bytes = 2;
        break;
    case K7SENGINE_PIXEL_FORMAT_YUV444P16:
        info.yuv = true;
        info.planes = 3;
        info.bits = 16;
        info.component_bytes = 2;
        break;
    case K7SENGINE_PIXEL_FORMAT_YUVA444P16:
        info.yuv = true;
        info.alpha = true;
        info.planes = 4;
        info.bits = 16;
        info.component_bytes = 2;
        break;
    case K7SENGINE_PIXEL_FORMAT_YUV420P8:
    case K7SENGINE_PIXEL_FORMAT_YUV420P10:
    case K7SENGINE_PIXEL_FORMAT_YUV420P16:
    case K7SENGINE_PIXEL_FORMAT_YUV422P8:
    case K7SENGINE_PIXEL_FORMAT_YUV422P10:
    case K7SENGINE_PIXEL_FORMAT_YUV422P16:
    case K7SENGINE_PIXEL_FORMAT_YUV444P8:
    case K7SENGINE_PIXEL_FORMAT_YUV444P10:
        info.yuv = true;
        info.planes = 3;
        if (format == K7SENGINE_PIXEL_FORMAT_YUV420P8 ||
            format == K7SENGINE_PIXEL_FORMAT_YUV420P10 ||
            format == K7SENGINE_PIXEL_FORMAT_YUV420P16) {
            info.chroma_shift_x = 1;
            info.chroma_shift_y = 1;
        } else if (format == K7SENGINE_PIXEL_FORMAT_YUV422P8 ||
                   format == K7SENGINE_PIXEL_FORMAT_YUV422P10 ||
                   format == K7SENGINE_PIXEL_FORMAT_YUV422P16) {
            info.chroma_shift_x = 1;
        }
        info.bits =
            format == K7SENGINE_PIXEL_FORMAT_YUV420P8 ||
                    format == K7SENGINE_PIXEL_FORMAT_YUV422P8 ||
                    format == K7SENGINE_PIXEL_FORMAT_YUV444P8
                ? 8
                : (format == K7SENGINE_PIXEL_FORMAT_YUV420P10 ||
                           format == K7SENGINE_PIXEL_FORMAT_YUV422P10 ||
                           format == K7SENGINE_PIXEL_FORMAT_YUV444P10
                       ? 10
                       : 16);
        info.component_bytes = info.bits == 8 ? 1 : 2;
        break;
    default:
        info.supported = false;
        break;
    }
    return info;
}

bool supportedPixelFormat(int32_t format) {
    return pixelFormatInfo(format).supported;
}

uint32_t packedPixelSize(int32_t format) {
    const PixelFormatInfo info = pixelFormatInfo(format);
    return info.packed
        ? static_cast<uint32_t>(info.packed_bytes)
        : 0;
}

bool validateFrame(const K7sEngine_Frame &frame) {
    if (frame.struct_size != sizeof(frame) ||
        !supportedPixelFormat(frame.pixel_format) ||
        frame.width == 0 || frame.height == 0) {
        return false;
    }

    if (frame.color_range != K7SENGINE_COLOR_RANGE_UNKNOWN &&
        frame.color_range != K7SENGINE_COLOR_RANGE_FULL &&
        frame.color_range != K7SENGINE_COLOR_RANGE_LIMITED) {
        return false;
    }
    if (frame.chroma_location < K7SENGINE_CHROMA_UNKNOWN ||
        frame.chroma_location >
            K7SENGINE_CHROMA_BOTTOM_CENTER) {
        return false;
    }
    const PixelFormatInfo info = pixelFormatInfo(frame.pixel_format);
    for (int plane = 0; plane < info.planes; ++plane) {
        const uint32_t plane_width =
            info.packed || plane == 0
                ? frame.width
                : (frame.width + (1u << info.chroma_shift_x) - 1) >>
                      info.chroma_shift_x;
        size_t minimum_stride = 0;
        const uint32_t sample_bytes =
            info.packed
                ? static_cast<uint32_t>(info.packed_bytes)
                : static_cast<uint32_t>(info.component_bytes);
        if (!checkedMultiply(
                plane_width, sample_bytes, minimum_stride) ||
            minimum_stride > INT32_MAX) {
            return false;
        }
        if (!frame.planes[plane] ||
            frame.strides[plane] < static_cast<int32_t>(minimum_stride)) {
            return false;
        }
    }
    return true;
}

const uint8_t *framePixel(
    const K7sEngine_Frame &frame,
    int plane,
    uint32_t x,
    uint32_t y,
    uint32_t pixel_size) {
    return frame.planes[plane] +
           static_cast<size_t>(y) *
               static_cast<uint32_t>(frame.strides[plane]) +
           static_cast<size_t>(x) * pixel_size;
}

uint16_t readU16(const uint8_t *data) {
    uint16_t value = 0;
    std::memcpy(&value, data, sizeof(value));
    return value;
}

void writeU16(uint8_t *data, uint16_t value) {
    std::memcpy(data, &value, sizeof(value));
}

uint32_t readComponent(
    const K7sEngine_Frame &frame,
    int plane,
    uint32_t x,
    uint32_t y,
    const PixelFormatInfo &info) {
    const uint8_t *data =
        framePixel(frame, plane, x, y, info.component_bytes);
    return info.component_bytes == 1 ? data[0] : readU16(data);
}

uint32_t readComponent(
    const K7sEngine_Frame &frame,
    int plane,
    uint32_t x,
    uint32_t y) {
    return readComponent(
        frame, plane, x, y,
        pixelFormatInfo(frame.pixel_format));
}

float normalizeYComponent(uint32_t value, uint32_t max_value, bool limited) {
    if (!limited) {
        return static_cast<float>(value) / max_value;
    }
    const float minimum =
        max_value == 255 ? 16.0f : (max_value == 1023 ? 64.0f : 4096.0f);
    const float maximum =
        max_value == 255 ? 235.0f : (max_value == 1023 ? 940.0f : 60160.0f);
    return (static_cast<float>(value) - minimum) /
           (maximum - minimum);
}

float normalizeChromaComponent(
    uint32_t value, uint32_t max_value, bool limited) {
    const float center =
        max_value == 255 ? 128.0f : (max_value == 1023 ? 512.0f : 32768.0f);
    const float extent =
        max_value == 255 ? 224.0f : (max_value == 1023 ? 896.0f : 57344.0f);
    return (static_cast<float>(value) - center) /
           (limited ? extent : static_cast<float>(max_value));
}

template<size_t SampleCount>
struct ComponentNormalizationTables {
    std::array<float, SampleCount> y_full{};
    std::array<float, SampleCount> y_limited{};
    std::array<uint16_t, SampleCount> y_half_full{};
    std::array<uint16_t, SampleCount> y_half_limited{};
    std::array<float, SampleCount> chroma_full{};
    std::array<float, SampleCount> chroma_limited{};

    ComponentNormalizationTables() {
        const uint32_t max_value =
            static_cast<uint32_t>(SampleCount - 1);
        for (size_t n = 0; n < SampleCount; ++n) {
            y_full[n] =
                normalizeYComponent(
                    static_cast<uint32_t>(n), max_value, false);
            y_limited[n] =
                normalizeYComponent(
                    static_cast<uint32_t>(n), max_value, true);
            y_half_full[n] = floatToHalf(y_full[n]);
            y_half_limited[n] = floatToHalf(y_limited[n]);
            chroma_full[n] =
                normalizeChromaComponent(
                    static_cast<uint32_t>(n), max_value, false);
            chroma_limited[n] =
                normalizeChromaComponent(
                    static_cast<uint32_t>(n), max_value, true);
        }
    }
};

template<size_t SampleCount>
const ComponentNormalizationTables<SampleCount> &
componentNormalizationTables() {
    static const ComponentNormalizationTables<SampleCount> tables;
    return tables;
}

struct ComponentLookup {
    const float *values = nullptr;
    const uint16_t *half_values = nullptr;
    size_t count = 0;
    uint32_t max_value = 0;
    bool limited = false;
    bool chroma = false;

    float asFloat(uint32_t value) const {
        if (value < count) {
            return values[value];
        }
        return chroma
                   ? normalizeChromaComponent(
                         value, max_value, limited)
                   : normalizeYComponent(
                         value, max_value, limited);
    }

    uint16_t asHalf(uint32_t value) const {
        if (value < count) {
            return half_values[value];
        }
        return floatToHalf(
            normalizeYComponent(value, max_value, limited));
    }
};

template<size_t SampleCount>
ComponentLookup makeComponentLookup(
    int bits, bool limited, bool chroma) {
    const auto &tables =
        componentNormalizationTables<SampleCount>();
    return {
        chroma
            ? (limited
                   ? tables.chroma_limited.data()
                   : tables.chroma_full.data())
            : (limited
                   ? tables.y_limited.data()
                   : tables.y_full.data()),
        chroma
            ? nullptr
            : (limited
                   ? tables.y_half_limited.data()
                   : tables.y_half_full.data()),
        SampleCount,
        (1u << bits) - 1u,
        limited,
        chroma,
    };
}

ComponentLookup componentLookup(
    int bits, bool limited, bool chroma = false) {
    switch (bits) {
    case 8:
        return makeComponentLookup<256>(bits, limited, chroma);
    case 10:
        return makeComponentLookup<1024>(bits, limited, chroma);
    case 16:
        return makeComponentLookup<65536>(bits, limited, chroma);
    default:
        throwError("unsupported component bit depth");
    }
}

RgbaSample readRgbaSample(
    const K7sEngine_Frame &frame,
    uint32_t x,
    uint32_t y) {
    const PixelFormatInfo planar_info =
        pixelFormatInfo(frame.pixel_format);
    if (planar_info.planar_rgb) {
        const uint32_t max_value =
            (1u << planar_info.bits) - 1u;
        const float green = static_cast<float>(
                               readComponent(frame, 0, x, y)) /
                           max_value;
        const float blue = static_cast<float>(
                              readComponent(frame, 1, x, y)) /
                          max_value;
        const float red = static_cast<float>(
                             readComponent(frame, 2, x, y)) /
                         max_value;
        return {red, green, blue, 1.0f};
    }
    if (frame.pixel_format == K7SENGINE_PIXEL_FORMAT_RGB24) {
        const uint8_t *pixel = framePixel(frame, 0, x, y, 3);
        return {
            pixel[0] / 255.0f,
            pixel[1] / 255.0f,
            pixel[2] / 255.0f,
            1.0f,
        };
    }
    if (frame.pixel_format == K7SENGINE_PIXEL_FORMAT_RGBA32) {
        const uint8_t *pixel = framePixel(frame, 0, x, y, 4);
        return {
            pixel[0] / 255.0f,
            pixel[1] / 255.0f,
            pixel[2] / 255.0f,
            pixel[3] / 255.0f,
        };
    }
    if (frame.pixel_format == K7SENGINE_PIXEL_FORMAT_RGB48) {
        const uint8_t *pixel = framePixel(frame, 0, x, y, 6);
        return {
            readU16(pixel) / 65535.0f,
            readU16(pixel + 2) / 65535.0f,
            readU16(pixel + 4) / 65535.0f,
            1.0f,
        };
    }
    if (frame.pixel_format == K7SENGINE_PIXEL_FORMAT_RGBA64) {
        const uint8_t *pixel = framePixel(frame, 0, x, y, 8);
        return {
            readU16(pixel) / 65535.0f,
            readU16(pixel + 2) / 65535.0f,
            readU16(pixel + 4) / 65535.0f,
            readU16(pixel + 6) / 65535.0f,
        };
    }

    float luma = 0.0f;
    float chroma_blue = 0.0f;
    float chroma_red = 0.0f;
    float alpha = 1.0f;
    const bool limited =
        frame.color_range == K7SENGINE_COLOR_RANGE_LIMITED;
    const PixelFormatInfo info = pixelFormatInfo(frame.pixel_format);
    const uint32_t max_value = (1u << info.bits) - 1u;
    if (info.packed) {
        const uint8_t *pixel = framePixel(frame, 0, x, y, 4);
        luma = normalizeYComponent(pixel[0], 255, limited);
        chroma_blue = normalizeChromaComponent(pixel[1], 255, limited);
        chroma_red = normalizeChromaComponent(pixel[2], 255, limited);
        alpha = pixel[3] / 255.0f;
    } else {
        const uint32_t chroma_x = x >> info.chroma_shift_x;
        const uint32_t chroma_y = y >> info.chroma_shift_y;
        luma = normalizeYComponent(
            readComponent(frame, 0, x, y), max_value, limited);
        chroma_blue = normalizeChromaComponent(
            readComponent(frame, 1, chroma_x, chroma_y),
            max_value, limited);
        chroma_red = normalizeChromaComponent(
            readComponent(frame, 2, chroma_x, chroma_y),
            max_value, limited);
        alpha = info.alpha
                    ? static_cast<float>(
                          readComponent(frame, 3, x, y)) /
                          max_value
                    : 1.0f;
    }
    return {
        clampUnit(luma + 1.5748f * chroma_red),
        clampUnit(
            luma - 0.1873f * chroma_blue - 0.4681f * chroma_red),
        clampUnit(luma + 1.8556f * chroma_blue),
        alpha,
    };
}

float readLumaSample(
    const K7sEngine_Frame &frame,
    uint32_t x,
    uint32_t y) {
    const PixelFormatInfo info = pixelFormatInfo(frame.pixel_format);
    if (info.yuv) {
        const uint32_t value =
            info.packed
                ? *framePixel(frame, 0, x, y, info.packed_bytes)
                : readComponent(frame, 0, x, y);
        return normalizeYComponent(
            value, (1u << info.bits) - 1u,
            frame.color_range == K7SENGINE_COLOR_RANGE_LIMITED);
    }
    const RgbaSample sample = readRgbaSample(frame, x, y);
    return 0.2126f * sample.red +
           0.7152f * sample.green +
           0.0722f * sample.blue;
}

struct ChromaAlphaSample {
    float chroma_blue;
    float chroma_red;
    float alpha;
};

struct BilinearCoordinate {
    uint32_t first;
    uint32_t second;
    float weight;
};

std::vector<BilinearCoordinate> buildBilinearCoordinates(
    uint32_t source_size,
    uint32_t output_size) {
    if (!source_size || !output_size) {
        throwError("cannot build bilinear coordinates for an empty image");
    }
    std::vector<BilinearCoordinate> coordinates;
    coordinates.resize(output_size);
    for (uint32_t n = 0; n < output_size; ++n) {
        const float position =
            output_size > 1
                ? static_cast<float>(n) *
                      static_cast<float>(source_size - 1) /
                      static_cast<float>(output_size - 1)
                : 0.0f;
        const uint32_t first =
            std::min<uint32_t>(
                static_cast<uint32_t>(position), source_size - 1);
        coordinates[n] = {
            first,
            std::min(first + 1, source_size - 1),
            position - static_cast<float>(first),
        };
    }
    return coordinates;
}

ChromaAlphaSample readChromaAlphaSample(
    const K7sEngine_Frame &frame,
    const PixelFormatInfo &info,
    const ComponentLookup &chroma_lookup,
    const ComponentLookup &alpha_lookup,
    bool sample_alpha,
    uint32_t x,
    uint32_t y) {
    if (info.yuv) {
        const uint32_t chroma_x = x >> info.chroma_shift_x;
        const uint32_t chroma_y = y >> info.chroma_shift_y;
        const uint32_t u =
            info.packed
                ? framePixel(
                      frame, 0, x, y, info.packed_bytes)[1]
                : readComponent(
                      frame, 1, chroma_x, chroma_y, info);
        const uint32_t v =
            info.packed
                ? framePixel(
                      frame, 0, x, y, info.packed_bytes)[2]
                : readComponent(
                      frame, 2, chroma_x, chroma_y, info);
        float alpha = 1.0f;
        if (sample_alpha && info.alpha) {
            const uint32_t alpha_value =
                info.packed
                    ? framePixel(
                          frame, 0, x, y, info.packed_bytes)[3]
                    : readComponent(frame, 3, x, y, info);
            alpha = alpha_lookup.asFloat(alpha_value);
        }
        return {
            chroma_lookup.asFloat(u),
            chroma_lookup.asFloat(v),
            alpha,
        };
    }

    const RgbaSample sample = readRgbaSample(frame, x, y);
    const float luma =
        0.2126f * sample.red +
        0.7152f * sample.green +
        0.0722f * sample.blue;
    return {
        (sample.blue - luma) / 1.8556f,
        (sample.red - luma) / 1.5748f,
        sample.alpha,
    };
}

float sampleAlpha(
    const K7sEngine_Frame &frame,
    uint32_t output_x,
    uint32_t output_y,
    uint32_t output_width,
    uint32_t output_height) {
    const float source_x =
        output_width > 1
            ? static_cast<float>(output_x) *
                  static_cast<float>(frame.width - 1) /
                  static_cast<float>(output_width - 1)
            : 0.0f;
    const float source_y =
        output_height > 1
            ? static_cast<float>(output_y) *
                  static_cast<float>(frame.height - 1) /
                  static_cast<float>(output_height - 1)
            : 0.0f;
    const uint32_t x0 =
        std::min<uint32_t>(static_cast<uint32_t>(source_x), frame.width - 1);
    const uint32_t y0 =
        std::min<uint32_t>(
            static_cast<uint32_t>(source_y), frame.height - 1);
    const uint32_t x1 = std::min(x0 + 1, frame.width - 1);
    const uint32_t y1 = std::min(y0 + 1, frame.height - 1);
    const float wx = source_x - static_cast<float>(x0);
    const float wy = source_y - static_cast<float>(y0);

    const float top =
        readRgbaSample(frame, x0, y0).alpha * (1.0f - wx) +
        readRgbaSample(frame, x1, y0).alpha * wx;
    const float bottom =
        readRgbaSample(frame, x0, y1).alpha * (1.0f - wx) +
        readRgbaSample(frame, x1, y1).alpha * wx;
    return top * (1.0f - wy) + bottom * wy;
}

ChromaAlphaSample sampleChromaAlpha(
    const K7sEngine_Frame &frame,
    const PixelFormatInfo &info,
    const ComponentLookup &chroma_lookup,
    const ComponentLookup &alpha_lookup,
    bool sample_alpha,
    const BilinearCoordinate &x,
    const BilinearCoordinate &y) {
    const auto bilinear = [&](
                             const ChromaAlphaSample &p00,
                             const ChromaAlphaSample &p10,
                             const ChromaAlphaSample &p01,
                             const ChromaAlphaSample &p11) {
        const auto top = p00.chroma_blue * (1.0f - x.weight) +
                         p10.chroma_blue * x.weight;
        const auto bottom = p01.chroma_blue * (1.0f - x.weight) +
                            p11.chroma_blue * x.weight;
        const auto top_red = p00.chroma_red * (1.0f - x.weight) +
                             p10.chroma_red * x.weight;
        const auto bottom_red = p01.chroma_red * (1.0f - x.weight) +
                               p11.chroma_red * x.weight;
        float alpha = 1.0f;
        if (sample_alpha) {
            const auto top_alpha =
                p00.alpha * (1.0f - x.weight) +
                p10.alpha * x.weight;
            const auto bottom_alpha =
                p01.alpha * (1.0f - x.weight) +
                p11.alpha * x.weight;
            alpha =
                top_alpha * (1.0f - y.weight) +
                bottom_alpha * y.weight;
        }
        return ChromaAlphaSample{
            top * (1.0f - y.weight) + bottom * y.weight,
            top_red * (1.0f - y.weight) +
                bottom_red * y.weight,
            alpha,
        };
    };
    return bilinear(
        readChromaAlphaSample(
            frame, info, chroma_lookup, alpha_lookup,
            sample_alpha, x.first, y.first),
        readChromaAlphaSample(
            frame, info, chroma_lookup, alpha_lookup,
            sample_alpha, x.second, y.first),
        readChromaAlphaSample(
            frame, info, chroma_lookup, alpha_lookup,
            sample_alpha, x.first, y.second),
        readChromaAlphaSample(
            frame, info, chroma_lookup, alpha_lookup,
            sample_alpha, x.second, y.second));
}

float readAlphaSample(
    const K7sEngine_Frame &frame,
    const PixelFormatInfo &info,
    const ComponentLookup &alpha_lookup,
    uint32_t x,
    uint32_t y) {
    if (!info.yuv || !info.alpha) {
        return 1.0f;
    }
    const uint32_t value =
        info.packed
            ? framePixel(
                  frame, 0, x, y, info.packed_bytes)[3]
            : readComponent(frame, 3, x, y, info);
    return alpha_lookup.asFloat(value);
}

float sampleAlphaAtCoordinates(
    const K7sEngine_Frame &frame,
    const PixelFormatInfo &info,
    const ComponentLookup &alpha_lookup,
    const BilinearCoordinate &x,
    const BilinearCoordinate &y) {
    const float top =
        readAlphaSample(
            frame, info, alpha_lookup, x.first, y.first) *
            (1.0f - x.weight) +
        readAlphaSample(
            frame, info, alpha_lookup, x.second, y.first) *
            x.weight;
    const float bottom =
        readAlphaSample(
            frame, info, alpha_lookup, x.first, y.second) *
            (1.0f - x.weight) +
        readAlphaSample(
            frame, info, alpha_lookup, x.second, y.second) *
            x.weight;
    return top * (1.0f - y.weight) + bottom * y.weight;
}

void buildLumaInput(
    const K7sEngine_Frame *frames,
    uint32_t frame_count,
    size_t pixel_count,
    float *input) {
    for (uint32_t frame_index = 0;
         frame_index < frame_count;
         ++frame_index) {
        const K7sEngine_Frame &frame = frames[frame_index];
        const PixelFormatInfo info =
            pixelFormatInfo(frame.pixel_format);
        if (info.yuv && !info.packed) {
            const ComponentLookup lookup = componentLookup(
                info.bits,
                frame.color_range == K7SENGINE_COLOR_RANGE_LIMITED);
            float *destination =
                input + static_cast<size_t>(frame_index) * pixel_count;
            for (uint32_t y = 0; y < frame.height; ++y) {
                const uint8_t *source =
                    frame.planes[0] +
                    static_cast<size_t>(y) *
                        static_cast<uint32_t>(frame.strides[0]);
                for (uint32_t x = 0; x < frame.width; ++x) {
                    const uint32_t value =
                        info.component_bytes == 1
                            ? source[x]
                            : readU16(source + x * 2);
                    destination[
                        static_cast<size_t>(y) * frame.width + x] =
                        lookup.asFloat(value);
                }
            }
            continue;
        }
        for (uint32_t y = 0; y < frame.height; ++y) {
            for (uint32_t x = 0; x < frame.width; ++x) {
                input[static_cast<size_t>(frame_index) * pixel_count +
                      static_cast<size_t>(y) * frame.width + x] =
                    readLumaSample(frame, x, y);
            }
        }
    }
}

void buildLumaHalfInput(
    const K7sEngine_Frame *frames,
    uint32_t frame_count,
    size_t pixel_count,
    uint16_t *input) {
    for (uint32_t frame_index = 0;
         frame_index < frame_count;
         ++frame_index) {
        const K7sEngine_Frame &frame = frames[frame_index];
        const PixelFormatInfo info =
            pixelFormatInfo(frame.pixel_format);
        if (info.yuv && !info.packed) {
            const ComponentLookup lookup = componentLookup(
                info.bits,
                frame.color_range == K7SENGINE_COLOR_RANGE_LIMITED);
            uint16_t *destination =
                input + static_cast<size_t>(frame_index) * pixel_count;
            for (uint32_t y = 0; y < frame.height; ++y) {
                const uint8_t *source =
                    frame.planes[0] +
                    static_cast<size_t>(y) *
                        static_cast<uint32_t>(frame.strides[0]);
                for (uint32_t x = 0; x < frame.width; ++x) {
                    const uint32_t value =
                        info.component_bytes == 1
                            ? source[x]
                            : readU16(source + x * 2);
                    destination[
                        static_cast<size_t>(y) * frame.width + x] =
                        lookup.asHalf(value);
                }
            }
            continue;
        }
        for (uint32_t y = 0; y < frame.height; ++y) {
            for (uint32_t x = 0; x < frame.width; ++x) {
                input[static_cast<size_t>(frame_index) * pixel_count +
                      static_cast<size_t>(y) * frame.width + x] =
                    floatToHalf(readLumaSample(frame, x, y));
            }
        }
    }
}

void buildRgbInput(
    const K7sEngine_Frame *frames,
    uint32_t frame_count,
    size_t pixel_count,
    float *input) {
    const auto &byte_to_float = byteToFloatTable();
    const auto &ten_bit_to_float = tenBitToFloatTable();
    const auto &sixteen_bit_to_float =
        sixteenBitToFloatTable();
    for (uint32_t frame_index = 0;
         frame_index < frame_count;
         ++frame_index) {
        const K7sEngine_Frame &frame = frames[frame_index];
        const PixelFormatInfo format =
            pixelFormatInfo(frame.pixel_format);
        const size_t frame_offset =
            static_cast<size_t>(frame_index) * 3 * pixel_count;
        if (format.planar_rgb) {
            for (uint32_t y = 0; y < frame.height; ++y) {
                for (int source_channel = 0;
                     source_channel < 3;
                     ++source_channel) {
                    const int output_channel =
                        source_channel == 0
                            ? 1
                            : (source_channel == 1 ? 2 : 0);
                    const uint8_t *row =
                        frame.planes[source_channel] +
                        static_cast<size_t>(y) *
                            frame.strides[source_channel];
                    for (uint32_t x = 0; x < frame.width; ++x) {
                        const size_t pixel_index =
                            static_cast<size_t>(y) *
                                frame.width +
                            x;
                        float *destination =
                            input + frame_offset +
                            static_cast<size_t>(output_channel) *
                                pixel_count +
                            pixel_index;
                        if (format.component_bytes == 1) {
                            *destination =
                                byte_to_float[row[x]];
                        } else if (format.bits == 10) {
                            *destination =
                                ten_bit_to_float[
                                    readU16(row + x * 2)];
                        } else {
                            *destination =
                                sixteen_bit_to_float[
                                    readU16(row + x * 2)];
                        }
                    }
                }
            }
            continue;
        }
        if (frame.pixel_format ==
            K7SENGINE_PIXEL_FORMAT_RGB24) {
            for (uint32_t y = 0; y < frame.height; ++y) {
                const uint8_t *row =
                    frame.planes[0] +
                    static_cast<size_t>(y) *
                        frame.strides[0];
                float *red =
                    input + frame_offset +
                    static_cast<size_t>(y) * frame.width;
                float *green = red + pixel_count;
                float *blue = red + 2 * pixel_count;
                for (uint32_t x = 0; x < frame.width; ++x) {
                    const uint8_t *pixel =
                        row + static_cast<size_t>(x) * 3;
                    red[x] = byte_to_float[pixel[0]];
                    green[x] = byte_to_float[pixel[1]];
                    blue[x] = byte_to_float[pixel[2]];
                }
            }
            continue;
        }
        for (uint32_t y = 0; y < frame.height; ++y) {
            for (uint32_t x = 0; x < frame.width; ++x) {
                const RgbaSample sample =
                    readRgbaSample(frame, x, y);
                const size_t pixel_index =
                    static_cast<size_t>(y) * frame.width + x;
                input[frame_offset + pixel_index] = sample.red;
                input[frame_offset + pixel_count + pixel_index] =
                    sample.green;
                input[frame_offset + 2 * pixel_count + pixel_index] =
                    sample.blue;
            }
        }
    }
}

void buildRgbHalfInput(
    const K7sEngine_Frame *frames,
    uint32_t frame_count,
    size_t pixel_count,
    uint16_t *input) {
    const auto &byte_to_half = byteToHalfTable();
    const auto &ten_bit_to_half = tenBitToHalfTable();
    const auto &sixteen_bit_to_half = sixteenBitToHalfTable();
    for (uint32_t frame_index = 0;
         frame_index < frame_count;
         ++frame_index) {
        const K7sEngine_Frame &frame = frames[frame_index];
        const PixelFormatInfo format =
            pixelFormatInfo(frame.pixel_format);
        const size_t frame_offset =
            static_cast<size_t>(frame_index) * 3 * pixel_count;
        if (format.planar_rgb) {
            for (uint32_t y = 0; y < frame.height; ++y) {
                const uint8_t *green =
                    frame.planes[0] +
                    static_cast<size_t>(y) * frame.strides[0];
                const uint8_t *blue =
                    frame.planes[1] +
                    static_cast<size_t>(y) * frame.strides[1];
                const uint8_t *red =
                    frame.planes[2] +
                    static_cast<size_t>(y) * frame.strides[2];
                for (uint32_t x = 0; x < frame.width; ++x) {
                    const size_t pixel_index =
                        static_cast<size_t>(y) * frame.width + x;
                    if (format.component_bytes == 1) {
                        input[frame_offset + pixel_index] =
                            byte_to_half[red[x]];
                        input[frame_offset +
                              pixel_count + pixel_index] =
                            byte_to_half[green[x]];
                        input[frame_offset +
                              2 * pixel_count + pixel_index] =
                            byte_to_half[blue[x]];
                    } else {
                        const uint16_t *lookup =
                            format.bits == 10
                                ? ten_bit_to_half.data()
                                : sixteen_bit_to_half.data();
                        input[frame_offset + pixel_index] =
                            lookup[readU16(red + x * 2)];
                        input[frame_offset +
                              pixel_count + pixel_index] =
                            lookup[readU16(green + x * 2)];
                        input[frame_offset +
                              2 * pixel_count + pixel_index] =
                            lookup[readU16(blue + x * 2)];
                    }
                }
            }
            continue;
        }
        for (uint32_t y = 0; y < frame.height; ++y) {
            if (frame.pixel_format == K7SENGINE_PIXEL_FORMAT_RGB24) {
                const uint8_t *row = frame.planes[0] +
                                     static_cast<size_t>(y) *
                                         frame.strides[0];
                for (uint32_t x = 0; x < frame.width; ++x) {
                    const uint8_t *pixel = row + static_cast<size_t>(x) * 3;
                    const size_t pixel_index =
                        static_cast<size_t>(y) * frame.width + x;
                    input[frame_offset + pixel_index] =
                        byte_to_half[pixel[0]];
                    input[frame_offset + pixel_count + pixel_index] =
                        byte_to_half[pixel[1]];
                    input[frame_offset + 2 * pixel_count + pixel_index] =
                        byte_to_half[pixel[2]];
                }
            } else {
                for (uint32_t x = 0; x < frame.width; ++x) {
                    const RgbaSample sample =
                        readRgbaSample(frame, x, y);
                    const size_t pixel_index =
                        static_cast<size_t>(y) * frame.width + x;
                    input[frame_offset + pixel_index] =
                        floatToHalf(sample.red);
                    input[frame_offset + pixel_count + pixel_index] =
                        floatToHalf(sample.green);
                    input[frame_offset + 2 * pixel_count + pixel_index] =
                        floatToHalf(sample.blue);
                }
            }
        }
    }
}

struct OutputLayout {
    bool planar;
    int plane_count;
    int component_bytes;
    size_t stride;
    size_t strides[4];
    size_t offsets[4];
    size_t byte_count;
    PixelFormatInfo format;
};

OutputLayout getOutputLayout(
    int32_t format,
    uint32_t width,
    uint32_t height) {
    OutputLayout layout{};
    const PixelFormatInfo info = pixelFormatInfo(format);
    layout.format = info;
    layout.component_bytes = info.component_bytes;
    if (!info.packed && (info.yuv || info.planar_rgb)) {
        layout.planar = true;
        layout.plane_count = info.planes;
        for (int plane = 0; plane < layout.plane_count; ++plane) {
            const int shift_x =
                plane == 0 ? 0 : info.chroma_shift_x;
            const int shift_y =
                plane == 0 ? 0 : info.chroma_shift_y;
            const uint32_t plane_width =
                (width + (1u << shift_x) - 1) >> shift_x;
            const uint32_t plane_height =
                (height + (1u << shift_y) - 1) >> shift_y;
            size_t plane_stride = 0;
            size_t plane_bytes = 0;
            if (!checkedMultiply(
                    plane_width, info.component_bytes, plane_stride) ||
                !checkedMultiply(
                    plane_stride, plane_height, plane_bytes) ||
                plane_stride > INT32_MAX ||
                plane_bytes >
                    std::numeric_limits<size_t>::max() -
                        layout.byte_count) {
                throwError("planar output is too large");
            }
            layout.offsets[plane] = layout.byte_count;
            layout.strides[plane] = plane_stride;
            layout.byte_count += plane_bytes;
        }
        layout.stride = layout.strides[0];
        return layout;
    }

    const uint32_t pixel_size = packedPixelSize(format);
    if (!pixel_size ||
        !checkedMultiply(width, pixel_size, layout.stride) ||
        !checkedMultiply(layout.stride, height, layout.byte_count) ||
        layout.stride > INT32_MAX) {
        throwError("packed output is too large");
    }
    layout.plane_count = 1;
    layout.strides[0] = layout.stride;
    layout.offsets[0] = 0;
    return layout;
}

uint32_t encodeYComponent(
    float value,
    int bits,
    int32_t color_range) {
    value = clampUnit(value);
    const uint32_t maximum = (1u << bits) - 1u;
    const float minimum =
        bits == 8 ? 16.0f : (bits == 10 ? 64.0f : 4096.0f);
    const float extent =
        bits == 8 ? 219.0f : (bits == 10 ? 876.0f : 56064.0f);
    const float encoded =
        color_range == K7SENGINE_COLOR_RANGE_LIMITED
            ? minimum + value * extent
            : value * maximum;
    return static_cast<uint32_t>(
        std::clamp(std::lround(encoded), 0L, static_cast<long>(maximum)));
}

uint32_t encodeChromaComponent(
    float value,
    int bits,
    int32_t color_range) {
    const uint32_t maximum = (1u << bits) - 1u;
    const float center =
        bits == 8 ? 128.0f : (bits == 10 ? 512.0f : 32768.0f);
    const float extent =
        bits == 8 ? 224.0f : (bits == 10 ? 896.0f : 57344.0f);
    const float encoded =
        center +
        value *
            (color_range == K7SENGINE_COLOR_RANGE_LIMITED
                 ? extent
                 : static_cast<float>(maximum));
    return static_cast<uint32_t>(
        std::clamp(std::lround(encoded), 0L, static_cast<long>(maximum)));
}

template<int Bits, bool Limited>
const std::array<uint16_t, 65536> &halfToEncodedLumaTable() {
    static const std::array<uint16_t, 65536> table = [] {
        std::array<uint16_t, 65536> result{};
        for (size_t n = 0; n < result.size(); ++n) {
            result[n] = static_cast<uint16_t>(
                encodeYComponent(
                    halfToFloat(static_cast<uint16_t>(n)),
                    Bits,
                    Limited
                        ? K7SENGINE_COLOR_RANGE_LIMITED
                        : K7SENGINE_COLOR_RANGE_FULL));
        }
        return result;
    }();
    return table;
}

const std::array<uint16_t, 65536> &halfToEncodedLumaTable(
    int bits, int32_t color_range) {
    const bool limited =
        color_range == K7SENGINE_COLOR_RANGE_LIMITED;
    switch (bits) {
    case 8:
        return limited
                   ? halfToEncodedLumaTable<8, true>()
                   : halfToEncodedLumaTable<8, false>();
    case 10:
        return limited
                   ? halfToEncodedLumaTable<10, true>()
                   : halfToEncodedLumaTable<10, false>();
    case 16:
        return limited
                   ? halfToEncodedLumaTable<16, true>()
                   : halfToEncodedLumaTable<16, false>();
    default:
        throwError("unsupported luma output bit depth");
    }
}

struct YuvaFloat {
    float y;
    float u;
    float v;
};

YuvaFloat rgbToYuvaFloat(float red, float green, float blue) {
    red = clampUnit(red);
    green = clampUnit(green);
    blue = clampUnit(blue);
    const float luma = 0.2126f * red + 0.7152f * green + 0.0722f * blue;
    return {
        luma,
        (blue - luma) / 1.8556f,
        (red - luma) / 1.5748f,
    };
}

void setOutputAllocation(
    K7sEngine_ProcessedImage *output,
    int32_t format,
    uint32_t width,
    uint32_t height,
    const OutputLayout &layout,
    uint8_t *allocation,
    uint8_t **planes) {
    output->struct_size = sizeof(*output);
    output->pixel_format = format;
    output->width = width;
    output->height = height;
    output->allocation = allocation;
    for (int plane = 0; plane < 4; ++plane) {
        output->planes[plane] = planes[plane];
        output->strides[plane] =
            plane < layout.plane_count
                ? static_cast<int32_t>(layout.strides[plane])
                : 0;
    }
}

const std::array<uint8_t, 65536> &halfToByteTable() {
    static const std::array<uint8_t, 65536> table = [] {
        std::array<uint8_t, 65536> result{};
        for (size_t n = 0; n < result.size(); ++n)
            result[n] = clampByte(
                halfToFloat(static_cast<uint16_t>(n)));
        return result;
    }();
    return table;
}

const std::array<uint16_t, 65536> &halfToTenBitTable() {
    static const std::array<uint16_t, 65536> table = [] {
        std::array<uint16_t, 65536> result{};
        for (size_t n = 0; n < result.size(); ++n) {
            result[n] = static_cast<uint16_t>(
                std::lround(
                    clampUnit(
                        halfToFloat(
                            static_cast<uint16_t>(n))) *
                    1023.0f));
        }
        return result;
    }();
    return table;
}

const std::array<uint16_t, 65536> &halfToSixteenBitTable() {
    static const std::array<uint16_t, 65536> table = [] {
        std::array<uint16_t, 65536> result{};
        for (size_t n = 0; n < result.size(); ++n) {
            result[n] = static_cast<uint16_t>(
                std::lround(
                    clampUnit(
                        halfToFloat(
                            static_cast<uint16_t>(n))) *
                    65535.0f));
        }
        return result;
    }();
    return table;
}

void encodeRgb24ProcessedImage(
    const void *tensor_data,
    ONNXTensorElementDataType tensor_type,
    uint32_t width,
    uint32_t height,
    K7sEngine_ProcessedImage *output) {
    const OutputLayout layout =
        getOutputLayout(K7SENGINE_PIXEL_FORMAT_RGB24, width, height);
    std::unique_ptr<uint8_t, decltype(&std::free)> allocation(
        static_cast<uint8_t *>(std::malloc(layout.byte_count)), &std::free);
    if (!allocation) {
        throw std::bad_alloc();
    }

    const size_t pixel_count = static_cast<size_t>(width) * height;
    uint8_t *const destination = allocation.get();
    if (tensor_type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16) {
        const auto *data =
            static_cast<const uint16_t *>(tensor_data);
        const auto &half_to_byte = halfToByteTable();
        for (size_t pixel = 0; pixel < pixel_count; ++pixel) {
            uint8_t *const packed = destination + pixel * 3;
            packed[0] = half_to_byte[data[pixel]];
            packed[1] = half_to_byte[data[pixel_count + pixel]];
            packed[2] = half_to_byte[data[2 * pixel_count + pixel]];
        }
    } else {
        const auto *data = static_cast<const float *>(tensor_data);
        size_t pixel = 0;
        for (; pixel + 4 <= pixel_count; pixel += 4) {
            int32_t red[4];
            int32_t green[4];
            int32_t blue[4];
            quantizeFloat4(data + pixel, 255, red);
            quantizeFloat4(
                data + pixel_count + pixel, 255, green);
            quantizeFloat4(
                data + 2 * pixel_count + pixel, 255, blue);
            for (int n = 0; n < 4; ++n) {
                uint8_t *const packed =
                    destination + (pixel + n) * 3;
                packed[0] = static_cast<uint8_t>(red[n]);
                packed[1] = static_cast<uint8_t>(green[n]);
                packed[2] = static_cast<uint8_t>(blue[n]);
            }
        }
        for (; pixel < pixel_count; ++pixel) {
            uint8_t *const packed = destination + pixel * 3;
            packed[0] = clampByte(data[pixel]);
            packed[1] = clampByte(data[pixel_count + pixel]);
            packed[2] = clampByte(data[2 * pixel_count + pixel]);
        }
    }

    uint8_t *planes[4] = {destination};
    setOutputAllocation(
        output, K7SENGINE_PIXEL_FORMAT_RGB24, width, height, layout,
        allocation.release(), planes);
}

void encodeGbrpProcessedImage(
    const void *tensor_data,
    ONNXTensorElementDataType tensor_type,
    uint32_t width,
    uint32_t height,
    int32_t output_format,
    K7sEngine_ProcessedImage *output) {
    const OutputLayout layout =
        getOutputLayout(output_format, width, height);
    std::unique_ptr<uint8_t, decltype(&std::free)> allocation(
        static_cast<uint8_t *>(std::malloc(layout.byte_count)), &std::free);
    if (!allocation) {
        throw std::bad_alloc();
    }

    uint8_t *planes[4] = {nullptr};
    for (int plane = 0; plane < layout.plane_count; ++plane) {
        planes[plane] = allocation.get() + layout.offsets[plane];
    }

    const size_t pixel_count = static_cast<size_t>(width) * height;
    const int destination_plane[3] = {2, 0, 1};
    const uint32_t max_planar_value =
        (1u << layout.format.bits) - 1u;
    for (int channel = 0; channel < 3; ++channel) {
        uint8_t *destination =
            planes[destination_plane[channel]];
        const size_t source_offset =
            static_cast<size_t>(channel) * pixel_count;
        if (layout.component_bytes == 1) {
            if (tensor_type ==
                ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16) {
                const auto *data =
                    static_cast<const uint16_t *>(tensor_data);
                const auto &half_to_byte = halfToByteTable();
                for (size_t pixel = 0; pixel < pixel_count; ++pixel) {
                    destination[pixel] =
                        half_to_byte[data[source_offset + pixel]];
                }
            } else {
                const auto *data =
                    static_cast<const float *>(tensor_data) +
                    source_offset;
                size_t pixel = 0;
                for (; pixel + 4 <= pixel_count; pixel += 4) {
                    int32_t values[4];
                    quantizeFloat4(
                        data + pixel, 255, values);
                    for (int n = 0; n < 4; ++n) {
                        destination[pixel + n] =
                            static_cast<uint8_t>(values[n]);
                    }
                }
                for (; pixel < pixel_count; ++pixel) {
                    destination[pixel] =
                        clampByte(data[pixel]);
                }
            }
        } else {
            const uint16_t *lookup =
                layout.format.bits == 10
                    ? halfToTenBitTable().data()
                    : halfToSixteenBitTable().data();
            if (tensor_type ==
                ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16) {
                const auto *data =
                    static_cast<const uint16_t *>(tensor_data);
                for (size_t pixel = 0;
                     pixel < pixel_count;
                     ++pixel) {
                    writeU16(
                        destination + pixel * 2,
                        lookup[data[source_offset + pixel]]);
                }
                continue;
            }
            const auto *data =
                static_cast<const float *>(tensor_data) +
                source_offset;
            size_t pixel = 0;
            for (; pixel + 4 <= pixel_count; pixel += 4) {
                int32_t values[4];
                quantizeFloat4(
                    data + pixel, max_planar_value, values);
                for (int n = 0; n < 4; ++n) {
                    writeU16(
                        destination + (pixel + n) * 2,
                        static_cast<uint16_t>(values[n]));
                }
            }
            for (; pixel < pixel_count; ++pixel) {
                writeU16(
                    destination + pixel * 2,
                    static_cast<uint16_t>(
                        std::lround(
                            clampUnit(data[pixel]) *
                            max_planar_value)));
            }
        }
    }

    setOutputAllocation(
        output, output_format, width, height, layout,
        allocation.release(), planes);
}

void encodeRgbProcessedImage(
    const void *tensor_data,
    ONNXTensorElementDataType tensor_type,
    const std::vector<int64_t> &dimensions,
    int32_t output_format,
    int32_t output_range,
    const K7sEngine_Frame &reference,
    K7sEngine_ProcessedImage *output) {
    if (dimensions.size() != 4 ||
        dimensions[0] != 1 ||
        dimensions[1] != 3) {
        throwError("RGB model output must contain three channels");
    }
    const int64_t width_value = dimensions[3];
    const int64_t height_value = dimensions[2];
    if (width_value <= 0 || width_value > UINT32_MAX ||
        height_value <= 0 || height_value > UINT32_MAX) {
        throwError("model returned an invalid RGB output shape");
    }
    const uint32_t width = static_cast<uint32_t>(width_value);
    const uint32_t height = static_cast<uint32_t>(height_value);
    if (output_format == K7SENGINE_PIXEL_FORMAT_RGB24) {
        encodeRgb24ProcessedImage(
            tensor_data, tensor_type, width, height, output);
        return;
    }
    if (output_format == K7SENGINE_PIXEL_FORMAT_GBRP8 ||
        output_format == K7SENGINE_PIXEL_FORMAT_GBRP10 ||
        output_format == K7SENGINE_PIXEL_FORMAT_GBRP16) {
        encodeGbrpProcessedImage(
            tensor_data, tensor_type, width, height,
            output_format, output);
        return;
    }
    const OutputLayout layout =
        getOutputLayout(output_format, width, height);
    std::unique_ptr<uint8_t, decltype(&std::free)> allocation(
        static_cast<uint8_t *>(std::malloc(layout.byte_count)), &std::free);
    if (!allocation) {
        throw std::bad_alloc();
    }
    uint8_t *planes[4] = {nullptr};
    if (layout.planar) {
        for (int plane = 0; plane < layout.plane_count; ++plane) {
            planes[plane] = allocation.get() + layout.offsets[plane];
        }
    } else {
        planes[0] = allocation.get();
    }

    const size_t pixel_count = static_cast<size_t>(width) * height;
    const bool reference_has_alpha =
        pixelFormatInfo(reference.pixel_format).alpha;
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const size_t tensor_index =
                static_cast<size_t>(y) * width + x;
            const float red = clampUnit(outputValue(
                tensor_data, tensor_type, tensor_index));
            const float green = clampUnit(outputValue(
                tensor_data, tensor_type, pixel_count + tensor_index));
            const float blue = clampUnit(outputValue(
                tensor_data, tensor_type,
                2 * pixel_count + tensor_index));

            if (output_format == K7SENGINE_PIXEL_FORMAT_RGB24) {
                uint8_t *pixel =
                    planes[0] + static_cast<size_t>(y) * layout.stride +
                    x * 3;
                pixel[0] = clampByte(red);
                pixel[1] = clampByte(green);
                pixel[2] = clampByte(blue);
            } else if (output_format ==
                       K7SENGINE_PIXEL_FORMAT_RGBA32) {
                const float alpha =
                    reference_has_alpha
                        ? clampUnit(sampleAlpha(
                              reference, x, y, width, height))
                        : 1.0f;
                uint8_t *pixel =
                    planes[0] + static_cast<size_t>(y) * layout.stride +
                    x * 4;
                pixel[0] = clampByte(red);
                pixel[1] = clampByte(green);
                pixel[2] = clampByte(blue);
                pixel[3] = clampByte(alpha);
            } else if (output_format ==
                       K7SENGINE_PIXEL_FORMAT_RGBA64) {
                const float alpha =
                    reference_has_alpha
                        ? clampUnit(sampleAlpha(
                              reference, x, y, width, height))
                        : 1.0f;
                uint8_t *pixel =
                    planes[0] + static_cast<size_t>(y) * layout.stride +
                    x * 8;
                writeU16(
                    pixel, static_cast<uint16_t>(
                               std::lround(red * 65535.0f)));
                writeU16(
                    pixel + 2, static_cast<uint16_t>(
                                   std::lround(green * 65535.0f)));
                writeU16(
                    pixel + 4, static_cast<uint16_t>(
                                   std::lround(blue * 65535.0f)));
                writeU16(
                    pixel + 6, static_cast<uint16_t>(
                                   std::lround(alpha * 65535.0f)));
            } else if (output_format ==
                       K7SENGINE_PIXEL_FORMAT_RGB48) {
                uint8_t *pixel =
                    planes[0] + static_cast<size_t>(y) * layout.stride +
                    x * 6;
                writeU16(
                    pixel, static_cast<uint16_t>(
                               std::lround(red * 65535.0f)));
                writeU16(
                    pixel + 2, static_cast<uint16_t>(
                                   std::lround(green * 65535.0f)));
                writeU16(
                    pixel + 4, static_cast<uint16_t>(
                                   std::lround(blue * 65535.0f)));
            } else if (output_format ==
                       K7SENGINE_PIXEL_FORMAT_YUVA32) {
                const float alpha =
                    reference_has_alpha
                        ? clampUnit(sampleAlpha(
                              reference, x, y, width, height))
                        : 1.0f;
                const YuvaFloat yuva =
                    rgbToYuvaFloat(red, green, blue);
                uint8_t *pixel =
                    planes[0] + static_cast<size_t>(y) * layout.stride +
                    x * 4;
                pixel[0] = static_cast<uint8_t>(
                    encodeYComponent(yuva.y, 8, output_range));
                pixel[1] = static_cast<uint8_t>(
                    encodeChromaComponent(yuva.u, 8, output_range));
                pixel[2] = static_cast<uint8_t>(
                    encodeChromaComponent(yuva.v, 8, output_range));
                pixel[3] = clampByte(alpha);
            } else {
                const YuvaFloat yuva =
                    rgbToYuvaFloat(red, green, blue);
                const uint32_t output_y =
                    encodeYComponent(
                        yuva.y, layout.format.bits, output_range);
                const size_t y_offset =
                    static_cast<size_t>(y) * layout.strides[0] +
                    x * layout.component_bytes;
                if (layout.component_bytes == 1) {
                    planes[0][y_offset] =
                        static_cast<uint8_t>(output_y);
                } else {
                    writeU16(
                        planes[0] + y_offset,
                        static_cast<uint16_t>(output_y));
                }
                if (layout.format.chroma_shift_x == 0 &&
                    layout.format.chroma_shift_y == 0) {
                    const uint32_t output_u =
                        encodeChromaComponent(
                            yuva.u, layout.format.bits, output_range);
                    const uint32_t output_v =
                        encodeChromaComponent(
                            yuva.v, layout.format.bits, output_range);
                    const size_t chroma_offset =
                        static_cast<size_t>(y) * layout.strides[1] +
                        x * layout.component_bytes;
                    if (layout.component_bytes == 1) {
                        planes[1][chroma_offset] =
                            static_cast<uint8_t>(output_u);
                        planes[2][chroma_offset] =
                            static_cast<uint8_t>(output_v);
                        if (layout.plane_count == 4) {
                            const float alpha =
                                reference_has_alpha
                                    ? clampUnit(sampleAlpha(
                                          reference, x, y, width, height))
                                    : 1.0f;
                            planes[3][chroma_offset] = clampByte(alpha);
                        }
                    } else {
                        writeU16(
                            planes[1] + chroma_offset,
                            static_cast<uint16_t>(output_u));
                        writeU16(
                            planes[2] + chroma_offset,
                            static_cast<uint16_t>(output_v));
                        if (layout.plane_count == 4) {
                            const float alpha =
                                reference_has_alpha
                                    ? clampUnit(sampleAlpha(
                                          reference, x, y, width, height))
                                    : 1.0f;
                            writeU16(
                                planes[3] + chroma_offset,
                                static_cast<uint16_t>(
                                    std::lround(alpha * 65535.0f)));
                        }
                    }
                }
            }
        }
    }
    if (layout.planar &&
        (layout.format.chroma_shift_x ||
         layout.format.chroma_shift_y)) {
        const uint32_t chroma_width =
            (width + (1u << layout.format.chroma_shift_x) - 1) >>
            layout.format.chroma_shift_x;
        const uint32_t chroma_height =
            (height + (1u << layout.format.chroma_shift_y) - 1) >>
            layout.format.chroma_shift_y;
        for (uint32_t cy = 0; cy < chroma_height; ++cy) {
            for (uint32_t cx = 0; cx < chroma_width; ++cx) {
                float sum_u = 0.0f;
                float sum_v = 0.0f;
                int count = 0;
                const uint32_t x_begin =
                    cx << layout.format.chroma_shift_x;
                const uint32_t y_begin =
                    cy << layout.format.chroma_shift_y;
                const uint32_t x_end =
                    std::min(
                        width,
                        x_begin +
                            (1u << layout.format.chroma_shift_x));
                const uint32_t y_end =
                    std::min(
                        height,
                        y_begin +
                            (1u << layout.format.chroma_shift_y));
                for (uint32_t y = y_begin; y < y_end; ++y) {
                    for (uint32_t x = x_begin; x < x_end; ++x) {
                        const size_t tensor_index =
                            static_cast<size_t>(y) * width + x;
                        const YuvaFloat yuva = rgbToYuvaFloat(
                            outputValue(
                                tensor_data, tensor_type, tensor_index),
                            outputValue(
                                tensor_data, tensor_type,
                                pixel_count + tensor_index),
                            outputValue(
                                tensor_data, tensor_type,
                                2 * pixel_count + tensor_index));
                        sum_u += yuva.u;
                        sum_v += yuva.v;
                        ++count;
                    }
                }
                const size_t chroma_offset =
                    static_cast<size_t>(cy) * layout.strides[1] +
                    cx * layout.component_bytes;
                const uint32_t output_u =
                    encodeChromaComponent(
                        sum_u / count, layout.format.bits,
                        output_range);
                const uint32_t output_v =
                    encodeChromaComponent(
                        sum_v / count, layout.format.bits,
                        output_range);
                if (layout.component_bytes == 1) {
                    planes[1][chroma_offset] =
                        static_cast<uint8_t>(output_u);
                    planes[2][chroma_offset] =
                        static_cast<uint8_t>(output_v);
                } else {
                    writeU16(
                        planes[1] + chroma_offset,
                        static_cast<uint16_t>(output_u));
                    writeU16(
                        planes[2] + chroma_offset,
                        static_cast<uint16_t>(output_v));
                }
            }
        }
    }

    setOutputAllocation(
        output, output_format, width, height, layout,
        allocation.release(), planes);
}

void encodeLumaProcessedImage(
    ZimgChromaScaler &chroma_scaler,
    ZimgNativeYuvScaler &native_yuv_scaler,
    const void *tensor_data,
    ONNXTensorElementDataType tensor_type,
    const std::vector<int64_t> &dimensions,
    int32_t output_format,
    int32_t output_range,
    const K7sEngine_Frame &reference,
    K7sEngine_ProcessedImage *output) {
    if (dimensions.size() != 4 ||
        dimensions[0] != 1 ||
        dimensions[1] != 1) {
        throwError("luma model output must contain one channel");
    }

    const int64_t width_value = dimensions[3];
    const int64_t height_value = dimensions[2];
    if (width_value <= 0 || width_value > UINT32_MAX ||
        height_value <= 0 || height_value > UINT32_MAX) {
        throwError("model returned an invalid luma output shape");
    }
    const uint32_t width = static_cast<uint32_t>(width_value);
    const uint32_t height = static_cast<uint32_t>(height_value);
    const OutputLayout layout =
        getOutputLayout(output_format, width, height);
    if (layout.byte_count >
        std::numeric_limits<size_t>::max() - 63) {
        throwError("luma output allocation is too large");
    }
    std::unique_ptr<uint8_t, decltype(&std::free)> allocation(
        static_cast<uint8_t *>(
            std::malloc(layout.byte_count + 63)),
        &std::free);
    if (!allocation) {
        throw std::bad_alloc();
    }
    const uintptr_t output_address =
        reinterpret_cast<uintptr_t>(allocation.get());
    uint8_t *const output_data =
        reinterpret_cast<uint8_t *>(
            (output_address + 63) &
            ~static_cast<uintptr_t>(63));
    uint8_t *planes[4] = {nullptr};
    if (layout.planar) {
        for (int plane = 0; plane < layout.plane_count; ++plane) {
            planes[plane] = output_data + layout.offsets[plane];
        }
    } else {
        planes[0] = output_data;
    }
    const bool gbrp_output =
        output_format == K7SENGINE_PIXEL_FORMAT_GBRP8 ||
        output_format == K7SENGINE_PIXEL_FORMAT_GBRP10 ||
        output_format == K7SENGINE_PIXEL_FORMAT_GBRP16;
    const uint32_t planar_rgb_max =
        (1u << layout.format.bits) - 1u;
    const PixelFormatInfo reference_info =
        pixelFormatInfo(reference.pixel_format);
    const ComponentLookup chroma_lookup =
        reference_info.yuv
            ? componentLookup(
                  reference_info.bits,
                  reference.color_range ==
                      K7SENGINE_COLOR_RANGE_LIMITED,
                  true)
            : ComponentLookup{};
    const ComponentLookup alpha_lookup =
        reference_info.yuv && reference_info.alpha
            ? componentLookup(reference_info.bits, false)
            : ComponentLookup{};
    const std::vector<BilinearCoordinate> x_coordinates =
        buildBilinearCoordinates(reference.width, width);
    const std::vector<BilinearCoordinate> y_coordinates =
        buildBilinearCoordinates(reference.height, height);
    const auto sample_reference =
        [&](const BilinearCoordinate &x,
            const BilinearCoordinate &y,
            bool sample_alpha) {
            return sampleChromaAlpha(
                reference, reference_info,
                chroma_lookup, alpha_lookup,
                sample_alpha, x, y);
        };
    const uint16_t *half_luma_lookup =
        tensor_type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16 &&
                layout.format.yuv
            ? halfToEncodedLumaTable(
                  layout.format.bits, output_range).data()
            : nullptr;
    const auto read_luma = [&](size_t tensor_index) {
        return clampUnit(
            outputValue(
                tensor_data, tensor_type, tensor_index));
    };

    const bool zimg_chroma_eligible =
        reference_info.yuv &&
        !reference_info.packed &&
        reference_info.bits == layout.format.bits &&
        reference_info.component_bytes ==
            layout.component_bytes &&
        reference.color_range == output_range &&
        width > 1 && height > 1;
    const bool reference_is_444 =
        reference_info.chroma_shift_x == 0 &&
        reference_info.chroma_shift_y == 0;
    const bool use_zimg_chroma =
        zimg_chroma_eligible &&
        layout.planar &&
        layout.format.yuv &&
        layout.plane_count >= 3 &&
        (!reference_is_444 ||
         ((static_cast<uint64_t>(
               1u << layout.format.chroma_shift_x) *
               static_cast<uint64_t>(reference.width - 1) <=
           width - 1) &&
          (static_cast<uint64_t>(
               1u << layout.format.chroma_shift_y) *
               static_cast<uint64_t>(reference.height - 1) <=
           height - 1)));
    if (use_zimg_chroma) {
        for (uint32_t y = 0; y < height; ++y) {
            const size_t tensor_offset =
                static_cast<size_t>(y) * width;
            const size_t output_offset =
                static_cast<size_t>(y) * layout.strides[0];
            if (layout.component_bytes == 1) {
                uint8_t *destination =
                    planes[0] + output_offset;
                if (half_luma_lookup) {
                    const uint16_t *source =
                        static_cast<const uint16_t *>(
                            tensor_data) +
                        tensor_offset;
                    for (uint32_t x = 0; x < width; ++x) {
                        destination[x] =
                            static_cast<uint8_t>(
                                half_luma_lookup[source[x]]);
                    }
                } else {
                    const float *source =
                        static_cast<const float *>(
                            tensor_data) +
                        tensor_offset;
                    for (uint32_t x = 0; x < width; ++x) {
                        destination[x] =
                            static_cast<uint8_t>(
                                encodeYComponent(
                                    clampUnit(source[x]),
                                    layout.format.bits,
                                    output_range));
                    }
                }
            } else {
                uint8_t *destination =
                    planes[0] + output_offset;
                if (half_luma_lookup) {
                    const uint16_t *source =
                        static_cast<const uint16_t *>(
                            tensor_data) +
                        tensor_offset;
                    for (uint32_t x = 0; x < width; ++x) {
                        writeU16(
                            destination + x * 2,
                            half_luma_lookup[source[x]]);
                    }
                } else {
                    const float *source =
                        static_cast<const float *>(
                            tensor_data) +
                        tensor_offset;
                    for (uint32_t x = 0; x < width; ++x) {
                        writeU16(
                            destination + x * 2,
                            static_cast<uint16_t>(
                                encodeYComponent(
                                    clampUnit(source[x]),
                                    layout.format.bits,
                                    output_range)));
                    }
                }
            }
            if (layout.plane_count == 4) {
                if (!reference_info.alpha) {
                    const size_t plane_bytes =
                        static_cast<size_t>(width) *
                        layout.component_bytes;
                    std::memset(
                        planes[3] +
                            static_cast<size_t>(y) *
                                layout.strides[3],
                        0xff, plane_bytes);
                } else {
                    const BilinearCoordinate &y_coordinate =
                        y_coordinates[y];
                    for (uint32_t x = 0; x < width; ++x) {
                        const float alpha =
                            sampleAlphaAtCoordinates(
                                reference, reference_info,
                                alpha_lookup,
                                x_coordinates[x], y_coordinate);
                        const size_t offset =
                            static_cast<size_t>(y) *
                                layout.strides[3] +
                            x * layout.component_bytes;
                        if (layout.component_bytes == 1) {
                            planes[3][offset] =
                                clampByte(alpha);
                        } else {
                            writeU16(
                                planes[3] + offset,
                                static_cast<uint16_t>(
                                    std::lround(
                                        clampUnit(alpha) *
                                        65535.0f)));
                        }
                    }
                }
            }
        }
        if (reference_is_444) {
            chroma_scaler.configure(
                reference.width, reference.height,
                width, height, layout.format.bits,
                layout.format.chroma_shift_x,
                layout.format.chroma_shift_y);
            chroma_scaler.resize(
                reference, planes[1],
                static_cast<ptrdiff_t>(layout.strides[1]),
                planes[2],
                static_cast<ptrdiff_t>(layout.strides[2]));
        } else {
            native_yuv_scaler.configure(
                reference.width, reference.height,
                width, height, layout.format.bits,
                reference_info.chroma_shift_x,
                reference_info.chroma_shift_y,
                layout.format.chroma_shift_x,
                layout.format.chroma_shift_y,
                reference.color_range,
                reference.chroma_location);
            native_yuv_scaler.resize(
                reference, planes[1],
                static_cast<ptrdiff_t>(layout.strides[1]),
                planes[2],
                static_cast<ptrdiff_t>(layout.strides[2]));
        }
        setOutputAllocation(
            output, output_format, width, height, layout,
            allocation.release(), planes);
        return;
    }

    const bool stage_zimg_chroma =
        zimg_chroma_eligible &&
        !use_zimg_chroma &&
        (static_cast<uint64_t>(reference.width - 1) <=
             static_cast<uint64_t>(width - 1)) &&
        (static_cast<uint64_t>(reference.height - 1) <=
             static_cast<uint64_t>(height - 1));
    if (stage_zimg_chroma) {
        if (reference_is_444) {
            chroma_scaler.configure(
                reference.width, reference.height,
                width, height, layout.format.bits, 0, 0);
            chroma_scaler.resizeToBuffers(reference);
        } else {
            native_yuv_scaler.configure(
                reference.width, reference.height,
                width, height, layout.format.bits,
                reference_info.chroma_shift_x,
                reference_info.chroma_shift_y,
                0, 0, reference.color_range,
                reference.chroma_location);
            native_yuv_scaler.resizeToBuffers(reference);
        }
    }
    const uint8_t *const staged_u =
        stage_zimg_chroma
            ? (reference_is_444
                   ? chroma_scaler.uData()
                   : native_yuv_scaler.uData())
            : nullptr;
    const uint8_t *const staged_v =
        stage_zimg_chroma
            ? (reference_is_444
                   ? chroma_scaler.vData()
                   : native_yuv_scaler.vData())
            : nullptr;
    const size_t staged_stride =
        stage_zimg_chroma
            ? (reference_is_444
                   ? chroma_scaler.alignedOutputStride()
                   : native_yuv_scaler
                         .alignedOutputStride())
            : 0;
    const auto output_reference =
        [&](uint32_t output_x, uint32_t output_y,
            bool sample_alpha) {
            if (!stage_zimg_chroma) {
                return sample_reference(
                    x_coordinates[output_x],
                    y_coordinates[output_y],
                    sample_alpha);
            }
            const int component_bytes =
                layout.component_bytes;
            const size_t offset =
                static_cast<size_t>(output_y) *
                    staged_stride +
                static_cast<size_t>(output_x) *
                    component_bytes;
            const uint32_t u =
                component_bytes == 1
                    ? staged_u[offset]
                    : readU16(
                          staged_u + offset);
            const uint32_t v =
                component_bytes == 1
                    ? staged_v[offset]
                    : readU16(
                          staged_v + offset);
            return ChromaAlphaSample{
                chroma_lookup.asFloat(u),
                chroma_lookup.asFloat(v),
                sample_alpha
                    ? sampleAlphaAtCoordinates(
                          reference, reference_info,
                          alpha_lookup,
                          x_coordinates[output_x],
                          y_coordinates[output_y])
                    : 1.0f,
            };
        };

    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const size_t tensor_index =
                static_cast<size_t>(y) * width + x;

            if (gbrp_output) {
                const float luma = read_luma(tensor_index);
                const ChromaAlphaSample chroma =
                    output_reference(x, y, false);
                const float red =
                    clampUnit(luma + 1.5748f * chroma.chroma_red);
                const float green =
                    clampUnit(
                        luma -
                        0.1873f * chroma.chroma_blue -
                        0.4681f * chroma.chroma_red);
                const float blue =
                    clampUnit(luma + 1.8556f * chroma.chroma_blue);
                const size_t offset =
                    static_cast<size_t>(y) *
                        layout.strides[0] +
                    x * layout.component_bytes;
                if (layout.component_bytes == 1) {
                    planes[2][offset] = clampByte(red);
                    planes[0][offset] = clampByte(green);
                    planes[1][offset] = clampByte(blue);
                } else {
                    writeU16(
                        planes[2] + offset,
                        static_cast<uint16_t>(
                            std::lround(red * planar_rgb_max)));
                    writeU16(
                        planes[0] + offset,
                        static_cast<uint16_t>(
                            std::lround(green * planar_rgb_max)));
                    writeU16(
                        planes[1] + offset,
                        static_cast<uint16_t>(
                            std::lround(blue * planar_rgb_max)));
                }
            } else if (output_format == K7SENGINE_PIXEL_FORMAT_RGB24 ||
                output_format == K7SENGINE_PIXEL_FORMAT_RGBA32 ||
                output_format == K7SENGINE_PIXEL_FORMAT_RGBA64 ||
                output_format == K7SENGINE_PIXEL_FORMAT_RGB48) {
                const float luma = read_luma(tensor_index);
                const bool sample_alpha =
                    layout.format.alpha &&
                    reference_info.alpha;
                const ChromaAlphaSample chroma =
                    output_reference(
                        x, y, sample_alpha);
                uint8_t *pixel =
                    planes[0] +
                    static_cast<size_t>(y) * layout.stride;
                const float red =
                    luma + 1.5748f * chroma.chroma_red;
                const float green =
                    luma -
                    0.1873f * chroma.chroma_blue -
                    0.4681f * chroma.chroma_red;
                const float blue =
                    luma + 1.8556f * chroma.chroma_blue;
                if (output_format == K7SENGINE_PIXEL_FORMAT_RGBA64) {
                    uint8_t *rgba64 = pixel + x * 8;
                    writeU16(
                        rgba64, static_cast<uint16_t>(
                                    std::lround(clampUnit(red) * 65535.0f)));
                    writeU16(
                        rgba64 + 2, static_cast<uint16_t>(
                                        std::lround(clampUnit(green) *
                                                    65535.0f)));
                    writeU16(
                        rgba64 + 4, static_cast<uint16_t>(
                                        std::lround(clampUnit(blue) *
                                                    65535.0f)));
                    writeU16(
                        rgba64 + 6, static_cast<uint16_t>(
                                        std::lround(chroma.alpha * 65535.0f)));
                } else {
                    const int pixel_size =
                        output_format ==
                                K7SENGINE_PIXEL_FORMAT_RGBA32
                            ? 4
                            : (output_format ==
                                       K7SENGINE_PIXEL_FORMAT_RGB48
                                   ? 6
                                   : 3);
                    uint8_t *rgba = pixel + x * pixel_size;
                    if (pixel_size == 6) {
                        writeU16(
                            rgba, static_cast<uint16_t>(
                                      std::lround(clampUnit(red) *
                                                  65535.0f)));
                        writeU16(
                            rgba + 2, static_cast<uint16_t>(
                                          std::lround(clampUnit(green) *
                                                      65535.0f)));
                        writeU16(
                            rgba + 4, static_cast<uint16_t>(
                                          std::lround(clampUnit(blue) *
                                                      65535.0f)));
                    } else {
                        rgba[0] = clampByte(red);
                        rgba[1] = clampByte(green);
                        rgba[2] = clampByte(blue);
                    }
                    if (pixel_size == 4) {
                        rgba[3] =
                            clampByte(chroma.alpha);
                    }
                }
            } else {
                const uint32_t output_luma =
                    half_luma_lookup
                        ? half_luma_lookup[
                              static_cast<const uint16_t *>(
                                  tensor_data)[tensor_index]]
                        : encodeYComponent(
                              read_luma(tensor_index),
                              layout.format.bits,
                              output_range);
                if (layout.planar) {
                    const size_t y_offset =
                        static_cast<size_t>(y) * layout.strides[0] +
                        x * layout.component_bytes;
                    if (layout.component_bytes == 1) {
                        planes[0][y_offset] =
                            static_cast<uint8_t>(output_luma);
                    } else {
                        writeU16(
                            planes[0] + y_offset,
                            static_cast<uint16_t>(output_luma));
                    }
                    if (layout.format.chroma_shift_x == 0 &&
                        layout.format.chroma_shift_y == 0) {
                        const ChromaAlphaSample chroma =
                            output_reference(
                                x, y,
                                layout.format.alpha &&
                                    reference_info.alpha);
                        const uint32_t output_u =
                            encodeChromaComponent(
                                chroma.chroma_blue,
                                layout.format.bits, output_range);
                        const uint32_t output_v =
                            encodeChromaComponent(
                                chroma.chroma_red,
                                layout.format.bits, output_range);
                        const size_t chroma_offset =
                            static_cast<size_t>(y) * layout.strides[1] +
                            x * layout.component_bytes;
                        if (layout.component_bytes == 1) {
                            planes[1][chroma_offset] =
                                static_cast<uint8_t>(output_u);
                            planes[2][chroma_offset] =
                                static_cast<uint8_t>(output_v);
                            if (layout.plane_count == 4) {
                                planes[3][chroma_offset] =
                                    clampByte(chroma.alpha);
                            }
                        } else {
                            writeU16(
                                planes[1] + chroma_offset,
                                static_cast<uint16_t>(output_u));
                            writeU16(
                                planes[2] + chroma_offset,
                                static_cast<uint16_t>(output_v));
                            if (layout.plane_count == 4) {
                                writeU16(
                                    planes[3] + chroma_offset,
                                    static_cast<uint16_t>(
                                        std::lround(
                                            chroma.alpha * 65535.0f)));
                            }
                        }
                    }
                } else {
                    const ChromaAlphaSample chroma =
                        output_reference(
                            x, y,
                            layout.format.alpha &&
                                reference_info.alpha);
                    const uint32_t output_u =
                        encodeChromaComponent(
                            chroma.chroma_blue,
                            layout.format.bits, output_range);
                    const uint32_t output_v =
                        encodeChromaComponent(
                            chroma.chroma_red,
                            layout.format.bits, output_range);
                    uint8_t *pixel =
                        planes[0] +
                        static_cast<size_t>(y) * layout.stride + x * 4;
                    pixel[0] = static_cast<uint8_t>(output_luma);
                    pixel[1] = static_cast<uint8_t>(output_u);
                    pixel[2] = static_cast<uint8_t>(output_v);
                    pixel[3] =
                        clampByte(chroma.alpha);
                }
            }
        }
    }
    if (layout.planar &&
        (layout.format.chroma_shift_x ||
         layout.format.chroma_shift_y)) {
        const uint32_t chroma_width =
            (width + (1u << layout.format.chroma_shift_x) - 1) >>
            layout.format.chroma_shift_x;
        const uint32_t chroma_height =
            (height + (1u << layout.format.chroma_shift_y) - 1) >>
            layout.format.chroma_shift_y;
        for (uint32_t cy = 0; cy < chroma_height; ++cy) {
            for (uint32_t cx = 0; cx < chroma_width; ++cx) {
                const uint32_t source_x =
                    std::min(
                        width - 1,
                        cx << layout.format.chroma_shift_x);
                const uint32_t source_y =
                    std::min(
                        height - 1,
                        cy << layout.format.chroma_shift_y);
                const ChromaAlphaSample chroma =
                    output_reference(
                        source_x, source_y, false);
                const size_t chroma_offset =
                    static_cast<size_t>(cy) * layout.strides[1] +
                    cx * layout.component_bytes;
                const uint32_t output_u =
                    encodeChromaComponent(
                        chroma.chroma_blue,
                        layout.format.bits, output_range);
                const uint32_t output_v =
                    encodeChromaComponent(
                        chroma.chroma_red,
                        layout.format.bits, output_range);
                if (layout.component_bytes == 1) {
                    planes[1][chroma_offset] =
                        static_cast<uint8_t>(output_u);
                    planes[2][chroma_offset] =
                        static_cast<uint8_t>(output_v);
                } else {
                    writeU16(
                        planes[1] + chroma_offset,
                        static_cast<uint16_t>(output_u));
                    writeU16(
                        planes[2] + chroma_offset,
                        static_cast<uint16_t>(output_v));
                }
            }
        }
    }
    setOutputAllocation(
        output, output_format, width, height, layout,
        allocation.release(), planes);
}

void processLumaFrames(
    K7sEngine_Session *session,
    const K7sEngine_Frame *frames,
    uint32_t frame_count,
    int32_t output_format,
    int32_t output_range,
    K7sEngine_ProcessedImage *output) {
    const K7sEngine_Frame &first = frames[0];
    if ((session->input_metadata.dimensions[3] > 0 &&
         session->input_metadata.dimensions[3] != first.width) ||
        (session->input_metadata.dimensions[2] > 0 &&
         session->input_metadata.dimensions[2] != first.height)) {
        throwError("frame size does not match the static model input");
    }

    size_t pixel_count = 0;
    size_t sample_count = 0;
    size_t input_bytes = 0;
    const bool input_is_fp16 =
        session->input_metadata.type ==
        ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16;
    if (!checkedMultiply(first.width, first.height, pixel_count) ||
        !checkedMultiply(
            pixel_count, static_cast<size_t>(session->input_channels),
            sample_count) ||
        !checkedMultiply(
            sample_count, input_is_fp16 ? sizeof(uint16_t) : sizeof(float),
            input_bytes)) {
        throwError("luma input tensor is too large");
    }

    const int64_t input_shape[] = {
        1,
        session->input_channels,
        first.height,
        first.width,
    };
    const bool using_tensor_cache =
        session->tensorCacheMatches(
            input_shape, std::size(input_shape));
    OrtValue *input_value =
        using_tensor_cache ? session->cached_input_value : nullptr;
    OrtValue *output_value =
        using_tensor_cache ? session->cached_output_value : nullptr;
    try {
        if (!using_tensor_cache) {
            session->status(
                session->api->CreateTensorAsOrtValue(
                    session->allocator, input_shape,
                    std::size(input_shape), session->input_metadata.type,
                    &input_value),
                "create luma input tensor");
        }
        void *input_buffer = nullptr;
        session->status(
            session->api->GetTensorMutableData(
                input_value, &input_buffer),
            "read luma input tensor data");
        if (input_is_fp16) {
            buildLumaHalfInput(
                frames, frame_count, pixel_count,
                static_cast<uint16_t *>(input_buffer));
        } else {
            buildLumaInput(
                frames, frame_count, pixel_count,
                static_cast<float *>(input_buffer));
        }

        const char *input_names[] = {session->input_name.c_str()};
        const char *output_names[] = {session->output_name.c_str()};
        session->status(
            session->api->Run(
                session->session, nullptr, input_names, &input_value, 1,
                output_names, 1, &output_value),
            "run luma ONNX model");

        std::vector<int64_t> output_dimensions;
        ONNXTensorElementDataType output_type =
            ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
        if (using_tensor_cache) {
            output_dimensions = session->cached_output_dimensions;
            output_type = session->cached_output_type;
        } else {
            OrtTensorTypeAndShapeInfo *output_info = nullptr;
            session->status(
                session->api->GetTensorTypeAndShape(
                    output_value, &output_info),
                "read luma output tensor");
            try {
                size_t rank = 0;
                session->status(
                    session->api->GetDimensionsCount(output_info, &rank),
                    "read luma output rank");
                output_dimensions.resize(rank);
                session->status(
                    session->api->GetDimensions(
                        output_info, output_dimensions.data(), rank),
                    "read luma output dimensions");
                session->status(
                    session->api->GetTensorElementType(
                        output_info, &output_type),
                    "read luma output element type");
            } catch (...) {
                session->api->ReleaseTensorTypeAndShapeInfo(output_info);
                throw;
            }
            session->api->ReleaseTensorTypeAndShapeInfo(output_info);
        }
        if (output_type != session->output_metadata.type ||
            (output_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT &&
             output_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16)) {
            throwError("luma model output tensor type changed during inference");
        }
        void *output_data = nullptr;
        session->status(
            session->api->GetTensorMutableData(
                output_value, &output_data),
            "read luma output tensor data");
        encodeLumaProcessedImage(
            session->luma_chroma_scaler,
            session->luma_native_yuv_scaler,
            output_data, output_type, output_dimensions, output_format,
            output_range, frames[frame_count / 2], output);
        if (!using_tensor_cache) {
            session->releaseTensorCache();
            session->cached_input_value = input_value;
            session->cached_output_value = output_value;
            session->cached_input_dimensions.assign(
                input_shape, input_shape + std::size(input_shape));
            session->cached_output_dimensions =
                std::move(output_dimensions);
            session->cached_output_type = output_type;
            input_value = nullptr;
            output_value = nullptr;
        }
    } catch (...) {
        if (using_tensor_cache) {
            session->releaseTensorCache();
        } else {
            if (output_value) {
                session->api->ReleaseValue(output_value);
            }
            if (input_value) {
                session->api->ReleaseValue(input_value);
            }
        }
        throw;
    }
}

void processRgbFrames(
    K7sEngine_Session *session,
    const K7sEngine_Frame *frames,
    uint32_t frame_count,
    int32_t output_format,
    int32_t output_range,
    K7sEngine_ProcessedImage *output) {
    const K7sEngine_Frame &first = frames[0];
    if ((session->input_metadata.dimensions[3] > 0 &&
         session->input_metadata.dimensions[3] != first.width) ||
        (session->input_metadata.dimensions[2] > 0 &&
         session->input_metadata.dimensions[2] != first.height)) {
        throwError("frame size does not match the static model input");
    }

    size_t pixel_count = 0;
    size_t sample_count = 0;
    size_t input_bytes = 0;
    const bool input_is_fp16 =
        session->input_metadata.type ==
        ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16;
    if (!checkedMultiply(first.width, first.height, pixel_count) ||
        !checkedMultiply(
            pixel_count, static_cast<size_t>(session->input_channels),
            sample_count) ||
        !checkedMultiply(
            sample_count, input_is_fp16 ? sizeof(uint16_t) : sizeof(float),
            input_bytes)) {
        throwError("RGB input tensor is too large");
    }
    const int64_t input_shape[] = {
        1,
        session->input_channels,
        first.height,
        first.width,
    };
    const bool using_tensor_cache =
        session->tensorCacheMatches(
            input_shape, std::size(input_shape));
    OrtValue *input_value =
        using_tensor_cache ? session->cached_input_value : nullptr;
    OrtValue *output_value =
        using_tensor_cache ? session->cached_output_value : nullptr;
    try {
        if (!using_tensor_cache) {
            session->status(
                session->api->CreateTensorAsOrtValue(
                    session->allocator, input_shape,
                    std::size(input_shape), session->input_metadata.type,
                    &input_value),
                "create RGB input tensor");
        }
        void *input_buffer = nullptr;
        session->status(
            session->api->GetTensorMutableData(
                input_value, &input_buffer),
            "read RGB input tensor data");
        const size_t reusable_frames =
            using_tensor_cache
                ? session->reusableInputFramePrefix(
                      frames, frame_count)
                : 0;
        const size_t samples_per_frame =
            static_cast<size_t>(session->output_channels) *
            pixel_count;
        if (reusable_frames) {
            const size_t component_bytes =
                input_is_fp16 ? sizeof(uint16_t) : sizeof(float);
            std::memmove(
                input_buffer,
                static_cast<uint8_t *>(input_buffer) +
                    (frame_count - reusable_frames) *
                        samples_per_frame * component_bytes,
                reusable_frames *
                    samples_per_frame * component_bytes);
        }
        if (input_is_fp16) {
            buildRgbHalfInput(
                frames + reusable_frames,
                frame_count -
                    static_cast<uint32_t>(reusable_frames),
                pixel_count,
                static_cast<uint16_t *>(input_buffer) +
                    reusable_frames * samples_per_frame);
        } else {
            buildRgbInput(
                frames + reusable_frames,
                frame_count -
                    static_cast<uint32_t>(reusable_frames),
                pixel_count,
                static_cast<float *>(input_buffer) +
                    reusable_frames * samples_per_frame);
        }

        const char *input_names[] = {session->input_name.c_str()};
        const char *output_names[] = {session->output_name.c_str()};
        session->status(
            session->api->Run(
                session->session, nullptr, input_names, &input_value, 1,
                output_names, 1, &output_value),
            "run RGB ONNX model");

        std::vector<int64_t> output_dimensions;
        ONNXTensorElementDataType output_type =
            ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
        if (using_tensor_cache) {
            output_dimensions = session->cached_output_dimensions;
            output_type = session->cached_output_type;
        } else {
            OrtTensorTypeAndShapeInfo *output_info = nullptr;
            session->status(
                session->api->GetTensorTypeAndShape(
                    output_value, &output_info),
                "read RGB output tensor");
            try {
                size_t rank = 0;
                session->status(
                    session->api->GetDimensionsCount(output_info, &rank),
                    "read RGB output rank");
                output_dimensions.resize(rank);
                session->status(
                    session->api->GetDimensions(
                        output_info, output_dimensions.data(), rank),
                    "read RGB output dimensions");
                session->status(
                    session->api->GetTensorElementType(
                        output_info, &output_type),
                    "read RGB output element type");
            } catch (...) {
                session->api->ReleaseTensorTypeAndShapeInfo(output_info);
                throw;
            }
            session->api->ReleaseTensorTypeAndShapeInfo(output_info);
        }
        if (output_type != session->output_metadata.type ||
            (output_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT &&
             output_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16)) {
            throwError("RGB model output tensor type changed during inference");
        }
        void *output_data = nullptr;
        session->status(
            session->api->GetTensorMutableData(
                output_value, &output_data),
            "read RGB output tensor data");
        encodeRgbProcessedImage(
            output_data, output_type, output_dimensions, output_format,
            output_range, frames[frame_count / 2], output);
        if (!using_tensor_cache) {
            session->releaseTensorCache();
            session->cached_input_value = input_value;
            session->cached_output_value = output_value;
            session->cached_input_dimensions.assign(
                input_shape, input_shape + std::size(input_shape));
            session->cached_output_dimensions =
                std::move(output_dimensions);
            session->cached_output_type = output_type;
            input_value = nullptr;
            output_value = nullptr;
        }
        session->cacheInputFrames(frames, frame_count);
    } catch (...) {
        if (using_tensor_cache) {
            session->releaseTensorCache();
        } else {
            if (output_value) {
                session->api->ReleaseValue(output_value);
            }
            if (input_value) {
                session->api->ReleaseValue(input_value);
            }
        }
        throw;
    }
}

}  // namespace

K7SENGINE_API int K7sEngine_Process(
    K7sEngine_Session *session,
    const K7sEngine_Frame *frames,
    uint32_t frame_count,
    const K7sEngine_OutputOptions *output_options,
    K7sEngine_ProcessedImage *output) {
    clearError();
    if (!output) {
        return setError("output pointer is null",
                        K7SENGINE_INVALID_ARGUMENT);
    }
    if (output->struct_size != sizeof(*output)) {
        return setError(
            "processed output ABI size does not match",
            K7SENGINE_ABI_MISMATCH);
    }
    std::memset(output, 0, sizeof(*output));
    output->struct_size = sizeof(*output);
    if (!session || !frames || !output_options) {
        return setError(
            "session, frames, or output options pointer is null",
            K7SENGINE_INVALID_ARGUMENT);
    }
    if (output_options->struct_size != sizeof(*output_options)) {
        return setError(
            "output options ABI size does not match",
            K7SENGINE_ABI_MISMATCH);
    }
    if (!supportedPixelFormat(output_options->pixel_format)) {
        return setError(
            "output pixel format is not supported",
            K7SENGINE_INVALID_ARGUMENT);
    }
    if (output_options->quality_mode != K7SENGINE_QUALITY_AUTO &&
        output_options->quality_mode != K7SENGINE_QUALITY_STANDARD &&
        output_options->quality_mode != K7SENGINE_QUALITY_HIGH &&
        output_options->quality_mode != K7SENGINE_QUALITY_EFFICIENT) {
        return setError(
            "quality mode is not supported",
            K7SENGINE_INVALID_ARGUMENT);
    }
    if (output_options->color_range != K7SENGINE_COLOR_RANGE_UNKNOWN &&
        output_options->color_range != K7SENGINE_COLOR_RANGE_FULL &&
        output_options->color_range != K7SENGINE_COLOR_RANGE_LIMITED) {
        return setError(
            "output color range is not supported",
            K7SENGINE_INVALID_ARGUMENT);
    }
    if (frame_count == 0) {
        return setError(
            "generic frame count is zero",
            K7SENGINE_INVALID_ARGUMENT);
    }
    if (frame_count != static_cast<uint32_t>(session->temporal_frames)) {
        return setError(
            "frame count does not match the model temporal window",
            K7SENGINE_INVALID_ARGUMENT);
    }

    for (uint32_t index = 0; index < frame_count; ++index) {
        if (!validateFrame(frames[index])) {
            return setError(
                "a generic input frame is invalid",
                K7SENGINE_INVALID_ARGUMENT);
        }
        if (index > 0 &&
            (frames[index].pixel_format != frames[0].pixel_format ||
             frames[index].width != frames[0].width ||
             frames[index].height != frames[0].height)) {
            return setError(
                "generic temporal frames have mismatched formats or dimensions",
                K7SENGINE_INVALID_ARGUMENT);
        }
    }

    std::lock_guard<std::mutex> run_lock(session->run_mutex);
    session->ensureDmlSession(
        frames[0].width, frames[0].height);

    if (session->output_channels == 1) {
        try {
            processLumaFrames(
                session, frames, frame_count,
                output_options->pixel_format,
                output_options->color_range, output);
            return K7SENGINE_OK;
        } catch (const std::bad_alloc &error) {
            K7sEngine_FreeProcessedImage(output);
            return setError(error, K7SENGINE_OUT_OF_MEMORY);
        } catch (const std::exception &error) {
            K7sEngine_FreeProcessedImage(output);
            return setError(error, K7SENGINE_RUNTIME_ERROR);
        }
    }

    try {
        processRgbFrames(
            session, frames, frame_count,
            output_options->pixel_format,
            output_options->color_range, output);
        return K7SENGINE_OK;
    } catch (const std::bad_alloc &error) {
        K7sEngine_FreeProcessedImage(output);
        return setError(error, K7SENGINE_OUT_OF_MEMORY);
    } catch (const std::exception &error) {
        K7sEngine_FreeProcessedImage(output);
        return setError(error, K7SENGINE_RUNTIME_ERROR);
    }
}

K7SENGINE_API void K7sEngine_FreeProcessedImage(
    K7sEngine_ProcessedImage *image) {
    if (!image) {
        return;
    }
    std::free(image->allocation);
    std::memset(image, 0, sizeof(*image));
}

