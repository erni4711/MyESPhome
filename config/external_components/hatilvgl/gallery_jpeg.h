#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

bool gallery_decode_large_jpeg(const uint8_t *data, size_t size,
                               uint8_t **pixels, uint32_t *width,
                               uint32_t *height, int *error);

// Reads start at the JPEG SOI marker; a null buffer requests skipping bytes.
typedef size_t (*GalleryJpegRead)(void *context, uint8_t *buffer, size_t size);

bool gallery_decode_jpeg_stream(GalleryJpegRead read, void *context,
                                const uint8_t *prefix, size_t prefix_size,
                                uint8_t **pixels, uint32_t *width,
                                uint32_t *height, int *error);

#ifdef __cplusplus
}
#endif
