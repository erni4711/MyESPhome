#pragma once

#include <ArduinoJson.h>

namespace web_admin_local {

inline DeserializationError deserialize_gallery_browse(JsonDocument &document,
                                                        const char *data,
                                                        size_t size) {
  JsonDocument filter;
  filter["id"] = true;
  filter["type"] = true;
  filter["success"] = true;
  filter["error"]["message"] = true;
  filter["result"]["title"] = true;
  filter["result"]["media_content_id"] = true;
  filter["result"]["can_expand"] = true;
  JsonObject child = filter["result"]["children"][0].to<JsonObject>();
  child["title"] = true;
  child["media_content_id"] = true;
  child["media_content_type"] = true;
  child["can_play"] = true;
  child["can_expand"] = true;
  return deserializeJson(document, data, size,
                         DeserializationOption::Filter(filter));
}

}  // namespace web_admin_local
