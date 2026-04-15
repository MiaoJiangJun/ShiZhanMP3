/**
 * @file music_ctrl.c
 * @brief 音乐播放控制层实现，封装 audio_player 与 SD 卡操作，不依赖 LVGL。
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

/* ------------------------------------------------------------------ */
/* MP3 同步字扫描（从 ui_music.c 移植，变量名改为 snake_case）        */
/* ------------------------------------------------------------------ */

#define S_SYNC_SCAN_LIMIT 8192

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

static esp_err_t s_mute_fn(AUDIO_PLAYER_MUTE_SETTING setting)
{
    bsp_codec_mute_set(setting == AUDIO_PLAYER_MUTE);
    if (setting == AUDIO_PLAYER_UNMUTE) {
        bsp_codec_volume_set(s_volume, NULL);
    }
    return ESP_OK;
}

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

/* lv_async_call 负载：在 LVGL 上下文派发 MUSIC_EVT_TRACK_CHANGED */
typedef struct { int32_t index; } s_async_track_t;

static void s_async_track_changed(void *arg)
{
    s_async_track_t *p = (s_async_track_t *)arg;
    if (s_cb) {
        s_cb(MUSIC_EVT_TRACK_CHANGED, &p->index);
    }
    free(p);
}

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

    /* 探测 ID3v2 标签范围 */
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

    long audio_size   = (long)s_file_size - audio_start;
    if (audio_size < 0) audio_size = 0;
    long seek_offset  = audio_start + (long)((int64_t)audio_size * slider_val / 1000);
    long synced_pos   = s_find_sync(fp, seek_offset, (long)s_file_size);
    fseek(fp, synced_pos, SEEK_SET);

    int32_t duration_s = (int32_t)((int64_t)s_file_size * 8 / 128000);
    if (duration_s <= 0) duration_s = 1;
    int32_t target_s   = duration_s * slider_val / 1000;
    s_pcm_written = (size_t)((int64_t)target_s * s_sample_rate * s_channels * (s_bits / 8));

    ESP_LOGI(TAG, "seek: val=%d target=%ds synced_pos=%ld", (int)slider_val, (int)target_s, synced_pos);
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
void ai_play(void)
{
    audio_player_state_t st = audio_player_get_state();
    if (st == AUDIO_PLAYER_STATE_IDLE && s_file_count > 0) {
        s_play_index_internal(s_current_index);
    } else if (st == AUDIO_PLAYER_STATE_PAUSE) {
        audio_player_resume();
    }
}

void ai_pause(void)
{
    if (audio_player_get_state() == AUDIO_PLAYER_STATE_PLAYING) {
        audio_player_pause();
    }
}

void ai_resume(void)
{
    if (audio_player_get_state() == AUDIO_PLAYER_STATE_PAUSE) {
        audio_player_resume();
    }
}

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
