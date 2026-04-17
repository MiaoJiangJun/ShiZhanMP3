/**
 * @file view_main.h
 * @brief 主界面（图标网格 + SNTP 时间显示）入口声明
 *
 * ─────────────────────────────────────────────────────────────────
 * 【主界面功能概述】
 *   view_main.c 实现了整个系统的"桌面"，包含以下子功能：
 *
 *   1. 背景渐变矩形（蓝→绿垂直渐变，上方有状态栏）
 *   2. 状态栏（蓝牙/WiFi 图标 + 欢迎语/时间日期）
 *   3. TileView 双页图标网格：
 *      - 第 0 页：6 个应用（姿态/音乐/SD/摄像头/WiFi/蓝牙）
 *      - 第 1 页：2 个应用（小说/画图）+ 可扩展
 *   4. 页面指示点（底部两个圆点，滑动时高亮当前页）
 *   5. SNTP 时间同步后将欢迎语替换为实时时间/日期
 *   6. AI 语音控制接口的真正实现（ai_open_iconN, ai_tuichu 等）
 *
 * 【页面导航方式】
 *   用户左右滑动 TileView 切换页面（LVGL 内置手势）。
 *   点击任意图标按钮触发对应 view_xxx_show(e) 函数。
 *
 * @author Team
 * @date 2026-04-09
 */
#pragma once

/**
 * @brief 显示主界面（图标网格 + 状态栏）
 *
 * 在 main_page_task 中被调用，执行流程：
 *   1. 注册 WiFi SNTP 回调（#if FEATURE_WIFI_EN）
 *   2. lvgl_port_lock(0) 获取 LVGL 互斥锁
 *   3. lv_obj_del(lckfb_logo) 删除开机 Logo
 *   4. 创建背景、状态栏、TileView、图标按钮、页面指示点
 *   5. lvgl_port_unlock() 释放锁
 *
 * 函数执行完毕后立即返回，LVGL 渲染任务负责实际绘制。
 * 调用者（main_page_task）在此之后执行 vTaskDelete(NULL)。
 */
void view_main_show(void);
