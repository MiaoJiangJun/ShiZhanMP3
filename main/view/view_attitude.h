/**
 * @file view_attitude.h
 * @brief 姿态传感器应用 LVGL 界面入口。
 */
#pragma once

#include "lvgl.h"

/**
 * @brief 打开姿态传感器界面。
 *        设置全局 icon_in_obj 与 icon_flag，启动 attitude_ctrl。
 * @param e  LVGL 事件指针（可为 NULL，由 AI 语音调用时传 NULL）
 */
void view_attitude_show(lv_event_t *e);
