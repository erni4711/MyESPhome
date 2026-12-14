const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const {spawnSync} = require('node:child_process');
const test = require('node:test');

function compileAndRun(harness) {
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
}

test('framebuffer swaps preserve partial updates and quarantine failed submissions', () => {
  const source = fs.readFileSync(path.join(__dirname, '..', 'mipi_dsi.cpp'), 'utf8');
  const methods = ['loop', 'begin_frame', 'end_frame', 'write_to_display_'].map(name => {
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
#define USE_HATILVGL
namespace web_admin_local {
bool pending_updates = false;
bool ha_ws_client_has_pending_updates() { return pending_updates; }
int folder_phase = 0;
bool hatilvgl_folder_frame_blocked() { return folder_phase != 0; }
void hatilvgl_folder_frame_rendered() { if (folder_phase == 2) folder_phase = 0; }
}
bool network_idle = true;
uint32_t network_generation = 0;
bool network_rx_idle_(uint32_t &generation) {
  generation = network_generation;
  return network_idle;
}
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
  bool vsync_pending = false, queue_on_sync = false, traffic_on_sync = false;
};
struct Signal { Panel *panel; bool vsync; };
struct FrameSync { Signal *refresh_ready; Signal *vsync_ready; };
uint32_t now_ms = 0;
uint32_t millis() { return now_ms; }
static Panel *current;
int esp_cache_msync(void *, size_t, int) {
  current->syncs++;
  if (current->queue_on_sync) web_admin_local::pending_updates = true;
  if (current->traffic_on_sync) { network_idle = false; network_generation++; }
  return current->cache_error;
}
int esp_lcd_panel_draw_bitmap(Panel *panel, int, int, int, int, const void *buffer) {
  panel->draws++;
  assert(buffer != panel->buffers[panel->scanned]);
  panel->submitted = buffer == panel->buffers[1] ? 1 : 0;
  panel->remaining = panel->refresh_limit;
  return panel->draw_error;
}
int xSemaphoreTake(Signal *signal, int timeout) {
  Panel *panel = signal->panel;
  if (signal->vsync) {
    const bool ready = panel->vsync_pending;
    panel->vsync_pending = false;
    return ready ? pdTRUE : 0;
  }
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
  Panel *handle_ = &panel;
  Signal refresh{&panel, false}, vsync{&panel, true};
  FrameSync sync{&refresh, &vsync}, *frame_sync_ = &sync;
  std::vector<uint8_t> storage[2];
  uint8_t *framebuffers_[2]{};
  uint8_t front_buffer_index_ = 0;
  bool frame_in_progress_ = false, frame_dirty_ = false, failed = false;
  bool vsync_armed_ = false;
  uint32_t vsync_wait_started_ = 0;
  uint32_t vsync_network_generation_ = 0;
  explicit MipiDsi(int bytes) : color_depth_(3 - bytes) {
    for (int i = 0; i < 2; i++) {
      storage[i].assign(width_ * height_ * bytes, i == 0 ? 7 : 0);
      framebuffers_[i] = panel.buffers[i] = storage[i].data();
    }
    current = &panel;
  }
  bool is_failed() const { return failed; }
  void smark_failed(const char *, int) { failed = true; }
  void loop();
  void begin_frame();
  void end_frame();
  void write_to_display_(int, int, int, int, const uint8_t *, int, int, int);
  void vsync_event() { panel.vsync_pending = true; loop(); }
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
    assert(display.panel.draws == 0);
    display.vsync_event();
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
    display.vsync_event();
    assert(display.front_buffer_index_ == 0 && display.panel.draws == 2);
    for (size_t i = 0; i < first_frame.size(); i++)
      assert(display.storage[0][i] == (i >= static_cast<size_t>(3 * bytes) &&
        i < static_cast<size_t>(4 * bytes) ? 42 : first_frame[i]));
    // A draw outside an LVGL frame must still be presented.
    display.write_to_display_(0, 0, 1, 1, corner.data(), 0, 0, 0);
    display.vsync_event();
    assert(display.panel.draws == 3 && display.front_buffer_index_ == 1);
  }
  for (int fault = 0; fault < 4; fault++) {
    MipiDsi display(2);
    if (fault == 0) display.panel.cache_error = 5;
    if (fault == 1) display.panel.draw_error = 5;
    if (fault >= 2) display.panel.refresh_limit = fault - 2;
    uint8_t pixel[2] = {1, 2};
    display.write_to_display_(0, 0, 1, 1, pixel, 0, 0, 0);
    display.vsync_event();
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
    uint8_t first[2] = {1, 2}, final[2] = {3, 4};
    web_admin_local::folder_phase = 1;
    display.begin_frame();
    display.write_to_display_(0, 0, 1, 1, first, 0, 0, 0);
    display.end_frame();
    display.vsync_event();
    assert(display.frame_dirty_ && display.panel.draws == 0);
    web_admin_local::folder_phase = 2;
    display.loop();
    display.vsync_event();
    assert(display.panel.draws == 0);
    display.begin_frame();
    display.write_to_display_(1, 0, 1, 1, final, 0, 0, 0);
    display.end_frame();
    assert(display.panel.draws == 0);
    display.vsync_event();
    assert(display.panel.draws == 1 && !display.frame_dirty_);
    assert(display.storage[1][0] == 1 && display.storage[1][1] == 2);
    assert(display.storage[1][2] == 3 && display.storage[1][3] == 4);
  }
  {
    MipiDsi display(2);
    uint8_t first[2] = {1, 2}, second[2] = {3, 4};
    web_admin_local::pending_updates = true;
    display.begin_frame();
    display.write_to_display_(0, 0, 1, 1, first, 0, 0, 0);
    display.end_frame();
    display.loop();
    assert(display.frame_dirty_ && display.front_buffer_index_ == 0);
    assert(display.panel.draws == 0 && display.panel.syncs == 0);
    display.begin_frame();
    display.write_to_display_(1, 0, 1, 1, second, 0, 0, 0);
    web_admin_local::pending_updates = false;
    display.loop();
    assert(display.panel.draws == 0);
    display.end_frame();
    display.vsync_event();
    assert(display.panel.draws == 1 && display.front_buffer_index_ == 1);
    assert(display.storage[1][0] == 1 && display.storage[1][1] == 2);
    assert(display.storage[1][2] == 3 && display.storage[1][3] == 4);
    web_admin_local::pending_updates = true;
    display.write_to_display_(2, 0, 1, 1, first, 0, 0, 0);
    assert(display.panel.draws == 1 && display.frame_dirty_);
    web_admin_local::pending_updates = false;
    display.loop();
    display.vsync_event();
    assert(display.panel.draws == 2 && !display.frame_dirty_);
    display.loop();
    assert(display.panel.draws == 2);
  }
  {
    MipiDsi display(2);
    uint8_t pixel[2] = {1, 2};
    display.panel.vsync_pending = true;
    display.write_to_display_(0, 0, 1, 1, pixel, 0, 0, 0);
    display.loop();
    assert(display.panel.draws == 0);
    display.panel.queue_on_sync = true;
    display.vsync_event();
    assert(display.panel.draws == 0 && display.frame_dirty_);
    display.panel.queue_on_sync = false;
    web_admin_local::pending_updates = false;
    display.loop();
    assert(display.panel.draws == 0);
    display.vsync_event();
    assert(display.panel.draws == 1);
  }
  {
    MipiDsi display(2);
    uint8_t pixel[2] = {1, 2};
    network_idle = false;
    display.write_to_display_(0, 0, 1, 1, pixel, 0, 0, 0);
    display.vsync_event();
    assert(display.panel.draws == 0 && display.frame_dirty_);
    network_idle = true;
    display.loop();
    assert(display.panel.draws == 0);
    display.panel.traffic_on_sync = true;
    display.vsync_event();
    assert(display.panel.draws == 0 && display.frame_dirty_);
    display.panel.traffic_on_sync = false;
    network_idle = true;
    display.loop();
    assert(display.panel.draws == 0);
    display.vsync_event();
    assert(display.panel.draws == 1);
    assert(display.storage[1][0] == 1 && display.storage[1][1] == 2);
  }
  {
    MipiDsi display(2);
    uint8_t pixel[2] = {1, 2};
    display.write_to_display_(0, 0, 1, 1, pixel, 0, 0, 0);
    // A packet and an old VSYNC may both occur before the loop runs again.
    network_generation++;
    display.vsync_event();
    assert(display.panel.draws == 0 && display.frame_dirty_);
    display.vsync_event();
    assert(display.panel.draws == 1);
  }
  {
    MipiDsi display(2);
    uint8_t pixel[2] = {1, 2};
    display.write_to_display_(0, 0, 1, 1, pixel, 0, 0, 0);
    web_admin_local::pending_updates = true;
    display.vsync_event();
    assert(display.panel.draws == 0);
    web_admin_local::pending_updates = false;
    display.loop();
    assert(display.panel.draws == 0);
    display.vsync_event();
    assert(display.panel.draws == 1);
  }
  {
    MipiDsi display(2);
    uint8_t pixel[2] = {1, 2};
    display.write_to_display_(0, 0, 1, 1, pixel, 0, 0, 0);
    now_ms += 1000;
    display.loop();
    assert(display.failed && display.panel.draws == 0);
  }
  {
    MipiDsi display(2);
    uint8_t pixel[2] = {1, 2};
    display.write_to_display_(3, 2, 2, 1, pixel, 0, 0, 0);
    assert(display.failed && display.panel.draws == 0);
  }
}
`;
  compileAndRun(harness);
});

test('network receive wrapper tracks all frames and the exact quiet interval', () => {
  const source = fs.readFileSync(path.join(__dirname, '..', 'mipi_dsi.cpp'), 'utf8');
  const start = source.indexOf('static constexpr int64_t NETWORK_QUIET_US');
  const end = source.indexOf('#endif', start);
  assert.ok(start >= 0 && end > start);
  const detector = source.slice(start, end);
  compileAndRun(`
#include <cassert>
#include <cstddef>
#include <cstdint>
using esp_err_t = int;
struct esp_netif_t {};
using portMUX_TYPE = int;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(lock) (void)(lock)
#define portEXIT_CRITICAL(lock) (void)(lock)
int64_t now_us = 0;
int64_t esp_timer_get_time() { return now_us; }
${detector}
esp_netif_t *expected_netif;
void *expected_buffer, *expected_eb;
size_t expected_len;
extern "C" esp_err_t __real_esp_netif_receive(esp_netif_t *netif, void *buffer, size_t len, void *eb) {
  assert(netif == expected_netif && buffer == expected_buffer && len == expected_len && eb == expected_eb);
  uint32_t generation;
  now_us += 6000;
  assert(!network_rx_idle_(generation));
  return 42;
}
int main() {
  uint32_t generation;
  assert(network_rx_idle_(generation) && generation == 0);
  esp_netif_t netif;
  int frame, buffer;
  expected_netif = &netif; expected_buffer = &frame; expected_eb = &buffer; expected_len = 123;
  assert(__wrap_esp_netif_receive(&netif, &frame, 123, &buffer) == 42);
  assert(!network_rx_idle_(generation) && generation == 1);
  now_us += 4999;
  assert(!network_rx_idle_(generation));
  now_us++;
  assert(network_rx_idle_(generation));
  // A second frame, irrespective of its protocol or interface, restarts the interval.
  esp_netif_t other_netif;
  expected_netif = &other_netif; expected_len = 7;
  assert(__wrap_esp_netif_receive(&other_netif, &frame, 7, &buffer) == 42);
  assert(!network_rx_idle_(generation) && generation == 2);
  now_us += 5000;
  assert(network_rx_idle_(generation));
}
`);
});

test('folder presentation waits for initial content and a subsequent draw', () => {
  const source = fs.readFileSync(path.join(__dirname, '..', '..', '..', 'external_components',
    'hatilvgl', 'tiles_lvgl.cpp'), 'utf8').replace(/\r\n/g, '\n');
  const phaseStart = source.indexOf('enum class FolderFramePhase');
  const phaseEnd = source.indexOf('float hourly_weather_temperature', phaseStart);
  const readyStart = source.indexOf('static bool folder_initial_content_ready()');
  const readyEnd = source.indexOf('\n}\n', readyStart) + 2;
  assert.ok(phaseStart >= 0 && phaseEnd > phaseStart && readyStart >= 0 && readyEnd > readyStart);
  compileAndRun(`
#include <cassert>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>
std::set<std::string> initial_pending_entities;
size_t rest_requests_in_flight = 0, next_rest_entity = 0;
std::vector<std::string> pending_rest_entities;
bool energy_ready = true;
bool energy_initial_values_ready() { return energy_ready; }
int widget_registry_mutex() { return 0; }
struct MutexGuard { explicit MutexGuard(int) {} };
struct Sensor { int *camera_image = nullptr; };
std::map<int, std::vector<Sensor>> g_sensor_widget_bindings;
std::map<int *, int> media_artwork_cache;
struct Gallery {
  int source = 0;
  std::string entity_id, media_folder;
  bool has_image = false;
  int *image = nullptr;
};
std::vector<Gallery> g_gallery_bindings;
${source.slice(phaseStart, phaseEnd)}
${source.slice(readyStart, readyEnd)}
int main() {
  folder_wait_log_us = 0;
  assert(folder_initial_content_ready() && !hatilvgl_folder_frame_blocked());
  folder_frame_phase = FolderFramePhase::WAITING_FOR_DATA;
  hatilvgl_folder_frame_rendered();
  assert(hatilvgl_folder_frame_blocked());
  initial_pending_entities.insert("sensor.test");
  assert(!folder_initial_content_ready());
  initial_pending_entities.clear();
  pending_rest_entities.push_back("sensor.test");
  assert(!folder_initial_content_ready());
  next_rest_entity = 1;
  rest_requests_in_flight = 1;
  assert(!folder_initial_content_ready());
  rest_requests_in_flight = 0;
  energy_ready = false;
  assert(!folder_initial_content_ready());
  energy_ready = true;
  int camera, gallery;
  g_sensor_widget_bindings[1].push_back({&camera});
  assert(!folder_initial_content_ready());
  media_artwork_cache[&camera] = 1;
  g_gallery_bindings.push_back({0, "", "", false, &gallery});
  assert(!folder_initial_content_ready());
  g_gallery_bindings[0].has_image = true;
  assert(!folder_initial_content_ready());
  media_artwork_cache[&gallery] = 1;
  assert(folder_initial_content_ready());
  g_gallery_bindings.push_back({2, "", "", false, nullptr});
  assert(folder_initial_content_ready());
  folder_frame_phase = FolderFramePhase::WAITING_FOR_DRAW;
  assert(hatilvgl_folder_frame_blocked());
  hatilvgl_folder_frame_rendered();
  assert(!hatilvgl_folder_frame_blocked());
}
`);
});

test('initial REST failures retry and old-folder responses do not release the gate', () => {
  const source = fs.readFileSync(path.join(__dirname, '..', '..', '..', 'external_components',
    'hatilvgl', 'tiles_lvgl.cpp'), 'utf8').replace(/\r\n/g, '\n');
  const start = source.indexOf('void process_one_ha_entity_state_rest()');
  const end = source.indexOf('\nvoid set_home_assistant_credentials(', start);
  assert.ok(start >= 0 && end > start);
  compileAndRun(`
#include <cassert>
#include <cstdint>
#include <set>
#include <string>
#include <vector>
enum class FolderFramePhase { READY, WAITING_FOR_DATA, WAITING_FOR_DRAW };
FolderFramePhase folder_frame_phase = FolderFramePhase::WAITING_FOR_DATA;
std::vector<std::string> pending_rest_entities{"sensor.one", "sensor.two"};
std::set<std::string> initial_pending_entities{"sensor.one", "sensor.two"};
size_t next_rest_entity = 0, rest_requests_in_flight = 0;
uint32_t rest_request_generation = 2;
int64_t rest_retry_after_us = 0, now = 100;
int64_t esp_timer_get_time() { return now; }
std::string home_assistant_url = "http://ha", home_assistant_token = "token";
struct RestRequest { std::string entity_id, url, auth; uint32_t generation = 0; };
struct RestResult {
  std::string entity_id, state;
  uint32_t generation = 0;
  bool success = false;
  int http_status = 0;
};
struct FakeQueue { std::vector<void *> items; };
FakeQueue requests, results;
FakeQueue *rest_request_queue = &requests, *rest_result_queue = &results;
constexpr int pdTRUE = 1;
bool ensure_ha_entity_state_rest_worker() { return true; }
size_t uxQueueMessagesWaiting(FakeQueue *q) { return q->items.size(); }
int xQueueReceive(FakeQueue *q, RestResult **value, int) {
  if (q->items.empty()) return 0;
  *value = static_cast<RestResult *>(q->items.front());
  q->items.erase(q->items.begin());
  return pdTRUE;
}
int xQueueSend(FakeQueue *q, RestRequest **value, int) {
  if (!q->items.empty()) return 0;
  q->items.push_back(*value);
  return pdTRUE;
}
struct Renderer {
  void apply_ha_entity_state(const std::string &state) { initial_pending_entities.erase(state); }
} renderer;
Renderer *g_tiles_renderer = &renderer;
${source.slice(start, end)}
void finish(bool success) {
  auto *request = static_cast<RestRequest *>(requests.items.front());
  requests.items.erase(requests.items.begin());
  results.items.push_back(new RestResult{request->entity_id, request->entity_id,
                                       request->generation, success, success ? 200 : 503});
  delete request;
}
int main() {
  process_one_ha_entity_state_rest();
  assert(requests.items.size() == 1 && rest_requests_in_flight == 1);
  finish(true);
  process_one_ha_entity_state_rest();
  assert(initial_pending_entities.count("sensor.one") == 0 && requests.items.size() == 1);
  results.items.push_back(new RestResult{"old", "sensor.two", 1, true, 200});
  process_one_ha_entity_state_rest();
  assert(rest_requests_in_flight == 1 && initial_pending_entities.count("sensor.two") == 1);
  finish(false);
  process_one_ha_entity_state_rest();
  assert(initial_pending_entities.count("sensor.two") == 1 && requests.items.empty());
  now += 2999999;
  process_one_ha_entity_state_rest();
  assert(requests.items.empty());
  now++;
  process_one_ha_entity_state_rest();
  assert(requests.items.size() == 1);
  finish(true);
  process_one_ha_entity_state_rest();
  assert(initial_pending_entities.empty() && rest_requests_in_flight == 0);
}
`);
});

test('energy readiness requires fresh valid values for every visible statistic', () => {
  const source = fs.readFileSync(path.join(__dirname, '..', '..', '..', 'external_components',
    'hatilvgl', 'energy_data.cpp'), 'utf8').replace(/\r\n/g, '\n');
  const start = source.indexOf('void energy_set_visible_statistics(');
  const end = source.indexOf('void energy_on_websocket_reconnected()', start);
  const checkStart = source.indexOf('if (kind == RequestKind::DAY && !g_initial_values_ready)');
  const checkEnd = source.indexOf('\n  }\n}', checkStart) + '\n  }'.length;
  assert.ok(start >= 0 && end > start && checkStart >= 0 && checkEnd > checkStart);
  compileAndRun(`
#include <algorithm>
#include <cassert>
#include <map>
#include <string>
#include <vector>
struct Snapshot {
  std::string statistic_id, name;
  bool configured = false, error = false, today_total_valid = false;
};
struct EnergyRecord { Snapshot snapshot; };
std::map<std::string, EnergyRecord> g_records;
std::vector<std::string> g_visible_ids;
bool g_initial_values_ready = true, g_force_refresh = false;
struct SnapshotLock { ~SnapshotLock() {} };
std::string humanize_id(const std::string &id) { return id; }
enum class RequestKind { DAY, WEEK };
${source.slice(start, end)}
void received(RequestKind kind) {
  ${source.slice(checkStart, checkEnd)}
}
int main() {
  energy_set_visible_statistics({});
  assert(energy_initial_values_ready());
  energy_set_visible_statistics({"one", "two", "one"});
  assert(!energy_initial_values_ready() && g_visible_ids.size() == 2);
  for (auto &entry : g_records) {
    entry.second.snapshot.configured = true;
    entry.second.snapshot.today_total_valid = true;
  }
  received(RequestKind::WEEK);
  assert(!energy_initial_values_ready());
  g_records["two"].snapshot.error = true;
  received(RequestKind::DAY);
  assert(!energy_initial_values_ready());
  g_records["two"].snapshot.error = false;
  g_records["two"].snapshot.today_total_valid = false;
  received(RequestKind::DAY);
  assert(!energy_initial_values_ready());
  g_records["two"].snapshot.today_total_valid = true;
  received(RequestKind::DAY);
  assert(energy_initial_values_ready());
}
`);
});
