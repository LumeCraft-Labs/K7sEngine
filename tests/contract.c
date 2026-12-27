#include "k7sengine/k7sengine.h"

#include <stdio.h>
#include <string.h>

static void ignore_progress(void *user_data, const char *message)
{
    (void)user_data;
    (void)message;
}

int main(void)
{
    if (K7sEngine_GetAbiVersion() != K7SENGINE_ABI_VERSION) {
        fprintf(stderr, "unexpected ABI version\n");
        return 1;
    }
    if (strcmp(K7sEngine_GetVersion(), K7SENGINE_VERSION) != 0) {
        fprintf(stderr, "unexpected engine version\n");
        return 1;
    }
    K7sEngine_Session *session = NULL;
    if (K7sEngine_CreateWithProgress(
            NULL, &session, ignore_progress, NULL) !=
        K7SENGINE_INVALID_ARGUMENT) {
        fprintf(stderr, "progress creation contract failed\n");
        return 1;
    }

    K7sEngine_OutputOptions output_options = {0};
    output_options.struct_size = sizeof(output_options);
    output_options.pixel_format = K7SENGINE_PIXEL_FORMAT_RGBA32;
    output_options.quality_mode = K7SENGINE_QUALITY_STANDARD;
    output_options.color_range = K7SENGINE_COLOR_RANGE_FULL;
    K7sEngine_ProcessedImage processed;
    processed.struct_size = sizeof(processed);
    if (K7sEngine_Process(
            NULL, NULL, 0, &output_options, &processed) !=
        K7SENGINE_INVALID_ARGUMENT) {
        fprintf(stderr, "multi-format argument contract failed\n");
        return 1;
    }
    K7sEngine_FreeProcessedImage(&processed);
    return 0;
}

