#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include "k7sengine/k7sengine.h"

#include "onnxruntime_c_api.h"
#include "onnxruntime_run_options_config_keys.h"
#include "dml_provider_factory.h"
#include <zimg.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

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

std::string wideToUtf8(const std::wstring &value) {
    if (value.empty()) {
        return {};
    }
    const int length = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0,
        nullptr, nullptr);
    if (length <= 0) {
        throwError("path cannot be converted to UTF-8");
    }
    std::string result(static_cast<size_t>(length), '\0');
    if (WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
            static_cast<int>(value.size()), result.data(),
            length, nullptr, nullptr) != length) {
        throwError("failed to convert path to UTF-8");
    }
    return result;
}

ModuleHandle loadModule(const std::wstring &path) {
    return LoadLibraryExW(
        path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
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

std::wstring moduleFileDirectory(ModuleHandle module) {
    if (!module) {
        return {};
    }
    std::vector<wchar_t> path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(
            module, path.data(),
            static_cast<DWORD>(path.size()));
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

std::wstring absolutePath(const std::wstring &path) {
    return std::filesystem::absolute(path).lexically_normal().wstring();
}

std::wstring pathDirectory(const std::wstring &path) {
    return std::filesystem::path(path).parent_path().wstring();
}

std::wstring environmentVariable(const wchar_t *name) {
    const DWORD length = GetEnvironmentVariableW(
        name, nullptr, 0);
    if (length == 0) {
        return {};
    }
    std::wstring result(
        static_cast<size_t>(length), L'\0');
    const DWORD written = GetEnvironmentVariableW(
        name, result.data(), length);
    if (written == 0) {
        return {};
    }
    result.resize(written);
    return result;
}

uint64_t pathHash(const std::wstring &path) {
    uint64_t hash = 14695981039346656037ull;
    for (wchar_t character : path) {
        if (character >= L'A' && character <= L'Z') {
            character += L'a' - L'A';
        }
        hash ^= static_cast<uint8_t>(character);
        hash *= 1099511628211ull;
        hash ^=
            static_cast<uint8_t>(
                static_cast<uint16_t>(character) >> 8);
        hash *= 1099511628211ull;
    }
    return hash;
}

DLL_DIRECTORY_COOKIE addDllDirectory(const std::wstring &directory) {
    if (directory.empty()) {
        return nullptr;
    }
    return AddDllDirectory(absolutePath(directory).c_str());
}

ModuleHandle loadModuleFromPath(
    const std::wstring &name,
    std::vector<DLL_DIRECTORY_COOKIE> &cookies) {
    DWORD length = GetEnvironmentVariableW(L"PATH", nullptr, 0);
    if (length == 0) {
        return nullptr;
    }
    std::wstring path_value(
        static_cast<size_t>(length), L'\0');
    length = GetEnvironmentVariableW(
        L"PATH", path_value.data(), length);
    if (length == 0) {
        return nullptr;
    }
    path_value.resize(length);

    size_t start = 0;
    while (start <= path_value.size()) {
        const size_t end = path_value.find(L';', start);
        std::wstring directory = path_value.substr(
            start, end == std::wstring::npos
                       ? std::wstring::npos
                       : end - start);
        start = end == std::wstring::npos
                    ? path_value.size() + 1
                    : end + 1;
        if (directory.empty()) {
            continue;
        }
        const std::wstring candidate =
            (std::filesystem::path(directory) / name).wstring();
        if (GetFileAttributesW(candidate.c_str()) ==
            INVALID_FILE_ATTRIBUTES) {
            continue;
        }
        const auto cookie = addDllDirectory(directory);
        ModuleHandle module = loadModule(candidate);
        if (module) {
            if (cookie) {
                cookies.push_back(cookie);
            }
            return module;
        }
        if (cookie) {
            RemoveDllDirectory(cookie);
        }
    }
    return nullptr;
}

using CudaStreamCreateWithFlags =
    int (*)(void **, unsigned int);
using CudaStreamDestroy = int (*)(void *);
using CudaMemcpyAsync =
    int (*)(void *, const void *, size_t, int, void *);
using CudaStreamSynchronize = int (*)(void *);
using CudaSetDevice = int (*)(int);

constexpr unsigned int cuda_stream_non_blocking = 1;
constexpr int cuda_memcpy_host_to_device = 1;
constexpr int cuda_memcpy_device_to_host = 2;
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

ModuleHandle loadRuntime(
    const char *runtime_path
#ifdef _WIN32
    ,
    std::vector<DLL_DIRECTORY_COOKIE> &cookies
#endif
) {
#ifdef _WIN32
    if (runtime_path && runtime_path[0]) {
        const std::wstring candidate =
            absolutePath(utf8ToWide(runtime_path));
        const auto cookie =
            addDllDirectory(pathDirectory(candidate));
        ModuleHandle module = loadModule(candidate);
        if (module) {
            if (cookie) {
                cookies.push_back(cookie);
            }
            const std::wstring engine_directory =
                moduleDirectory();
            if (!engine_directory.empty() &&
                std::filesystem::path(engine_directory) !=
                    std::filesystem::path(
                        pathDirectory(candidate))) {
                if (const auto fallback =
                        addDllDirectory(engine_directory)) {
                    cookies.push_back(fallback);
                }
            }
            return module;
        }
        if (cookie) {
            RemoveDllDirectory(cookie);
        }
    }

    const std::wstring directory = moduleDirectory();
    if (!directory.empty()) {
        const std::wstring sibling =
            (std::filesystem::path(directory) / L"onnxruntime.dll").wstring();
        const auto cookie = addDllDirectory(directory);
        if (ModuleHandle module = loadModule(sibling)) {
            if (cookie) {
                cookies.push_back(cookie);
            }
            return module;
        }
        if (cookie) {
            RemoveDllDirectory(cookie);
        }
    }
    const auto engine_dependency_cookie =
        directory.empty() ? nullptr : addDllDirectory(directory);
    ModuleHandle module = loadModuleFromPath(
        L"onnxruntime.dll", cookies);
    if (!module && engine_dependency_cookie) {
        RemoveDllDirectory(engine_dependency_cookie);
    } else if (engine_dependency_cookie) {
        cookies.insert(
            cookies.begin(), engine_dependency_cookie);
    }
    return module;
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

struct ZimgFormatKey {
    uint32_t width = 0;
    uint32_t height = 0;
    int pixel_type = 0;
    unsigned subsample_w = 0;
    unsigned subsample_h = 0;
    int color_family = 0;
    int matrix_coefficients = 0;
    int transfer_characteristics = 0;
    int color_primaries = 0;
    unsigned depth = 0;
    int pixel_range = 0;
    int chroma_location = 0;
    int alpha = 0;

    static ZimgFormatKey from(
        const zimg_image_format &format) {
        return {
            format.width,
            format.height,
            static_cast<int>(format.pixel_type),
            format.subsample_w,
            format.subsample_h,
            static_cast<int>(format.color_family),
            static_cast<int>(format.matrix_coefficients),
            static_cast<int>(format.transfer_characteristics),
            static_cast<int>(format.color_primaries),
            format.depth,
            static_cast<int>(format.pixel_range),
            static_cast<int>(format.chroma_location),
            static_cast<int>(format.alpha),
        };
    }

    bool operator==(const ZimgFormatKey &) const = default;
};

struct ZimgConversionKey {
    ZimgFormatKey source;
    ZimgFormatKey destination;

    bool operator==(const ZimgConversionKey &) const = default;
};

struct ZimgConverter {
    zimg_filter_graph *graph = nullptr;
    ZimgConversionKey key{};
    AlignedBuffer temporary;

    ~ZimgConverter() {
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

    void configure(
        const zimg_image_format &source,
        const zimg_image_format &destination) {
        const ZimgConversionKey new_key{
            ZimgFormatKey::from(source),
            ZimgFormatKey::from(destination),
        };
        if (graph && key == new_key) {
            return;
        }

        zimg_graph_builder_params parameters{};
        zimg_graph_builder_params_default(
            &parameters, ZIMG_API_VERSION);
        parameters.resample_filter =
            ZIMG_RESIZE_BILINEAR;
        parameters.resample_filter_uv =
            ZIMG_RESIZE_BILINEAR;
        parameters.dither_type = ZIMG_DITHER_NONE;

        std::unique_ptr<
            zimg_filter_graph,
            decltype(&zimg_filter_graph_free)>
            new_graph(
                zimg_filter_graph_build(
                    &source, &destination, &parameters),
                zimg_filter_graph_free);
        if (!new_graph) {
            fail("create zimg conversion graph");
        }
        size_t temporary_size = 0;
        if (zimg_filter_graph_get_tmp_size(
                new_graph.get(), &temporary_size)) {
            fail("read zimg temporary size");
        }
        temporary.resize(temporary_size);

        zimg_filter_graph_free(graph);
        graph = new_graph.release();
        key = new_key;
    }

    void convert(
        const zimg_image_buffer_const &source,
        zimg_image_buffer &destination) {
        if (!graph) {
            throwError("zimg conversion graph is not configured");
        }
        if (zimg_filter_graph_process(
                graph, &source, &destination,
                temporary.data(),
                nullptr, nullptr, nullptr, nullptr)) {
            fail("process zimg conversion graph");
        }
    }
};

struct ZimgPlaneStorage {
    std::array<AlignedBuffer, 4> buffers;
    std::array<void *, 4> planes{};
    std::array<ptrdiff_t, 4> strides{};

    static int componentBytes(
        zimg_pixel_type_e pixel_type) {
        switch (pixel_type) {
        case ZIMG_PIXEL_BYTE:
            return 1;
        case ZIMG_PIXEL_WORD:
        case ZIMG_PIXEL_HALF:
            return 2;
        case ZIMG_PIXEL_FLOAT:
            return 4;
        default:
            throwError("unsupported zimg pixel type");
        }
    }

    static int planeCount(
        const zimg_image_format &format) {
        if (format.color_family == ZIMG_COLOR_GREY) {
            return format.alpha == ZIMG_ALPHA_NONE ? 1 : 4;
        }
        return format.alpha == ZIMG_ALPHA_NONE ? 3 : 4;
    }

    static uint32_t planeWidth(
        const zimg_image_format &format, int plane) {
        return plane == 1 || plane == 2
                   ? ((format.width +
                       (1u << format.subsample_w) - 1) >>
                      format.subsample_w)
                   : format.width;
    }

    static uint32_t planeHeight(
        const zimg_image_format &format, int plane) {
        return plane == 1 || plane == 2
                   ? ((format.height +
                       (1u << format.subsample_h) - 1) >>
                      format.subsample_h)
                   : format.height;
    }

    void allocate(const zimg_image_format &format) {
        const int component_bytes =
            componentBytes(format.pixel_type);
        const int count = planeCount(format);
        for (int plane = 0; plane < count; ++plane) {
            const uint32_t width =
                planeWidth(format, plane);
            const uint32_t height =
                planeHeight(format, plane);
            if (component_bytes <= 0 ||
                width >
                    std::numeric_limits<size_t>::max() /
                        component_bytes) {
                throwError("zimg plane stride is too large");
            }
            const size_t natural_stride =
                static_cast<size_t>(width) *
                component_bytes;
            if (natural_stride >
                    std::numeric_limits<size_t>::max() - 63) {
                throwError("zimg plane stride is too large");
            }
            const size_t stride =
                (natural_stride + 63) & ~size_t{63};
            if (stride >
                std::numeric_limits<size_t>::max() /
                    height) {
                throwError("zimg plane is too large");
            }
            const size_t byte_count =
                stride * height;
            buffers[plane].resize(byte_count);
            planes[plane] = buffers[plane].data();
            strides[plane] =
                static_cast<ptrdiff_t>(stride);
        }
    }

    zimg_image_buffer_const readable() const {
        zimg_image_buffer_const result{};
        result.version = ZIMG_API_VERSION;
        for (int plane = 0; plane < 4; ++plane) {
            result.plane[plane].data = planes[plane];
            result.plane[plane].stride = strides[plane];
            result.plane[plane].mask = ZIMG_BUFFER_MAX;
        }
        return result;
    }

    zimg_image_buffer writable() const {
        zimg_image_buffer result{};
        result.version = ZIMG_API_VERSION;
        for (int plane = 0; plane < 4; ++plane) {
            result.plane[plane].data = planes[plane];
            result.plane[plane].stride = strides[plane];
            result.plane[plane].mask = ZIMG_BUFFER_MAX;
        }
        return result;
    }
};

struct ZimgExternalFormat {
    bool packed = false;
    bool yuv = false;
    bool alpha = false;
    int bits = 0;
    int component_bytes = 0;
    int packed_bytes = 0;
    int subsample_w = 0;
    int subsample_h = 0;
    std::array<int, 4> external_plane{-1, -1, -1, -1};
};

ZimgExternalFormat zimgExternalFormat(int32_t format) {
    ZimgExternalFormat result;
    switch (format) {
    case K7SENGINE_PIXEL_FORMAT_RGB24:
        return {
            true, false, false, 8, 1, 3, 0, 0,
            {0, 0, 0, -1},
        };
    case K7SENGINE_PIXEL_FORMAT_RGB48:
        return {
            true, false, false, 16, 2, 6, 0, 0,
            {0, 0, 0, -1},
        };
    case K7SENGINE_PIXEL_FORMAT_RGBA32:
        return {
            true, false, true, 8, 1, 4, 0, 0,
            {0, 0, 0, 0},
        };
    case K7SENGINE_PIXEL_FORMAT_RGBA64:
        return {
            true, false, true, 16, 2, 8, 0, 0,
            {0, 0, 0, 0},
        };
    case K7SENGINE_PIXEL_FORMAT_YUVA32:
        return {
            true, true, true, 8, 1, 4, 0, 0,
            {0, 0, 0, 0},
        };
    case K7SENGINE_PIXEL_FORMAT_GBRP8:
        return {
            false, false, false, 8, 1, 0, 0, 0,
            {2, 0, 1, -1},
        };
    case K7SENGINE_PIXEL_FORMAT_GBRP10:
        return {
            false, false, false, 10, 2, 0, 0, 0,
            {2, 0, 1, -1},
        };
    case K7SENGINE_PIXEL_FORMAT_GBRP16:
        return {
            false, false, false, 16, 2, 0, 0, 0,
            {2, 0, 1, -1},
        };
    case K7SENGINE_PIXEL_FORMAT_YUVA444P8:
        return {
            false, true, true, 8, 1, 0, 0, 0,
            {0, 1, 2, 3},
        };
    case K7SENGINE_PIXEL_FORMAT_YUVA444P16:
        return {
            false, true, true, 16, 2, 0, 0, 0,
            {0, 1, 2, 3},
        };
    case K7SENGINE_PIXEL_FORMAT_YUV444P8:
    case K7SENGINE_PIXEL_FORMAT_YUV444P10:
    case K7SENGINE_PIXEL_FORMAT_YUV444P16:
        result.yuv = true;
        result.bits =
            format == K7SENGINE_PIXEL_FORMAT_YUV444P8
                ? 8
                : (format ==
                           K7SENGINE_PIXEL_FORMAT_YUV444P10
                       ? 10
                       : 16);
        result.component_bytes = result.bits == 8 ? 1 : 2;
        result.external_plane = {0, 1, 2, -1};
        return result;
    case K7SENGINE_PIXEL_FORMAT_YUV420P8:
    case K7SENGINE_PIXEL_FORMAT_YUV420P10:
    case K7SENGINE_PIXEL_FORMAT_YUV420P16:
        result.yuv = true;
        result.subsample_w = 1;
        result.subsample_h = 1;
        result.bits =
            format == K7SENGINE_PIXEL_FORMAT_YUV420P8
                ? 8
                : (format ==
                           K7SENGINE_PIXEL_FORMAT_YUV420P10
                       ? 10
                       : 16);
        result.component_bytes = result.bits == 8 ? 1 : 2;
        result.external_plane = {0, 1, 2, -1};
        return result;
    case K7SENGINE_PIXEL_FORMAT_YUV422P8:
    case K7SENGINE_PIXEL_FORMAT_YUV422P10:
    case K7SENGINE_PIXEL_FORMAT_YUV422P16:
        result.yuv = true;
        result.subsample_w = 1;
        result.bits =
            format == K7SENGINE_PIXEL_FORMAT_YUV422P8
                ? 8
                : (format ==
                           K7SENGINE_PIXEL_FORMAT_YUV422P10
                       ? 10
                       : 16);
        result.component_bytes = result.bits == 8 ? 1 : 2;
        result.external_plane = {0, 1, 2, -1};
        return result;
    default:
        throwError("unsupported pixel format for zimg");
    }
}

zimg_chroma_location_e zimgChromaLocation(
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
    default:
        return ZIMG_CHROMA_LEFT;
    }
}

zimg_image_format makeZimgExternalFormat(
    int32_t pixel_format,
    uint32_t width,
    uint32_t height,
    int32_t color_range,
    int32_t chroma_location) {
    const ZimgExternalFormat spec =
        zimgExternalFormat(pixel_format);
    zimg_image_format format{};
    zimg_image_format_default(
        &format, ZIMG_API_VERSION);
    format.width = width;
    format.height = height;
    format.pixel_type =
        spec.bits == 8
            ? ZIMG_PIXEL_BYTE
            : ZIMG_PIXEL_WORD;
    format.subsample_w =
        static_cast<unsigned>(spec.subsample_w);
    format.subsample_h =
        static_cast<unsigned>(spec.subsample_h);
    format.color_family =
        spec.yuv ? ZIMG_COLOR_YUV : ZIMG_COLOR_RGB;
    format.matrix_coefficients =
        spec.yuv ? ZIMG_MATRIX_BT709 : ZIMG_MATRIX_RGB;
    format.transfer_characteristics =
        ZIMG_TRANSFER_BT709;
    format.color_primaries =
        ZIMG_PRIMARIES_BT709;
    format.depth = static_cast<unsigned>(spec.bits);
    format.pixel_range =
        spec.yuv &&
                color_range ==
                    K7SENGINE_COLOR_RANGE_LIMITED
            ? ZIMG_RANGE_LIMITED
            : ZIMG_RANGE_FULL;
    format.chroma_location =
        zimgChromaLocation(chroma_location);
    if (spec.alpha) {
        format.alpha = ZIMG_ALPHA_STRAIGHT;
    }
    return format;
}

zimg_image_format makeZimgTensorFormat(
    int channels,
    ONNXTensorElementDataType tensor_type,
    uint32_t width,
    uint32_t height,
    bool yuv = false,
    bool alpha = false) {
    zimg_image_format format{};
    zimg_image_format_default(
        &format, ZIMG_API_VERSION);
    format.width = width;
    format.height = height;
    format.pixel_type =
        tensor_type ==
                ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16
            ? ZIMG_PIXEL_HALF
            : ZIMG_PIXEL_FLOAT;
    format.subsample_w = 0;
    format.subsample_h = 0;
    format.color_family =
        yuv
            ? ZIMG_COLOR_YUV
            : (channels == 1
                   ? ZIMG_COLOR_GREY
                   : ZIMG_COLOR_RGB);
    format.matrix_coefficients =
        yuv || channels == 1
            ? ZIMG_MATRIX_BT709
            : ZIMG_MATRIX_RGB;
    format.transfer_characteristics =
        ZIMG_TRANSFER_BT709;
    format.color_primaries =
        ZIMG_PRIMARIES_BT709;
    format.depth =
        format.pixel_type == ZIMG_PIXEL_HALF ? 16 : 32;
    format.pixel_range = ZIMG_RANGE_FULL;
    format.chroma_location = ZIMG_CHROMA_CENTER;
    if (alpha) {
        format.alpha = ZIMG_ALPHA_STRAIGHT;
    }
    return format;
}

bool zimgBufferAligned(
    const void *data, ptrdiff_t stride) {
    return (reinterpret_cast<uintptr_t>(data) & 63) == 0 &&
           (stride & 63) == 0;
}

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
#ifdef _WIN32
    ModuleHandle cuda_runtime = nullptr;
#endif
    const OrtApi *api = nullptr;
    OrtEnv *env = nullptr;
    OrtSessionOptions *session_options = nullptr;
    OrtSession *session = nullptr;
    OrtMemoryInfo *memory_info = nullptr;
    OrtAllocator *allocator = nullptr;
    OrtMemoryInfo *tensor_memory_info = nullptr;
    OrtAllocator *tensor_allocator = nullptr;
    OrtMemoryInfo *device_tensor_memory_info = nullptr;
    OrtAllocator *device_tensor_allocator = nullptr;
    OrtValue *cached_input_value = nullptr;
    OrtValue *cached_output_value = nullptr;
    OrtValue *cached_device_input_value = nullptr;
    OrtValue *cached_device_output_value = nullptr;
    OrtRunOptions *run_options = nullptr;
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
    std::string tensor_rt_log_path;
    std::ofstream tensor_rt_log;
    K7sEngine_ProgressCallback progress_callback = nullptr;
    void *progress_user_data = nullptr;
    std::mutex tensor_rt_log_mutex;
    inline static std::mutex ort_log_router_mutex;
    inline static std::vector<K7sEngine_Session *> active_ort_log_sessions;
    TensorMetadata input_metadata;
    TensorMetadata output_metadata;
    int32_t backend = K7SENGINE_BACKEND_DML;
    int32_t device_id = 0;
    int32_t thread_count = 1;
    const OrtDmlApi *dml_api = nullptr;
    int32_t input_channels = 0;
    int32_t output_channels = 0;
    int32_t temporal_frames = 0;
    ZimgConverter image_to_tensor_converter;
    ZimgConverter tensor_to_image_converter;
    ZimgConverter reference_to_tensor_converter;
    ZimgConverter luma_to_image_converter;
    ZimgPlaneStorage external_input_storage;
    ZimgPlaneStorage tensor_input_storage;
    ZimgPlaneStorage tensor_output_storage;
    ZimgPlaneStorage reference_storage;
    ZimgPlaneStorage external_output_storage;
    std::mutex run_mutex;
    bool provider_initialized = false;
#ifdef _WIN32
    std::vector<DLL_DIRECTORY_COOKIE> dll_directory_cookies;
    void *cuda_stream = nullptr;
    CudaStreamCreateWithFlags cuda_stream_create = nullptr;
    CudaStreamDestroy cuda_stream_destroy = nullptr;
    CudaMemcpyAsync cuda_memcpy_async = nullptr;
    CudaStreamSynchronize cuda_stream_synchronize = nullptr;
    CudaSetDevice cuda_set_device = nullptr;
#endif
    size_t cached_input_bytes = 0;
    size_t cached_output_bytes = 0;

    void releaseTensorCache() {
        if (!api) {
            return;
        }
        if (cached_device_output_value) {
            api->ReleaseValue(cached_device_output_value);
            cached_device_output_value = nullptr;
        }
        if (cached_device_input_value) {
            api->ReleaseValue(cached_device_input_value);
            cached_device_input_value = nullptr;
        }
        if (run_options) {
            api->ReleaseRunOptions(run_options);
            run_options = nullptr;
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
        cached_input_bytes = 0;
        cached_output_bytes = 0;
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

    OrtAllocator *inferenceAllocator() const {
        return tensor_allocator ? tensor_allocator : allocator;
    }

    bool usesCudaExecutionPath() const {
        return backend == K7SENGINE_BACKEND_CUDA ||
               backend == K7SENGINE_BACKEND_TENSORRT;
    }

    static const char *loggingSeverityName(
        OrtLoggingLevel severity) {
        switch (severity) {
        case ORT_LOGGING_LEVEL_VERBOSE:
            return "VERBOSE";
        case ORT_LOGGING_LEVEL_INFO:
            return "INFO";
        case ORT_LOGGING_LEVEL_WARNING:
            return "WARNING";
        case ORT_LOGGING_LEVEL_ERROR:
            return "ERROR";
        case ORT_LOGGING_LEVEL_FATAL:
            return "FATAL";
        default:
            return "UNKNOWN";
        }
    }

    void recordTensorRtMessage(
        const char *severity,
        const char *category,
        const char *code_location,
        const char *message) {
        if (!severity) {
            severity = "INFO";
        }
        if (!category) {
            category = "onnxruntime";
        }
        if (!code_location) {
            code_location = "";
        }
        if (!message) {
            message = "";
        }
        std::string line;
        if (code_location[0]) {
            line = "[";
            line += severity;
            line += "][";
            line += category;
            line += "][";
            line += code_location;
            line += "] ";
            line += message;
        } else {
            line = "[";
            line += severity;
            line += "][";
            line += category;
            line += "] ";
            line += message;
        }
        K7sEngine_ProgressCallback callback = nullptr;
        void *callback_user_data = nullptr;
        {
            std::lock_guard lock(tensor_rt_log_mutex);
            if (tensor_rt_log.is_open()) {
                tensor_rt_log << line << '\n';
                tensor_rt_log.flush();
            }
            callback = progress_callback;
            callback_user_data = progress_user_data;
        }
        if (callback) {
            callback(callback_user_data, line.c_str());
        }
    }

    void clearProgressCallback() {
        std::lock_guard lock(tensor_rt_log_mutex);
        progress_callback = nullptr;
        progress_user_data = nullptr;
    }

    static void ORT_API_CALL globalOrtLogger(
        void *parameter,
        OrtLoggingLevel severity,
        const char *category,
        const char *log_id,
        const char *code_location,
        const char *message) {
        (void)parameter;
        (void)log_id;
        const char *severity_name =
            loggingSeverityName(severity);
        std::lock_guard lock(ort_log_router_mutex);
        if (active_ort_log_sessions.empty()) {
            std::fprintf(
                stderr, "[ORT][%s][%s] %s\n",
                severity_name,
                category ? category : "onnxruntime",
                message ? message : "");
            return;
        }
        for (K7sEngine_Session *session :
             active_ort_log_sessions) {
            session->recordTensorRtMessage(
                    loggingSeverityName(severity),
                    category, code_location, message);
        }
    }

    void activateOrtLogger() {
        std::lock_guard lock(ort_log_router_mutex);
        if (std::find(
                active_ort_log_sessions.begin(),
                active_ort_log_sessions.end(), this) ==
            active_ort_log_sessions.end()) {
            active_ort_log_sessions.push_back(this);
        }
    }

    void deactivateOrtLogger() {
        std::lock_guard lock(ort_log_router_mutex);
        std::erase(active_ort_log_sessions, this);
    }

#ifdef _WIN32
    void cudaStatus(int error, const char *operation) const {
        if (!error) {
            return;
        }
        throwError(
            std::string(operation) +
            " failed with CUDA error " +
            std::to_string(error));
    }

    void initializeCudaRuntime() {
        const std::wstring runtime_directory =
            moduleFileDirectory(runtime);
        const std::wstring engine_directory =
            moduleDirectory();
        const std::array<std::wstring, 2> directories = {
            runtime_directory,
            engine_directory,
        };
        for (const auto &directory : directories) {
            if (directory.empty()) {
                continue;
            }
            const std::wstring candidate =
                (std::filesystem::path(directory) /
                 L"cudart64_13.dll").wstring();
            if (GetFileAttributesW(candidate.c_str()) !=
                INVALID_FILE_ATTRIBUTES) {
                cuda_runtime = loadModule(candidate);
                if (cuda_runtime) {
                    break;
                }
            }
        }
        if (!cuda_runtime) {
            cuda_runtime = loadModuleFromPath(
                L"cudart64_13.dll",
                dll_directory_cookies);
        }
        if (!cuda_runtime) {
            throwError(
                "failed to load bundled CUDA 13 runtime");
        }
        cuda_stream_create =
            reinterpret_cast<CudaStreamCreateWithFlags>(
                resolveSymbol(
                    cuda_runtime,
                    "cudaStreamCreateWithFlags"));
        cuda_stream_destroy =
            reinterpret_cast<CudaStreamDestroy>(
                resolveSymbol(
                    cuda_runtime,
                    "cudaStreamDestroy"));
        cuda_memcpy_async =
            reinterpret_cast<CudaMemcpyAsync>(
                resolveSymbol(
                    cuda_runtime, "cudaMemcpyAsync"));
        cuda_stream_synchronize =
            reinterpret_cast<CudaStreamSynchronize>(
                resolveSymbol(
                    cuda_runtime,
                    "cudaStreamSynchronize"));
        cuda_set_device =
            reinterpret_cast<CudaSetDevice>(
                resolveSymbol(
                    cuda_runtime, "cudaSetDevice"));
        if (!cuda_stream_create ||
            !cuda_stream_destroy ||
            !cuda_memcpy_async ||
            !cuda_stream_synchronize ||
            !cuda_set_device) {
            throwError(
                "CUDA 13 runtime is missing required stream APIs");
        }
        cudaStatus(
            cuda_set_device(device_id),
            "select CUDA device");
        cudaStatus(
            cuda_stream_create(
                &cuda_stream,
                cuda_stream_non_blocking),
            "create CUDA compute stream");
    }

    std::string tensorRtCacheDirectory(
        uint32_t width, uint32_t height) const {
        std::filesystem::path root =
            environmentVariable(L"LOCALAPPDATA");
        if (root.empty()) {
            root = std::filesystem::temp_directory_path();
        }
        const std::wstring normalized_model_path =
            absolutePath(model_path);
        const std::filesystem::path cache =
            root / L"K7sEngine" / L"TensorRT" /
            L"11.5.0.63" /
            (L"model-" +
             std::to_wstring(pathHash(normalized_model_path))) /
            (L"device-" + std::to_wstring(device_id)) /
            (std::to_wstring(width) + L"x" +
             std::to_wstring(height));
        std::error_code error;
        if (!std::filesystem::create_directories(cache, error) &&
            error) {
            throwError(
                "failed to create TensorRT engine cache " +
                wideToUtf8(cache.wstring()) + ": " +
                error.message());
        }
        return wideToUtf8(cache.wstring());
    }

    void initializeTensorRtLog(
        uint32_t width, uint32_t height) {
        const std::string directory =
            tensorRtCacheDirectory(width, height);
        const std::filesystem::path log_path =
            std::filesystem::path(
                utf8ToWide(directory)) /
            L"k7se-trt.log";
        tensor_rt_log.open(
            log_path,
            std::ios::out | std::ios::app);
        if (!tensor_rt_log.is_open()) {
            throwError(
                "failed to open TensorRT build log: " +
                wideToUtf8(log_path.wstring()));
        }
        tensor_rt_log_path =
            wideToUtf8(log_path.wstring());
        {
            std::lock_guard lock(tensor_rt_log_mutex);
            tensor_rt_log
                << "\n=== TensorRT session model="
                << wideToUtf8(model_path)
                << " input=" << width << 'x' << height
                << " device=" << device_id
                << " ===\n";
            tensor_rt_log.flush();
        }
        recordTensorRtMessage(
            "INFO", "K7sEngine", "",
            ("TensorRT build log: " +
             tensor_rt_log_path).c_str());
    }
#endif

    size_t tensorByteCount(
        const std::vector<int64_t> &dimensions,
        ONNXTensorElementDataType type) const {
        const size_t element_bytes =
            type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16
                ? sizeof(uint16_t)
                : sizeof(float);
        size_t count = 1;
        for (const int64_t dimension : dimensions) {
            if (dimension <= 0 ||
                static_cast<uint64_t>(dimension) >
                    std::numeric_limits<size_t>::max()) {
                throwError("model tensor dimension is invalid");
            }
            const size_t value =
                static_cast<size_t>(dimension);
            if (count > std::numeric_limits<size_t>::max() /
                            value) {
                throwError("model tensor is too large");
            }
            count *= value;
        }
        if (count >
            std::numeric_limits<size_t>::max() /
                element_bytes) {
            throwError("model tensor byte size is too large");
        }
        return count * element_bytes;
    }

    void runInference(
        OrtValue *input_value,
        OrtValue **output_value) {
        const char *input_names[] = {
            input_name.c_str(),
        };
        const char *output_names[] = {
            output_name.c_str(),
        };
        if (backend == K7SENGINE_BACKEND_DML) {
            status(
                api->Run(
                    session, nullptr,
                    input_names, &input_value, 1,
                    output_names, 1, output_value),
                "run ONNX model");
            return;
        }

#ifdef _WIN32
        if (!cuda_stream ||
            !cached_device_input_value ||
            !cached_device_output_value ||
            !run_options ||
            !*output_value) {
            throwError(
                "CUDA execution cache is unavailable");
        }
        void *host_input = nullptr;
        void *device_input = nullptr;
        void *device_output = nullptr;
        void *host_output = nullptr;
        status(
            api->GetTensorMutableData(
                input_value, &host_input),
            "read pinned input tensor data");
        status(
            api->GetTensorMutableData(
                cached_device_input_value,
                &device_input),
            "read CUDA input tensor data");
        status(
            api->GetTensorMutableData(
                cached_device_output_value,
                &device_output),
            "read CUDA output tensor data");
        status(
            api->GetTensorMutableData(
                *output_value, &host_output),
            "read pinned output tensor data");
        cudaStatus(
            cuda_memcpy_async(
                device_input, host_input,
                cached_input_bytes,
                cuda_memcpy_host_to_device,
                cuda_stream),
            "copy CUDA input");
        const OrtValue *device_input_values[] = {
            cached_device_input_value,
        };
        OrtValue *device_output_values[] = {
            cached_device_output_value,
        };
        status(
            api->Run(
                session, run_options,
                input_names,
                device_input_values, 1,
                output_names, 1,
                device_output_values),
            "run CUDA ONNX model");
        cudaStatus(
            cuda_memcpy_async(
                host_output, device_output,
                cached_output_bytes,
                cuda_memcpy_device_to_host,
                cuda_stream),
            "copy CUDA output");
        cudaStatus(
            cuda_stream_synchronize(cuda_stream),
            "synchronize CUDA compute stream");
#else
        throwError("CUDA backend is unavailable");
#endif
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

    void appendCudaProvider(
        OrtSessionOptions *options) {
        OrtCUDAProviderOptionsV2 *cuda_options = nullptr;
        try {
            status(api->CreateCUDAProviderOptions(
                       &cuda_options),
                   "create ONNX Runtime CUDA provider options");
            const std::string device =
                std::to_string(device_id);
            const char *keys[] = {
                "device_id",
                "arena_extend_strategy",
                "use_tf32",
            };
            const char *values[] = {
                device.c_str(),
                "kSameAsRequested",
                "0",
            };
            status(api->UpdateCUDAProviderOptions(
                       cuda_options, keys, values,
                       std::size(keys)),
                   "configure ONNX Runtime CUDA provider");
#ifdef _WIN32
            if (!cuda_stream) {
                throwError(
                    "CUDA compute stream is unavailable");
            }
            status(
                api->UpdateCUDAProviderOptionsWithValue(
                    cuda_options,
                    "user_compute_stream",
                    cuda_stream),
                "set ONNX Runtime CUDA compute stream");
#endif
            status(
                api->SessionOptionsAppendExecutionProvider_CUDA_V2(
                    options, cuda_options),
                "enable CUDA execution provider");
            api->ReleaseCUDAProviderOptions(cuda_options);
            cuda_options = nullptr;
        } catch (...) {
            if (cuda_options) {
                api->ReleaseCUDAProviderOptions(cuda_options);
            }
            throw;
        }
    }

#ifdef _WIN32
    void appendTensorRtProvider(
        OrtSessionOptions *options,
        uint32_t width, uint32_t height) {
        OrtTensorRTProviderOptionsV2 *trt_options = nullptr;
        try {
            status(api->CreateTensorRTProviderOptions(
                       &trt_options),
                   "create ONNX Runtime TensorRT provider options");
            const std::string device =
                std::to_string(device_id);
            const std::string cache_directory =
                tensorRtCacheDirectory(width, height);
            const char *keys[] = {
                "device_id",
                "trt_engine_cache_enable",
                "trt_engine_cache_path",
                "trt_timing_cache_enable",
                "trt_timing_cache_path",
                "trt_force_sequential_engine_build",
                "trt_detailed_build_log",
            };
            const char *values[] = {
                device.c_str(),
                "1",
                cache_directory.c_str(),
                "1",
                cache_directory.c_str(),
                "1",
                "1",
            };
            status(api->UpdateTensorRTProviderOptions(
                       trt_options, keys, values,
                       std::size(keys)),
                   "configure ONNX Runtime TensorRT provider");
            if (!cuda_stream) {
                throwError(
                    "CUDA compute stream is unavailable");
            }
            status(
                api->UpdateTensorRTProviderOptionsWithValue(
                    trt_options,
                    "user_compute_stream",
                    cuda_stream),
                "set ONNX Runtime TensorRT compute stream");
            status(
                api->SessionOptionsAppendExecutionProvider_TensorRT_V2(
                    options, trt_options),
                "enable TensorRT execution provider");
            api->ReleaseTensorRTProviderOptions(trt_options);
            trt_options = nullptr;
        } catch (...) {
            if (trt_options) {
                api->ReleaseTensorRTProviderOptions(trt_options);
            }
            throw;
        }
    }
#endif

    OrtSessionOptions *createSessionOptions(
        bool enable_provider,
        uint32_t width = 0,
        uint32_t height = 0) {
        OrtSessionOptions *options = nullptr;
        try {
            status(api->CreateSessionOptions(&options),
                   "create ONNX Runtime session options");
            status(api->SetSessionExecutionMode(
                       options, ORT_SEQUENTIAL),
                   "set ONNX Runtime sequential execution");
            status(api->DisableMemPattern(options),
                   "disable ONNX Runtime memory pattern");
            status(api->SetIntraOpNumThreads(
                       options, thread_count),
                   "set ONNX Runtime intra-op threads");
            status(api->SetInterOpNumThreads(
                       options, thread_count),
                   "set ONNX Runtime inter-op threads");
            if (enable_provider &&
                backend == K7SENGINE_BACKEND_DML) {
                status(
                    dml_api->SessionOptionsAppendExecutionProvider_DML(
                        options, device_id),
                    "enable DirectML execution provider");
            } else if (enable_provider &&
                       backend == K7SENGINE_BACKEND_CUDA) {
                appendCudaProvider(options);
            } else if (enable_provider &&
                       backend ==
                           K7SENGINE_BACKEND_TENSORRT) {
#ifdef _WIN32
                appendTensorRtProvider(
                    options, width, height);
                appendCudaProvider(options);
#else
                throwError(
                    "TensorRT backend is unavailable");
#endif
            } else if (!enable_provider) {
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

    void releaseTensorAllocator() {
        if (!api) {
            return;
        }
        if (device_tensor_allocator) {
            api->ReleaseAllocator(
                device_tensor_allocator);
            device_tensor_allocator = nullptr;
        }
        if (device_tensor_memory_info) {
            api->ReleaseMemoryInfo(
                device_tensor_memory_info);
            device_tensor_memory_info = nullptr;
        }
        if (tensor_allocator) {
            api->ReleaseAllocator(tensor_allocator);
            tensor_allocator = nullptr;
        }
        if (tensor_memory_info) {
            api->ReleaseMemoryInfo(tensor_memory_info);
            tensor_memory_info = nullptr;
        }
    }

    ~K7sEngine_Session() {
        if (!api) {
#ifdef _WIN32
            if (cuda_stream && cuda_stream_destroy) {
                cuda_stream_destroy(cuda_stream);
                cuda_stream = nullptr;
            }
            closeModule(cuda_runtime);
            cuda_runtime = nullptr;
#endif
            closeModule(runtime);
#ifdef _WIN32
            for (auto cookie = dll_directory_cookies.rbegin();
                 cookie != dll_directory_cookies.rend(); ++cookie) {
                if (*cookie) {
                    RemoveDllDirectory(*cookie);
                }
            }
#endif
            return;
        }
        releaseTensorCache();
        releaseTensorAllocator();
        if (session) {
            api->ReleaseSession(session);
        }
#ifdef _WIN32
        if (cuda_stream && cuda_stream_destroy) {
            cuda_stream_destroy(cuda_stream);
            cuda_stream = nullptr;
        }
#endif
        if (memory_info) {
            api->ReleaseMemoryInfo(memory_info);
        }
        if (session_options) {
            api->ReleaseSessionOptions(session_options);
        }
        if (env) {
            api->ReleaseEnv(env);
        }
#ifdef _WIN32
        closeModule(cuda_runtime);
        cuda_runtime = nullptr;
#endif
        closeModule(runtime);
#ifdef _WIN32
        for (auto cookie = dll_directory_cookies.rbegin();
             cookie != dll_directory_cookies.rend(); ++cookie) {
            if (*cookie) {
                RemoveDllDirectory(*cookie);
            }
        }
#endif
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

    void createStaticInferenceSession(
        uint32_t width, uint32_t height) {
        OrtSessionOptions *new_options =
            createSessionOptions(true, width, height);
        OrtSession *new_session = nullptr;
        OrtMemoryInfo *new_tensor_memory_info = nullptr;
        OrtAllocator *new_tensor_allocator = nullptr;
        OrtMemoryInfo *new_device_memory_info = nullptr;
        OrtAllocator *new_device_allocator = nullptr;
        OrtValue *new_input_value = nullptr;
        OrtValue *new_output_value = nullptr;
        OrtValue *new_device_input_value = nullptr;
        OrtValue *new_device_output_value = nullptr;
        OrtRunOptions *new_run_options = nullptr;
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
                   "load static ONNX model");

            releaseTensorCache();
            releaseTensorAllocator();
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
            OrtAllocator *value_allocator = allocator;
            if (usesCudaExecutionPath()) {
                status(api->CreateMemoryInfo(
                           "CudaPinned",
                           OrtDeviceAllocator,
                           device_id,
                           OrtMemTypeCPUOutput,
                           &new_tensor_memory_info),
                       "create CUDA pinned memory info");
                status(api->CreateAllocator(
                           session, new_tensor_memory_info,
                           &new_tensor_allocator),
                       "get CUDA pinned allocator");
                value_allocator = new_tensor_allocator;
                status(api->CreateMemoryInfo(
                           "Cuda",
                           OrtArenaAllocator,
                           device_id,
                           OrtMemTypeDefault,
                           &new_device_memory_info),
                       "create CUDA memory info");
                status(api->CreateAllocator(
                           session, new_device_memory_info,
                           &new_device_allocator),
                       "get CUDA device allocator");
            }
            status(api->CreateTensorAsOrtValue(
                       value_allocator,
                       input_metadata.dimensions.data(),
                       input_metadata.dimensions.size(),
                       input_metadata.type, &new_input_value),
                   "create static input tensor");
            status(api->CreateTensorAsOrtValue(
                       value_allocator,
                       output_metadata.dimensions.data(),
                       output_metadata.dimensions.size(),
                       output_metadata.type, &new_output_value),
                   "create static output tensor");
            if (usesCudaExecutionPath()) {
                status(api->CreateTensorAsOrtValue(
                           new_device_allocator,
                           input_metadata.dimensions.data(),
                           input_metadata.dimensions.size(),
                           input_metadata.type,
                           &new_device_input_value),
                       "create CUDA input tensor");
                status(api->CreateTensorAsOrtValue(
                           new_device_allocator,
                           output_metadata.dimensions.data(),
                           output_metadata.dimensions.size(),
                           output_metadata.type,
                           &new_device_output_value),
                       "create CUDA output tensor");
                status(api->CreateRunOptions(
                           &new_run_options),
                       "create CUDA run options");
                status(api->AddRunConfigEntry(
                           new_run_options,
                           kOrtRunOptionsConfigDisableSynchronizeExecutionProviders,
                           "1"),
                       "configure asynchronous CUDA run");
            }
            cached_input_value = new_input_value;
            cached_output_value = new_output_value;
            cached_device_input_value =
                new_device_input_value;
            cached_device_output_value =
                new_device_output_value;
            run_options = new_run_options;
            cached_input_dimensions = input_metadata.dimensions;
            cached_output_dimensions = output_metadata.dimensions;
            cached_output_type = output_metadata.type;
            cached_input_bytes = tensorByteCount(
                cached_input_dimensions,
                input_metadata.type);
            cached_output_bytes = tensorByteCount(
                cached_output_dimensions,
                output_metadata.type);
            specialized_input_dimensions =
                input_metadata.dimensions;
            tensor_memory_info = new_tensor_memory_info;
            tensor_allocator = new_tensor_allocator;
            device_tensor_memory_info =
                new_device_memory_info;
            device_tensor_allocator =
                new_device_allocator;
            new_tensor_memory_info = nullptr;
            new_tensor_allocator = nullptr;
            new_device_memory_info = nullptr;
            new_device_allocator = nullptr;
            new_device_input_value = nullptr;
            new_device_output_value = nullptr;
            new_run_options = nullptr;
            provider_initialized = true;
        } catch (...) {
            if (new_run_options) {
                api->ReleaseRunOptions(new_run_options);
            }
            if (new_device_output_value) {
                api->ReleaseValue(
                    new_device_output_value);
            }
            if (new_device_input_value) {
                api->ReleaseValue(
                    new_device_input_value);
            }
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
            if (new_tensor_allocator) {
                api->ReleaseAllocator(new_tensor_allocator);
            }
            if (new_tensor_memory_info) {
                api->ReleaseMemoryInfo(new_tensor_memory_info);
            }
            if (new_device_allocator) {
                api->ReleaseAllocator(
                    new_device_allocator);
            }
            if (new_device_memory_info) {
                api->ReleaseMemoryInfo(
                    new_device_memory_info);
            }
            throw;
        }
    }

    void ensureInferenceSession(
        uint32_t width, uint32_t height) {
        if (!provider_initialized ||
            tensorShapeChanged(width, height)) {
            createStaticInferenceSession(width, height);
        }
    }

    void initialize(
        const K7sEngine_CreateOptions &options,
        K7sEngine_ProgressCallback callback,
        void *callback_user_data) {
        backend = options.backend;
        progress_callback = callback;
        progress_user_data = callback_user_data;
        if (backend != K7SENGINE_BACKEND_DML &&
            backend != K7SENGINE_BACKEND_CUDA &&
            backend != K7SENGINE_BACKEND_TENSORRT) {
            throwError("unknown K7sEngine backend");
        }
#ifndef _WIN32
        throwError("K7sEngine GPU backends are available only on Windows");
#else
        if (!isWindows11OrNewer()) {
            throwError("K7sEngine requires Windows 11 x64");
        }
        runtime = loadRuntime(
            options.runtime_path, dll_directory_cookies);
        if (!runtime) {
            throwError("failed to load ONNX Runtime DLL");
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

        if (backend == K7SENGINE_BACKEND_DML) {
            status(api->GetExecutionProviderApi(
                       "DML", ORT_API_VERSION,
                       reinterpret_cast<const void **>(&dml_api)),
                   "load ONNX Runtime DirectML provider API");
            if (!dml_api) {
                throwError(
                    "ONNX Runtime was found, but it has no DirectML provider");
            }
        }
        this->device_id = options.device_id;
        this->thread_count = options.thread_count;
        this->model_path = utf8ToWide(options.model_path);
#ifdef _WIN32
        if (backend == K7SENGINE_BACKEND_TENSORRT &&
            options.input_width && options.input_height) {
            initializeTensorRtLog(
                options.input_width, options.input_height);
        }
        if (usesCudaExecutionPath()) {
            initializeCudaRuntime();
        }
#endif

        const bool capture_tensor_rt_logs =
            backend == K7SENGINE_BACKEND_TENSORRT &&
            tensor_rt_log.is_open();
        if (capture_tensor_rt_logs) {
            activateOrtLogger();
        }
        try {
            status(api->CreateEnvWithCustomLogger(
                       globalOrtLogger, nullptr,
                       ORT_LOGGING_LEVEL_WARNING,
                       "K7sEngine", &env),
                   "create ONNX Runtime environment");
            status(api->CreateCpuMemoryInfo(
                       OrtArenaAllocator,
                       OrtMemTypeDefault, &memory_info),
                   "create CPU memory info");
            status(api->GetAllocatorWithDefaultOptions(
                       &allocator),
                   "get ONNX Runtime allocator");

            readModelMetadata();
            if (options.input_width ||
                options.input_height) {
                if (!options.input_width ||
                    !options.input_height) {
                    throwError(
                        "both static input width and height must be specified");
                }
                createStaticInferenceSession(
                    options.input_width,
                    options.input_height);
            }
        } catch (...) {
            if (capture_tensor_rt_logs) {
                deactivateOrtLogger();
            }
            throw;
        }
        if (capture_tensor_rt_logs) {
            deactivateOrtLogger();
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

static int createSession(
    const K7sEngine_CreateOptions *options,
    K7sEngine_Session **session,
    K7sEngine_ProgressCallback progress_callback,
    void *progress_user_data) {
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
    if (options->device_id < 0) {
        return setError(
            "device id must not be negative",
            K7SENGINE_INVALID_ARGUMENT);
    }
    if (options->thread_count < 1 ||
        options->thread_count > 64) {
        return setError(
            "thread count must be between 1 and 64",
            K7SENGINE_INVALID_ARGUMENT);
    }

    std::unique_ptr<K7sEngine_Session> result;
    try {
        result = std::make_unique<K7sEngine_Session>();
        result->initialize(
            *options, progress_callback, progress_user_data);
        if (result->backend == K7SENGINE_BACKEND_TENSORRT) {
            result->recordTensorRtMessage(
                "INFO", "K7sEngine", "",
                "TensorRT initialization completed");
        }
        result->clearProgressCallback();
        *session = result.release();
        return K7SENGINE_OK;
    } catch (const std::bad_alloc &error) {
        if (result &&
            result->backend == K7SENGINE_BACKEND_TENSORRT) {
            result->recordTensorRtMessage(
                "FATAL", "K7sEngine", "",
                "TensorRT initialization failed: out of memory");
        }
        return setError(error, K7SENGINE_OUT_OF_MEMORY);
    } catch (const std::exception &error) {
        std::string message = error.what();
        if (result &&
            result->backend == K7SENGINE_BACKEND_TENSORRT) {
            result->recordTensorRtMessage(
                "FATAL", "K7sEngine", "", message.c_str());
            if (!result->tensor_rt_log_path.empty()) {
                message += "; TensorRT build log: ";
                message += result->tensor_rt_log_path;
            }
        }
        const int status =
            message.find("not implemented") !=
                    std::string::npos ||
                    message.find("available only on") !=
                        std::string::npos
                ? K7SENGINE_NOT_IMPLEMENTED
                : message.find("execution provider") !=
                            std::string::npos ||
                          message.find("CUDA pinned") !=
                              std::string::npos
                    ? K7SENGINE_PROVIDER_ERROR
                    : K7SENGINE_RUNTIME_ERROR;
        return setError(message.c_str(), status);
    }
}

K7SENGINE_API int K7sEngine_Create(
    const K7sEngine_CreateOptions *options,
    K7sEngine_Session **session) {
    return createSession(options, session, nullptr, nullptr);
}

K7SENGINE_API int K7sEngine_CreateWithProgress(
    const K7sEngine_CreateOptions *options,
    K7sEngine_Session **session,
    K7sEngine_ProgressCallback progress_callback,
    void *progress_user_data) {
    return createSession(
        options, session,
        progress_callback, progress_user_data);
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

void setOutputAllocation(
    K7sEngine_ProcessedImage *output,
    int32_t format,
    uint32_t width,
    uint32_t height,
    const OutputLayout &layout,
    uint8_t *allocation,
    uint8_t **planes);

void copyZimgRows(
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

zimg_image_buffer_const prepareExternalZimgInput(
    const K7sEngine_Frame &frame,
    ZimgPlaneStorage &storage,
    const zimg_image_format &format) {
    const ZimgExternalFormat external =
        zimgExternalFormat(frame.pixel_format);
    zimg_image_buffer_const result{};
    result.version = ZIMG_API_VERSION;

    const int count =
        ZimgPlaneStorage::planeCount(format);
    bool direct = !external.packed;
    if (direct) {
        for (int plane = 0; plane < count; ++plane) {
            const int external_plane =
                external.external_plane[plane];
            if (external_plane < 0 ||
                !frame.planes[external_plane] ||
                !zimgBufferAligned(
                    frame.planes[external_plane],
                    frame.strides[external_plane])) {
                direct = false;
                break;
            }
        }
    }
    if (direct) {
        for (int plane = 0; plane < count; ++plane) {
            const int external_plane =
                external.external_plane[plane];
            result.plane[plane].data =
                frame.planes[external_plane];
            result.plane[plane].stride =
                frame.strides[external_plane];
            result.plane[plane].mask = ZIMG_BUFFER_MAX;
        }
        return result;
    }

    storage.allocate(format);
    if (external.packed) {
        const int component_bytes =
            external.component_bytes;
        for (uint32_t y = 0; y < frame.height; ++y) {
            const uint8_t *source =
                frame.planes[0] +
                static_cast<size_t>(y) *
                    static_cast<uint32_t>(frame.strides[0]);
            for (int plane = 0; plane < count; ++plane) {
                uint8_t *destination =
                    static_cast<uint8_t *>(
                        storage.planes[plane]) +
                    static_cast<size_t>(y) *
                        storage.strides[plane];
                for (uint32_t x = 0; x < frame.width; ++x) {
                    std::memcpy(
                        destination +
                            static_cast<size_t>(x) *
                                component_bytes,
                        source +
                            (static_cast<size_t>(x) *
                                 external.packed_bytes) +
                            static_cast<size_t>(plane) *
                                component_bytes,
                        component_bytes);
                }
            }
        }
    } else {
        for (int plane = 0; plane < count; ++plane) {
            const int external_plane =
                external.external_plane[plane];
            const uint32_t width =
                ZimgPlaneStorage::planeWidth(format, plane);
            const uint32_t height =
                ZimgPlaneStorage::planeHeight(format, plane);
            const size_t row_bytes =
                static_cast<size_t>(width) *
                external.component_bytes;
            copyZimgRows(
                frame.planes[external_plane],
                frame.strides[external_plane],
                static_cast<uint8_t *>(
                    storage.planes[plane]),
                storage.strides[plane],
                height, row_bytes);
        }
    }

    return storage.readable();
}

zimg_image_buffer_const prepareTensorZimgInput(
    const void *data,
    ONNXTensorElementDataType tensor_type,
    int channels,
    uint32_t width,
    uint32_t height,
    ZimgPlaneStorage &storage,
    const zimg_image_format &format) {
    const size_t component_bytes =
        tensor_type ==
                ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16
            ? sizeof(uint16_t)
            : sizeof(float);
    const size_t pixel_count =
        static_cast<size_t>(width) * height;
    const size_t plane_bytes =
        pixel_count * component_bytes;
    const ptrdiff_t stride =
        static_cast<ptrdiff_t>(width * component_bytes);

    const uint8_t *base =
        static_cast<const uint8_t *>(data);
    bool direct = true;
    for (int plane = 0; plane < channels; ++plane) {
        if (!zimgBufferAligned(
                base + plane * plane_bytes, stride)) {
            direct = false;
            break;
        }
    }
    if (!direct) {
        storage.allocate(format);
        for (int plane = 0; plane < channels; ++plane) {
            copyZimgRows(
                base + plane * plane_bytes,
                stride,
                static_cast<uint8_t *>(
                    storage.planes[plane]),
                storage.strides[plane],
                height,
                static_cast<size_t>(stride));
        }
        return storage.readable();
    }

    zimg_image_buffer_const result{};
    result.version = ZIMG_API_VERSION;
    for (int plane = 0; plane < channels; ++plane) {
        result.plane[plane].data =
            base + plane * plane_bytes;
        result.plane[plane].stride = stride;
        result.plane[plane].mask = ZIMG_BUFFER_MAX;
    }
    return result;
}

zimg_image_buffer prepareTensorZimgOutput(
    void *data,
    ONNXTensorElementDataType tensor_type,
    int channels,
    uint32_t width,
    uint32_t height,
    ZimgPlaneStorage &storage,
    const zimg_image_format &format,
    bool &uses_storage) {
    const size_t component_bytes =
        tensor_type ==
                ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16
            ? sizeof(uint16_t)
            : sizeof(float);
    const size_t pixel_count =
        static_cast<size_t>(width) * height;
    const size_t plane_bytes =
        pixel_count * component_bytes;
    const ptrdiff_t stride =
        static_cast<ptrdiff_t>(width * component_bytes);
    uint8_t *base = static_cast<uint8_t *>(data);
    bool direct = true;
    for (int plane = 0; plane < channels; ++plane) {
        if (!zimgBufferAligned(
                base + plane * plane_bytes, stride)) {
            direct = false;
            break;
        }
    }
    if (!direct) {
        storage.allocate(format);
        uses_storage = true;
        return storage.writable();
    }

    uses_storage = false;
    zimg_image_buffer result{};
    result.version = ZIMG_API_VERSION;
    for (int plane = 0; plane < channels; ++plane) {
        result.plane[plane].data =
            base + plane * plane_bytes;
        result.plane[plane].stride = stride;
        result.plane[plane].mask = ZIMG_BUFFER_MAX;
    }
    return result;
}

void finishTensorZimgOutput(
    void *data,
    ONNXTensorElementDataType tensor_type,
    int channels,
    uint32_t width,
    uint32_t height,
    const ZimgPlaneStorage &storage,
    bool uses_storage) {
    if (!uses_storage) {
        return;
    }
    const size_t component_bytes =
        tensor_type ==
                ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16
            ? sizeof(uint16_t)
            : sizeof(float);
    const size_t pixel_count =
        static_cast<size_t>(width) * height;
    const size_t row_bytes =
        static_cast<size_t>(width) * component_bytes;
    uint8_t *base = static_cast<uint8_t *>(data);
    for (int plane = 0; plane < channels; ++plane) {
        copyZimgRows(
            static_cast<const uint8_t *>(
                storage.planes[plane]),
            storage.strides[plane],
            base + plane * pixel_count * component_bytes,
            static_cast<ptrdiff_t>(row_bytes),
            height, row_bytes);
    }
}

void convertK7sFrameToTensor(
    K7sEngine_Session *session,
    const K7sEngine_Frame &frame,
    int channels,
    ONNXTensorElementDataType tensor_type,
    uint8_t *destination) {
    const zimg_image_format source_format =
        makeZimgExternalFormat(
            frame.pixel_format,
            frame.width, frame.height,
            frame.color_range,
            frame.chroma_location);
    const zimg_image_format destination_format =
        makeZimgTensorFormat(
            channels, tensor_type,
            frame.width, frame.height);
    session->image_to_tensor_converter.configure(
        source_format, destination_format);

    const zimg_image_buffer_const source =
        prepareExternalZimgInput(
            frame,
            session->external_input_storage,
            source_format);
    bool uses_storage = false;
    zimg_image_buffer output =
        prepareTensorZimgOutput(
            destination, tensor_type, channels,
            frame.width, frame.height,
            session->tensor_input_storage,
            destination_format, uses_storage);
    session->image_to_tensor_converter.convert(
        source, output);
    finishTensorZimgOutput(
        destination, tensor_type, channels,
        frame.width, frame.height,
        session->tensor_input_storage,
        uses_storage);
}

void writeZimgPlanesToProcessedImage(
    int32_t output_format,
    uint32_t width,
    uint32_t height,
    const ZimgPlaneStorage &storage,
    const zimg_image_format &format,
    K7sEngine_ProcessedImage *output) {
    const OutputLayout layout =
        getOutputLayout(output_format, width, height);
    std::unique_ptr<uint8_t, decltype(&std::free)> allocation(
        static_cast<uint8_t *>(std::malloc(layout.byte_count)),
        &std::free);
    if (!allocation) {
        std::bad_alloc error;
        throw error;
    }

    const ZimgExternalFormat external =
        zimgExternalFormat(output_format);
    uint8_t *planes[4] = {nullptr};
    if (layout.planar) {
        for (int plane = 0; plane < layout.plane_count; ++plane) {
            planes[plane] =
                allocation.get() + layout.offsets[plane];
        }
    } else {
        planes[0] = allocation.get();
    }

    const int plane_count =
        ZimgPlaneStorage::planeCount(format);
    if (external.packed) {
        for (uint32_t y = 0; y < height; ++y) {
            uint8_t *destination =
                planes[0] +
                static_cast<size_t>(y) * layout.stride;
            if (external.component_bytes == 1) {
                const uint8_t *p0 =
                    static_cast<const uint8_t *>(
                        storage.planes[0]) +
                    static_cast<size_t>(y) *
                        storage.strides[0];
                const uint8_t *p1 =
                    static_cast<const uint8_t *>(
                        storage.planes[1]) +
                    static_cast<size_t>(y) *
                        storage.strides[1];
                const uint8_t *p2 =
                    static_cast<const uint8_t *>(
                        storage.planes[2]) +
                    static_cast<size_t>(y) *
                        storage.strides[2];
                const uint8_t *p3 =
                    plane_count == 4
                        ? static_cast<const uint8_t *>(
                              storage.planes[3]) +
                              static_cast<size_t>(y) *
                                  storage.strides[3]
                        : nullptr;
                for (uint32_t x = 0; x < width; ++x) {
                    uint8_t *packed =
                        destination +
                        static_cast<size_t>(x) *
                            external.packed_bytes;
                    packed[0] = p0[x];
                    packed[1] = p1[x];
                    packed[2] = p2[x];
                    if (p3) {
                        packed[3] = p3[x];
                    }
                }
                continue;
            }

            const uint8_t *source_planes[4]{};
            for (int plane = 0; plane < plane_count; ++plane) {
                source_planes[plane] =
                    static_cast<const uint8_t *>(
                        storage.planes[plane]) +
                    static_cast<size_t>(y) *
                        storage.strides[plane];
            }
            for (uint32_t x = 0; x < width; ++x) {
                uint8_t *packed =
                    destination +
                    static_cast<size_t>(x) *
                        external.packed_bytes;
                for (int plane = 0;
                     plane < plane_count;
                     ++plane) {
                    uint16_t value = 0;
                    std::memcpy(
                        &value,
                        source_planes[plane] +
                            static_cast<size_t>(x) * 2,
                        sizeof(value));
                    std::memcpy(
                        packed + plane * 2,
                        &value, sizeof(value));
                }
            }
        }
    } else {
        for (int zplane = 0; zplane < plane_count; ++zplane) {
            const int external_plane =
                external.external_plane[zplane];
            const uint32_t plane_width =
                ZimgPlaneStorage::planeWidth(
                    format, zplane);
            const uint32_t plane_height =
                ZimgPlaneStorage::planeHeight(
                    format, zplane);
            copyZimgRows(
                static_cast<const uint8_t *>(
                    storage.planes[zplane]),
                storage.strides[zplane],
                planes[external_plane],
                static_cast<ptrdiff_t>(
                    layout.strides[external_plane]),
                plane_height,
                static_cast<size_t>(plane_width) *
                    external.component_bytes);
        }
    }

    setOutputAllocation(
        output, output_format, width, height, layout,
        allocation.release(), planes);
}

void convertTensorToK7sImage(
    K7sEngine_Session *session,
    const void *tensor_data,
    ONNXTensorElementDataType tensor_type,
    int channels,
    uint32_t width,
    uint32_t height,
    int32_t output_format,
    int32_t output_range,
    const K7sEngine_Frame &reference,
    K7sEngine_ProcessedImage *output) {
    const ZimgExternalFormat external =
        zimgExternalFormat(output_format);
    const bool need_alpha = external.alpha;
    const zimg_image_format destination_format =
        makeZimgExternalFormat(
            output_format, width, height,
            output_range, reference.chroma_location);
    session->external_output_storage.allocate(
        destination_format);
    auto destination =
        session->external_output_storage.writable();

    bool use_reference_alpha =
        need_alpha &&
        zimgExternalFormat(
            reference.pixel_format).alpha;
    const zimg_image_format source_format =
        makeZimgTensorFormat(
            channels, tensor_type,
            width, height, false, need_alpha);

    if (need_alpha) {
        session->reference_storage.allocate(
            source_format);
        if (use_reference_alpha) {
            const zimg_image_format reference_format =
                makeZimgExternalFormat(
                    reference.pixel_format,
                    reference.width, reference.height,
                    reference.color_range,
                    reference.chroma_location);
            session->reference_to_tensor_converter.configure(
                reference_format, source_format);
            const zimg_image_buffer_const reference_input =
                prepareExternalZimgInput(
                    reference,
                    session->external_input_storage,
                    reference_format);
            auto reference_output =
                session->reference_storage.writable();
            session->reference_to_tensor_converter.convert(
                reference_input, reference_output);
        } else {
            const size_t component_bytes =
                tensor_type ==
                        ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16
                    ? sizeof(uint16_t)
                    : sizeof(float);
            if (component_bytes == 2) {
                for (uint32_t y = 0; y < height; ++y) {
                    auto *alpha =
                        reinterpret_cast<uint16_t *>(
                            static_cast<uint8_t *>(
                                session->reference_storage
                                    .planes[3]) +
                            static_cast<size_t>(y) *
                                session->reference_storage
                                    .strides[3]);
                    for (uint32_t x = 0; x < width; ++x) {
                        alpha[x] = 0x3c00u;
                    }
                }
            } else {
                for (uint32_t y = 0; y < height; ++y) {
                    auto *alpha =
                        reinterpret_cast<float *>(
                            static_cast<uint8_t *>(
                                session->reference_storage
                                    .planes[3]) +
                            static_cast<size_t>(y) *
                                session->reference_storage
                                    .strides[3]);
                    for (uint32_t x = 0; x < width; ++x) {
                        alpha[x] = 1.0f;
                    }
                }
            }
        }

        const size_t component_bytes =
            tensor_type ==
                    ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16
                ? sizeof(uint16_t)
                : sizeof(float);
        const size_t pixel_count =
            static_cast<size_t>(width) * height;
        const size_t row_bytes = width * component_bytes;
        const uint8_t *tensor =
            static_cast<const uint8_t *>(tensor_data);
        for (int plane = 0; plane < channels; ++plane) {
            copyZimgRows(
                tensor + plane * pixel_count * component_bytes,
                static_cast<ptrdiff_t>(row_bytes),
                static_cast<uint8_t *>(
                    session->reference_storage.planes[plane]),
                session->reference_storage.strides[plane],
                height, row_bytes);
        }
        const auto source =
            session->reference_storage.readable();
        session->tensor_to_image_converter.configure(
            source_format, destination_format);
        session->tensor_to_image_converter.convert(
            source, destination);
    } else {
        const zimg_image_buffer_const source =
            prepareTensorZimgInput(
                tensor_data, tensor_type, channels,
                width, height,
                session->tensor_output_storage,
                source_format);
        session->tensor_to_image_converter.configure(
            source_format, destination_format);
        session->tensor_to_image_converter.convert(
            source, destination);
        writeZimgPlanesToProcessedImage(
            output_format, width, height,
            session->external_output_storage,
            destination_format, output);
        return;
    }

    writeZimgPlanesToProcessedImage(
        output_format, width, height,
        session->external_output_storage,
        destination_format, output);
}

void copyTensorPlaneToZimgStorage(
    const void *tensor_data,
    ONNXTensorElementDataType tensor_type,
    uint32_t width,
    uint32_t height,
    ZimgPlaneStorage &storage) {
    const size_t component_bytes =
        tensor_type ==
                ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16
            ? sizeof(uint16_t)
            : sizeof(float);
    const size_t row_bytes =
        static_cast<size_t>(width) * component_bytes;
    copyZimgRows(
        static_cast<const uint8_t *>(tensor_data),
        static_cast<ptrdiff_t>(row_bytes),
        static_cast<uint8_t *>(storage.planes[0]),
        storage.strides[0],
        height, row_bytes);
}

void fillZimgAlphaOpaque(
    ZimgPlaneStorage &storage,
    const zimg_image_format &format) {
    const uint16_t half_opaque = 0x3c00u;
    for (uint32_t y = 0; y < format.height; ++y) {
        uint8_t *row =
            static_cast<uint8_t *>(storage.planes[3]) +
            static_cast<size_t>(y) *
                storage.strides[3];
        for (uint32_t x = 0; x < format.width; ++x) {
            if (format.pixel_type == ZIMG_PIXEL_BYTE) {
                row[x] = 0xffu;
            } else if (format.pixel_type ==
                       ZIMG_PIXEL_WORD) {
                const uint16_t value =
                    static_cast<uint16_t>(
                        (1u << format.depth) - 1u);
                std::memcpy(
                    row + static_cast<size_t>(x) * 2,
                    &value, sizeof(value));
            } else if (format.pixel_type ==
                       ZIMG_PIXEL_HALF) {
                std::memcpy(
                    row + static_cast<size_t>(x) * 2,
                    &half_opaque, sizeof(half_opaque));
            } else {
                const float value = 1.0f;
                std::memcpy(
                    row + static_cast<size_t>(x) * 4,
                    &value, sizeof(value));
            }
        }
    }
}

zimg_image_format makeZimgYFormat(
    uint32_t width,
    uint32_t height,
    int bits,
    int32_t color_range) {
    zimg_image_format format{};
    zimg_image_format_default(
        &format, ZIMG_API_VERSION);
    format.width = width;
    format.height = height;
    format.pixel_type =
        bits == 8 ? ZIMG_PIXEL_BYTE : ZIMG_PIXEL_WORD;
    format.color_family = ZIMG_COLOR_GREY;
    format.matrix_coefficients = ZIMG_MATRIX_BT709;
    format.transfer_characteristics =
        ZIMG_TRANSFER_BT709;
    format.color_primaries = ZIMG_PRIMARIES_BT709;
    format.depth = static_cast<unsigned>(bits);
    format.pixel_range =
        color_range == K7SENGINE_COLOR_RANGE_LIMITED
            ? ZIMG_RANGE_LIMITED
            : ZIMG_RANGE_FULL;
    return format;
}

void convertLumaTensorToK7sImage(
    K7sEngine_Session *session,
    const void *tensor_data,
    ONNXTensorElementDataType tensor_type,
    uint32_t width,
    uint32_t height,
    int32_t output_format,
    int32_t output_range,
    const K7sEngine_Frame &reference,
    K7sEngine_ProcessedImage *output) {
    const ZimgExternalFormat external =
        zimgExternalFormat(output_format);
    const bool need_alpha = external.alpha;
    const bool reference_has_alpha =
        zimgExternalFormat(
            reference.pixel_format).alpha;

    if (external.yuv) {
        const zimg_image_format reference_format =
            makeZimgExternalFormat(
                reference.pixel_format,
                reference.width, reference.height,
                reference.color_range,
                reference.chroma_location);
        const zimg_image_format final_destination_format =
            makeZimgExternalFormat(
                output_format, width, height,
                output_range, reference.chroma_location);
        zimg_image_format destination_format =
            final_destination_format;
        if (need_alpha && !reference_has_alpha) {
            destination_format.alpha =
                ZIMG_ALPHA_NONE;
        }
        session->external_output_storage.allocate(
            final_destination_format);
        session->reference_to_tensor_converter.configure(
            reference_format, destination_format);
        const zimg_image_buffer_const reference_input =
            prepareExternalZimgInput(
                reference,
                session->external_input_storage,
                reference_format);
        auto destination =
            session->external_output_storage.writable();
        session->reference_to_tensor_converter.convert(
            reference_input, destination);

        const zimg_image_format luma_source_format =
            makeZimgTensorFormat(
                1, tensor_type, width, height);
        const zimg_image_format luma_destination_format =
            makeZimgYFormat(
                width, height, external.bits, output_range);
        session->luma_to_image_converter.configure(
            luma_source_format,
            luma_destination_format);
        const auto luma_source =
            prepareTensorZimgInput(
                tensor_data, tensor_type, 1,
                width, height,
                session->tensor_output_storage,
                luma_source_format);
        zimg_image_buffer luma_destination{};
        luma_destination.version = ZIMG_API_VERSION;
        luma_destination.plane[0].data =
            session->external_output_storage.planes[0];
        luma_destination.plane[0].stride =
            session->external_output_storage.strides[0];
        luma_destination.plane[0].mask =
            ZIMG_BUFFER_MAX;
        session->luma_to_image_converter.convert(
            luma_source, luma_destination);

        if (need_alpha && !reference_has_alpha) {
            fillZimgAlphaOpaque(
                session->external_output_storage,
                final_destination_format);
        }
        writeZimgPlanesToProcessedImage(
            output_format, width, height,
            session->external_output_storage,
            final_destination_format, output);
        return;
    }

    zimg_image_format intermediate_format =
        makeZimgTensorFormat(
            3, tensor_type,
            width, height, true, need_alpha);
    session->reference_storage.allocate(
        intermediate_format);
    const zimg_image_format reference_format =
        makeZimgExternalFormat(
            reference.pixel_format,
            reference.width, reference.height,
            reference.color_range,
            reference.chroma_location);
    zimg_image_format intermediate_without_source_alpha =
        intermediate_format;
    if (need_alpha && !reference_has_alpha) {
        intermediate_without_source_alpha.alpha =
            ZIMG_ALPHA_NONE;
    }
    session->reference_to_tensor_converter.configure(
        reference_format,
        intermediate_without_source_alpha);
    const zimg_image_buffer_const reference_input =
        prepareExternalZimgInput(
            reference,
            session->external_input_storage,
            reference_format);
    auto intermediate_output =
        session->reference_storage.writable();
    session->reference_to_tensor_converter.convert(
        reference_input, intermediate_output);
    copyTensorPlaneToZimgStorage(
        tensor_data, tensor_type, width, height,
        session->reference_storage);
    if (need_alpha && !reference_has_alpha) {
        fillZimgAlphaOpaque(
            session->reference_storage,
            intermediate_format);
    }

    const zimg_image_format destination_format =
        makeZimgExternalFormat(
            output_format, width, height,
            output_range, reference.chroma_location);
    session->tensor_to_image_converter.configure(
        intermediate_format, destination_format);
    session->external_output_storage.allocate(
        destination_format);
    auto destination =
        session->external_output_storage.writable();
    const auto intermediate_input =
        session->reference_storage.readable();
    session->tensor_to_image_converter.convert(
        intermediate_input, destination);
    writeZimgPlanesToProcessedImage(
        output_format, width, height,
        session->external_output_storage,
        destination_format, output);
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
                    session->inferenceAllocator(), input_shape,
                    std::size(input_shape), session->input_metadata.type,
                    &input_value),
                "create luma input tensor");
        }
        void *input_buffer = nullptr;
        session->status(
            session->api->GetTensorMutableData(
                input_value, &input_buffer),
            "read luma input tensor data");
        const size_t component_bytes =
            input_is_fp16 ? sizeof(uint16_t) : sizeof(float);
        const size_t reusable_frames =
            using_tensor_cache
                ? session->reusableInputFramePrefix(
                      frames, frame_count)
                : 0;
        if (reusable_frames) {
            std::memmove(
                input_buffer,
                static_cast<uint8_t *>(input_buffer) +
                    (frame_count - reusable_frames) *
                        pixel_count * component_bytes,
                reusable_frames *
                    pixel_count * component_bytes);
        }
        for (uint32_t frame_index =
                 static_cast<uint32_t>(reusable_frames);
             frame_index < frame_count;
             ++frame_index) {
            convertK7sFrameToTensor(
                session, frames[frame_index], 1,
                session->input_metadata.type,
                static_cast<uint8_t *>(input_buffer) +
                    frame_index * pixel_count *
                        component_bytes);
        }

        session->runInference(
            input_value, &output_value);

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
        if (output_dimensions.size() != 4 ||
            output_dimensions[0] != 1 ||
            output_dimensions[1] != 1 ||
            output_dimensions[2] <= 0 ||
            output_dimensions[3] <= 0 ||
            output_dimensions[2] > UINT32_MAX ||
            output_dimensions[3] > UINT32_MAX) {
            throwError(
                "luma model output must contain one channel");
        }
        convertLumaTensorToK7sImage(
            session,
            output_data, output_type,
            static_cast<uint32_t>(output_dimensions[3]),
            static_cast<uint32_t>(output_dimensions[2]),
            output_format,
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
                    session->inferenceAllocator(), input_shape,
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
        const size_t component_bytes =
            input_is_fp16 ? sizeof(uint16_t) : sizeof(float);
        for (uint32_t frame_index =
                 static_cast<uint32_t>(reusable_frames);
             frame_index < frame_count;
             ++frame_index) {
            convertK7sFrameToTensor(
                session, frames[frame_index],
                session->output_channels,
                session->input_metadata.type,
                static_cast<uint8_t *>(input_buffer) +
                    frame_index * samples_per_frame *
                        component_bytes);
        }

        session->runInference(
            input_value, &output_value);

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
        if (output_dimensions.size() != 4 ||
            output_dimensions[0] != 1 ||
            output_dimensions[1] != 3) {
            throwError(
                "RGB model output must contain three channels");
        }
        convertTensorToK7sImage(
            session, output_data, output_type, 3,
            static_cast<uint32_t>(output_dimensions[3]),
            static_cast<uint32_t>(output_dimensions[2]),
            output_format, output_range,
            frames[frame_count / 2], output);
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
    session->ensureInferenceSession(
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

