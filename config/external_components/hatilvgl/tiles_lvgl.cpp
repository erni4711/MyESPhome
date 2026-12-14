#include "tiles_lvgl.h"
#include "../hatifonts/mdi_icons.h"
#include "ha_ws_client.h"
#include "energy_data.h"
#include "gallery_media.h"
#include "gallery_jpeg.h"
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <lvgl.h>
#include <src/widgets/dropdown/lv_dropdown.h>
#include <src/misc/cache/lv_cache.h>
#include <ArduinoJson.h>
#include <esp_http_client.h>
#include <soc/soc_caps.h>
#if SOC_JPEG_DECODE_SUPPORTED
#include <driver/jpeg_decode.h>
#endif
#if defined(CONFIG_IDF_TARGET_ESP32S3)
#include <esp32s3/rom/tjpgd.h>
#endif
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <cstdio>
#include <cerrno>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <cctype>
#include <cmath>
#include <algorithm>
#include <set>
#include <unordered_map>
#include <utility>
#include <atomic>
#include <climits>
#include <new>
#include <dirent.h>
#include <sys/stat.h>
#include <esp_timer.h>
#include "esphome/components/spiffs/spiffs.h"
static void *media_stbi_malloc(size_t size) {
  return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
[[maybe_unused]] static void *media_stbi_realloc(void *pointer, size_t size) {
  return heap_caps_realloc(pointer, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
static void media_stbi_free(void *pointer) { heap_caps_free(pointer); }
#define STBI_MALLOC(size) media_stbi_malloc(size)
#define STBI_REALLOC(pointer, size) media_stbi_realloc(pointer, size)
#define STBI_FREE(pointer) media_stbi_free(pointer)
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_GIF
#define STBI_GIF_YIELD() vTaskDelay(1)
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define HATI_GIF_DECODER_IMPLEMENTATION
#include "gallery_gif_decoder.h"

static const char *TAG = "tiles_lvgl";

namespace web_admin_local {



int tile_climate_arc_diameter(const GridGeometry &geo, const TileData::Geometry &tile);
void tile_climate_arc_position_for_temperature(int radius, float temperature, int &x, int &y);




TilesLvglRenderer *g_tiles_renderer = nullptr;
static std::string home_assistant_url;
static std::string home_assistant_token;
static std::vector<std::string> pending_rest_entities;
static size_t next_rest_entity = 0;
static uint32_t rest_request_generation = 0;
static size_t rest_requests_in_flight = 0;
static int64_t rest_retry_after_us = 0;
static std::set<std::string> initial_pending_entities;
enum class FolderFramePhase { READY, WAITING_FOR_DATA, WAITING_FOR_DRAW };
static FolderFramePhase folder_frame_phase = FolderFramePhase::READY;
static int64_t folder_wait_log_us = 0;

bool hatilvgl_folder_frame_blocked() {
  return folder_frame_phase != FolderFramePhase::READY;
}

void hatilvgl_folder_frame_rendered() {
  if (folder_frame_phase == FolderFramePhase::WAITING_FOR_DRAW)
    folder_frame_phase = FolderFramePhase::READY;
}

float hourly_weather_temperature[48] = {};
long hourly_weather_timestamp[48] = {};
bool hourly_weather_valid[48] = {};

constexpr size_t kMaxRestResponseBytes = 65536;
constexpr size_t kMaxMediaArtworkBytes = 512 * 1024;
constexpr size_t kMaxMediaArtworkPixels = 1920U * 1088U;
constexpr size_t kMaxGalleryImageBytes = 10 * 1024 * 1024;
constexpr size_t kMaxServicePathBytes = 192;
constexpr size_t kMaxServiceBodyBytes = 512;

template <typename T>
struct PsramAllocator {
  using value_type = T;

  T *allocate(std::size_t count) {
    void *memory = heap_caps_malloc(count * sizeof(T),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (memory == nullptr) std::abort();
    return static_cast<T *>(memory);
  }

  void deallocate(T *pointer, std::size_t) { heap_caps_free(pointer); }

  template <typename U>
  bool operator==(const PsramAllocator<U> &) const { return true; }

  template <typename U>
  bool operator!=(const PsramAllocator<U> &) const { return false; }
};

struct MediaArtwork {
  lv_image_dsc_t descriptor{};
  uint8_t *pixels = nullptr;
};

#if defined(CONFIG_IDF_TARGET_ESP32S3)
struct RomJpegContext {
  const uint8_t *input = nullptr;
  size_t input_size = 0;
  size_t input_offset = 0;
  uint8_t *output = nullptr;
  size_t output_width = 0;
};

UINT rom_jpeg_input(JDEC *decoder, BYTE *buffer, UINT length) {
  auto *context = static_cast<RomJpegContext *>(decoder->device);
  if (context == nullptr || context->input_offset >= context->input_size)
    return 0;
  const size_t available = context->input_size - context->input_offset;
  const size_t count = std::min<size_t>(length, available);
  if (buffer != nullptr)
    std::memcpy(buffer, context->input + context->input_offset, count);
  context->input_offset += count;
  return static_cast<UINT>(count);
}

UINT rom_jpeg_output(JDEC *decoder, void *bitmap, JRECT *rectangle) {
  auto *context = static_cast<RomJpegContext *>(decoder->device);
  if (context == nullptr || bitmap == nullptr || rectangle == nullptr)
    return 0;
  const size_t block_width = rectangle->right - rectangle->left + 1U;
  const size_t block_height = rectangle->bottom - rectangle->top + 1U;
  const auto *source = static_cast<const uint8_t *>(bitmap);
  for (size_t row = 0; row < block_height; ++row) {
    for (size_t column = 0; column < block_width; ++column) {
      const size_t source_offset = (row * block_width + column) * 3U;
      const uint16_t rgb565 = static_cast<uint16_t>(
          ((source[source_offset] & 0xF8) << 8) |
          ((source[source_offset + 1] & 0xFC) << 3) |
          (source[source_offset + 2] >> 3));
      const size_t output_offset =
          ((static_cast<size_t>(rectangle->top) + row) *
               context->output_width +
           static_cast<size_t>(rectangle->left) + column) *
          2U;
      std::memcpy(context->output + output_offset, &rgb565, sizeof(rgb565));
    }
  }
  return 1;
}

bool decode_jpeg_with_rom(const uint8_t *input, size_t input_size,
                          uint8_t *output, size_t output_width) {
  constexpr size_t kWorkBufferBytes = 4096;
  void *work_buffer = heap_caps_malloc(
      kWorkBufferBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (work_buffer == nullptr) {
    ESP_LOGW(TAG, "Unable to allocate ROM JPEG work buffer");
    return false;
  }
  RomJpegContext context{input, input_size, 0, output, output_width};
  JDEC decoder = {};
  const JRESULT prepare_result =
      jd_prepare(&decoder, rom_jpeg_input, work_buffer, kWorkBufferBytes,
                 &context);
  const JRESULT decode_result =
      prepare_result == JDR_OK
          ? jd_decomp(&decoder, rom_jpeg_output, 0)
          : prepare_result;
  heap_caps_free(work_buffer);
  if (decode_result != JDR_OK) {
    ESP_LOGW(TAG, "ROM JPEG decode failed (%d)",
             static_cast<int>(decode_result));
    return false;
  }
  return true;
}
#endif

static std::unordered_map<lv_obj_t *, MediaArtwork> media_artwork_cache;
void release_media_artwork(lv_obj_t *object);

struct RestResponse {
  char *data = nullptr;
  size_t size = 0;

  RestResponse() {
    data = static_cast<char *>(heap_caps_malloc(
        kMaxRestResponseBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  }

  ~RestResponse() { heap_caps_free(data); }

  bool append(const char *chunk, size_t length) {
    if (chunk == nullptr || length > kMaxRestResponseBytes ||
        size > kMaxRestResponseBytes - length)
      return false;
    std::memcpy(data + size, chunk, length);
    size += length;
    return true;
  }

};

struct RestRequest {
  std::string entity_id;
  std::string url;
  std::string auth;
  uint32_t generation = 0;
};

struct ServiceRequest {
  std::string path;
  std::string body;
  std::string auth;
  std::string description;
  uint32_t timeout_ms = 1500;
};

struct RestResult {
  std::string entity_id;
  JsonDocument state;
  uint32_t generation = 0;
  bool success = false;
  int http_status = 0;

  RestResult() : state(ha_psram_json_allocator()) {}
};

static QueueHandle_t rest_request_queue = nullptr;
static QueueHandle_t rest_result_queue = nullptr;
static TaskHandle_t rest_worker_task = nullptr;
static QueueHandle_t service_request_queue = nullptr;
static TaskHandle_t service_worker_task = nullptr;

bool perform_ha_service_post(const ServiceRequest &request) {
  esp_http_client_config_t config = {};
  config.url = request.path.c_str();
  config.method = HTTP_METHOD_POST;
  config.timeout_ms = request.timeout_ms;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == nullptr) {
    ESP_LOGW(TAG, "Unable to initialize Home Assistant service request: %s",
             request.description.c_str());
    return false;
  }
  esp_http_client_set_header(client, "Authorization", request.auth.c_str());
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, request.body.c_str(),
                                 static_cast<int>(request.body.size()));
  const esp_err_t result = esp_http_client_perform(client);
  const int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);
  if (result != ESP_OK || status < 200 || status >= 300) {
    ESP_LOGW(TAG, "Home Assistant service request failed: %s (status=%d, error=%s)",
             request.description.c_str(), status, esp_err_to_name(result));
    return false;
  }
  ESP_LOGD(TAG, "Home Assistant service request succeeded: %s (status=%d)",
           request.description.c_str(), status);
  return true;
}

void ha_service_worker(void *) {
  while (true) {
    ServiceRequest *request = nullptr;
    if (xQueueReceive(service_request_queue, &request, portMAX_DELAY) != pdTRUE ||
        request == nullptr) {
      continue;
    }
    perform_ha_service_post(*request);
    delete request;
  }
}

bool ensure_ha_service_worker() {
  if (service_worker_task != nullptr) return true;
  service_request_queue = xQueueCreate(8, sizeof(ServiceRequest *));
  if (service_request_queue == nullptr) {
    ESP_LOGW(TAG, "Unable to create Home Assistant service request queue");
    return false;
  }
  const BaseType_t created = xTaskCreate(
      ha_service_worker, "ha_service", 8192, nullptr, 1, &service_worker_task);
  if (created != pdPASS) {
    ESP_LOGW(TAG, "Unable to create Home Assistant service worker task");
    vQueueDelete(service_request_queue);
    service_request_queue = nullptr;
    return false;
  }
  return true;
}

bool enqueue_ha_service_post(const char *service_path, const char *body,
                             uint32_t timeout_ms,
                             const std::string &description) {
  if (service_path == nullptr || body == nullptr || description.empty() ||
      home_assistant_url.empty() || home_assistant_token.empty()) {
    ESP_LOGW(TAG, "Cannot enqueue Home Assistant service request: API is not configured");
    return false;
  }
  if (std::strlen(service_path) >= kMaxServicePathBytes ||
      std::strlen(body) >= kMaxServiceBodyBytes) {
    ESP_LOGW(TAG, "Home Assistant service request is too large: %s",
             description.c_str());
    return false;
  }
  if (!ensure_ha_service_worker()) return false;
  auto *request = new ServiceRequest();
  request->path = home_assistant_url;
  while (!request->path.empty() && request->path.back() == '/') {
    request->path.pop_back();
  }
  request->path += service_path;
  request->body = body;
  request->auth = "Bearer " + home_assistant_token;
  request->description = description;
  request->timeout_ms = timeout_ms;
  if (xQueueSend(service_request_queue, &request, 0) != pdTRUE) {
    ESP_LOGW(TAG, "Home Assistant service request queue is full: %s",
             description.c_str());
    delete request;
    return false;
  }
  ESP_LOGD(TAG, "Home Assistant service request queued: %s", description.c_str());
  return true;
}

esp_err_t ha_state_http_event_handler(esp_http_client_event_t *event) {
  if (event == nullptr || event->user_data == nullptr) return ESP_FAIL;
  if (event->event_id != HTTP_EVENT_ON_DATA || event->data_len <= 0) return ESP_OK;
  auto *response = static_cast<RestResponse *>(event->user_data);
  if (!response->append(static_cast<const char *>(event->data),
                        static_cast<size_t>(event->data_len))) {
    ESP_LOGW(TAG, "Home Assistant REST state response is too large");
    return ESP_FAIL;
  }
  return ESP_OK;
}

bool perform_ha_entity_state_rest(const RestRequest &request,
                                  JsonDocument &state, int &http_status) {
  RestResponse response;
  if (response.data == nullptr) {
    ESP_LOGW(TAG, "Unable to allocate REST response buffer in PSRAM for %s",
             request.entity_id.c_str());
    return false;
  }
  esp_http_client_config_t config = {};
  config.url = request.url.c_str();
  config.method = HTTP_METHOD_GET;
  config.timeout_ms = 1500;
  config.event_handler = ha_state_http_event_handler;
  config.user_data = &response;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == nullptr) {
    ESP_LOGW(TAG, "Unable to initialize REST state request for %s",
             request.entity_id.c_str());
    return false;
  }
  ESP_LOGD(TAG, "Performing REST state request for entity: %s",
           request.entity_id.c_str());
  esp_http_client_set_header(client, "Authorization", request.auth.c_str());
  esp_http_client_set_header(client, "Accept", "application/json");
  const esp_err_t result = esp_http_client_perform(client);
  const int status = esp_http_client_get_status_code(client);
  http_status = status;
  esp_http_client_cleanup(client);
  if (result != ESP_OK || status < 200 || status >= 300) {
    ESP_LOGW(TAG, "REST state request failed for %s (status=%d, error=%s)",
             request.entity_id.c_str(), status, esp_err_to_name(result));
    return false;
  }
  const DeserializationError error =
      deserializeJson(state, response.data, response.size);
  if (error) {
    ESP_LOGW(TAG, "Invalid REST state response for %s (%s)",
             request.entity_id.c_str(), error.c_str());
    return false;
  }
  return true;
}

void ha_entity_state_rest_worker(void *) {
  while (true) {
    RestRequest *request = nullptr;
    if (xQueueReceive(rest_request_queue, &request, portMAX_DELAY) != pdTRUE ||
        request == nullptr) {
      continue;
    }
    auto *result = new RestResult();
    result->entity_id = request->entity_id;
    result->generation = request->generation;
    result->success = perform_ha_entity_state_rest(*request, result->state, result->http_status);
    if (xQueueSend(rest_result_queue, &result, portMAX_DELAY) == pdTRUE) {
      delete request;
      continue;
    }
    delete result;
    delete request;
  }
}

bool ensure_ha_entity_state_rest_worker() {
  if (rest_worker_task != nullptr) return true;
  rest_request_queue = xQueueCreate(1, sizeof(RestRequest *));
  rest_result_queue = xQueueCreate(2, sizeof(RestResult *));
  if (rest_request_queue == nullptr || rest_result_queue == nullptr) {
    ESP_LOGW(TAG, "Unable to create Home Assistant REST worker queues");
    if (rest_request_queue != nullptr) {
      vQueueDelete(rest_request_queue);
      rest_request_queue = nullptr;
    }
    if (rest_result_queue != nullptr) {
      vQueueDelete(rest_result_queue);
      rest_result_queue = nullptr;
    }
    return false;
  }
  const BaseType_t created = xTaskCreate(
      ha_entity_state_rest_worker, "ha_rest", 8192, nullptr, 1,
      &rest_worker_task);
  if (created != pdPASS) {
    ESP_LOGW(TAG, "Unable to create Home Assistant REST worker task");
    vQueueDelete(rest_request_queue);
    vQueueDelete(rest_result_queue);
    rest_request_queue = nullptr;
    rest_result_queue = nullptr;
    return false;
  }
  return true;
}

void schedule_ha_entity_states_rest_for_folder(int folder_id) {
  pending_rest_entities.clear();
  add_ha_entities_on_folder(pending_rest_entities, folder_id);
  next_rest_entity = 0;
  ++rest_request_generation;
  rest_requests_in_flight = 0;
  rest_retry_after_us = 0;
  initial_pending_entities.clear();
  if (folder_frame_phase == FolderFramePhase::WAITING_FOR_DATA)
    initial_pending_entities.insert(pending_rest_entities.begin(), pending_rest_entities.end());
  if (!initial_pending_entities.empty() &&
      (home_assistant_url.empty() || home_assistant_token.empty()))
    ESP_LOGW(TAG, "Waiting for initial folder states, but Home Assistant is not configured");
}

void process_one_ha_entity_state_rest() {
  if (!ensure_ha_entity_state_rest_worker()) return;

  RestResult *result = nullptr;
  while (xQueueReceive(rest_result_queue, &result, 0) == pdTRUE) {
    if (result != nullptr && result->generation == rest_request_generation) {
      if (rest_requests_in_flight > 0) --rest_requests_in_flight;
      if (result->success && g_tiles_renderer != nullptr)
        g_tiles_renderer->apply_ha_entity_state(result->state);
      else if (result->http_status == 404 &&
               (result->entity_id == "sensor.owm_onecall_daily" ||
                result->entity_id == "sensor.owm_onecall_hourly"))
        initial_pending_entities.erase(result->entity_id);
    }
    delete result;
  }

  for (;;)
  {
    if (next_rest_entity >= pending_rest_entities.size() &&
        rest_requests_in_flight == 0 && !initial_pending_entities.empty() &&
        folder_frame_phase == FolderFramePhase::WAITING_FOR_DATA) {
      const int64_t now = esp_timer_get_time();
      if (rest_retry_after_us == 0) {
        rest_retry_after_us = now + 3000000;
      } else if (now >= rest_retry_after_us) {
        pending_rest_entities.assign(initial_pending_entities.begin(), initial_pending_entities.end());
        next_rest_entity = 0;
        rest_retry_after_us = 0;
      }
    }

    if (home_assistant_url.empty() || home_assistant_token.empty() ||
    next_rest_entity >= pending_rest_entities.size() ||
    uxQueueMessagesWaiting(rest_request_queue) != 0 ||
    uxQueueMessagesWaiting(rest_result_queue) != 0) {
      return;
    }
    std::string base_url = home_assistant_url;
    while (!base_url.empty() && base_url.back() == '/') base_url.pop_back();
    auto *request = new RestRequest();
    request->entity_id = pending_rest_entities[next_rest_entity++];
    request->url = base_url + "/api/states/" + request->entity_id;
    request->auth = "Bearer " + home_assistant_token;
    request->generation = rest_request_generation;
    // Skip sending the request if the entity ID is empty.
    if (request->entity_id.empty() ||
        xQueueSend(rest_request_queue, &request, 0) != pdTRUE) {
      delete request;
    } else {
      ++rest_requests_in_flight;
    }
  }
}

void set_home_assistant_credentials(const std::string &url, const std::string &token) {
  home_assistant_url = url;
  home_assistant_token = token;
}

// ── Home Assistant websocket live entity updates ─────────────────────────
// See tiles_lvgl.h for the public API. Widgets are registered while a
// folder page is built (tile_widget_build_sensor) and forgotten right
// before that page is torn down (build_folder_on_page), so a stale
// websocket update can never touch a destroyed LVGL object.

namespace {

struct SensorWidgetBinding {
  TileData::Geometry tile_geo;
  lv_obj_t *value_label = nullptr;
  lv_obj_t *entity_icon = nullptr;
  lv_obj_t *gauge_arc = nullptr;
  lv_obj_t *unit_label = nullptr;
  std::string configured_unit;
  lv_obj_t *switch_obj = nullptr;
  lv_obj_t *state_label = nullptr;
  lv_obj_t *weather_icon = nullptr;
  lv_obj_t *weather_temperature = nullptr;
  lv_obj_t *weather_condition = nullptr;
  lv_obj_t *weather_forecast[8] = {};
  uint8_t weather_forecast_count = 0;
  lv_obj_t *weather_high_labels[8] = {};
  lv_obj_t *weather_low_labels[8] = {};
  lv_obj_t *weather_precipitation_labels[8] = {};
  lv_obj_t *weather_probability_labels[8] = {};
  lv_obj_t *weather_precipitation_bars[8] = {};
  lv_obj_t *climate_current_temperature = nullptr;
  lv_obj_t *climate_setpoint = nullptr;
  lv_obj_t *climate_mode = nullptr;
  lv_obj_t *climate_icon = nullptr;
  lv_obj_t *climate_minus = nullptr;
  lv_obj_t *climate_plus = nullptr;
  lv_obj_t *climate_target_arc = nullptr;
  lv_obj_t *climate_current_marker = nullptr;
  lv_obj_t *climate_mode_button = nullptr;
  lv_obj_t *climate_battery_icon = nullptr;
  lv_obj_t *climate_battery_level = nullptr;
  std::string climate_battery_entity;
  lv_obj_t *media_title = nullptr;
  lv_obj_t *media_subtitle = nullptr;
  lv_obj_t *media_state = nullptr;
  lv_obj_t *media_play_pause = nullptr;
  lv_obj_t *media_icon = nullptr;
  lv_obj_t *media_artwork = nullptr;
  lv_obj_t *media_volume_slider = nullptr;
  lv_obj_t *media_volume_label = nullptr;
  lv_obj_t *media_mute_button = nullptr;
  lv_obj_t *media_position_slider = nullptr;
  lv_obj_t *media_position_label = nullptr;
  lv_obj_t *media_duration_label = nullptr;
  lv_image_dsc_t *media_artwork_dsc = nullptr;
  uint8_t *media_artwork_data = nullptr;
  lv_obj_t *camera_image = nullptr;
  lv_obj_t *camera_status = nullptr;
  lv_obj_t *light_popup = nullptr;
  lv_obj_t *light_brightness = nullptr;
  lv_obj_t *light_color_temp = nullptr;
  lv_obj_t *light_red = nullptr;
  lv_obj_t *light_green = nullptr;
  lv_obj_t *light_blue = nullptr;
  lv_obj_t *wled_power = nullptr;
  lv_obj_t *wled_brightness = nullptr;
  lv_obj_t *wled_preset = nullptr;
  lv_obj_t *wled_red = nullptr;
  lv_obj_t *wled_green = nullptr;
  lv_obj_t *wled_blue = nullptr;
  lv_obj_t *wled_effect = nullptr;
  int decimals = -1;
  float gauge_min = 0.f;
  float gauge_max = 100.f;
};

float weather_json_number(JsonVariantConst value) {
  if (value.isNull()) return NAN;
  if (value.is<const char *>()) {
    char *end = nullptr;
    const char *text = value.as<const char *>();
    const float result = std::strtof(text ? text : "", &end);
    return end != text ? result : NAN;
  }
  if (value.is<JsonObjectConst>()) {
    const JsonObjectConst object = value.as<JsonObjectConst>();
    for (const char *key : {"1h", "3h", "24h", "amount"}) {
      const float result = weather_json_number(object[key]);
      if (!std::isnan(result)) return result;
    }
    return NAN;
  }
  return value.as<float>();
}

float weather_probability(JsonVariantConst probability_value,
                          JsonVariantConst pop_value) {
  float value = weather_json_number(probability_value);
  if (std::isnan(value)) value = weather_json_number(pop_value);
  if (std::isnan(value)) return 0.0f;
  return value <= 1.0f ? value * 100.0f : value;
}

int weather_rain_bar_height(float precipitation) {
  if (precipitation <= 0.0f) return 0;
  return std::min(42, std::max(4, static_cast<int>(std::lround(precipitation * 4.0f))));
}

std::unordered_map<std::string, std::vector<SensorWidgetBinding>> g_sensor_widget_bindings;
using PsramEntitySet =
    std::set<std::string, std::less<std::string>,
             PsramAllocator<std::string>>;
PsramEntitySet g_known_ha_entities;
std::unordered_map<std::string, std::string> g_camera_picture_urls;
int64_t g_next_camera_frame_us = 0;
size_t g_camera_entity_index = 0;

SemaphoreHandle_t widget_registry_mutex() {
  static SemaphoreHandle_t mutex = xSemaphoreCreateMutex();
  return mutex;
}

struct MutexGuard {
  explicit MutexGuard(SemaphoreHandle_t mutex) : mutex_(mutex) { xSemaphoreTake(mutex_, portMAX_DELAY); }
  ~MutexGuard() { xSemaphoreGive(mutex_); }
  SemaphoreHandle_t mutex_;
};

lv_color_t weather_temperature_color(float temperature) {
  if (temperature < 0.0f) return lv_color_make(0x87, 0xCE, 0xEB);
  if (temperature < 18.0f) {
    return lv_color_make(0x4D, 0xB3, 0xFF);
  }
  if (temperature < 25.0f) return lv_color_white();
  if (temperature < 30.0f) {
    const float ratio = (temperature - 25.0f) / 5.0f;
    return lv_color_make(0xFF, static_cast<uint8_t>(0xE0 - ratio * 0x70),
                         static_cast<uint8_t>(0x30 - ratio * 0x30));
  }
  if (temperature < 40.0f) {
    const float ratio = (temperature - 30.0f) / 10.0f;
    return lv_color_make(static_cast<uint8_t>(0xF4 - ratio * 0x69),
                         static_cast<uint8_t>(0x43 - ratio * 0x43), 0x00);
  }
  return lv_color_make(0x8B, 0x00, 0x00);
}

void update_weather_forecast(lv_obj_t *column, const char *day,
                             const char *icon, float max_temp, float min_temp,
                             float precipitation, float probability,
                             lv_obj_t *high_label = nullptr,
                             lv_obj_t *low_label = nullptr,
                             lv_obj_t *precipitation_label = nullptr,
                             lv_obj_t *probability_label = nullptr,
                             lv_obj_t *precipitation_bar = nullptr) {
  if (!column) return;
  char high[24];
  char low[24];
  snprintf(high, sizeof(high), "%.1f \xC2\xB0" "C", max_temp);
  snprintf(low, sizeof(low), "%.1f \xC2\xB0" "C", min_temp);
  if (lv_obj_get_child_count(column) >= 6) {
    lv_label_set_text(lv_obj_get_child(column, 0), day);
    lv_label_set_text(lv_obj_get_child(column, 1), icon);
    lv_label_set_text(lv_obj_get_child(column, 2), high);
    lv_label_set_text(lv_obj_get_child(column, 3), low);
    lv_obj_set_style_text_color(lv_obj_get_child(column, 2),
                                weather_temperature_color(max_temp),
                                LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(lv_obj_get_child(column, 3),
                                weather_temperature_color(min_temp),
                                LV_STATE_DEFAULT);
    if (high_label) {
      lv_label_set_text(high_label, high);
      lv_obj_set_style_text_color(high_label,
                                  weather_temperature_color(max_temp),
                                  LV_STATE_DEFAULT);
    }
    if (low_label) {
      lv_label_set_text(low_label, low);
      lv_obj_set_style_text_color(low_label,
                                  weather_temperature_color(min_temp),
                                  LV_STATE_DEFAULT);
    }
    char amount[24];
    char chance[24];
    snprintf(amount, sizeof(amount), "%.1f mm", precipitation);
    snprintf(chance, sizeof(chance), "%.0f %%", probability);
    lv_label_set_text(lv_obj_get_child(column, 4), amount);
    lv_label_set_text(lv_obj_get_child(column, 5), chance);
    if (precipitation_label) lv_label_set_text(precipitation_label, amount);
    if (probability_label) lv_label_set_text(probability_label, chance);
    if (precipitation_bar) {
      lv_obj_set_height(precipitation_bar, weather_rain_bar_height(precipitation));
      lv_obj_align(precipitation_bar, LV_ALIGN_BOTTOM_MID, 0, 0);
    }
  }
}

std::string weather_icon_name(const char *value) {
  const std::string icon = value ? value : "";
  if (icon.rfind("weather-", 0) == 0) return icon;
  if (icon == "01d" || icon == "01n" || icon == "sunny") return "weather-sunny";
  if (icon == "02d" || icon == "02n" || icon == "partlycloudy")
    return "weather-partly-cloudy";
  if (icon == "03d" || icon == "03n" || icon == "04d" || icon == "04n" ||
      icon == "cloudy")
    return "weather-cloudy";
  if (icon == "09d" || icon == "09n" || icon == "10d" || icon == "10n" ||
      icon == "rainy")
    return "weather-rainy";
  if (icon == "11d" || icon == "11n" || icon == "lightning")
    return "weather-lightning";
  if (icon == "13d" || icon == "13n" || icon == "snowy") return "weather-snowy";
  if (icon == "50d" || icon == "50n" || icon == "fog") return "weather-fog";
  return icon;
}

}  // namespace

void register_ha_entity_widget(const std::string &entity_id, lv_obj_t *value_label,
                                lv_obj_t *gauge_arc, int decimals,
                                float gauge_min, float gauge_max,
                                lv_obj_t *unit_label,
                                const std::string &configured_unit) {
  if (entity_id.empty()) {
    ESP_LOGW(TAG, "Ignoring entity widget with empty entity ID");
    return;
  }

  SensorWidgetBinding binding;
  binding.value_label = value_label;
  binding.gauge_arc = gauge_arc;
  binding.decimals = decimals;
  binding.gauge_min = gauge_min;
  binding.gauge_max = gauge_max;
  binding.unit_label = unit_label;
  binding.configured_unit = configured_unit;
  MutexGuard lock(widget_registry_mutex());
  g_sensor_widget_bindings[entity_id].push_back(binding);
  if (value_label) {
    lv_obj_add_event_cb(value_label, [](lv_event_t *event) {
      if (lv_event_get_code(event) == LV_EVENT_DELETE)
        unregister_ha_widget_object(
            static_cast<lv_obj_t *>(lv_event_get_current_target(event)));
    }, LV_EVENT_DELETE, nullptr);
  }
  if (gauge_arc) {
    lv_obj_add_event_cb(gauge_arc, [](lv_event_t *event) {
      if (lv_event_get_code(event) == LV_EVENT_DELETE)
        unregister_ha_widget_object(
            static_cast<lv_obj_t *>(lv_event_get_current_target(event)));
    }, LV_EVENT_DELETE, nullptr);
  }
  if (unit_label) {
    lv_obj_add_event_cb(unit_label, [](lv_event_t *event) {
      if (lv_event_get_code(event) == LV_EVENT_DELETE)
        unregister_ha_widget_object(
            static_cast<lv_obj_t *>(lv_event_get_current_target(event)));
    }, LV_EVENT_DELETE, nullptr);
  }
  ESP_LOGD(TAG, "Registered entity widget for %s", entity_id.c_str());
}

void register_ha_entity_icon(const std::string &entity_id, lv_obj_t *icon_label) {
  if (entity_id.empty() || icon_label == nullptr) return;
  SensorWidgetBinding binding;
  binding.entity_icon = icon_label;
  MutexGuard lock(widget_registry_mutex());
  g_sensor_widget_bindings[entity_id].push_back(binding);
  lv_obj_add_event_cb(icon_label, [](lv_event_t *event) {
    if (lv_event_get_code(event) == LV_EVENT_DELETE)
      unregister_ha_widget_object(
          static_cast<lv_obj_t *>(lv_event_get_current_target(event)));
  }, LV_EVENT_DELETE, nullptr);
}

void register_ha_climate_widget(const std::string &entity_id,
                                const TileData::Geometry &tile_geo,
                                lv_obj_t *current_temperature,
                                lv_obj_t *setpoint,
                                lv_obj_t *mode,
                                lv_obj_t *icon,
                                lv_obj_t *minus,
                                lv_obj_t *plus,
                                lv_obj_t *target_arc,
                                lv_obj_t *current_marker,
                                lv_obj_t *mode_button,
                                lv_obj_t *battery_icon,
                                lv_obj_t *battery_level,
                                const std::string &battery_entity) {
  if (entity_id.empty()) return;
  SensorWidgetBinding binding;
  binding.tile_geo = tile_geo;
  binding.climate_current_temperature = current_temperature;
  binding.climate_setpoint = setpoint;
  binding.climate_mode = mode;
  binding.climate_icon = icon;
  binding.climate_minus = minus;
  binding.climate_plus = plus;
  binding.climate_target_arc = target_arc;
  binding.climate_current_marker = current_marker;
  binding.climate_mode_button = mode_button;
  binding.climate_battery_icon = battery_icon;
  binding.climate_battery_level = battery_level;
  binding.climate_battery_entity = battery_entity;
  MutexGuard lock(widget_registry_mutex());
  g_sensor_widget_bindings[entity_id].push_back(binding);
  const auto watch = [](lv_obj_t *object) {
    if (!object) return;
    lv_obj_add_event_cb(object, [](lv_event_t *event) {
      if (lv_event_get_code(event) == LV_EVENT_DELETE) {
        unregister_ha_widget_object(
            static_cast<lv_obj_t *>(lv_event_get_current_target(event)));
      }
    }, LV_EVENT_DELETE, nullptr);
  };
  watch(current_temperature);
  watch(setpoint);
  watch(mode);
  watch(icon);
  watch(mode_button);
  watch(battery_icon);
  watch(battery_level);
  ESP_LOGI(TAG,
           "Registered climate widget: entity=%s arc=%p marker=%p "
           "temperature=%p setpoint=%p",
           entity_id.c_str(), static_cast<void *>(target_arc),
           static_cast<void *>(current_marker),
           static_cast<void *>(current_temperature),
           static_cast<void *>(setpoint));
}

struct MediaArtworkDownload {
  uint8_t *data = nullptr;
  size_t size = 0;
  size_t capacity = 0;
  size_t limit = kMaxMediaArtworkBytes;
  bool failed = false;
  const char *failure_reason = "";

  bool append(const uint8_t *chunk, size_t length) {
    if (chunk == nullptr || length > limit || size > limit - length) {
      failed = true;
      failure_reason = chunk == nullptr ? "invalid data" : "image exceeds size limit";
      return false;
    }
    if (size + length > capacity) {
      size_t new_capacity =
          std::min(limit, std::max(size + length, capacity ? capacity * 2 : 4096U));
      auto *new_data = static_cast<uint8_t *>(heap_caps_realloc(
          data, new_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
      if (new_data == nullptr && new_capacity > size + length) {
        new_capacity = std::min(limit, size + length +
            std::min<size_t>(64U * 1024U, limit - size - length));
        new_data = static_cast<uint8_t *>(heap_caps_realloc(
            data, new_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (new_data == nullptr && new_capacity > size + length) {
          new_capacity = size + length;
          new_data = static_cast<uint8_t *>(heap_caps_realloc(
              data, new_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        }
      }
      if (new_data == nullptr) {
        failed = true;
        failure_reason = "PSRAM allocation failed";
        return false;
      }
      data = new_data;
      capacity = new_capacity;
    }
    std::memcpy(data + size, chunk, length);
    size += length;
    return true;
  }

  ~MediaArtworkDownload() { heap_caps_free(data); }
};

esp_err_t media_artwork_http_event(esp_http_client_event_t *event) {
  if (event == nullptr || event->user_data == nullptr ||
      event->event_id != HTTP_EVENT_ON_DATA || event->data_len <= 0)
    return ESP_OK;
  auto *download = static_cast<MediaArtworkDownload *>(event->user_data);
  return download->append(static_cast<const uint8_t *>(event->data),
                          static_cast<size_t>(event->data_len))
             ? ESP_OK
             : ESP_ERR_NO_MEM;
}

void release_media_artwork(lv_obj_t *object) {
  const auto it = media_artwork_cache.find(object);
  if (it == media_artwork_cache.end()) return;
  ESP_LOGD(TAG, "Releasing cached media artwork for image=%p (%ux%u, %u bytes)",
           static_cast<void *>(object),
           static_cast<unsigned>(it->second.descriptor.header.w),
           static_cast<unsigned>(it->second.descriptor.header.h),
           static_cast<unsigned>(it->second.descriptor.data_size));
  heap_caps_free(it->second.pixels);
  media_artwork_cache.erase(it);
}

void register_ha_media_widget(const std::string &entity_id,
                              lv_obj_t *title,
                              lv_obj_t *subtitle,
                              lv_obj_t *state,
                              lv_obj_t *play_pause,
                              lv_obj_t *icon,
                              lv_obj_t *artwork,
                              lv_obj_t *volume_slider,
                              lv_obj_t *volume_label,
                              lv_obj_t *mute_button,
                              lv_obj_t *position_slider,
                              lv_obj_t *position_label,
                              lv_obj_t *duration_label) {
  if (entity_id.empty()) return;
  SensorWidgetBinding binding;
  binding.media_title = title;
  binding.media_subtitle = subtitle;
  binding.media_state = state;
  binding.media_play_pause = play_pause;
  binding.media_icon = icon;
  binding.media_artwork = artwork;
  binding.media_volume_slider = volume_slider;
  binding.media_volume_label = volume_label;
  binding.media_mute_button = mute_button;
  binding.media_position_slider = position_slider;
  binding.media_position_label = position_label;
  binding.media_duration_label = duration_label;
  MutexGuard lock(widget_registry_mutex());
  g_sensor_widget_bindings[entity_id].push_back(binding);
  const auto watch = [](lv_obj_t *object) {
    if (!object) return;
    lv_obj_add_event_cb(object, [](lv_event_t *event) {
      if (lv_event_get_code(event) == LV_EVENT_DELETE) {
        release_media_artwork(
            static_cast<lv_obj_t *>(lv_event_get_current_target(event)));
        unregister_ha_widget_object(
            static_cast<lv_obj_t *>(lv_event_get_current_target(event)));
      }
    }, LV_EVENT_DELETE, nullptr);
  };
  watch(title);
  watch(subtitle);
  watch(state);
  watch(play_pause);
  watch(icon);
  watch(artwork);
  watch(volume_slider);
  watch(volume_label);
  watch(mute_button);
  watch(position_slider);
  watch(position_label);
  watch(duration_label);
  ESP_LOGD(TAG, "Registered media widget for %s", entity_id.c_str());
}

void register_ha_camera_widget(const std::string &entity_id,
                               lv_obj_t *image,
                               lv_obj_t *status) {
  if (entity_id.empty() || image == nullptr) return;
  SensorWidgetBinding binding;
  binding.camera_image = image;
  binding.camera_status = status;
  MutexGuard lock(widget_registry_mutex());
  g_sensor_widget_bindings[entity_id].push_back(binding);
  const auto watch = [](lv_obj_t *object) {
    if (!object) return;
    lv_obj_add_event_cb(object, [](lv_event_t *event) {
      if (lv_event_get_code(event) == LV_EVENT_DELETE) {
        release_media_artwork(
            static_cast<lv_obj_t *>(lv_event_get_current_target(event)));
        unregister_ha_widget_object(
            static_cast<lv_obj_t *>(lv_event_get_current_target(event)));
      }
    }, LV_EVENT_DELETE, nullptr);
  };
  watch(image);
  watch(status);
  ESP_LOGD(TAG, "Registered camera widget for %s", entity_id.c_str());
}

static bool gallery_start_gif(lv_obj_t *image, uint8_t *data, size_t size,
                              const char *source_path = nullptr);
static void gallery_stop_gif(lv_obj_t *image);

static std::string gallery_log_path(const std::string &source) {
  const size_t scheme = source.find("://");
  if (scheme == std::string::npos) {
    if (source.rfind("/api/", 0) == 0 || source.rfind("/local/", 0) == 0 ||
        source.rfind("/media/", 0) == 0)
      return source.substr(0, source.find_first_of("?#"));
    return source;
  }
  std::string path = source.substr(0, source.find_first_of("?#"));
  const size_t authority = scheme + 3;
  const size_t end = path.find('/', authority);
  const size_t credentials = path.rfind('@', end == std::string::npos ? path.size() : end);
  if (credentials != std::string::npos && credentials >= authority)
    path.erase(authority, credentials - authority + 1);
  return path;
}

static bool gallery_load_failed(const std::string &path, const char *stage,
                                 const std::string &reason) {
  ESP_LOGW(TAG, "Gallery: image load failed path='%s' stage=%s reason=%s "
               "(free_psram=%u, largest_psram=%u)",
           gallery_log_path(path).c_str(), stage, reason.c_str(),
           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
           static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
  return false;
}

static bool is_gif(const uint8_t *data, size_t size) {
  return size >= 6 && (std::memcmp(data, "GIF87a", 6) == 0 ||
                       std::memcmp(data, "GIF89a", 6) == 0);
}

bool update_media_artwork(lv_obj_t *image, const std::string &picture_url,
                          bool gallery = false) {
  const auto fail = [&](const std::string &reason) {
    if (gallery) gallery_load_failed(picture_url, "download", reason);
    return false;
  };
  if (image == nullptr) return fail("Image widget is null");
  ESP_LOGD(TAG, "Media artwork update requested: image=%p url_length=%u",
           static_cast<void *>(image),
           static_cast<unsigned>(picture_url.size()));
  if (gallery) gallery_stop_gif(image);
  release_media_artwork(image);
  lv_image_set_src(image, nullptr);
  lv_obj_add_flag(image, LV_OBJ_FLAG_HIDDEN);
  if (picture_url.empty()) {
    ESP_LOGD(TAG, "No entity_picture supplied; using media icon fallback");
    return fail("Image URL is empty");
  }
  if (home_assistant_url.empty()) {
    ESP_LOGW(TAG, "Cannot load entity_picture: Home Assistant URL is empty");
    return fail("Home Assistant URL is empty");
  }

  std::string url = picture_url;
  if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
    std::string base = home_assistant_url;
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (!url.empty() && url.front() != '/') url.insert(url.begin(), '/');
    url = base + url;
  }
  MediaArtworkDownload download;
  esp_http_client_config_t http_config = {};
  http_config.url = url.c_str();
  http_config.method = HTTP_METHOD_GET;
  http_config.timeout_ms = 5000;
  http_config.event_handler = media_artwork_http_event;
  http_config.user_data = &download;
  esp_http_client_handle_t client = esp_http_client_init(&http_config);
  if (client == nullptr) {
    ESP_LOGW(TAG, "Unable to initialize media artwork request");
    return fail("Unable to initialize HTTP client");
  }
  ESP_LOGD(TAG, "Downloading media artwork (%s URL, %u byte limit)",
           picture_url.rfind("http", 0) == 0 ? "absolute" : "relative",
           static_cast<unsigned>(kMaxMediaArtworkBytes));
  const std::string auth = "Bearer " + home_assistant_token;
  esp_http_client_set_header(client, "Authorization", auth.c_str());
  esp_http_client_set_header(client, "Accept",
                             gallery ? "image/gif, image/png, image/jpeg"
                                     : "image/jpeg");
  const esp_err_t result = esp_http_client_perform(client);
  const int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);
  if (result != ESP_OK || status < 200 || status >= 300 || download.size == 0 ||
      download.failed) {
    ESP_LOGW(TAG, "Media artwork request failed (status=%d, error=%s)",
             status, esp_err_to_name(result));
    if (url.find("/api/camera_proxy/") != std::string::npos &&
        download.data != nullptr && download.size > 0) {
      const size_t preview_size = std::min<size_t>(download.size, 160);
      ESP_LOGW(TAG, "Home Assistant camera proxy response: %.*s",
               static_cast<int>(preview_size),
               reinterpret_cast<const char *>(download.data));
    }
    return fail("HTTP status=" + std::to_string(status) + ", error=" + esp_err_to_name(result) +
                ", bytes=" + std::to_string(download.size) + ", limit=" + std::to_string(download.limit) +
                (download.failed ? ", " + std::string(download.failure_reason) : ""));
  }
  ESP_LOGD(TAG, "Media artwork download completed: status=%d bytes=%u",
           status, static_cast<unsigned>(download.size));
  if (download.size >= 4) {
    ESP_LOGD(TAG, "Media artwork response signature=%02X %02X %02X %02X",
             download.data[0], download.data[1], download.data[2], download.data[3]);
  } else {
    ESP_LOGW(TAG, "Media artwork response is too short: %u bytes",
             static_cast<unsigned>(download.size));
  }
  if (gallery && is_gif(download.data, download.size)) {
    if (!gallery_start_gif(image, download.data, download.size, picture_url.c_str()))
      return gallery_load_failed(picture_url, "GIF playback", "Unable to start GIF playback");
    download.data = nullptr;
    return true;
  }
  return display_image_from_memory(image, download.data, download.size,
                                    gallery ? picture_url.c_str() : nullptr);
}

bool display_image_from_memory(lv_obj_t *image, const uint8_t *data,
                               size_t size, const char *source_path) {
  const auto fail = [&](const std::string &reason) {
    if (source_path != nullptr) gallery_load_failed(source_path, "decode", reason);
    return false;
  };
  if (image == nullptr || data == nullptr || size == 0)
    return fail("Image widget or input is null, or image data is empty");
  release_media_artwork(image);
  lv_image_set_src(image, nullptr);
  lv_obj_add_flag(image, LV_OBJ_FLAG_HIDDEN);

  uint32_t decoded_width = 0;
  uint32_t decoded_height = 0;
  size_t pixel_bytes = 0;
  uint8_t *pixels = nullptr;
  uint32_t output_size = 0;
  esp_err_t decode_result = ESP_ERR_NOT_SUPPORTED;
  const bool is_jpeg = size >= 2 && data[0] == 0xff && data[1] == 0xd8;
#if SOC_JPEG_DECODE_SUPPORTED
  if (is_jpeg) {
    jpeg_decode_picture_info_t info = {};
    const esp_err_t info_result = jpeg_decoder_get_info(data, size, &info);
    const bool hardware_header_valid = info_result == ESP_OK;
    if (info_result != ESP_OK) {
      int software_width = 0;
      int software_height = 0;
      if (!stbi_info_from_memory(data, static_cast<int>(size),
                                 &software_width, &software_height,
                                 nullptr) ||
          software_width <= 0 || software_height <= 0) {
        ESP_LOGW(TAG, "Media artwork is not a supported JPEG (%s); software header parsing failed: %s",
                 esp_err_to_name(info_result),
                 stbi_failure_reason() ? stbi_failure_reason() : "unknown error");
        return fail("JPEG header parsing failed: " +
                    std::string(stbi_failure_reason() ? stbi_failure_reason() : "unknown error"));
      }
      info.width = static_cast<uint32_t>(software_width);
      info.height = static_cast<uint32_t>(software_height);
      ESP_LOGD(TAG, "Hardware JPEG header parsing failed (%s); using software metadata: %ux%u",
               esp_err_to_name(info_result),
               static_cast<unsigned>(info.width),
               static_cast<unsigned>(info.height));
    }
    ESP_LOGD(TAG, "Media artwork JPEG metadata: %ux%u sampling=%d",
             static_cast<unsigned>(info.width),
             static_cast<unsigned>(info.height),
             static_cast<int>(info.sample_method));

#if 0
    if (info.width == 0 || info.height == 0 || info.width > 512 ||
        info.height > 512) {
      ESP_LOGW(TAG, "Media artwork dimensions exceed 512x512");
      return false;
    }
#endif
    decoded_width = (info.width + 15U) & ~15U;
    decoded_height = (info.height + 15U) & ~15U;
    pixel_bytes =
        static_cast<size_t>(decoded_width) * decoded_height * 2U;
    jpeg_decode_memory_alloc_cfg_t output_memory_config = {};
    output_memory_config.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER;
    size_t allocated_pixel_bytes = 0;
    pixels = static_cast<uint8_t *>(jpeg_alloc_decoder_mem(
        pixel_bytes, &output_memory_config, &allocated_pixel_bytes));
    if (pixels == nullptr) {
      ESP_LOGW(TAG, "Unable to allocate %u media artwork bytes in PSRAM",
               static_cast<unsigned>(pixel_bytes));
      return fail("Unable to allocate hardware JPEG output: requested=" + std::to_string(pixel_bytes) +
                  " bytes, dimensions=" + std::to_string(decoded_width) + "x" + std::to_string(decoded_height));
    }
    pixel_bytes = allocated_pixel_bytes;
    ESP_LOGD(TAG, "Allocated media artwork decode buffer: %u bytes in PSRAM",
             static_cast<unsigned>(pixel_bytes));
    if (hardware_header_valid) {
      jpeg_decode_engine_cfg_t engine_config = {};
      engine_config.timeout_ms = 5000;
      jpeg_decoder_handle_t decoder = nullptr;
      const esp_err_t engine_result =
          jpeg_new_decoder_engine(&engine_config, &decoder);
      if (engine_result == ESP_OK) {
        jpeg_decode_cfg_t decode_config = {};
        decode_config.output_format = JPEG_DECODE_OUT_FORMAT_RGB565;
        decode_config.rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR;
        decode_config.conv_std = JPEG_YUV_RGB_CONV_STD_BT601;
        decode_result = jpeg_decoder_process(
            decoder, &decode_config, data, size, pixels,
            pixel_bytes, &output_size);
        jpeg_del_decoder_engine(decoder);
      } else {
        decode_result = engine_result;
      }
    }
  }
#endif
  if (decode_result != ESP_OK || output_size == 0) {
    heap_caps_free(pixels);
    if (is_jpeg)
      ESP_LOGW(TAG, "Hardware JPEG decode failed (%s, output=%u); trying software decoder",
               esp_err_to_name(decode_result), static_cast<unsigned>(output_size));
    int software_width = 0;
    int software_height = 0;
    int software_channels = 0;
    if (!stbi_info_from_memory(data, static_cast<int>(size), &software_width,
                               &software_height, &software_channels)) {
      const char *reason = stbi_failure_reason();
      ESP_LOGW(TAG, "Software image header parsing failed: %s", reason ? reason : "unknown error");
      return fail("Software image header parsing failed: " + std::string(reason ? reason : "unknown error"));
    }
    if (software_width <= 0 || software_height <= 0 ||
        static_cast<size_t>(software_width) >
            kMaxMediaArtworkPixels /
                static_cast<size_t>(software_height)) {
      ESP_LOGW(TAG, "Software image dimensions are invalid or too large");
      return fail("Invalid or oversized image dimensions=" + std::to_string(software_width) + "x" +
                  std::to_string(software_height) + ", pixel_limit=" + std::to_string(kMaxMediaArtworkPixels));
    }
#if defined(CONFIG_IDF_TARGET_ESP32S3)
    if (is_jpeg) {
      decoded_width = static_cast<uint32_t>(software_width);
      decoded_height = static_cast<uint32_t>(software_height);
      pixel_bytes = static_cast<size_t>(decoded_width) * decoded_height * 2U;
      pixels = static_cast<uint8_t *>(heap_caps_malloc(
          pixel_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
      if (pixels == nullptr) {
        ESP_LOGW(TAG, "Unable to allocate ROM JPEG output in PSRAM");
        return fail("Unable to allocate ROM JPEG output: requested=" + std::to_string(pixel_bytes) + " bytes");
      }
      if (!decode_jpeg_with_rom(data, size, pixels,
                                decoded_width)) {
        heap_caps_free(pixels);
        return fail("ROM JPEG decoding failed");
      }
      output_size = static_cast<uint32_t>(pixel_bytes);
      ESP_LOGD(TAG, "ROM JPEG decode completed: %ux%u output=%u bytes",
               static_cast<unsigned>(decoded_width),
               static_cast<unsigned>(decoded_height),
               static_cast<unsigned>(output_size));
    } else
#endif
#if defined(CONFIG_IDF_TARGET_ESP32P4)
    if (is_jpeg || (size >= 8 && std::memcmp(data, "\x89PNG\r\n\x1a\n", 8) == 0)) {
      pixels = is_jpeg
          ? stbi__jpeg_load_rgb565_from_memory(data, static_cast<int>(size),
                                              &software_width, &software_height)
          : stbi__png_load_rgb565_from_memory(data, static_cast<int>(size),
                                             &software_width, &software_height);
      if (pixels == nullptr) {
        const char *reason = stbi_failure_reason();
        ESP_LOGW(TAG, "Software %s RGB565 decode failed: %s (%dx%d, %d channels)",
                 is_jpeg ? "JPEG" : "PNG", reason ? reason : "unknown error",
                 software_width, software_height, software_channels);
        return fail("Software " + std::string(is_jpeg ? "JPEG" : "PNG") + " RGB565 decode failed: " +
                    std::string(reason ? reason : "unknown error") +
                    ", dimensions=" + std::to_string(software_width) + "x" + std::to_string(software_height) +
                    ", channels=" + std::to_string(software_channels));
      }
      decoded_width = static_cast<uint32_t>(software_width);
      decoded_height = static_cast<uint32_t>(software_height);
      pixel_bytes = static_cast<size_t>(decoded_width) * decoded_height * 2U;
      output_size = static_cast<uint32_t>(pixel_bytes);
    } else
#endif
    {
      stbi_uc *software_pixels = stbi_load_from_memory(
          data, static_cast<int>(size), &software_width,
          &software_height, &software_channels, 3);
      if (software_pixels == nullptr) {
        ESP_LOGW(TAG, "Software image decode failed: %s",
                 stbi_failure_reason() ? stbi_failure_reason() : "unknown error");
        return fail("Software image decode failed: " +
                    std::string(stbi_failure_reason() ? stbi_failure_reason() : "unknown error"));
      }
      decoded_width = static_cast<uint32_t>(software_width);
      decoded_height = static_cast<uint32_t>(software_height);
      pixel_bytes = static_cast<size_t>(decoded_width) * decoded_height * 2U;
      pixels = static_cast<uint8_t *>(heap_caps_malloc(
          pixel_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
      if (pixels == nullptr) {
        stbi_image_free(software_pixels);
        ESP_LOGW(TAG, "Unable to allocate software image output in PSRAM");
        return fail("Unable to allocate RGB565 output: requested=" + std::to_string(pixel_bytes) + " bytes");
      }
      for (size_t i = 0; i < static_cast<size_t>(software_width) *
                                 static_cast<size_t>(software_height);
           ++i) {
        const uint8_t red = software_pixels[i * 3];
        const uint8_t green = software_pixels[i * 3 + 1];
        const uint8_t blue = software_pixels[i * 3 + 2];
        const uint16_t rgb565 = static_cast<uint16_t>(
            ((red & 0xF8) << 8) | ((green & 0xFC) << 3) | (blue >> 3));
        std::memcpy(pixels + i * 2, &rgb565, sizeof(rgb565));
      }
      stbi_image_free(software_pixels);
      output_size = static_cast<uint32_t>(pixel_bytes);
      ESP_LOGD(TAG, "Software image decode completed: %ux%u output=%u bytes",
               static_cast<unsigned>(decoded_width),
               static_cast<unsigned>(decoded_height),
               static_cast<unsigned>(output_size));
    }
  }
  ESP_LOGD(TAG, "Image decode completed: output=%u bytes",
           static_cast<unsigned>(output_size));

  MediaArtwork artwork;
  artwork.pixels = pixels;
  artwork.descriptor.header.cf = LV_COLOR_FORMAT_RGB565;
  artwork.descriptor.header.w = decoded_width;
  artwork.descriptor.header.h = decoded_height;
  artwork.descriptor.data_size = output_size;
  artwork.descriptor.data = pixels;
  media_artwork_cache.emplace(image, artwork);
  lv_image_set_src(image, &media_artwork_cache.at(image).descriptor);
  const uint32_t target_width = lv_obj_get_width(image);
  const uint32_t target_height = lv_obj_get_height(image);
  if (target_width > 0 && target_height > 0) {
    const uint32_t width_scale =
        (target_width * 256U) / decoded_width;
    const uint32_t height_scale =
        (target_height * 256U) / decoded_height;
    lv_image_set_scale(image, std::min(width_scale, height_scale));
  }
  lv_obj_clear_flag(image, LV_OBJ_FLAG_HIDDEN);
  ESP_LOGD(TAG, "Displayed media artwork: %ux%u (%u bytes)",
           static_cast<unsigned>(decoded_width), static_cast<unsigned>(decoded_height),
           static_cast<unsigned>(output_size));
  return true;
}

void process_one_ha_camera_frame() {
  const int64_t now = esp_timer_get_time();
  if (now < g_next_camera_frame_us) return;
  g_next_camera_frame_us = now + 2000000;

  std::vector<std::pair<std::string, std::vector<SensorWidgetBinding>>> cameras;
  {
    MutexGuard lock(widget_registry_mutex());
    for (const auto &entry : g_sensor_widget_bindings) {
      bool has_camera = false;
      for (const auto &binding : entry.second) {
        if (binding.camera_image != nullptr) {
          has_camera = true;
          break;
        }
      }
      if (has_camera) cameras.emplace_back(entry.first, entry.second);
    }
  }
  if (cameras.empty()) return;
  if (g_camera_entity_index >= cameras.size()) g_camera_entity_index = 0;
  const auto &camera = cameras[g_camera_entity_index++];
  const std::string &entity_id = camera.first;
  const auto &bindings = camera.second;
  if (entity_id.empty() || home_assistant_url.empty() ||
      home_assistant_token.empty()) {
    return;
  }

  std::string base = home_assistant_url;
  while (!base.empty() && base.back() == '/') base.pop_back();
  std::string url = base + "/api/camera_proxy/" + entity_id;
  const auto picture_url = g_camera_picture_urls.find(entity_id);
  if (picture_url != g_camera_picture_urls.end() &&
      !picture_url->second.empty()) {
    url = picture_url->second;
  }
  bool loaded = false;
  for (const auto &binding : bindings) {
    if (binding.camera_image == nullptr) continue;
    loaded = update_media_artwork(binding.camera_image, url) || loaded;
    if (binding.camera_status != nullptr) {
      lv_label_set_text(binding.camera_status, loaded ? "Live" : "Unavailable");
      lv_obj_set_style_text_color(binding.camera_status,
                                  loaded ? lv_color_make(0x66, 0xDD, 0x88)
                                         : lv_color_make(0xFF, 0x88, 0x88),
                                  0);
    }
  }
  if (!loaded) g_next_camera_frame_us = now + 10000000;
}

// ── Gallery tile slideshow ────────────────────────────────────────────────
//
// All gallery state is owned by the ESPHome/LVGL loop task: tiles are built,
// slides advance, and bindings are removed (LV_EVENT_DELETE) on that task,
// so no registry mutex is needed.

struct GalleryGifState {
  explicit GalleryGifState(uint8_t *input, size_t size)
      : data(input), decoder(input, size), mutex(xSemaphoreCreateMutex()) {}
  GalleryGifState(const std::string &path, size_t size)
      : data(nullptr), decoder(nullptr, 0), mutex(xSemaphoreCreateMutex()),
        sd_file(path), source_path(path), input_size(size) {}
  ~GalleryGifState() {
    if (mutex != nullptr) vSemaphoreDelete(mutex);
    heap_caps_free(data);
  }
  void retain() { references.fetch_add(1, std::memory_order_relaxed); }
  void release() {
    if (references.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
  }

  uint8_t *data;
  GalleryGifDecoder decoder;
  SemaphoreHandle_t mutex;
  std::string sd_file;
  std::string source_path;
  size_t input_size = 0;
  std::atomic<unsigned> references{1};
  std::atomic<bool> cancelled{false};
  bool initialized = false;
  bool busy = false;
  bool ready = false;
  bool failed = false;
  bool finished = false;
  unsigned completed_loops = 0;
  int64_t next_queue_retry_us = 0;
};

struct GalleryMediaDownloadState {
  explicit GalleryMediaDownloadState(std::string address)
      : url(std::move(address)), mutex(xSemaphoreCreateMutex()) {}
  ~GalleryMediaDownloadState() {
    if (mutex != nullptr) vSemaphoreDelete(mutex);
    heap_caps_free(data);
    heap_caps_free(pixels);
  }
  void retain() { references.fetch_add(1, std::memory_order_relaxed); }
  void release() {
    if (references.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
  }
  std::string url;
  SemaphoreHandle_t mutex;
  std::atomic<unsigned> references{1};
  std::atomic<bool> cancelled{false};
  uint8_t *data = nullptr;
  uint8_t *pixels = nullptr;
  size_t size = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  bool done = false;
  bool success = false;
  bool frame_allocation_failed = false;
};

struct GalleryBinding {
  lv_obj_t *image = nullptr;
  lv_obj_t *status = nullptr;
  lv_obj_t *placeholder_icon = nullptr;
  int source = 0;            // 0 = SD folder, 1 = HA image entity, 2 = HA media
  std::string sd_path;       // sanitized path relative to /sdcard
  std::string entity_id;
  std::string media_folder;
  std::vector<std::string> media_directories;
  std::set<std::string> media_seen_directories;
  std::set<GalleryMediaString, std::less<GalleryMediaString>,
           GalleryMediaAllocator<GalleryMediaString>> media_seen_files;
  std::vector<const GalleryMediaString *,
              GalleryMediaAllocator<const GalleryMediaString *>> media_files;
  std::string media_current_id;
  std::string media_resolve_id;
  uint32_t media_request = 0;
  bool media_request_resolve = false;
  bool media_scanning = false;
  bool media_rescan_next = false;
  GalleryMediaDownloadState *media_download = nullptr;
  int64_t interval_us = 10 * 1000000LL;
  size_t next_file_index = 0;
  int64_t next_due_us = 0;
  bool has_image = false;
  GalleryGifState *gif = nullptr;
  int64_t next_frame_us = 0;
  std::string current_file;
};

static std::vector<GalleryBinding> g_gallery_bindings;
static int64_t g_next_gallery_us = 0;
constexpr size_t kMaxGalleryFiles = 128;
constexpr size_t kMaxGalleryMediaFiles = 4096;
constexpr size_t kMaxGalleryDirectories = 128;
static QueueHandle_t g_gallery_gif_queue = nullptr;
static QueueHandle_t g_gallery_media_download_queue = nullptr;
static void gallery_set_status(GalleryBinding &binding, const char *text);

#if defined(CONFIG_IDF_TARGET_ESP32P4)
constexpr size_t kGalleryJpegPrefixBytes = 64U * 1024U;
constexpr size_t kMaxGalleryStreamedJpegBytes = 32U * 1024U * 1024U;

struct GalleryJpegHttpReader {
  esp_http_client_handle_t client;
  GalleryMediaDownloadState *state;
  const uint8_t *prefix;
  size_t prefix_size;
  size_t offset = 0;
  size_t received = 0;
  const char *failure_reason = "";
};

static size_t gallery_jpeg_http_read(void *context, uint8_t *buffer, size_t size) {
  auto &reader = *static_cast<GalleryJpegHttpReader *>(context);
  if (reader.failure_reason[0] != '\0') return 0;
  size_t copied = std::min(size, reader.prefix_size - reader.offset);
  if (buffer != nullptr)
    std::memcpy(buffer, reader.prefix + reader.offset, copied);
  reader.offset += copied;
  uint8_t discard[512];
  while (copied < size) {
    if (reader.state->cancelled.load(std::memory_order_relaxed)) {
      reader.failure_reason = "Download cancelled";
      break;
    }
    if (reader.received >= kMaxGalleryStreamedJpegBytes) {
      char extra;
      const int count = esp_http_client_read(reader.client, &extra, 1);
      if (count > 0) {
        reader.failure_reason = "Image exceeds size limit";
        reader.received += static_cast<size_t>(count);
      } else if (count < 0) {
        reader.failure_reason = "HTTP stream read failed";
      } else if (!esp_http_client_is_complete_data_received(reader.client)) {
        reader.failure_reason = "Truncated HTTP stream";
      }
      break;
    }
    const size_t requested = std::min({size - copied, sizeof(discard),
                                       kMaxGalleryStreamedJpegBytes - reader.received});
    const int count = esp_http_client_read(
        reader.client, reinterpret_cast<char *>(buffer ? buffer + copied : discard),
        static_cast<int>(requested));
    if (count <= 0) {
      if (count < 0) reader.failure_reason = "HTTP stream read failed";
      else if (!esp_http_client_is_complete_data_received(reader.client))
        reader.failure_reason = "Truncated HTTP stream";
      break;
    }
    reader.received += static_cast<size_t>(count);
    copied += static_cast<size_t>(count);
  }
  return copied;
}
#endif

static void gallery_media_download_worker(void *) {
  for (;;) {
    GalleryMediaDownloadState *state = nullptr;
    if (xQueueReceive(g_gallery_media_download_queue, &state, portMAX_DELAY) != pdTRUE)
      continue;
    if (state->cancelled.load(std::memory_order_relaxed)) {
      state->release();
      continue;
    }
    MediaArtworkDownload download;
    download.limit = kMaxGalleryImageBytes;
    esp_http_client_config_t config = {};
    config.url = state->url.c_str();
    config.method = HTTP_METHOD_GET;
    config.timeout_ms = 10000;
    config.disable_auto_redirect = true;
    // Direct reads also emit ON_DATA; only perform() should append via callbacks.
#if !defined(CONFIG_IDF_TARGET_ESP32P4)
    config.event_handler = media_artwork_http_event;
    config.user_data = &download;
#endif
    esp_http_client_handle_t client = esp_http_client_init(&config);
    bool success = false;
    uint8_t *decoded = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    bool frame_allocation_failed = false;
    bool decode_failed = false;
    if (client != nullptr) {
      esp_http_client_set_header(client, "Accept", "image/gif, image/png, image/jpeg");
#if defined(CONFIG_IDF_TARGET_ESP32P4)
      esp_err_t result = esp_http_client_open(client, 0);
      const int64_t content_length = result == ESP_OK ? esp_http_client_fetch_headers(client) : -1;
      if (result == ESP_OK && content_length < 0) result = ESP_FAIL;
      const int status = esp_http_client_get_status_code(client);
      bool stream_attempted = false;
      if (result == ESP_OK && status >= 200 && status < 300) {
        if (content_length > static_cast<int64_t>(kMaxGalleryStreamedJpegBytes)) {
          download.failed = true;
          download.failure_reason = "Image exceeds size limit";
        } else {
          uint8_t chunk[4096];
          bool complete = false;
          bool prefetch = true;
          const auto read_chunk = [&]() {
            if (complete || download.failed) return false;
            if (state->cancelled.load(std::memory_order_relaxed)) {
              result = ESP_FAIL;
              return false;
            }
            size_t requested = sizeof(chunk);
            if (prefetch && download.size >= 2 && download.data[0] == 0xff && download.data[1] == 0xd8)
              requested = std::min(requested, kGalleryJpegPrefixBytes - download.size);
            const int count = esp_http_client_read(client, reinterpret_cast<char *>(chunk),
                                                   static_cast<int>(requested));
            if (count <= 0) {
              complete = true;
              if (count < 0 || !esp_http_client_is_complete_data_received(client)) {
                download.failed = true;
                download.failure_reason = count < 0 ? "HTTP stream read failed" : "Truncated HTTP stream";
              }
              return false;
            }
            if (!download.append(chunk, static_cast<size_t>(count))) return false;
            if (download.size >= 2 && !(download.data[0] == 0xff && download.data[1] == 0xd8) &&
                content_length > static_cast<int64_t>(download.limit)) {
              download.failed = true;
              download.failure_reason = "Image exceeds size limit";
              return false;
            }
            return true;
          };
          while (read_chunk()) {
            if (download.size >= kGalleryJpegPrefixBytes && download.data[0] == 0xff && download.data[1] == 0xd8)
              break;
          }
          if (!download.failed && result == ESP_OK && download.size >= 2 &&
              download.data[0] == 0xff && download.data[1] == 0xd8) {
            GalleryJpegHttpReader reader{client, state, download.data, download.size};
            reader.received = download.size;
            int decode_error = 0;
            stream_attempted = true;
            success = gallery_decode_jpeg_stream(gallery_jpeg_http_read, &reader,
                                                  download.data, download.size,
                                                  &decoded, &width, &height, &decode_error);
            if (success) {
              while (gallery_jpeg_http_read(&reader, nullptr, 4096) > 0) {}
              if (reader.failure_reason[0] != '\0') {
                heap_caps_free(decoded);
                decoded = nullptr;
                success = false;
              } else {
                ESP_LOGD(TAG, "Gallery: streamed JPEG decoded path='%s' bytes=%u output=%ux%u",
                         gallery_log_path(state->url).c_str(), static_cast<unsigned>(reader.received),
                         static_cast<unsigned>(width), static_cast<unsigned>(height));
              }
            }
            // Unsupported headers can fall back while all consumed input is still buffered.
            if (!success && (decode_error > 0 || decode_error == -4) &&
                reader.received == download.size && reader.failure_reason[0] == '\0') {
              stream_attempted = false;
              prefetch = false;
              if (content_length > static_cast<int64_t>(download.limit)) {
                download.failed = true;
                download.failure_reason = "Image exceeds size limit";
              }
              while (read_chunk()) {}
            } else if (!success) {
              decode_failed = true;
              frame_allocation_failed = decode_error == -3;
              if (!state->cancelled.load(std::memory_order_relaxed))
                gallery_load_failed(state->url, "streamed JPEG decode",
                                     "decoder_error=" + std::to_string(decode_error) +
                                     (reader.failure_reason[0] ? ", " + std::string(reader.failure_reason) : "") +
                                     (decode_error == -2 ? ", PSRAM decoder workspace allocation failed" :
                                      decode_error == -3 ? ", PSRAM output allocation failed" : "") +
                                     ", bytes=" + std::to_string(reader.received) +
                                     ", limit=" + std::to_string(kMaxGalleryStreamedJpegBytes));
            }
          }
        }
      }
      if (!stream_attempted)
        success = result == ESP_OK && status >= 200 && status < 300 &&
                  download.size > 0 && !download.failed;
#else
      const esp_err_t result = esp_http_client_perform(client);
      const int status = esp_http_client_get_status_code(client);
      success = result == ESP_OK && status >= 200 && status < 300 &&
                download.size > 0 && !download.failed;
#endif
      if (success && download.capacity > download.size) {
        auto *trimmed = static_cast<uint8_t *>(heap_caps_realloc(
            download.data, download.size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (trimmed != nullptr) {
          download.data = trimmed;
          download.capacity = download.size;
        } else {
          ESP_LOGW(TAG, "Gallery: unable to trim media download buffer");
        }
      }
#if defined(CONFIG_IDF_TARGET_ESP32P4)
      if (success && decoded == nullptr && download.size >= 2 && download.data[0] == 0xff &&
          download.data[1] == 0xd8) {
        int source_width = 0;
        int source_height = 0;
        if (stbi_info_from_memory(download.data, static_cast<int>(download.size),
                                  &source_width, &source_height, nullptr) &&
            source_width > 0 && source_height > 0 &&
            static_cast<size_t>(source_width) >
                kMaxMediaArtworkPixels / static_cast<size_t>(source_height)) {
          int decode_error = 0;
          success = gallery_decode_large_jpeg(download.data, download.size,
                                              &decoded, &width, &height,
                                              &decode_error);
          decode_failed = !success;
          frame_allocation_failed = !success && decode_error == -3;
          if (!success)
            gallery_load_failed(state->url, "large JPEG decode",
                                 "decoder_error=" + std::to_string(decode_error) +
                                 (decode_error == -2 ? ", PSRAM decoder workspace allocation failed" :
                                  decode_error == -3 ? ", PSRAM output allocation failed" : "") +
                                 ", dimensions=" + std::to_string(source_width) + "x" + std::to_string(source_height));
        }
      }
#endif
      if (!success && download.failed)
        gallery_load_failed(state->url, "download",
                             std::string(download.failure_reason) + ", bytes=" + std::to_string(download.size) +
                             ", limit=" + std::to_string(download.limit));
      else if (!success && !decode_failed)
        gallery_load_failed(state->url, "download",
                             "HTTP status=" + std::to_string(status) + ", error=" + esp_err_to_name(result) +
                             ", bytes=" + std::to_string(download.size));
      esp_http_client_cleanup(client);
    } else {
      gallery_load_failed(state->url, "download", "Unable to initialize HTTP client");
    }
    xSemaphoreTake(state->mutex, portMAX_DELAY);
    state->success = success;
    state->frame_allocation_failed = frame_allocation_failed;
    if (success) {
      if (decoded != nullptr) {
        state->pixels = decoded;
        state->width = width;
        state->height = height;
      } else {
        state->data = download.data;
        state->size = download.size;
        download.data = nullptr;
      }
    }
    state->done = true;
    xSemaphoreGive(state->mutex);
    state->release();
  }
}

static bool gallery_start_media_download(GalleryBinding &binding,
                                         const std::string &resolved_url) {
  std::string url = resolved_url;
  if (!url.empty() && url.front() == '/') {
    std::string base = home_assistant_url;
    while (!base.empty() && base.back() == '/') base.pop_back();
    url = base + url;
  }
  if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
    return gallery_load_failed(binding.media_resolve_id, "resolve", "Media source returned an unsupported URL");
  }
  if (g_gallery_media_download_queue == nullptr) {
    g_gallery_media_download_queue = xQueueCreate(4, sizeof(GalleryMediaDownloadState *));
    if (g_gallery_media_download_queue == nullptr) {
      return gallery_load_failed(binding.media_resolve_id, "download", "Unable to allocate download queue");
    }
    if (xTaskCreate(gallery_media_download_worker, "gallery_media", 12288,
                    nullptr, 1, nullptr) != pdPASS) {
      vQueueDelete(g_gallery_media_download_queue);
      g_gallery_media_download_queue = nullptr;
      return gallery_load_failed(binding.media_resolve_id, "download", "Unable to start download worker task");
    }
  }
  auto *state = new (std::nothrow) GalleryMediaDownloadState(std::move(url));
  if (state == nullptr || state->mutex == nullptr) {
    if (state != nullptr) state->release();
    return gallery_load_failed(binding.media_resolve_id, "download", "Unable to allocate download state or mutex");
  }
  state->retain();
  if (xQueueSend(g_gallery_media_download_queue, &state, 0) != pdTRUE) {
    state->release();
    state->release();
    return gallery_load_failed(binding.media_resolve_id, "download", "Download queue is full");
  }
  binding.media_download = state;
  return true;
}

static void gallery_gif_worker(void *) {
  for (;;) {
    GalleryGifState *state = nullptr;
    if (xQueueReceive(g_gallery_gif_queue, &state, portMAX_DELAY) != pdTRUE)
      continue;
    if (state->cancelled.load(std::memory_order_relaxed)) {
      state->release();
      continue;
    }
    bool ok = true;
    std::string failure_reason;
    if (!state->initialized) {
      if (!state->sd_file.empty()) {
        FILE *file = fopen(state->sd_file.c_str(), "rb");
        if (file == nullptr) {
          const int error = errno;
          ESP_LOGW(TAG, "Gallery: unable to open GIF file %s",
                   state->sd_file.c_str());
          failure_reason = "Unable to open GIF: errno=" + std::to_string(error) + " (" + std::strerror(error) + ")";
          ok = false;
        } else {
          state->data = static_cast<uint8_t *>(heap_caps_malloc(
              state->input_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
          if (state->data == nullptr) {
            ESP_LOGW(TAG, "Gallery: unable to allocate GIF file buffer");
            failure_reason = "Unable to allocate GIF input: requested=" + std::to_string(state->input_size) + " bytes";
            ok = false;
          } else {
            size_t offset = 0;
            while (offset < state->input_size &&
                   !state->cancelled.load(std::memory_order_relaxed)) {
              const size_t count = std::min<size_t>(32768, state->input_size - offset);
              const size_t bytes = fread(state->data + offset, 1, count, file);
              offset += bytes;
              if (bytes != count) break;
              vTaskDelay(1);
            }
            if (offset != state->input_size) {
              if (!state->cancelled.load(std::memory_order_relaxed))
                ESP_LOGW(TAG, "Gallery: short read from GIF file %s",
                         state->sd_file.c_str());
              failure_reason = "Short GIF read: expected=" + std::to_string(state->input_size) +
                               ", received=" + std::to_string(offset);
              ok = false;
            }
          }
          fclose(file);
        }
        if (ok) state->decoder.set_input(state->data, state->input_size);
      }
      if (ok) ok = state->decoder.initialize(kMaxMediaArtworkPixels);
      state->initialized = ok;
    }
    bool finished = false;
    if (ok) {
      auto result = state->decoder.next();
      if (result == GalleryGifDecoder::Result::END) {
        ++state->completed_loops;
        const int repeats = state->decoder.repeat_count();
        finished = repeats < 0 ||
                   (repeats > 0 &&
                    state->completed_loops > static_cast<unsigned>(repeats));
        if (!finished) {
          ok = state->decoder.restart();
          if (ok) result = state->decoder.next();
        }
      }
      ok = ok && (finished || result == GalleryGifDecoder::Result::FRAME);
    }
    if (!ok && !state->cancelled.load(std::memory_order_relaxed))
      gallery_load_failed(state->source_path, "GIF decode",
                           failure_reason.empty() ? state->decoder.failure_reason() : failure_reason);
    xSemaphoreTake(state->mutex, portMAX_DELAY);
    state->ready = ok && !finished;
    state->failed = !ok;
    state->finished = finished;
    state->busy = false;
    xSemaphoreGive(state->mutex);
    state->release();
  }
}

static bool gallery_ensure_gif_worker() {
  if (g_gallery_gif_queue != nullptr) return true;
  g_gallery_gif_queue = xQueueCreate(4, sizeof(GalleryGifState *));
  if (g_gallery_gif_queue == nullptr) {
    ESP_LOGW(TAG, "Gallery: unable to allocate GIF work queue");
    return false;
  }
  if (xTaskCreate(gallery_gif_worker, "gallery_gif", 32768, nullptr, 1,
                  nullptr) != pdPASS) {
    vQueueDelete(g_gallery_gif_queue);
    g_gallery_gif_queue = nullptr;
    ESP_LOGW(TAG, "Gallery: unable to start GIF decoder task");
    return false;
  }
  return true;
}

static void gallery_stop_gif(lv_obj_t *image) {
  for (auto &binding : g_gallery_bindings) {
    if (binding.image != image || binding.gif == nullptr) continue;
    binding.gif->cancelled.store(true, std::memory_order_relaxed);
    binding.gif->release();
    binding.gif = nullptr;
    binding.current_file.clear();
  }
}

static bool gallery_attach_gif(lv_obj_t *image, GalleryGifState *state) {
  for (auto &binding : g_gallery_bindings) {
    if (binding.image != image) continue;
    gallery_stop_gif(image);
    binding.gif = state;
    binding.next_frame_us = 0;
    return true;
  }
  ESP_LOGW(TAG, "Gallery: GIF image has no registered tile");
  return false;
}

static bool gallery_start_gif(lv_obj_t *image, uint8_t *data, size_t size,
                              const char *source_path) {
  if (!gallery_ensure_gif_worker()) return false;
  auto *state = new (std::nothrow) GalleryGifState(data, size);
  if (state != nullptr && source_path != nullptr) state->source_path = source_path;
  if (state != nullptr && state->mutex != nullptr &&
      gallery_attach_gif(image, state))
    return true;
  if (state != nullptr) {
    state->data = nullptr;
    state->release();
  }
  ESP_LOGW(TAG, "Gallery: unable to start GIF playback");
  return false;
}

static bool gallery_start_sd_gif(lv_obj_t *image, const std::string &path,
                                 size_t size) {
  if (!gallery_ensure_gif_worker()) return false;
  auto *state = new (std::nothrow) GalleryGifState(path, size);
  if (state != nullptr && state->mutex != nullptr &&
      gallery_attach_gif(image, state))
    return true;
  if (state != nullptr) state->release();
  ESP_LOGW(TAG, "Gallery: unable to start SD GIF playback");
  return false;
}

static void gallery_process_gif(GalleryBinding &binding, int64_t now) {
  GalleryGifState *state = binding.gif;
  if (state == nullptr) return;
  xSemaphoreTake(state->mutex, portMAX_DELAY);
  if (state->failed) {
    xSemaphoreGive(state->mutex);
    lv_image_set_src(binding.image, nullptr);
    lv_obj_add_flag(binding.image, LV_OBJ_FLAG_HIDDEN);
    release_media_artwork(binding.image);
    gallery_stop_gif(binding.image);
    binding.has_image = false;
    gallery_set_status(binding, "Invalid GIF");
    return;
  }
  if (state->ready && now >= binding.next_frame_us) {
    const uint32_t width = static_cast<uint32_t>(state->decoder.width());
    const uint32_t height = static_cast<uint32_t>(state->decoder.height());
    const size_t pixels = static_cast<size_t>(width) * height;
    auto artwork = media_artwork_cache.find(binding.image);
    if (artwork == media_artwork_cache.end()) {
      MediaArtwork frame;
      frame.pixels = static_cast<uint8_t *>(heap_caps_malloc(
          pixels * 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
      if (frame.pixels == nullptr) {
        state->failed = true;
        xSemaphoreGive(state->mutex);
        ESP_LOGW(TAG, "Gallery: unable to allocate GIF display frame");
        gallery_load_failed(state->source_path, "GIF display",
                             "Unable to allocate GIF display frame: requested=" + std::to_string(pixels * 4) + " bytes");
        return;
      }
      frame.descriptor.header.cf = LV_COLOR_FORMAT_ARGB8888;
      frame.descriptor.header.w = width;
      frame.descriptor.header.h = height;
      frame.descriptor.data_size = pixels * 4;
      frame.descriptor.data = frame.pixels;
      artwork = media_artwork_cache.emplace(binding.image, frame).first;
    }
    const uint8_t *source = state->decoder.pixels();
    uint8_t *dest = artwork->second.pixels;
    for (size_t i = 0; i < pixels; ++i) {
      dest[i * 4] = source[i * 4 + 2];
      dest[i * 4 + 1] = source[i * 4 + 1];
      dest[i * 4 + 2] = source[i * 4];
      dest[i * 4 + 3] = source[i * 4 + 3];
    }
    lv_image_cache_drop(&artwork->second.descriptor);
    lv_image_set_src(binding.image, &artwork->second.descriptor);
    const uint32_t target_width = lv_obj_get_width(binding.image);
    const uint32_t target_height = lv_obj_get_height(binding.image);
    if (target_width > 0 && target_height > 0)
      lv_image_set_scale(binding.image,
                         std::min(target_width * 256U / width,
                                  target_height * 256U / height));
    lv_obj_clear_flag(binding.image, LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(binding.image);
    binding.next_frame_us = now +
        static_cast<int64_t>(state->decoder.delay_ms()) * 1000;
    state->ready = false;
  }
  if (!state->busy && !state->ready && !state->finished &&
      now >= state->next_queue_retry_us) {
    state->busy = true;
    state->retain();
    if (xQueueSend(g_gallery_gif_queue, &state, 0) != pdTRUE) {
      state->busy = false;
      state->release();
      state->next_queue_retry_us = now + 1000000;
      ESP_LOGW(TAG, "Gallery: GIF decoder queue is full");
    }
  }
  xSemaphoreGive(state->mutex);
}

static bool gallery_extension_supported(const std::string &name) {
  const size_t dot = name.find_last_of('.');
  if (dot == std::string::npos) return false;
  std::string ext = name.substr(dot + 1);
  std::transform(ext.begin(), ext.end(), ext.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return ext == "jpg" || ext == "jpeg" || ext == "png" || ext == "gif";
}

// Keeps gallery folder lookups inside /sdcard: strips leading slashes and
// rejects any ".." path segment.
static std::string sanitize_gallery_path(const std::string &raw) {
  std::string path = raw;
  while (!path.empty() && (path.front() == '/' || path.front() == '\\'))
    path.erase(path.begin());
  while (!path.empty() && (path.back() == '/' || path.back() == '\\'))
    path.pop_back();
  if (path.find("..") != std::string::npos) return {};
  return path;
}

static void gallery_set_status(GalleryBinding &binding, const char *text) {
  if (binding.status != nullptr) {
    lv_label_set_text(binding.status, text);
    lv_obj_clear_flag(binding.status, LV_OBJ_FLAG_HIDDEN);
  }
  if (binding.placeholder_icon != nullptr && !binding.has_image)
    lv_obj_clear_flag(binding.placeholder_icon, LV_OBJ_FLAG_HIDDEN);
}

static void gallery_mark_loaded(GalleryBinding &binding) {
  binding.has_image = true;
  if (binding.status != nullptr)
    lv_obj_add_flag(binding.status, LV_OBJ_FLAG_HIDDEN);
  if (binding.placeholder_icon != nullptr)
    lv_obj_add_flag(binding.placeholder_icon, LV_OBJ_FLAG_HIDDEN);
}

// Lists supported image files in /sdcard/<path>, sorted by name and bounded
// to kMaxGalleryFiles entries so one huge folder cannot stall the loop task.
static std::vector<std::string> gallery_list_files(const std::string &sd_path) {
  std::vector<std::string> files;
  const std::string dir_path =
      sd_path.empty() ? std::string("/sdcard") : "/sdcard/" + sd_path;
  DIR *dir = opendir(dir_path.c_str());
  if (dir == nullptr) return files;
  struct dirent *entry;
  while ((entry = readdir(dir)) != nullptr &&
         files.size() < kMaxGalleryFiles) {
    if (entry->d_type == DT_DIR) continue;
    const std::string name = entry->d_name;
    if (name.empty() || name.front() == '.') continue;
    if (gallery_extension_supported(name)) files.push_back(name);
  }
  closedir(dir);
  std::sort(files.begin(), files.end());
  return files;
}

static bool gallery_show_sd_file(GalleryBinding &binding,
                                 const std::string &file_path) {
  FILE *file = fopen(file_path.c_str(), "rb");
  if (file == nullptr) {
    const int error = errno;
    return gallery_load_failed(file_path, "open", "errno=" + std::to_string(error) + " (" + std::strerror(error) + ")");
  }
  if (fseek(file, 0, SEEK_END) != 0) {
    const int error = errno;
    fclose(file);
    return gallery_load_failed(file_path, "seek", "errno=" + std::to_string(error) + " (" + std::strerror(error) + ")");
  }
  const long file_size = ftell(file);
  const int size_error = errno;
  rewind(file);
  if (file_size <= 0 ||
      static_cast<size_t>(file_size) > kMaxGalleryImageBytes) {
    fclose(file);
    return gallery_load_failed(file_path, "file size",
                                "size=" + std::to_string(file_size) + ", limit=" + std::to_string(kMaxGalleryImageBytes) +
                                (file_size < 0 ? ", errno=" + std::to_string(size_error) : ""));
  }
  uint8_t signature[6] = {};
  const size_t signature_size = fread(signature, 1, sizeof(signature), file);
  rewind(file);
  if (is_gif(signature, signature_size)) {
    fclose(file);
    lv_image_set_src(binding.image, nullptr);
    lv_obj_add_flag(binding.image, LV_OBJ_FLAG_HIDDEN);
    release_media_artwork(binding.image);
    if (!gallery_start_sd_gif(binding.image, file_path, static_cast<size_t>(file_size)))
      return gallery_load_failed(file_path, "GIF playback", "Unable to start SD GIF playback");
    return true;
  }
  uint8_t *buffer = static_cast<uint8_t *>(heap_caps_malloc(
      static_cast<size_t>(file_size), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (buffer == nullptr) {
    fclose(file);
    return gallery_load_failed(file_path, "allocation",
                                "Unable to allocate image input: requested=" + std::to_string(file_size) + " bytes");
  }
  const size_t read_size =
      fread(buffer, 1, static_cast<size_t>(file_size), file);
  const int read_error = ferror(file) ? errno : 0;
  fclose(file);
  bool shown = false;
  if (read_size == static_cast<size_t>(file_size)) {
    gallery_stop_gif(binding.image);
    shown = display_image_from_memory(binding.image, buffer, read_size, file_path.c_str());
  } else {
    gallery_load_failed(file_path, "read",
                         "Short read: expected=" + std::to_string(file_size) + ", received=" +
                         std::to_string(read_size) + ", errno=" + std::to_string(read_error));
  }
  heap_caps_free(buffer);
  return shown;
}

static void gallery_media_error(GalleryBinding &binding, const char *message) {
  gallery_load_failed(binding.media_request_resolve ? binding.media_resolve_id : binding.media_folder,
                       "media source", message);
  binding.media_scanning = false;
  binding.media_directories.clear();
  binding.media_files.clear();
  binding.media_seen_files.clear();
  binding.media_seen_directories.clear();
  binding.media_rescan_next = false;
  binding.next_due_us = esp_timer_get_time() + 10000000;
  gallery_set_status(binding, message);
}

static void gallery_process_media(GalleryBinding &binding) {
  if (binding.source != 2) return;
  if (binding.media_download != nullptr) {
    auto *state = binding.media_download;
    xSemaphoreTake(state->mutex, portMAX_DELAY);
    if (!state->done) {
      xSemaphoreGive(state->mutex);
      return;
    }
    if (state->frame_allocation_failed &&
        media_artwork_cache.find(binding.image) != media_artwork_cache.end()) {
      lv_image_set_src(binding.image, nullptr);
      lv_obj_add_flag(binding.image, LV_OBJ_FLAG_HIDDEN);
      release_media_artwork(binding.image);
      binding.has_image = false;
      binding.media_download = nullptr;
      const bool restarted = gallery_start_media_download(binding, state->url);
      xSemaphoreGive(state->mutex);
      state->release();
      if (!restarted) gallery_media_error(binding, "Media download failed");
      return;
    }
    bool shown = false;
    if (state->success) {
      if (state->pixels != nullptr) {
        gallery_stop_gif(binding.image);
        lv_image_set_src(binding.image, nullptr);
        release_media_artwork(binding.image);
        MediaArtwork artwork;
        artwork.pixels = state->pixels;
        artwork.descriptor.header.cf = LV_COLOR_FORMAT_RGB565;
        artwork.descriptor.header.w = state->width;
        artwork.descriptor.header.h = state->height;
        artwork.descriptor.data_size = state->width * state->height * 2U;
        artwork.descriptor.data = artwork.pixels;
        state->pixels = nullptr;
        auto entry = media_artwork_cache.emplace(binding.image, artwork).first;
        lv_image_set_src(binding.image, &entry->second.descriptor);
        const uint32_t target_width = lv_obj_get_width(binding.image);
        const uint32_t target_height = lv_obj_get_height(binding.image);
        if (target_width > 0 && target_height > 0)
          lv_image_set_scale(binding.image,
                             std::min(target_width * 256U / state->width,
                                      target_height * 256U / state->height));
        lv_obj_clear_flag(binding.image, LV_OBJ_FLAG_HIDDEN);
        shown = true;
      } else if (is_gif(state->data, state->size)) {
        lv_image_set_src(binding.image, nullptr);
        lv_obj_add_flag(binding.image, LV_OBJ_FLAG_HIDDEN);
        release_media_artwork(binding.image);
        if (gallery_start_gif(binding.image, state->data, state->size, state->url.c_str())) {
          state->data = nullptr;
          shown = true;
        } else {
          gallery_load_failed(state->url, "GIF playback", "Unable to start GIF playback");
        }
      } else {
        gallery_stop_gif(binding.image);
        shown = display_image_from_memory(binding.image, state->data, state->size, state->url.c_str());
      }
    }
    xSemaphoreGive(state->mutex);
    binding.media_download = nullptr;
    state->release();
    if (shown) {
      binding.media_current_id = binding.media_resolve_id;
      ESP_LOGD(TAG, "Gallery: media image displayed path='%s'",
               gallery_log_path(binding.media_current_id).c_str());
      gallery_mark_loaded(binding);
      binding.next_due_us = esp_timer_get_time() + binding.interval_us;
    } else {
      binding.media_current_id.clear();
      gallery_load_failed(binding.media_resolve_id, "display", "Media image unavailable; see preceding failure reason");
      gallery_set_status(binding, "Media image unavailable");
      binding.next_due_us = esp_timer_get_time() + binding.interval_us;
    }
    return;
  }
  if (binding.media_request != 0) {
    GalleryMediaString response;
    const GalleryMediaResult result = gallery_media_poll(binding.media_request, response);
    if (result == GalleryMediaResult::PENDING) return;
    binding.media_request = 0;
    if (result != GalleryMediaResult::SUCCESS) {
      gallery_media_error(binding, "Media request failed");
      return;
    }
    JsonDocument document(ha_psram_json_allocator());
    if (deserializeJson(document, response)) {
      gallery_media_error(binding, "Invalid media response");
      return;
    }
    if (binding.media_request_resolve) {
      const char *url = document["url"] | "";
      if (!gallery_start_media_download(binding, url))
        gallery_media_error(binding, "Media download failed");
      return;
    }
    JsonArrayConst children = document["children"].as<JsonArrayConst>();
    if (children.isNull()) {
      gallery_media_error(binding, "Invalid media folder");
      return;
    }
    for (JsonObjectConst child : children) {
      const std::string id = child["media_content_id"] | "";
      if (id.empty() || id.size() > 1024 || id.rfind("media-source://", 0) != 0) {
        gallery_media_error(binding, "Invalid media item");
        return;
      }
      if (child["can_expand"] | false) {
        if (binding.media_seen_directories.insert(id).second) {
          if (binding.media_seen_directories.size() > kMaxGalleryDirectories) {
            gallery_media_error(binding, "Too many media folders");
            return;
          }
          binding.media_directories.push_back(id);
        }
      }
      const std::string type = child["media_content_type"] | "";
      const std::string title = child["title"] | "";
      const bool supported_type = type == "image/jpeg" || type == "image/png" ||
                                  type == "image/gif";
      if ((child["can_play"] | false) &&
          (supported_type || gallery_extension_supported(title) ||
           gallery_extension_supported(id))) {
        const auto inserted = binding.media_seen_files.emplace(id.c_str());
        if (!inserted.second) continue;
        if (binding.media_seen_files.size() > kMaxGalleryMediaFiles) {
          gallery_media_error(binding, "Too many media images");
          return;
        }
        binding.media_files.push_back(&*inserted.first);
      }
    }
  }
  if (!binding.media_scanning) return;
  if (!binding.media_directories.empty()) {
    const uint32_t token = gallery_media_request(binding.media_directories.back(), false);
    if (token == 0) {
      gallery_media_error(binding, "Media queue unavailable");
      return;
    }
    binding.media_directories.pop_back();
    binding.media_request = token;
    binding.media_request_resolve = false;
    return;
  }
  binding.media_scanning = false;
  std::sort(binding.media_files.begin(), binding.media_files.end(),
            [](const GalleryMediaString *a, const GalleryMediaString *b) {
              return *a < *b;
            });
  binding.next_file_index = 0;
  if (binding.media_files.empty()) {
    gallery_media_error(binding, "No media images");
  } else {
    binding.next_due_us = 0;
  }
}

static void gallery_advance(GalleryBinding &binding) {
  if (binding.source == 2) {
    if (binding.media_folder.empty()) {
      gallery_set_status(binding, "No media folder");
      return;
    }
    if (binding.media_scanning || binding.media_request != 0 ||
        binding.media_download != nullptr) return;
    if (binding.media_files.empty() || binding.media_rescan_next) {
      binding.media_files.clear();
      binding.media_seen_files.clear();
      binding.media_seen_directories.clear();
      binding.media_directories.clear();
      binding.media_directories.push_back(binding.media_folder);
      binding.media_seen_directories.insert(binding.media_folder);
      binding.media_rescan_next = false;
      binding.media_scanning = true;
      gallery_process_media(binding);
      return;
    }
    const GalleryMediaString &selected =
        *binding.media_files[binding.next_file_index++];
    binding.media_resolve_id.assign(selected.data(), selected.size());
    if (binding.next_file_index >= binding.media_files.size()) {
      binding.next_file_index = 0;
      binding.media_rescan_next = true;
    }
    if (binding.media_files.size() == 1 && binding.gif != nullptr &&
        binding.media_current_id == binding.media_resolve_id) return;
    binding.media_request = gallery_media_request(binding.media_resolve_id, true);
    binding.media_request_resolve = true;
    if (binding.media_request == 0)
      gallery_media_error(binding, "Media queue unavailable");
    return;
  }
  if (binding.source == 1) {
    if (binding.entity_id.empty()) {
      gallery_set_status(binding, "No entity");
      return;
    }
    std::string url;
    const auto picture_url = g_camera_picture_urls.find(binding.entity_id);
    if (picture_url != g_camera_picture_urls.end() &&
        !picture_url->second.empty()) {
      url = picture_url->second;
    } else {
      url = "/api/image_proxy/" + binding.entity_id;
    }
    if (update_media_artwork(binding.image, url, true)) {
      gallery_mark_loaded(binding);
    } else {
      binding.has_image = false;
      gallery_set_status(binding, "Unavailable");
    }
    return;
  }

  const std::vector<std::string> files = gallery_list_files(binding.sd_path);
  if (files.empty()) {
    gallery_set_status(binding, "No images");
    return;
  }
  const std::string dir_path = binding.sd_path.empty()
                                   ? std::string("/sdcard")
                                   : "/sdcard/" + binding.sd_path;
  if (files.size() == 1 && binding.gif != nullptr &&
      binding.current_file == dir_path + "/" + files.front())
    return;
  // Try each file once per tick at most, skipping unreadable entries.
  for (size_t attempt = 0; attempt < files.size(); ++attempt) {
    const std::string &name = files[binding.next_file_index % files.size()];
    binding.next_file_index =
        (binding.next_file_index + 1) % files.size();
    if (gallery_show_sd_file(binding, dir_path + "/" + name)) {
      binding.current_file = dir_path + "/" + name;
      gallery_mark_loaded(binding);
      return;
    }
  }
  if (!binding.has_image) gallery_set_status(binding, "No images");
}

void register_gallery_widget(const std::string &entity_id, int source,
                             const std::string &sd_path,
                             const std::string &media_folder, int interval_sec,
                             lv_obj_t *image, lv_obj_t *status,
                             lv_obj_t *placeholder_icon) {
  if (image == nullptr) return;
  GalleryBinding binding;
  binding.image = image;
  binding.status = status;
  binding.placeholder_icon = placeholder_icon;
  binding.source = source == 1 || source == 2 ? source : 0;
  binding.sd_path = sanitize_gallery_path(sd_path);
  if (binding.source == 0 && binding.sd_path.empty()) binding.sd_path = "gallery";
  binding.entity_id = entity_id;
  binding.media_folder = media_folder;
  const int clamped_interval =
      std::max(1, std::min(interval_sec > 0 ? interval_sec : 10, 86400));
  binding.interval_us = static_cast<int64_t>(clamped_interval) * 1000000LL;
  binding.next_due_us = 0;  // load the first image as soon as possible
  ESP_LOGD(TAG, "Registered gallery widget: source=%d path='%s' entity='%s'",
           binding.source, binding.sd_path.c_str(), entity_id.c_str());
  g_gallery_bindings.push_back(std::move(binding));
  lv_obj_add_event_cb(image, [](lv_event_t *event) {
    if (lv_event_get_code(event) != LV_EVENT_DELETE) return;
    lv_obj_t *object =
        static_cast<lv_obj_t *>(lv_event_get_current_target(event));
    gallery_stop_gif(object);
    release_media_artwork(object);
    for (auto &entry : g_gallery_bindings) {
      if (entry.image != object) continue;
      gallery_media_cancel(entry.media_request);
      if (entry.media_download != nullptr) {
        entry.media_download->cancelled.store(true, std::memory_order_relaxed);
        entry.media_download->release();
        entry.media_download = nullptr;
      }
    }
    g_gallery_bindings.erase(
        std::remove_if(g_gallery_bindings.begin(), g_gallery_bindings.end(),
                       [object](const GalleryBinding &entry) {
                         return entry.image == object;
                       }),
        g_gallery_bindings.end());
  }, LV_EVENT_DELETE, nullptr);
  if (status != nullptr) {
    lv_obj_add_event_cb(status, [](lv_event_t *event) {
      if (lv_event_get_code(event) != LV_EVENT_DELETE) return;
      lv_obj_t *object =
          static_cast<lv_obj_t *>(lv_event_get_current_target(event));
      for (auto &entry : g_gallery_bindings)
        if (entry.status == object) entry.status = nullptr;
    }, LV_EVENT_DELETE, nullptr);
  }
  if (placeholder_icon != nullptr) {
    lv_obj_add_event_cb(placeholder_icon, [](lv_event_t *event) {
      if (lv_event_get_code(event) != LV_EVENT_DELETE) return;
      lv_obj_t *object =
          static_cast<lv_obj_t *>(lv_event_get_current_target(event));
      for (auto &entry : g_gallery_bindings)
        if (entry.placeholder_icon == object) entry.placeholder_icon = nullptr;
    }, LV_EVENT_DELETE, nullptr);
  }
}

void process_one_gallery_slide() {
  const int64_t now = esp_timer_get_time();
  for (auto &binding : g_gallery_bindings) {
    gallery_process_gif(binding, now);
    gallery_process_media(binding);
  }
  if (now < g_next_gallery_us) return;
  for (auto &binding : g_gallery_bindings) {
    if (folder_frame_phase == FolderFramePhase::WAITING_FOR_DATA &&
        binding.source != 2 && !binding.has_image && binding.next_due_us > now + 10000000)
      binding.next_due_us = now + 10000000;
    if (now < binding.next_due_us) continue;
    binding.next_due_us = now + binding.interval_us;
    // One decode per loop pass, with a short global gap so several gallery
    // tiles never stack SD reads and decodes into a single iteration.
    g_next_gallery_us = now + 500000;
    gallery_advance(binding);
    return;
  }
}

void register_ha_switch_widget(const std::string &entity_id, lv_obj_t *switch_obj,
                               lv_obj_t *state_label) {
  if (entity_id.empty() || switch_obj == nullptr) {
    ESP_LOGW(TAG, "Ignoring invalid switch widget for entity '%s'", entity_id.c_str());
    return;
  }
  SensorWidgetBinding binding;
  binding.switch_obj = switch_obj;
  binding.state_label = state_label;
  MutexGuard lock(widget_registry_mutex());
  g_sensor_widget_bindings[entity_id].push_back(binding);
  lv_obj_add_event_cb(switch_obj, [](lv_event_t *event) {
    if (lv_event_get_code(event) == LV_EVENT_DELETE)
      unregister_ha_widget_object(
          static_cast<lv_obj_t *>(lv_event_get_current_target(event)));
  }, LV_EVENT_DELETE, nullptr);
  if (state_label) {
    lv_obj_add_event_cb(state_label, [](lv_event_t *event) {
      if (lv_event_get_code(event) == LV_EVENT_DELETE)
        unregister_ha_widget_object(
            static_cast<lv_obj_t *>(lv_event_get_current_target(event)));
    }, LV_EVENT_DELETE, nullptr);
  }
  ESP_LOGD(TAG, "Registered switch widget for %s", entity_id.c_str());
}

void register_ha_weather_widget(const std::string &entity_id, lv_obj_t *icon_label,
                                 lv_obj_t *temperature_label, lv_obj_t *condition_label,
                                 lv_obj_t **forecast_labels, uint8_t forecast_count,
                                 lv_obj_t **high_labels, lv_obj_t **low_labels,
                                 lv_obj_t **precipitation_labels,
                                 lv_obj_t **probability_labels,
                                 lv_obj_t **precipitation_bars) {
  if (entity_id.empty()) return;
  SensorWidgetBinding binding;
  binding.weather_icon = icon_label;
  binding.weather_temperature = temperature_label;
  binding.weather_condition = condition_label;
  binding.weather_forecast_count = std::min<uint8_t>(forecast_count, 8);
  for (uint8_t i = 0; i < binding.weather_forecast_count; ++i)
    binding.weather_forecast[i] = forecast_labels[i];
  for (uint8_t i = 0; i < binding.weather_forecast_count; ++i) {
    binding.weather_high_labels[i] = high_labels ? high_labels[i] : nullptr;
    binding.weather_low_labels[i] = low_labels ? low_labels[i] : nullptr;
    binding.weather_precipitation_labels[i] =
        precipitation_labels ? precipitation_labels[i] : nullptr;
    binding.weather_probability_labels[i] =
        probability_labels ? probability_labels[i] : nullptr;
    binding.weather_precipitation_bars[i] =
        precipitation_bars ? precipitation_bars[i] : nullptr;
  }
  MutexGuard lock(widget_registry_mutex());
  g_sensor_widget_bindings[entity_id].push_back(binding);
  if (entity_id != "sensor.owm_onecall_daily")
    g_sensor_widget_bindings["sensor.owm_onecall_daily"].push_back(binding);
  if (entity_id != "sensor.owm_onecall_hourly")
    g_sensor_widget_bindings["sensor.owm_onecall_hourly"].push_back(binding);
  const auto watch = [](lv_obj_t *object) {
    if (!object) return;
    lv_obj_add_event_cb(object, [](lv_event_t *event) {
      if (lv_event_get_code(event) == LV_EVENT_DELETE)
        unregister_ha_widget_object(
            static_cast<lv_obj_t *>(lv_event_get_current_target(event)));
    }, LV_EVENT_DELETE, nullptr);
  };
  watch(icon_label);
  watch(temperature_label);
  watch(condition_label);
  for (uint8_t i = 0; i < binding.weather_forecast_count; ++i)
    watch(binding.weather_forecast[i]);
  for (uint8_t i = 0; i < binding.weather_forecast_count; ++i) {
    watch(binding.weather_high_labels[i]);
    watch(binding.weather_low_labels[i]);
    watch(binding.weather_precipitation_labels[i]);
    watch(binding.weather_probability_labels[i]);
    watch(binding.weather_precipitation_bars[i]);
  }
  ESP_LOGD(TAG, "Registered weather widget for %s", entity_id.c_str());
}

void register_ha_light_popup(const std::string &entity_id, lv_obj_t *popup,
                             lv_obj_t *brightness, lv_obj_t *color_temp,
                             lv_obj_t *red, lv_obj_t *green, lv_obj_t *blue) {
  if (entity_id.empty() || popup == nullptr) {
    ESP_LOGW(TAG, "Ignoring invalid light popup for entity '%s'", entity_id.c_str());
    return;
  }
  SensorWidgetBinding binding;
  binding.light_popup = popup;
  binding.light_brightness = brightness;
  binding.light_color_temp = color_temp;
  binding.light_red = red;
  binding.light_green = green;
  binding.light_blue = blue;
  MutexGuard lock(widget_registry_mutex());
  g_sensor_widget_bindings[entity_id].push_back(binding);
  const auto watch = [](lv_obj_t *object) {
    if (!object) return;
    lv_obj_add_event_cb(object, [](lv_event_t *event) {
      if (lv_event_get_code(event) == LV_EVENT_DELETE)
        unregister_ha_widget_object(
            static_cast<lv_obj_t *>(lv_event_get_current_target(event)));
    }, LV_EVENT_DELETE, nullptr);
  };
  watch(popup);
  watch(brightness);
  watch(color_temp);
  watch(red);
  watch(green);
  watch(blue);
  ESP_LOGD(TAG, "Registered light popup for %s", entity_id.c_str());
}

void register_ha_wled_widget(const std::string &entity_id,
                             lv_obj_t *brightness, lv_obj_t *preset_dropdown) {
  if (entity_id.empty() || brightness == nullptr) {
    ESP_LOGW(TAG, "Ignoring invalid WLED widget for entity '%s'", entity_id.c_str());
    return;
  }
  SensorWidgetBinding binding;
  binding.wled_brightness = brightness;
  binding.wled_preset = preset_dropdown;
  MutexGuard lock(widget_registry_mutex());
  g_sensor_widget_bindings[entity_id].push_back(binding);
  const auto watch = [](lv_obj_t *object) {
    if (!object) return;
    lv_obj_add_event_cb(object, [](lv_event_t *event) {
      if (lv_event_get_code(event) == LV_EVENT_DELETE)
        unregister_ha_widget_object(
            static_cast<lv_obj_t *>(lv_event_get_current_target(event)));
    }, LV_EVENT_DELETE, nullptr);
  };
  watch(brightness);
}

void register_ha_wled_preset_widget(const std::string &entity_id,
                                    lv_obj_t *preset_dropdown) {
  if (entity_id.empty() || preset_dropdown == nullptr) return;
  SensorWidgetBinding binding;
  binding.wled_preset = preset_dropdown;
  MutexGuard lock(widget_registry_mutex());
  g_sensor_widget_bindings[entity_id].push_back(binding);
  lv_obj_add_event_cb(preset_dropdown, [](lv_event_t *event) {
    if (lv_event_get_code(event) == LV_EVENT_DELETE)
      unregister_ha_widget_object(static_cast<lv_obj_t *>(
          lv_event_get_current_target(event)));
  }, LV_EVENT_DELETE, nullptr);
}

void unregister_ha_light_popup(lv_obj_t *popup) {
  if (popup == nullptr) return;
  MutexGuard lock(widget_registry_mutex());
  for (auto it = g_sensor_widget_bindings.begin(); it != g_sensor_widget_bindings.end();) {
    auto &bindings = it->second;
    bindings.erase(std::remove_if(bindings.begin(), bindings.end(),
                                  [popup](const SensorWidgetBinding &binding) {
                                    return binding.light_popup == popup;
                                  }),
                   bindings.end());
    if (bindings.empty()) it = g_sensor_widget_bindings.erase(it);
    else ++it;
  }
}

void unregister_ha_widget_object(lv_obj_t *object) {
  if (object == nullptr) return;
  MutexGuard lock(widget_registry_mutex());
  for (auto it = g_sensor_widget_bindings.begin(); it != g_sensor_widget_bindings.end();) {
    auto &bindings = it->second;
    bindings.erase(std::remove_if(bindings.begin(), bindings.end(),
                                  [object](const SensorWidgetBinding &binding) {
      return binding.value_label == object || binding.gauge_arc == object ||
      binding.unit_label == object ||
       binding.entity_icon == object ||
             binding.switch_obj == object || binding.state_label == object ||
             binding.weather_icon == object ||
             binding.weather_temperature == object ||
             binding.weather_condition == object ||
             binding.climate_current_temperature == object ||
             binding.climate_setpoint == object ||
             binding.climate_mode == object ||
             binding.climate_icon == object ||
             binding.media_title == object ||
             binding.media_subtitle == object ||
             binding.media_state == object ||
             binding.media_play_pause == object ||
             binding.media_icon == object ||
             binding.media_artwork == object ||
             binding.camera_image == object ||
             binding.camera_status == object ||
             binding.media_volume_slider == object ||
             binding.media_volume_label == object ||
             binding.media_mute_button == object ||
             binding.media_position_slider == object ||
             binding.media_position_label == object ||
             binding.media_duration_label == object ||
             binding.light_popup == object ||
             binding.light_brightness == object ||
             binding.light_color_temp == object ||
             binding.light_red == object ||
             binding.light_green == object ||
             binding.light_blue == object ||
             binding.wled_brightness == object ||
             binding.wled_preset == object ||
             std::any_of(std::begin(binding.weather_forecast),
                         std::end(binding.weather_forecast),
                         [object](lv_obj_t *forecast) { return forecast == object; }) ||
             std::any_of(std::begin(binding.weather_high_labels),
                         std::end(binding.weather_high_labels),
                         [object](lv_obj_t *label) { return label == object; }) ||
             std::any_of(std::begin(binding.weather_low_labels),
                         std::end(binding.weather_low_labels),
                         [object](lv_obj_t *label) { return label == object; }) ||
             std::any_of(std::begin(binding.weather_precipitation_labels),
                         std::end(binding.weather_precipitation_labels),
                         [object](lv_obj_t *label) { return label == object; }) ||
             std::any_of(std::begin(binding.weather_probability_labels),
                         std::end(binding.weather_probability_labels),
                         [object](lv_obj_t *label) { return label == object; }) ||
             std::any_of(std::begin(binding.weather_precipitation_bars),
                         std::end(binding.weather_precipitation_bars),
                         [object](lv_obj_t *bar) { return bar == object; });
    }), bindings.end());
    if (bindings.empty()) it = g_sensor_widget_bindings.erase(it);
    else ++it;
  }
}

static void apply_entity_icon(const std::string &entity_id, const std::string &icon) {
  if (entity_id.empty() || icon.empty()) return;
  const std::string icon_name = normalizeMdiIconName(icon);
  const std::string icon_char = getMdiChar(icon_name);
  if (icon_char.empty()) return;
  std::vector<SensorWidgetBinding> bindings;
  {
    MutexGuard lock(widget_registry_mutex());
    const auto it = g_sensor_widget_bindings.find(entity_id);
    if (it == g_sensor_widget_bindings.end()) return;
    bindings = it->second;
  }
  for (const auto &binding : bindings) {
    if (binding.entity_icon != nullptr)
      lv_label_set_text(binding.entity_icon, icon_char.c_str());
  }
}

void clear_ha_entity_widgets() {
  MutexGuard lock(widget_registry_mutex());
  ESP_LOGD(TAG, "Clearing %u Home Assistant entity bindings",
           static_cast<unsigned>(g_sensor_widget_bindings.size()));
  g_sensor_widget_bindings.clear();
}

void TilesLvglRenderer::apply_ha_entity_state(
    const std::string &entity_id, const std::string &state,
    const std::string &unit, const std::string &icon) {
  apply_entity_icon(entity_id, icon);
  if (entity_id.empty()) {
    ESP_LOGW(TAG, "Ignoring entity state update with empty entity ID");
    return;
  }
  ESP_LOGI(TAG, "Applying Home Assistant state update for %s", entity_id.c_str());
  std::vector<SensorWidgetBinding> bindings;
  {
    MutexGuard lock(widget_registry_mutex());
    const auto it = g_sensor_widget_bindings.find(entity_id);
    if (it == g_sensor_widget_bindings.end()) {
      ESP_LOGD(TAG, "No widget binding found for %s", entity_id.c_str());
      return;
    }
    bindings = it->second;  // copy out; LVGL calls below happen unlocked
  }
  
  
  char *num_end = nullptr;
  const double numeric_value = strtod(state.c_str(), &num_end);
  const bool is_numeric = num_end != state.c_str() && *num_end == '\0';
  ESP_LOGD(TAG, "Apply %s state update for %s: %s (%u bindings)", is_numeric ? "numeric" : "textual",
           entity_id.c_str(), state.c_str(), static_cast<unsigned>(bindings.size()));
  
  for (const auto &binding : bindings) {
    if (binding.unit_label != nullptr) {
      const std::string &display_unit = binding.configured_unit.empty()
                                             ? unit
                                             : binding.configured_unit;
      lv_label_set_text(binding.unit_label, display_unit.c_str());
    }
    if (binding.switch_obj != nullptr) {
      std::string normalized = state;
      std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      if (normalized == "on" || normalized == "off") {
        const bool is_on = normalized == "on";
        if (is_on) lv_obj_add_state(binding.switch_obj, LV_STATE_CHECKED);
        else lv_obj_clear_state(binding.switch_obj, LV_STATE_CHECKED);
        lv_obj_t *caption = lv_obj_get_child(binding.switch_obj, 0);
        if (caption) lv_label_set_text(caption, is_on ? "ON" : "OFF");
        if (binding.state_label) lv_label_set_text(binding.state_label, is_on ? "ON" : "OFF");
      }
      continue;
    }
    if (binding.value_label != nullptr) {
      char buf[40];
      if (is_numeric && binding.decimals >= 0) {
        snprintf(buf, sizeof(buf), "%.*f", binding.decimals, numeric_value);
      } else {
        snprintf(buf, sizeof(buf), "%s", state.c_str());
      }
      lv_label_set_text(binding.value_label, buf);
    }
    if (binding.gauge_arc != nullptr && is_numeric) {
      const float clamped = std::max(binding.gauge_min, std::min(binding.gauge_max, static_cast<float>(numeric_value)));
      lv_arc_set_value(binding.gauge_arc, static_cast<int>(clamped));
    }
  }
}

void TilesLvglRenderer::apply_ha_entity_state(const JsonDocument &state) {
  const char *entity_id = state["entity_id"] | "";
  if (entity_id[0] == '\0') {
    ESP_LOGW(TAG, "Ignoring Home Assistant state without an entity ID");
    return;
  }
  ESP_LOGD(TAG, "Applying Home Assistant state for %s", entity_id);
  const std::string id(entity_id);
  if (folder_frame_phase == FolderFramePhase::WAITING_FOR_DATA)
    initial_pending_entities.erase(id);
  const std::string value = state["state"] | "";
  g_known_ha_entities.insert(id);
  const JsonObjectConst attributes = state["attributes"].as<JsonObjectConst>();
  if (id.size() > 8 && id.compare(id.size() - 8, 8, "_battery") == 0) {
    apply_ha_climate_battery_state(id, value);
    return;
  }
  const std::string unit = attributes["native_temperature_unit"] |
                           (attributes["unit_of_measurement"] | "");
  const std::string icon = attributes["icon"] | "";
  apply_entity_icon(id, icon);

  if (id.rfind("camera.", 0) == 0 || id.rfind("image.", 0) == 0) {
    const std::string entity_picture = attributes["entity_picture"] | "";
    if (!entity_picture.empty()) {
      g_camera_picture_urls[id] = entity_picture;
    }
  }

  if (id.rfind("weather.", 0) == 0) {
    char temperature[16] = {};
    JsonVariantConst temperature_value = attributes["native_temperature"];
    if (temperature_value.isNull()) temperature_value = attributes["temperature"];
    if (temperature_value.is<const char *>()) {
      snprintf(temperature, sizeof(temperature), "%s",
               temperature_value.as<const char *>());
    } else if (!temperature_value.isNull()) {
      snprintf(temperature, sizeof(temperature), "%.2f",
               temperature_value.as<float>());
    }

    const char *condition = attributes["condition"] | "";
    const JsonObjectConst current = attributes["current"].as<JsonObjectConst>();
    if (condition[0] == '\0' && !current.isNull()) {
      condition = current["weather"][0]["description"] | "";
    }
    if (condition[0] == '\0') condition = value.c_str();

    apply_ha_weather_state(id, value, temperature, condition, unit);
    return;
  }

  if (id == "sensor.owm_onecall_daily" || id == "sensor.owm_onecall_hourly") {
    const char *array_name =
        id == "sensor.owm_onecall_daily" ? "daily" : "hourly";
    const JsonVariantConst array_value = attributes[array_name];
    if (!array_value.is<JsonArrayConst>()) {
      ESP_LOGW(TAG, "%s response has no '%s' array (attributes=%u)",
               id.c_str(), array_name, static_cast<unsigned>(attributes.size()));
      return;
    }
    const JsonArrayConst forecast = array_value.as<JsonArrayConst>();
    ESP_LOGD(TAG, "%s forecast array contains %u items",
             id.c_str(), static_cast<unsigned>(forecast.size()));
    std::string encoded;
    int count = 0;
    if (id == "sensor.owm_onecall_hourly") {
      for (bool &valid : hourly_weather_valid) valid = false;
    }
    for (JsonObjectConst item : forecast) {
      if (count >= (id == "sensor.owm_onecall_daily" ? 8 : 48)) break;
      const long timestamp = item["dt"] | 0L;
      if (id == "sensor.owm_onecall_hourly") {
        const float temperature = item["temp"] | 0.0f;
        hourly_weather_timestamp[count] = timestamp;
        hourly_weather_temperature[count] = temperature;
        hourly_weather_valid[count] = true;
        if (count < 3 || count == 47) {
          ESP_LOGD(TAG, "%s[%d]: dt=%ld temp=%.1f",
                   id.c_str(), count, timestamp, temperature);
        }
        ++count;
        continue;
      }
      ++count;
      const float min_temp = id == "sensor.owm_onecall_daily"
                                 ? (item["temp"]["min"] | item["temp"]["day"] | 0.0f)
                                 : (item["temp"] | 0.0f);
      const float max_temp = id == "sensor.owm_onecall_daily"
                                 ? (item["temp"]["max"] | item["temp"]["day"] | 0.0f)
                                 : min_temp;
      const char *weather_icon = item["weather"][0]["icon"] | "";
      const float precipitation_probability = weather_probability(
          item["precipitation_probability"], item["pop"]);
      float precipitation = weather_json_number(item["precipitation"]);
      if (std::isnan(precipitation)) precipitation = weather_json_number(item["rain"]);
      if (std::isnan(precipitation)) precipitation = weather_json_number(item["snow"]);
      if (std::isnan(precipitation)) precipitation = 0.0f;
      if (count <= 3) {
        ESP_LOGD(TAG, "%s[%d]: dt=%ld min=%.1f max=%.1f icon=%s pop=%.1f precip=%.1f",
                 id.c_str(), count - 1, timestamp, min_temp, max_temp,
                 weather_icon, precipitation_probability, precipitation);
      }
      char row[96];
      const int written = snprintf(row, sizeof(row), "%ld,%.1f,%.1f,%s,%.1f,%.1f;",
                                   timestamp, min_temp, max_temp, weather_icon,
                                   precipitation, precipitation_probability);
      if (written > 0 && static_cast<size_t>(written) < sizeof(row)) {
        encoded += row;
      }
    }
    if (id == "sensor.owm_onecall_daily") {
      ESP_LOGD(TAG, "%s accepted %d items, encoded forecast length=%u",
               id.c_str(), count, static_cast<unsigned>(encoded.size()));
      apply_ha_weather_forecast_state(id, encoded);
    } else {
      ESP_LOGD(TAG, "%s accepted %d hourly temperatures", id.c_str(), count);
    }
    return;
  }

  if (id.rfind("light.", 0) == 0) {
    auto number_attribute = [&attributes](const char *name) {
      char result[16] = {};
      JsonVariantConst number = attributes[name];
      if (!number.isNull()) snprintf(result, sizeof(result), "%d", number.as<int>());
      return std::string(result);
    };
    const std::string color_temp = attributes["color_temp_kelvin"].isNull()
                                       ? number_attribute("color_temp")
                                       : number_attribute("color_temp_kelvin");
    const JsonArrayConst rgb = attributes["rgb_color"].as<JsonArrayConst>();
    const std::string red = rgb.size() >= 3 ? std::to_string(rgb[0].as<int>()) : "";
    const std::string green = rgb.size() >= 3 ? std::to_string(rgb[1].as<int>()) : "";
    const std::string blue = rgb.size() >= 3 ? std::to_string(rgb[2].as<int>()) : "";
    const std::string brightness = number_attribute("brightness");
    const std::string effect = attributes["effect"] | "";
    std::string effect_list;
    for (JsonVariantConst item : attributes["effect_list"].as<JsonArrayConst>()) {
      const char *name = item | "";
      if (name == nullptr || name[0] == '\0') continue;
      if (!effect_list.empty()) effect_list += '|';
      effect_list += name;
    }
    apply_ha_light_state(id, value, brightness, color_temp, red, green, blue);
    apply_ha_wled_state(id, value, brightness, red, green, blue, effect,
                        effect_list);
    return;
  }

  if (id.rfind("select.", 0) == 0) {
    std::string options;
    for (JsonVariantConst item : attributes["options"].as<JsonArrayConst>()) {
      const char *option = item | "";
      if (option == nullptr) continue;
      if (!options.empty()) options += "\n";
      options += option;
    }
    apply_ha_wled_state(id, value, "", "", "", "", "", "", options, value);
    return;
  }

  if (id.rfind("climate.", 0) == 0) {
    auto attribute_string = [&attributes](const char *name) {
      char result[24] = {};
      JsonVariantConst attribute = attributes[name];
      if (attribute.is<const char *>()) {
        snprintf(result, sizeof(result), "%s", attribute.as<const char *>());
      } else if (!attribute.isNull()) {
        snprintf(result, sizeof(result), "%.1f", attribute.as<float>());
      }
      return std::string(result);
    };
    const std::string current_temperature =
        attribute_string("current_temperature");
    const std::string setpoint = attribute_string("temperature");
    const std::string hvac_mode = attributes["hvac_mode"] | value;
    const std::string hvac_action = attributes["hvac_action"] | "";
    const bool available = value != "unavailable" && value != "unknown";
    apply_ha_climate_state(id, current_temperature, setpoint, hvac_mode,
                           hvac_action, unit, icon, -1.0f, available);
    return;
  }

  if (id.rfind("media_player.", 0) == 0) {
    const std::string media_title = attributes["media_title"] | "";
    const std::string entity_picture = attributes["entity_picture"] | "";
    const std::string artist = attributes["media_artist"] | "";
    const std::string album = attributes["media_album_name"] | "";
    std::string subtitle = artist;
    if (!artist.empty() && !album.empty()) subtitle += " - ";
    subtitle += album;
    const bool artwork_ready = apply_ha_media_state(
        id, value, media_title, subtitle, icon, entity_picture,
        attributes["volume_level"] | -1.0f,
        attributes["is_volume_muted"] | false,
        attributes["media_position"] | -1.0f,
        attributes["media_duration"] | -1.0f);
    if (!artwork_ready && folder_frame_phase == FolderFramePhase::WAITING_FOR_DATA)
      initial_pending_entities.insert(id);
    return;
  }

  apply_ha_entity_state(id, value, unit, icon);
}

void TilesLvglRenderer::apply_ha_weather_state(
    const std::string &entity_id, const std::string &state,
    const std::string &temperature, const std::string &condition,
    const std::string &unit) {
    std::vector<SensorWidgetBinding> bindings;
    {
      MutexGuard lock(widget_registry_mutex());
      const auto it = g_sensor_widget_bindings.find(entity_id);
      if (it == g_sensor_widget_bindings.end()) return;
      bindings = it->second;
    }
    const std::string weather_condition = condition.empty() ? state : condition;
    const std::string icon_name =
        weather_condition == "sunny" ? "weather-sunny" :
        weather_condition == "clear-night" ? "weather-night" :
        weather_condition == "cloudy" ? "weather-cloudy" :
        weather_condition == "partlycloudy" ? "weather-partly-cloudy" :
        weather_condition == "rainy" ? "weather-rainy" :
        weather_condition == "pouring" ? "weather-pouring" :
        weather_condition == "snowy" ? "weather-snowy" :
        weather_condition == "snowy-rainy" ? "weather-snowy-rainy" :
        weather_condition == "fog" ? "weather-fog" :
        weather_condition == "windy" ? "weather-windy" :
        weather_condition == "hail" ? "weather-hail" :
        weather_condition == "lightning" ? "weather-lightning" :
        weather_condition == "lightning-rainy" ? "weather-lightning-rainy" :
        "weather-partly-cloudy";
    const std::string icon = getMdiChar(icon_name);
    for (const auto &binding : bindings) {
      if (binding.weather_icon && !icon.empty()) lv_label_set_text(binding.weather_icon, icon.c_str());
      if (binding.weather_condition) lv_label_set_text(binding.weather_condition, weather_condition.c_str());
      if (binding.weather_temperature) {
        std::string text = "--";
        if (!temperature.empty()) {
          char formatted_temperature[24];
          snprintf(formatted_temperature, sizeof(formatted_temperature),
                   "%.1f \xC2\xB0" "C",
                   std::strtof(temperature.c_str(), nullptr));
          text = formatted_temperature;
        }
        lv_label_set_text(binding.weather_temperature, text.c_str());
        const float value = temperature.empty()
                                ? 0.0f
                                : std::strtof(temperature.c_str(), nullptr);
        lv_obj_set_style_text_color(
            binding.weather_temperature,
            temperature.empty() ? lv_color_white()
                                : weather_temperature_color(value),
            LV_STATE_DEFAULT);
      }
    }
  }

void TilesLvglRenderer::apply_ha_weather_forecast_state(
    const std::string &entity_id, const std::string &forecast) {
  std::vector<SensorWidgetBinding> bindings;
  {
    MutexGuard lock(widget_registry_mutex());
    const auto it = g_sensor_widget_bindings.find(entity_id);
    if (it == g_sensor_widget_bindings.end()) {
      ESP_LOGW(TAG, "No weather widget binding found for %s", entity_id.c_str());
      return;
    }
    bindings = it->second;
  }
  ESP_LOGD(TAG, "Applying encoded weather forecast for %s: %u bytes, %u bindings",
           entity_id.c_str(), static_cast<unsigned>(forecast.size()),
           static_cast<unsigned>(bindings.size()));

  for (const auto &binding : bindings) {
    int offset = 0;
    for (uint8_t i = 0; i < binding.weather_forecast_count; ++i) {
      if (offset >= static_cast<int>(forecast.size())) {
        ESP_LOGW(TAG, "%s forecast ended after %u entries",
                 entity_id.c_str(), static_cast<unsigned>(i));
        break;
      }
      long timestamp = 0;
      float min_temp = 0.0f;
      float max_temp = 0.0f;
      char weather_icon[16] = {};
      float precipitation = 0.0f;
      float probability = 0.0f;
      const int parsed = sscanf(forecast.c_str() + offset,
                                "%ld,%f,%f,%15[^,],%f,%f;",
                                &timestamp, &min_temp, &max_temp, weather_icon,
                                &precipitation, &probability);
      if (parsed != 6) {
        ESP_LOGW(TAG, "Unable to parse %s forecast entry %u at offset %d (parsed=%d)",
                 entity_id.c_str(), static_cast<unsigned>(i), offset, parsed);
        break;
      }
      while (forecast[offset] && forecast[offset] != ';') ++offset;
      if (forecast[offset] == ';') ++offset;
      time_t day_time = timestamp;
      struct tm day_tm;
      localtime_r(&day_time, &day_tm);
      char day_name[4] = {};
      strftime(day_name, sizeof(day_name), "%a", &day_tm);
      const std::string forecast_icon =
          getMdiChar(weather_icon_name(weather_icon));
      ESP_LOGD(TAG, "%s forecast[%u]: day=%s min=%.1f max=%.1f icon=%s precip=%.1f probability=%.1f",
               entity_id.c_str(), static_cast<unsigned>(i), day_name,
               min_temp, max_temp, weather_icon, precipitation, probability);
      update_weather_forecast(binding.weather_forecast[i], day_name,
                              forecast_icon.empty() ? "?" : forecast_icon.c_str(),
                              max_temp, min_temp, precipitation, probability,
                              binding.weather_high_labels[i],
                              binding.weather_low_labels[i],
                              binding.weather_precipitation_labels[i],
                              binding.weather_probability_labels[i],
                              binding.weather_precipitation_bars[i]);
    }


  }
}

void TilesLvglRenderer::apply_ha_weather_forecast_day_state(
    const JsonDocument &state) {
  const std::string entity_id = state["entity_id"] | "";
  const size_t prefix_length = std::strlen("sensor.owm_onecall_daily_");
  if (entity_id.rfind("sensor.owm_onecall_daily_", 0) != 0 ||
      entity_id.size() <= prefix_length) return;
  const int day = std::atoi(entity_id.c_str() + prefix_length);
  if (day < 0 || day >= 8) return;

  std::vector<SensorWidgetBinding> bindings;
  {
    MutexGuard lock(widget_registry_mutex());
    const auto it = g_sensor_widget_bindings.find(entity_id);
    if (it == g_sensor_widget_bindings.end()) return;
    bindings = it->second;
  }
  const JsonObjectConst attributes = state["attributes"].as<JsonObjectConst>();
  auto number = [&attributes](const char *first, const char *second,
                              float fallback) {
    float result = weather_json_number(attributes[first]);
    if (std::isnan(result) && second != nullptr)
      result = weather_json_number(attributes[second]);
    return std::isnan(result) ? fallback : result;
  };
  const std::string state_value = state["state"] | "";
  const float state_temperature = state_value.empty()
                                      ? 0.0f
                                      : std::strtof(state_value.c_str(), nullptr);
  const float high = number(
      "temperature", "temp_high",
      number("temperature_high", "maximum",
             number("max_temp", "temp_max", state_temperature)));
  const float low = number(
      "templow", "temp_low",
      number("temperature_low", "minimum",
             number("min_temp", "temp_min", high)));
  float precipitation = number("precipitation", "rain", NAN);
  if (std::isnan(precipitation)) precipitation = number("snow", "precipitation_amount", 0.0f);
  const float probability = weather_probability(
      attributes["precipitation_probability"], attributes["pop"]);
  std::string icon_name = attributes["icon"] |
                          (attributes["weather"] |
                           (attributes["condition"] | state_value));
  icon_name = normalizeMdiIconName(icon_name);
  const std::string icon = getMdiChar(weather_icon_name(icon_name.c_str()));
  std::string day_name = attributes["day"] |
                         (attributes["weekday"] |
                          (attributes["name"] | ""));
  if (day_name.empty()) {
    const long timestamp = attributes["dt"] | (attributes["timestamp"] | 0L);
    if (timestamp != 0) {
      time_t day_time = timestamp;
      struct tm day_tm;
      localtime_r(&day_time, &day_tm);
      char formatted[4] = {};
      strftime(formatted, sizeof(formatted), "%a", &day_tm);
      day_name = formatted;
    }
  }
  if (day_name.empty()) day_name = std::to_string(day + 1);

  ESP_LOGD(TAG, "%s: day=%d min=%.1f max=%.1f precip=%.1f mm probability=%.1f%%",
           entity_id.c_str(), day, low, high, precipitation, probability);
  for (const auto &binding : bindings) {
    if (day < binding.weather_forecast_count) {
      update_weather_forecast(binding.weather_forecast[day], day_name.c_str(),
                              icon.empty() ? "?" : icon.c_str(), high, low,
                              precipitation, probability,
                              binding.weather_high_labels[day],
                              binding.weather_low_labels[day],
                              binding.weather_precipitation_labels[day],
                              binding.weather_probability_labels[day],
                              binding.weather_precipitation_bars[day]);
    }
  }
}

void TilesLvglRenderer::apply_ha_climate_battery_state(
    const std::string &entity_id, const std::string &state) {
  std::vector<SensorWidgetBinding> bindings;
  {
    MutexGuard lock(widget_registry_mutex());
    for (auto &entry : g_sensor_widget_bindings) {
      const std::string expected =
          entry.first.rfind("climate.", 0) == 0
              ? "sensor." + entry.first.substr(8) + "_battery"
              : entry.first + "_battery";
      for (auto &binding : entry.second) {
        if (binding.climate_battery_entity.empty() &&
            expected == entity_id)
          binding.climate_battery_entity = entity_id;
        if (binding.climate_battery_entity == entity_id)
          bindings.push_back(binding);
      }
    }
  }
  ESP_LOGI(TAG, "Applying climate battery state for entity_id=%s state=%s binding_count=%zu", entity_id.c_str(), state.c_str(), bindings.size());
  if (bindings.empty()) return;

  char *end = nullptr;
  const float battery = std::strtof(state.c_str(), &end);
  const bool valid = end != state.c_str() && std::isfinite(battery) &&
                     battery >= 0.0f && battery <= 100.0f;
  const char *icon_name = !valid      ? "battery-outline"
                          : battery < 10 ? "battery-alert"
                          : battery < 30 ? "battery-30"
                          : battery < 60 ? "battery-50"
                                         : "battery-90";
  const lv_color_t color =
      valid ? (battery < 20 ? lv_color_make(0xF4, 0x43, 0x36)
                             : lv_color_white())
            : lv_color_make(0x80, 0x80, 0x80);
  const std::string icon = getMdiChar(icon_name);
  char text[8] = "--%";
  if (valid) std::snprintf(text, sizeof(text), "%.0f%%", battery);
  for (const auto &binding : bindings) {
    if (binding.climate_battery_icon) {
      lv_label_set_text(binding.climate_battery_icon,
                        icon.empty() ? "?" : icon.c_str());
      lv_obj_set_style_text_color(binding.climate_battery_icon, color, 0);
      lv_obj_clear_flag(binding.climate_battery_icon, LV_OBJ_FLAG_HIDDEN);
    }
    if (binding.climate_battery_level) {
      lv_label_set_text(binding.climate_battery_level, text);
      lv_obj_set_style_text_color(binding.climate_battery_level, color, 0);
      lv_obj_clear_flag(binding.climate_battery_level, LV_OBJ_FLAG_HIDDEN);
    }
  }
}

static void update_climate_current_marker(const GridGeometry &geo_, const TileData::Geometry &tile_geo, lv_obj_t *marker, lv_obj_t *arc,
                                          float temperature) {
  if (!marker || !arc || !std::isfinite(temperature)) {
    ESP_LOGW(TAG,
             "Climate marker update skipped: marker=%p arc=%p temperature=%.2f "
             "finite=%d",
             static_cast<void *>(marker), static_cast<void *>(arc), temperature,
             std::isfinite(temperature));
    return;
  }
  lv_obj_t *parent = lv_obj_get_parent(marker);
  if (!parent) {
    ESP_LOGW(TAG, "Climate marker update skipped: marker=%p has no parent",
             static_cast<void *>(marker));
    return;
  }
  const int radius = tile_climate_arc_diameter(geo_, tile_geo) / 2;
  int offset_x = 0;
  int offset_y = 0;
  tile_climate_arc_position_for_temperature(radius-lv_obj_get_height(marker) / 2, temperature, offset_x,
                                            offset_y);
  lv_obj_align_to(marker, arc, LV_ALIGN_CENTER, offset_x, offset_y);

  ESP_LOGI(TAG,
           "Climate marker updated: marker=%p arc=%p parent=%p temperature=%.2f "
           "center=%d,%d radius=%d pos=%d,%d "
           "marker_size=%dx%d arc_size=%dx%d hidden=%d",
           static_cast<void *>(marker), static_cast<void *>(arc),
           static_cast<void *>(parent), temperature,
           static_cast<int>(lv_obj_get_width(arc) / 2),
           static_cast<int>(lv_obj_get_height(arc) / 2), radius,
           offset_x, offset_y, static_cast<int>(lv_obj_get_width(marker)),
           static_cast<int>(lv_obj_get_height(marker)),
           static_cast<int>(lv_obj_get_width(arc)),
           static_cast<int>(lv_obj_get_height(arc)),
           static_cast<int>(lv_obj_has_flag(marker, LV_OBJ_FLAG_HIDDEN)));
}

void TilesLvglRenderer::apply_ha_climate_state(
    const std::string &entity_id, const std::string &current_temperature,
    const std::string &setpoint, const std::string &hvac_mode,
    const std::string &hvac_action, const std::string &unit,
    const std::string &icon, float battery_level, bool available) {
  std::vector<SensorWidgetBinding> bindings;
  {
    MutexGuard lock(widget_registry_mutex());
    const auto it = g_sensor_widget_bindings.find(entity_id);
    if (it == g_sensor_widget_bindings.end()) return;
    bindings = it->second;
  }
  const std::string suffix = unit.empty() ? "" : " " + unit;
  std::string normalized_mode = hvac_mode;
  std::transform(normalized_mode.begin(), normalized_mode.end(),
                 normalized_mode.begin(), [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  std::string normalized_action = hvac_action;
  std::transform(normalized_action.begin(), normalized_action.end(),
                 normalized_action.begin(), [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  const bool active = normalized_action == "heating" ||
                      normalized_action == "preheating" ||
                      normalized_action == "cooling" ||
                      normalized_action == "drying" ||
                      normalized_action == "fan";
  const lv_color_t state_color =
      !available ? lv_color_make(0x80, 0x80, 0x80) :
      active && (normalized_action == "cooling")
          ? lv_color_make(0x21, 0x96, 0xF3)
          : active && (normalized_action == "drying")
                ? lv_color_make(0xFF, 0xB5, 0x81)
                : active && (normalized_action == "fan")
                      ? lv_color_make(0x00, 0xBC, 0xD4)
                      : normalized_mode == "off"
                            ? lv_color_make(0x80, 0x80, 0x80)
                            : lv_color_make(0xFF, 0x6F, 0x22);
  const bool radiator_off = !available || normalized_mode == "off";
  const bool radiator_eco = normalized_mode == "eco";
  const bool radiator_burst = normalized_mode == "boost" ||
                              normalized_mode == "burst" ||
                              normalized_action == "boost" ||
                              normalized_action == "burst";
  const bool radiator_heating =
      normalized_mode == "heat" || normalized_mode == "heating" ||
      normalized_action == "heating" || normalized_action == "preheating";
  const char *radiator_icon =
      radiator_off       ? "radiator-off" :
      radiator_eco       ? "radiator-disabled" :
      radiator_burst     ? "radiator" :
      radiator_heating   ? "radiator" :
                           nullptr;
  const bool battery_valid = std::isfinite(battery_level) &&
                             battery_level >= 0.0f &&
                             battery_level <= 100.0f;
  const char *battery_icon_name =
      !battery_valid      ? "battery-outline"
      : battery_level < 10 ? "battery-alert"
      : battery_level < 30 ? "battery-30"
      : battery_level < 60 ? "battery-50"
                           : "battery-90";
  ESP_LOGI(TAG, "Climate state: entity=%s available=%d current=%s setpoint=%s "
                 "mode=%s action=%s unit=%s",
           entity_id.c_str(), available, current_temperature.c_str(),
           setpoint.c_str(), hvac_mode.c_str(), hvac_action.c_str(),
           unit.c_str());
  for (const auto &binding : bindings) {
    if (binding.climate_current_temperature) {
      const std::string text = !available || current_temperature.empty()
                                   ? "--"
                                   : current_temperature + suffix;
      lv_label_set_text(binding.climate_current_temperature, text.c_str());
    }
    if (binding.climate_setpoint) {
      const std::string text = !available || setpoint.empty() ? "--"
                                                               : setpoint + suffix;
      lv_label_set_text(binding.climate_setpoint, text.c_str());
    }
    if (binding.climate_mode) {
      lv_label_set_text(binding.climate_mode,
                        !available || hvac_mode.empty() ? "--"
                                                        : hvac_mode.c_str());
    }
    if (binding.climate_mode) {
      lv_obj_set_style_text_color(binding.climate_mode, state_color, 0);
    }
    if (binding.climate_mode_button) {
      if (available) {
        lv_obj_clear_state(binding.climate_mode_button, LV_STATE_DISABLED);
      } else {
        lv_obj_add_state(binding.climate_mode_button, LV_STATE_DISABLED);
      }
    }
    if (binding.climate_icon) {
      lv_obj_set_style_text_color(binding.climate_icon, state_color, 0);
    }
    if (binding.climate_minus) {
      if (available) lv_obj_clear_state(binding.climate_minus, LV_STATE_DISABLED);
      else lv_obj_add_state(binding.climate_minus, LV_STATE_DISABLED);
    }
    if (binding.climate_plus) {
      if (available) lv_obj_clear_state(binding.climate_plus, LV_STATE_DISABLED);
      else lv_obj_add_state(binding.climate_plus, LV_STATE_DISABLED);
    }
    if (binding.climate_target_arc) {
      const bool arc_disabled = !available || normalized_mode == "off";
      const lv_color_t arc_color = arc_disabled
                                       ? lv_color_make(0x70, 0x70, 0x70)
                                       : lv_color_make(0xFF, 0xB8, 0x4D);
      const lv_color_t knob_color = arc_disabled
                                        ? lv_color_make(0x90, 0x90, 0x90)
                                        : lv_color_white();
      if (arc_disabled) {
        lv_obj_add_state(binding.climate_target_arc, LV_STATE_DISABLED);
      } else {
        lv_obj_clear_state(binding.climate_target_arc, LV_STATE_DISABLED);
      }
      // The main part of the arc is intentionally not styled to keep its default appearance.
      // lv_obj_set_style_arc_color(binding.climate_target_arc, arc_color,
      //                            LV_PART_MAIN);
      lv_obj_set_style_arc_color(binding.climate_target_arc, arc_color,
                                 LV_PART_INDICATOR);
      lv_obj_set_style_bg_color(binding.climate_target_arc, knob_color,
                                LV_PART_KNOB);
      lv_obj_set_style_border_color(binding.climate_target_arc, arc_color,
                                    LV_PART_KNOB);
    }
    if (binding.climate_target_arc && !setpoint.empty() && available) {
      char *end = nullptr;
      const float value = strtof(setpoint.c_str(), &end);
      if (end != setpoint.c_str() && std::isfinite(value)) {
        lv_arc_set_value(binding.climate_target_arc,
                         static_cast<int>(std::lround(value * 10.0f)));
      }
    }
    if (binding.climate_current_marker) {
      char *end = nullptr;
      const float value = strtof(current_temperature.c_str(), &end);
      ESP_LOGI(TAG,
               "Climate marker input: entity=%s text=%s parsed=%.2f end=%s "
               "available=%d marker=%p arc=%p",
               entity_id.c_str(), current_temperature.c_str(), value,
               end ? end : "(null)", available,
               static_cast<void *>(binding.climate_current_marker),
               static_cast<void *>(binding.climate_target_arc));
      if (!available || current_temperature.empty() ||
          end == current_temperature.c_str() || !std::isfinite(value)) {
        lv_obj_add_flag(binding.climate_current_marker, LV_OBJ_FLAG_HIDDEN);
      } else {
        lv_obj_clear_flag(binding.climate_current_marker, LV_OBJ_FLAG_HIDDEN);
        update_climate_current_marker(geo_, binding.tile_geo, binding.climate_current_marker,
                                      binding.climate_target_arc, value);
      }
    }
    if (binding.climate_icon && (radiator_icon != nullptr || !icon.empty())) {
      const std::string icon_name = radiator_icon != nullptr
                                        ? radiator_icon
                                        : normalizeMdiIconName(icon);
      const std::string icon_char = getMdiChar(icon_name);
      if (!icon_char.empty()) {
        lv_label_set_text(binding.climate_icon, icon_char.c_str());
        lv_obj_set_style_text_color(
            binding.climate_icon,
            radiator_burst ? lv_color_make(0xF4, 0x43, 0x36) : state_color, 0);
      }
    }
    if (binding.climate_battery_level) {
      char battery_text[8] = "--%";
      if (battery_valid) {
        std::snprintf(battery_text, sizeof(battery_text), "%.0f%%",
                      battery_level);
      }
      lv_label_set_text(binding.climate_battery_level, battery_text);
      lv_obj_set_style_text_color(
          binding.climate_battery_level,
          battery_valid ? (battery_level < 20 ? lv_color_make(0xF4, 0x43, 0x36)
                                              : lv_color_white())
                        : lv_color_make(0x80, 0x80, 0x80),
          0);
    }
    if (binding.climate_battery_icon) {
      const std::string battery_char = getMdiChar(battery_icon_name);
      lv_label_set_text(binding.climate_battery_icon,
                        battery_char.empty() ? "?" : battery_char.c_str());
      lv_obj_set_style_text_color(
          binding.climate_battery_icon,
          battery_valid ? (battery_level < 20 ? lv_color_make(0xF4, 0x43, 0x36)
                                              : lv_color_white())
                        : lv_color_make(0x80, 0x80, 0x80),
          0);
    }
  }
}

static std::string format_media_time(float seconds) {
  if (seconds < 0.0f) return "--:--";
  const int total_seconds = std::max(0, static_cast<int>(std::lround(seconds)));
  const int hours = total_seconds / 3600;
  const int minutes = (total_seconds % 3600) / 60;
  const int remainder = total_seconds % 60;
  char text[16];
  if (hours > 0)
    snprintf(text, sizeof(text), "%d:%02d:%02d", hours, minutes, remainder);
  else
    snprintf(text, sizeof(text), "%02d:%02d", minutes, remainder);
  return text;
}

bool TilesLvglRenderer::apply_ha_media_state(
    const std::string &entity_id, const std::string &state,
    const std::string &title, const std::string &subtitle,
    const std::string &icon, const std::string &entity_picture,
    float volume_level, bool volume_muted, float media_position,
    float media_duration) {
  std::vector<SensorWidgetBinding> bindings;
  {
    MutexGuard lock(widget_registry_mutex());
    const auto it = g_sensor_widget_bindings.find(entity_id);
    if (it == g_sensor_widget_bindings.end()) return true;
    bindings = it->second;
  }
  std::string normalized = state;
  std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  const bool playing = normalized == "playing";
  bool artwork_ready = true;
  ESP_LOGD(TAG, "Media state update for %s: state=%s title_length=%u "
                "subtitle_length=%u entity_picture_length=%u",
           entity_id.c_str(), state.c_str(),
           static_cast<unsigned>(title.size()),
           static_cast<unsigned>(subtitle.size()),
           static_cast<unsigned>(entity_picture.size()));
  for (const auto &binding : bindings) {
    if (binding.media_title) {
      lv_label_set_text(binding.media_title,
                        title.empty() ? "--" : title.c_str());
    }
    if (binding.media_subtitle) {
      lv_label_set_text(binding.media_subtitle,
                        subtitle.empty() ? "--" : subtitle.c_str());
    }
    if (binding.media_state) {
      const char *display_state = playing ? "Playing" :
                                   normalized == "paused" ? "Paused" :
                                   state.empty() ? "--" : state.c_str();
      lv_label_set_text(binding.media_state, display_state);
    }
    if (binding.media_play_pause) {
      const std::string icon_name = playing ? "pause" : "play";
      const std::string icon_char = getMdiChar(icon_name);
      if (!icon_char.empty()) {
        lv_label_set_text(binding.media_play_pause, icon_char.c_str());
      }
    }
    if (binding.media_icon && !icon.empty()) {
      const std::string icon_char = getMdiChar(normalizeMdiIconName(icon));
      if (!icon_char.empty()) {
        lv_label_set_text(binding.media_icon, icon_char.c_str());
      }
    }
    if (binding.media_artwork) {
      const bool artwork_loaded =
          update_media_artwork(binding.media_artwork, entity_picture);
      if (!entity_picture.empty() && !artwork_loaded) artwork_ready = false;
      if (artwork_loaded) {
        if (binding.media_icon) lv_obj_add_flag(binding.media_icon, LV_OBJ_FLAG_HIDDEN);
        ESP_LOGD(TAG, "Media artwork displayed for %s; hiding fallback icon",
                 entity_id.c_str());
      } else if (binding.media_icon) {
        lv_obj_clear_flag(binding.media_icon, LV_OBJ_FLAG_HIDDEN);
        ESP_LOGD(TAG, "Media artwork absent for %s; showing fallback icon",
                 entity_id.c_str());
      }
      return artwork_ready;
    }
    if (binding.media_volume_slider && volume_level >= 0.0f) {
      const int volume_percent = std::max(
          0, std::min(100, static_cast<int>(std::lround(volume_level * 100.0f))));
      lv_slider_set_value(binding.media_volume_slider, volume_percent,
                          LV_ANIM_OFF);
      if (binding.media_volume_label) {
        char volume_text[8];
        snprintf(volume_text, sizeof(volume_text), "%d%%", volume_percent);
        lv_label_set_text(binding.media_volume_label, volume_text);
      }
    }
    if (binding.media_mute_button) {
      const std::string icon_name = volume_muted ? "volume-off" : "volume-high";
      const std::string icon_char = getMdiChar(icon_name);
      if (!icon_char.empty())
        lv_label_set_text(binding.media_mute_button, icon_char.c_str());
    }
    if (binding.media_position_slider) {
      const int duration = std::max(1, static_cast<int>(std::lround(media_duration)));
      const int position = std::max(
          0, std::min(duration, static_cast<int>(std::lround(media_position))));
      if (media_duration >= 0.0f)
        lv_slider_set_range(binding.media_position_slider, 0, duration);
      if (media_position >= 0.0f)
        lv_slider_set_value(binding.media_position_slider, position, LV_ANIM_OFF);
      if (binding.media_position_label)
        lv_label_set_text(binding.media_position_label,
                          format_media_time(media_position).c_str());
      if (binding.media_duration_label)
        lv_label_set_text(binding.media_duration_label,
                          format_media_time(media_duration).c_str());
    }
  }
}

void TilesLvglRenderer::apply_ha_light_state(
    const std::string &entity_id, const std::string &state,
    const std::string &brightness, const std::string &color_temp,
    const std::string &red, const std::string &green,
    const std::string &blue) {
      std::vector<SensorWidgetBinding> bindings;
      {
        MutexGuard lock(widget_registry_mutex());
        const auto it = g_sensor_widget_bindings.find(entity_id);
        if (it == g_sensor_widget_bindings.end()) return;
        bindings = it->second;
      }
      auto set_slider = [](lv_obj_t *slider, const std::string &value) {
        if (slider && !value.empty()) lv_slider_set_value(slider, std::atoi(value.c_str()), LV_ANIM_OFF);
      };
      for (const auto &binding : bindings) {
        if (!binding.light_popup) continue;
        if (binding.light_brightness && !brightness.empty()) {
          lv_slider_set_value(binding.light_brightness,
                              std::atoi(brightness.c_str()) * 100 / 255, LV_ANIM_OFF);
        }
        if (binding.light_color_temp && !color_temp.empty()) {
          int kelvin = std::atoi(color_temp.c_str());
          if (kelvin > 0 && kelvin < 1000) kelvin = 1000000 / kelvin;
          lv_slider_set_value(binding.light_color_temp, kelvin, LV_ANIM_OFF);
        }
        set_slider(binding.light_red, red);
        set_slider(binding.light_green, green);
        set_slider(binding.light_blue, blue);
      }
    }

void TilesLvglRenderer::apply_ha_wled_state(
    const std::string &entity_id, const std::string &state,
    const std::string &brightness, const std::string &red,
    const std::string &green, const std::string &blue,
    const std::string &effect, const std::string &effect_list,
    const std::string &preset_options, const std::string &preset_state) {
  (void) effect_list; (void) effect; (void) red; (void) green; (void) blue;
  if (entity_id.empty()) return;

  std::vector<SensorWidgetBinding> bindings;
  {
    MutexGuard lock(widget_registry_mutex());
    const auto it = g_sensor_widget_bindings.find(entity_id);
    if (it == g_sensor_widget_bindings.end()) return;
    bindings = it->second;
  }

  const bool is_on = state == "on";
  for (const auto &binding : bindings) {
    if (binding.wled_brightness == nullptr && binding.wled_preset == nullptr) continue;

    if (binding.wled_brightness != nullptr && is_on && !brightness.empty()) {
      const int raw = std::max(0, std::min(255, std::atoi(brightness.c_str())));
      lv_slider_set_value(binding.wled_brightness, raw * 100 / 255,
                          LV_ANIM_OFF);
    } else if (binding.wled_brightness != nullptr && !is_on) {
      lv_slider_set_value(binding.wled_brightness, 0, LV_ANIM_OFF);
    }
    if (binding.wled_preset != nullptr) {
      if (!preset_options.empty())
        lv_dropdown_set_options(binding.wled_preset, preset_options.c_str());
      if (!preset_state.empty()) {
        const uint32_t index = lv_dropdown_get_option_index(
            binding.wled_preset, preset_state.c_str());
        if (index < lv_dropdown_get_option_count(binding.wled_preset))
          lv_dropdown_set_selected(binding.wled_preset, index);
      }
    }
  }
}

void add_ha_entities_on_folder(std::vector<std::string> &entities, int folder_id) {
  auto add_unique = [&](const std::string &id) {
    if (id.empty()) return;
    for (const auto &existing : entities) {
      if (existing == id) return;
    }
    entities.push_back(id);
  };
  
  for (const auto &tile : read_tile_grid_for_lvgl(folder_id)) {
      if (tile.type == TILE_SENSOR) {
        add_unique(tile.entity_id);
      } else if (tile.type == TILE_SWITCH) {
        add_unique(tile.entity_id);
      } else if (tile.type == TILE_WEATHER) {
        add_unique(tile.entity_id);
        add_unique("sensor.owm_onecall_daily");
        add_unique("sensor.owm_onecall_hourly");
      } else if (tile.type == TILE_MEDIA ||
                 tile.type == TILE_CLIMATE || tile.type == TILE_CAMERA ||
                 tile.type == TILE_COVER || tile.type == TILE_WLED) {
        add_unique(tile.entity_id);
        if (tile.type == TILE_CLIMATE)
          add_unique(tile.climate_battery_entity);
        if (tile.type == TILE_WLED) add_unique(tile.wled_preset_entity);
        if (tile.type == TILE_WLED) add_unique(tile.wled_restart_entity);
      } else if (tile.type == TILE_GALLERY && tile.gallery_source == 1) {
        add_unique(tile.entity_id);
      }
  }
}



bool toggle_home_assistant_entity(const char *entity_id, bool turn_on) {
  if (entity_id == nullptr || entity_id[0] == '\0' ||
      home_assistant_url.empty() || home_assistant_token.empty()) {
    ESP_LOGW(TAG, "Cannot toggle entity: Home Assistant REST API is not configured");
    return false;
  }

  const char *dot = strchr(entity_id, '.');
  if (dot == nullptr || dot == entity_id) {
    ESP_LOGW(TAG, "Cannot toggle invalid entity ID: %s", entity_id);
    return false;
  }
  const std::string domain(entity_id, static_cast<size_t>(dot - entity_id));
  if (domain != "switch" && domain != "light" && domain != "input_boolean") {
    ESP_LOGW(TAG, "Cannot toggle unsupported entity: %s", entity_id);
    return false;
  }

  const std::string path = "/api/services/" + domain +
                           (turn_on ? "/turn_on" : "/turn_off");
  const std::string body = std::string("{\"entity_id\":\"") + entity_id + "\"}";
  return enqueue_ha_service_post(path.c_str(), body.c_str(), 1500,
                                 "toggle " + std::string(entity_id));

#if 0
  esp_http_client_config_t config = {};
  config.url = url.c_str();
  config.method = HTTP_METHOD_POST;
  config.timeout_ms = 1500;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == nullptr) {
    ESP_LOGW(TAG, "Unable to initialize Home Assistant REST client");
    return false;
  }

  const std::string auth = "Bearer " + home_assistant_token;
  const std::string body = std::string("{\"entity_id\":\"") + entity_id + "\"}";
  esp_http_client_set_header(client, "Authorization", auth.c_str());
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, body.c_str(), static_cast<int>(body.size()));
  const esp_err_t result = esp_http_client_perform(client);
  const int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);

  if (result != ESP_OK || status < 200 || status >= 300) {
    ESP_LOGW(TAG, "Home Assistant toggle failed for %s (status=%d, error=%s)",
             entity_id, status, esp_err_to_name(result));
    return false;
  }
  return true;
#endif
}

bool set_home_assistant_select_option(const char *entity_id, const char *option) {
  if (!entity_id || !option || !entity_id[0] || !option[0] ||
      home_assistant_url.empty() || home_assistant_token.empty()) {
    ESP_LOGW(TAG, "Cannot select option: Home Assistant REST API is not configured");
    return false;
  }
  const char *dot = strchr(entity_id, '.');
  if (!dot || std::string(entity_id, static_cast<size_t>(dot - entity_id)) != "select") {
    ESP_LOGW(TAG, "Cannot select option for non-select entity: %s", entity_id);
    return false;
  }
  JsonDocument queued_body;
  queued_body["entity_id"] = entity_id;
  queued_body["option"] = option;
  std::string body;
  serializeJson(queued_body, body);
  return enqueue_ha_service_post("/api/services/select/select_option", body.c_str(),
                                 5000, "select " + std::string(entity_id));

#if 0
  std::string url = home_assistant_url;
  esp_http_client_config_t config = {};
  config.url = url.c_str(); config.method = HTTP_METHOD_POST; config.timeout_ms = 5000;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) return false;
  const std::string auth = "Bearer " + home_assistant_token;
  JsonDocument body_doc;
  body_doc["entity_id"] = entity_id;
  body_doc["option"] = option;
  std::string body;
  serializeJson(body_doc, body);
  esp_http_client_set_header(client, "Authorization", auth.c_str());
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, body.c_str(), static_cast<int>(body.size()));
  const esp_err_t result = esp_http_client_perform(client);
  const int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);
  if (result != ESP_OK || status < 200 || status >= 300) {
    ESP_LOGW(TAG, "Home Assistant select option failed for %s (status=%d, error=%s)",
             entity_id, status, esp_err_to_name(result));
    return false;
  }
  return true;
#endif
}

bool press_home_assistant_button(const char *entity_id) {
  if (!entity_id || !entity_id[0] || home_assistant_url.empty() ||
      home_assistant_token.empty()) {
    ESP_LOGW(TAG, "Cannot press button: Home Assistant REST API is not configured");
    return false;
  }
  const char *dot = strchr(entity_id, '.');
  if (!dot || std::string(entity_id, static_cast<size_t>(dot - entity_id)) != "button") {
    ESP_LOGW(TAG, "Cannot press non-button entity: %s", entity_id);
    return false;
  }
  const std::string body = std::string("{\"entity_id\":\"") + entity_id + "\"}";
  return enqueue_ha_service_post("/api/services/button/press", body.c_str(),
                                 5000, "button " + std::string(entity_id));

#if 0
  std::string url = home_assistant_url;
  esp_http_client_config_t config = {};
  config.url = url.c_str(); config.method = HTTP_METHOD_POST; config.timeout_ms = 5000;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) return false;
  const std::string auth = "Bearer " + home_assistant_token;
  const std::string body = std::string("{\"entity_id\":\"") + entity_id + "\"}";
  esp_http_client_set_header(client, "Authorization", auth.c_str());
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, body.c_str(), static_cast<int>(body.size()));
  const esp_err_t result = esp_http_client_perform(client);
  const int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);
  if (result != ESP_OK || status < 200 || status >= 300) {
    ESP_LOGW(TAG, "Home Assistant button press failed for %s (status=%d, error=%s)",
             entity_id, status, esp_err_to_name(result));
    return false;
  }
  return true;
#endif
}

bool set_home_assistant_climate_temperature(const char *entity_id,
                                            float temperature) {
  ESP_LOGI(TAG, "Climate request start: entity=%s target=%.1f",
           entity_id ? entity_id : "(null)", temperature);
  if (entity_id == nullptr || entity_id[0] == '\0' ||
      home_assistant_url.empty() || home_assistant_token.empty()) {
    ESP_LOGW(TAG, "Cannot set climate temperature: Home Assistant REST API is not configured");
    return false;
  }
  const char *dot = strchr(entity_id, '.');
  if (dot == nullptr || dot == entity_id ||
      std::string(entity_id, static_cast<size_t>(dot - entity_id)) != "climate") {
    ESP_LOGW(TAG, "Cannot set climate temperature for non-climate entity: %s",
             entity_id);
    return false;
  }
  if (!std::isfinite(temperature)) {
    ESP_LOGW(TAG, "Cannot set non-finite climate temperature");
    return false;
  }

  char queued_body[160];
  snprintf(queued_body, sizeof(queued_body),
           "{\"entity_id\":\"%s\",\"temperature\":%.1f}",
           entity_id, static_cast<double>(temperature));
  return enqueue_ha_service_post("/api/services/climate/set_temperature",
                                 queued_body, 1500,
                                 "climate temperature " + std::string(entity_id));

#if 0
  std::string url = home_assistant_url;
  esp_http_client_config_t config = {};
  config.url = url.c_str();
  config.method = HTTP_METHOD_POST;
  config.timeout_ms = 1500;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == nullptr) {
    ESP_LOGW(TAG, "Unable to initialize Home Assistant climate client");
    return false;
  }

  const std::string auth = "Bearer " + home_assistant_token;
  char body[160];
  snprintf(body, sizeof(body),
           "{\"entity_id\":\"%s\",\"temperature\":%.1f}",
           entity_id, static_cast<double>(temperature));
  esp_http_client_set_header(client, "Authorization", auth.c_str());
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, body, static_cast<int>(strlen(body)));
  const esp_err_t result = esp_http_client_perform(client);
  const int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);
  if (result != ESP_OK || status < 200 || status >= 300) {
    ESP_LOGW(TAG, "Home Assistant climate temperature failed for %s (status=%d, error=%s)",
             entity_id, status, esp_err_to_name(result));
    return false;
  }
  ESP_LOGI(TAG, "Climate request success: entity=%s target=%.1f status=%d",
           entity_id, temperature, status);
  return true;
#endif
}

bool set_home_assistant_climate_mode(const char *entity_id, const char *mode) {
  ESP_LOGI(TAG, "Climate mode request start: entity=%s mode=%s",
           entity_id ? entity_id : "(null)", mode ? mode : "(null)");
  if (entity_id == nullptr || entity_id[0] == '\0' ||
      mode == nullptr || mode[0] == '\0' ||
      home_assistant_url.empty() || home_assistant_token.empty()) {
    ESP_LOGW(TAG, "Cannot set climate mode: Home Assistant REST API is not configured");
    return false;
  }
  const char *dot = strchr(entity_id, '.');
  if (dot == nullptr || dot == entity_id ||
      std::string(entity_id, static_cast<size_t>(dot - entity_id)) != "climate") {
    ESP_LOGW(TAG, "Cannot set climate mode for non-climate entity: %s",
             entity_id);
    return false;
  }

  char queued_body[192];
  snprintf(queued_body, sizeof(queued_body),
           "{\"entity_id\":\"%s\",\"hvac_mode\":\"%s\"}", entity_id, mode);
  return enqueue_ha_service_post("/api/services/climate/set_hvac_mode",
                                 queued_body, 1500,
                                 "climate mode " + std::string(entity_id));

#if 0
  std::string url = home_assistant_url;
  esp_http_client_config_t config = {};
  config.url = url.c_str();
  config.method = HTTP_METHOD_POST;
  config.timeout_ms = 1500;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == nullptr) {
    ESP_LOGW(TAG, "Unable to initialize Home Assistant climate mode client");
    return false;
  }

  const std::string auth = "Bearer " + home_assistant_token;
  char body[192];
  snprintf(body, sizeof(body),
           "{\"entity_id\":\"%s\",\"hvac_mode\":\"%s\"}",
           entity_id, mode);
  esp_http_client_set_header(client, "Authorization", auth.c_str());
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, body, static_cast<int>(strlen(body)));
  const esp_err_t result = esp_http_client_perform(client);
  const int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);
  if (result != ESP_OK || status < 200 || status >= 300) {
    ESP_LOGW(TAG, "Home Assistant climate mode failed for %s (status=%d, error=%s)",
             entity_id, status, esp_err_to_name(result));
    return false;
  }
  ESP_LOGI(TAG, "Climate mode request success: entity=%s mode=%s status=%d",
           entity_id, mode, status);
  return true;
#endif
}

bool call_home_assistant_media_command(const char *entity_id,
                                       const char *command) {
  if (entity_id == nullptr || entity_id[0] == '\0' ||
      command == nullptr || command[0] == '\0' ||
      home_assistant_url.empty() || home_assistant_token.empty()) {
    ESP_LOGW(TAG, "Cannot control media player: Home Assistant REST API is not configured");
    return false;
  }
  const char *dot = strchr(entity_id, '.');
  if (dot == nullptr || dot == entity_id ||
      std::string(entity_id, static_cast<size_t>(dot - entity_id)) != "media_player") {
    ESP_LOGW(TAG, "Cannot control non-media-player entity: %s", entity_id);
    return false;
  }
  if (strcmp(command, "media_play_pause") != 0 &&
      strcmp(command, "media_previous_track") != 0 &&
      strcmp(command, "media_next_track") != 0) {
    ESP_LOGW(TAG, "Unsupported media-player command: %s", command);
    return false;
  }

  const std::string path = std::string("/api/services/media_player/") + command;
  const std::string body = std::string("{\"entity_id\":\"") + entity_id + "\"}";
  return enqueue_ha_service_post(path.c_str(), body.c_str(), 5000,
                                 "media command " + std::string(entity_id));

#if 0
  std::string url = home_assistant_url;
  esp_http_client_config_t config = {};
  config.url = url.c_str();
  config.method = HTTP_METHOD_POST;
  config.timeout_ms = 5000;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == nullptr) {
    ESP_LOGW(TAG, "Unable to initialize Home Assistant media client");
    return false;
  }

  const std::string auth = "Bearer " + home_assistant_token;
  char body[160];
  snprintf(body, sizeof(body), "{\"entity_id\":\"%s\"}", entity_id);
  esp_http_client_set_header(client, "Authorization", auth.c_str());
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, body, static_cast<int>(strlen(body)));
  const esp_err_t result = esp_http_client_perform(client);
  const int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);
  if (result != ESP_OK || status < 200 || status >= 300) {
    ESP_LOGW(TAG, "Home Assistant media command failed for %s (status=%d, error=%s)",
             entity_id, status, esp_err_to_name(result));
    return false;
  }
  return true;
#endif
}

bool set_home_assistant_media_volume(const char *entity_id, float volume) {
  if (entity_id == nullptr || entity_id[0] == '\0' ||
      home_assistant_url.empty() || home_assistant_token.empty()) {
    ESP_LOGW(TAG, "Cannot set media volume: Home Assistant REST API is not configured");
    return false;
  }
  const char *dot = strchr(entity_id, '.');
  if (dot == nullptr || dot == entity_id ||
      std::string(entity_id, static_cast<size_t>(dot - entity_id)) != "media_player") {
    ESP_LOGW(TAG, "Cannot set volume for non-media-player entity: %s", entity_id);
    return false;
  }
  volume = std::max(0.0f, std::min(1.0f, volume));
  char queued_body[192];
  snprintf(queued_body, sizeof(queued_body),
           "{\"entity_id\":\"%s\",\"volume_level\":%.2f}", entity_id,
           static_cast<double>(volume));
  return enqueue_ha_service_post("/api/services/media_player/volume_set",
                                 queued_body, 5000,
                                 "media volume " + std::string(entity_id));

#if 0
  std::string url = home_assistant_url;
  esp_http_client_config_t config = {};
  config.url = url.c_str();
  config.method = HTTP_METHOD_POST;
  config.timeout_ms = 5000;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == nullptr) {
    ESP_LOGW(TAG, "Unable to initialize media volume client");
    return false;
  }
  const std::string auth = "Bearer " + home_assistant_token;
  char body[192];
  snprintf(body, sizeof(body),
           "{\"entity_id\":\"%s\",\"volume_level\":%.2f}", entity_id,
           static_cast<double>(volume));
  esp_http_client_set_header(client, "Authorization", auth.c_str());
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, body, static_cast<int>(strlen(body)));
  const esp_err_t result = esp_http_client_perform(client);
  const int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);
  if (result != ESP_OK || status < 200 || status >= 300) {
    ESP_LOGW(TAG, "Media volume request failed for %s (status=%d, error=%s)",
             entity_id, status, esp_err_to_name(result));
    return false;
  }
  return true;
#endif
}

bool set_home_assistant_media_mute(const char *entity_id, bool muted) {
  if (entity_id == nullptr || entity_id[0] == '\0' ||
      home_assistant_url.empty() || home_assistant_token.empty()) {
    ESP_LOGW(TAG, "Cannot set media mute: Home Assistant REST API is not configured");
    return false;
  }
  const char *dot = strchr(entity_id, '.');
  if (dot == nullptr || dot == entity_id ||
      std::string(entity_id, static_cast<size_t>(dot - entity_id)) != "media_player") {
    ESP_LOGW(TAG, "Cannot mute non-media-player entity: %s", entity_id);
    return false;
  }
  char queued_body[192];
  snprintf(queued_body, sizeof(queued_body),
           "{\"entity_id\":\"%s\",\"is_volume_muted\":%s}", entity_id,
           muted ? "true" : "false");
  return enqueue_ha_service_post("/api/services/media_player/volume_mute",
                                 queued_body, 5000,
                                 "media mute " + std::string(entity_id));

#if 0
  std::string url = home_assistant_url;
  esp_http_client_config_t config = {};
  config.url = url.c_str();
  config.method = HTTP_METHOD_POST;
  config.timeout_ms = 5000;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == nullptr) {
    ESP_LOGW(TAG, "Unable to initialize media mute client");
    return false;
  }
  const std::string auth = "Bearer " + home_assistant_token;
  char body[192];
  snprintf(body, sizeof(body),
           "{\"entity_id\":\"%s\",\"is_volume_muted\":%s}", entity_id,
           muted ? "true" : "false");
  esp_http_client_set_header(client, "Authorization", auth.c_str());
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, body, static_cast<int>(strlen(body)));
  const esp_err_t result = esp_http_client_perform(client);
  const int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);
  if (result != ESP_OK || status < 200 || status >= 300) {
    ESP_LOGW(TAG, "Media mute request failed for %s (status=%d, error=%s)",
             entity_id, status, esp_err_to_name(result));
    return false;
  }
  return true;
#endif
}

bool set_home_assistant_media_position(const char *entity_id, float position) {
  if (entity_id == nullptr || entity_id[0] == '\0' ||
      home_assistant_url.empty() || home_assistant_token.empty()) {
    ESP_LOGW(TAG, "Cannot seek media player: Home Assistant REST API is not configured");
    return false;
  }
  const char *dot = strchr(entity_id, '.');
  if (dot == nullptr || dot == entity_id ||
      std::string(entity_id, static_cast<size_t>(dot - entity_id)) != "media_player") {
    ESP_LOGW(TAG, "Cannot seek non-media-player entity: %s", entity_id);
    return false;
  }
  position = std::max(0.0f, position);
  char queued_body[192];
  snprintf(queued_body, sizeof(queued_body),
           "{\"entity_id\":\"%s\",\"seek_position\":%.1f}", entity_id,
           static_cast<double>(position));
  return enqueue_ha_service_post("/api/services/media_player/media_seek",
                                 queued_body, 5000,
                                 "media seek " + std::string(entity_id));

#if 0
  std::string url = home_assistant_url;
  esp_http_client_config_t config = {};
  config.url = url.c_str();
  config.method = HTTP_METHOD_POST;
  config.timeout_ms = 5000;
  RestResponse response;
  config.event_handler = ha_state_http_event_handler;
  config.user_data = &response;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == nullptr) {
    ESP_LOGW(TAG, "Unable to initialize media seek client");
    return false;
  }
  const std::string auth = "Bearer " + home_assistant_token;
  char body[192];
  snprintf(body, sizeof(body),
           "{\"entity_id\":\"%s\",\"seek_position\":%.1f}", entity_id,
           static_cast<double>(position));
  esp_http_client_set_header(client, "Authorization", auth.c_str());
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, body, static_cast<int>(strlen(body)));
  const esp_err_t result = esp_http_client_perform(client);
  const int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);
  if (result != ESP_OK || status < 200 || status >= 300) {
    ESP_LOGW(TAG,
             "Media seek request failed for %s (status=%d, error=%s, response=%.*s)",
             entity_id, status, esp_err_to_name(result),
             static_cast<int>(response.size), response.data ? response.data : "");
    return false;
  }
  return true;
#endif
}

bool set_home_assistant_light_brightness(const char *entity_id, int brightness_pct) {
  if (entity_id == nullptr || entity_id[0] == '\0' ||
      home_assistant_url.empty() || home_assistant_token.empty()) {
    ESP_LOGW(TAG, "Cannot set brightness: Home Assistant REST API is not configured");
    return false;
  }
  const char *dot = strchr(entity_id, '.');
  if (dot == nullptr || dot == entity_id ||
      std::string(entity_id, static_cast<size_t>(dot - entity_id)) != "light") {
    ESP_LOGW(TAG, "Cannot set brightness for non-light entity: %s", entity_id);
    return false;
  }
  brightness_pct = std::max(0, std::min(100, brightness_pct));
  char queued_body[160];
  snprintf(queued_body, sizeof(queued_body),
           "{\"entity_id\":\"%s\",\"brightness_pct\":%d}",
           entity_id, brightness_pct);
  return enqueue_ha_service_post("/api/services/light/turn_on",
                                 queued_body, 5000,
                                 "light brightness " + std::string(entity_id));

#if 0
  std::string url = home_assistant_url;

  esp_http_client_config_t config = {};
  config.url = url.c_str();
  config.method = HTTP_METHOD_POST;
  config.timeout_ms = 5000;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == nullptr) {
    ESP_LOGW(TAG, "Unable to initialize Home Assistant brightness client");
    return false;
  }
  const std::string auth = "Bearer " + home_assistant_token;
  char body[160];
  snprintf(body, sizeof(body), "{\"entity_id\":\"%s\",\"brightness_pct\":%d}",
           entity_id, brightness_pct);
  esp_http_client_set_header(client, "Authorization", auth.c_str());
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, body, static_cast<int>(strlen(body)));
  const esp_err_t result = esp_http_client_perform(client);
  const int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);
  if (result != ESP_OK || status < 200 || status >= 300) {
    ESP_LOGW(TAG, "Home Assistant brightness failed for %s (status=%d, error=%s)",
             entity_id, status, esp_err_to_name(result));
    return false;
  }
  return true;
#endif
}

static bool call_light_turn_on(const char *entity_id, const char *extra_json) {
  if (entity_id == nullptr || entity_id[0] == '\0' ||
      home_assistant_url.empty() || home_assistant_token.empty()) {
    ESP_LOGW(TAG, "Cannot control light: Home Assistant REST API is not configured");
    return false;
  }
  const char *dot = strchr(entity_id, '.');
  if (dot == nullptr || dot == entity_id ||
      std::string(entity_id, static_cast<size_t>(dot - entity_id)) != "light") {
    ESP_LOGW(TAG, "Cannot control non-light entity: %s", entity_id);
    return false;
  }
  char queued_body[220];
  snprintf(queued_body, sizeof(queued_body), "{\"entity_id\":\"%s\",%s}",
           entity_id, extra_json);
  return enqueue_ha_service_post("/api/services/light/turn_on",
                                 queued_body, 5000,
                                 "light control " + std::string(entity_id));

#if 0
  std::string url = home_assistant_url;
  esp_http_client_config_t config = {};
  config.url = url.c_str();
  config.method = HTTP_METHOD_POST;
  config.timeout_ms = 5000;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == nullptr) return false;
  const std::string auth = "Bearer " + home_assistant_token;
  char body[220];
  snprintf(body, sizeof(body), "{\"entity_id\":\"%s\",%s}", entity_id, extra_json);
  esp_http_client_set_header(client, "Authorization", auth.c_str());
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, body, static_cast<int>(strlen(body)));
  const esp_err_t result = esp_http_client_perform(client);
  const int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);
  if (result != ESP_OK || status < 200 || status >= 300) {
    ESP_LOGW(TAG, "Home Assistant light control failed for %s (status=%d, error=%s)",
             entity_id, status, esp_err_to_name(result));
    return false;
  }
  return true;
#endif
}

bool set_home_assistant_light_color_temp(const char *entity_id, int kelvin) {
  kelvin = std::max(2000, std::min(6500, kelvin));
  char extra[64];
  snprintf(extra, sizeof(extra), "\"color_temp_kelvin\":%d", kelvin);
  return call_light_turn_on(entity_id, extra);
}

bool set_home_assistant_light_rgb(const char *entity_id, int red, int green, int blue) {
  red = std::max(0, std::min(255, red));
  green = std::max(0, std::min(255, green));
  blue = std::max(0, std::min(255, blue));
  char extra[96];
  snprintf(extra, sizeof(extra), "\"rgb_color\":[%d,%d,%d]", red, green, blue);
  return call_light_turn_on(entity_id, extra);
}

bool set_home_assistant_light_effect(const char *entity_id, const char *effect) {
  if (effect == nullptr || effect[0] == '\0' ||
      std::strchr(effect, '"') != nullptr || std::strchr(effect, '\\') != nullptr) {
    ESP_LOGW(TAG, "Cannot set invalid WLED effect");
    return false;
  }
  char extra[192];
  snprintf(extra, sizeof(extra), "\"effect\":\"%s\"", effect);
  return call_light_turn_on(entity_id, extra);
}

namespace {

struct LightPopupContext {
  char entity_id[128];
  lv_obj_t *overlay = nullptr;
  lv_obj_t *brightness = nullptr;
  lv_obj_t *color_temp = nullptr;
  lv_obj_t *red = nullptr;
  lv_obj_t *green = nullptr;
  lv_obj_t *blue = nullptr;
};

void close_light_popup(lv_event_t *e) {
  auto *context = static_cast<LightPopupContext *>(lv_event_get_user_data(e));
  if (context && context->overlay) {
    lv_obj_del(context->overlay);
  }
}

void light_popup_brightness_cb(lv_event_t *e) {
  if (lv_event_get_code(e) != LV_EVENT_RELEASED) return;
  auto *context = static_cast<LightPopupContext *>(lv_event_get_user_data(e));
  if (!context || !context->brightness) return;
  const int value = lv_slider_get_value(context->brightness);
  if (!set_home_assistant_light_brightness(context->entity_id, value)) {
    lv_slider_set_value(context->brightness, 100, LV_ANIM_OFF);
  }
}

void light_popup_color_cb(lv_event_t *e) {
  if (lv_event_get_code(e) != LV_EVENT_RELEASED) return;
  auto *context = static_cast<LightPopupContext *>(lv_event_get_user_data(e));
  lv_obj_t *slider = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
  if (!context || !slider) return;
  bool ok = true;
  if (slider == context->color_temp) {
    ok = set_home_assistant_light_color_temp(
        context->entity_id, lv_slider_get_value(slider));
  } else if (slider == context->red || slider == context->green || slider == context->blue) {
    ok = set_home_assistant_light_rgb(
        context->entity_id, lv_slider_get_value(context->red),
        lv_slider_get_value(context->green), lv_slider_get_value(context->blue));
  }
  if (!ok) ESP_LOGW(TAG, "Light popup control request was rejected");
}

void light_popup_power_cb(lv_event_t *e) {
  auto *context = static_cast<LightPopupContext *>(lv_event_get_user_data(e));
  lv_obj_t *button = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
  lv_obj_t *label = button ? lv_obj_get_child(button, 0) : nullptr;
  if (!context || !label) return;
  const bool turn_on = std::strcmp(lv_label_get_text(label), "On") == 0;
  toggle_home_assistant_entity(context->entity_id, turn_on);
}

}  // namespace

void show_light_popup(const char *entity_id, const char *title) {
  if (entity_id == nullptr || entity_id[0] == '\0') return;
  lv_obj_t *overlay = lv_obj_create(lv_layer_top());
  lv_obj_set_size(overlay, LV_PCT(100), LV_PCT(100));
  lv_obj_set_style_bg_color(overlay, lv_color_make(0, 0, 0), 0);
  lv_obj_set_style_bg_opa(overlay, LV_OPA_70, 0);
  lv_obj_set_style_border_width(overlay, 0, 0);
  lv_obj_clear_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *panel = lv_obj_create(overlay);
  lv_obj_set_size(panel, LV_PCT(84), 300);
  lv_obj_set_style_bg_color(panel, lv_color_make(0x2A, 0x2A, 0x2A), 0);
  lv_obj_set_style_radius(panel, 12, 0);
  lv_obj_set_style_border_width(panel, 0, 0);
  lv_obj_align(panel, LV_ALIGN_CENTER, 0, 0);

  lv_obj_t *heading = lv_label_create(panel);
  lv_label_set_text(heading, (title && title[0]) ? title : entity_id);
  lv_obj_set_style_text_color(heading, lv_color_white(), 0);
  lv_obj_set_style_text_font(heading, ui_font_for_size(16), 0);
  lv_obj_align(heading, LV_ALIGN_TOP_LEFT, 8, 8);

  auto *context = new LightPopupContext{};
  std::strncpy(context->entity_id, entity_id, sizeof(context->entity_id) - 1);
  context->entity_id[sizeof(context->entity_id) - 1] = '\0';
  context->overlay = overlay;

  lv_obj_t *slider = lv_slider_create(panel);
  context->brightness = slider;
  lv_obj_t *brightness_label = lv_label_create(panel);
  lv_label_set_text(brightness_label, "Brightness");
  lv_obj_set_style_text_color(brightness_label, lv_color_white(), 0);
  lv_obj_align(brightness_label, LV_ALIGN_TOP_LEFT, 10, 42);
  lv_obj_set_size(slider, LV_PCT(62), 14);
  lv_slider_set_range(slider, 1, 100);
  lv_slider_set_value(slider, 100, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(slider, lv_color_make(0x3B, 0x82, 0xF6),
                            LV_PART_INDICATOR);
  lv_obj_align(slider, LV_ALIGN_TOP_RIGHT, -10, 44);
  lv_obj_add_event_cb(slider, light_popup_brightness_cb, LV_EVENT_RELEASED, context);

  context->color_temp = lv_slider_create(panel);
  lv_obj_t *temperature_label = lv_label_create(panel);
  lv_label_set_text(temperature_label, "Color temperature");
  lv_obj_set_style_text_color(temperature_label, lv_color_white(), 0);
  lv_obj_align(temperature_label, LV_ALIGN_TOP_LEFT, 10, 68);
  lv_obj_set_size(context->color_temp, LV_PCT(62), 14);
  lv_slider_set_range(context->color_temp, 2000, 6500);
  lv_slider_set_value(context->color_temp, 4000, LV_ANIM_OFF);
  lv_obj_align(context->color_temp, LV_ALIGN_TOP_RIGHT, -10, 72);
  lv_obj_add_event_cb(context->color_temp, light_popup_color_cb, LV_EVENT_RELEASED, context);
  register_ha_light_popup(entity_id, overlay, context->brightness, context->color_temp,
                          context->red, context->green, context->blue);

  lv_obj_t *colors[] = {
      context->red = lv_slider_create(panel),
      context->green = lv_slider_create(panel),
      context->blue = lv_slider_create(panel)};
  const lv_color_t color_values[] = {
      lv_color_make(0xEF, 0x44, 0x44), lv_color_make(0x22, 0xC5, 0x5E),
      lv_color_make(0x3B, 0x82, 0xF6)};
  const char *color_labels[] = {"Red", "Green", "Blue"};
  for (int i = 0; i < 3; ++i) {
    lv_obj_t *color_label = lv_label_create(panel);
    lv_label_set_text(color_label, color_labels[i]);
    lv_obj_set_style_text_color(color_label, lv_color_white(), 0);
    lv_obj_align(color_label, LV_ALIGN_TOP_LEFT, 10, 88 + i * 28);
    lv_obj_set_size(colors[i], LV_PCT(62), 12);
    lv_slider_set_range(colors[i], 0, 255);
    lv_slider_set_value(colors[i], i == 0 ? 255 : 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(colors[i], color_values[i], LV_PART_INDICATOR);
    lv_obj_align(colors[i], LV_ALIGN_TOP_RIGHT, -10, 94 + i * 28);
    lv_obj_add_event_cb(colors[i], light_popup_color_cb, LV_EVENT_RELEASED, context);
  }

  const char *power_labels[] = {"On", "Off"};
  for (int i = 0; i < 2; ++i) {
    lv_obj_t *power = lv_button_create(panel);
    lv_obj_set_size(power, 64, 30);
    lv_obj_align(power, LV_ALIGN_BOTTOM_LEFT, 16 + i * 72, -8);
    lv_obj_t *power_label = lv_label_create(power);
    lv_label_set_text(power_label, power_labels[i]);
    lv_obj_set_style_text_color(power_label, lv_color_white(), 0);
    lv_obj_align(power_label, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_event_cb(power, light_popup_power_cb, LV_EVENT_CLICKED, context);
  }

  lv_obj_t *close = lv_button_create(panel);
  lv_obj_set_size(close, 72, 30);
  lv_obj_align(close, LV_ALIGN_BOTTOM_RIGHT, -16, -8);
  lv_obj_t *close_label = lv_label_create(close);
  lv_label_set_text(close_label, "Close");
  lv_obj_set_style_text_color(close_label, lv_color_white(), 0);
  lv_obj_align(close_label, LV_ALIGN_CENTER, 0, 0);
  lv_obj_add_event_cb(close, close_light_popup, LV_EVENT_CLICKED, context);
  lv_obj_add_event_cb(overlay, [](lv_event_t *e) {
    if (lv_event_get_code(e) == LV_EVENT_DELETE) {
      auto *context = static_cast<LightPopupContext *>(lv_event_get_user_data(e));
      unregister_ha_light_popup(context ? context->overlay : nullptr);
      delete context;
    }
  }, LV_EVENT_DELETE, context);
}

// ── JSON reader ───────────────────────────────────────────────────────────────

std::vector<TileData> read_tile_grid_for_lvgl(int folder_id) {
  std::vector<TileData> result(35);
  // Fill default grid positions
  for (int i = 0; i < 35; i++) {
    result[i].geometry.col = i % 7;
    result[i].geometry.row = i / 7;
  }

  if (!esphome::spiffs::ensure_mounted()) return result;
  char path[80];
  snprintf(path, sizeof(path), "/spiffs/t_f%d.json", folder_id);
  FILE *f = fopen(path, "rb");
  if (!f) return result;

  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  rewind(f);
  if (sz <= 0 || sz > 65536) { fclose(f); return result; }

  std::string raw(static_cast<size_t>(sz), '\0');
  fread(&raw[0], 1, static_cast<size_t>(sz), f);
  fclose(f);

  JsonDocument doc;
  if (deserializeJson(doc, raw)) return result;

  JsonArray arr;
  if (doc.is<JsonArray>())                arr = doc.as<JsonArray>();
  else if (doc["tiles"].is<JsonArray>())  arr = doc["tiles"].as<JsonArray>();
  else return result;

  auto infer_wled_companion = [](const std::string &light_entity,
                                 const char *domain,
                                 const char *role) {
    if (light_entity.rfind("light.", 0) != 0) return std::string();
    const std::string object_id = light_entity.substr(6);
    if (object_id.empty()) return std::string();
    size_t digit_start = object_id.size();
    while (digit_start > 0 &&
           std::isdigit(static_cast<unsigned char>(object_id[digit_start - 1]))) {
      --digit_start;
    }
    std::string stem = object_id;
    std::string numeric_suffix;
    if (digit_start > 0 && digit_start < object_id.size() &&
        object_id[digit_start - 1] == '_') {
      stem = object_id.substr(0, digit_start - 1);
      numeric_suffix = object_id.substr(digit_start - 1);
    }
    return std::string(domain) + "." + stem + "_" + role + numeric_suffix;
  };

  int idx = 0;
  for (JsonObject t : arr) {
    if (idx >= 35) break;
    TileData &d = result[idx];
    d.type              = t["type"]             | 0;
    d.geometry.col      = t["col"]              | (idx % 7);
    d.geometry.row      = t["row"]              | (idx / 7);
    d.geometry.span_w   = std::max(1, (int)(t["span_w"] | 1));
    d.geometry.span_h   = std::max(1, (int)(t["span_h"] | 1));
    d.bg_color          = t["bg_color"]         | 0u;
    d.icon_name         = t["icon_name"]        | "";
    d.title             = t["title"]            | "";
    const char *legacy_entity = t["sensor_entity"] | "";
    switch (d.type) {
      case TILE_SWITCH:  legacy_entity = t["switch_entity"] | ""; break;
      case TILE_WEATHER: legacy_entity = t["weather_entity"] | ""; break;
      case TILE_ENERGY:  legacy_entity = t["energy_entity"] | ""; break;
      case TILE_MEDIA:   legacy_entity = t["media_entity"] | ""; break;
      case TILE_CLIMATE: legacy_entity = t["climate_entity"] | ""; break;
      case TILE_CAMERA:  legacy_entity = t["camera_entity"] | ""; break;
      case TILE_COVER:   legacy_entity = t["cover_entity"] | ""; break;
      case TILE_WLED:    legacy_entity = t["wled_entity"] | ""; break;
      default: break;
    }
    d.entity_id         = t["entity_id"] | legacy_entity;
    if (d.type == TILE_CLIMATE && d.entity_id.rfind("climate.", 0) == 0) {
      const std::string candidate =
          "sensor." + d.entity_id.substr(8) + "_battery";
      d.climate_battery_entity = candidate;
    }
    d.wled_preset_entity = t["wled_preset_entity"] | "";
    d.wled_restart_entity = t["wled_restart_entity"] | "";
    if (d.type == TILE_WLED && !d.entity_id.empty()) {
      if (d.wled_preset_entity.empty()) {
        d.wled_preset_entity =
            infer_wled_companion(d.entity_id, "select", "preset");
      }
      if (d.wled_restart_entity.empty()) {
        d.wled_restart_entity =
            infer_wled_companion(d.entity_id, "button", "restart");
      }
    }
    d.sensor_unit       = t["sensor_unit"]      | "";
    d.sensor_decimals   = t["sensor_decimals"]  | -1;
    d.sensor_value_font = t["sensor_value_font"] | 0;
    d.sensor_value_y_offset = t["sensor_value_y_offset"] | 0;
    d.sensor_display_mode = t["sensor_display_mode"] | 0;
    d.sensor_gauge_min  = t["sensor_gauge_min"] | 0.0f;
    d.sensor_gauge_max  = t["sensor_gauge_max"] | 100.0f;
    d.switch_style      = t["switch_style"]     | 0;
    d.scene_alias       = t["scene_alias"]      | "";
    d.animation_file    = t["animation_file"]   | "";
    d.gallery_source    = t["gallery_source"]   | 0;
    d.gallery_path      = t["gallery_path"]     | "";
    d.gallery_media_folder = t["gallery_media_folder"] | "";
    d.gallery_interval  = t["gallery_interval"] | 10;
    d.text_value        = t["text_value"]       | "";
    d.text_value_font   = t["text_value_font"]  | 0;
    if (t["navigate_target"].is<const char *>()) {
      d.navigate_target = atoi(t["navigate_target"].as<const char *>());
    } else {
      d.navigate_target = t["navigate_target"] | 0;
    }
    d.clock_flags = t["clock_flags"] | -1;
    if (d.clock_flags < 0) d.clock_flags = t["sensor_decimals"] | 1;
    auto read_clock_flag = [&t](const char *key, bool fallback) {
      auto value = t[key];
      if (value.is<const char *>()) {
        const char *text = value.as<const char *>();
        return std::strcmp(text, "1") == 0 || std::strcmp(text, "true") == 0;
      }
      if (value.is<bool>()) return value.as<bool>();
      if (value.is<int>()) return value.as<int>() != 0;
      return fallback;
    };
    if (!t["clock_show_time"].isNull() || !t["clock_show_date"].isNull()) {
      const bool show_time = read_clock_flag("clock_show_time", (d.clock_flags & 1) != 0);
      const bool show_date = read_clock_flag("clock_show_date", (d.clock_flags & 2) != 0);
      d.clock_flags = (show_time ? 1 : 0) | (show_date ? 2 : 0);
      if (d.clock_flags == 0) d.clock_flags = 1;
    }
    d.clock_time_format = t["clock_time_format"]| 0;
    d.clock_date_format = t["clock_date_format"]| 0;
    d.clock_show_weekday = t["clock_show_weekday"].is<const char *>()
        ? (std::strcmp(t["clock_show_weekday"] | "0", "1") == 0)
        : (t["clock_show_weekday"] | false);
    d.clock_shadow = t["clock_shadow"].is<const char *>()
        ? (std::strcmp(t["clock_shadow"] | "0", "1") == 0)
        : (t["clock_shadow"] | false);
    d.clock_show_battery = t["clock_show_battery"].is<const char *>()
        ? (std::strcmp(t["clock_show_battery"] | "0", "1") == 0)
        : (t["clock_show_battery"] | false);
    d.clock_time_alignment = t["clock_time_alignment"] | 1;
    d.clock_date_alignment = t["clock_date_alignment"] | 1;
    d.key_code          = t["key_code"]         | 40;
    d.key_modifier      = t["key_modifier"]     | 20;
    d.popup_open_mode   = t["popup_open_mode"]  | 1;
    idx++;
  }
  return result;
}

// ── Forward declarations from per-type files ──────────────────────────────────

void tile_widget_build_sensor(lv_obj_t *parent, const TileData &tile);
void tile_widget_build_clock(lv_obj_t *parent, const TileData &tile);
void tile_widget_build_switch(lv_obj_t *parent, const TileData &tile);
void tile_widget_build_navigate(lv_obj_t *parent, const TileData &tile, int folder_id);
void tile_widget_build_scene(lv_obj_t *parent, const TileData &tile);
void tile_widget_build_weather(lv_obj_t *parent, const TileData &tile);
void tile_widget_build_energy(lv_obj_t *parent, const TileData &tile);
void tile_widget_build_media(lv_obj_t *parent, const TileData &tile);
void tile_widget_build_text(lv_obj_t *parent, const TileData &tile);
void tile_widget_build_climate(lv_obj_t *parent, const TileData &tile, const GridGeometry &geo);
void tile_widget_build_camera(lv_obj_t *parent, const TileData &tile);
void tile_widget_build_settings(lv_obj_t *parent, const TileData &tile);
void tile_widget_build_dart(lv_obj_t *parent, const TileData &tile);
void tile_widget_build_wled(lv_obj_t *parent, const TileData &tile);
void tile_widget_build_gallery(lv_obj_t *parent, const TileData &tile);


// ── Shared helper: create a label with given text, colour, font size ──────────

lv_obj_t *lvgl_tile_make_label(lv_obj_t *parent, const char *text,
                                lv_color_t color, int font_size,
                                lv_align_t align = LV_ALIGN_CENTER) {
  lv_obj_t *lbl = lv_label_create(parent);
  lv_label_set_text(lbl, text ? text : "");
  lv_obj_set_style_text_color(lbl, color, 0);
  lv_obj_set_style_text_font(lbl, ui_font_for_size(static_cast<uint8_t>(font_size)), 0);
  lv_obj_align(lbl, align, 0, 0);
  lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
  lv_obj_set_width(lbl, LV_PCT(90));
  return lbl;
}

// ── Resolve tile background colour ────────────────────────────────────────────

static lv_color_t tile_bg_color(const TileData &tile) {
  uint32_t rgb = tile.bg_color & 0xFFFFFF;
  if (rgb == 0) {
    // Per-type defaults (matching admin.css preview defaults)
    switch (tile.type) {
      case TILE_SENSOR:   rgb = 0x1E3A5F; break;
      case TILE_SWITCH:   rgb = 0x2E4A1E; break;
      case TILE_SCENE:    rgb = 0x3A2E1E; break;
      case TILE_CLOCK:    rgb = 0x1A1A2E; break;
      case TILE_WEATHER:  rgb = 0x1A3A4A; break;
      case TILE_ENERGY:   rgb = 0x3A2A0A; break;
      case TILE_MEDIA:    rgb = 0x2A1A3A; break;
      case TILE_NAVIGATE: rgb = 0x1A2A3A; break;
      case TILE_CLIMATE:  rgb = 0x2A1A1A; break;
      case TILE_DART:     rgb = 0x3A1E24; break;
      case TILE_WLED:     rgb = 0x202E3A; break;
      case TILE_GALLERY:  rgb = 0x1A1A1A; break;
      default:            rgb = 0x353535; break;
    }

  }
  return lv_color_make((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF);
}

static std::string tile_icon_name(const TileData &tile) {
  if (isMdiIconDisabled(tile.icon_name)) return {};
  std::string icon = normalizeMdiIconName(tile.icon_name);
  if (!icon.empty()) return icon;
  switch (tile.type) {
    case TILE_SENSOR:   return "thermometer";
    case TILE_SWITCH:   return "lightbulb";
    case TILE_SCENE:    return "play-circle";
    case TILE_NAVIGATE: return "folder";
    case TILE_CLOCK:    return "clock-outline";
    case TILE_WEATHER:  return "weather-partly-cloudy";
    case TILE_ENERGY:   return "flash";
    case TILE_MEDIA:    return "television";
    case TILE_CLIMATE:  return "thermostat";
    case TILE_CAMERA:   return "video";
    case TILE_COVER:    return "window-shutter";
    case TILE_SETTINGS: return "cog";
    case TILE_BACK:     return "arrow-left";
    case TILE_ANIMATE:  return "animation-outline";
    case TILE_WLED:     return "led-strip-variant";
    default:            return {};
  }
}

// ── Build one tile object ─────────────────────────────────────────────────────

static void tile_click_cb(lv_event_t *e) {
  // Navigate to a folder when a NAVIGATE tile is clicked.
  // We store the target folder_id in user_data.
  int target = (int)(intptr_t)lv_event_get_user_data(e);
  if (g_tiles_renderer && target >= 0) {
    g_tiles_renderer->show_folder(target);
  }
}

void TilesLvglRenderer::build_tile(lv_obj_t *page, const TileData &tile) {
  if (tile.type == TILE_EMPTY) return;

  // Clamp layout
  int col    = std::max(0, std::min(tile.geometry.col,    geo_.cols - 1));
  int row    = std::max(0, std::min(tile.geometry.row,    geo_.rows - 1));
  int span_w = std::max(1, std::min(tile.geometry.span_w, geo_.cols - col));
  int span_h = std::max(1, std::min(tile.geometry.span_h, geo_.rows - row));
  for (int r = row; r < row + span_h; ++r)
    for (int c = col; c < col + span_w; ++c)
      if (occupied_[r][c]) return;
  for (int r = row; r < row + span_h; ++r)
    for (int c = col; c < col + span_w; ++c)
      occupied_[r][c] = true;

  int x = geo_.cell_x(col);
  int y = geo_.cell_y(row);
  int w = geo_.tile_w(span_w);
  int h = geo_.tile_h(span_h);

  // Outer tile container
  lv_obj_t *tile_obj = lv_button_create(page);
  lv_obj_set_pos(tile_obj, x, y);
  lv_obj_set_size(tile_obj, w, h);
  lv_obj_set_style_radius(tile_obj, 12, 0);
  lv_obj_set_style_bg_color(tile_obj, tile_bg_color(tile), 0);
  const lv_color32_t base = lv_color_to_32(tile_bg_color(tile), LV_OPA_COVER);
  const lv_color_t pressed = lv_color_make(
      static_cast<uint8_t>(std::min<int>(255, base.red + 16)),
      static_cast<uint8_t>(std::min<int>(255, base.green + 16)),
      static_cast<uint8_t>(std::min<int>(255, base.blue + 16)));
  lv_obj_set_style_bg_color(tile_obj, pressed, LV_STATE_PRESSED);
  lv_obj_set_style_bg_opa(tile_obj, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(tile_obj, 0, 0);
  lv_obj_set_style_shadow_width(tile_obj, 0, 0);
  lv_obj_set_style_pad_all(tile_obj, 8, 0);
  lv_obj_set_style_clip_corner(tile_obj, true, 0);
  lv_obj_clear_flag(tile_obj, LV_OBJ_FLAG_SCROLLABLE);

  // Make navigate tiles clickable
  if (tile.type == TILE_NAVIGATE && tile.navigate_target >= 0) {
    lv_obj_add_flag(tile_obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(tile_obj, tile_click_cb, LV_EVENT_CLICKED,
                        (void *)(intptr_t)tile.navigate_target);
  }

  const bool has_explicit_icon =
      !isMdiIconDisabled(tile.icon_name) &&
      !normalizeMdiIconName(tile.icon_name).empty();
  const std::string configured_icon = tile_icon_name(tile);
  // Weather owns its icon placement so the generic tile icon does not
  // overlap the provider title rendered by tile_widget_build_weather().
  if (!configured_icon.empty() && tile.type != TILE_WEATHER) {
    const std::string icon_char = getMdiChar(configured_icon);
    if (!icon_char.empty()) {
      lv_obj_t *icon = lv_label_create(tile_obj);
      lv_label_set_text(icon, icon_char.c_str());
      lv_obj_set_style_text_color(icon, lv_color_white(), 0);
      lv_obj_set_style_text_font(icon, FONT_MDI_ICONS, 0);
      lv_obj_align(icon, LV_ALIGN_TOP_RIGHT, 0, 0);
      if (!has_explicit_icon && tile.type != TILE_ENERGY &&
          !tile.entity_id.empty())
        register_ha_entity_icon(tile.entity_id, icon);
    }
  }

  // Delegate to per-type widget builders
  switch (tile.type) {
    case TILE_SENSOR:
      tile_widget_build_sensor(tile_obj, tile); break;
    case TILE_ENERGY:   tile_widget_build_energy(tile_obj, tile); break;
    case TILE_CLOCK:    tile_widget_build_clock(tile_obj, tile);  break;
    case TILE_SWITCH:   tile_widget_build_switch(tile_obj, tile); break;
    case TILE_NAVIGATE: tile_widget_build_navigate(tile_obj, tile, tile.navigate_target); break;
    case TILE_SCENE:    tile_widget_build_scene(tile_obj, tile);  break;
    case TILE_WEATHER:  tile_widget_build_weather(tile_obj, tile); break;
    case TILE_MEDIA:    tile_widget_build_media(tile_obj, tile);  break;
    case TILE_TEXT:     tile_widget_build_text(tile_obj, tile);   break;
    case TILE_CLIMATE:  tile_widget_build_climate(tile_obj, tile, geo_); break;
    case TILE_CAMERA:   tile_widget_build_camera(tile_obj, tile);  break;
    case TILE_SETTINGS: tile_widget_build_settings(tile_obj, tile); break;
    case TILE_DART:     tile_widget_build_dart(tile_obj, tile); break;
    case TILE_WLED:     tile_widget_build_wled(tile_obj, tile); break;
    case TILE_GALLERY:  tile_widget_build_gallery(tile_obj, tile); break;
    case TILE_COVER:
    case TILE_ANIMATE:
      {
        const std::string icon = configured_icon;
        const std::string label = tile.title.empty()
          ? (tile.type == TILE_CAMERA ? "Camera" :
             tile.type == TILE_COVER ? "Cover" : "Animation")
          : tile.title;
        lv_obj_t *value = lv_label_create(tile_obj);
        lv_label_set_text(value, label.c_str());
        lv_obj_set_style_text_color(value, lv_color_white(), 0);
        lv_obj_set_style_text_font(value, ui_font_for_size(20), 0);
        lv_obj_set_style_text_align(value, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(value, LV_PCT(100));
        lv_obj_align(value, LV_ALIGN_BOTTOM_MID, 0, 0);
        (void)icon;
      }
      break;
    case TILE_BACK:
      {
        lv_obj_t *lbl = lv_label_create(tile_obj);
        const char *fallback = tile.type == TILE_BACK ? "Back" : "Settings";
        lv_label_set_text(lbl, tile.title.empty() ? fallback : tile.title.c_str());
        lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
        lv_obj_set_style_text_font(lbl, ui_font_for_size(20), 0);
        lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
        if (tile.type == TILE_BACK) {
          lv_obj_add_flag(tile_obj, LV_OBJ_FLAG_CLICKABLE);
          lv_obj_add_event_cb(tile_obj, tile_click_cb, LV_EVENT_CLICKED,
                              (void *)(intptr_t)0);
        }
      }
      break;
    default:
      // Unknown type: show type number as text
      {
        char buf[32]; snprintf(buf, sizeof(buf), "Type %d", tile.type);
        lv_obj_t *lbl = lv_label_create(tile_obj);
        lv_label_set_text(lbl, buf);
        lv_obj_set_style_text_color(lbl, lv_color_make(180,180,180), 0);
        lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
      }
      break;
  }
}

// ── Build a complete folder page ──────────────────────────────────────────────

void TilesLvglRenderer::build_folder_on_page(int folder_id, lv_obj_t *page,
                                              const std::vector<TileData> &tiles) {
  const int64_t start_us = esp_timer_get_time();
  ESP_LOGI(TAG, "Folder %d rebuild begin: page=%p tiles=%u", folder_id,
           static_cast<void *>(page), static_cast<unsigned>(tiles.size()));

  // Dark background
  lv_obj_set_style_bg_color(page, lv_color_make(0x0A, 0x0A, 0x0A), 0);
  lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
  lv_obj_clear_flag(page, LV_OBJ_FLAG_SCROLLABLE);
  memset(occupied_, 0, sizeof(occupied_));

  for (const auto &tile : tiles) {
    build_tile(page, tile);
  }

  ESP_LOGI(TAG, "Built folder %d with %zu tiles", folder_id,
           std::count_if(tiles.begin(), tiles.end(),
                         [](const TileData &t){ return t.type != TILE_EMPTY; }));
  ESP_LOGI(TAG, "Folder %d build took %lld ms", folder_id,
           static_cast<long long>((esp_timer_get_time() - start_us) / 1000));
  schedule_ha_entity_states_rest_for_folder(folder_id);
}

// ── Page management ───────────────────────────────────────────────────────────

lv_obj_t *TilesLvglRenderer::get_or_create_page(int folder_id) {
  if (active_folder_id_ == folder_id && folder_container_ != nullptr)
    return folder_container_;
  return nullptr;
}

lv_obj_t *TilesLvglRenderer::get_page(int folder_id) const {
  return active_folder_id_ == folder_id ? folder_container_ : nullptr;
}

// ── Public interface ──────────────────────────────────────────────────────────

void TilesLvglRenderer::setup() {
  lv_obj_t *screen = lv_scr_act();
  geo_.screen_w = lv_obj_get_width(screen);
  geo_.screen_h = lv_obj_get_height(screen);
  ESP_LOGI(TAG, "TilesLvglRenderer setup: %dx%d grid %dx%d cell %dx%d",
           geo_.screen_w, geo_.screen_h, geo_.cols, geo_.rows,
           geo_.cell_w(), geo_.cell_h());
  //ha_ws_setup();
  ha_ws_client_set_entity_filter(std::vector<std::string>());
  ha_ws_client_start();
}

void TilesLvglRenderer::refresh_folder(int folder_id) {
  if (folder_id < 0 || folder_id > 9) return;
#ifdef USE_ESP32_VARIANT_ESP32P4
  folder_frame_phase = FolderFramePhase::WAITING_FOR_DATA;
  folder_wait_log_us = esp_timer_get_time() + 10000000;
#endif
  const int64_t refresh_start_us = esp_timer_get_time();
  ha_ws_client_unsubscribe_events();
  ESP_LOGI(TAG, "Refreshing folder %d", folder_id);
  const auto tiles = read_tile_grid_for_lvgl(folder_id);
  lv_obj_t *screen = lv_scr_act();
  lv_obj_t *old_page = folder_container_;
  lv_obj_t *new_page = lv_obj_create(screen);
  lv_obj_set_pos(new_page, 0, 0);
  lv_obj_set_size(new_page, lv_obj_get_width(screen), lv_obj_get_height(screen));
  lv_obj_set_style_bg_color(new_page, lv_color_make(0x0A, 0x0A, 0x0A), 0);
  lv_obj_set_style_bg_opa(new_page, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(new_page, 0, 0);
  lv_obj_set_style_outline_width(new_page, 0, 0);
  lv_obj_set_style_shadow_width(new_page, 0, 0);
  lv_obj_set_style_radius(new_page, 0, 0);
  lv_obj_set_style_pad_all(new_page, 0, 0);
  lv_obj_clear_flag(new_page, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(new_page, LV_OBJ_FLAG_HIDDEN);

  // Forget bindings before building the replacement and before deleting the
  // old container. New widgets register themselves while they are created.
  clear_ha_entity_widgets();
  energy_clear_widgets();
  build_folder_on_page(folder_id, new_page, tiles);
  lv_obj_clear_flag(new_page, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(new_page);
  folder_container_ = new_page;
  active_folder_id_ = folder_id;
  if (old_page != nullptr && lv_obj_is_valid(old_page)) lv_obj_del(old_page);
  ESP_LOGI(TAG, "Folder %d container swapped in %lld ms", folder_id,
           static_cast<long long>((esp_timer_get_time() - refresh_start_us) / 1000));
  // Keep the websocket subscription filter in sync with whatever is
  // currently configured across all folders (cheap: a handful of small
  // SD-card JSON files).
  std::vector<std::string> entities;
  add_ha_entities_on_folder(entities, folder_id);
  std::vector<std::string> energy_statistics;
  for (const auto &tile : tiles) {
    if (tile.type == TILE_ENERGY && !tile.entity_id.empty())
      energy_statistics.push_back(tile.entity_id);
  }
  energy_set_visible_statistics(energy_statistics);
  
  ha_ws_client_set_entity_filter(entities);
  // Drop updates queued for the old LVGL object tree while the folder was
  // rebuilt. The fresh snapshot below repopulates the new widgets.
  ha_ws_client_discard_pending_states();
  energy_on_websocket_reconnected();
  ha_ws_client_subscribe_events();
}

static bool folder_initial_content_ready() {
  if (!initial_pending_entities.empty() || rest_requests_in_flight != 0 ||
      next_rest_entity < pending_rest_entities.size() || !energy_initial_values_ready())
    return false;
  {
    MutexGuard lock(widget_registry_mutex());
    for (const auto &entry : g_sensor_widget_bindings)
      for (const auto &binding : entry.second)
        if (binding.camera_image != nullptr &&
            media_artwork_cache.find(binding.camera_image) == media_artwork_cache.end())
          return false;
  }
  for (const auto &binding : g_gallery_bindings) {
    if ((binding.source == 1 && binding.entity_id.empty()) ||
        (binding.source == 2 && binding.media_folder.empty()))
      continue;
    if (!binding.has_image || media_artwork_cache.find(binding.image) == media_artwork_cache.end())
      return false;
  }
  return true;
}

void TilesLvglRenderer::request_refresh_folder(int folder_id) {
  if (folder_id < 0 || folder_id > 9) return;
  pending_refresh_mask_.fetch_or(static_cast<uint16_t>(1U << folder_id),
                                 std::memory_order_relaxed);
}

void TilesLvglRenderer::process_pending_refreshes() {
  const uint16_t pending = pending_refresh_mask_.exchange(0, std::memory_order_relaxed);
  for (int folder_id = 0; folder_id <= 9; ++folder_id) {
    if ((pending & static_cast<uint16_t>(1U << folder_id)) != 0) {
      ESP_LOGI(TAG, "Processing pending folder %d (mask=0x%04x)", folder_id,
               static_cast<unsigned>(pending));
      refresh_folder(folder_id);
      // Process at most one folder per loop iteration. A folder rebuild can
      // still be substantial even after yielding between individual tiles.
      const uint16_t remaining = pending & static_cast<uint16_t>(
          ~static_cast<uint16_t>(1U << folder_id));
      pending_refresh_mask_.fetch_or(remaining, std::memory_order_relaxed);
      break;
    }
  }
  // WebSocket parsing and LVGL state application are owned by HATiLvgl.
  process_one_ha_entity_state_rest();
  ha_ws_client_loop();
  process_one_ha_camera_frame();
  process_one_gallery_slide();
  if (folder_frame_phase == FolderFramePhase::WAITING_FOR_DATA && folder_initial_content_ready()) {
    folder_frame_phase = FolderFramePhase::WAITING_FOR_DRAW;
    lv_obj_invalidate(folder_container_);
  } else if (folder_frame_phase == FolderFramePhase::WAITING_FOR_DATA &&
             esp_timer_get_time() >= folder_wait_log_us) {
    ESP_LOGW(TAG, "Waiting for initial folder content (states=%u, REST requests=%u, energy=%s)",
             static_cast<unsigned>(initial_pending_entities.size()),
             static_cast<unsigned>(rest_requests_in_flight),
             energy_initial_values_ready() ? "ready" : "pending");
    folder_wait_log_us = esp_timer_get_time() + 30000000;
  }
}

void TilesLvglRenderer::refresh_all() {
  // Defer filesystem access and LVGL construction to loop(), one folder at a
  // time, instead of blocking startup with all folders in one call.
  pending_refresh_mask_.fetch_or(0x03FF, std::memory_order_relaxed);
}

void TilesLvglRenderer::show_folder(int folder_id) {
  if (folder_id < 0 || folder_id > 9) return;
  lv_obj_t *page = get_page(folder_id);
  // The page pointer is the active ESPHome LVGL screen. Queue the rebuild so
  // navigation never performs SPIFFS I/O and widget destruction synchronously
  // from an LVGL event callback.
  request_refresh_folder(folder_id);
  hatilvgl_publish_displayed_folder(folder_id);
  ESP_LOGI(TAG, "%s folder %d", page ? "Refreshing" : "Loading", folder_id);

}

}  // namespace web_admin_local
