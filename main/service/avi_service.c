/**
 * @file avi_service.c
 * @brief AVI 文件格式服务层实现
 *
 * 封装 RIFF/AVI MJPEG + PCM 双流文件格式的全套读写操作，
 * 从写头部、追加帧，到录制结束时回填实际帧率并写入 idx1 索引。
 * 本文件不包含任何 LVGL 代码，不创建 RTOS 任务。
 *
 * @author Team
 * @date 2026-04-09
 */

#include "avi_service.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include <inttypes.h>

static const char *TAG = "avi_svc";

/* ================================================================
 *  内部辅助函数：小端格式原子写入
 *  使用 static inline 避免函数调用开销
 * ================================================================ */

static inline void _write_u32le(FILE *fp, uint32_t v)
{
    fwrite(&v, 4, 1, fp);
}

static inline void _write_u16le(FILE *fp, uint16_t v)
{
    fwrite(&v, 2, 1, fp);
}

static inline void _write_fourcc(FILE *fp, const char *cc)
{
    fwrite(cc, 1, 4, fp);
}

/* ================================================================
 * RIFF/AVI 文件格式结构总览（双流 MJPEG + PCM）
 * ================================================================
 *
 * AVI 文件基于 RIFF 容器格式（Resource Interchange File Format）：
 * 所有数据以"chunk"为单位组织，格式：4字节FourCC + 4字节大小 + 数据。
 * 可嵌套的"LIST"chunk 用于组织层级结构。
 *
 *  文件偏移 | Chunk  | 大小  | 说明
 *  ---------|--------|-------|--------------------------------------
 *   0       | RIFF   |  总-8 | 文件首部，类型="AVI "
 *   12      | LIST   |   292 | hdrl 列表（文件头部说明）
 *   24      |  avih  |    56 | 主 AVI 头（帧率/分辨率/流数量）
 *   92      | LIST   |   116 | strl 视频流列表
 *  104      |  strh  |    56 | 视频流头（vids + MJPG）
 *  168      |  strf  |    40 | BITMAPINFOHEADER（宽高/位深）
 *  216      | LIST   |    92 | strl 音频流列表
 *  228      |  strh  |    56 | 音频流头（auds + PCM）
 *  292      |  strf  |    16 | PCMWAVEFORMAT（采样率/通道数）
 *  312      | LIST   |  占位 | movi 媒体数据区（大小录制结束后回填）
 *  324      |  00dc  |  可变 | 第一帧 MJPEG 图像 chunk
 *  ...      |  01wb  |  可变 | 第一段 PCM 音频 chunk
 *  ...      |  00dc  |  可变 | 第二帧 MJPEG ...（视音频交替出现）
 *  末尾     |  idx1  |  可变 | 帧索引块（每帧 16 字节，支持 seek）
 *
 *  chunk 命名规则：
 *    "00dc" => Stream 0（视频流）, Compressed Data（MJPEG）
 *    "01wb" => Stream 1（音频流）, Wave Bytes（PCM）
 *
 * ================================================================
 * finalize 五步回填机制
 * ================================================================
 *  录制期间以下字段写 0 占位，录制结束后通过 fseek 精确回填：
 *
 *  偏移 (宏)               | 字段                   | 回填内容
 *  ------------------------|------------------------|-------------------
 *  AVI_RIFF_SIZE_OFFSET(4) | RIFF.size              | 文件总字节数 - 8
 *  AVI_AVIH_OFFSET+16(48)  | avih.dwTotalFrames     | 实际录制帧数
 *  AVI_STRH_OFFSET+32(140) | 视频strh.dwLength      | 实际录制帧数
 *  AVI_MOVI_OFFSET+4(316)  | movi.size              | movi区域字节数
 *  AVI_AUDIO_DWLEN_OFF(264)| 音频strh.dwLength      | 音频采样块数
 *
 *  额外：用实际录制耗时计算真实帧率：
 *    dwMicroSecPerFrame = elapsed_ms × 1000 / frame_count
 *    视频strh.dwScale = elapsed_ms, dwRate = frame_count × 1000
 *    （dwRate/dwScale 即实际 fps，防止播放速度与录制速度不符）
 * ================================================================ */

/* ================================================================
 *  公开 API 实现
 * ================================================================ */

esp_err_t avi_service_open(avi_ctx_t *ctx, FILE *fp, uint16_t w, uint16_t h)
{
    if (ctx == NULL || fp == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(ctx, 0, sizeof(avi_ctx_t));
    ctx->fp         = fp;
    ctx->start_tick = xTaskGetTickCount();

    /* ---- 分配 idx1 索引缓冲区（PSRAM，约 160KB，仅录制期间占用）---- */
    ctx->idx1_buf = heap_caps_malloc(AVI_IDX1_MAX_ENTRIES * sizeof(avi_idx1_entry_t),
                                     MALLOC_CAP_SPIRAM);
    if (ctx->idx1_buf == NULL) {
        /* 分配失败不中止录制，仅禁用 seek 功能 */
        ESP_LOGW(TAG, "idx1 buf alloc failed, video seek will be disabled");
        ctx->idx1_capacity = 0;
    } else {
        ctx->idx1_capacity = AVI_IDX1_MAX_ENTRIES;
    }

    /* ================================================================
     *  写入 324 字节 AVI 文件头
     *  文件偏移布局（固定，与 avi_service.h 中宏对应）：
     *    4   : RIFF 总大小（占位）
     *   32   : avih 数据（+0 dwMicroSecPerFrame, +16 dwTotalFrames 占位）
     *  108   : 视频 strh 数据（+32 dwLength 占位）
     *  232   : 音频 strh 数据（+32 dwLength@264 占位）
     *  312   : LIST 'movi'（+4 movi 大小占位）
     *  324   : 第一帧数据起始
     * ================================================================ */

    /* ---- RIFF 'AVI ' ---- */
    _write_fourcc(fp, "RIFF");
    _write_u32le(fp, 0);           /* [4] RIFF 总大小（占位） */
    _write_fourcc(fp, "AVI ");

    /* ---- LIST 'hdrl'（含 avih + 视频 strl + 音频 strl，共 292 字节）---- */
    _write_fourcc(fp, "LIST");
    _write_u32le(fp, 292);
    _write_fourcc(fp, "hdrl");

    /* ---- avih chunk（56 字节，@32）---- */
    _write_fourcc(fp, "avih");
    _write_u32le(fp, 56);
    _write_u32le(fp, 1000000u / AVI_TARGET_FPS);         /* dwMicroSecPerFrame */
    _write_u32le(fp, (uint32_t)(AVI_TARGET_FPS * w * h * 3u / 8u)); /* dwMaxBytesPerSec */
    _write_u32le(fp, 0);                                 /* dwPaddingGranularity */
    _write_u32le(fp, 0x10);                              /* dwFlags: AVIF_HASINDEX */
    _write_u32le(fp, 0);                                 /* dwTotalFrames（占位，@48） */
    _write_u32le(fp, 0);                                 /* dwInitialFrames */
    _write_u32le(fp, 2);                                 /* dwStreams: 视频 + 音频 */
    _write_u32le(fp, (uint32_t)(w * h * 3u));            /* dwSuggestedBufferSize */
    _write_u32le(fp, w);                                 /* dwWidth */
    _write_u32le(fp, h);                                 /* dwHeight */
    _write_u32le(fp, 0); _write_u32le(fp, 0);
    _write_u32le(fp, 0); _write_u32le(fp, 0);           /* dwReserved[4] */

    /* ---- LIST 视频 'strl'（116 字节）---- */
    _write_fourcc(fp, "LIST");
    _write_u32le(fp, 116);
    _write_fourcc(fp, "strl");

    /* ---- 视频 strh chunk（56 字节，@108）---- */
    _write_fourcc(fp, "strh");
    _write_u32le(fp, 56);
    _write_fourcc(fp, "vids");                           /* fccType */
    _write_fourcc(fp, "MJPG");                           /* fccHandler */
    _write_u32le(fp, 0);                                 /* dwFlags */
    _write_u16le(fp, 0);                                 /* wPriority */
    _write_u16le(fp, 0);                                 /* wLanguage */
    _write_u32le(fp, 0);                                 /* dwInitialFrames */
    _write_u32le(fp, 1);                                 /* dwScale */
    _write_u32le(fp, AVI_TARGET_FPS);                   /* dwRate */
    _write_u32le(fp, 0);                                 /* dwStart */
    _write_u32le(fp, 0);                                 /* dwLength（占位，@AVI_STRH_OFFSET+32）*/
    _write_u32le(fp, (uint32_t)(w * h * 3u));            /* dwSuggestedBufferSize */
    _write_u32le(fp, 0xffffffffu);                       /* dwQuality */
    _write_u32le(fp, 0);                                 /* dwSampleSize */
    _write_u16le(fp, 0); _write_u16le(fp, 0);           /* rcFrame.left/top */
    _write_u16le(fp, w); _write_u16le(fp, h);           /* rcFrame.right/bottom */

    /* ---- 视频 strf（BITMAPINFOHEADER，40 字节）---- */
    _write_fourcc(fp, "strf");
    _write_u32le(fp, 40);
    _write_u32le(fp, 40);                                /* biSize */
    _write_u32le(fp, w);                                 /* biWidth */
    _write_u32le(fp, h);                                 /* biHeight */
    _write_u16le(fp, 1);                                 /* biPlanes */
    _write_u16le(fp, 24);                                /* biBitCount */
    _write_fourcc(fp, "MJPG");                           /* biCompression */
    _write_u32le(fp, (uint32_t)(w * h * 3u));            /* biSizeImage */
    _write_u32le(fp, 0); _write_u32le(fp, 0);           /* biXPelsPerMeter / biYPelsPerMeter */
    _write_u32le(fp, 0); _write_u32le(fp, 0);           /* biClrUsed / biClrImportant */

    /* ---- LIST 音频 'strl'（92 字节，@212）---- */
    _write_fourcc(fp, "LIST");
    _write_u32le(fp, 92);
    _write_fourcc(fp, "strl");

    /* ---- 音频 strh chunk（56 字节，@232）---- */
    _write_fourcc(fp, "strh");
    _write_u32le(fp, 56);
    _write_fourcc(fp, "auds");                           /* fccType */
    _write_u32le(fp, 1);                                 /* fccHandler: WAVE_FORMAT_PCM */
    _write_u32le(fp, 0);                                 /* dwFlags */
    _write_u16le(fp, 0);                                 /* wPriority */
    _write_u16le(fp, 0);                                 /* wLanguage */
    _write_u32le(fp, 0);                                 /* dwInitialFrames */
    _write_u32le(fp, 1);                                 /* dwScale */
    _write_u32le(fp, AVI_AUDIO_SAMPLE_RATE);             /* dwRate */
    _write_u32le(fp, 0);                                 /* dwStart */
    _write_u32le(fp, 0);                                 /* dwLength（占位，@264）*/
    _write_u32le(fp, AVI_AUDIO_BUF_SIZE / 4);            /* dwSuggestedBufferSize */
    _write_u32le(fp, 0xffffffffu);                       /* dwQuality */
    _write_u32le(fp, AVI_AUDIO_BLOCK_ALIGN);             /* dwSampleSize */
    _write_u16le(fp, 0); _write_u16le(fp, 0);           /* rcFrame.left/top */
    _write_u16le(fp, 0); _write_u16le(fp, 0);           /* rcFrame.right/bottom */

    /* ---- 音频 strf（PCMWAVEFORMAT，16 字节）---- */
    _write_fourcc(fp, "strf");
    _write_u32le(fp, 16);
    _write_u16le(fp, 1);                                 /* wFormatTag: PCM */
    _write_u16le(fp, AVI_AUDIO_CHANNELS);                /* nChannels */
    _write_u32le(fp, AVI_AUDIO_SAMPLE_RATE);             /* nSamplesPerSec */
    _write_u32le(fp, AVI_AUDIO_BYTE_RATE);               /* nAvgBytesPerSec */
    _write_u16le(fp, AVI_AUDIO_BLOCK_ALIGN);             /* nBlockAlign */
    _write_u16le(fp, AVI_AUDIO_BITS);                    /* wBitsPerSample */

    /* ---- LIST 'movi' 起始（@312）---- */
    _write_fourcc(fp, "LIST");
    _write_u32le(fp, 0);                                 /* movi 大小（占位，@316）*/
    _write_fourcc(fp, "movi");
    /* 首帧数据从 @324 开始 */

    fflush(fp);  /* 确保头部数据落盘，防止录制过程中断电丢失头部 */
    ESP_LOGI(TAG, "AVI header written: %"PRIu16"x%"PRIu16, w, h);
    return ESP_OK;
}

void avi_service_append_video(avi_ctx_t *ctx, const uint8_t *jpg_data, size_t jpg_len)
{
    if (ctx == NULL || ctx->fp == NULL || jpg_data == NULL || jpg_len == 0) {
        return;
    }

    long chunk_pos = ftell(ctx->fp);  /* 记录 chunk 起始位置，写入 idx1 */

    _write_fourcc(ctx->fp, "00dc");
    _write_u32le(ctx->fp, (uint32_t)jpg_len);
    fwrite(jpg_data, 1, jpg_len, ctx->fp);
    if (jpg_len & 1u) {
        fputc(0, ctx->fp);  /* RIFF chunk 必须 Word 对齐 */
    }
    ctx->frame_count++;

    /* 追加 idx1 条目（KEYFRAME 标志，MJPEG 每帧均为关键帧）*/
    if (ctx->idx1_buf != NULL && ctx->idx1_count < ctx->idx1_capacity) {
        avi_idx1_entry_t *e = &ctx->idx1_buf[ctx->idx1_count++];
        memcpy(e->ckid, "00dc", 4);
        e->dw_flags  = 0x10u;  /* AVIIF_KEYFRAME */
        /* dwOffset 相对于 LIST 'movi' 起始（AVI_MOVI_OFFSET + 8）*/
        e->dw_offset = (uint32_t)(chunk_pos - (AVI_MOVI_OFFSET + 8));
        e->dw_length = (uint32_t)jpg_len;
    }
}

void avi_service_append_audio(avi_ctx_t *ctx, const uint8_t *pcm_data, size_t pcm_len)
{
    if (ctx == NULL || ctx->fp == NULL || pcm_data == NULL || pcm_len == 0) {
        return;
    }

    long chunk_pos = ftell(ctx->fp);

    _write_fourcc(ctx->fp, "01wb");
    _write_u32le(ctx->fp, (uint32_t)pcm_len);
    fwrite(pcm_data, 1, pcm_len, ctx->fp);
    if (pcm_len & 1u) {
        fputc(0, ctx->fp);
    }
    /* 统计立体声采样块数：pcm_len / (channels × bits/8) */
    ctx->audio_samples += (uint32_t)(pcm_len / AVI_AUDIO_BLOCK_ALIGN);

    /* 追加 idx1 条目（音频块无 KEYFRAME 标志）*/
    if (ctx->idx1_buf != NULL && ctx->idx1_count < ctx->idx1_capacity) {
        avi_idx1_entry_t *e = &ctx->idx1_buf[ctx->idx1_count++];
        memcpy(e->ckid, "01wb", 4);
        e->dw_flags  = 0x00u;
        e->dw_offset = (uint32_t)(chunk_pos - (AVI_MOVI_OFFSET + 8));
        e->dw_length = (uint32_t)pcm_len;
    }
}

void avi_service_finalize(avi_ctx_t *ctx)
{
    if (ctx == NULL || ctx->fp == NULL) {
        return;
    }

    long file_end = ftell(ctx->fp);

    /* ---- 回填 RIFF 总大小 ---- */
    fseek(ctx->fp, AVI_RIFF_SIZE_OFFSET, SEEK_SET);
    _write_u32le(ctx->fp, (uint32_t)(file_end - 8));

    /* ---- 回填 avih.dwTotalFrames ---- */
    fseek(ctx->fp, AVI_AVIH_OFFSET + 16, SEEK_SET);
    _write_u32le(ctx->fp, ctx->frame_count);

    /* ---- 回填 视频 strh.dwLength ---- */
    fseek(ctx->fp, AVI_STRH_OFFSET + 32, SEEK_SET);
    _write_u32le(ctx->fp, ctx->frame_count);

    /* ---- 回填 LIST 'movi' 大小 ---- */
    fseek(ctx->fp, AVI_MOVI_OFFSET + 4, SEEK_SET);
    _write_u32le(ctx->fp, (uint32_t)(file_end - AVI_MOVI_OFFSET - 8));

    /* ---- 回填 音频 strh.dwLength ---- */
    if (ctx->audio_samples > 0) {
        fseek(ctx->fp, AVI_AUDIO_DWLEN_OFFSET, SEEK_SET);
        _write_u32le(ctx->fp, ctx->audio_samples);
    }

    /* ---- 回填实际帧率（解决固定帧率与实际录制帧率不符导致播放速度异常）---- */
    if (ctx->frame_count > 0) {
        uint32_t elapsed_ms = (xTaskGetTickCount() - ctx->start_tick) * portTICK_PERIOD_MS;
        if (elapsed_ms > 0) {
            uint32_t usec_per_frame = (elapsed_ms * 1000u) / ctx->frame_count;
            /* avih.dwMicroSecPerFrame */
            fseek(ctx->fp, AVI_AVIH_OFFSET, SEEK_SET);
            _write_u32le(ctx->fp, usec_per_frame);
            /* 视频 strh.dwScale = elapsed_ms, dwRate = frame_count × 1000
             * 使得 dwRate/dwScale = 实际帧率（fps）*/
            fseek(ctx->fp, AVI_STRH_OFFSET + 20, SEEK_SET);
            _write_u32le(ctx->fp, elapsed_ms);
            _write_u32le(ctx->fp, ctx->frame_count * 1000u);
        }

        /* ---- 诊断日志 ---- */
        uint32_t el_ms        = (xTaskGetTickCount() - ctx->start_tick) * portTICK_PERIOD_MS;
        uint32_t audio_dur_ms = (ctx->audio_samples * 1000u) / AVI_AUDIO_SAMPLE_RATE;
        int32_t  av_diff_ms   = (int32_t)el_ms - (int32_t)audio_dur_ms;
        uint32_t upf          = (el_ms > 0) ? (el_ms * 1000u / ctx->frame_count) : 0;
        ESP_LOGI(TAG,
                 "[FINALIZE] frames=%"PRIu32" elapsed=%"PRIu32"ms"
                 " fps=%"PRIu32".%02"PRIu32" usec/f=%"PRIu32,
                 ctx->frame_count, el_ms,
                 (ctx->frame_count * 1000u) / el_ms,
                 ((ctx->frame_count * 100000u) / el_ms) % 100,
                 upf);
        ESP_LOGI(TAG,
                 "[FINALIZE] audio_samples=%"PRIu32" audio_dur=%"PRIu32"ms"
                 " AV_diff=%"PRId32"ms",
                 ctx->audio_samples, audio_dur_ms, av_diff_ms);
        if (av_diff_ms > 500 || av_diff_ms < -500) {
            ESP_LOGW(TAG, "[FINALIZE] AV sync off by %"PRId32"ms!", av_diff_ms);
        }
    }

    /* ---- 写入 idx1 chunk（文件末尾）---- */
    if (ctx->idx1_buf != NULL && ctx->idx1_count > 0) {
        fseek(ctx->fp, 0, SEEK_END);
        uint32_t idx1_data_size = ctx->idx1_count * 16u;
        _write_fourcc(ctx->fp, "idx1");
        _write_u32le(ctx->fp, idx1_data_size);
        fwrite(ctx->idx1_buf, 16, ctx->idx1_count, ctx->fp);

        /* 再次更新 RIFF 总大小（含 idx1 块）*/
        long final_end = ftell(ctx->fp);
        fseek(ctx->fp, AVI_RIFF_SIZE_OFFSET, SEEK_SET);
        _write_u32le(ctx->fp, (uint32_t)(final_end - 8));

        ESP_LOGI(TAG, "idx1 written: %"PRIu32" entries (%"PRIu32" bytes)",
                 ctx->idx1_count, idx1_data_size);
    }

    /* ---- 释放 idx1 缓冲区 ---- */
    if (ctx->idx1_buf != NULL) {
        heap_caps_free(ctx->idx1_buf);
        ctx->idx1_buf      = NULL;
        ctx->idx1_count    = 0;
        ctx->idx1_capacity = 0;
    }

    fclose(ctx->fp);
    ctx->fp = NULL;
    ESP_LOGI(TAG, "AVI finalized: %"PRIu32" frames, file_end=%ld B",
             ctx->frame_count, file_end);
}
