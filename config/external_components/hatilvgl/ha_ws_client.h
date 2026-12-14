#pragma once
#include <string>
#include <vector>
#include <ArduinoJson.h>

// ── Home Assistant websocket client ───────────────────────────────────────
//
// Maintains a single ws(s):// connection to Home Assistant's
// `/api/websocket` API, authenticates with a long-lived access token,
// subscribes to `state_changed` events. Initial states are loaded through
// targeted REST requests by the tile renderer.
//
// WebSocket network I/O and JSON parsing happens on the
// esp_websocket_client library's own FreeRTOS task (the event handler
// callback). Targeted REST state requests use a separate worker task.
// Matching entity updates are queued and only ever applied to LVGL widgets
// from ha_ws_client_loop(), which must be called from the ESPHome loop() task.

namespace web_admin_local {

// Stores the Home Assistant base URL + long-lived access token used for the
// websocket connection. Call once, before ha_ws_client_start(). Mirrors
// set_home_assistant_credentials() (used for the REST switch toggle path)
// declared in tiles_lvgl.h. Never logs the token.
void ha_ws_client_configure(const std::string &home_assistant_url,
                             const std::string &home_assistant_token);
void ha_ws_client_reconfigure();
void ha_ws_client_stop();

// Starts the websocket client (idempotent; a no-op once already started).
// Does nothing if the Home Assistant URL/token have not been configured.
// Safe to call before Wi-Fi is connected: the client auto-reconnects.
void ha_ws_client_start();

// Replaces the set of entity ids the client cares about. `state_changed`
// events for any other entity id are dropped
// before they are queued for the loop task. Called whenever the configured
// tile grids change (see TilesLvglRenderer::refresh_folder()).
void ha_ws_client_set_entity_filter(const std::vector<std::string> &entity_ids);

void ha_ws_client_subscribe_events();
void ha_ws_client_unsubscribe_events();

// Returns the allocator used for Home Assistant JSON documents. The
// allocator places dynamic JSON memory in PSRAM instead of internal RAM.
ArduinoJson::Allocator *ha_psram_json_allocator();

// Legacy bulk WebSocket snapshot request. Tile loading uses targeted REST
// requests instead; this remains available for compatibility.
void ha_ws_client_request_states();

// Sends one authenticated Home Assistant command. `json_fields` contains the
// object fields after the generated request id, without surrounding braces.
// Only one command request may be in flight at a time. Returns the request id,
// or zero when the command is deferred or could not be sent.
uint32_t ha_ws_client_send_request(const std::string &json_fields,
                                   bool media_browse = false);
// Releases the command slot after its result is handled or it times out.
void ha_ws_client_release_request(uint32_t request_id);
bool ha_ws_client_is_authenticated();
bool ha_ws_client_is_running();
bool ha_ws_client_has_pending_updates();

// Discards state updates queued for widgets from a previous tile tree.
void ha_ws_client_discard_pending_states();

// Drains any Home Assistant state updates queued by the websocket task and
// applies them to registered LVGL widgets (see register_ha_entity_widget()
// in tiles_lvgl.h). MUST be called only from the ESPHome loop() task.
void ha_ws_client_loop();

}  // namespace web_admin_local
