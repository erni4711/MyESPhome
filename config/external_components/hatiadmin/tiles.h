#pragma once
#include "web_admin_local.h"
#include "../hatilvgl/psram_string.h"

namespace web_admin_local {

class WebAdminLocal;

class TilesHandler : public AsyncWebHandler {
 public:
  explicit TilesHandler(const std::string &base);
  bool canHandle(AsyncWebServerRequest *request) const override;
  void handleRequest(AsyncWebServerRequest *request) override;
  bool isRequestHandlerTrivial() const override { return false; }
 private:
  std::string base_;
};

// API handler for /api/tiles and <base>/tiles
// GET ?folder=N returns JSON tile array; POST saves a new config.
class ApiTilesHandler : public AsyncWebHandler {
 public:
  explicit ApiTilesHandler(const std::string &base);
  bool canHandle(AsyncWebServerRequest *request) const override;
  void handleRequest(AsyncWebServerRequest *request) override;
  // Called by the framework for each chunk of a raw-body POST (e.g. application/json).
  void handleBody(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) override;
  bool isRequestHandlerTrivial() const override { return false; }
 private:
  std::string base_;
  PsramString body_buf_;
  bool body_too_large_ = false;
};

// Handles folder metadata APIs and server-rendered Folder Settings HTML.
class ApiFolderHandler : public AsyncWebHandler {
 public:
  explicit ApiFolderHandler(const std::string &base);
  bool canHandle(AsyncWebServerRequest *request) const override;
  void handleRequest(AsyncWebServerRequest *request) override;
 private:
  std::string base_;
  // Build a nav-button + tab-content HTML pair for one folder, suitable for
  // returning in the /api/folders/tab response.
  static PsramString buildFolderTabJson(int folder_id, const std::string &name);
  static std::string buildFolderSettingsHtml();
};

// Serves /admin/entity_options — returns entity IDs gathered from all stored
// tile grids so the admin.js entity-select dropdowns can show current values.
class EntityOptionsHandler : public AsyncWebHandler {
 public:
  EntityOptionsHandler(const std::string &base, WebAdminLocal *owner);
  bool canHandle(AsyncWebServerRequest *request) const override;
  void handleRequest(AsyncWebServerRequest *request) override;
 private:
  std::string base_;
  WebAdminLocal *owner_;
};

class MediaBrowserHandler : public AsyncWebHandler {
 public:
  explicit MediaBrowserHandler(const std::string &base) : base_(base) {}
  bool canHandle(AsyncWebServerRequest *request) const override;
  void handleRequest(AsyncWebServerRequest *request) override;
 private:
  std::string base_;
};

} // namespace web_admin_local
