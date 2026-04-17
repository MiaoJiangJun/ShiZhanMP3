/**
 * @file app_ui_common.h
 * @brief View 层共享头文件：全局 LVGL 对象指针 + 全局状态变量 + 各模块入口声明
 *
 * ─────────────────────────────────────────────────────────────────
 * 【本文件的历史与架构问题】
 *   在旧架构（ui_xxx.c 时代）中，本文件是所有 UI 模块之间共享数据的
 *   "公共垃圾桶"——任何模块都可以自由读写 icon_in_obj / icon_flag。
 *   这种设计导致了严重的隐式耦合，是 README 第 2.2 节问题2 的根源。
 *
 *   在当前重构后的架构中，这些变量仍作为过渡期的"全局接口"存在，
 *   但应逐步将其替换为 view_main.c 内部的 s_active_app_obj 受控接口。
 *
 * 【全局变量的访问规则（当前约定）】
 *   - 只有 view_main.c 负责创建/销毁 main_obj 和 main_text_label
 *   - 只有各 view_xxx.c 在进入应用时可以赋值 icon_in_obj（创建自己的根容器）
 *   - icon_flag 仅在 view_xxx.c 进入/退出应用时修改
 *   - ctrl 层和 service 层绝对不允许访问这些变量
 *
 * ─────────────────────────────────────────────────────────────────
 * @author Team
 * @date 2026-04-09
 */
#pragma once

#include "app_ui.h"        /* APP 层公开接口（view_boot_show, view_main_show 等）*/
#include "esp32_s3_szp.h"  /* BSP 层（bsp_xxx 函数、SD_MOUNT_POINT 等常量）*/
#include "esp_log.h"       /* ESP_LOGI / ESP_LOGE / ESP_LOGW 日志宏 */
#include "lvgl.h"          /* LVGL 核心 API（lv_obj_t, lv_label_create 等）*/
#include "esp_lvgl_port.h" /* LVGL 端口：lvgl_port_lock() / lvgl_port_unlock() */

/**
 * 中文字体声明（由 assets/font_alipuhui20.c 定义，LVGL 字体工具生成）
 * 字号 20px，包含常用汉字 + ASCII，适合主界面及各应用的菜单文字。
 *
 * 使用方式：lv_obj_set_style_text_font(label, &font_alipuhui20, 0);
 */
LV_FONT_DECLARE(font_alipuhui20);

/* ================================================================
 * 各界面共享的全局 LVGL 对象句柄
 *
 * 命名规范说明：
 *   这些变量没有 s_ 前缀，因为它们是跨文件共享的全局变量（extern 链接）。
 *   按规范应加 g_ 前缀，但考虑到历史兼容性暂未修改。
 *   TODO: 重构时改为 g_main_obj, g_icon_in_obj, g_icon_flag 形式。
 * ================================================================ */

/**
 * 主界面根控件（view_main.c 创建的背景渐变矩形）。
 * 所有主界面子控件（图标、状态栏、翻页容器）都是它的子对象。
 * 当用户进入某个应用时，icon_in_obj 浮层覆盖在 main_obj 之上。
 */
extern lv_obj_t *main_obj;

/**
 * 主界面欢迎语标签（"欢迎使用立创实战派开发板"）。
 * 当 WiFi 连接并 SNTP 同步成功后，此标签会被删除并替换为日期/时间显示。
 * 在 view_main.c → s_on_sntp_ready() 中被 lv_obj_del() 清理。
 */
extern lv_obj_t *main_text_label;

/**
 * 当前激活的应用界面根容器。
 * 每个 view_xxx_show() 函数在进入时将自己创建的全屏容器赋值给此指针；
 * 退出时（返回按钮回调）执行 lv_obj_del(icon_in_obj) 后将其置 NULL。
 *
 * 生命周期：
 *   icon_in_obj = lv_obj_create(lv_scr_act());  ← 进入应用
 *   lv_obj_del(icon_in_obj); icon_in_obj = NULL; ← 退出应用
 */
extern lv_obj_t *icon_in_obj;

/**
 * 当前进入的应用编号（0 = 主界面，非零 = 某应用）。
 * 与应用按钮的布局顺序对应（同 view_main.c 图标创建顺序）：
 *   0 = 主界面
 *   1 = 姿态传感器（绿色，左上第一个）
 *   2 = 音乐播放器（橙色）
 *   3 = SD 卡浏览（深青色）
 *   4 = 摄像头（金色）
 *   5 = WiFi 设置（红色）
 *   6 = 蓝牙设置（紫色）
 *   7 = 小说（紫蓝色，第二页）
 *   8 = 画图（深蓝，第二页）
 *
 * 【使用注意】
 *   图标编号与 ai_open_iconN() 的 N 对应：ai_open_icon1() 打开 icon_flag=1 的应用。
 */
extern int icon_flag;

/**
 * 开机 Logo 图像控件（view_boot.c 创建，view_main.c 在切换主界面时删除）。
 * 这里采用跨文件共享指针的方式，允许 view_main_show() 在动画结束时
 * 调用 lv_obj_del(lckfb_logo) 清理 Logo，而无需在 view_boot.c 中提供销毁接口。
 *
 * TODO: 重构时应在 view_boot.c 提供 view_boot_destroy() 函数，避免跨文件裸指针共享。
 */
extern lv_obj_t *lckfb_logo;

/* ================================================================
 * 各应用视图入口函数声明
 * 这些函数在 view_xxx.c 中实现，统一签名：void func(lv_event_t *e)
 *
 * 签名设计：
 *   使用 lv_event_t *e 参数，使得这些函数可以直接注册为 LVGL 按钮回调：
 *     lv_obj_add_event_cb(btn, view_music_show, LV_EVENT_CLICKED, NULL);
 *   当需要由 AI 语音接口或代码直接调用时，传入 NULL 即可：
 *     view_music_show(NULL);
 * ================================================================ */

/** @brief 进入姿态传感器应用（流体仿真界面）*/
void view_attitude_show(lv_event_t *e);

/** @brief 进入音乐播放器应用（文件库 + 播放器双界面）*/
void view_music_show(lv_event_t *e);

/** @brief 进入 SD 卡文件浏览应用 */
void view_sdcard_show(lv_event_t *e);

/** @brief 进入摄像头应用（预览 + 拍照 + 录制 + 相册）*/
void view_camera_show(lv_event_t *e);

/** @brief 进入 WiFi 设置应用（扫描 → 密码 → 连接 三页流程）*/
void view_wifi_show(lv_event_t *e);

/** @brief 进入蓝牙设置应用（蓝牙 HID 音量控制器）*/
void view_bluetooth_show(lv_event_t *e);

/** @brief 进入小说阅读器应用（文件浏览 + 分块阅读）*/
void view_novel_show(lv_event_t *e);

/** @brief 进入画图应用（画布 + 调色器双页）*/
void view_draw_show(lv_event_t *e);

