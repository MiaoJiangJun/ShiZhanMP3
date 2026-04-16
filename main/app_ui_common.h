#pragma once

#include "app_ui.h"
#include "esp32_s3_szp.h"
#include "esp_log.h"
#include "lvgl.h"
#include "esp_lvgl_port.h"

LV_FONT_DECLARE(font_alipuhui20);

/********** 各界面共享的全局变量 **********/
extern lv_obj_t *main_obj;          // 主界面
extern lv_obj_t *main_text_label;   // 主界面 欢迎语
extern lv_obj_t *icon_in_obj;       // 应用界面
extern int icon_flag;               // 标记现在进入哪个应用 在主界面时为0
extern lv_obj_t *lckfb_logo;        // 开机logo

/********** 各应用的入口函数 (由主界面调用) **********/
void view_attitude_show(lv_event_t *e);
void view_music_show(lv_event_t *e);
void view_sdcard_show(lv_event_t *e);
void view_camera_show(lv_event_t *e);
void view_wifi_show(lv_event_t *e);
void view_bluetooth_show(lv_event_t *e);
void view_novel_show(lv_event_t *e);
void view_draw_show(lv_event_t *e);
