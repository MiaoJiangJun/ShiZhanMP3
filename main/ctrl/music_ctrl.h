/**
 * @file music_ctrl.h
 * @brief 音乐播放控制层，封装 audio_player 库与 SD 卡文件扫描，不依赖 LVGL。
 *
 * ## 模块职责
 * 本模块是音乐播放功能的唯一 Controller：
 *   - 扫描 SD 卡目录中的 .mp3 文件，维护内部文件列表
 *   - 封装 `audio_player` 库（播放/暂停/恢复/切换/seek）
 *   - 通过 `music_cb_t` 事件回调（lv_async_call）将状态变化通知 LVGL 层
 *   - 提供 PCM 钩子接口，供 View 层 FFT 频谱图实时采集原始音频数据
 *
 * ## 线程模型
 * ```
 *  audio_player 内部任务（Core-1）
 *    ├─► s_write_fn()   → I2S 输出 + s_pcm_written 计数 + PCM 钩子
 *    ├─► s_clk_fn()     → 采样率/位深/声道数配置
 *    └─► s_audio_player_cb() → IDLE → 切换下一首
 *                                     └─ lv_async_call(s_async_track_changed)
 *
 *  LVGL 任务（事件回调在此执行，可直接操作 UI）
 *    └─► music_cb_t(MUSIC_EVT_TRACK_CHANGED, &new_index)
 *        music_cb_t(MUSIC_EVT_PLAYING / MUSIC_EVT_PAUSED)
 * ```
 *
 * ## Seek 原理（简述）
 * `music_ctrl_seek(0-1000)` 基于文件大小比例估算字节偏移，
 * 跳过 ID3v2 标签，然后用 MP3 帧头同步字算法对齐到最近合法帧头。
 * 详细说明见 music_ctrl.c 中的算法注释块。
 */
#pragma once

#include "esp_err.h"
#include <stdint.h>
#include <stddef.h>

/** 最大 MP3 文件数量 */
#define MUSIC_MAX_FILES 50

/** 默认音量 */
#ifndef VOLUME_DEFAULT
#define VOLUME_DEFAULT 60
#endif

/** 音乐控制层事件类型 */
typedef enum {
    MUSIC_EVT_TRACK_CHANGED, /**< 自动切换到下一首，param: int32_t* (新索引) */
    MUSIC_EVT_PLAYING,       /**< 开始播放 / 恢复播放 */
    MUSIC_EVT_PAUSED,        /**< 暂停 */
} music_evt_t;

/** 事件回调函数类型（在 LVGL 任务上下文中调用） */
typedef void (*music_cb_t)(music_evt_t evt, void *param);

/**
 * @brief 初始化 audio_player 库，注册内部回调。
 *        对应原 mp3_player_init()。
 * @param cb  可选的 LVGL 层事件回调，传 NULL 则不通知 LVGL
 * @return ESP_OK 或错误码
 */
esp_err_t music_ctrl_init(music_cb_t cb);

/**
 * @brief 扫描目录中的 MP3 文件，结果保存到内部列表。
 * @param dir_path  目录路径（如 "/sdcard/music"）
 * @return 找到的文件数量
 */
int32_t music_ctrl_scan_dir(const char *dir_path);

/** @brief 获取已扫描的文件数量 */
int32_t music_ctrl_get_file_count(void);

/**
 * @brief 获取指定索引的文件名（仅文件名，不含路径）
 * @return 静态字符串指针；索引越界时返回 NULL
 */
const char *music_ctrl_get_filename(int32_t index);

/** @brief 播放指定索引的文件；若 index 越界则不操作 */
void music_ctrl_play_index(int32_t index);

/** @brief 暂停播放 */
void music_ctrl_pause(void);

/** @brief 恢复播放 */
void music_ctrl_resume(void);

/** @brief 切换到下一首并播放（或不改变状态） */
void music_ctrl_next(void);

/** @brief 切换到上一首并播放（或不改变状态） */
void music_ctrl_prev(void);

/**
 * @brief 按进度值（0-1000）快进/快退到指定位置。
 * @param slider_val  0 = 开始，1000 = 结束
 */
void music_ctrl_seek(int32_t slider_val);

/** @brief 设置系统音量（0-100） */
void music_ctrl_set_volume(uint8_t vol);

/** @brief 获取当前系统音量 */
uint8_t music_ctrl_get_volume(void);

/** @brief 获取当前播放索引 */
int32_t music_ctrl_get_current_index(void);

/**
 * @brief 进度计算所需的 PCM 写入字节数。
 *        供 view 层的进度定时器读取，无需加锁（单调递增，容忍瞬时不一致）。
 */
size_t  music_ctrl_get_pcm_bytes_written(void);

/** @brief 当前文件大小（字节） */
size_t  music_ctrl_get_file_size(void);

/** @brief 当前采样率（Hz） */
uint32_t music_ctrl_get_sample_rate(void);

/** @brief 当前声道数 */
uint8_t music_ctrl_get_channels(void);

/** @brief 当前位深（bits，通常 16） */
uint8_t music_ctrl_get_bits(void);

/** @brief 释放文件列表内存，删除 audio_player，卸载 SD 卡 */
void music_ctrl_deinit(void);

/* ------------------------------------------------------------------ */
/* PCM 原始数据钩子（供 view 层 FFT 频谱图使用）                      */
/* ------------------------------------------------------------------ */

/**
 * @brief PCM 钩子函数类型。
 *        在 audio_player 写 I2S 回调中调用，运行于 audio 任务上下文（非 LVGL 任务）。
 *        实现必须极短，仅执行 memcpy 到双缓冲区，禁止阻塞。
 * @param[in] samples     int16_t 交错多声道样本（左/右/左/右...）
 * @param[in] num_samples 样本总数（= 帧数 × 声道数）
 */
typedef void (*music_pcm_hook_t)(const int16_t *samples, int32_t num_samples);

/**
 * @brief 注册 PCM 数据钩子，传 NULL 取消注册。
 *        重复调用会覆盖前一个钩子。
 * @param hook  钩子函数指针，或 NULL
 */
void music_ctrl_set_pcm_hook(music_pcm_hook_t hook);
