/**
 * @file view_camera.h
 * @brief 摄像头视图层公共接口
 *
 * 提供摄像头应用的 LVGL 界面入口：
 *  - view_camera_show()：创建完整摄像头 UI，内部调用 camera_ctrl_init() 注册回调
 *
 * 本头文件仅供 app_ui_common.c（图标路由）引用。
 *
 * @author Team
 * @date 2026-04-09
 */

#pragma once

#include "lvgl.h"

/**
 * @brief 进入摄像头应用（由图标点击事件调用）
 *
 * 构建摄像头 UI 界面，向 camera_ctrl 注册事件回调，
 * 并启动摄像头预览任务。
 *
 * @param e LVGL 事件（由图标点击传入，可为 NULL if called directly）
 */
void view_camera_show(lv_event_t *e);
