#pragma once
#include <string>
#include <vector>
#include <cstdint>
#include <atomic>
#include <ArduinoJson.h>
#include "../hatifonts/ui_fonts.h"
// Forward declaration of LVGL type — included only in .cpp files
struct _lv_obj_t;
typedef struct _lv_obj_t lv_obj_t;

namespace web_admin_local {


struct TileData {
  int     type        = 0;
  struct Geometry {
    int     col         = 0;
    int     row         = 0;
    int     span_w      = 1;
    int     span_h      = 1;
  } geometry;
  uint32_t bg_color   = 0;       // 0 = type default
  std::string icon_name;
  std::string title;
  std::string entity_id;
  std::string climate_battery_entity;
  std::string sensor_unit;
  int     sensor_decimals    = -1;
  int     sensor_value_font  = 0;
  int     sensor_value_y_offset = 0;
  int     sensor_display_mode = 0;
  float   sensor_gauge_min   = 0.f;
  float   sensor_gauge_max   = 100.f;
  int     switch_style        = 0;
  std::string scene_alias;
  std::string wled_preset_entity;
  std::string wled_restart_entity;
  std::string animation_file;
  std::string gallery_path;       // SD folder relative to /sdcard
  std::string gallery_media_folder;  // Home Assistant media-source URI
  int     gallery_source      = 0;   // 0 = SD folder, 1 = HA image entity, 2 = HA media
  int     gallery_interval    = 10;  // seconds between slides
  std::string text_value;
  int     text_value_font     = 0;
  int     navigate_target     = 0;
  int     clock_flags         = 1;   // bit0=show_time, bit1=show_date
  int     clock_time_format   = 0;
  int     clock_date_format   = 0;
  bool    clock_show_weekday  = false;
  bool    clock_shadow        = false;
  bool    clock_show_battery  = false;
  int     clock_time_alignment = 1;
  int     clock_date_alignment = 1;
  int     key_code            = 40;  // clock time font
  int     key_modifier        = 20;  // clock date font
  int     popup_open_mode     = 1;
};


extern float hourly_weather_temperature[48];
extern long hourly_weather_timestamp[48];
extern bool hourly_weather_valid[48];

void add_ha_entities_on_folder(std::vector<std::string> &entities, int folder_id);
void schedule_ha_entity_states_rest_for_folder(int folder_id);
bool hatilvgl_folder_frame_blocked();
void hatilvgl_folder_frame_rendered();
void set_home_assistant_credentials(const std::string &url, const std::string &token);
bool toggle_home_assistant_entity(const char *entity_id, bool turn_on);
bool set_home_assistant_climate_temperature(const char *entity_id, float temperature);
bool set_home_assistant_climate_mode(const char *entity_id, const char *mode);
bool call_home_assistant_media_command(const char *entity_id, const char *command);
bool set_home_assistant_media_volume(const char *entity_id, float volume);
bool set_home_assistant_media_mute(const char *entity_id, bool muted);
bool set_home_assistant_media_position(const char *entity_id, float position);
bool set_home_assistant_light_brightness(const char *entity_id, int brightness_pct);
bool set_home_assistant_select_option(const char *entity_id, const char *option);
bool press_home_assistant_button(const char *entity_id);
bool set_home_assistant_light_color_temp(const char *entity_id, int kelvin);
bool set_home_assistant_light_rgb(const char *entity_id, int red, int green, int blue);
bool set_home_assistant_light_effect(const char *entity_id, const char *effect);
void show_light_popup(const char *entity_id, const char *title);

struct SwitchToggleContext {
  lv_obj_t *state_label;
  char entity_id[128];
  char title[128];
};

// ── Home Assistant websocket live entity updates ─────────────────────────
//
// tile_widget_build_sensor() registers the value label / gauge arc of every
// TILE_SENSOR / TILE_ENERGY tile here, keyed by entity id. ha_ws_client.cpp
// looks entities up by id and calls TilesLvglRenderer::apply_ha_entity_state()
// from the ESPHome loop() task whenever a matching `state_changed` event (or
// an initial get_states result) arrives over the websocket.

// Registers a sensor/energy tile's widgets for live updates. `gauge_arc`
// may be nullptr when the tile has no gauge. Safe to call only from code
// that owns the LVGL screen (tile building runs there already).
void register_ha_entity_widget(const std::string &entity_id, lv_obj_t *value_label,
                                lv_obj_t *gauge_arc, int decimals,
                                float gauge_min, float gauge_max,
                                lv_obj_t *unit_label = nullptr,
                                const std::string &configured_unit = "");
void register_ha_entity_icon(const std::string &entity_id, lv_obj_t *icon_label);
void register_ha_climate_widget(const std::string &entity_id,
                                const TileData::Geometry &tile_geo,
                                lv_obj_t *current_temperature,
                                lv_obj_t *setpoint,
                                lv_obj_t *mode,
                                lv_obj_t *icon,
                                lv_obj_t *minus = nullptr,
                                lv_obj_t *plus = nullptr,
                                lv_obj_t *target_arc = nullptr,
                                lv_obj_t *current_marker = nullptr,
                                lv_obj_t *mode_button = nullptr,
                                lv_obj_t *battery_icon = nullptr,
                                lv_obj_t *battery_level = nullptr,
                                const std::string &battery_entity = "");
void register_ha_media_widget(const std::string &entity_id,
                              lv_obj_t *title,
                              lv_obj_t *subtitle,
                              lv_obj_t *state,
                              lv_obj_t *play_pause,
                              lv_obj_t *icon,
                              lv_obj_t *artwork = nullptr,
                              lv_obj_t *volume_slider = nullptr,
                              lv_obj_t *volume_label = nullptr,
                              lv_obj_t *mute_button = nullptr,
                              lv_obj_t *position_slider = nullptr,
                              lv_obj_t *position_label = nullptr,
                              lv_obj_t *duration_label = nullptr);
void register_ha_camera_widget(const std::string &entity_id,
                               lv_obj_t *image,
                               lv_obj_t *status);
void process_one_ha_camera_frame();

// ── Gallery tile slideshow ────────────────────────────────────────────────
//
// tile_widget_build_gallery() registers each gallery tile here. The loop
// task advances one due slideshow per call to process_one_gallery_slide():
// an SD card folder, a Home Assistant image entity, or a Media Browser folder.
// Registration and processing both run on
// the ESPHome/LVGL loop task; bindings are removed automatically when the
// image object is deleted (LV_EVENT_DELETE).
void register_gallery_widget(const std::string &entity_id, int source,
                             const std::string &sd_path,
                             const std::string &media_folder, int interval_sec,
                             lv_obj_t *image, lv_obj_t *status,
                             lv_obj_t *placeholder_icon);
void process_one_gallery_slide();

// Decodes a JPEG/PNG/GIF image from memory (hardware JPEG decode when
// available, software decode otherwise) and displays it on `image`.
bool display_image_from_memory(lv_obj_t *image, const uint8_t *data,
                               size_t size, const char *source_path = nullptr);
void register_ha_switch_widget(const std::string &entity_id, lv_obj_t *switch_obj,
                               lv_obj_t *state_label);
void register_ha_weather_widget(const std::string &entity_id, lv_obj_t *icon_label,
                                 lv_obj_t *temperature_label, lv_obj_t *condition_label,
                                 lv_obj_t **forecast_labels = nullptr, uint8_t forecast_count = 0,
                                 lv_obj_t **high_labels = nullptr,
                                 lv_obj_t **low_labels = nullptr,
                                 lv_obj_t **precipitation_labels = nullptr,
                                 lv_obj_t **probability_labels = nullptr,
                                 lv_obj_t **precipitation_bars = nullptr);
void register_ha_light_popup(const std::string &entity_id, lv_obj_t *popup,
                             lv_obj_t *brightness, lv_obj_t *color_temp,
                             lv_obj_t *red, lv_obj_t *green, lv_obj_t *blue);
void register_ha_wled_widget(const std::string &entity_id,
                             lv_obj_t *brightness, lv_obj_t *preset_dropdown = nullptr);
void register_ha_wled_preset_widget(const std::string &entity_id,
                                    lv_obj_t *preset_dropdown);
void unregister_ha_light_popup(lv_obj_t *popup);
void unregister_ha_widget_object(lv_obj_t *object);

// Forgets every registered widget binding. Must be called before a
// folder's tiles are torn down (lv_obj_clean) so a later websocket update
// can never dereference a stale LVGL object pointer.
void clear_ha_entity_widgets();

// ── Tile data ─────────────────────────────────────────────────────────────────


// Tile type constants matching admin.js / web tile types
static const int TILE_EMPTY    =  0;
static const int TILE_SENSOR   =  1;
static const int TILE_SCENE    =  2;
static const int TILE_NAVIGATE =  4;
static const int TILE_SWITCH   =  5;
static const int TILE_SETTINGS =  7;
static const int TILE_BACK     =  8;
static const int TILE_CLOCK    =  9;
static const int TILE_TEXT     = 10;
static const int TILE_WEATHER  = 12;
static const int TILE_ENERGY   = 14;
static const int TILE_MEDIA    = 15;
static const int TILE_ANIMATE  = 16;
// Stored configurations use both names; keep the spelling used by HomeTiles.
static const int TILE_PIXELANIM = TILE_ANIMATE;
static const int TILE_CLIMATE  = 17;
static const int TILE_CAMERA   = 18;
static const int TILE_COVER    = 19;
static const int TILE_DART     = 20;
static const int TILE_WLED     = 21;
static const int TILE_GALLERY  = 22;

// ── Grid geometry (7 × 5, using the configured ESPHome LVGL screen) ──────────

struct GridGeometry {
  int screen_w  =  0;
  int screen_h  =  0;
  int cols      =    7;
  int rows      =    5;
  int pad       =    8;   // outer padding
  int gap       =    6;   // gap between cells

  int cell_w() const {
    return (screen_w - 2 * pad - (cols - 1) * gap) / cols;
  }
  int cell_h() const {
    return (screen_h - 2 * pad - (rows - 1) * gap) / rows;
  }
  int cell_x(int col) const { return pad + col * (cell_w() + gap); }
  int cell_y(int row) const { return pad + row * (cell_h() + gap); }
  int tile_w(int span_w) const { return span_w * cell_w() + (span_w - 1) * gap; }
  int tile_h(int span_h) const { return span_h * cell_h() + (span_h - 1) * gap; }
};

// ── Page info ─────────────────────────────────────────────────────────────────

struct FolderPage {
  int      folder_id  = 0;
  lv_obj_t *page      = nullptr;  // active folder-content container
};

// ── TilesLvglRenderer ─────────────────────────────────────────────────────────
//
// Renders tile-grid folders onto the active screen owned by ESPHome's LVGL
// component. Call refresh_folder(folder_id) after a grid JSON file changes to
// rebuild all tile widgets on that screen. Call show_folder(folder_id) to
// navigate.

class TilesLvglRenderer {
 public:
  TilesLvglRenderer() = default;

  // Applies Home Assistant state to widgets owned by this renderer. Must be
  // called only from the ESPHome/LVGL loop task.
  void apply_ha_entity_state(const std::string &entity_id,
                             const std::string &state,
                             const std::string &unit,
                             const std::string &icon = "");
  void apply_ha_entity_state(const JsonDocument &state);
  void apply_ha_weather_state(const std::string &entity_id,
                              const std::string &state,
                              const std::string &temperature,
                              const std::string &condition,
                              const std::string &unit);
  void apply_ha_weather_forecast_state(const std::string &entity_id,
                                       const std::string &forecast);
  void apply_ha_weather_forecast_day_state(const JsonDocument &state);
  void apply_ha_climate_state(const std::string &entity_id,
                              const std::string &current_temperature,
                              const std::string &setpoint,
                              const std::string &hvac_mode,
                              const std::string &hvac_action,
                              const std::string &unit,
                              const std::string &icon,
                              float battery_level = -1.0f,
                              bool available = true);
  void apply_ha_climate_battery_state(const std::string &entity_id,
                                      const std::string &state);
  bool apply_ha_media_state(const std::string &entity_id,
                            const std::string &state,
                            const std::string &title,
                            const std::string &subtitle,
                            const std::string &icon,
                            const std::string &entity_picture = "",
                            float volume_level = -1.0f,
                            bool volume_muted = false,
                            float media_position = -1.0f,
                            float media_duration = -1.0f);
  void apply_ha_light_state(const std::string &entity_id,
                            const std::string &state,
                            const std::string &brightness,
                            const std::string &color_temp,
                            const std::string &red,
                            const std::string &green,
                            const std::string &blue);
  void apply_ha_wled_state(const std::string &entity_id,
                           const std::string &state,
                           const std::string &brightness,
                           const std::string &red,
                           const std::string &green,
                           const std::string &blue,
                           const std::string &effect,
                           const std::string &effect_list,
                           const std::string &preset_options = "",
                           const std::string &preset_state = "");

  // Must be called from setup() after ESPHome has initialized LVGL.
  void setup();

  // Rebuild the LVGL page for one folder.
  // Called from the POST handler after a successful tile save.
  void refresh_folder(int folder_id);

  // Request a rebuild from a non-LVGL task. The actual LVGL work is performed
  // by process_pending_refreshes() on the ESPHome loop task.
  void request_refresh_folder(int folder_id);
  void process_pending_refreshes();

  // Rebuild all known folder pages (e.g. on first boot).
  void refresh_all();

  // Navigate the display to a folder page.
  void show_folder(int folder_id);

  // Return the LVGL screen object for a folder (nullptr if not built yet).
  lv_obj_t *get_page(int folder_id) const;

 private:
  GridGeometry geo_;
  std::vector<FolderPage> pages_;
  lv_obj_t *folder_container_ = nullptr;
  int active_folder_id_ = -1;
  bool occupied_[5][7] = {};
  std::atomic<uint16_t> pending_refresh_mask_{0};

  lv_obj_t *get_or_create_page(int folder_id);
  void build_folder_on_page(int folder_id, lv_obj_t *page,
                             const std::vector<TileData> &tiles);
  void build_tile(lv_obj_t *page, const TileData &tile);
};

// ── Global renderer instance (set in WebAdminLocal::setup) ───────────────────
// Declared here, defined in tiles_lvgl.cpp.
extern TilesLvglRenderer *g_tiles_renderer;
void hatilvgl_publish_displayed_folder(int folder_id);

// Read tile grid for one folder from SPIFFS.
std::vector<TileData> read_tile_grid_for_lvgl(int folder_id);

}  // namespace web_admin_local
