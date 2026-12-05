#pragma once

#include <cstdint>
#include <cstdlib>
#include <string>
#include <ArduinoJson.h>
#include <esp_heap_caps.h>

namespace web_admin_local {

template <typename T>
struct GalleryMediaAllocator {
  using value_type = T;
  T *allocate(std::size_t count) {
    void *memory = heap_caps_malloc(count * sizeof(T),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (memory == nullptr) std::abort();
    return static_cast<T *>(memory);
  }
  void deallocate(T *pointer, std::size_t) { heap_caps_free(pointer); }
  template <typename U>
  bool operator==(const GalleryMediaAllocator<U> &) const { return true; }
  template <typename U>
  bool operator!=(const GalleryMediaAllocator<U> &) const { return false; }
};

using GalleryMediaString =
    std::basic_string<char, std::char_traits<char>, GalleryMediaAllocator<char>>;

enum class GalleryMediaResult { PENDING, SUCCESS, ERROR, NOT_FOUND };

uint32_t gallery_media_request(const std::string &content_id, bool resolve,
                               bool folders_only = false);
GalleryMediaResult gallery_media_poll(uint32_t token, GalleryMediaString &response);
void gallery_media_cancel(uint32_t token);
void gallery_media_handle_ws_message(const JsonDocument &message);
void gallery_media_service();

}  // namespace web_admin_local
