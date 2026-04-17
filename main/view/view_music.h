/**
 * @file view_music.h
 * @brief 音乐播放器应用 LVGL 界面入口声明
 *
 * ─────────────────────────────────────────────────────────────────
 * 【音乐播放器双界面架构】
 *
 *   本应用由两个可切换的界面组成（均共享同一个 icon_in_obj 根容器）：
 *
 *   界面 1：文件库界面（Library）
 *     - 文件夹选择按钮（弹出 s_folder_page 覆盖层）
 *     - 选曲下拉框（lv_dropdown，列出当前目录 MP3 文件）
 *     - 音量滑块（0~100）
 *     - "进入播放器"按钮（切换到界面 2）
 *
 *   界面 2：播放器界面（Player）
 *     - FFT 频谱可视化（20 个柱形 Bar，100 ms 刷新）
 *     - 曲名标签（滚动显示）
 *     - 进度条（500 ms 周期更新）
 *     - 播放/暂停、上一曲/下一曲按钮
 *     - "返回文件库"按钮
 *
 * 【FFT 频谱技术说明】
 *   采用 ESP-DSP 库的 dsps_fft2r_fc32_aes3（AES3 硬件加速 FFT）。
 *   音频 PCM 数据通过 music_ctrl_set_pcm_hook() 注入的回调实时采集，
 *   双缓冲（2 × FFT_SIZE=256 采样）避免读写同一缓冲区。
 *   频谱分 20 个频段（非线性划分，对数域）。
 *
 * 【与 music_ctrl 的分层关系】
 *   View 层（本文件）只负责：
 *     - 创建/销毁 LVGL 控件
 *     - 将用户操作转发给 music_ctrl（如 music_ctrl_play_index()）
 *     - 接收 music_ctrl 的事件回调（如 s_on_music_evt）更新 UI
 *   music_ctrl 层负责：
 *     - 扫描目录、维护文件列表
 *     - 控制 audio_player（播放/暂停/切歌）
 *     - 提供进度信息（pcm_bytes_written / file_size）
 *
 * @author Team
 * @date 2026-04-09
 */
#pragma once

#include "lvgl.h"

/**
 * @brief 打开音乐播放器界面（文件库界面为首页）
 *
 * 执行流程：
 *   1. 创建全屏背景容器并赋值 icon_in_obj
 *   2. 调用 music_ctrl_init() 初始化 audio_player
 *   3. 注册 s_on_music_evt 事件回调到 music_ctrl
 *   4. 初始化 FFT（dsps_fft2r_init_fc32, Hann 窗）
 *   5. 调用 s_show_library() 构建文件库界面
 *
 * @param e LVGL 事件指针（由按钮点击传入；AI 语音调用时传 NULL）
 */
void view_music_show(lv_event_t *e);
