#include "hatiserve.h"
#include "zip_stream.h"

#include <algorithm>
#include <cstdio>
#include <dirent.h>
#include <sys/stat.h>
// #include <sys/statvfs.h>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <cstdarg>
#include <memory>
#include <vector>

#include "esphome/core/log.h"
#include "esphome/components/spiffs/spiffs.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_partition.h"
#include "esp_spiffs.h"
#include "freertos/FreeRTOS.h"

extern "C" esp_err_t esp_vfs_fat_info(const char *base_path,
                                      uint64_t *out_total_bytes,
                                      uint64_t *out_free_bytes)
    __attribute__((weak));

namespace hatiserve {

static const char *const TAG = "hatiserve";
static constexpr size_t FILE_STREAM_BUFFER_SIZE = 16 * 1024;

class DirectoryResponse {
 public:
  explicit DirectoryResponse(httpd_req_t *request) : request_(request) {
    buffer_ = static_cast<char *>(heap_caps_malloc(
        BUFFER_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (buffer_ == nullptr) {
      ESP_LOGE(TAG, "Unable to allocate directory response buffer");
      failed_ = true;
    }
  }

  ~DirectoryResponse() { heap_caps_free(buffer_); }
  DirectoryResponse(const DirectoryResponse &) = delete;
  DirectoryResponse &operator=(const DirectoryResponse &) = delete;

  bool failed() const { return failed_; }

  void print(const char *text) {
    size_t remaining = std::strlen(text);
    while (!failed_ && remaining > 0) {
      const size_t count = std::min(remaining, BUFFER_SIZE - used_);
      std::memcpy(buffer_ + used_, text, count);
      used_ += count;
      text += count;
      remaining -= count;
      if (used_ == BUFFER_SIZE) flush();
    }
  }

  void printf(const char *format, ...) {
    if (failed_) return;
    va_list args;
    va_start(args, format);
    va_list measure;
    va_copy(measure, args);
    const int length = vsnprintf(nullptr, 0, format, measure);
    va_end(measure);
    if (length < 0) {
      ESP_LOGE(TAG, "Unable to format directory response");
      failed_ = true;
    } else {
      char *text = static_cast<char *>(heap_caps_malloc(
          static_cast<size_t>(length) + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
      if (text == nullptr) {
        ESP_LOGE(TAG, "Unable to allocate directory response formatting buffer");
        failed_ = true;
      } else {
        vsnprintf(text, static_cast<size_t>(length) + 1, format, args);
        print(text);
        heap_caps_free(text);
      }
    }
    va_end(args);
  }

  bool finish() {
    flush();
    if (failed_) return false;
    const esp_err_t error = httpd_resp_send_chunk(request_, nullptr, 0);
    if (error != ESP_OK) {
      ESP_LOGW(TAG, "Unable to finish directory response: %s", esp_err_to_name(error));
      failed_ = true;
    }
    return !failed_;
  }

 private:
  void flush() {
    if (failed_ || used_ == 0) return;
    const esp_err_t error = httpd_resp_send_chunk(request_, buffer_, used_);
    if (error != ESP_OK) {
      ESP_LOGW(TAG, "Unable to stream directory response: %s", esp_err_to_name(error));
      failed_ = true;
    }
    used_ = 0;
  }

  static constexpr size_t BUFFER_SIZE = 4096;
  httpd_req_t *request_;
  char *buffer_ = nullptr;
  size_t used_ = 0;
  bool failed_ = false;
};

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
  bool operator==(const PsramAllocator<U> &) const {
    return true;
  }

  template <typename U>
  bool operator!=(const PsramAllocator<U> &) const {
    return false;
  }
};

using PsramStringVector =
    std::vector<std::string, PsramAllocator<std::string>>;

static bool request_url(AsyncWebServerRequest *request, std::string *out_url) {
  char *buffer = static_cast<char *>(heap_caps_malloc(
      AsyncWebServerRequest::URL_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (buffer == nullptr) {
    ESP_LOGE(TAG, "Unable to allocate URL buffer in PSRAM");
    return false;
  }
  *out_url =
      request
          ->url_to(std::span<char, AsyncWebServerRequest::URL_BUF_SIZE>(
              buffer, AsyncWebServerRequest::URL_BUF_SIZE))
          .str();
  heap_caps_free(buffer);
  return true;
}

static std::string format_bytes(uint64_t bytes) {
  constexpr const char *units[] = {"B", "KB", "MB", "GB"};
  size_t unit = 0;
  double value = static_cast<double>(bytes);
  while (value >= 1024.0 && unit < 3) {
    value /= 1024.0;
    ++unit;
  }
  char text[32];
  if (unit == 0) {
    snprintf(text, sizeof(text), "%llu %s",
             static_cast<unsigned long long>(bytes), units[unit]);
  } else {
    snprintf(text, sizeof(text), "%.1f %s", value, units[unit]);
  }
  return text;
}

void HATiServe::setup() {
  if (this->base_ == nullptr) {
    ESP_LOGW(TAG, "web_server_base is unavailable; handler not registered");
    return;
  }
  this->base_->add_handler(this);
  if (!esphome::spiffs::ensure_mounted()) {
    ESP_LOGW(TAG, "SPIFFS is not mounted; /%s will be unavailable",
             this->spiffs_prefix_.c_str());
  }
  ESP_LOGI(TAG, "Filesystem server registered at /%s and /%s", this->sd_prefix_.c_str(),
           this->spiffs_prefix_.c_str());
}

void HATiServe::dump_config() {
  ESP_LOGCONFIG(TAG, "HATiServe:");
  ESP_LOGCONFIG(TAG, "  SD URL: /%s -> /sdcard", this->sd_prefix_.c_str());
  ESP_LOGCONFIG(TAG, "  SPIFFS URL: /%s -> /spiffs", this->spiffs_prefix_.c_str());
}

float HATiServe::get_setup_priority() const { return esphome::setup_priority::AFTER_WIFI; }

std::string HATiServe::prefix(const std::string &root) const { return "/" + root; }

bool HATiServe::canHandle(AsyncWebServerRequest *request) const {
  if (request == nullptr) return false;
  std::string url;
  if (!request_url(request, &url)) return false;
  return url == this->prefix(this->sd_prefix_) || url.starts_with(this->prefix(this->sd_prefix_) + "/") ||
         url == this->prefix(this->spiffs_prefix_) ||
         url.starts_with(this->prefix(this->spiffs_prefix_) + "/");
}

void HATiServe::handleRequest(AsyncWebServerRequest *request) {
  if (request == nullptr) return;

  std::string url;
  if (!request_url(request, &url)) {
    request->send(503, "text/plain", "Unable to allocate URL buffer");
    return;
  }
  const std::string sd_prefix = this->prefix(this->sd_prefix_);
  const bool is_sd = url == sd_prefix || url.starts_with(sd_prefix + "/");
  const std::string selected_prefix = is_sd ? sd_prefix : this->prefix(this->spiffs_prefix_);
  const std::string mount_path = is_sd ? "/sdcard" : "/spiffs";
  if (!is_sd && !esphome::spiffs::ensure_mounted()) {
    ESP_LOGW(TAG, "SPIFFS mount check failed while handling %s", url.c_str());
    request->send(503, "text/plain", "SPIFFS is not mounted");
    return;
  }
  if (request->method() == HTTP_POST && request->hasParam("download")) {
    // Raw ZIP selections are processed by handleBody(), before this callback.
    if (zip_body_request_ != request) {
      ESP_LOGW(TAG, "Rejected missing or unsupported ZIP selection body");
      request->send(400, "text/plain", "Invalid file selection body");
    }
    return;
  }
  if (request->method() == HTTP_POST && request->hasParam("upload") && request->hasParam("empty")) {
    const std::string name = request->getParam("empty")->value().c_str();
    if (name.empty() || name == "." || name.find('/') != std::string::npos ||
        !safe_relative_path(name)) {
      ESP_LOGW(TAG, "Rejected invalid empty upload filename");
      request->send(400, "text/plain", "Invalid upload filename");
      return;
    }
    this->handleUpload(request, name, 0, nullptr, 0, true);
    return;
  }
  const bool delete_request =
      request->method() == HTTP_DELETE ||
      (request->method() == HTTP_POST && request->hasParam("delete"));
  if (delete_request) {
    std::string relative = url.size() > selected_prefix.size()
                                ? url.substr(selected_prefix.size())
                                : "";
    while (!relative.empty() && relative.front() == '/') relative.erase(relative.begin());
    if (!safe_relative_path(relative) || relative.empty()) {
      request->send(400, "text/plain", "Invalid delete path");
      return;
    }
    const std::string path = mount_path + "/" + relative;
    if (!remove_tree(path)) {
      request->send(404, "text/plain", "Unable to delete path");
      return;
    }
    ESP_LOGI(TAG, "Deleted %s", path.c_str());
    request->send(200, "text/plain", "Deleted");
    return;
  }
  if (request->method() == HTTP_POST && request->hasParam("mkdir")) {
    std::string relative = url.size() > selected_prefix.size()
                                ? url.substr(selected_prefix.size())
                                : "";
    while (!relative.empty() && relative.front() == '/') relative.erase(relative.begin());
    while (!relative.empty() && relative.back() == '/') relative.pop_back();
    const std::string name = request->getParam("mkdir")->value().c_str();
    if (!safe_relative_path(relative) || !safe_relative_path(name) ||
        name.empty() || name.find('/') != std::string::npos) {
      request->send(400, "text/plain", "Invalid folder name");
      return;
    }
    const std::string path = mount_path + "/" +
        (relative.empty() ? name : relative + "/" + name);
    if (mkdir(path.c_str(), 0777) != 0) {
      ESP_LOGW(TAG, "Unable to create folder %s: %s", path.c_str(), std::strerror(errno));
      request->send(409, "text/plain", "Unable to create folder");
      return;
    }
    ESP_LOGI(TAG, "Created folder %s", path.c_str());
    request->redirect(url);
    return;
  }
  if (request->method() == HTTP_POST && request->hasParam("rename")) {
    std::string relative = url.size() > selected_prefix.size()
                                ? url.substr(selected_prefix.size())
                                : "";
    while (!relative.empty() && relative.front() == '/') relative.erase(relative.begin());
    const std::string target = request->getParam("rename")->value().c_str();
    if (!safe_relative_path(relative) || relative.empty() ||
        !safe_relative_path(target) || target.empty()) {
      request->send(400, "text/plain", "Invalid rename path");
      return;
    }
    const std::string source_path = mount_path + "/" + relative;
    const std::string target_path = mount_path + "/" + target;
    if (rename(source_path.c_str(), target_path.c_str()) != 0) {
      ESP_LOGW(TAG, "Rename failed %s -> %s: %s", source_path.c_str(),
               target_path.c_str(), std::strerror(errno));
      request->send(500, "text/plain", "Unable to rename path");
      return;
    }
    ESP_LOGI(TAG, "Renamed %s -> %s", source_path.c_str(), target_path.c_str());
    request->send(200, "text/plain", "Renamed");
    return;
  }
  // Multipart uploads are delivered through handleUpload(). Do not complete
  // the request here before the final upload chunk has been written.
  if (request->method() == HTTP_POST) return;
  if (request->method() != HTTP_GET) {
    request->send(405, "text/plain", "Method not allowed");
    return;
  }
  this->serve_root(request, selected_prefix, mount_path);
}

void HATiServe::handleUpload(AsyncWebServerRequest *request,
                             const std::string &filename, size_t index,
                             uint8_t *data, size_t len, bool final) {
  if (request == nullptr) return;
  if (filename.empty() || !safe_relative_path(filename)) {
    ESP_LOGW(TAG, "Rejected unsafe upload filename");
    if (final && upload_file_ != nullptr) {
      fclose(upload_file_);
      upload_file_ = nullptr;
    }
    request->send(400, "text/plain", "Invalid upload filename");
    return;
  }
  std::string url;
  if (!request_url(request, &url)) {
    request->send(503, "text/plain", "Unable to allocate URL buffer");
    return;
  }
  const std::string sd_prefix = this->prefix(this->sd_prefix_);
  const bool is_sd = url == sd_prefix || url.starts_with(sd_prefix + "/");
  const std::string selected_prefix = is_sd ? sd_prefix : this->prefix(this->spiffs_prefix_);
  const std::string mount_path = is_sd ? "/sdcard" : "/spiffs";
  std::string directory = url.size() > selected_prefix.size()
                              ? url.substr(selected_prefix.size())
                              : "";
  while (!directory.empty() && directory.front() == '/') directory.erase(directory.begin());
  while (!directory.empty() && directory.back() == '/') directory.pop_back();
  if (!safe_relative_path(directory)) {
    ESP_LOGW(TAG, "Rejected unsafe upload directory");
    request->send(400, "text/plain", "Invalid upload directory");
    return;
  }
  const std::string path = mount_path + "/" +
      (directory.empty() ? filename : directory + "/" + filename);
  if (index == 0) {
    if (upload_file_ != nullptr) fclose(upload_file_);
    upload_path_ = path;
    upload_file_ = fopen(path.c_str(), "wb");
    if (upload_file_ == nullptr) {
      ESP_LOGW(TAG, "Unable to open upload destination %s: %s",
               path.c_str(), std::strerror(errno));
      request->send(500, "text/plain", "Unable to open upload destination");
      return;
    }
    ESP_LOGI(TAG, "Upload started: %s", path.c_str());
  }
  if (upload_file_ == nullptr) return;
  if (len > 0 && fwrite(data, 1, len, upload_file_) != len) {
    ESP_LOGW(TAG, "Upload write failed: %s", path.c_str());
    if (upload_file_ != nullptr) {
      fclose(upload_file_);
      upload_file_ = nullptr;
    }
    request->send(500, "text/plain", "Unable to write uploaded file");
    return;
  }
  if (final) {
    const int close_result = fclose(upload_file_);
    upload_file_ = nullptr;
    if (close_result != 0) {
      ESP_LOGW(TAG, "Unable to finish uploaded file: %s", std::strerror(errno));
      request->send(500, "text/plain", "Unable to finish uploaded file");
      return;
    }
    ESP_LOGI(TAG, "Upload complete: %s", path.c_str());
    if (request->hasParam("upload"))
      request->send(200, "text/plain", "");
    else
      request->redirect(url);
  }
}

void HATiServe::handleBody(AsyncWebServerRequest *request, uint8_t *data, size_t len,
                          size_t index, size_t total) {
  if (request == nullptr || !request->hasParam("download")) return;
  if (index == 0) {
    zip_body_request_ = request;
    request->onDisconnect([this, request] {
      if (zip_body_request_ == request) {
        heap_caps_free(zip_selection_);
        zip_selection_ = nullptr;
        zip_body_request_ = nullptr;
      }
    });
    if (total == 0 || total > 512 * 256) {
      ESP_LOGW(TAG, "ZIP selection exceeds the request size limit");
      request->send(413, "text/plain", "File selection is too large");
      return;
    }
    zip_selection_ = static_cast<uint8_t *>(heap_caps_malloc(
        total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (zip_selection_ == nullptr) {
      ESP_LOGE(TAG, "Unable to allocate ZIP selection buffer");
      request->send(503, "text/plain", "Not enough memory for file selection");
      return;
    }
  }
  if (zip_selection_ == nullptr) return;
  if (index > total || len > total - index) {
    ESP_LOGW(TAG, "Rejected invalid ZIP selection body");
    request->send(400, "text/plain", "Invalid file selection");
    return;
  }
  std::memcpy(zip_selection_ + index, data, len);
  if (index + len != total) return;
  std::string url;
  if (!request_url(request, &url)) {
    request->send(503, "text/plain", "Unable to allocate URL buffer");
    return;
  }
  const std::string sd_prefix = this->prefix(this->sd_prefix_);
  const bool is_sd = url == sd_prefix || url.starts_with(sd_prefix + "/");
  const std::string selected_prefix = is_sd ? sd_prefix : this->prefix(this->spiffs_prefix_);
  const std::string mount_path = is_sd ? "/sdcard" : "/spiffs";
  if (!is_sd && !esphome::spiffs::ensure_mounted()) {
    ESP_LOGW(TAG, "SPIFFS is unavailable for ZIP download");
    request->send(503, "text/plain", "SPIFFS is not mounted");
    return;
  }
  this->serve_zip(request, url, selected_prefix, mount_path,
                   reinterpret_cast<const char *>(zip_selection_), total);
}

void HATiServe::serve_zip(AsyncWebServerRequest *request, const std::string &url,
                         const std::string &url_prefix, const std::string &mount_path,
                         const char *selection, size_t selection_size) const {
  const size_t count = std::count(selection, selection + selection_size, '\0');
  std::string relative = url.substr(url_prefix.size());
  while (!relative.empty() && relative.front() == '/') relative.erase(relative.begin());
  while (!relative.empty() && relative.back() == '/') relative.pop_back();
  if (count < 1 || count > 512 || selection[selection_size - 1] != '\0' ||
      !safe_relative_path(relative)) {
    ESP_LOGW(TAG, "Rejected invalid ZIP selection");
    request->send(400, "text/plain", "Invalid file selection");
    return;
  }
  const std::string directory = mount_path + (relative.empty() ? "" : "/" + relative);
  const auto free_memory = [](void *memory) { heap_caps_free(memory); };
  std::unique_ptr<ZipEntry, decltype(free_memory)> entries(
      static_cast<ZipEntry *>(heap_caps_malloc(count * sizeof(ZipEntry),
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
      free_memory);
  std::unique_ptr<uint8_t, decltype(free_memory)> buffer(
      static_cast<uint8_t *>(heap_caps_malloc(FILE_STREAM_BUFFER_SIZE,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
      free_memory);
  if (!entries || !buffer) {
    ESP_LOGE(TAG, "Unable to allocate ZIP streaming buffers");
    request->send(503, "text/plain", "Not enough memory to download selected files");
    return;
  }
  uint64_t archive_size = 22;
  const char *cursor = selection;
  for (size_t i = 0; i < count; ++i) {
    const std::string name = cursor;
    cursor += name.size() + 1;
    if (name.empty() || name.size() >= sizeof(ZipEntry::name) ||
        name.find('/') != std::string::npos || !safe_relative_path(name) || name == ".") {
      ESP_LOGW(TAG, "Rejected invalid ZIP filename");
      request->send(400, "text/plain", "Invalid filename in selection");
      return;
    }
    struct stat info {};
    if (stat((directory + "/" + name).c_str(), &info) != 0 ||
        !S_ISREG(info.st_mode) || info.st_size < 0) {
      ESP_LOGW(TAG, "ZIP selection contains an unavailable or non-regular file");
      request->send(400, "text/plain", "Select existing files only, not folders");
      return;
    }
    archive_size += static_cast<uint64_t>(info.st_size) + 92 + 2 * name.size();
    if (archive_size > UINT32_MAX) {
      ESP_LOGW(TAG, "ZIP selection exceeds the 4 GiB archive limit");
      request->send(413, "text/plain", "Selected files exceed the ZIP size limit");
      return;
    }
    auto &entry = entries.get()[i];
    std::memcpy(entry.name, name.c_str(), name.size() + 1);
    entry.size = static_cast<uint32_t>(info.st_size);
  }
  httpd_req_t *http_request = static_cast<httpd_req_t *>(*request);
  httpd_resp_set_type(http_request, "application/zip");
  httpd_resp_set_hdr(http_request, "Content-Disposition", "attachment; filename=\"files.zip\"");
  httpd_resp_set_hdr(http_request, "Cache-Control", "no-store");
  StoredZipWriter writer([](void *context, const uint8_t *data, size_t size) {
    return httpd_resp_send_chunk(static_cast<httpd_req_t *>(context),
                                 reinterpret_cast<const char *>(data), size) == ESP_OK;
  }, http_request);
  bool success = true;
  for (size_t i = 0; i < count && success; ++i) {
    FILE *file = fopen((directory + "/" + entries.get()[i].name).c_str(), "rb");
    if (file == nullptr) {
      success = false;
    } else {
      success = writer.add(entries.get()[i], file, buffer.get(), FILE_STREAM_BUFFER_SIZE);
      if (fclose(file) != 0) success = false;
    }
  }
  if (success) success = writer.finish(entries.get(), static_cast<size_t>(count));
  if (success) success = httpd_resp_send_chunk(http_request, nullptr, 0) == ESP_OK;
  if (!success) {
    ESP_LOGW(TAG, "ZIP download failed: file changed, read failed, or connection was lost");
    httpd_sess_trigger_close(http_request->handle, httpd_req_to_sockfd(http_request));
  }
}

void HATiServe::serve_root(AsyncWebServerRequest *request, const std::string &url_prefix,
                           const std::string &mount_path) const {
  std::string url;
  if (!request_url(request, &url)) {
    request->send(503, "text/plain", "Unable to allocate URL buffer");
    return;
  }
  std::string relative = url.size() > url_prefix.size() ? url.substr(url_prefix.size()) : "";
  while (!relative.empty() && relative.front() == '/') relative.erase(relative.begin());
  if (!safe_relative_path(relative)) {
    request->send(400, "text/plain", "Invalid path");
    return;
  }

  const std::string path = relative.empty() ? mount_path : mount_path + "/" + relative;
  struct stat info {};
  const bool is_mount_root = relative.empty();
  if (!is_mount_root && stat(path.c_str(), &info) != 0) {
    request->send(404, "text/plain", "Filesystem is not mounted or path was not found");
    return;
  }
  if (is_mount_root || S_ISDIR(info.st_mode)) {
    DIR *dir = opendir(path.c_str());
    if (dir == nullptr) {
      request->send(403, "text/plain", "Unable to open directory");
      return;
    }
    PsramStringVector names;
    names.reserve(512);
    for (dirent *entry = readdir(dir); entry != nullptr; entry = readdir(dir)) {
      if (entry->d_name[0] == '.' || names.size() >= 512) continue;
      names.emplace_back(entry->d_name);
    }
    closedir(dir);
    std::sort(names.begin(), names.end());

    size_t folder_count = 0;
    size_t file_count = 0;
    uint64_t entry_bytes = 0;
    for (const auto &name : names) {
      struct stat entry_info {};
      if (stat((path + "/" + name).c_str(), &entry_info) != 0) continue;
      if (S_ISDIR(entry_info.st_mode)) {
        ++folder_count;
      } else if (S_ISREG(entry_info.st_mode)) {
        ++file_count;
        entry_bytes += static_cast<uint64_t>(entry_info.st_size);
      }
    }

    uint64_t total_bytes = 0;
    uint64_t used_bytes = 0;
    if (is_mount_root && mount_path == "/spiffs") {
      const esp_partition_t *partition = esp_partition_find_first(
          ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, nullptr);
      size_t total = 0;
      size_t used = 0;
      if (partition != nullptr &&
          esp_spiffs_info(partition->label, &total, &used) == ESP_OK) {
        total_bytes = total;
        used_bytes = used;
      }
    } else if (mount_path == "/sdcard" && esp_vfs_fat_info != nullptr &&
               esp_vfs_fat_info(mount_path.c_str(), &total_bytes,
                                &used_bytes) == ESP_OK) {
      const uint64_t free_bytes = used_bytes;
      used_bytes = total_bytes > free_bytes ? total_bytes - free_bytes : 0;
    } else {
      #if 0
      struct statvfs volume {};
      if (statvfs(mount_path.c_str(), &volume) == 0) {
        total_bytes = static_cast<uint64_t>(volume.f_blocks) * volume.f_frsize;
        const uint64_t free_bytes =
            static_cast<uint64_t>(volume.f_bavail) * volume.f_frsize;
        used_bytes = total_bytes > free_bytes ? total_bytes - free_bytes : 0;
      }
      #endif
    }

    httpd_req_t *http_request = static_cast<httpd_req_t *>(*request);
    DirectoryResponse stream(http_request);
    if (stream.failed()) {
      request->send(503, "text/plain", "Unable to allocate directory response buffer");
      return;
    }
    httpd_resp_set_type(http_request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(http_request, "Cache-Control", "no-store");
    DirectoryResponse *response = &stream;
    const std::string escaped_url = html_escape(url_encode_path(url));
    response->print(
        "<!doctype html><html><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>HATiServe</title><style>"
        ":root{color-scheme:dark;--bg:#10151d;--card:#192331;--line:#2b3a4d;"
        "--text:#edf4fb;--muted:#9eb0c3;--accent:#42c7a5;--danger:#e97878}"
        "*{box-sizing:border-box}body{margin:0;padding:28px;background:var(--bg);"
        "color:var(--text);font:15px system-ui,-apple-system,Segoe UI,sans-serif}"
        "main{max-width:980px;margin:auto}h1{margin:0 0 6px;font-size:28px}"
        ".path{color:var(--muted);margin-bottom:22px}.cards{display:grid;"
        "grid-template-columns:repeat(auto-fit,minmax(180px,1fr));gap:12px;margin-bottom:18px}"
        ".card,.toolbar,.entry{background:var(--card);border:1px solid var(--line);"
        "border-radius:12px}.card{padding:15px}.label{color:var(--muted);font-size:12px;"
        "text-transform:uppercase;letter-spacing:.08em}.value{font-size:21px;margin-top:5px}"
        ".toolbar{display:flex;flex-wrap:wrap;gap:10px;align-items:center;padding:14px;margin-bottom:18px}"
        "input{background:#0d131b;color:var(--text);border:1px solid var(--line);"
        "border-radius:7px;padding:9px}button{border:0;border-radius:7px;padding:9px 12px;"
        "background:var(--accent);color:#07120f;font-weight:600;cursor:pointer}"
        "button.secondary{background:#304257;color:var(--text)}button.danger{background:var(--danger)}"
        ".entry{display:grid;grid-template-columns:22px 32px minmax(0,1fr) 110px 180px;"
        "gap:12px;align-items:center;padding:11px 14px;margin:8px 0}.icon{font-size:23px}"
        ".select{display:flex;align-items:center;justify-content:center}"
        ".select input{width:18px;height:18px;margin:0;padding:0}"
        ".entry.head{background:transparent;border:0;padding:0 15px;margin:0;color:var(--muted);"
        "font-size:12px;text-transform:uppercase;letter-spacing:.08em}.head .actions{justify-content:flex-start}"
        ".name{color:var(--text);text-decoration:none;font-weight:600;overflow-wrap:anywhere}"
        ".kind,.size{color:var(--muted);font-size:13px}.actions{display:flex;gap:6px;justify-content:flex-end}"
        ".actions button{padding:6px 8px;font-size:12px}@media(max-width:700px){"
        ".entry{grid-template-columns:22px 28px minmax(0,1fr);}.kind,.size{grid-column:3}.actions{grid-column:3;justify-content:flex-start}"
        ".head .kind,.head .actions{display:none}}"
        "</style></head><body><main><h1>Filesystem browser</h1><div class=\"path\">");
    response->print(escaped_url.c_str());
    response->print("</div><section class=\"cards\">");
    response->printf("<div class=\"card\"><div class=\"label\">Location</div><div class=\"value\">%s</div></div>"
                     "<div class=\"card\"><div class=\"label\">Contents</div><div class=\"value\">%u folders · %u files</div></div>"
                     "<div class=\"card\"><div class=\"label\">Listed size</div><div class=\"value\">%s</div></div>",
                     mount_path.c_str(), static_cast<unsigned>(folder_count),
                     static_cast<unsigned>(file_count), format_bytes(entry_bytes).c_str());
    if (total_bytes > 0) {
      const unsigned percent = static_cast<unsigned>(
          std::min<uint64_t>(100, (used_bytes * 100) / total_bytes));
      response->printf("<div class=\"card\"><div class=\"label\">Volume usage</div>"
                       "<div class=\"value\">%s / %s (%u%%)</div></div>",
                       format_bytes(used_bytes).c_str(), format_bytes(total_bytes).c_str(),
                       percent);
    }
    response->printf("</section><section class=\"toolbar\">"
                     "<form method=\"post\" enctype=\"multipart/form-data\" action=\"%s\">"
                     "<input type=\"file\" name=\"file\" multiple required><button>Upload files</button></form>"
                     "<form method=\"post\" action=\"%s\">"
                     "<input name=\"mkdir\" placeholder=\"New folder\" required>"
                     "<button class=\"secondary\">Create folder</button></form>"
                     "<button type=\"button\" class=\"secondary\" onclick=\"downloadSelected()\">Download selected (ZIP)</button>"
                     "<button type=\"button\" class=\"danger\" onclick=\"deleteSelected()\">Delete selected</button>"
                     "<span id=\"operation-status\" role=\"status\"></span></section><section>"
                     "<div class=\"entry head\"><div class=\"select\">"
                     "<input id=\"select-all\" type=\"checkbox\" title=\"Select all\" aria-label=\"Select all\" "
                     "onchange=\"selectAll(this.checked)\"></div><div></div><div>Name</div>"
                     "<div class=\"kind\">Type</div><div class=\"actions\">Size</div></div>",
                     escaped_url.c_str(), escaped_url.c_str());
    if (!relative.empty()) {
      const auto slash = relative.find_last_of('/');
      const std::string parent = slash == std::string::npos ? "" : relative.substr(0, slash);
      response->printf("<div class=\"entry\"><div></div><div class=\"icon\">&lt;-</div><a class=\"name\" href=\"%s%s\">Parent folder</a>"
                       "<div class=\"kind\">Directory</div><div class=\"size\">..</div></div>",
                       html_escape(url_encode_path(url_prefix)).c_str(),
                       parent.empty() ? "/" : html_escape(url_encode_path("/" + parent)).c_str());
    }
    for (const auto &name : names) {
      if (response->failed()) break;
      const std::string href = url + (url.back() == '/' ? "" : "/") + name;
      struct stat entry_info {};
      const bool exists = stat((path + "/" + name).c_str(), &entry_info) == 0;
      const bool is_directory = exists && S_ISDIR(entry_info.st_mode);
      const std::string escaped_href = html_escape(url_encode_path(href));
      const std::string escaped_name = html_escape(name);
      const char *icon = is_directory ? "&#128193;" : "&#128196;";
      const char *kind = is_directory ? "Directory" : "File";
      const std::string size = is_directory || !exists
                                   ? "--"
                                   : format_bytes(static_cast<uint64_t>(entry_info.st_size));
      response->printf("<div class=\"entry\"><div class=\"select\">"
                       "<input type=\"checkbox\" class=\"selection\" data-name=\"%s\" data-url=\"%s\" data-file=\"%s\"></div>"
                       "<div class=\"icon\">%s</div>"
                       "<a class=\"name\" href=\"%s\">%s%s</a><div class=\"kind\">%s</div>"
                       "<div class=\"actions\"><span class=\"size\">%s</span>"
                       "<button class=\"secondary\" data-url=\"%s\" onclick=\"renameEntry(this.dataset.url);return false\">Rename</button>"
                       "<button class=\"danger\" data-url=\"%s\" onclick=\"removeEntry(this.dataset.url);return false\">Delete</button>"
                       "</div></div>",
                       escaped_name.c_str(), escaped_href.c_str(), is_directory ? "0" : "1",
                       icon, escaped_href.c_str(), escaped_name.c_str(),
                       is_directory ? "/" : "", kind, size.c_str(),
                       escaped_href.c_str(), escaped_href.c_str());
    }
    response->print(R"JS(</section><script>
let operationBusy=false;
const statusText=text=>document.getElementById('operation-status').textContent=text;
const selected=()=>Array.from(document.querySelectorAll('.selection:checked'));
function selectAll(checked){document.querySelectorAll('.selection').forEach(item=>item.checked=checked);}
async function checkedFetch(url,options){
  const response=await fetch(url,options);
  if(!response.ok)throw new Error(await response.text()||'HTTP '+response.status);
  return response;
}
async function runOperation(action){
  if(operationBusy)return;
  operationBusy=true;
  const controls=Array.from(document.querySelectorAll('button,input')).map(control=>[control,control.disabled]);
  controls.forEach(([control])=>control.disabled=true);
  try{await action();}catch(error){statusText('Failed: '+error.message);alert(error.message);}
  finally{controls.forEach(([control,disabled])=>control.disabled=disabled);operationBusy=false;}
}
document.querySelector('form[enctype]').addEventListener('submit',async event=>{
  event.preventDefault();
  const files=Array.from(event.currentTarget.querySelector('input[type=file]').files);
  if(!files.length)return;
  await runOperation(async()=>{
    for(let i=0;i<files.length;i++){
      statusText('Uploading '+(i+1)+' / '+files.length);
      const body=files[i].size===0?new URLSearchParams({empty:files[i].name}):new FormData();
      if(files[i].size!==0)body.append('file',files[i]);
      await checkedFetch(location.pathname+'?upload=1',{method:'POST',body});
    }
    location.reload();
  });
});
async function downloadSelected(){
  const items=selected();
  if(!items.length){alert('Select files to download.');return;}
  if(items.some(item=>item.dataset.file!=='1')){alert('ZIP downloads support files only. Deselect folders.');return;}
  await runOperation(async()=>{
    statusText('Downloading '+items.length+' files');
    const body=new Blob([items.map(item=>item.dataset.name).join('\0')+'\0'],{type:'application/octet-stream'});
    const response=await checkedFetch(location.pathname+'?download=1',{method:'POST',body});
    const blob=await response.blob();const url=URL.createObjectURL(blob);
    const link=document.createElement('a');link.href=url;link.download='files.zip';
    document.body.appendChild(link);link.click();link.remove();
    setTimeout(()=>URL.revokeObjectURL(url),60000);
    statusText('ZIP download ready');
  });
}
async function deleteSelected(){
  const items=selected();
  if(!items.length){alert('Select items to delete.');return;}
  if(!confirm('Delete '+items.length+' selected items? Selected folders and all their contents will also be deleted.'))return;
  await runOperation(async()=>{
    for(let i=0;i<items.length;i++){
      statusText('Deleting '+(i+1)+' / '+items.length);
      await checkedFetch(items[i].dataset.url+'?delete=1',{method:'POST'});
      items[i].closest('.entry').remove();
    }
    location.reload();
  });
}
async function removeEntry(url){
  if(confirm('Delete this item?'))await runOperation(async()=>{
    await checkedFetch(url+'?delete=1',{method:'POST'});location.reload();
  });
}
async function renameEntry(url){
  const name=prompt('New path relative to filesystem root:');
  if(name)await runOperation(async()=>{
    await checkedFetch(url+'?rename='+encodeURIComponent(name),{method:'POST'});location.reload();
  });
}
</script>)JS");
    response->finish();
    return;
  }

  if (!S_ISREG(info.st_mode)) {
    request->send(404, "text/plain", "Path is not a regular file");
    return;
  }
  FILE *file = fopen(path.c_str(), "rb");
  if (file == nullptr) {
    request->send(404, "text/plain", "Unable to open file");
    return;
  }
  const std::string content_type = mime_type(path);
  uint8_t *buffer = static_cast<uint8_t *>(
      heap_caps_malloc(FILE_STREAM_BUFFER_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (buffer == nullptr) {
    fclose(file);
    request->send(507, "text/plain", "Not enough memory to stream file");
    return;
  }

  httpd_req_t *http_request = static_cast<httpd_req_t *>(*request);
  httpd_resp_set_type(http_request, content_type.c_str());
  httpd_resp_set_hdr(http_request, "Cache-Control", "no-store");
  httpd_resp_set_hdr(http_request, "Access-Control-Allow-Origin", "*");

  bool success = true;
  while (success) {
    const size_t read = fread(buffer, 1, FILE_STREAM_BUFFER_SIZE, file);
    if (read > 0 && httpd_resp_send_chunk(
                         http_request, reinterpret_cast<const char *>(buffer), read) != ESP_OK) {
      ESP_LOGW(TAG, "Unable to stream file %s", path.c_str());
      success = false;
      break;
    }
    if (read < FILE_STREAM_BUFFER_SIZE) {
      if (ferror(file) != 0) {
        ESP_LOGW(TAG, "Unable to read file %s", path.c_str());
        success = false;
      }
      break;
    }
  }
  fclose(file);
  if (success && httpd_resp_send_chunk(http_request, nullptr, 0) != ESP_OK) {
    ESP_LOGW(TAG, "Unable to finish streaming file %s", path.c_str());
  }
  heap_caps_free(buffer);
}

std::string HATiServe::html_escape(const std::string &value) {
  std::string result;
  result.reserve(value.size());
  for (const char ch : value) {
    switch (ch) {
      case '&': result += "&amp;"; break;
      case '<': result += "&lt;"; break;
      case '>': result += "&gt;"; break;
      case '"': result += "&quot;"; break;
      default: result += ch; break;
    }
  }
  return result;
}

std::string HATiServe::url_encode_path(const std::string &value) {
  static constexpr char HEX[] = "0123456789ABCDEF";
  std::string result;
  for (const unsigned char ch : value) {
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
        (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == '~' || ch == '/') {
      result += static_cast<char>(ch);
    } else {
      result += '%';
      result += HEX[ch >> 4];
      result += HEX[ch & 0x0f];
    }
  }
  return result;
}
std::string HATiServe::mime_type(const std::string &path) {
  const auto dot = path.find_last_of('.');
  if (dot == std::string::npos) return "application/octet-stream";
  const std::string ext = path.substr(dot + 1);
  if (ext == "html" || ext == "htm") return "text/html";
  if (ext == "css") return "text/css";
  if (ext == "js") return "application/javascript";
  if (ext == "json") return "application/json";
  if (ext == "txt" || ext == "log") return "text/plain";
  if (ext == "svg") return "image/svg+xml";
  if (ext == "png") return "image/png";
  if (ext == "jpg" || ext == "jpeg") return "image/jpeg";
  return "application/octet-stream";
}

bool HATiServe::safe_relative_path(const std::string &path) {
  if (path.find('\\') != std::string::npos || path.find('\0') != std::string::npos) return false;
  size_t start = 0;
  while (start < path.size()) {
    const size_t end = path.find('/', start);
    const std::string part = path.substr(start, end == std::string::npos ? end : end - start);
    if (part == "..") return false;
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return true;
}

bool HATiServe::remove_tree(const std::string &path) {
  struct stat info {};
  if (stat(path.c_str(), &info) != 0) return false;
  if (S_ISDIR(info.st_mode)) {
    DIR *dir = opendir(path.c_str());
    if (dir == nullptr) return false;
    bool ok = true;
    for (dirent *entry = readdir(dir); entry != nullptr; entry = readdir(dir)) {
      if (entry->d_name[0] == '.') continue;
      const std::string child = path + "/" + entry->d_name;
      if (!remove_tree(child)) ok = false;
    }
    closedir(dir);
    return ok && remove(path.c_str()) == 0;
  }
  return unlink(path.c_str()) == 0;
}

}  // namespace hatiserve
