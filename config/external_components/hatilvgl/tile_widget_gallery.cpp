// Gallery tile: rotating image slideshow from an SD card folder or a Home
// Assistant image entity. Slides are advanced by process_one_gallery_slide()
// on the ESPHome/LVGL loop task (see tiles_lvgl.cpp).
#include "tiles_lvgl.h"
#include "../hatifonts/mdi_icons.h"
#include <algorithm>
#include <esp_log.h>
#include <lvgl.h>

namespace web_admin_local {

namespace {

struct GalleryFullscreen {
  lv_obj_t *tile;
  lv_obj_t *image;
  lv_obj_t *icon;
  lv_obj_t *status;
  lv_obj_t *overlay = nullptr;
  lv_timer_t *timer = nullptr;
  int32_t image_index;
  int32_t icon_index;
  int32_t status_index;
};

void gallery_resize_image(lv_obj_t *image) {
  lv_obj_update_layout(image);
  const void *source = lv_image_get_src(image);
  lv_image_header_t header = {};
  if (source == nullptr || lv_image_decoder_get_info(source, &header) != LV_RESULT_OK ||
      header.w == 0 || header.h == 0)
    return;
  const uint32_t width = lv_obj_get_width(image);
  const uint32_t height = lv_obj_get_height(image);
  if (width > 0 && height > 0)
    lv_image_set_scale(image, std::min(width * 256U / header.w,
                                       height * 256U / header.h));
}

void gallery_fullscreen_delete(lv_event_t *event) {
  auto *context = static_cast<GalleryFullscreen *>(lv_event_get_user_data(event));
  if (context->timer != nullptr) {
    lv_timer_delete(context->timer);
    context->timer = nullptr;
  }
  lv_obj_set_parent(context->image, context->tile);
  lv_obj_set_parent(context->icon, context->tile);
  lv_obj_set_parent(context->status, context->tile);
  lv_obj_move_to_index(context->image, context->image_index);
  lv_obj_move_to_index(context->icon, context->icon_index);
  lv_obj_move_to_index(context->status, context->status_index);
  gallery_resize_image(context->image);
  context->overlay = nullptr;
}

void gallery_fullscreen_close(lv_event_t *event) {
  auto *context = static_cast<GalleryFullscreen *>(lv_event_get_user_data(event));
  if (context->overlay != nullptr) lv_obj_delete(context->overlay);
}

void gallery_fullscreen_open(lv_event_t *event) {
  auto *context = static_cast<GalleryFullscreen *>(lv_event_get_user_data(event));
  if (context->overlay != nullptr) return;

  lv_obj_t *overlay = lv_obj_create(lv_layer_top());
  lv_obj_set_size(overlay, LV_PCT(100), LV_PCT(100));
  lv_obj_set_style_bg_color(overlay, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(overlay, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(overlay, 0, 0);
  lv_obj_set_style_radius(overlay, 0, 0);
  lv_obj_set_style_pad_all(overlay, 0, 0);
  lv_obj_clear_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);

  context->timer = lv_timer_create([](lv_timer_t *timer) {
    auto *gallery = static_cast<GalleryFullscreen *>(lv_timer_get_user_data(timer));
    lv_display_trigger_activity(lv_obj_get_display(gallery->overlay));
  }, 1000, context);
  if (context->timer == nullptr) {
    ESP_LOGW("tiles_lvgl", "Gallery: unable to keep fullscreen display awake");
    lv_obj_delete(overlay);
    return;
  }
  context->overlay = overlay;
  context->image_index = lv_obj_get_index(context->image);
  context->icon_index = lv_obj_get_index(context->icon);
  context->status_index = lv_obj_get_index(context->status);
  lv_obj_add_event_cb(overlay, gallery_fullscreen_delete, LV_EVENT_DELETE, context);
  lv_obj_add_event_cb(overlay, gallery_fullscreen_close, LV_EVENT_CLICKED, context);
  lv_obj_set_parent(context->image, overlay);
  lv_obj_set_parent(context->icon, overlay);
  lv_obj_set_parent(context->status, overlay);
  gallery_resize_image(context->image);
  lv_display_trigger_activity(lv_obj_get_display(overlay));
}

void gallery_tile_delete(lv_event_t *event) {
  auto *context = static_cast<GalleryFullscreen *>(lv_event_get_user_data(event));
  if (context->overlay != nullptr) lv_obj_delete(context->overlay);
  delete context;
}

}  // namespace

void tile_widget_build_gallery(lv_obj_t *parent, const TileData &tile) {
  const lv_color_t muted = lv_color_make(0xA0, 0xA0, 0xA0);

  // Full-tile image, clipped to the tile's rounded corners.
  lv_obj_set_style_clip_corner(parent, true, 0);
  lv_obj_t *image = lv_image_create(parent);
  lv_obj_set_size(image, LV_PCT(100), LV_PCT(100));
  lv_obj_set_style_pad_all(image, 0, 0);
  lv_obj_align(image, LV_ALIGN_CENTER, 0, 0);
  lv_obj_add_flag(image, LV_OBJ_FLAG_HIDDEN);

  // Placeholder icon shown until the first image is displayed.
  lv_obj_t *icon = lv_label_create(parent);
  lv_label_set_text(icon, getMdiChar("image-multiple").c_str());
  lv_obj_set_style_text_color(icon, muted, 0);
  lv_obj_set_style_text_font(icon, FONT_MDI_ICONS, 0);
  lv_obj_align(icon, LV_ALIGN_CENTER, 0, -10);

  // Status label for load errors ("No images", "Unavailable", ...).
  lv_obj_t *status = lv_label_create(parent);
  lv_label_set_text(status, "Loading...");
  lv_label_set_long_mode(status, LV_LABEL_LONG_DOT);
  lv_obj_set_width(status, LV_PCT(90));
  lv_obj_set_style_text_color(status, muted, 0);
  lv_obj_set_style_text_font(status, ui_font_for_size(12), 0);
  lv_obj_set_style_text_align(status, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(status, LV_ALIGN_BOTTOM_MID, 0, -2);

  // Optional title overlay on top of the slideshow.
  if (!tile.title.empty()) {
    lv_obj_t *title = lv_label_create(parent);
    lv_label_set_text(title, tile.title.c_str());
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(title, LV_PCT(90));
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_set_style_text_font(title, ui_font_for_size(16), 0);
    lv_obj_set_style_bg_color(title, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(title, LV_OPA_40, 0);
    lv_obj_set_style_pad_hor(title, 4, 0);
    lv_obj_align(title, LV_ALIGN_BOTTOM_LEFT, 0, 0);
  }

  register_gallery_widget(tile.entity_id, tile.gallery_source,
                          tile.gallery_path, tile.gallery_media_folder,
                          tile.gallery_interval, image,
                          status, icon);
  auto *fullscreen = new GalleryFullscreen{parent, image, icon, status};
  lv_obj_add_event_cb(parent, gallery_fullscreen_open, LV_EVENT_CLICKED, fullscreen);
  lv_obj_add_event_cb(parent, gallery_tile_delete, LV_EVENT_DELETE, fullscreen);
}

}  // namespace web_admin_local
