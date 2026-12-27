#ifndef K7SENGINE_K7SENGINE_H
#define K7SENGINE_K7SENGINE_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#if defined(K7SENGINE_BUILDING)
#define K7SENGINE_API __declspec(dllexport)
#else
#define K7SENGINE_API __declspec(dllimport)
#endif
#else
#define K7SENGINE_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define K7SENGINE_ABI_VERSION 1
#define K7SENGINE_VERSION "0.1.0"

enum K7sEngine_Status {
    K7SENGINE_OK = 0,
    K7SENGINE_INVALID_ARGUMENT = 1,
    K7SENGINE_NOT_IMPLEMENTED = 2,
    K7SENGINE_RUNTIME_ERROR = 3,
    K7SENGINE_MODEL_ERROR = 4,
    K7SENGINE_PROVIDER_ERROR = 5,
    K7SENGINE_OUT_OF_MEMORY = 6,
    K7SENGINE_ABI_MISMATCH = 7
};

enum K7sEngine_Backend {
    K7SENGINE_BACKEND_DML = 1,
    K7SENGINE_BACKEND_CUDA = 2,
    K7SENGINE_BACKEND_TENSORRT = 3
};

enum K7sEngine_TensorType {
    K7SENGINE_TENSOR_FP32 = 1,
    K7SENGINE_TENSOR_FP16 = 10
};

enum K7sEngine_PixelFormat {
    K7SENGINE_PIXEL_FORMAT_RGB24 = 1,
    K7SENGINE_PIXEL_FORMAT_RGB48 = 2,
    K7SENGINE_PIXEL_FORMAT_RGBA32 = 3,
    K7SENGINE_PIXEL_FORMAT_RGBA64 = 4,
    K7SENGINE_PIXEL_FORMAT_YUVA32 = 5,
    K7SENGINE_PIXEL_FORMAT_YUV420P8 = 6,
    K7SENGINE_PIXEL_FORMAT_YUV420P10 = 7,
    K7SENGINE_PIXEL_FORMAT_YUV420P16 = 8,
    K7SENGINE_PIXEL_FORMAT_YUV422P8 = 9,
    K7SENGINE_PIXEL_FORMAT_YUV422P10 = 10,
    K7SENGINE_PIXEL_FORMAT_YUV422P16 = 11,
    K7SENGINE_PIXEL_FORMAT_YUV444P8 = 12,
    K7SENGINE_PIXEL_FORMAT_YUV444P10 = 13,
    K7SENGINE_PIXEL_FORMAT_YUV444P16 = 14,
    K7SENGINE_PIXEL_FORMAT_YUVA444P8 = 15,
    K7SENGINE_PIXEL_FORMAT_YUVA444P16 = 16,
    K7SENGINE_PIXEL_FORMAT_GBRP8 = 17,
    K7SENGINE_PIXEL_FORMAT_GBRP10 = 18,
    K7SENGINE_PIXEL_FORMAT_GBRP16 = 19
};

enum K7sEngine_QualityMode {
    K7SENGINE_QUALITY_AUTO = 0,
    K7SENGINE_QUALITY_STANDARD = 1,
    K7SENGINE_QUALITY_HIGH = 2,
    K7SENGINE_QUALITY_EFFICIENT = 3
};

enum K7sEngine_ColorRange {
    K7SENGINE_COLOR_RANGE_UNKNOWN = 0,
    K7SENGINE_COLOR_RANGE_FULL = 1,
    K7SENGINE_COLOR_RANGE_LIMITED = 2
};

enum K7sEngine_ChromaLocation {
    K7SENGINE_CHROMA_UNKNOWN = 0,
    K7SENGINE_CHROMA_LEFT = 1,
    K7SENGINE_CHROMA_CENTER = 2,
    K7SENGINE_CHROMA_TOP_LEFT = 3,
    K7SENGINE_CHROMA_TOP_CENTER = 4,
    K7SENGINE_CHROMA_BOTTOM_LEFT = 5,
    K7SENGINE_CHROMA_BOTTOM_CENTER = 6
};

typedef struct K7sEngine_Session K7sEngine_Session;

typedef struct K7sEngine_CreateOptions {
    uint32_t struct_size;
    const char *model_path;
    const char *runtime_path;
    int32_t backend;
    int32_t device_id;
    int32_t thread_count;
    uint32_t input_width;
    uint32_t input_height;
} K7sEngine_CreateOptions;

typedef struct K7sEngine_ModelInfo {
    uint32_t struct_size;
    int32_t input_channels;
    int32_t output_channels;
    int32_t temporal_frames;
    int32_t input_tensor_type;
    int32_t output_tensor_type;
    int64_t static_input_width;
    int64_t static_input_height;
    int64_t static_output_width;
    int64_t static_output_height;
} K7sEngine_ModelInfo;

typedef struct K7sEngine_Frame {
    uint32_t struct_size;
    int32_t pixel_format;
    uint32_t width;
    uint32_t height;
    const uint8_t *planes[4];
    int32_t strides[4];
    int32_t color_range;
    int32_t chroma_location;
    uint64_t frame_id;
} K7sEngine_Frame;

typedef struct K7sEngine_OutputOptions {
    uint32_t struct_size;
    int32_t pixel_format;
    int32_t quality_mode;
    int32_t color_range;
} K7sEngine_OutputOptions;

typedef struct K7sEngine_ProcessedImage {
    uint32_t struct_size;
    int32_t pixel_format;
    uint32_t width;
    uint32_t height;
    uint8_t *allocation;
    uint8_t *planes[4];
    int32_t strides[4];
} K7sEngine_ProcessedImage;

typedef void (*K7sEngine_ProgressCallback)(
    void *user_data, const char *message);

K7SENGINE_API uint32_t K7sEngine_GetAbiVersion(void);
K7SENGINE_API const char *K7sEngine_GetVersion(void);
K7SENGINE_API const char *K7sEngine_GetLastError(void);

K7SENGINE_API int K7sEngine_Create(
    const K7sEngine_CreateOptions *options,
    K7sEngine_Session **session);

K7SENGINE_API int K7sEngine_CreateWithProgress(
    const K7sEngine_CreateOptions *options,
    K7sEngine_Session **session,
    K7sEngine_ProgressCallback progress_callback,
    void *progress_user_data);

K7SENGINE_API void K7sEngine_Destroy(K7sEngine_Session *session);

K7SENGINE_API int K7sEngine_GetModelInfo(
    const K7sEngine_Session *session,
    K7sEngine_ModelInfo *info);

K7SENGINE_API int K7sEngine_Process(
    K7sEngine_Session *session,
    const K7sEngine_Frame *frames,
    uint32_t frame_count,
    const K7sEngine_OutputOptions *output_options,
    K7sEngine_ProcessedImage *output);

K7SENGINE_API void K7sEngine_FreeProcessedImage(
    K7sEngine_ProcessedImage *image);

#ifdef __cplusplus
}
#endif

#endif

