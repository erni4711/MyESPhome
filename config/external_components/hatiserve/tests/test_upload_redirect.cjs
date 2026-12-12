const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const {spawnSync} = require('node:child_process');
const test = require('node:test');

test('successful uploads return to the listing, but write and close errors do not redirect', () => {
  const source = fs.readFileSync(path.join(__dirname, '..', 'hatiserve.cpp'), 'utf8');
  const start = source.indexOf('void HATiServe::handleUpload(');
  const end = source.indexOf('void HATiServe::handleBody(', start);
  assert.ok(start >= 0 && end > start);
  const program = `
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <cstdint>
#include <vector>
static bool fail_write = false, fail_close = false;
static int warnings = 0;
static std::string uploaded;
static std::string file_path;
static long uploaded_size = 0;
#define ESP_LOGW(...) (++warnings)
#define ESP_LOGI(...) ((void) 0)
static const char *TAG = "test";
static FILE *test_fopen(const char *, const char *) { return fopen(file_path.c_str(), "w+b"); }
static size_t test_fwrite(const void *data, size_t size, size_t count, FILE *file) {
  return fail_write ? 0 : fwrite(data, size, count, file);
}
static int test_fclose(FILE *file) {
  uploaded_size = ftell(file);
  rewind(file);
  char data[128];
  uploaded.assign(data, fread(data, 1, sizeof(data), file));
  const int result = fclose(file);
  return fail_close ? -1 : result;
}
#define fopen test_fopen
#define fwrite test_fwrite
#define fclose test_fclose
struct AsyncWebServerRequest {
  std::string url = "/sdcard/gallery";
  std::string location, body;
  int status = 0;
  bool ajax = false;
  bool hasParam(const char *) { return ajax; }
  void send(int code, const char *, const char *text) { status = code; body = text; }
  void redirect(const std::string &url) { status = 302; location = url; }
};
static bool request_url(AsyncWebServerRequest *request, std::string *url) {
  *url = request->url; return true;
}
namespace hatiserve {
class HATiServe {
 public:
  void handleUpload(AsyncWebServerRequest *, const std::string &, size_t, uint8_t *, size_t, bool);
  static bool safe_relative_path(const std::string &) { return true; }
  std::string prefix(const std::string &root) const { return "/" + root; }
  std::string sd_prefix_ = "sdcard", spiffs_prefix_ = "spiffs", upload_path_;
  FILE *upload_file_ = nullptr;
};
${source.slice(start, end).replace('url.starts_with(sd_prefix + "/")', 'url.rfind(sd_prefix + "/", 0) == 0')}
}
int main(int argc, char **argv) {
  assert(argc == 2); file_path = argv[1];
  hatiserve::HATiServe server;
  AsyncWebServerRequest request;
  uint8_t first[] = {'a', 'b'}, last[] = {'c'};
  server.handleUpload(&request, "image.png", 0, first, sizeof(first), false);
  assert(request.status == 0 && request.location.empty());
  server.handleUpload(&request, "image.png", sizeof(first), last, sizeof(last), true);
  assert(request.status == 302 && request.location == "/sdcard/gallery");
  assert(request.body.empty() && uploaded == "abc" && !server.upload_file_);
  request = {}; request.ajax = true;
  server.handleUpload(&request, "image.png", 0, first, sizeof(first), true);
  assert(request.status == 200 && request.location.empty() && request.body.empty());
  assert(uploaded_size == sizeof(first));
  request = {}; request.ajax = true;
  server.handleUpload(&request, "empty.txt", 0, nullptr, 0, true);
  assert(request.status == 200 && uploaded_size == 0 && uploaded.empty());
  request = {}; request.ajax = true;
  std::vector<uint8_t> chunk(32768, 'x');
  size_t offset = 0;
  for (unsigned i = 0; i < 17; ++i) {
    server.handleUpload(&request, "large.bin", offset, chunk.data(), chunk.size(), false);
    if (request.status != 0) {
      fprintf(stderr, "Large upload failed: HTTP %d %s\\n", request.status, request.body.c_str());
      return 1;
    }
    offset += chunk.size();
  }
  server.handleUpload(&request, "large.bin", offset, nullptr, 0, true);
  assert(request.status == 200 && uploaded_size == static_cast<long>(offset));
  request = {}; fail_write = true;
  server.handleUpload(&request, "image.png", 0, first, sizeof(first), true);
  assert(request.status == 500 && request.location.empty() && !server.upload_file_ && warnings > 0);
  request = {}; fail_write = false; fail_close = true; warnings = 0;
  server.handleUpload(&request, "image.png", 0, first, sizeof(first), true);
  assert(request.status == 500 && request.location.empty() && !server.upload_file_ && warnings > 0);
}
`;
  const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'upload-redirect-test-'));
  try {
    const cpp = path.join(temp, 'test.cpp');
    const exe = path.join(temp, process.platform === 'win32' ? 'test.exe' : 'test');
    fs.writeFileSync(cpp, program);
    const build = spawnSync('g++', ['-std=c++17', cpp, '-o', exe], {encoding: 'utf8'});
    assert.equal(build.status, 0, build.error?.message || build.stderr);
    const run = spawnSync(exe, [path.join(temp, 'upload.bin')], {encoding: 'utf8'});
    assert.equal(run.status, 0, run.error?.message || run.stderr);
  } finally {
    fs.rmSync(temp, {recursive: true, force: true});
  }
});
