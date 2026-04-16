/**
 * @file view_draw.h
 * @brief 画图应用 View 层入口声明。
 *
 * 对外仅暴露 view_draw_show()，供主界面图标回调使用。
 * 内部双 Tile 页面（画布页 + 工具设置页）均封装在 view_draw.c 中，不向外暴露。
 */
#pragma once

#include "lvgl.h"

/**
 * @brief 打开画图应用。
 *
 * 与其他 view_xxx_show() 签名一致，可直接注册为 LVGL 按钮回调。
 * 调用前须确保在 LVGL 锁保护的上下文中（lv_event_cb 内部已满足）。
 *
 * @param[in] e LVGL 事件指针（来自按钮回调时非 NULL，AI 语音控制时传 NULL）
 */
void view_draw_show(lv_event_t *e);
