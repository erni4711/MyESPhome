const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const {spawnSync} = require('node:child_process');
const test = require('node:test');
const assert = require('node:assert/strict');

const config = path.resolve(__dirname, '..', '..', '..');
const lvgl = path.join(config, '.esphome', 'build', 'esp32p4-10i1-rev1',
  'managed_components', 'lvgl__lvgl');
const gcc = spawnSync('gcc', ['--version']);
const pillow = spawnSync('python', ['-c', 'import PIL']);

test('large JPEG is decoded to a bounded RGB565 frame',
  {skip: gcc.error || pillow.status !== 0 || !fs.existsSync(lvgl)}, () => {
    const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'hati-jpeg-test-'));
    try {
      fs.mkdirSync(path.join(temp, 'freertos'));
      fs.writeFileSync(path.join(temp, 'esp_heap_caps.h'), `
#include <stdlib.h>
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_SPIRAM 2
#define MALLOC_CAP_8BIT 4
extern size_t jpeg_test_max_alloc;
static inline void *heap_caps_malloc(size_t n, int caps) {
  return (caps & MALLOC_CAP_INTERNAL) || n > jpeg_test_max_alloc ? NULL : malloc(n);
}
static inline void heap_caps_free(void *p) { free(p); }
`);
      fs.writeFileSync(path.join(temp, 'freertos', 'FreeRTOS.h'), '');
      fs.writeFileSync(path.join(temp, 'freertos', 'task.h'),
        'static inline void vTaskDelay(int ticks) { (void)ticks; }\n');
      const harness = path.join(temp, 'test.c');
      fs.writeFileSync(harness, `
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "gallery_jpeg.h"
size_t jpeg_test_max_alloc = SIZE_MAX;
static int color_code(uint16_t color) {
  int red = (color >> 11) > 20;
  int green = ((color >> 5) & 63) > 40;
  int blue = (color & 31) > 20;
  return red ? (green ? 'Y' : 'R') : (green ? 'G' : (blue ? 'B' : '?'));
}
int main(int argc, char **argv) {
  if (argc != 10) return 1;
  FILE *f = fopen(argv[1], "rb");
  if (!f) return 2;
  fseek(f, 0, SEEK_END); long size = ftell(f); rewind(f);
  uint8_t *input = malloc(size);
  if (!input || fread(input, 1, size, f) != (size_t)size) return 3;
  fclose(f);
  uint8_t *pixels = NULL; uint32_t width = 0, height = 0;
  if (!gallery_decode_large_jpeg(input, size, &pixels, &width, &height, NULL)) return 4;
  if (width != 1000 || height != 750) return 5;
  uint16_t color = pixels[0] | ((uint16_t)pixels[1] << 8);
  if ((color >> 11) < 20 || ((color >> 5) & 63) < 12 || (color & 31) > 8) return 6;
  free(pixels); pixels = NULL;
  if (gallery_decode_large_jpeg(input, 16, &pixels, &width, &height, NULL)) return 7;
  free(input);
  for (int orientation = 1; orientation <= 8; ++orientation) {
    f = fopen(argv[orientation + 1], "rb");
    if (!f) return 8;
    fseek(f, 0, SEEK_END); size = ftell(f); rewind(f);
    input = malloc(size);
    if (!input || fread(input, 1, size, f) != (size_t)size) return 9;
    fclose(f);
    if (!gallery_decode_large_jpeg(input, size, &pixels, &width, &height, NULL)) return 10;
    if (width != (orientation >= 5 ? 750U : 1000U) ||
        height != (orientation >= 5 ? 1000U : 750U)) return 11;
    size_t last = (width * height - 1) * 2;
    uint16_t first = pixels[0] | ((uint16_t)pixels[1] << 8);
    uint16_t final = pixels[last] | ((uint16_t)pixels[last + 1] << 8);
    if (color_code(first) != "RBYGRGYB"[orientation - 1] ||
        color_code(final) != "YGRBYBRG"[orientation - 1]) return 12;
    free(pixels); pixels = NULL; free(input);
  }
  f = fopen(argv[1], "rb");
  if (!f) return 13;
  fseek(f, 0, SEEK_END); size = ftell(f); rewind(f);
  input = malloc(size);
  if (!input || fread(input, 1, size, f) != (size_t)size) return 14;
  fclose(f);
  jpeg_test_max_alloc = 400000;
  if (!gallery_decode_large_jpeg(input, size, &pixels, &width, &height, NULL) ||
      width != 500 || height != 375) return 15;
  free(pixels); free(input);
  return 0;
}
`);
      const image = path.join(temp, 'large.jpg');
      const oriented = Array.from({length: 8},
        (_, index) => path.join(temp, `orientation-${index + 1}.jpg`));
      const fixture = spawnSync('python', ['-c',
        `from PIL import Image, ImageDraw
import sys
Image.new("RGB", (4000, 3000), (180, 70, 30)).save(sys.argv[1])
im = Image.new("RGB", (4000, 3000), "red")
ImageDraw.Draw(im).rectangle((2000, 0, 3999, 2999), fill="blue")
ImageDraw.Draw(im).rectangle((0, 1500, 1999, 2999), fill="lime")
ImageDraw.Draw(im).rectangle((2000, 1500, 3999, 2999), fill="yellow")
for i, path in enumerate(sys.argv[2:], 1):
    exif = Image.Exif()
    exif[274] = i
    im.save(path, exif=exif)`,
        image, ...oriented], {encoding: 'utf8'});
      assert.equal(fixture.status, 0, fixture.stderr);
      const executable = path.join(temp, 'jpeg-test');
      const build = spawnSync('gcc', ['-std=c11', '-O2',
        '-DCONFIG_IDF_TARGET_ESP32P4', '-DLV_CONF_SKIP',
        '-I', temp, '-I', lvgl, '-I', path.resolve(__dirname, '..'),
        path.resolve(__dirname, '..', 'gallery_jpeg.c'), harness, '-o', executable],
      {encoding: 'utf8'});
      assert.equal(build.status, 0, build.stderr);
      const run = spawnSync(executable, [image, ...oriented], {encoding: 'utf8'});
      assert.equal(run.status, 0, run.stderr);
    } finally {
      fs.rmSync(temp, {recursive: true, force: true});
    }
  });

test('media download grows when doubling exceeds available PSRAM',
  {skip: spawnSync('g++', ['--version']).error}, () => {
    const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'hati-download-test-'));
    try {
      const source = fs.readFileSync(path.resolve(__dirname, '..', 'tiles_lvgl.cpp'), 'utf8');
      const start = source.indexOf('struct MediaArtworkDownload {');
      const end = source.indexOf('\nesp_err_t media_artwork_http_event', start);
      assert.ok(start >= 0 && end > start);
      const harness = path.join(temp, 'test.cpp');
      fs.writeFileSync(harness, `
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
constexpr size_t kMaxMediaArtworkBytes = 10 * 1024 * 1024;
static void *heap_caps_realloc(void *ptr, size_t size, int) {
  return size > 5 * 1024 * 1024 ? nullptr : realloc(ptr, size);
}
static void heap_caps_free(void *ptr) { free(ptr); }
${source.slice(start, end)}
int main() {
  MediaArtworkDownload download;
  std::vector<uint8_t> chunk(1024 * 1024, 42);
  for (int i = 0; i < 5; ++i)
    if (!download.append(chunk.data(), chunk.size())) return 1;
  if (download.size != 5 * 1024 * 1024 ||
      download.data[0] != 42 || download.data[download.size - 1] != 42) return 2;
  if (download.append(chunk.data(), chunk.size()) || !download.failed) return 3;
  return 0;
}
`);
      const executable = path.join(temp, 'download-test');
      const build = spawnSync('g++', ['-std=c++17', '-O2', harness, '-o', executable],
        {encoding: 'utf8'});
      assert.equal(build.status, 0, build.stderr);
      const run = spawnSync(executable, [], {encoding: 'utf8'});
      assert.equal(run.status, 0, run.stderr);
    } finally {
      fs.rmSync(temp, {recursive: true, force: true});
    }
  });
