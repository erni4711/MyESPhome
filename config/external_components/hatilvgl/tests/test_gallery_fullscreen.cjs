const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const {spawnSync} = require('node:child_process');
const test = require('node:test');

test('fullscreen keeps the slideshow awake and restores it on close or tile deletion', () => {
  const source = fs.readFileSync(path.join(__dirname, '..', 'tile_widget_gallery.cpp'), 'utf8');
  const start = source.indexOf('struct GalleryFullscreen {');
  const end = source.indexOf('}  // namespace', start);
  assert.ok(start >= 0 && end > start);
  const program = `
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <vector>
using namespace std;
struct lv_obj_t;
struct lv_event_t { void *data; };
using callback = void (*)(lv_event_t *);
struct lv_timer_t { void (*cb)(lv_timer_t *); void *data; };
struct lv_image_header_t { uint32_t w, h; };
struct lv_obj_t {
  lv_obj_t *parent = nullptr;
  vector<lv_obj_t *> children;
  callback on_delete = nullptr;
  void *delete_data = nullptr;
  bool has_source = false;
  uint32_t scale = 0;
};
static lv_obj_t layer;
static int activity = 0, timers = 0;
static bool fail_timer = false;
constexpr int LV_RESULT_OK = 0, LV_OPA_COVER = 255, LV_OBJ_FLAG_SCROLLABLE = 1;
constexpr int LV_EVENT_DELETE = 1, LV_EVENT_CLICKED = 2;
#define LV_PCT(x) (x)
#define ESP_LOGW(...) ((void) 0)
static void *lv_event_get_user_data(lv_event_t *e) { return e->data; }
static void lv_obj_update_layout(lv_obj_t *) {}
static const void *lv_image_get_src(lv_obj_t *o) { return o->has_source ? o : nullptr; }
static int lv_image_decoder_get_info(const void *, lv_image_header_t *h) {
  h->w = 400; h->h = 200; return LV_RESULT_OK;
}
static uint32_t lv_obj_get_width(lv_obj_t *o) { return o->parent->parent == &layer ? 800 : 200; }
static uint32_t lv_obj_get_height(lv_obj_t *o) { return o->parent->parent == &layer ? 400 : 100; }
static void lv_image_set_scale(lv_obj_t *o, uint32_t scale) { o->scale = scale; }
static void lv_obj_set_parent(lv_obj_t *o, lv_obj_t *parent) {
  if (o->parent) {
    auto &children = o->parent->children;
    children.erase(find(children.begin(), children.end(), o));
  }
  o->parent = parent; parent->children.push_back(o);
}
static int32_t lv_obj_get_index(lv_obj_t *o) {
  auto &children = o->parent->children;
  return static_cast<int32_t>(find(children.begin(), children.end(), o) - children.begin());
}
static void lv_obj_move_to_index(lv_obj_t *o, int32_t index) {
  auto &children = o->parent->children;
  children.erase(find(children.begin(), children.end(), o));
  children.insert(children.begin() + index, o);
}
static void lv_timer_delete(lv_timer_t *t) { --timers; delete t; }
static void *lv_timer_get_user_data(lv_timer_t *t) { return t->data; }
static lv_timer_t *lv_timer_create(void (*cb)(lv_timer_t *), int, void *data) {
  if (fail_timer) return nullptr;
  ++timers; return new lv_timer_t{cb, data};
}
static lv_obj_t *lv_obj_create(lv_obj_t *parent) {
  auto *o = new lv_obj_t; lv_obj_set_parent(o, parent); return o;
}
static lv_obj_t *lv_layer_top() { return &layer; }
static void lv_obj_set_size(lv_obj_t *, int, int) {}
static int lv_color_black() { return 0; }
static void lv_obj_set_style_bg_color(lv_obj_t *, int, int) {}
static void lv_obj_set_style_bg_opa(lv_obj_t *, int, int) {}
static void lv_obj_set_style_border_width(lv_obj_t *, int, int) {}
static void lv_obj_set_style_radius(lv_obj_t *, int, int) {}
static void lv_obj_set_style_pad_all(lv_obj_t *, int, int) {}
static void lv_obj_clear_flag(lv_obj_t *, int) {}
static void *lv_obj_get_display(lv_obj_t *) { return nullptr; }
static void lv_display_trigger_activity(void *) { ++activity; }
static void lv_obj_add_event_cb(lv_obj_t *o, callback cb, int code, void *data) {
  if (code == LV_EVENT_DELETE) { o->on_delete = cb; o->delete_data = data; }
}
static void lv_obj_delete(lv_obj_t *o) {
  if (o->on_delete) { lv_event_t e{o->delete_data}; o->on_delete(&e); }
  assert(o->children.empty());
  auto &siblings = o->parent->children;
  siblings.erase(find(siblings.begin(), siblings.end(), o));
  delete o;
}
${source.slice(start, end)}
int main() {
  lv_obj_t tile, extra, image, icon, status, title;
  lv_obj_set_parent(&extra, &tile);
  lv_obj_set_parent(&image, &tile);
  lv_obj_set_parent(&icon, &tile);
  lv_obj_set_parent(&status, &tile);
  lv_obj_set_parent(&title, &tile);
  image.has_source = true;
  auto *ctx = new GalleryFullscreen{&tile, &image, &icon, &status};
  lv_event_t event{ctx};
  gallery_fullscreen_open(&event);
  assert(ctx->overlay && image.parent == ctx->overlay && timers == 1);
  assert(image.scale == 512 && activity == 1);
  ctx->timer->cb(ctx->timer);
  assert(activity == 2);
  gallery_fullscreen_open(&event);
  assert(timers == 1);
  gallery_fullscreen_close(&event);
  assert(!ctx->overlay && timers == 0 && image.parent == &tile && image.scale == 128);
  assert((tile.children == vector<lv_obj_t *>{&extra, &image, &icon, &status, &title}));
  fail_timer = true;
  gallery_fullscreen_open(&event);
  assert(!ctx->overlay && timers == 0 && image.parent == &tile && layer.children.empty());
  fail_timer = false;
  gallery_fullscreen_open(&event);
  gallery_tile_delete(&event);
  assert(timers == 0 && image.parent == &tile && layer.children.empty());
}
`;
  const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'gallery-fullscreen-test-'));
  try {
    const cpp = path.join(temp, 'fullscreen.cpp');
    const exe = path.join(temp, process.platform === 'win32' ? 'fullscreen.exe' : 'fullscreen');
    fs.writeFileSync(cpp, program);
    const build = spawnSync('g++', ['-std=c++17', cpp, '-o', exe], {encoding: 'utf8'});
    assert.equal(build.status, 0, build.error?.message || build.stderr);
    const run = spawnSync(exe, [], {encoding: 'utf8'});
    assert.equal(run.status, 0, run.error?.message || run.stderr);
  } finally {
    fs.rmSync(temp, {recursive: true, force: true});
  }
});
