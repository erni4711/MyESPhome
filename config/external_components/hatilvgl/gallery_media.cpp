#include "gallery_media.h"
#include "ha_ws_client.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

namespace web_admin_local {
namespace {

static const char *TAG = "gallery_media";
constexpr size_t kSlotCount = 4;
constexpr size_t kMaxContentIdBytes = 1024;
constexpr int64_t kRequestTimeoutUs = 30000000;
constexpr int64_t kResultLifetimeUs = 60000000;

enum class State { FREE, QUEUED, SENT, SUCCESS, ERROR };
struct Request {
  uint32_t token = 0;
  uint32_t websocket_id = 0;
  int64_t timestamp_us = 0;
  State state = State::FREE;
  bool resolve = false;
  bool folders_only = false;
  std::string content_id;
  GalleryMediaString response;
};

Request g_requests[kSlotCount];
uint32_t g_next_token = 0;

SemaphoreHandle_t request_mutex() {
  static SemaphoreHandle_t mutex = xSemaphoreCreateMutex();
  return mutex;
}

void expire_requests(int64_t now) {
  for (auto &request : g_requests) {
    if (request.state == State::FREE) continue;
    if ((request.state == State::QUEUED || request.state == State::SENT) &&
        now - request.timestamp_us >= kRequestTimeoutUs) {
      const bool sent = request.state == State::SENT;
      if (request.websocket_id != 0)
        ha_ws_client_release_request(request.websocket_id);
      request.websocket_id = 0;
      request.state = State::ERROR;
      request.response = sent
                             ? "Home Assistant media response timed out"
                             : "Home Assistant media request was not sent";
      request.timestamp_us = now;
      ESP_LOGW(TAG, "%s", request.response.c_str());
    } else if ((request.state == State::SUCCESS || request.state == State::ERROR) &&
               now - request.timestamp_us >= kResultLifetimeUs) {
      request = {};
    }
  }
}

}  // namespace

uint32_t gallery_media_request(const std::string &content_id, bool resolve,
                               bool folders_only) {
  if (content_id.size() > kMaxContentIdBytes ||
      (!content_id.empty() && content_id.rfind("media-source://", 0) != 0) ||
      (resolve && content_id.empty())) {
    ESP_LOGW(TAG, "Invalid Home Assistant media source ID");
    return 0;
  }
  SemaphoreHandle_t mutex = request_mutex();
  if (mutex == nullptr) {
    ESP_LOGE(TAG, "Unable to allocate media request mutex");
    return 0;
  }
  xSemaphoreTake(mutex, portMAX_DELAY);
  const int64_t now = esp_timer_get_time();
  expire_requests(now);
  uint32_t token = 0;
  for (auto &request : g_requests) {
    if (request.state != State::FREE) continue;
    if (++g_next_token == 0) ++g_next_token;
    request.token = g_next_token;
    request.timestamp_us = now;
    request.state = State::QUEUED;
    request.resolve = resolve;
    request.folders_only = folders_only;
    request.content_id = content_id;
    token = request.token;
    break;
  }
  xSemaphoreGive(mutex);
  if (token == 0) ESP_LOGW(TAG, "Home Assistant media request queue is full");
  return token;
}

GalleryMediaResult gallery_media_poll(uint32_t token, GalleryMediaString &response) {
  SemaphoreHandle_t mutex = request_mutex();
  if (token == 0 || mutex == nullptr) return GalleryMediaResult::NOT_FOUND;
  xSemaphoreTake(mutex, portMAX_DELAY);
  expire_requests(esp_timer_get_time());
  GalleryMediaResult result = GalleryMediaResult::NOT_FOUND;
  for (auto &request : g_requests) {
    if (request.token != token) continue;
    if (request.state == State::SUCCESS || request.state == State::ERROR) {
      result = request.state == State::SUCCESS ? GalleryMediaResult::SUCCESS
                                               : GalleryMediaResult::ERROR;
      response = std::move(request.response);
      request = {};
    } else {
      result = GalleryMediaResult::PENDING;
    }
    break;
  }
  xSemaphoreGive(mutex);
  return result;
}

void gallery_media_cancel(uint32_t token) {
  SemaphoreHandle_t mutex = request_mutex();
  if (token == 0 || mutex == nullptr) return;
  xSemaphoreTake(mutex, portMAX_DELAY);
  for (auto &request : g_requests) {
    if (request.token != token) continue;
    if (request.websocket_id != 0)
      ha_ws_client_release_request(request.websocket_id);
    request = {};
    break;
  }
  xSemaphoreGive(mutex);
}

void gallery_media_handle_ws_message(const JsonDocument &message) {
  const uint32_t id = message["id"] | 0;
  if (id == 0) return;
  SemaphoreHandle_t mutex = request_mutex();
  if (mutex == nullptr) return;
  xSemaphoreTake(mutex, portMAX_DELAY);
  for (auto &request : g_requests) {
    if (request.state != State::SENT || request.websocket_id != id) continue;
    ha_ws_client_release_request(id);
    request.websocket_id = 0;
    request.timestamp_us = esp_timer_get_time();
    if (message["success"] | false) {
      request.response.clear();
      if (request.folders_only) {
        JsonArrayConst source_children =
            message["result"]["children"].as<JsonArrayConst>();
        if (source_children.isNull()) {
          request.response = "Invalid Home Assistant media folder response";
          request.state = State::ERROR;
          ESP_LOGW(TAG, "Invalid Home Assistant media folder response");
          break;
        }
        JsonDocument folders(ha_psram_json_allocator());
        folders["title"] = message["result"]["title"];
        folders["media_content_id"] = message["result"]["media_content_id"];
        folders["can_expand"] = message["result"]["can_expand"];
        JsonArray children = folders["children"].to<JsonArray>();
        for (JsonObjectConst child : source_children) {
          if (child["can_expand"] | false) children.add(child);
        }
        serializeJson(folders, request.response);
      } else {
        serializeJson(message["result"], request.response);
      }
      request.state = State::SUCCESS;
    } else {
      request.response = message["error"]["message"] | "Home Assistant media request failed";
      request.state = State::ERROR;
      ESP_LOGW(TAG, "Home Assistant media request failed");
    }
    break;
  }
  xSemaphoreGive(mutex);
}

void gallery_media_service() {
  SemaphoreHandle_t mutex = request_mutex();
  if (mutex == nullptr) return;
  xSemaphoreTake(mutex, portMAX_DELAY);
  const int64_t now = esp_timer_get_time();
  expire_requests(now);
  if (ha_ws_client_is_authenticated()) {
    for (auto &request : g_requests) {
      if (request.state != State::QUEUED) continue;
      JsonDocument command(ha_psram_json_allocator());
      command["type"] = request.resolve ? "media_source/resolve_media"
                                         : "media_source/browse_media";
      command["media_content_id"] = request.content_id;
      std::string json;
      serializeJson(command, json);
      const uint32_t id =
          ha_ws_client_send_request(json.substr(1, json.size() - 2),
                                    !request.resolve);
      if (id != 0) {
        request.websocket_id = id;
        request.state = State::SENT;
        request.timestamp_us = now;
        ESP_LOGD(TAG, "Home Assistant media request sent");
      }
      break;
    }
  }
  xSemaphoreGive(mutex);
}

}  // namespace web_admin_local
