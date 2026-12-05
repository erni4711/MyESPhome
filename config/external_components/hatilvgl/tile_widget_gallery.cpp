// Gallery tile: rotating image slideshow from an SD card folder or a Home
// Assistant image entity. Slides are advanced by process_one_gallery_slide()
// on the ESPHome/LVGL loop task (see tiles_lvgl.cpp).
#include "tiles_lvgl.h"
#include "../hatifonts/mdi_icons.h"
#include <lvgl.h>

namespace web_admin_local {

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
}

}  // namespace web_admin_local
