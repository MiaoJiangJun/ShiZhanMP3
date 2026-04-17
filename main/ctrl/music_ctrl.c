/**
 * @file music_ctrl.c
 * @brief 音乐播放控制层实现，封装 audio_player 与 SD 卡操作，不依赖 LVGL。
 *
 * ## 模块架构
 * ```
 *  ┌──────────────────────────────────────────────────────────────┐
 *  │                      music_ctrl（本文件）                     │
 *  │                                                              │
 *  │  文件列表：s_file_list[]  s_file_count  s_current_index     │
 *  │  进度追踪：s_pcm_written  s_file_size  s_sample_rate ...    │
 *  │                                                              │
 *  │  ┌───────────────────────────────────────────────────────┐  │
 *  │  │ audio_player（第三方库）  Core-1, Priority=6          │  │
 *  │  │  ├─ 解码线程：libhelix MP3 解码 → PCM 数据            │  │
 *  │  │  └─ 写回调：s_write_fn() → bsp_i2s_write() + 钩子   │  │
 *  │  └───────────────────────────────────────────────────────┘  │
 *  └──────────────────────────────────────────────────────────────┘
 * ```
 *
 * ## 关键数据流
 *  SD卡 MP3文件 → audio_player_play(fp) → libhelix解码 → s_write_fn
 *             → bsp_i2s_write（硬件输出） + s_pcm_written++ + PCM钩子
 *
 * ## 进度条估算原理
 *  s_pcm_written / (s_sample_rate × s_channels × s_bits/8) = 已播放秒数
 *  进度 = 已播放秒数 / 总时长秒数
 *  总时长由文件大小和平均比特率（128kbps）估算，忽略 ID3 标签偏差。
 */
#include "music_ctrl.h"
#include "esp32_s3_szp.h"
#include "audio_player.h"
#include "esp_log.h"
#include "lvgl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include <stdlib.h>
#include <dirent.h>
#include <strings.h>
#include <math.h>

static const char *TAG = "music_ctrl";

#define S_MAX_DIR_LEN  256   /* 目录路径最大长度 */
#define S_MAX_PATH_LEN 512   /* 完整文件路径最大长度（目录 + '/' + 文件名） */

/* ---------- 内部状态 ---------- */
static char    s_dir_path[S_MAX_DIR_LEN]                = {0};
static char   *s_file_list[MUSIC_MAX_FILES]              = {NULL};
static int32_t s_file_count                              = 0;
static int32_t s_current_index                           = 0;

static audio_player_config_t s_player_cfg               = {0};
static uint8_t               s_volume                   = VOLUME_DEFAULT;

/* PCM 进度追踪 */
static size_t   s_pcm_written       = 0;
static size_t   s_file_size         = 0;
static uint32_t s_sample_rate       = 44100;
static uint8_t  s_channels          = 2;
static uint8_t  s_bits              = 16;

/* LVGL 层回调 */
static music_cb_t s_cb = NULL;

/* PCM 钩子（view 层 FFT 频谱图使用） */
static music_pcm_hook_t s_pcm_hook = NULL;

/* ------------------------------------------------------------------ */
/* 文件列表管理                                                        */
/* ------------------------------------------------------------------ */

/**
 * @brief 释放内部文件列表的所有 strdup 分配的字符串，并重置计数器。
 */
static void s_free_file_list(void)
{
    for (int32_t i = 0; i < s_file_count; i++) {
        free(s_file_list[i]);
        s_file_list[i] = NULL;
    }
    s_file_count    = 0;
    s_current_index = 0;
}

int32_t music_ctrl_scan_dir(const char *dir_path)
{
    s_free_file_list();

    if (!dir_path || strlen(dir_path) == 0) return 0;

    strncpy(s_dir_path, dir_path, S_MAX_DIR_LEN - 1);
    s_dir_path[S_MAX_DIR_LEN - 1] = '\0';

    DIR *dir = opendir(dir_path);
    if (!dir) {
        ESP_LOGE(TAG, "opendir failed: %s", dir_path);
        return 0;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && s_file_count < MUSIC_MAX_FILES) {
        if (ent->d_type != DT_REG) continue;
        const char *ext = strrchr(ent->d_name, '.');
        if (!ext) continue;
        ext++;
        if (strcasecmp(ext, "mp3") != 0) continue;

        s_file_list[s_file_count] = strdup(ent->d_name);
        if (s_file_list[s_file_count]) {
            s_file_count++;
        }
    }
    closedir(dir);

    ESP_LOGI(TAG, "scan_dir: %d mp3 files in %s", (int)s_file_count, dir_path);
    return s_file_count;
}

int32_t music_ctrl_get_file_count(void) { return s_file_count; }

const char *music_ctrl_get_filename(int32_t index)
{
    if (index < 0 || index >= s_file_count) return NULL;
    return s_file_list[index];
}

int32_t music_ctrl_get_current_index(void) { return s_current_index; }

/* ================================================================
 * MP3 帧头同步字扫描算法
 * ================================================================
 *
 * ## 背景知识：MP3 帧结构
 * MP3 文件由连续的「帧」组成，每帧以 4 字节帧头开始：
 *   Byte0: 0xFF
 *   Byte1: 0xEX（高5位全1 = 同步字，低3位含 MPEG版本/Layer）
 *   Byte2: 比特率 | 采样率 | Padding | Private
 *   Byte3: 声道模式 | Mode Extension | Copyright | Original | Emphasis
 *
 * ## s_frame_header_valid() — 帧头合法性验证
 * 验证规则（过滤保留/非法值）：
 *   ① Byte0 == 0xFF，Byte1 高5位 == 0xE0（同步字）
 *   ② Byte1[4:3] != 0x01（过滤 MPEG 2.5 保留版本号）
 *   ③ Byte1[2:1] != 0x00（过滤 Layer 保留值）
 *   ④ Byte2[7:4] != 0x0F（过滤「free bitrate」和非法比特率）
 *   ⑤ Byte2[3:2] != 0x03（过滤非法采样率）
 *   ⑥ Byte3[1:0] != 0x02（过滤非法声道模式）
 * 全部通过才认为是合法帧头。
 *
 * ## s_find_sync() — 滑动窗口扫描
 * 算法步骤：
 *   1. 从起始位置 pos 以 516 字节窗口向后扫描
 *   2. 在窗口内逐字节查找 0xFF 同步字
 *   3. 发现候选帧头后调用 s_frame_header_valid() 验证
 *   4. 验证通过 → 返回该位置（跳转准确）
 *   5. 窗口尾部留 3 字节重叠（to_read - 3 步进），避免帧头跨窗口边界被错过
 *   6. 总扫描距离超过 S_SYNC_SCAN_LIMIT=8192 字节则放弃，返回原始 pos
 *      （防止在非法数据区无限扫描）
 *
 * ## 为何需要此算法
 * seek 按字节偏移跳转后，落点几乎必然在帧内部（非帧头）。
 * 若直接从该位置解码，libhelix 会产生噪声甚至崩溃。
 * 扫描到最近的合法帧头后再传给 audio_player_play()，
 * 确保从干净帧边界开始解码。
 * ================================================================ */

/** 最大同步字扫描范围（字节），超出此范围放弃对齐返回原始偏移 */
#define S_SYNC_SCAN_LIMIT 8192

/**
 * @brief 验证 4 字节 MP3 帧头是否合法（过滤保留/非法字段组合）。
 * @param h  指向候选帧头首字节的指针（至少 4 字节有效）
 * @return true 表示合法帧头；false 表示需继续扫描
 */
static bool s_frame_header_valid(const uint8_t *h)
{
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0)         return false;
    if (((h[1] >> 3) & 0x03) == 0x01)                   return false;
    if (((h[1] >> 1) & 0x03) == 0x00)                   return false;
    if (((h[2] >> 4) & 0x0F) == 0x0F)                   return false;
    if (((h[2] >> 2) & 0x03) == 0x03)                   return false;
    if ((h[3] & 0x03) == 0x02)                           return false;
    return true;
}

/**
 * @brief 从 pos 起扫描文件，找到最近的合法 MP3 帧头位置。
 * @param fp         已打开的文件指针
 * @param pos        搜索起始字节偏移
 * @param file_size  文件总大小（字节），用于防止越界
 * @return 合法帧头的字节偏移；若扫描超限则返回原始 pos
 */
static long s_find_sync(FILE *fp, long pos, long file_size)
{
    uint8_t buf[516];
    long scan = pos;
    while (scan < file_size - 4 && (scan - pos) < S_SYNC_SCAN_LIMIT) {
        long   remain  = (file_size - 4) - scan;
        size_t to_read = (sizeof(buf) < (size_t)remain) ? sizeof(buf) : (size_t)remain;
        if (to_read < 4) break;
        fseek(fp, scan, SEEK_SET);
        size_t got = fread(buf, 1, to_read, fp);
        if (got < 4) break;
        for (size_t k = 0; k < got - 3; k++) {
            if (buf[k] == 0xFF && (buf[k + 1] & 0xE0) == 0xE0) {
                if (s_frame_header_valid(&buf[k])) {
                    return scan + (long)k;
                }
            }
        }
        scan += (long)got - 3;
    }
    return pos;
}

/* ------------------------------------------------------------------ */
/* 播放执行                                                            */
/* ------------------------------------------------------------------ */

/**
 * @brief 构造完整路径并启动播放指定索引文件（内部函数）。
 *
 * 打开文件后调用 `audio_player_play(fp)`，文件句柄所有权转移给
 * audio_player 库，库在播放结束后负责 fclose。
 * 同时重置 `s_pcm_written = 0` 使进度条从头开始。
 *
 * @param index 文件列表内部索引（已在各调用点校验合法性）
 */
static void s_play_index_internal(int32_t index)
{
    if (index < 0 || index >= s_file_count) return;

    char path[S_MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/%s", s_dir_path, s_file_list[index]);

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        ESP_LOGE(TAG, "fopen failed: %s", path);
        return;
    }

    fseek(fp, 0, SEEK_END);
    s_file_size  = (size_t)ftell(fp);
    s_pcm_written = 0;
    fseek(fp, 0, SEEK_SET);

    ESP_LOGI(TAG, "play_index(%d): %s size=%zu", (int)index, path, s_file_size);
    audio_player_play(fp);
}

/* ------------------------------------------------------------------ */
/* audio_player 底层回调（由 audio_player 任务调用，非 LVGL 上下文）  */
/* ------------------------------------------------------------------ */

/**
 * @brief 静音/取消静音回调，由 audio_player 在播放开始/结束时调用。
 *
 * 取消静音时同步恢复音量，避免音量被其他路径意外清零。
 *
 * @param setting AUDIO_PLAYER_MUTE / AUDIO_PLAYER_UNMUTE
 * @return ESP_OK
 */
static esp_err_t s_mute_fn(AUDIO_PLAYER_MUTE_SETTING setting)
{
    bsp_codec_mute_set(setting == AUDIO_PLAYER_MUTE);
    if (setting == AUDIO_PLAYER_UNMUTE) {
        bsp_codec_volume_set(s_volume, NULL);
    }
    return ESP_OK;
}

/**
 * @brief I2S 写回调：将解码后的 PCM 数据送到硬件，并维护进度计数器和 FFT 钩子。
 *
 * 执行路径（audio_player 解码任务，非 LVGL 上下文）：
 *   1. `bsp_i2s_write()` — 将 PCM 写入 I2S DMA 缓冲区
 *   2. `s_pcm_written += *written` — 累计已输出字节数（用于进度估算）
 *   3. 若注册了 `s_pcm_hook`，将原始 int16_t 样本传给 View 层 FFT
 *
 * @param buf         PCM 数据缓冲区
 * @param len         请求写入字节数
 * @param written     [out] 实际写入字节数
 * @param timeout_ms  I2S 写超时
 * @return ESP_OK 或 bsp_i2s_write 的错误码
 */
static esp_err_t s_write_fn(void *buf, size_t len, size_t *written, uint32_t timeout_ms)
{
    esp_err_t ret = bsp_i2s_write(buf, len, written, timeout_ms);
    s_pcm_written += *written;
    /* 通知 PCM 钩子（仅在已注册且有数据时调用） */
    if (s_pcm_hook && *written > 0) {
        s_pcm_hook((const int16_t *)buf, (int32_t)(*written / sizeof(int16_t)));
    }
    return ret;
}

/**
 * @brief 时钟配置回调：audio_player 解析到新 MP3 帧头时调用，用于配置 codec 采样率。
 *
 * 缓存 rate/bits/channels 到模块静态变量，供进度估算公式使用。
 * （不同 MP3 文件可能有不同的采样率，切换时 audio_player 会重新调用此函数。）
 *
 * @param rate  采样率（Hz），如 44100/22050
 * @param bits  位深，通常为 16
 * @param ch    声道模式：I2S_SLOT_MODE_MONO / I2S_SLOT_MODE_STEREO
 * @return ESP_OK 或 codec 配置失败的错误码
 */
static esp_err_t s_clk_fn(uint32_t rate, uint32_t bits, i2s_slot_mode_t ch)
{
    esp_err_t ret = bsp_codec_set_fs(rate, bits, ch);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "codec set_fs failed: rate=%lu bits=%lu ch=%d",
                 (unsigned long)rate, (unsigned long)bits, (int)ch);
        return ret;
    }
    s_sample_rate = rate;
    s_bits        = (uint8_t)bits;
    s_channels    = (ch == I2S_SLOT_MODE_MONO) ? 1u : 2u;
    return ESP_OK;
}

/** lv_async_call 负载：携带新曲目索引，在 LVGL 上下文中安全派发 MUSIC_EVT_TRACK_CHANGED */
typedef struct { int32_t index; } s_async_track_t;

/**
 * @brief lv_async_call 执行体，在 LVGL 任务上下文中通知 View 层曲目已切换。
 * @param arg 堆分配的 s_async_track_t*，本函数负责释放。
 */
static void s_async_track_changed(void *arg)
{
    s_async_track_t *p = (s_async_track_t *)arg;
    if (s_cb) {
        s_cb(MUSIC_EVT_TRACK_CHANGED, &p->index);
    }
    free(p);
}

/**
 * @brief audio_player 事件回调（运行于 audio_player 内部任务，非 LVGL 上下文）。
 *
 * 事件处理逻辑：
 *   - IDLE（当前曲目播放完毕）：
 *       切换到下一首文件（循环），通过 lv_async_call 通知 LVGL 层更新 UI
 *   - PLAYING：使能功放（pa_en(1)）
 *   - PAUSE：关闭功放（pa_en(0)）防止输出噪声
 *
 * @param ctx audio_player 回调上下文（含 audio_event 字段）
 */
static void s_audio_player_cb(audio_player_cb_ctx_t *ctx)
{
    switch (ctx->audio_event) {
    case AUDIO_PLAYER_CALLBACK_EVENT_IDLE:
        if (s_file_count == 0) break;
        s_current_index = (s_current_index + 1) % s_file_count;
        s_play_index_internal(s_current_index);
        /* 通知 LVGL 层切换了曲目 */
        if (s_cb) {
            s_async_track_t *p = malloc(sizeof(s_async_track_t));
            if (p) {
                p->index = s_current_index;
                lv_async_call(s_async_track_changed, p);
            }
        }
        break;

    case AUDIO_PLAYER_CALLBACK_EVENT_PLAYING:
        pa_en(1);
        break;

    case AUDIO_PLAYER_CALLBACK_EVENT_PAUSE:
        pa_en(0);
        break;

    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* 公共接口实现                                                        */
/* ------------------------------------------------------------------ */

esp_err_t music_ctrl_init(music_cb_t cb)
{
    s_cb    = cb;
    s_volume = VOLUME_DEFAULT;

    s_player_cfg.mute_fn      = s_mute_fn;
    s_player_cfg.write_fn     = s_write_fn;
    s_player_cfg.clk_set_fn   = s_clk_fn;
    s_player_cfg.priority     = 6;
    s_player_cfg.coreID       = 1;

    esp_err_t ret;
    ret = audio_player_new(s_player_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "audio_player_new failed: %d", (int)ret);
        return ret;
    }
    ret = audio_player_callback_register(s_audio_player_cb, NULL);
    ESP_LOGI(TAG, "music_ctrl_init OK");
    return ret;
}

void music_ctrl_play_index(int32_t index)
{
    if (index < 0 || index >= s_file_count) return;
    s_current_index = index;
    s_play_index_internal(index);
}

void music_ctrl_pause(void)
{
    audio_player_pause();
}

void music_ctrl_resume(void)
{
    audio_player_resume();
}

void music_ctrl_next(void)
{
    if (s_file_count == 0) return;
    s_current_index = (s_current_index + 1) % s_file_count;
    s_play_index_internal(s_current_index);
}

void music_ctrl_prev(void)
{
    if (s_file_count == 0) return;
    s_current_index = (s_current_index - 1 + s_file_count) % s_file_count;
    s_play_index_internal(s_current_index);
}

/* ================================================================
 * music_ctrl_seek() 快进/快退算法说明
 * ================================================================
 *
 * ## 输入
 *   slider_val: 0（文件起始）~ 1000（文件末尾）的整数进度值
 *
 * ## 算法步骤
 *
 * 步骤 1：探测并跳过 ID3v2 标签
 *   MP3 文件通常以 ID3v2 标签起始（包含专辑/歌手/封面等元数据），
 *   真正的音频数据在标签之后。若不跳过标签，比例定位将出现偏差。
 *
 *   ID3v2 头格式（10 字节）：
 *     Byte 0-2: 'I' 'D' '3'（魔数）
 *     Byte 3-4: 版本号（2.x/3.0/4.0）
 *     Byte 5:   标志字节
 *     Byte 6-9: 标签大小（Syncsafe Integer，每字节只用低 7 位）
 *
 *   Syncsafe Integer 解码（防止误同步到标签内容）：
 *     id3_sz = (hdr[6]&0x7F)<<21 | (hdr[7]&0x7F)<<14
 *            | (hdr[8]&0x7F)<<7  | (hdr[9]&0x7F)
 *     audio_start = 10 + id3_sz   （整个 ID3v2 块长度）
 *
 *   若文件无 ID3v2 标签（魔数不匹配），则 audio_start = 0，
 *   从文件起始开始计算音频偏移。
 *
 * 步骤 2：按比例计算字节偏移
 *   audio_size   = file_size - audio_start
 *   seek_offset  = audio_start + audio_size × slider_val / 1000
 *
 * 步骤 3：MP3 帧头同步字对齐
 *   seek_offset 通常落在某帧的中间字节。
 *   调用 s_find_sync(fp, seek_offset, file_size) 向后扫描最近合法帧头，
 *   得到 synced_pos，确保从完整帧开始解码，避免译码噪声。
 *
 * 步骤 4：更新 s_pcm_written（进度条同步）
 *   按 128kbps 恒定比特率估算总时长，据此计算 slider_val 对应的
 *   已播放 PCM 字节数，使进度条在 seek 后立即显示正确位置：
 *     duration_s  = file_size × 8 / 128000
 *     target_s    = duration_s × slider_val / 1000
 *     s_pcm_written = target_s × sample_rate × channels × (bits/8)
 *
 *   注：对 VBR（可变比特率）文件此估算有偏差，但足以保证视觉连续性。
 *
 * 步骤 5：重新调用 audio_player_play(fp)
 *   文件指针已定位到 synced_pos，audio_player 将从该位置开始解码。
 *   旧播放会话被自动停止并替换。
 * ================================================================ */
void music_ctrl_seek(int32_t slider_val)
{
    if (s_file_size == 0) return;

    char path[S_MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/%s", s_dir_path, s_file_list[s_current_index]);

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        ESP_LOGE(TAG, "seek: fopen failed: %s", path);
        return;
    }

    /* 步骤1：探测 ID3v2 标签范围，定位真实音频起点 */
    uint8_t id3_hdr[10];
    long audio_start = 0;
    if (fread(id3_hdr, 1, 10, fp) == 10 &&
        id3_hdr[0] == 'I' && id3_hdr[1] == 'D' && id3_hdr[2] == '3') {
        uint32_t id3_sz = ((uint32_t)(id3_hdr[6] & 0x7F) << 21) |
                          ((uint32_t)(id3_hdr[7] & 0x7F) << 14) |
                          ((uint32_t)(id3_hdr[8] & 0x7F) << 7)  |
                           (uint32_t)(id3_hdr[9] & 0x7F);
        audio_start = 10L + (long)id3_sz;
    }

    /* 步骤2：比例定位到目标字节 */
    long audio_size   = (long)s_file_size - audio_start;
    if (audio_size < 0) audio_size = 0;
    long seek_offset  = audio_start + (long)((int64_t)audio_size * slider_val / 1000);

    /* 步骤3：帧头同步字对齐（必须，否则解码噪声） */
    long synced_pos   = s_find_sync(fp, seek_offset, (long)s_file_size);
    fseek(fp, synced_pos, SEEK_SET);

    /* 步骤4：更新进度计数器（按 128kbps CBR 估算，VBR 有偏差但可接受） */
    int32_t duration_s = (int32_t)((int64_t)s_file_size * 8 / 128000);
    if (duration_s <= 0) duration_s = 1;
    int32_t target_s   = duration_s * slider_val / 1000;
    s_pcm_written = (size_t)((int64_t)target_s * s_sample_rate * s_channels * (s_bits / 8));

    ESP_LOGI(TAG, "seek: val=%d target=%ds synced_pos=%ld", (int)slider_val, (int)target_s, synced_pos);
    /* 步骤5：重新启动播放，fp 所有权转给 audio_player */
    audio_player_play(fp);
}

void music_ctrl_set_volume(uint8_t vol)
{
    s_volume = vol;
    bsp_codec_volume_set(vol, NULL);
}

uint8_t music_ctrl_get_volume(void)      { return s_volume; }
size_t  music_ctrl_get_pcm_bytes_written(void) { return s_pcm_written; }
size_t  music_ctrl_get_file_size(void)   { return s_file_size; }
uint32_t music_ctrl_get_sample_rate(void){ return s_sample_rate; }
uint8_t music_ctrl_get_channels(void)    { return s_channels; }
uint8_t music_ctrl_get_bits(void)        { return s_bits; }

void music_ctrl_deinit(void)
{
    audio_player_delete();
    s_free_file_list();
    bsp_sdcard_unmount();
    s_cb       = NULL;
    s_pcm_hook = NULL;
    ESP_LOGI(TAG, "deinit OK");
}

void music_ctrl_set_pcm_hook(music_pcm_hook_t hook)
{
    s_pcm_hook = hook;
}

/* ------------------------------------------------------------------ */
/* AI 语音控制接口（在 LVGL 任务上下文中调用）                        */
/* ------------------------------------------------------------------ */
/* 以下函数由 AI 语音识别服务在识别到播放/暂停/上下首指令时调用。    */
/* 运行于 LVGL 任务上下文，可直接操作 audio_player 和调用 lv_async_call。 */

/** @brief AI 指令：开始播放（空闲状态则从当前曲目播放；暂停状态则恢复）*/
void ai_play(void)
{
    audio_player_state_t st = audio_player_get_state();
    if (st == AUDIO_PLAYER_STATE_IDLE && s_file_count > 0) {
        s_play_index_internal(s_current_index);
    } else if (st == AUDIO_PLAYER_STATE_PAUSE) {
        audio_player_resume();
    }
}

/** @brief AI 指令：暂停播放（仅在播放中状态有效）*/
void ai_pause(void)
{
    if (audio_player_get_state() == AUDIO_PLAYER_STATE_PLAYING) {
        audio_player_pause();
    }
}

/** @brief AI 指令：恢复播放（仅在暂停状态有效）*/
void ai_resume(void)
{
    if (audio_player_get_state() == AUDIO_PLAYER_STATE_PAUSE) {
        audio_player_resume();
    }
}

/** @brief AI 指令：切换到上一首（若当前正在播放则立即切换；并通知 LVGL 更新 UI）*/
void ai_prev_music(void)
{
    if (s_file_count == 0) return;
    s_current_index = (s_current_index - 1 + s_file_count) % s_file_count;
    if (audio_player_get_state() == AUDIO_PLAYER_STATE_PLAYING) {
        s_play_index_internal(s_current_index);
    }
    /* 通知 LVGL 层 */
    if (s_cb) {
        s_async_track_t *p = malloc(sizeof(s_async_track_t));
        if (p) {
            p->index = s_current_index;
            lv_async_call(s_async_track_changed, p);
        }
    }
}

void ai_next_music(void)
{
    if (s_file_count == 0) return;
    s_current_index = (s_current_index + 1) % s_file_count;
    if (audio_player_get_state() == AUDIO_PLAYER_STATE_PLAYING) {
        s_play_index_internal(s_current_index);
    }
    if (s_cb) {
        s_async_track_t *p = malloc(sizeof(s_async_track_t));
        if (p) {
            p->index = s_current_index;
            lv_async_call(s_async_track_changed, p);
        }
    }
}

void ai_volume_up(void)
{
    s_volume = (s_volume <= 90) ? (s_volume + 10) : 100;
    bsp_codec_volume_set(s_volume, NULL);
}

void ai_volume_down(void)
{
    s_volume = (s_volume >= 10) ? (s_volume - 10) : 0;
    bsp_codec_volume_set(s_volume, NULL);
}
