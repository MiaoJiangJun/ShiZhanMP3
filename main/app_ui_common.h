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

/********** 各应用的入口事件处理函数 (由主界面调用) **********/
void att_event_handler(lv_event_t *e);
void music_event_handler(lv_event_t *e);
void sdcard_event_handler(lv_event_t *e);
void camera_event_handler(lv_event_t *e);
void wifiset_event_handler(lv_event_t *e);
void btset_event_handler(lv_event_t *e);
