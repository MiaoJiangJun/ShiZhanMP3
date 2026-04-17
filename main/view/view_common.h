/**
 * @file view_common.h
 * @brief View 层公共常量：屏幕尺寸、主题颜色、共享字体声明
 *
 * ─────────────────────────────────────────────────────────────────
 * 【本文件的作用】
 *   所有 view_xxx.c 文件通过 #include "view_common.h" 共享以下信息：
 *     1. 屏幕分辨率宏（VIEW_SCREEN_W / VIEW_SCREEN_H）
 *     2. 全局中文字体声明（font_alipuhui20，来自 assets/）
 *     3. 主题色十六进制常量（用于 lv_color_hex() 调用）
 *     4. 通用 UI 尺寸常量（标题栏高度、返回按钮大小等）
 *
 * 【为什么用 #define 而非 static const？】
 *   这些值在预处理阶段就确定，#define 在条件编译中可用（const 不行）。
 *   对于颜色值，lv_color_hex() 可以接受 #define 常量，一样可以优化。
 *
 * 【颜色命名约定】
 *   VIEW_COLOR_BG_*      背景色
 *   VIEW_COLOR_ACCENT_*  强调色（按钮、高亮）
 *   VIEW_COLOR_*（其他） 文字/边框/覆盖层等
 *
 * 【使用示例】
 * @code
 *   lv_obj_set_style_bg_color(bar, lv_color_hex(VIEW_COLOR_TITLE_BAR), 0);
 *   lv_obj_set_size(screen, VIEW_SCREEN_W, VIEW_SCREEN_H);
 *   lv_obj_set_style_text_font(lbl, &font_alipuhui20, 0);
 * @endcode
 *
 * @author Team
 * @date 2026-04-09
 */

#pragma once

#include "lvgl.h"          /* lv_obj_t, lv_color_hex() 等核心类型 */
#include "esp_lvgl_port.h" /* lvgl_port_lock() / lvgl_port_unlock() */

/* ================================================================
 *  屏幕分辨率
 *  硬件：320×240 IPS LCD（SPI 接口，RGB565 格式）
 * ================================================================ */
#define VIEW_SCREEN_W   320   /**< 屏幕宽度（像素），水平方向 */
#define VIEW_SCREEN_H   240   /**< 屏幕高度（像素），垂直方向 */

/* ================================================================
 *  全局中文字体
 *  由 LvGL Font Converter 工具生成，源码位于 assets/font_alipuhui20.c
 *  字族：阿里普惠体，字号 20px，包含 ASCII + 常用 CJK 统一汉字
 *  内存占用：约 80 KB Flash（DRAM 中仅存放少量字形缓存）
 * ================================================================ */
LV_FONT_DECLARE(font_alipuhui20);

/* ================================================================
 *  主题色定义（RGB888 十六进制，使用方式：lv_color_hex(VIEW_COLOR_xxx)）
 *
 *  颜色选取原则：
 *    - 背景色选择深色系，提升 OLED/LCD 对比度
 *    - 强调色（蓝/红/橙）遵循 Material Design 调色板
 *    - 所有颜色已在 320×240 屏幕实测可辨
 * ================================================================ */
#define VIEW_COLOR_BG_DARK       0x000000u  /**< 全屏黑色背景（摄像头预览、开机）*/
#define VIEW_COLOR_BG_LIGHT      0xf5f5f5u  /**< 浅灰背景（SD卡文件列表、相册）*/
#define VIEW_COLOR_TITLE_BAR     0x222222u  /**< 深色标题栏背景（适合各应用顶栏）*/
#define VIEW_COLOR_ACCENT_BLUE   0x0078d7u  /**< 确认按钮/主操作蓝（Windows 蓝）*/
#define VIEW_COLOR_ACCENT_RED    0xff4444u  /**< 录制中/警告/危险操作红 */
#define VIEW_COLOR_ACCENT_ORANGE 0xff8c00u  /**< 进度条填充橙色（播放进度）*/
#define VIEW_COLOR_WHITE         0xffffffu  /**< 纯白：文字、图标、按钮 */
#define VIEW_COLOR_GRAY_MEDIUM   0x555555u  /**< 中灰：进度条轨道、禁用状态 */
#define VIEW_COLOR_OVERLAY_DARK  0x000000u  /**< 半透明遮罩底色（配合 opa 使用）*/

/* ================================================================
 *  通用 UI 尺寸常量
 *  这些值在多个 view_xxx.c 中复用，集中定义避免魔法数字
 * ================================================================ */
#define VIEW_TITLE_BAR_H     40   /**< 标题栏高度（像素），留给标题文字 + 按钮空间 */
#define VIEW_BACK_BTN_W      60   /**< 返回按钮宽度（左上角，60×30 px 为触摸友好尺寸）*/
#define VIEW_BACK_BTN_H      30   /**< 返回按钮高度 */
