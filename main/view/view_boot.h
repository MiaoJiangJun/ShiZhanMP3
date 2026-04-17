/**
 * @file view_boot.h
 * @brief 开机 Logo 旋转动画入口声明
 *
 * 【职责说明】
 *   本模块在系统上电后第一个被调用（bsp_lvgl_start() 之后立即调用），
 *   负责在屏幕中央显示立创开发板 Logo，并播放 5 圈旋转动画。
 *
 * 【与旧代码的关系】
 *   替代了旧版 ui_boot.c 中的 lv_gui_start() 函数。
 *   新名称 view_boot_show() 符合「模块名_动词_宾语」命名规范。
 *
 * 【调用时序】
 *   app_main()
 *     → bsp_lvgl_start()     ← LVGL 任务已启动
 *     → view_boot_show()     ← 在此创建 Logo 控件并启动动画
 *     → xTaskCreate(...)     ← 背景任务启动
 *
 * 【线程安全】
 *   内部使用 lvgl_port_lock / unlock，调用者无需持有 LVGL 互斥锁。
 */
#pragma once

/**
 * @brief 在屏幕中央显示旋转 Logo 开机动画
 *
 * 创建一个 lv_img 控件（显示 image_lckfb_logo），以图片中心(60,60)为轴
 * 播放 0→3600（即 360.0°）旋转动画，循环 5 次，每次 200 ms。
 *
 * 全部 5 圈的预计播放时长：200 ms × 5 = 1000 ms（约 1 秒）。
 * 实际开机时间由 power_music_task（播放 sword.pcm）决定，通常 2~3 秒。
 *
 * 注意：此函数调用后 Logo 控件依然存在于屏幕上，
 *        view_main_show() 中会负责调用 lv_obj_del(lckfb_logo) 清理它。
 */
void view_boot_show(void);
