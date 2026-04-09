/**
 * @file view_common.h
 * @brief View 层公共常量：屏幕尺寸、主题颜色、共享字体声明
 *
 * 所有 view_xxx.c 文件通过包含本头文件获取 UI 设计参数，
 * 避免在各文件中重复硬编码魔法数字。
 *
 * @author Team
 * @date 2026-04-09
 */

#pragma once

#include "lvgl.h"
#include "esp_lvgl_port.h"

/* ================================================================
 *  屏幕分辨率
 * ================================================================ */
#define VIEW_SCREEN_W   320   /**< 屏幕宽度（像素）*/
#define VIEW_SCREEN_H   240   /**< 屏幕高度（像素）*/

/* ================================================================
 *  全局中文字体（在 assets/ 下由 LVGL 字体工具生成）
 * ================================================================ */
LV_FONT_DECLARE(font_alipuhui20);

/* ================================================================
 *  主题色（十六进制 RGB888，由 lv_color_hex() 转换后使用）
 * ================================================================ */
#define VIEW_COLOR_BG_DARK       0x000000u  /**< 全屏黑色背景 */
#define VIEW_COLOR_BG_LIGHT      0xf5f5f5u  /**< 浅灰背景（相册/文件列表）*/
#define VIEW_COLOR_TITLE_BAR     0x222222u  /**< 深色标题栏背景 */
#define VIEW_COLOR_ACCENT_BLUE   0x0078d7u  /**< 确认/主操作按钮蓝色 */
#define VIEW_COLOR_ACCENT_RED    0xff4444u  /**< 录制中/危险操作红色 */
#define VIEW_COLOR_ACCENT_ORANGE 0xff8c00u  /**< 进度条填充橙色 */
#define VIEW_COLOR_WHITE         0xffffffu  /**< 白色文字/按钮 */
#define VIEW_COLOR_GRAY_MEDIUM   0x555555u  /**< 进度条轨道灰色 */
#define VIEW_COLOR_OVERLAY_DARK  0x000000u  /**< 半透明遮罩底色 */

/* ================================================================
 *  通用 UI 尺寸常量
 * ================================================================ */
#define VIEW_TITLE_BAR_H     40   /**< 标题栏高度（像素）*/
#define VIEW_BACK_BTN_W      60   /**< 返回按钮宽度 */
#define VIEW_BACK_BTN_H      30   /**< 返回按钮高度 */
