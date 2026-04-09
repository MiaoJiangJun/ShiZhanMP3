/**
 * @file avi_service.h
 * @brief AVI 文件格式服务层：头部写入、帧追加、idx1 索引、文件结束回填
 *
 * 本模块封装 RIFF/AVI 文件格式的读写逻辑，供 camera_ctrl 调用。
 * 支持 MJPEG 视频流 + PCM 音频流双流录制。
 * 本层严禁包含任何 LVGL 代码，无 RTOS 任务创建。
 *
 * @author Team
 * @date 2026-04-09
 */

#pragma once

#include <stdint.h>
#include <stdio.h>
#include "esp_err.h"

/* ================================================================
 *  AVI 固定偏移常量（由 avi_service_write_header 写入 324 字节头部后确定）
 * ================================================================ */
#define AVI_RIFF_SIZE_OFFSET      4    /**< RIFF 块总大小字段的文件偏移 */
#define AVI_AVIH_OFFSET           32   /**< avih 数据起始文件偏移 */
#define AVI_STRH_OFFSET           108  /**< 视频 strh 数据起始文件偏移 */
#define AVI_MOVI_OFFSET           312  /**< LIST 'movi' 起始文件偏移 */
#define AVI_AUDIO_STRH_OFFSET     232  /**< 音频 strh 数据起始文件偏移 */
#define AVI_AUDIO_DWLEN_OFFSET    264  /**< 音频 strh.dwLength 字段文件偏移 */

/* ================================================================
 *  音频格式参数
 *
 *  bsp_codec_set_fs(16000, 16, 2) 重配 I2S 为 16-bit 2ch。
 *  ES7210 时分复用 4ch，每次 bsp_get_feed_data(2048B) 阻塞 32ms，
 *  输出 256 组 4ch 数据，逻辑采样率 = 256/0.032s = 8000 Hz。
 * ================================================================ */
#define AVI_TARGET_FPS            15   /**< 目标录制帧率 */
#define AVI_AUDIO_SAMPLE_RATE     8000 /**< 实际音频采样率（Hz）*/
#define AVI_AUDIO_CHANNELS        2    /**< 声道数（立体声） */
#define AVI_AUDIO_BITS            16   /**< 位深 */
#define AVI_AUDIO_BLOCK_ALIGN     (AVI_AUDIO_CHANNELS * AVI_AUDIO_BITS / 8)       /**< 4 字节/帧 */
#define AVI_AUDIO_BYTE_RATE       (AVI_AUDIO_SAMPLE_RATE * AVI_AUDIO_BLOCK_ALIGN) /**< 32000 B/s */
#define AVI_AUDIO_BUF_SIZE        (32 * 1024) /**< StreamBuffer 大小（约 500ms）*/

/* ================================================================
 *  idx1 索引条目结构（16 字节/条，符合 AVI RIFF 规范）
 * ================================================================ */
#define AVI_IDX1_MAX_ENTRIES      10000 /**< 最大索引条目数（5min@15fps ≈ 9000 条，留余量）*/

/**
 * @brief AVI idx1 块单条索引结构体
 */
typedef struct {
    uint8_t  ckid[4];    /**< "00dc"（视频帧）或 "01wb"（音频块）*/
    uint32_t dw_flags;   /**< 0x10=KEYFRAME（视频），0x00（音频）*/
    uint32_t dw_offset;  /**< chunk FOURCC 相对 AVI_MOVI_OFFSET 的字节偏移 */
    uint32_t dw_length;  /**< chunk 数据大小（不含 8 字节 chunk 头）*/
} avi_idx1_entry_t;

/* ================================================================
 *  AVI 上下文结构体（录制期间持有录制状态）
 * ================================================================ */
typedef struct {
    FILE              *fp;               /**< AVI 文件指针 */
    uint32_t           frame_count;      /**< 已录制视频帧数 */
    uint32_t           audio_samples;    /**< 已录制立体声采样块数 */
    uint32_t           start_tick;       /**< 录制开始 tick（用于计算实际帧率）*/
    avi_idx1_entry_t  *idx1_buf;         /**< idx1 索引缓冲区（PSRAM 分配）*/
    uint32_t           idx1_count;       /**< 已填充的索引条目数 */
    uint32_t           idx1_capacity;    /**< 索引缓冲区容量（条目数）*/
} avi_ctx_t;

/**
 * @brief 初始化 AVI 上下文并写入 324 字节固定文件头
 *
 * 调用后 ctx->fp 处于可追加写入状态，首帧数据从文件偏移 324 开始。
 * idx1_buf 从 PSRAM 分配：分配失败时写入继续，仅禁用 idx1（seek 失效）。
 *
 * @param[out] ctx 由调用者分配的上下文结构体指针
 * @param[in]  fp  已打开的文件指针（以 "wb" 模式打开）
 * @param[in]  w   视频帧宽度（像素）
 * @param[in]  h   视频帧高度（像素）
 * @return
 *      - ESP_OK:   头部写入成功
 *      - ESP_ERR_INVALID_ARG: 参数为 NULL
 */
esp_err_t avi_service_open(avi_ctx_t *ctx, FILE *fp, uint16_t w, uint16_t h);

/**
 * @brief 追加一个 MJPEG 视频帧到 AVI 文件（"00dc" chunk）
 *
 * 同步将 JPEG 数据写入文件，并向 idx1 缓冲区追加一条索引。
 *
 * @param[in,out] ctx      AVI 上下文
 * @param[in]     jpg_data JPEG 编码数据指针
 * @param[in]     jpg_len  JPEG 数据长度（字节）
 */
void avi_service_append_video(avi_ctx_t *ctx, const uint8_t *jpg_data, size_t jpg_len);

/**
 * @brief 追加一个 PCM 音频块到 AVI 文件（"01wb" chunk）
 *
 * @param[in,out] ctx      AVI 上下文
 * @param[in]     pcm_data PCM 音频数据指针
 * @param[in]     pcm_len  音频数据长度（字节）
 */
void avi_service_append_audio(avi_ctx_t *ctx, const uint8_t *pcm_data, size_t pcm_len);

/**
 * @brief 回填所有占位字段、写入 idx1 索引并关闭文件
 *
 * 该函数必须在录制停止后调用一次，完成 AVI 文件的合法化。
 * 调用后 ctx->fp 被置为 NULL，idx1_buf 被释放。
 *
 * @param[in,out] ctx AVI 上下文
 */
void avi_service_finalize(avi_ctx_t *ctx);
