#include <ArduinoJson.h>
#include <cassert>
#include <string>

#include "../gallery_media_json.h"

int main() {
  JsonDocument input;
  input["id"] = 42;
  input["type"] = "result";
  input["success"] = true;
  input["result"]["title"] = "Folder";
  input["result"]["media_content_id"] = "media-source://test";
  input["result"]["can_expand"] = true;
  JsonArray children = input["result"]["children"].to<JsonArray>();
  for (int i = 0; i < 1000; ++i) {
    JsonObject child = children.add<JsonObject>();
    child["title"] = "Photo " + std::to_string(i) + ".gif";
    child["media_content_id"] = "media-source://test/" + std::to_string(i);
    child["media_content_type"] = "image/gif";
    child["can_play"] = true;
    child["can_expand"] = false;
    child["thumbnail"] = std::string(400, 'x');
  }
  std::string raw;
  serializeJson(input, raw);
  assert(raw.size() > 256 * 1024);
  JsonDocument output;
  assert(!web_admin_local::deserialize_gallery_browse(output, raw.data(), raw.size()));
  assert(output["id"] == 42);
  assert(output["result"]["title"] == "Folder");
  assert(output["result"]["can_expand"] == true);
  JsonArrayConst filtered = output["result"]["children"].as<JsonArrayConst>();
  assert(filtered.size() == 1000);
  assert(filtered[999]["media_content_id"] == "media-source://test/999");
  assert(filtered[999]["media_content_type"] == "image/gif");
  assert(filtered[999]["can_play"] == true);
  assert(filtered[999]["thumbnail"].isNull());
  assert(measureJson(output) < 256 * 1024);
  assert(web_admin_local::deserialize_gallery_browse(output, raw.data(), raw.size() - 3));
}
