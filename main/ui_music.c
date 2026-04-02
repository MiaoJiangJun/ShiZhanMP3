/*********************  第2个图标 音乐播放器 *************************************/
#include "app_ui_common.h"
#include "audio_player.h"
#include "string.h"
#include <stdlib.h>
#include <dirent.h>
#include <sys/stat.h>
#include <strings.h>

static const char *TAG = "ui_music";

// ========== 自定义 MP3 文件列表管理 ==========
#define MAX_MP3_FILES 50
#define MAX_PATH_LEN  256

static char mp3_dir_path[MAX_PATH_LEN] = {0};
static char *mp3_file_list[MAX_MP3_FILES];
static int  mp3_file_count = 0;
static int  mp3_current_index = 0;

static audio_player_config_t player_config = {0};
static uint8_t g_sys_volume = VOLUME_DEFAULT;

// ========== 进度追踪变量 ==========
static size_t  current_file_size = 0;
static int     current_sample_rate = 44100;
static int     current_channels = 2;
static int     current_bits = 16;
static size_t  pcm_bytes_written = 0;
static bool    is_user_seeking = false;

// ========== 播放界面 UI 元素 ==========
static lv_obj_t *music_list = NULL;
static lv_obj_t *label_play_pause;
static lv_obj_t *btn_play_pause;
static lv_obj_t *volume_slider;
static lv_obj_t *music_title_label;
static lv_obj_t *btn_music_back;
static lv_obj_t *btn_folder_select;
static lv_obj_t *label_folder_select;
static lv_obj_t *progress_slider = NULL;
static lv_obj_t *label_time_cur = NULL;
static lv_obj_t *label_time_total = NULL;
static lv_timer_t *progress_timer = NULL;

// ========== 文件夹选择覆盖层 UI 元素 ==========
static lv_obj_t *folder_select_page = NULL;
static lv_obj_t *folder_list;
static lv_obj_t *folder_path_label;
static lv_obj_t *bottom_bar;
static lv_obj_t *selected_btn = NULL;

static struct {
    int depth;
    char current[MAX_PATH_LEN];
} folder_nav;

// ========== MP3 文件列表管理函数 ==========

static void free_mp3_file_list(void)
{
    for (int i = 0; i < mp3_file_count; i++) {
        if (mp3_file_list[i]) {
            free(mp3_file_list[i]);
            mp3_file_list[i] = NULL;
        }
    }
    mp3_file_count = 0;
    mp3_current_index = 0;
}

static int scan_mp3_files(const char *dir_path)
{
    free_mp3_file_list();

    DIR *dir = opendir(dir_path);
    if (!dir) {
        ESP_LOGE(TAG, "Failed to open directory: %s", dir_path);
        return 0;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && mp3_file_count < MAX_MP3_FILES) {
        if (ent->d_type != DT_DIR) {
            const char *dot = strrchr(ent->d_name, '.');
            if (dot && strcasecmp(dot, ".mp3") == 0) {
                mp3_file_list[mp3_file_count] = strdup(ent->d_name);
                if (mp3_file_list[mp3_file_count]) {
                    mp3_file_count++;
                }
            }
        }
    }
    closedir(dir);

    strncpy(mp3_dir_path, dir_path, MAX_PATH_LEN - 1);
    mp3_dir_path[MAX_PATH_LEN - 1] = '\0';
    mp3_current_index = 0;

    ESP_LOGI(TAG, "Found %d mp3 files in %s", mp3_file_count, dir_path);
    return mp3_file_count;
}

static int get_mp3_full_path(int index, char *buf, size_t len)
{
    if (index < 0 || index >= mp3_file_count) return 0;
    snprintf(buf, len, "%s/%s", mp3_dir_path, mp3_file_list[index]);
    return 1;
}

static void mp3_next(void)
{
    if (mp3_file_count == 0) return;
    mp3_current_index = (mp3_current_index + 1) % mp3_file_count;
}

static void mp3_prev(void)
{
    if (mp3_file_count == 0) return;
    mp3_current_index = (mp3_current_index - 1 + mp3_file_count) % mp3_file_count;
}

static void mp3_set_index(int index)
{
    if (index >= 0 && index < mp3_file_count) {
        mp3_current_index = index;
    }
}

// ========== 播放与音频回调 ==========

/**
 * 校验 4 字节 MPEG 音频帧头的合法性，排除 MP3 音频数据中的假同步字。
 *
 * MPEG 帧头结构（4 字节 / 32 位）：
 *   [31:21] 同步字（全1）  [20:19] 版本  [18:17] 层  [16] 保护
 *   [15:12] 比特率索引     [11:10] 采样率索引  [9] 填充  [8] 私有
 *   [7:6]   声道模式       [5:4]  模式扩展    [3] 版权  [2] 原版  [1:0] 强调
 */
static bool mp3_frame_header_valid(const uint8_t *h)
{
    // 同步字：byte0 全1，byte1 高3位全1
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) return false;
    // MPEG 版本 bits[4:3] of h[1]：0b01 = 保留（非法）
    if (((h[1] >> 3) & 0x03) == 0x01) return false;
    // Layer bits[2:1] of h[1]：0b00 = 保留（非法）
    if (((h[1] >> 1) & 0x03) == 0x00) return false;
    // 比特率索引 bits[7:4] of h[2]：0b1111 = 禁止
    if (((h[2] >> 4) & 0x0F) == 0x0F) return false;
    // 采样率索引 bits[3:2] of h[2]：0b11 = 保留（非法）
    if (((h[2] >> 2) & 0x03) == 0x03) return false;
    // 强调 bits[1:0] of h[3]：0b10 = 保留（非法）
    if ((h[3] & 0x03) == 0x02) return false;
    return true;
}

/**
 * 从 pos 向后扫描最多 MP3_SYNC_SCAN_LIMIT 字节，找到第一个通过 4 字节帧头校验的位置。
 * 返回找到的文件偏移；若找不到则返回 pos 本身。调用后 fp 位置不确定，需由调用方重新 fseek。
 *
 * 使用 4 字节完整校验（而非仅 2 字节 0xFF 0xEx），与 Helix 解码器同标准，可将假同步字误判降至接近零。
 */
#define MP3_SYNC_SCAN_LIMIT 8192
static long mp3_find_sync(FILE *fp, long pos, long file_size)
{
    uint8_t buf[516];  // 512 有效 + 3 字节跨界重叠
    long scan = pos;
    while (scan < file_size - 4 && (scan - pos) < MP3_SYNC_SCAN_LIMIT) {
        long remain = (file_size - 4) - scan;
        size_t to_read = (sizeof(buf) < (size_t)remain) ? sizeof(buf) : (size_t)remain;
        if (to_read < 4) break;
        fseek(fp, scan, SEEK_SET);
        size_t got = fread(buf, 1, to_read, fp);
        if (got < 4) break;
        for (size_t k = 0; k < got - 3; k++) {
            if (buf[k] == 0xFF && (buf[k + 1] & 0xE0) == 0xE0) {
                if (mp3_frame_header_valid(&buf[k])) {
                    long found = scan + (long)k;
                    ESP_LOGI(TAG, "sync_scan: valid header at %ld (+%ld from seek_offset) "
                             "hdr=[%02X %02X %02X %02X]",
                             found, found - pos,
                             buf[k], buf[k+1], buf[k+2], buf[k+3]);
                    return found;
                }
                // 发现假同步字，继续扫描
                ESP_LOGD(TAG, "sync_scan: false sync at %ld hdr=[%02X %02X %02X %02X]",
                         scan + (long)k,
                         buf[k], buf[k+1], buf[k+2], buf[k+3]);
            }
        }
        scan += (long)got - 3;  // 重叠 3 字节，防止帧头跨越缓冲区边界被漏掉
    }
    ESP_LOGW(TAG, "sync_scan: no valid header within %d bytes, fallback to pos=%ld",
             MP3_SYNC_SCAN_LIMIT, pos);
    return pos;
}

static void play_index(int index)
{
    char filename[MAX_PATH_LEN];
    if (!get_mp3_full_path(index, filename, sizeof(filename))) {
        ESP_LOGE(TAG, "play_index(%d): cannot resolve path", index);
        return;
    }

    FILE *fp = fopen(filename, "rb");
    if (!fp) {
        ESP_LOGE(TAG, "play_index(%d): failed to open '%s'", index, filename);
        return;
    }

    fseek(fp, 0, SEEK_END);
    current_file_size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    pcm_bytes_written = 0;

    // 探测 ID3v2 标签大小，仅用于日志（is_mp3() 会自动跳过）
    uint8_t peek[10];
    long audio_start = 0;
    if (fread(peek, 1, 10, fp) == 10 &&
        peek[0] == 'I' && peek[1] == 'D' && peek[2] == '3') {
        uint32_t id3_size = ((uint32_t)(peek[6] & 0x7F) << 21) |
                            ((uint32_t)(peek[7] & 0x7F) << 14) |
                            ((uint32_t)(peek[8] & 0x7F) << 7)  |
                             (uint32_t)(peek[9] & 0x7F);
        audio_start = 10L + (long)id3_size;
    }
    fseek(fp, 0, SEEK_SET); // is_mp3() 需要从 0 开始检测

    ESP_LOGI(TAG, "play_index(%d): '%s' size=%lu audio_start=%ld sr=%d ch=%d bits=%d",
             index, filename,
             (unsigned long)current_file_size, audio_start,
             current_sample_rate, current_channels, current_bits);

    audio_player_play(fp);
}

static esp_err_t _audio_player_mute_fn(AUDIO_PLAYER_MUTE_SETTING setting)
{
    esp_err_t ret = ESP_OK;
    bsp_codec_mute_set(setting == AUDIO_PLAYER_MUTE ? true : false);
    if (setting == AUDIO_PLAYER_UNMUTE) {
        bsp_codec_volume_set(g_sys_volume, NULL);
    }
    return ret;
}

static esp_err_t _audio_player_write_fn(void *audio_buffer, size_t len, size_t *bytes_written, uint32_t timeout_ms)
{
    esp_err_t ret = bsp_i2s_write(audio_buffer, len, bytes_written, timeout_ms);
    pcm_bytes_written += *bytes_written;
    return ret;
}

static esp_err_t _audio_player_std_clock(uint32_t rate, uint32_t bits_cfg, i2s_slot_mode_t ch)
{
    esp_err_t ret = bsp_codec_set_fs(rate, bits_cfg, ch);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set codec fs: rate=%lu bits=%lu ch=%d ret=%d",
                 (unsigned long)rate,
                 (unsigned long)bits_cfg,
                 (int)ch,
                 (int)ret);
        return ret;
    }

    current_sample_rate = rate;
    current_bits = bits_cfg;
    current_channels = (ch == I2S_SLOT_MODE_MONO) ? 1 : 2;

    ESP_LOGI(TAG, "Audio clock set: rate=%lu bits=%lu ch=%d",
             (unsigned long)rate,
             (unsigned long)bits_cfg,
             current_channels);

    return ESP_OK;
}

static void _audio_player_callback(audio_player_cb_ctx_t *ctx)
{
    ESP_LOGI(TAG, "ctx->audio_event = %d", ctx->audio_event);
    switch (ctx->audio_event) {
    case AUDIO_PLAYER_CALLBACK_EVENT_IDLE: {
        ESP_LOGI(TAG, "AUDIO_PLAYER_REQUEST_IDLE");
        if (mp3_file_count == 0) break;
        mp3_next();
        ESP_LOGI(TAG, "playing index '%d'", mp3_current_index);
        play_index(mp3_current_index);
        lvgl_port_lock(0);
        if (music_list) lv_dropdown_set_selected(music_list, mp3_current_index);
        lvgl_port_unlock();
        break;
    }
    case AUDIO_PLAYER_CALLBACK_EVENT_PLAYING:
        ESP_LOGI(TAG, "AUDIO_PLAYER_REQUEST_PLAY");
        pa_en(1);
        break;
    case AUDIO_PLAYER_CALLBACK_EVENT_PAUSE:
        ESP_LOGI(TAG, "AUDIO_PLAYER_REQUEST_PAUSE");
        pa_en(0);
        break;
    default:
        break;
    }
}

// ========== mp3播放器初始化 ==========

void mp3_player_init(void)
{
    player_config.mute_fn = _audio_player_mute_fn;
    player_config.write_fn = _audio_player_write_fn;
    player_config.clk_set_fn = _audio_player_std_clock;
    player_config.priority = 6;
    player_config.coreID = 1;

    ESP_ERROR_CHECK(audio_player_new(player_config));
    ESP_ERROR_CHECK(audio_player_callback_register(_audio_player_callback, NULL));
}

// ========== 进度条辅助函数 ==========

static void format_time(int seconds, char *buf, size_t len)
{
    int m = seconds / 60;
    int s = seconds % 60;
    snprintf(buf, len, "%d:%02d", m, s);
}

static void progress_timer_cb(lv_timer_t *timer)
{
    if (is_user_seeking) return;

    audio_player_state_t state = audio_player_get_state();
    if (state != AUDIO_PLAYER_STATE_PLAYING) return;

    // 计算已播放秒数
    int bytes_per_sample = current_bits / 8;
    int bytes_per_sec = current_sample_rate * current_channels * bytes_per_sample;
    if (bytes_per_sec == 0) return;
    int elapsed_s = (int)(pcm_bytes_written / bytes_per_sec);

    // 估算总时长 (假设 128kbps)
    int duration_s = (int)(current_file_size * 8 / 128000);
    if (duration_s <= 0) duration_s = 1;

    int progress = (int)((int64_t)elapsed_s * 1000 / duration_s);
    if (progress > 1000) progress = 1000;

    if (progress_slider) lv_slider_set_value(progress_slider, progress, LV_ANIM_ON);

    char buf[16];
    if (label_time_cur) {
        format_time(elapsed_s, buf, sizeof(buf));
        lv_label_set_text(label_time_cur, buf);
    }
    if (label_time_total) {
        format_time(duration_s, buf, sizeof(buf));
        lv_label_set_text(label_time_total, buf);
    }
}

static void progress_slider_pressed_cb(lv_event_t *e)
{
    is_user_seeking = true;
}

static void progress_slider_released_cb(lv_event_t *e)
{
    if (!progress_slider || current_file_size == 0) {
        is_user_seeking = false;
        return;
    }

    int val = lv_slider_get_value(progress_slider);  // 0~1000

    char filename[MAX_PATH_LEN];
    if (!get_mp3_full_path(mp3_current_index, filename, sizeof(filename))) {
        ESP_LOGE(TAG, "seek: cannot resolve path for index %d", mp3_current_index);
        is_user_seeking = false;
        return;
    }

    FILE *fp = fopen(filename, "rb");
    if (!fp) {
        ESP_LOGE(TAG, "seek: failed to open '%s'", filename);
        is_user_seeking = false;
        return;
    }

    // ① 探测 ID3v2 标签范围，确保 seek 目标落在纯音频数据区内
    uint8_t id3_hdr[10];
    long audio_start = 0;
    if (fread(id3_hdr, 1, 10, fp) == 10 &&
        id3_hdr[0] == 'I' && id3_hdr[1] == 'D' && id3_hdr[2] == '3') {
        uint32_t id3_size = ((uint32_t)(id3_hdr[6] & 0x7F) << 21) |
                            ((uint32_t)(id3_hdr[7] & 0x7F) << 14) |
                            ((uint32_t)(id3_hdr[8] & 0x7F) << 7)  |
                             (uint32_t)(id3_hdr[9] & 0x7F);
        audio_start = 10L + (long)id3_size;
        ESP_LOGI(TAG, "seek: ID3v2 found, id3_size=%lu audio_start=%ld",
                 (unsigned long)id3_size, audio_start);
    }

    // ② 按进度比例计算目标字节偏移（限定在音频数据区）
    long audio_size = (long)current_file_size - audio_start;
    if (audio_size < 0) audio_size = 0;
    long seek_offset = audio_start + (long)((int64_t)audio_size * val / 1000);

    // ③ 从 seek_offset 向前扫描最近的 MP3 帧同步字，降低解码器初期产生 status error -6 的概率
    long synced_pos = mp3_find_sync(fp, seek_offset, (long)current_file_size);

    ESP_LOGI(TAG, "seek: val=%d/1000 audio_start=%ld raw_offset=%ld synced_offset=%ld file=%lu",
             val, audio_start, seek_offset, synced_pos, (unsigned long)current_file_size);

    // ④ 将 fp 定位到同步字处；is_mp3() 在 aplay_file() 内会检测到 synced_pos > id3_end，从而保留此位置
    fseek(fp, synced_pos, SEEK_SET);

    // ⑤ 估算对应的已播放 PCM 字节数，用于进度显示（以原始 seek_offset 比例估算更准确）
    int duration_s = (int)(current_file_size * 8 / 128000);
    if (duration_s <= 0) duration_s = 1;
    int target_s = duration_s * val / 1000;
    int bytes_per_sample = current_bits / 8;
    pcm_bytes_written = (size_t)target_s * current_sample_rate * current_channels * bytes_per_sample;

    ESP_LOGI(TAG, "seek: target_time=%ds pcm_bytes=%lu sr=%d ch=%d bits=%d",
             target_s, (unsigned long)pcm_bytes_written,
             current_sample_rate, current_channels, current_bits);

    // ⑥ 直接发 PLAY 请求，audio_player 会中断当前解码并从 synced_pos 开始（不经过 IDLE 回调）
    audio_player_play(fp);
    lv_label_set_text_static(label_play_pause, LV_SYMBOL_PAUSE);

    is_user_seeking = false;
}

// ========== 按钮样式 ==========

typedef struct {
    lv_style_t style_bg;
    lv_style_t style_focus_no_outline;
} button_style_t;

static button_style_t g_btn_styles;

static button_style_t *ui_button_styles(void)
{
    return &g_btn_styles;
}

static void ui_button_style_init(void)
{
    lv_style_init(&g_btn_styles.style_focus_no_outline);
    lv_style_set_outline_width(&g_btn_styles.style_focus_no_outline, 0);

    lv_style_init(&g_btn_styles.style_bg);
    lv_style_set_bg_opa(&g_btn_styles.style_bg, LV_OPA_100);
    lv_style_set_bg_color(&g_btn_styles.style_bg, lv_color_make(255, 255, 255));
    lv_style_set_shadow_width(&g_btn_styles.style_bg, 0);
}

// ========== 播放器界面回调 ==========

static void btn_play_pause_cb(lv_event_t *event)
{
    lv_obj_t *btn = lv_event_get_target(event);
    lv_obj_t *lab = (lv_obj_t *)btn->user_data;

    if (mp3_file_count == 0) return;

    audio_player_state_t state = audio_player_get_state();
    printf("state=%d\n", state);
    if (state == AUDIO_PLAYER_STATE_IDLE) {
        lvgl_port_lock(0);
        lv_label_set_text_static(lab, LV_SYMBOL_PAUSE);
        lvgl_port_unlock();
        play_index(mp3_current_index);
    } else if (state == AUDIO_PLAYER_STATE_PAUSE) {
        lvgl_port_lock(0);
        lv_label_set_text_static(lab, LV_SYMBOL_PAUSE);
        lvgl_port_unlock();
        audio_player_resume();
    } else if (state == AUDIO_PLAYER_STATE_PLAYING) {
        lvgl_port_lock(0);
        lv_label_set_text_static(lab, LV_SYMBOL_PLAY);
        lvgl_port_unlock();
        audio_player_pause();
    }
}

static void btn_prev_next_cb(lv_event_t *event)
{
    if (mp3_file_count == 0) return;

    bool is_next = (bool)event->user_data;
    if (is_next) {
        ESP_LOGI(TAG, "btn next");
        mp3_next();
    } else {
        ESP_LOGI(TAG, "btn prev");
        mp3_prev();
    }

    lvgl_port_lock(0);
    if (music_list) lv_dropdown_set_selected(music_list, mp3_current_index);
    lvgl_port_unlock();

    audio_player_state_t state = audio_player_get_state();
    printf("prev_next_state=%d\n", state);
    if (state == AUDIO_PLAYER_STATE_IDLE) {
        // Nothing to do
    } else if (state == AUDIO_PLAYER_STATE_PAUSE) {
        ESP_LOGI(TAG, "playing index '%d'", mp3_current_index);
        play_index(mp3_current_index);
        audio_player_pause();
    } else if (state == AUDIO_PLAYER_STATE_PLAYING) {
        ESP_LOGI(TAG, "playing index '%d'", mp3_current_index);
        play_index(mp3_current_index);
    }
}

static void volume_slider_cb(lv_event_t *event)
{
    lv_obj_t *slider = lv_event_get_target(event);
    int volume = lv_slider_get_value(slider);
    bsp_codec_volume_set(volume, NULL);
    g_sys_volume = volume;
    ESP_LOGI(TAG, "volume '%d'", volume);
}

static void music_list_cb(lv_event_t *event)
{
    if (!music_list) return;
    uint16_t index = lv_dropdown_get_selected(music_list);
    ESP_LOGI(TAG, "switching index to '%d'", index);
    mp3_set_index(index);

    audio_player_state_t state = audio_player_get_state();
    if (state == AUDIO_PLAYER_STATE_PAUSE) {
        play_index(index);
        audio_player_pause();
    } else if (state == AUDIO_PLAYER_STATE_PLAYING) {
        play_index(index);
    }
}

// ========== 文件夹选择界面 ==========

static void folder_btn_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);

    // 取消之前的高亮
    if (selected_btn) {
        lv_obj_set_style_bg_opa(selected_btn, LV_OPA_TRANSP, 0);
    }

    // 高亮当前选中
    selected_btn = btn;
    lv_obj_set_style_bg_opa(selected_btn, LV_OPA_50, 0);
    lv_obj_set_style_bg_color(selected_btn, lv_color_hex(0x4fc3f7), 0);

    // 显示底部操作栏
    lv_obj_clear_flag(bottom_bar, LV_OBJ_FLAG_HIDDEN);
}

static void folder_list_bg_click_cb(lv_event_t *e)
{
    // 点击列表空白区域，取消选中并隐藏操作栏
    if (selected_btn) {
        lv_obj_set_style_bg_opa(selected_btn, LV_OPA_TRANSP, 0);
        selected_btn = NULL;
    }
    lv_obj_add_flag(bottom_bar, LV_OBJ_FLAG_HIDDEN);
}

static void refresh_folder_list(void)
{
    lv_obj_clean(folder_list);
    selected_btn = NULL;
    lv_obj_add_flag(bottom_bar, LV_OBJ_FLAG_HIDDEN);

    lv_label_set_text(folder_path_label, folder_nav.current);

    DIR *dir = opendir(folder_nav.current);
    if (!dir) {
        ESP_LOGE(TAG, "Failed to open dir: %s", folder_nav.current);
        lv_list_add_text(folder_list, "无法打开目录");
        return;
    }

    struct dirent *ent;
    bool has_folder = false;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_type == DT_DIR) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            lv_obj_t *btn = lv_list_add_btn(folder_list, LV_SYMBOL_DIRECTORY, ent->d_name);
            lv_obj_t *icon = lv_obj_get_child(btn, 0);
            lv_obj_set_style_text_font(icon, &lv_font_montserrat_24, 0);
            lv_obj_add_event_cb(btn, folder_btn_cb, LV_EVENT_CLICKED, NULL);
            has_folder = true;
        }
    }
    closedir(dir);

    if (!has_folder) {
        lv_list_add_text(folder_list, "（无子文件夹）");
    }
}

static void btn_folder_enter_cb(lv_event_t *e)
{
    if (!selected_btn) return;

    const char *folder_name = lv_list_get_btn_text(folder_list, selected_btn);
    if (!folder_name) return;

    // 检查路径是否会溢出
    size_t cur_len = strlen(folder_nav.current);
    size_t name_len = strlen(folder_name);
    if (cur_len + 1 + name_len >= MAX_PATH_LEN) {
        ESP_LOGW(TAG, "Path too long, cannot enter folder");
        return;
    }

    snprintf(folder_nav.current + cur_len, MAX_PATH_LEN - cur_len, "/%s", folder_name);
    folder_nav.depth++;

    lvgl_port_lock(0);
    refresh_folder_list();
    lvgl_port_unlock();
}

static void btn_folder_confirm_cb(lv_event_t *e)
{
    // 如果选中了某个文件夹，则以该文件夹为目标目录
    char target_path[MAX_PATH_LEN + MAX_PATH_LEN];
    if (selected_btn) {
        const char *folder_name = lv_list_get_btn_text(folder_list, selected_btn);
        if (folder_name) {
            snprintf(target_path, sizeof(target_path), "%s/%s", folder_nav.current, folder_name);
        } else {
            strncpy(target_path, folder_nav.current, sizeof(target_path) - 1);
            target_path[sizeof(target_path) - 1] = '\0';
        }
    } else {
        strncpy(target_path, folder_nav.current, sizeof(target_path) - 1);
        target_path[sizeof(target_path) - 1] = '\0';
    }

    // 如果正在播放，先暂停
    audio_player_state_t state = audio_player_get_state();
    if (state == AUDIO_PLAYER_STATE_PLAYING) {
        audio_player_pause();
    }

    // 扫描目标目录中的 mp3 文件
    scan_mp3_files(target_path);

    lvgl_port_lock(0);

    // 关闭文件夹选择覆盖层
    lv_obj_del(folder_select_page);
    folder_select_page = NULL;

    // 更新文件夹按钮文字
    lv_label_set_text(label_folder_select, mp3_dir_path);

    // 重置播放按钮状态
    lv_label_set_text_static(label_play_pause, LV_SYMBOL_PLAY);

    // 重置进度条
    pcm_bytes_written = 0;
    current_file_size = 0;
    if (progress_slider) lv_slider_set_value(progress_slider, 0, LV_ANIM_OFF);
    if (label_time_cur) lv_label_set_text(label_time_cur, "0:00");
    if (label_time_total) lv_label_set_text(label_time_total, "0:00");

    if (mp3_file_count > 0) {
        if (!music_list) {
            music_list = lv_dropdown_create(icon_in_obj);
            lv_obj_set_style_text_font(music_list, &font_alipuhui20, LV_STATE_ANY);
            lv_obj_set_width(music_list, 200);
            lv_obj_align(music_list, LV_ALIGN_TOP_MID, 0, 74);
            lv_obj_add_event_cb(music_list, music_list_cb, LV_EVENT_VALUE_CHANGED, NULL);
        }
        lv_dropdown_clear_options(music_list);
        for (int i = 0; i < mp3_file_count; i++) {
            lv_dropdown_add_option(music_list, mp3_file_list[i], i);
        }
        lv_dropdown_set_selected(music_list, 0);
    } else {
        if (music_list) {
            lv_obj_del(music_list);
            music_list = NULL;
        }
        lv_label_set_text(label_folder_select, "该文件夹无MP3文件");
    }

    lvgl_port_unlock();
}

static void btn_folder_back_cb(lv_event_t *e)
{
    if (folder_nav.depth > 0) {
        char *last_slash = strrchr(folder_nav.current, '/');
        if (last_slash && last_slash != folder_nav.current) {
            *last_slash = '\0';
        }
        folder_nav.depth--;

        lvgl_port_lock(0);
        refresh_folder_list();
        lvgl_port_unlock();
    } else {
        lvgl_port_lock(0);
        lv_obj_del(folder_select_page);
        folder_select_page = NULL;
        lvgl_port_unlock();
    }
}

static void open_folder_select(void)
{
    folder_nav.depth = 0;
    strncpy(folder_nav.current, SD_MOUNT_POINT, MAX_PATH_LEN - 1);
    folder_nav.current[MAX_PATH_LEN - 1] = '\0';
    selected_btn = NULL;

    lvgl_port_lock(0);

    // 全屏覆盖层
    folder_select_page = lv_obj_create(lv_scr_act());
    lv_obj_set_size(folder_select_page, 320, 240);
    lv_obj_set_style_radius(folder_select_page, 0, 0);
    lv_obj_set_style_pad_all(folder_select_page, 0, 0);
    lv_obj_set_style_border_width(folder_select_page, 0, 0);
    lv_obj_set_style_bg_color(folder_select_page, lv_color_hex(0xffffff), 0);

    // 标题栏
    lv_obj_t *title_bar = lv_obj_create(folder_select_page);
    lv_obj_set_size(title_bar, 320, 40);
    lv_obj_set_style_pad_all(title_bar, 0, 0);
    lv_obj_align(title_bar, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(title_bar, lv_color_hex(0xf87c30), 0);
    lv_obj_set_style_border_width(title_bar, 0, 0);

    // 返回按钮
    lv_obj_t *btn_back = lv_btn_create(title_bar);
    lv_obj_align(btn_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_size(btn_back, 60, 30);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, btn_folder_back_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label_back = lv_label_create(btn_back);
    lv_label_set_text(label_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(label_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(label_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(label_back, LV_ALIGN_CENTER, -10, 0);

    // 路径标签
    folder_path_label = lv_label_create(title_bar);
    lv_label_set_text(folder_path_label, folder_nav.current);
    lv_obj_set_style_text_color(folder_path_label, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(folder_path_label, &font_alipuhui20, 0);
    lv_label_set_long_mode(folder_path_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(folder_path_label, 200);
    lv_obj_align(folder_path_label, LV_ALIGN_CENTER, 20, 0);

    // 文件夹列表
    folder_list = lv_list_create(folder_select_page);
    lv_obj_set_size(folder_list, 320, 160);
    lv_obj_align(folder_list, LV_ALIGN_TOP_LEFT, 0, 40);
    lv_obj_set_style_border_width(folder_list, 0, 0);
    lv_obj_set_style_text_font(folder_list, &font_alipuhui20, 0);
    lv_obj_set_scrollbar_mode(folder_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(folder_list, folder_list_bg_click_cb, LV_EVENT_CLICKED, NULL);

    // 底部操作栏（初始隐藏）
    bottom_bar = lv_obj_create(folder_select_page);
    lv_obj_set_size(bottom_bar, 320, 40);
    lv_obj_align(bottom_bar, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_pad_all(bottom_bar, 5, 0);
    lv_obj_set_style_bg_color(bottom_bar, lv_color_hex(0xeeeeee), 0);
    lv_obj_set_style_border_width(bottom_bar, 0, 0);
    lv_obj_add_flag(bottom_bar, LV_OBJ_FLAG_HIDDEN);

    // [进入] 按钮
    lv_obj_t *btn_enter = lv_btn_create(bottom_bar);
    lv_obj_set_size(btn_enter, 100, 30);
    lv_obj_align(btn_enter, LV_ALIGN_LEFT_MID, 20, 0);
    lv_obj_set_style_bg_color(btn_enter, lv_color_hex(0xf87c30), 0);
    lv_obj_add_event_cb(btn_enter, btn_folder_enter_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label_enter = lv_label_create(btn_enter);
    lv_label_set_text(label_enter, "进入");
    lv_obj_set_style_text_font(label_enter, &font_alipuhui20, 0);
    lv_obj_center(label_enter);

    // [选择] 按钮
    lv_obj_t *btn_confirm = lv_btn_create(bottom_bar);
    lv_obj_set_size(btn_confirm, 100, 30);
    lv_obj_align(btn_confirm, LV_ALIGN_RIGHT_MID, -20, 0);
    lv_obj_set_style_bg_color(btn_confirm, lv_color_hex(0x4caf50), 0);
    lv_obj_add_event_cb(btn_confirm, btn_folder_confirm_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label_confirm = lv_label_create(btn_confirm);
    lv_label_set_text(label_confirm, "选择");
    lv_obj_set_style_text_font(label_confirm, &font_alipuhui20, 0);
    lv_obj_center(label_confirm);

    refresh_folder_list();

    lvgl_port_unlock();
}

static void btn_open_folder_select_cb(lv_event_t *e)
{
    open_folder_select();
}

// ========== 播放器界面初始化 ==========

void music_ui(void)
{
    lvgl_port_lock(0);

    ui_button_style_init();

    // 文件夹选择按钮
    btn_folder_select = lv_btn_create(icon_in_obj);
    lv_obj_set_size(btn_folder_select, 250, 30);
    lv_obj_align(btn_folder_select, LV_ALIGN_TOP_MID, 0, 42);
    lv_obj_set_style_bg_color(btn_folder_select, lv_color_hex(0xf0f0f0), 0);
    lv_obj_set_style_shadow_width(btn_folder_select, 0, 0);
    lv_obj_add_event_cb(btn_folder_select, btn_open_folder_select_cb, LV_EVENT_CLICKED, NULL);

    label_folder_select = lv_label_create(btn_folder_select);
    lv_label_set_text(label_folder_select, "点击选择音乐文件夹");
    lv_obj_set_style_text_font(label_folder_select, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(label_folder_select, lv_color_hex(0x333333), 0);
    lv_label_set_long_mode(label_folder_select, LV_LABEL_LONG_DOT);
    lv_obj_set_width(label_folder_select, 230);
    lv_obj_center(label_folder_select);

    // 播放暂停按钮
    btn_play_pause = lv_btn_create(icon_in_obj);
    lv_obj_align(btn_play_pause, LV_ALIGN_CENTER, 0, 50);
    lv_obj_set_size(btn_play_pause, 50, 50);
    lv_obj_set_style_radius(btn_play_pause, 25, LV_STATE_DEFAULT);
    lv_obj_add_flag(btn_play_pause, LV_OBJ_FLAG_CHECKABLE);

    lv_obj_add_style(btn_play_pause, &ui_button_styles()->style_focus_no_outline, LV_STATE_FOCUS_KEY);
    lv_obj_add_style(btn_play_pause, &ui_button_styles()->style_focus_no_outline, LV_STATE_FOCUSED);

    label_play_pause = lv_label_create(btn_play_pause);
    lv_label_set_text_static(label_play_pause, LV_SYMBOL_PLAY);
    lv_obj_center(label_play_pause);

    lv_obj_set_user_data(btn_play_pause, (void *)label_play_pause);
    lv_obj_add_event_cb(btn_play_pause, btn_play_pause_cb, LV_EVENT_VALUE_CHANGED, NULL);

    // 上一首
    lv_obj_t *btn_play_prev = lv_btn_create(icon_in_obj);
    lv_obj_set_size(btn_play_prev, 50, 50);
    lv_obj_set_style_radius(btn_play_prev, 25, LV_STATE_DEFAULT);
    lv_obj_clear_flag(btn_play_prev, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_align_to(btn_play_prev, btn_play_pause, LV_ALIGN_OUT_LEFT_MID, -40, 0);

    lv_obj_add_style(btn_play_prev, &ui_button_styles()->style_focus_no_outline, LV_STATE_FOCUS_KEY);
    lv_obj_add_style(btn_play_prev, &ui_button_styles()->style_focus_no_outline, LV_STATE_FOCUSED);
    lv_obj_add_style(btn_play_prev, &ui_button_styles()->style_bg, LV_STATE_FOCUS_KEY);
    lv_obj_add_style(btn_play_prev, &ui_button_styles()->style_bg, LV_STATE_FOCUSED);
    lv_obj_add_style(btn_play_prev, &ui_button_styles()->style_bg, LV_STATE_DEFAULT);

    lv_obj_t *label_prev = lv_label_create(btn_play_prev);
    lv_label_set_text_static(label_prev, LV_SYMBOL_PREV);
    lv_obj_set_style_text_font(label_prev, &lv_font_montserrat_24, LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(label_prev, lv_color_make(0, 0, 0), LV_STATE_DEFAULT);
    lv_obj_center(label_prev);
    lv_obj_set_user_data(btn_play_prev, (void *)label_prev);
    lv_obj_add_event_cb(btn_play_prev, btn_prev_next_cb, LV_EVENT_CLICKED, (void *)false);

    // 下一首
    lv_obj_t *btn_play_next = lv_btn_create(icon_in_obj);
    lv_obj_set_size(btn_play_next, 50, 50);
    lv_obj_set_style_radius(btn_play_next, 25, LV_STATE_DEFAULT);
    lv_obj_clear_flag(btn_play_next, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_align_to(btn_play_next, btn_play_pause, LV_ALIGN_OUT_RIGHT_MID, 40, 0);

    lv_obj_add_style(btn_play_next, &ui_button_styles()->style_focus_no_outline, LV_STATE_FOCUS_KEY);
    lv_obj_add_style(btn_play_next, &ui_button_styles()->style_focus_no_outline, LV_STATE_FOCUSED);
    lv_obj_add_style(btn_play_next, &ui_button_styles()->style_bg, LV_STATE_FOCUS_KEY);
    lv_obj_add_style(btn_play_next, &ui_button_styles()->style_bg, LV_STATE_FOCUSED);
    lv_obj_add_style(btn_play_next, &ui_button_styles()->style_bg, LV_STATE_DEFAULT);

    lv_obj_t *label_next = lv_label_create(btn_play_next);
    lv_label_set_text_static(label_next, LV_SYMBOL_NEXT);
    lv_obj_set_style_text_font(label_next, &lv_font_montserrat_24, LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(label_next, lv_color_make(0, 0, 0), LV_STATE_DEFAULT);
    lv_obj_center(label_next);
    lv_obj_set_user_data(btn_play_next, (void *)label_next);
    lv_obj_add_event_cb(btn_play_next, btn_prev_next_cb, LV_EVENT_CLICKED, (void *)true);

    // 进度条
    progress_slider = lv_slider_create(icon_in_obj);
    lv_obj_set_size(progress_slider, 200, 8);
    lv_obj_set_ext_click_area(progress_slider, 15);
    lv_obj_align(progress_slider, LV_ALIGN_TOP_MID, 0, 108);
    lv_slider_set_range(progress_slider, 0, 1000);
    lv_slider_set_value(progress_slider, 0, LV_ANIM_OFF);
    lv_obj_add_event_cb(progress_slider, progress_slider_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(progress_slider, progress_slider_released_cb, LV_EVENT_RELEASED, NULL);

    label_time_cur = lv_label_create(icon_in_obj);
    lv_label_set_text(label_time_cur, "0:00");
    lv_obj_set_style_text_font(label_time_cur, &lv_font_montserrat_14, 0);
    lv_obj_align_to(label_time_cur, progress_slider, LV_ALIGN_OUT_LEFT_MID, -5, 0);

    label_time_total = lv_label_create(icon_in_obj);
    lv_label_set_text(label_time_total, "0:00");
    lv_obj_set_style_text_font(label_time_total, &lv_font_montserrat_14, 0);
    lv_obj_align_to(label_time_total, progress_slider, LV_ALIGN_OUT_RIGHT_MID, 5, 0);

    // 进度更新定时器
    progress_timer = lv_timer_create(progress_timer_cb, 500, NULL);

    // 音量滑动条
    volume_slider = lv_slider_create(icon_in_obj);
    lv_obj_set_size(volume_slider, 200, 10);
    lv_obj_set_ext_click_area(volume_slider, 15);
    lv_obj_align(volume_slider, LV_ALIGN_BOTTOM_MID, 0, -15);
    lv_slider_set_range(volume_slider, 0, 100);
    lv_slider_set_value(volume_slider, g_sys_volume, LV_ANIM_ON);
    lv_obj_add_event_cb(volume_slider, volume_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *lab_vol_min = lv_label_create(icon_in_obj);
    lv_label_set_text_static(lab_vol_min, LV_SYMBOL_VOLUME_MID);
    lv_obj_set_style_text_font(lab_vol_min, &lv_font_montserrat_20, LV_STATE_DEFAULT);
    lv_obj_align_to(lab_vol_min, volume_slider, LV_ALIGN_OUT_LEFT_MID, -10, 0);

    lv_obj_t *lab_vol_max = lv_label_create(icon_in_obj);
    lv_label_set_text_static(lab_vol_max, LV_SYMBOL_VOLUME_MAX);
    lv_obj_set_style_text_font(lab_vol_max, &lv_font_montserrat_20, LV_STATE_DEFAULT);
    lv_obj_align_to(lab_vol_max, volume_slider, LV_ALIGN_OUT_RIGHT_MID, 10, 0);

    // 初始不创建 music_list dropdown，等用户选择文件夹后再创建
    music_list = NULL;

    lvgl_port_unlock();
}

// ========== 返回主界面 ==========

static void btn_music_back_cb(lv_event_t *e)
{
    if (folder_select_page) {
        lv_obj_del(folder_select_page);
        folder_select_page = NULL;
    }

    if (progress_timer) {
        lv_timer_del(progress_timer);
        progress_timer = NULL;
    }

    lv_obj_del(icon_in_obj);
    audio_player_delete();
    free_mp3_file_list();
    bsp_sdcard_unmount();
    music_list = NULL;
    progress_slider = NULL;
    label_time_cur = NULL;
    label_time_total = NULL;
    icon_flag = 0;
}

// ========== 进入音乐播放应用 ==========

void music_event_handler(lv_event_t *e)
{
    esp_err_t ret = bsp_sdcard_mount();

    mp3_player_init();

    static lv_style_t style;
    lv_style_init(&style);
    lv_style_set_radius(&style, 10);
    lv_style_set_bg_opa(&style, LV_OPA_COVER);
    lv_style_set_bg_color(&style, lv_color_hex(0xffffff));
    lv_style_set_border_width(&style, 0);
    lv_style_set_pad_all(&style, 0);
    lv_style_set_width(&style, 320);
    lv_style_set_height(&style, 240);

    icon_in_obj = lv_obj_create(lv_scr_act());
    lv_obj_add_style(icon_in_obj, &style, 0);

    lv_obj_t *music_title = lv_obj_create(icon_in_obj);
    lv_obj_set_size(music_title, 320, 40);
    lv_obj_set_style_pad_all(music_title, 0, 0);
    lv_obj_align(music_title, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(music_title, lv_color_hex(0xf87c30), 0);

    music_title_label = lv_label_create(music_title);
    lv_label_set_text(music_title_label, "音乐播放器");
    lv_obj_set_style_text_color(music_title_label, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(music_title_label, &font_alipuhui20, 0);
    lv_obj_align(music_title_label, LV_ALIGN_CENTER, 0, 0);

    btn_music_back = lv_btn_create(music_title);
    lv_obj_align(btn_music_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_size(btn_music_back, 60, 30);
    lv_obj_set_style_border_width(btn_music_back, 0, 0);
    lv_obj_set_style_pad_all(btn_music_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_music_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_music_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_music_back, btn_music_back_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label_back = lv_label_create(btn_music_back);
    lv_label_set_text(label_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(label_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(label_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(label_back, LV_ALIGN_CENTER, -10, 0);

    icon_flag = 2;

    if (ret != ESP_OK) {
        lvgl_port_lock(0);
        lv_label_set_text(music_title_label, "SD卡挂载失败");
        lvgl_port_unlock();
    }

    music_ui();
}

/********** AI 语音控制接口 **********/

void ai_gui_in(void)
{
    music_event_handler(NULL);
}

void ai_gui_out(void)
{
    btn_music_back_cb(NULL);
}

void ai_play(void)
{
    if (mp3_file_count == 0) return;
    audio_player_state_t state = audio_player_get_state();
    if (state == AUDIO_PLAYER_STATE_IDLE) {
        lvgl_port_lock(0);
        lv_label_set_text_static(label_play_pause, LV_SYMBOL_PAUSE);
        lvgl_port_unlock();
        play_index(mp3_current_index);
    }
}

void ai_pause(void)
{
    audio_player_state_t state = audio_player_get_state();
    if (state == AUDIO_PLAYER_STATE_PLAYING) {
        lvgl_port_lock(0);
        lv_label_set_text_static(label_play_pause, LV_SYMBOL_PLAY);
        lvgl_port_unlock();
        audio_player_pause();
    }
}

void ai_resume(void)
{
    audio_player_state_t state = audio_player_get_state();
    if (state == AUDIO_PLAYER_STATE_PAUSE) {
        lvgl_port_lock(0);
        lv_label_set_text_static(label_play_pause, LV_SYMBOL_PAUSE);
        lvgl_port_unlock();
        audio_player_resume();
    }
}

void ai_prev_music(void)
{
    if (mp3_file_count == 0) return;
    mp3_prev();
    lvgl_port_lock(0);
    if (music_list) lv_dropdown_set_selected(music_list, mp3_current_index);
    lvgl_port_unlock();
    audio_player_state_t state = audio_player_get_state();
    if (state == AUDIO_PLAYER_STATE_PLAYING) {
        play_index(mp3_current_index);
    }
}

void ai_next_music(void)
{
    if (mp3_file_count == 0) return;
    mp3_next();
    lvgl_port_lock(0);
    if (music_list) lv_dropdown_set_selected(music_list, mp3_current_index);
    lvgl_port_unlock();
    audio_player_state_t state = audio_player_get_state();
    if (state == AUDIO_PLAYER_STATE_PLAYING) {
        play_index(mp3_current_index);
    }
}

void ai_volume_up(void)
{
    if (g_sys_volume <= 90) g_sys_volume += 10;
    else g_sys_volume = 100;
    bsp_codec_volume_set(g_sys_volume, NULL);
    lvgl_port_lock(0);
    lv_slider_set_value(volume_slider, g_sys_volume, LV_ANIM_ON);
    lvgl_port_unlock();
}

void ai_volume_down(void)
{
    if (g_sys_volume >= 10) g_sys_volume -= 10;
    else g_sys_volume = 0;
    bsp_codec_volume_set(g_sys_volume, NULL);
    lvgl_port_lock(0);
    lv_slider_set_value(volume_slider, g_sys_volume, LV_ANIM_ON);
    lvgl_port_unlock();
}
