#ifndef HUD_NAV_ROAD_H
#define HUD_NAV_ROAD_H

#include "hud_data.h"
#include "hud_nav_images.h"

/* Вызывать из задачи LVGL. changed сообщает об изменении пикселей того же изображения. */
const lv_img_dsc_t *hud_nav_road(const HudData *data, bool *changed);
const lv_img_dsc_t *hud_nav_compact_icon(const NavImg *icon, bool *changed);

#endif
