const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const {spawnSync} = require('node:child_process');
const test = require('node:test');

test('large directory pages stream without a full-page allocation and report failures', () => {
  const source = fs.readFileSync(path.join(__dirname, '..', 'hatiserve.cpp'), 'utf8');
  const previous = spawnSync('git', ['show', 'HEAD:config/external_components/hatiserve/hatiserve.cpp'],
    {encoding: 'utf8'});
  assert.equal(previous.status, 0, previous.stderr);
  const extract = (text, from, to) => {
    const start = text.indexOf(from);
    const end = text.indexOf(to, start);
    assert.ok(start >= 0 && end > start);
    return text.slice(start, end);
  };
  const helpers = extract(source, 'template <typename T>', 'static bool request_url(') +
    extract(source, 'static std::string format_bytes(', 'void HATiServe::setup()');
  const handler = text => extract(text, 'void HATiServe::serve_root(', 'std::string HATiServe::html_escape(');
  const stream = extract(source, 'class DirectoryResponse {', 'template <typename T>');
  const harness = `
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <cstring>
#include <string>
#include <vector>
#include <dirent.h>
#include <sys/stat.h>
static const char *TAG = "test";
using esp_err_t = int;
constexpr int ESP_OK = 0, MALLOC_CAP_SPIRAM = 1, MALLOC_CAP_8BIT = 2;
constexpr int ESP_PARTITION_TYPE_DATA = 0, ESP_PARTITION_SUBTYPE_DATA_SPIFFS = 0;
static std::string output;
static size_t largest_chunk = 0, largest_allocation = 0;
static bool fail_allocation = false, fail_send = false, ended = false;
static int warnings = 0;
#define ESP_LOGW(...) (++warnings)
#define ESP_LOGE(...) (++warnings)
static const char *esp_err_to_name(int) { return "test error"; }
static void *heap_caps_malloc(size_t n, int) {
  largest_allocation = std::max(largest_allocation, n);
  return fail_allocation ? nullptr : std::malloc(n);
}
static void heap_caps_free(void *p) { std::free(p); }
struct httpd_req_t {};
static int httpd_resp_send_chunk(httpd_req_t *, const char *data, size_t n) {
  if (fail_send) return -1;
  if (!data) ended = true;
  else { output.append(data, n); largest_chunk = std::max(largest_chunk, n); }
  return ESP_OK;
}
static int httpd_resp_set_type(httpd_req_t *, const char *) { return ESP_OK; }
static int httpd_resp_set_hdr(httpd_req_t *, const char *, const char *) { return ESP_OK; }
struct esp_partition_t { const char *label; };
static esp_partition_t *esp_partition_find_first(int, int, const char *) { return nullptr; }
static int esp_spiffs_info(const char *, size_t *, size_t *) { return -1; }
static int esp_vfs_fat_info(const char *, uint64_t *, uint64_t *) { return -1; }
struct AsyncResponseStream {
  std::string content;
  void addHeader(const char *, const char *) {}
  void print(const char *text) {
    // Reproduce the original internal-heap limit at the actual append seam.
    if (content.size() + std::strlen(text) > 16384) std::abort();
    content += text;
  }
  void printf(const char *format, ...) {
    va_list args; va_start(args, format);
    char text[4096]; vsnprintf(text, sizeof(text), format, args); va_end(args);
    print(text);
  }
};
struct AsyncWebServerRequest {
  std::string url;
  httpd_req_t raw;
  int status = 200;
  operator httpd_req_t *() { return &raw; }
  AsyncResponseStream *beginResponseStream(const char *) { return new AsyncResponseStream; }
  void send(int code, const char *, const char *) { status = code; }
  void send(AsyncResponseStream *r) { output = r->content; delete r; ended = true; }
};
static bool request_url(AsyncWebServerRequest *r, std::string *url) { *url = r->url; return true; }
${helpers}
namespace hatiserve {
class HATiServe {
 public:
  void serve_root(AsyncWebServerRequest *, const std::string &, const std::string &) const;
  static bool safe_relative_path(const std::string &) { return true; }
  static std::string html_escape(const std::string &s) { return s; }
  static std::string mime_type(const std::string &) { return "text/plain"; }
  static std::string url_encode_path(const std::string &s) { return s; }
};
constexpr size_t FILE_STREAM_BUFFER_SIZE = 16384;
STREAM_UNDER_TEST
HANDLER_UNDER_TEST
}
int main(int argc, char **argv) {
  assert(argc == 2);
  hatiserve::HATiServe server;
  AsyncWebServerRequest request; request.url = "/sdcard/";
  server.serve_root(&request, "/sdcard", argv[1]);
  assert(request.status == 200 && ended);
  assert(output.size() > 100000 && output.find("file199") != std::string::npos);
#ifdef STREAMING_TEST
  assert(largest_chunk <= 4096 && largest_allocation <= 16384 && warnings == 0);
  fail_allocation = true; ended = false; output.clear();
  DirectoryResponse allocation_failure(&request.raw);
  assert(allocation_failure.failed() && !allocation_failure.finish() && !ended && warnings > 0);
  fail_allocation = false; fail_send = true; warnings = 0;
  DirectoryResponse send_failure(&request.raw);
  send_failure.print("test");
  assert(!send_failure.finish() && send_failure.failed() && !ended && warnings > 0);
#endif
}
`;
  const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'directory-stream-test-'));
  try {
    for (let i = 0; i < 200; i++) {
      fs.writeFileSync(path.join(temp, `file${i}${'x'.repeat(180)}.txt`), '');
    }
    const cpp = path.join(temp, 'test.cpp');
    const exe = path.join(temp, process.platform === 'win32' ? 'test.exe' : 'test');
    for (const current of [false, true]) {
      const program = harness
        .replace('STREAM_UNDER_TEST', current ? stream : '')
        .replace('HANDLER_UNDER_TEST', handler(current ? source : previous.stdout))
        .replaceAll('DirectoryResponse allocation_failure', 'hatiserve::DirectoryResponse allocation_failure')
        .replaceAll('DirectoryResponse send_failure', 'hatiserve::DirectoryResponse send_failure');
      fs.writeFileSync(cpp, program);
      const build = spawnSync('g++', ['-std=c++17', ...(current ? ['-DSTREAMING_TEST'] : []),
        cpp, '-o', exe], {encoding: 'utf8'});
      assert.equal(build.status, 0, build.error?.message || build.stderr);
      const run = spawnSync(exe, [temp], {encoding: 'utf8'});
      if (current) assert.equal(run.status, 0, run.error?.message || run.stderr);
      else assert.notEqual(run.status, 0, 'Original buffered handler must exceed the heap limit');
    }
  } finally {
    fs.rmSync(temp, {recursive: true, force: true});
  }
});
