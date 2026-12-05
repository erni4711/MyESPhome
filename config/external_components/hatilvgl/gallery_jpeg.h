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

#ifdef __cplusplus
}
#endif
