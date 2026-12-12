#include "gallery_jpeg.h"

#if defined(CONFIG_IDF_TARGET_ESP32P4)

#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>

#define LV_USE_TJPGD 1
#define jd_prepare gallery_jd_prepare
#define jd_decomp gallery_jd_decomp
#define jd_restart gallery_jd_restart
#define jd_mcu_load gallery_jd_mcu_load
#define jd_mcu_output gallery_jd_mcu_output
#include <src/libs/tjpgd/tjpgd.h>
#undef JD_USE_SCALE
#define JD_USE_SCALE 1
#include <src/libs/tjpgd/tjpgd.c>

typedef struct {
  const uint8_t *input;
  size_t size;
  size_t offset;
  GalleryJpegRead read;
  void *reader;
  uint8_t *output;
  uint32_t output_width;
  uint32_t source_width;
  uint32_t source_height;
  unsigned orientation;
  unsigned blocks;
} GalleryJpegContext;

static uint16_t gallery_exif_u16(const uint8_t *p, bool little) {
  return little ? (uint16_t) (p[0] | ((uint16_t) p[1] << 8))
                : (uint16_t) (((uint16_t) p[0] << 8) | p[1]);
}

static uint32_t gallery_exif_u32(const uint8_t *p, bool little) {
  if (little)
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) |
           ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
  return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) |
         ((uint32_t) p[2] << 8) | p[3];
}

static unsigned gallery_jpeg_orientation(const uint8_t *data, size_t size,
                                         bool *complete) {
  if (complete != NULL) *complete = false;
  if (size < 2 || data[0] != 0xff || data[1] != 0xd8) return 1;
  size_t offset = 2;
  while (offset + 4 <= size) {
    if (data[offset++] != 0xff) return 1;
    while (offset < size && data[offset] == 0xff) ++offset;
    if (offset >= size) return 1;
    const uint8_t marker = data[offset++];
    if (marker == 0xda || marker == 0xd9) {
      if (complete != NULL) *complete = true;
      break;
    }
    if (marker == 0x01 || (marker >= 0xd0 && marker <= 0xd8)) continue;
    if (offset + 2 > size) return 1;
    const size_t length = ((size_t) data[offset] << 8) | data[offset + 1];
    if (length < 2 || length > size - offset) return 1;
    if (marker == 0xe1 && length >= 16 &&
        memcmp(data + offset + 2, "Exif\0\0", 6) == 0) {
      if (complete != NULL) *complete = true;
      const uint8_t *tiff = data + offset + 8;
      const size_t tiff_size = length - 8;
      const bool little = tiff[0] == 'I' && tiff[1] == 'I';
      if ((!little && !(tiff[0] == 'M' && tiff[1] == 'M')) ||
          gallery_exif_u16(tiff + 2, little) != 42) return 1;
      const uint32_t ifd_offset = gallery_exif_u32(tiff + 4, little);
      if (ifd_offset > tiff_size || tiff_size - ifd_offset < 2) return 1;
      const uint16_t count = gallery_exif_u16(tiff + ifd_offset, little);
      size_t entry = (size_t) ifd_offset + 2;
      for (uint16_t i = 0; i < count && entry <= tiff_size &&
                           tiff_size - entry >= 12; ++i, entry += 12) {
        if (gallery_exif_u16(tiff + entry, little) == 0x0112 &&
            gallery_exif_u16(tiff + entry + 2, little) == 3 &&
            gallery_exif_u32(tiff + entry + 4, little) == 1) {
          const unsigned orientation = gallery_exif_u16(tiff + entry + 8, little);
          return orientation >= 1 && orientation <= 8 ? orientation : 1;
        }
      }
      return 1;
    }
    offset += length;
  }
  return 1;
}

static size_t gallery_jpeg_input(JDEC *decoder, uint8_t *buffer, size_t size) {
  GalleryJpegContext *ctx = (GalleryJpegContext *) decoder->device;
  if (ctx->read != NULL) return ctx->read(ctx->reader, buffer, size);
  const size_t available = ctx->size - ctx->offset;
  if (size > available) size = available;
  if (buffer != NULL) memcpy(buffer, ctx->input + ctx->offset, size);
  ctx->offset += size;
  return size;
}

static int gallery_jpeg_output(JDEC *decoder, void *bitmap, JRECT *rect) {
  GalleryJpegContext *ctx = (GalleryJpegContext *) decoder->device;
  const uint8_t *src = (const uint8_t *) bitmap;
  const size_t block_width = (size_t) rect->right - rect->left + 1;
  const size_t block_height = (size_t) rect->bottom - rect->top + 1;
  for (size_t y = 0; y < block_height; ++y) {
    for (size_t x = 0; x < block_width; ++x) {
      const size_t src_index = (y * block_width + x) * 3;
      const uint16_t color = (uint16_t) (((src[src_index + 2] & 0xF8) << 8) |
          ((src[src_index + 1] & 0xFC) << 3) | (src[src_index] >> 3));
      const uint32_t sx = rect->left + x;
      const uint32_t sy = rect->top + y;
      uint32_t dx = sx;
      uint32_t dy = sy;
      switch (ctx->orientation) {
        case 2: dx = ctx->source_width - 1 - sx; break;
        case 3: dx = ctx->source_width - 1 - sx;
                dy = ctx->source_height - 1 - sy; break;
        case 4: dy = ctx->source_height - 1 - sy; break;
        case 5: dx = sy; dy = sx; break;
        case 6: dx = ctx->source_height - 1 - sy; dy = sx; break;
        case 7: dx = ctx->source_height - 1 - sy;
                dy = ctx->source_width - 1 - sx; break;
        case 8: dx = sy; dy = ctx->source_width - 1 - sx; break;
      }
      const size_t offset = ((size_t) dy * ctx->output_width + dx) * 2;
      memcpy(ctx->output + offset, &color, sizeof(color));
    }
  }
  if (++ctx->blocks % 128 == 0) vTaskDelay(1);
  return 1;
}

static bool gallery_decode_jpeg(GalleryJpegContext *ctx,
                                uint8_t **pixels, uint32_t *width,
                                uint32_t *height, int *error) {
  if (error != NULL) *error = -1;
  if (pixels == NULL || width == NULL || height == NULL) return false;
  *pixels = NULL;
  void *work = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (work == NULL) {
    if (error != NULL) *error = -2;
    return false;
  }
  JDEC decoder = {0};
  JRESULT result = gallery_jd_prepare(&decoder, gallery_jpeg_input, work, 8192, ctx);
  unsigned scale = 0;
  if (result == JDR_OK) {
    while (scale < 3 &&
           (size_t) (decoder.width >> scale) * (decoder.height >> scale) >
               1920U * 1088U)
      ++scale;
    for (;;) {
      ctx->source_width = decoder.width >> scale;
      ctx->source_height = decoder.height >> scale;
      *width = ctx->orientation >= 5 ? ctx->source_height : ctx->source_width;
      *height = ctx->orientation >= 5 ? ctx->source_width : ctx->source_height;
      if (*width == 0 || *height == 0 ||
          (size_t) *width * *height > 1920U * 1088U) {
        result = JDR_PAR;
        break;
      }
      ctx->output = heap_caps_malloc((size_t) *width * *height * 2,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (ctx->output != NULL) {
        ctx->output_width = *width;
        break;
      }
      if (scale == 3) {
        heap_caps_free(work);
        if (error != NULL) *error = -3;
        return false;
      }
      ++scale;
    }
  }
  if (result == JDR_OK)
    result = gallery_jd_decomp(&decoder, gallery_jpeg_output, scale);
  heap_caps_free(work);
  if (result != JDR_OK) {
    if (error != NULL) *error = (int) result;
    heap_caps_free(ctx->output);
    return false;
  }
  *pixels = ctx->output;
  if (error != NULL) *error = 0;
  return true;
}

bool gallery_decode_large_jpeg(const uint8_t *data, size_t size,
                               uint8_t **pixels, uint32_t *width,
                               uint32_t *height, int *error) {
  if (error != NULL) *error = -1;
  if (data == NULL || size == 0) return false;
  GalleryJpegContext ctx = {0};
  ctx.input = data;
  ctx.size = size;
  ctx.orientation = gallery_jpeg_orientation(data, size, NULL);
  return gallery_decode_jpeg(&ctx, pixels, width, height, error);
}

bool gallery_decode_jpeg_stream(GalleryJpegRead read, void *context,
                                const uint8_t *prefix, size_t prefix_size,
                                uint8_t **pixels, uint32_t *width,
                                uint32_t *height, int *error) {
  if (error != NULL) *error = -1;
  if (read == NULL || prefix == NULL || prefix_size == 0 ||
      pixels == NULL || width == NULL || height == NULL) return false;
  *pixels = NULL;
  bool complete = false;
  GalleryJpegContext ctx = {0};
  ctx.orientation = gallery_jpeg_orientation(prefix, prefix_size, &complete);
  if (!complete) {
    if (error != NULL) *error = -4;
    return false;
  }
  ctx.read = read;
  ctx.reader = context;
  return gallery_decode_jpeg(&ctx, pixels, width, height, error);
}

#endif
