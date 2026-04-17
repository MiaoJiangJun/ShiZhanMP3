/**
 * @file app_ui.h
 * @brief APP 层对外接口声明：View 入口函数 + AI 语音控制接口
 *
 * ─────────────────────────────────────────────────────────────────
 * 【架构地位】
 *   本文件是 APP Layer（main.c）与 View Layer（view_xxx.c）之间的
 *   "公开接口头文件"。main.c 通过包含此文件访问以下函数：
 *
 *     view_boot_show()   ← 显示开机动画
 *     view_main_show()   ← 显示主界面（在 main_page_task 中调用）
 *     ai_open_iconN()    ← AI 语音命令"打开第N个应用"
 *     ai_tuichu()        ← AI 语音命令"退出当前应用"
 *
 * 【AI 语音控制接口设计说明】
 *   以下 ai_xxx() 函数是供语音识别模块（sr_model）直接调用的扁平接口。
 *   它们本质上是 view_xxx_show() 的包装器，隐藏了 LVGL 事件参数（e=NULL）。
 *   之所以在此单独定义而非让语音模块直接调用 view_xxx_show()，
 *   是为了在接口边界做参数校验（当前为 NULL 校验），后续可扩展为
 *   "应用状态前置检查"（例如：摄像头未初始化时拦截 ai_open_icon4()）。
 *
 * ─────────────────────────────────────────────────────────────────
 * @author Team
 * @date 2026-04-09
 */
#pragma once

/* ================================================================
 * 开机与主界面
 * ================================================================ */

/** @brief 显示开机 Logo 旋转动画（在 app_main 中直接调用）*/
void view_boot_show(void);

/** @brief 显示主界面图标网格（在 main_page_task 等待音乐完成后调用）*/
void view_main_show(void);

/* ================================================================
 * AI 语音控制接口
 * 命名约定：ai_ 前缀表示由语音识别模块调用的控制函数
 * ================================================================ */

/** @brief AI 控制：进入某个应用（保留接口，当前未使用）*/
void ai_gui_in(void);

/** @brief AI 控制：退出当前应用（等同于用户按返回按钮）*/
void ai_gui_out(void);

/** @brief AI 控制：开始播放音乐（需先已打开音乐播放器）*/
void ai_play(void);

/** @brief AI 控制：暂停播放音乐 */
void ai_pause(void);

/** @brief AI 控制：恢复暂停的音乐（注意与 ai_play 区别：play 从头/列表起，resume 从暂停处继续）*/
void ai_resume(void);

/** @brief AI 控制：切换到上一首 */
void ai_prev_music(void);

/** @brief AI 控制：切换到下一首 */
void ai_next_music(void);

/** @brief AI 控制：音量增加（每次增加 10%）*/
void ai_volume_up(void);

/** @brief AI 控制：音量减小（每次减少 10%）*/
void ai_volume_down(void);

/** @brief AI 控制：打开应用 1（姿态传感器）*/
void ai_open_icon1(void);

/** @brief AI 控制：打开应用 2（音乐播放器）*/
void ai_open_icon2(void);

/** @brief AI 控制：打开应用 3（SD 卡文件浏览）*/
void ai_open_icon3(void);

/** @brief AI 控制：打开应用 4（摄像头）*/
void ai_open_icon4(void);

/** @brief AI 控制：打开应用 5（WiFi 设置）*/
void ai_open_icon5(void);

/** @brief AI 控制：打开应用 6（蓝牙设置）*/
void ai_open_icon6(void);

/** @brief AI 控制：打开应用 7（小说阅读器）*/
void ai_open_icon7(void);

/** @brief AI 控制：退出当前应用，返回主界面 */
void ai_tuichu(void);

