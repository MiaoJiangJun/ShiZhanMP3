/**
 * @file view_wifi.h
 * @brief WiFi 设置应用 LVGL 界面入口。
 */
#pragma once

#include "lvgl.h"

/**
 * @brief 打开 WiFi 设置界面（扫描 → 密码输入 → 连接）。
 * @param e  LVGL 事件指针（可为 NULL）
 */
void view_wifi_show(lv_event_t *e);
