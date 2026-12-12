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
#include <string.h>
#include "gallery_jpeg.h"
size_t jpeg_test_max_alloc = SIZE_MAX;
typedef struct { const uint8_t *data; size_t size, offset; } TestReader;
static size_t test_read(void *context, uint8_t *buffer, size_t size) {
  TestReader *reader = context;
  if (size > reader->size - reader->offset) size = reader->size - reader->offset;
  if (buffer) memcpy(buffer, reader->data + reader->offset, size);
  reader->offset += size;
  return size;
}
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
    free(pixels); pixels = NULL;
    TestReader reader = {input, (size_t)size, 0};
    if (!gallery_decode_jpeg_stream(test_read, &reader, input, size,
                                    &pixels, &width, &height, NULL)) return 16;
    if (width != (orientation >= 5 ? 750U : 1000U) ||
        height != (orientation >= 5 ? 1000U : 750U)) return 17;
    first = pixels[0] | ((uint16_t)pixels[1] << 8);
    final = pixels[last] | ((uint16_t)pixels[last + 1] << 8);
    if (color_code(first) != "RBYGRGYB"[orientation - 1] ||
        color_code(final) != "YGRBYBRG"[orientation - 1]) return 18;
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

test('progressive JPEG decoding fits fragmented PSRAM without changing decoded pixels',
  {skip: spawnSync('g++', ['--version']).error || pillow.status !== 0}, () => {
    const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'hati-progressive-memory-'));
    try {
      const source = path.join(temp, 'memory.cpp');
      fs.writeFileSync(source, `
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>
static size_t budget = SIZE_MAX, max_allocation = SIZE_MAX, used = 0, peak = 0;
static std::unordered_map<void *, size_t> allocations;
static void *test_malloc(size_t n) {
  if (n > budget - used || n > max_allocation) return nullptr;
  void *p = malloc(n);
  if (p) { allocations[p] = n; used += n; peak = std::max(peak, used); }
  return p;
}
static void test_free(void *p) {
  if (p) { used -= allocations.at(p); allocations.erase(p); free(p); }
}
static void *test_realloc(void *p, size_t n) {
  void *result = test_malloc(n);
  if (result) { if (p) memcpy(result, p, std::min(n, allocations.at(p))); test_free(p); }
  return result;
}
#define STBI_MALLOC test_malloc
#define STBI_REALLOC test_realloc
#define STBI_FREE test_free
#define STBI_ONLY_JPEG
#define STBI_NO_SIMD
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
int main(int argc, char **argv) {
  if (argc != 2 && argc != 3) return 1;
  FILE *file = fopen(argv[1], "rb");
  if (!file) return 2;
  fseek(file, 0, SEEK_END); const size_t size = ftell(file); rewind(file);
  std::vector<uint8_t> input(size);
  if (fread(input.data(), 1, size, file) != size) return 3;
  fclose(file);
  std::vector<uint8_t> reference;
  int reference_width = 0, reference_height = 0;
  for (int run = 0; run < 2; ++run) {
    if (run) { budget = 12 * 1024 * 1024; max_allocation = 4 * 1024 * 1024; }
    peak = 0;
    int width = 0, height = 0, channels = 0;
    uint8_t *pixels = nullptr;
    if (!run) pixels = stbi_load_from_memory(input.data(), input.size(), &width, &height, &channels, 3);
    else {
#ifdef HATI_JPEG_RGB565_TEST
      pixels = stbi__jpeg_load_rgb565_from_memory(input.data(), input.size(), &width, &height);
#else
      uint8_t *rgb = stbi_load_from_memory(input.data(), input.size(), &width, &height, &channels, 3);
      if (rgb) {
        pixels = static_cast<uint8_t *>(test_malloc(static_cast<size_t>(width) * height * 2));
        if (pixels) {
          for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i) {
            const uint16_t color = ((rgb[i*3] & 0xf8) << 8) | ((rgb[i*3+1] & 0xfc) << 3) | (rgb[i*3+2] >> 3);
            memcpy(pixels+i*2, &color, sizeof(color));
          }
        }
        stbi_image_free(rgb);
      }
#endif
    }
    if (!pixels) {
      fprintf(stderr, "Progressive JPEG decode failed: %s (budget=%zu, peak=%zu)\\n",
              stbi_failure_reason(), budget, peak); return 4;
    }
    const size_t count = static_cast<size_t>(width) * height;
    if (!run) {
      reference_width = width; reference_height = height; reference.resize(count * 2);
      for (size_t i = 0; i < count; ++i) {
        const uint16_t color = ((pixels[i*3] & 0xf8) << 8) | ((pixels[i*3+1] & 0xfc) << 3) | (pixels[i*3+2] >> 3);
        memcpy(reference.data()+i*2, &color, sizeof(color));
      }
    } else if (width != reference_width || height != reference_height ||
               reference.size() != count * 2 || memcmp(reference.data(), pixels, count * 2) != 0 || peak > budget)
      return 6;
    if (!run && argc == 2) {
      if (width != 1200 || height != 1600) return 5;
      const uint8_t *red = pixels + ((height / 4) * width + width / 4) * 3;
      const uint8_t *blue = pixels + ((height / 4) * width + width * 3 / 4) * 3;
      if (red[0] < 240 || red[1] > 15 || red[2] > 15 ||
          blue[0] > 15 || blue[1] > 15 || blue[2] < 240) return 7;
    }
    stbi_image_free(pixels);
    if (used != 0 || !allocations.empty()) return 8;
  }
}
`);
      const image = path.join(temp, 'progressive.jpg');
      const fixture = spawnSync('python', ['-c',
        `from PIL import Image,ImageDraw
import sys
im=Image.new("RGB",(1200,1600),"red")
draw=ImageDraw.Draw(im)
draw.rectangle((600,0,1199,799),fill="blue")
draw.rectangle((0,800,599,1599),fill="lime")
draw.rectangle((600,800,1199,1599),fill="yellow")
im.save(sys.argv[1],quality=90,progressive=True)`, image], {encoding: 'utf8'});
      assert.equal(fixture.status, 0, fixture.stderr);
      const executable = path.join(temp, 'memory-test');
      const formatFlags = fs.readFileSync(path.resolve(__dirname, '..', 'stb_image.h'), 'utf8')
        .includes('stbi__jpeg_load_rgb565_from_memory') ? ['-DHATI_JPEG_RGB565_TEST'] : [];
      const build = spawnSync('g++', ['-std=c++17', '-O2', ...formatFlags,
        '-I', path.resolve(__dirname, '..'), source, '-o', executable], {encoding: 'utf8'});
      assert.equal(build.status, 0, build.stderr);
      const run = spawnSync(executable, [image], {encoding: 'utf8'});
      assert.equal(run.status, 0, run.stderr);
      if (process.env.HATI_GALLERY_JPEG_REPRO) {
        const actual = spawnSync(executable, [process.env.HATI_GALLERY_JPEG_REPRO, 'actual'],
          {encoding: 'utf8'});
        assert.equal(actual.status, 0, actual.stderr);
      }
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

test('Gallery streams a JPEG larger than available PSRAM into a bounded frame',
  {skip: gcc.error || pillow.status !== 0 || !fs.existsSync(lvgl)}, () => {
    const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'hati-stream-test-'));
    try {
      fs.mkdirSync(path.join(temp, 'freertos'));
      fs.writeFileSync(path.join(temp, 'esp_heap_caps.h'), `
#include <stddef.h>
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_SPIRAM 2
#define MALLOC_CAP_8BIT 4
#ifdef __cplusplus
extern "C" {
#endif
void *jpeg_test_malloc(size_t, int);
void jpeg_test_free(void *);
#ifdef __cplusplus
}
#endif
static inline void *heap_caps_malloc(size_t n, int caps) { return jpeg_test_malloc(n, caps); }
static inline void heap_caps_free(void *p) { jpeg_test_free(p); }
`);
      fs.writeFileSync(path.join(temp, 'freertos', 'FreeRTOS.h'), '');
      fs.writeFileSync(path.join(temp, 'freertos', 'task.h'),
        'static inline void vTaskDelay(int ticks) { (void)ticks; }\n');
      const source = fs.readFileSync(path.resolve(__dirname, '..', 'tiles_lvgl.cpp'), 'utf8');
      const downloadStart = source.indexOf('struct MediaArtworkDownload {');
      const downloadEnd = source.indexOf('\nvoid release_media_artwork(', downloadStart);
      const workerStart = source.indexOf('static void gallery_media_download_worker(');
      const workerEnd = source.indexOf('\nstatic bool gallery_start_media_download(', workerStart);
      const readerStart = source.indexOf('struct GalleryJpegHttpReader {');
      const reader = readerStart >= 0
        ? source.slice(source.lastIndexOf('#if defined(CONFIG_IDF_TARGET_ESP32P4)', readerStart), workerStart)
        : '';
      assert.ok(downloadStart >= 0 && downloadEnd > downloadStart && workerStart >= 0 && workerEnd > workerStart);
      const harness = path.join(temp, 'worker.cpp');
      fs.writeFileSync(harness, `
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include "esp_heap_caps.h"
#include "gallery_jpeg.h"
constexpr size_t budget = 2 * 1024 * 1024;
static std::unordered_map<void *, size_t> allocations;
static size_t used = 0, peak = 0;
static int scenario = 0;
static bool decoder_started = false;
static size_t largest_prefix_allocation = 0;
extern "C" void *jpeg_test_malloc(size_t n, int) {
  if (n == 8192 && used >= 65536) decoder_started = true;
  if (!decoder_started) largest_prefix_allocation = std::max(largest_prefix_allocation, n);
  if (scenario == 8 && n == 8192 && used >= 65536) return nullptr;
  if (n > budget - used) return nullptr;
  void *p = malloc(n);
  if (p) { allocations[p] = n; used += n; peak = std::max(peak, used); }
  return p;
}
extern "C" void jpeg_test_free(void *p) {
  if (p) { used -= allocations.at(p); allocations.erase(p); free(p); }
}
static void *heap_caps_realloc(void *p, size_t n, int caps) {
  void *result = jpeg_test_malloc(n, caps);
  if (result) { if (p) memcpy(result, p, std::min(n, allocations.at(p))); jpeg_test_free(p); }
  return result;
}
#define ESP_LOGW(tag, ...) do { fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\\n"); } while (0)
#define ESP_LOGD(...) ((void) 0)
constexpr int ESP_OK = 0, ESP_ERR_NO_MEM = 1, ESP_FAIL = 2;
constexpr int HTTP_EVENT_ON_DATA = 1, HTTP_METHOD_GET = 1;
constexpr int pdTRUE = 1, portMAX_DELAY = 0;
constexpr size_t kMaxMediaArtworkBytes = 512 * 1024;
constexpr size_t kMaxGalleryImageBytes = 10 * 1024 * 1024;
constexpr size_t kMaxMediaArtworkPixels = 1920 * 1088;
using esp_err_t = int;
struct esp_http_client_event_t { void *user_data; int event_id; const void *data; int data_len; };
struct esp_http_client_config_t {
  const char *url; int method, timeout_ms; bool disable_auto_redirect;
  esp_err_t (*event_handler)(esp_http_client_event_t *); void *user_data;
};
struct HttpClient { FILE *file; esp_http_client_config_t config; long size; };
using esp_http_client_handle_t = HttpClient *;
static const char *fixture_path;
static esp_http_client_handle_t esp_http_client_init(esp_http_client_config_t *config) {
  FILE *f = fopen(fixture_path, "rb");
  fseek(f, 0, SEEK_END); long size = ftell(f); rewind(f);
  return new HttpClient{f, *config, size};
}
static void esp_http_client_set_header(HttpClient *, const char *, const char *) {}
static int esp_http_client_get_status_code(HttpClient *) { return scenario == 4 ? 404 : 200; }
static esp_err_t esp_http_client_open(HttpClient *, int) { return scenario == 11 ? 3 : ESP_OK; }
static int64_t esp_http_client_fetch_headers(HttpClient *c) {
  return scenario == 1 || scenario == 5 || scenario == 12 || scenario == 14 ? 0 : c->size;
}
static int esp_http_client_read(HttpClient *c, char *buffer, int n) {
  if (scenario == 2 && ftell(c->file) >= 32768) return 0;
  if (scenario == 3 && ftell(c->file) >= 65536) return -1;
  if (scenario == 10) n = std::min(n, 4093);
  const int count = fread(buffer, 1, n, c->file);
  if (count > 0 && c->config.event_handler) {
    esp_http_client_event_t event{c->config.user_data, HTTP_EVENT_ON_DATA, buffer, count};
    c->config.event_handler(&event);
  }
  return count;
}
static bool esp_http_client_is_complete_data_received(HttpClient *c) { return ftell(c->file) == c->size; }
static esp_err_t esp_http_client_perform(HttpClient *c) {
  uint8_t buffer[4096]; size_t n;
  while ((n = fread(buffer, 1, sizeof(buffer), c->file)) != 0) {
    esp_http_client_event_t event{c->config.user_data, HTTP_EVENT_ON_DATA, buffer, static_cast<int>(n)};
    if (c->config.event_handler(&event) != ESP_OK) return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}
static void esp_http_client_cleanup(HttpClient *c) { fclose(c->file); delete c; }
static const char *esp_err_to_name(int error) { return error == 3 ? "open_failure" : "test"; }
static std::string failure_log;
static bool gallery_load_failed(const std::string &, const char *, const std::string &reason) {
  failure_log += reason;
  fprintf(stderr, "%s\\n", reason.c_str()); return false;
}
static bool stbi_info_from_memory(const uint8_t *, int, int *w, int *h, int *) {
  *w = scenario == 7 ? 1000 : scenario == 16 ? 1200 : 4000;
  *h = scenario == 7 ? 750 : scenario == 16 ? 1600 : 3000; return true;
}
extern "C" unsigned char *stbi_load_from_memory(const unsigned char *, int, int *, int *, int *, int);
extern "C" void stbi_image_free(void *);
extern "C" const char *stbi_failure_reason();
struct GalleryMediaDownloadState {
  std::string url = "http://localhost/image.jpg";
  std::atomic<bool> cancelled{false};
  int mutex = 0; bool success = false, frame_allocation_failed = false, done = false;
  uint8_t *pixels = nullptr, *data = nullptr; size_t size = 0;
  uint32_t width = 0, height = 0;
  void release() {}
};
static GalleryMediaDownloadState state;
static int g_gallery_media_download_queue = 0;
struct WorkerCompleted {};
static int xQueueReceive(int, GalleryMediaDownloadState **out, int) {
  static bool received = false;
  if (received) throw WorkerCompleted{};
  received = true; *out = &state; return pdTRUE;
}
static void xSemaphoreTake(int, int) {}
static void xSemaphoreGive(int) {}
${source.slice(downloadStart, downloadEnd)}
${reader}
${source.slice(workerStart, workerEnd)}
int main(int argc, char **argv) {
  if (argc != 3) return 1;
  fixture_path = argv[1];
  scenario = atoi(argv[2]);
  try { gallery_media_download_worker(nullptr); } catch (const WorkerCompleted &) {}
  if (scenario == 2 || scenario == 3 || scenario == 4 || scenario == 8 ||
      scenario == 11 || scenario == 12 || scenario == 13 || scenario == 17 || scenario == 18) {
    const char *reason = scenario == 2 ? "Truncated HTTP stream" :
                         scenario == 3 ? "HTTP stream read failed" :
                         scenario == 4 ? "HTTP status=404" :
                         scenario == 8 ? "workspace allocation failed" :
                         scenario == 11 ? "error=open_failure" : "exceeds size limit";
    if (!state.done || state.success || state.pixels || state.data ||
        failure_log.find(reason) == std::string::npos || used != 0) return 5;
    return 0;
  }
  if (scenario == 6 || scenario == 7 || scenario == 16) {
    if (!state.done || !state.success || state.pixels || !state.data || state.size == 0) return 6;
    FILE *file = fopen(fixture_path, "rb");
    fseek(file, 0, SEEK_END); const size_t size = ftell(file); rewind(file);
    std::vector<uint8_t> original(size);
    if (fread(original.data(), 1, size, file) != size) return 8;
    fclose(file);
    if (state.size != size || memcmp(state.data, original.data(), size) != 0) {
      fprintf(stderr, "Buffered image bytes were duplicated or corrupted\\n"); return 9;
    }
    if (scenario == 7 || scenario == 16) {
      int width = 0, height = 0, channels = 0;
      unsigned char *pixels = stbi_load_from_memory(state.data, state.size, &width, &height, &channels, 3);
      if (!pixels) {
        fprintf(stderr, "Progressive JPEG decode failed: %s\\n", stbi_failure_reason()); return 10;
      }
      stbi_image_free(pixels);
      if (width != (scenario == 16 ? 1200 : 1000) ||
          height != (scenario == 16 ? 1600 : 750)) return 11;
    }
    heap_caps_free(state.data);
    return used == 0 ? 0 : 7;
  }
  if (!state.done || !state.success || !state.pixels) {
    fprintf(stderr, "JPEG larger than PSRAM was not rendered (peak=%zu)\\n", peak); return 2;
  }
  if (state.width != 1000 || state.height != 750 || peak > budget ||
      largest_prefix_allocation > 65536) return 3;
  heap_caps_free(state.pixels);
  if (used != 0) return 4;
}
`);
      const image = path.join(temp, 'large-noise.jpg');
      const progressive = path.join(temp, 'progressive.jpg');
      const png = path.join(temp, 'image.png');
      const gif = path.join(temp, 'image.gif');
      const largerJpeg = path.join(temp, 'large-encoded.jpg');
      const fixture = spawnSync('python', ['-c',
        `from PIL import Image
import random,sys
im = Image.frombytes("RGB",(4000,3000),random.Random(1).randbytes(36000000))
im.save(sys.argv[1],quality=85)
im.save(sys.argv[5],quality=95)
im.crop((0,0,1000,750)).save(sys.argv[2],quality=85,progressive=True)
Image.new("RGB",(100,100),"red").save(sys.argv[3])
Image.new("RGB",(100,100),"red").save(sys.argv[4])`,
        image, progressive, png, gif, largerJpeg], {encoding: 'utf8'});
      assert.equal(fixture.status, 0, fixture.stderr);
      assert.ok(fs.statSync(image).size > 8 * 1024 * 1024);
      assert.ok(fs.statSync(image).size < 10 * 1024 * 1024);
      assert.ok(fs.statSync(largerJpeg).size > 10 * 1024 * 1024);
      assert.ok(fs.statSync(largerJpeg).size < 32 * 1024 * 1024);
      const exact = path.join(temp, 'exact-limit.jpg');
      const oversized = path.join(temp, 'over-limit.jpg');
      fs.copyFileSync(image, exact);
      fs.appendFileSync(exact, Buffer.alloc(10 * 1024 * 1024 - fs.statSync(exact).size));
      fs.copyFileSync(exact, oversized);
      fs.appendFileSync(oversized, Buffer.from([0]));
      const exact32 = path.join(temp, 'exact-32m.jpg');
      const over32 = path.join(temp, 'over-32m.jpg');
      fs.copyFileSync(image, exact32);
      fs.appendFileSync(exact32, Buffer.alloc(32 * 1024 * 1024 - fs.statSync(exact32).size));
      fs.copyFileSync(exact32, over32);
      fs.appendFileSync(over32, Buffer.from([0]));
      const overPng = path.join(temp, 'over-limit.png');
      const overProgressive = path.join(temp, 'over-progressive.jpg');
      for (const [source, output] of [[png, overPng], [progressive, overProgressive]]) {
        fs.copyFileSync(source, output);
        fs.appendFileSync(output, Buffer.alloc(10 * 1024 * 1024 + 1 - fs.statSync(output).size));
      }
      const object = path.join(temp, 'jpeg.o');
      const compile = spawnSync('gcc', ['-std=c11', '-O2',
        '-DCONFIG_IDF_TARGET_ESP32P4', '-DLV_CONF_SKIP', '-I', temp, '-I', lvgl,
        '-I', path.resolve(__dirname, '..'), '-c', path.resolve(__dirname, '..', 'gallery_jpeg.c'),
        '-o', object], {encoding: 'utf8'});
      assert.equal(compile.status, 0, compile.stderr);
      const stbSource = path.join(temp, 'stb.c');
      const stbObject = path.join(temp, 'stb.o');
      fs.writeFileSync(stbSource, '#define STBI_ONLY_JPEG\n#define STBI_NO_SIMD\n#define STB_IMAGE_IMPLEMENTATION\n#include "stb_image.h"\n');
      const stb = spawnSync('gcc', ['-std=c11', '-O2', '-I', path.resolve(__dirname, '..'),
        '-c', stbSource, '-o', stbObject], {encoding: 'utf8'});
      assert.equal(stb.status, 0, stb.stderr);
      const executable = path.join(temp, 'worker-test');
      const build = spawnSync('g++', ['-std=c++17', '-O2', '-DCONFIG_IDF_TARGET_ESP32P4',
        '-I', temp, '-I', path.resolve(__dirname, '..'), harness, object, stbObject, '-o', executable],
      {encoding: 'utf8'});
      assert.equal(build.status, 0, build.stderr);
      for (const [file, scenario] of [[image, 0], [exact, 1], [image, 2],
        [image, 3], [image, 4], [oversized, 5], [png, 6], [gif, 6],
        [progressive, 7], [image, 8], [oversized, 9], [image, 10], [image, 11],
        [over32, 12], [over32, 13], [exact32, 14], [exact32, 15],
        [overPng, 17], [overProgressive, 18], [largerJpeg, 0]]) {
        const run = spawnSync(executable, [file, String(scenario)], {encoding: 'utf8'});
        assert.equal(run.status, 0, `scenario=${scenario}: ${run.stderr}`);
      }
      if (process.env.HATI_GALLERY_JPEG_REPRO) {
        const run = spawnSync(executable, [process.env.HATI_GALLERY_JPEG_REPRO, '16'], {encoding: 'utf8'});
        assert.equal(run.status, 0, run.stderr);
      }
    } finally {
      fs.rmSync(temp, {recursive: true, force: true});
    }
  });
