/**
 * @file view_wifi.h
 * @brief WiFi 设置视图层公共接口
 *
 * 本模块实现三页式 WiFi 连接向导：
 *
 *   ┌─────────────────────────────────────────────────────────────┐
 *   │  页○ 扫描页（s_scan_page）                                   │
 *   │    - 蓝绿标题栏（"WLAN 扫描中..."）                          │
 *   │    - 扫描完成后显示 AP 列表（lv_list + WiFi 图标）           │
 *   │    ↓ 点击 AP                                                  │
 *   │  页● 密码页（s_pass_page）                                   │
 *   │    - 密码输入框（lv_textarea，密码模式）                      │
 *   │    - 三组 lv_roller：数字/小写/大写（带渐隐遮罩效果）         │
 *   │    ↓ 点击 OK                                                  │
 *   │  页❸ 连接中（s_conn_page）                                   │
 *   │    - "WLAN 连接中..." → 连接成功/失败文字提示 → 1s 后关闭   │
 *   └─────────────────────────────────────────────────────────────┘
 *
 * 所有 WiFi 操作（扫描/连接/断开）通过 wifi_ctrl 层执行，View 层
 * 仅注册回调并更新 UI。
 */
#pragma once

#include "lvgl.h"

/**
 * @brief 打开 WiFi 设置界面（入口函数，由图标点击触发）
 *
 * 若已连接则显示"WLAN 已连接"提示 2s 后自动关闭。
 * 否则显示扫描页骨架并启动后台扫描（wifi_ctrl_scan_start）。
 *
 * @param e LVGL 事件指针（来自图标点击，本函数不使用）
 */
void view_wifi_show(lv_event_t *e);
