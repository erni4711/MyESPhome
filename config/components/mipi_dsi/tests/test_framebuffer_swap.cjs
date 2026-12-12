const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const {spawnSync} = require('node:child_process');
const test = require('node:test');

test('framebuffer swaps preserve partial updates and quarantine failed submissions', () => {
  const source = fs.readFileSync(path.join(__dirname, '..', 'mipi_dsi.cpp'), 'utf8');
  const methods = ['begin_frame', 'end_frame', 'write_to_display_'].map(name => {
    const start = source.indexOf(`void MipiDsi::${name}(`);
    assert.notEqual(start, -1);
    let end = source.indexOf('{', start);
    let depth = 1;
    while (depth && ++end < source.length) {
      if (source[end] === '{') depth++;
      if (source[end] === '}') depth--;
    }
    assert.equal(depth, 0);
    return source.slice(start, end + 1);
  }).join('\n');

  const harness = `
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>
using esp_err_t = int;
constexpr int ESP_OK = 0, ESP_ERR_TIMEOUT = 1, ESP_ERR_INVALID_ARG = 2;
constexpr int ESP_CACHE_MSYNC_FLAG_DIR_C2M = 1, ESP_CACHE_MSYNC_FLAG_UNALIGNED = 2;
constexpr int pdTRUE = 1;
#define LOG_STR(value) value
#define pdMS_TO_TICKS(value) value
struct Panel {
  uint8_t *buffers[2]{};
  int scanned = 0, submitted = 0, draws = 0, syncs = 0;
  int remaining = 0, boundaries = 0, stale = 1;
  int cache_error = 0, draw_error = 0, refresh_limit = 2;
};
static Panel *current;
int esp_cache_msync(void *, size_t, int) {
  current->syncs++;
  return current->cache_error;
}
int esp_lcd_panel_draw_bitmap(Panel *panel, int, int, int, int, const void *buffer) {
  panel->draws++;
  assert(buffer != panel->buffers[panel->scanned]);
  panel->submitted = buffer == panel->buffers[1] ? 1 : 0;
  panel->remaining = panel->refresh_limit;
  return panel->draw_error;
}
int xSemaphoreTake(Panel *panel, int timeout) {
  if (!timeout) {
    panel->stale = 0;
    return pdTRUE;
  }
  assert(panel->stale == 0);
  if (panel->remaining == 0) return 0;
  panel->remaining--;
  panel->boundaries++;
  if (panel->remaining == 0) panel->scanned = panel->submitted;
  return pdTRUE;
}
class MipiDsi {
 public:
  size_t width_ = 4, height_ = 3;
  int color_depth_;
  Panel panel;
  Panel *handle_ = &panel, *refresh_ready_ = &panel;
  std::vector<uint8_t> storage[2];
  uint8_t *framebuffers_[2]{};
  uint8_t front_buffer_index_ = 0;
  bool frame_in_progress_ = false, frame_dirty_ = false, failed = false;
  explicit MipiDsi(int bytes) : color_depth_(3 - bytes) {
    for (int i = 0; i < 2; i++) {
      storage[i].assign(width_ * height_ * bytes, i == 0 ? 7 : 0);
      framebuffers_[i] = panel.buffers[i] = storage[i].data();
    }
    current = &panel;
  }
  bool is_failed() const { return failed; }
  void smark_failed(const char *, int) { failed = true; }
  void begin_frame();
  void end_frame();
  void write_to_display_(int, int, int, int, const uint8_t *, int, int, int);
};
${methods}
int main() {
  for (int bytes : {2, 3}) {
    MipiDsi display(bytes);
    display.begin_frame();
    display.end_frame();
    assert(display.panel.draws == 0);
    display.begin_frame();
    // Source includes a leading row, leading pixel and trailing pixel.
    std::vector<uint8_t> source(3 * 4 * bytes, 99);
    for (int y = 0; y < 2; y++)
      for (int x = 0; x < 2; x++)
        for (int b = 0; b < bytes; b++)
          source[((y + 1) * 4 + x + 1) * bytes + b] = 10 + y * 2 + x;
    display.write_to_display_(1, 1, 2, 2, source.data(), 1, 1, 1);
    std::vector<uint8_t> corner(bytes, 42);
    display.write_to_display_(0, 0, 1, 1, corner.data(), 0, 0, 0);
    assert(display.panel.draws == 0);
    for (uint8_t pixel : display.storage[0]) assert(pixel == 7);
    display.end_frame();
    assert(!display.failed && display.panel.draws == 1);
    assert(display.panel.boundaries == 2 && display.front_buffer_index_ == 1);
    const auto first_frame = display.storage[1];
    for (int y = 0; y < 3; y++)
      for (int x = 0; x < 4; x++)
        for (int b = 0; b < bytes; b++) {
          const uint8_t expected = x == 0 && y == 0 ? 42 :
            (x >= 1 && x <= 2 && y >= 1 ? 10 + (y - 1) * 2 + x - 1 : 7);
          assert(first_frame[(y * 4 + x) * bytes + b] == expected);
        }
    display.begin_frame();
    display.write_to_display_(3, 0, 1, 1, corner.data(), 0, 0, 0);
    assert(display.storage[1] == first_frame);
    display.end_frame();
    assert(display.front_buffer_index_ == 0 && display.panel.draws == 2);
    for (size_t i = 0; i < first_frame.size(); i++)
      assert(display.storage[0][i] == (i >= static_cast<size_t>(3 * bytes) &&
        i < static_cast<size_t>(4 * bytes) ? 42 : first_frame[i]));
    // A draw outside an LVGL frame must still be presented.
    display.write_to_display_(0, 0, 1, 1, corner.data(), 0, 0, 0);
    assert(display.panel.draws == 3 && display.front_buffer_index_ == 1);
  }
  for (int fault = 0; fault < 4; fault++) {
    MipiDsi display(2);
    if (fault == 0) display.panel.cache_error = 5;
    if (fault == 1) display.panel.draw_error = 5;
    if (fault >= 2) display.panel.refresh_limit = fault - 2;
    uint8_t pixel[2] = {1, 2};
    display.write_to_display_(0, 0, 1, 1, pixel, 0, 0, 0);
    assert(display.failed && display.front_buffer_index_ == 0);
    const auto old_back = display.storage[1];
    const int draws = display.panel.draws;
    display.begin_frame();
    display.write_to_display_(1, 1, 1, 1, pixel, 0, 0, 0);
    display.end_frame();
    assert(display.storage[1] == old_back && display.panel.draws == draws);
  }
  {
    MipiDsi display(2);
    uint8_t pixel[2] = {1, 2};
    display.write_to_display_(3, 2, 2, 1, pixel, 0, 0, 0);
    assert(display.failed && display.panel.draws == 0);
  }
}
`;
  const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'mipi-dsi-swap-'));
  try {
    const cpp = path.join(temp, 'swap_test.cpp');
    const executable = path.join(temp, process.platform === 'win32' ? 'swap_test.exe' : 'swap_test');
    fs.writeFileSync(cpp, harness);
    const build = spawnSync('g++', ['-std=c++17', '-Wall', '-Wextra', '-Werror', cpp, '-o', executable],
      {encoding: 'utf8'});
    assert.equal(build.status, 0, build.error?.message || build.stderr);
    const run = spawnSync(executable, [], {encoding: 'utf8'});
    assert.equal(run.status, 0, run.error?.message || run.stderr);
  } finally {
    fs.rmSync(temp, {recursive: true, force: true});
  }
});
