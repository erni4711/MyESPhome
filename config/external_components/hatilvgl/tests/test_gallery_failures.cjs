const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const {spawnSync} = require('node:child_process');
const test = require('node:test');

test('Gallery logs the failed SD path and the decoder or filesystem reason', () => {
  const source = fs.readFileSync(path.join(__dirname, '..', 'tiles_lvgl.cpp'), 'utf8');
  const extract = name => {
    const start = source.indexOf(name);
    assert.notEqual(start, -1);
    let end = source.indexOf('{', start);
    let depth = 1;
    while (depth && ++end < source.length) {
      if (source[end] === '{') depth++;
      if (source[end] === '}') depth--;
    }
    return source.slice(start, end + 1);
  };
  let harness = fs.readFileSync(path.join(__dirname, 'gallery_image_dispatch_test.txt'), 'utf8');
  harness = harness.slice(0, harness.indexOf('// FUNCTION_UNDER_TEST'));
  harness = harness.replace('#define ESP_LOGW(...) ((void) 0)',
    '#define ESP_LOGW(tag, ...) capture_log(__VA_ARGS__)');
  harness = harness.replace('*w = 1; *h = 1; if (c) *c = 3; return 1;',
    '*w = metadata_width; *h = metadata_height; if (c) *c = 0; return metadata_valid;');
  harness = harness.replaceAll('return std::malloc(size);', 'return fail_allocation ? nullptr : std::malloc(size);');
  harness = harness.replace('return "test";', 'return "unknown image type";');
  const helpers = extract('static std::string gallery_log_path(') + '\n' +
    extract('static bool gallery_load_failed(');
  const decoder = extract('bool display_image_from_memory(');
  const program = `
#include <cstdio>
#include <cerrno>
#include <string>
#include <cstdarg>
static std::string logs;
static bool metadata_valid = false, fail_allocation = false;
static int metadata_width = 0, metadata_height = 0;
static void capture_log(const char *format, ...) {
  char buffer[2048];
  va_list args; va_start(args, format);
  vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);
  logs += buffer; logs += '\\n';
}
${harness}
constexpr size_t kMaxGalleryImageBytes = 10 * 1024 * 1024;
static size_t heap_caps_get_free_size(int) { return 4096; }
static size_t heap_caps_get_largest_free_block(int) { return 2048; }
struct GalleryBinding { lv_obj_t *image; };
static bool is_gif(const uint8_t *, size_t) { return false; }
static void gallery_stop_gif(lv_obj_t *) {}
static bool gallery_start_sd_gif(lv_obj_t *, const std::string &, size_t) { return false; }
${helpers}
${decoder}
${extract('static bool gallery_show_sd_file(')}
int main(int argc, char **argv) {
  if (argc != 2) return 1;
  lv_obj_t image;
  GalleryBinding binding{&image};
  const std::string file_path = std::string(argv[1]) + "/corrupt#photo.png";
  FILE *file = fopen(file_path.c_str(), "wb");
  if (!file) return 2;
  fwrite("oops", 1, 4, file); fclose(file);
  if (gallery_show_sd_file(binding, file_path)) return 3;
  if (logs.find(file_path) == std::string::npos ||
      logs.find("unknown image type") == std::string::npos) {
    fprintf(stderr, "Missing failed path or decoder reason: %s", logs.c_str());
    return 4;
  }
  logs.clear();
  const std::string missing = std::string(argv[1]) + "/missing.png";
  if (gallery_show_sd_file(binding, missing)) return 5;
  if (logs.find(missing) == std::string::npos ||
      logs.find("errno=") == std::string::npos) return 6;
  logs.clear();
  metadata_valid = true; metadata_width = 4000; metadata_height = 3000;
  if (gallery_show_sd_file(binding, file_path)) return 8;
  if (logs.find(file_path) == std::string::npos ||
      logs.find("4000x3000") == std::string::npos ||
      logs.find("pixel_limit=") == std::string::npos) return 9;
  logs.clear();
  fail_allocation = true;
  if (gallery_show_sd_file(binding, file_path)) return 10;
  if (logs.find(file_path) == std::string::npos ||
      logs.find("requested=4 bytes") == std::string::npos ||
      logs.find("largest_psram=2048") == std::string::npos) return 11;
#if SOC_JPEG_DECODE_SUPPORTED
  logs.clear();
  const uint8_t jpeg[] = {0xff, 0xd8};
  if (display_image_from_memory(&image, jpeg, sizeof(jpeg), file_path.c_str())) return 12;
  if (logs.find(file_path) == std::string::npos ||
      logs.find("Unable to allocate hardware JPEG output") == std::string::npos ||
      logs.find("requested=512 bytes") == std::string::npos) return 13;
#endif
  logs.clear();
  gallery_load_failed("https://user:password@example.local/image.png?token=secret#private",
                      "download", "HTTP status=404");
  if (logs.find("https://example.local/image.png") == std::string::npos ||
      logs.find("HTTP status=404") == std::string::npos ||
      logs.find("password") != std::string::npos ||
      logs.find("secret") != std::string::npos ||
      logs.find("private") != std::string::npos) return 7;
  logs.clear();
  gallery_load_failed("/api/image_proxy/image.test?token=secret#private", "download", "HTTP status=404");
  if (logs.find("path='/api/image_proxy/image.test'") == std::string::npos ||
      logs.find("secret") != std::string::npos || logs.find("private") != std::string::npos) return 14;
}
`;
  const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'gallery-failure-test-'));
  try {
    const cpp = path.join(temp, 'failure.cpp');
    const executable = path.join(temp, process.platform === 'win32' ? 'failure.exe' : 'failure');
    fs.writeFileSync(cpp, program);
    for (const hardwareJpeg of [0, 1]) {
      const build = spawnSync('g++', ['-std=c++17', '-DGALLERY_FAILURE_DIAGNOSTICS_TEST',
        `-DSOC_JPEG_DECODE_SUPPORTED=${hardwareJpeg}`, cpp, '-o', executable], {encoding: 'utf8'});
      assert.equal(build.status, 0, build.error?.message || build.stderr);
      const run = spawnSync(executable, [temp], {encoding: 'utf8'});
      assert.equal(run.status, 0, run.error?.message || run.stderr);
    }
  } finally {
    fs.rmSync(temp, {recursive: true, force: true});
  }
});
