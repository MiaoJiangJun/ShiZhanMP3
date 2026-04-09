/**
 * @file view_music.c
 * @brief 音乐播放器 LVGL 界面，所有音频操作通过 music_ctrl 完成。
 */
#include "view_music.h"
#include "app_ui_common.h"
#include "ctrl/music_ctrl.h"
#include "audio_player.h"
#include <string.h>
#include <stdlib.h>
#include <dirent.h>

static const char *TAG = "view_music";

/* ---------- 界面内 LVGL 对象句柄 ---------- */
static lv_obj_t  *s_music_list       = NULL;
static lv_obj_t  *s_label_play_pause;
static lv_obj_t  *s_btn_play_pause;
static lv_obj_t  *s_volume_slider;
static lv_obj_t  *s_label_folder_select;
static lv_obj_t  *s_progress_slider   = NULL;
static lv_obj_t  *s_label_time_cur    = NULL;
static lv_obj_t  *s_label_time_total  = NULL;
static lv_timer_t *s_progress_timer   = NULL;

/* 文件夹选择覆盖层 */
static lv_obj_t  *s_folder_page       = NULL;
static lv_obj_t  *s_folder_list;
static lv_obj_t  *s_folder_path_label;
static lv_obj_t  *s_bottom_bar;
static lv_obj_t  *s_selected_btn      = NULL;

static bool       s_user_seeking      = false;

static struct {
    int32_t depth;
    char    current[256];
} s_folder_nav;

/* ---------- 按钮样式 ---------- */
typedef struct {
    lv_style_t style_bg;
    lv_style_t style_no_outline;
} s_btn_style_t;

static s_btn_style_t s_btn_styles;

static void s_init_btn_styles(void)
{
    lv_style_init(&s_btn_styles.style_no_outline);
    lv_style_set_outline_width(&s_btn_styles.style_no_outline, 0);

    lv_style_init(&s_btn_styles.style_bg);
    lv_style_set_bg_opa(&s_btn_styles.style_bg, LV_OPA_100);
    lv_style_set_bg_color(&s_btn_styles.style_bg, lv_color_make(255, 255, 255));
    lv_style_set_shadow_width(&s_btn_styles.style_bg, 0);
}

/* ---------- 时间格式化工具 ---------- */
static void s_format_time(int32_t seconds, char *buf, size_t len)
{
    int32_t m = seconds / 60;
    int32_t s = seconds % 60;
    snprintf(buf, len, "%d:%02d", (int)m, (int)s);
}

/* ---------- 进度定时器 ---------- */
static void s_progress_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (s_user_seeking) return;

    audio_player_state_t state = audio_player_get_state();
    if (state != AUDIO_PLAYER_STATE_PLAYING) return;

    uint8_t channels    = music_ctrl_get_channels();
    uint8_t bits        = music_ctrl_get_bits();
    uint32_t sr         = music_ctrl_get_sample_rate();
    size_t  pcm_written = music_ctrl_get_pcm_bytes_written();
    size_t  file_size   = music_ctrl_get_file_size();

    int32_t bytes_per_sec = (int32_t)(sr * channels * (bits / 8));
    if (bytes_per_sec == 0) return;

    int32_t elapsed_s  = (int32_t)(pcm_written / (size_t)bytes_per_sec);
    int32_t duration_s = (int32_t)((int64_t)file_size * 8 / 128000);
    if (duration_s <= 0) duration_s = 1;

    int32_t progress = (int32_t)((int64_t)elapsed_s * 1000 / duration_s);
    if (progress > 1000) progress = 1000;

    if (s_progress_slider) lv_slider_set_value(s_progress_slider, progress, LV_ANIM_ON);

    char buf[16];
    if (s_label_time_cur) {
        s_format_time(elapsed_s, buf, sizeof(buf));
        lv_label_set_text(s_label_time_cur, buf);
    }
    if (s_label_time_total) {
        s_format_time(duration_s, buf, sizeof(buf));
        lv_label_set_text(s_label_time_total, buf);
    }
}

/* ---------- music_ctrl 事件回调（LVGL 上下文） ---------- */
static void s_on_music_evt(music_evt_t evt, void *param)
{
    switch (evt) {
    case MUSIC_EVT_TRACK_CHANGED: {
        int32_t idx = *(int32_t *)param;
        if (s_music_list) lv_dropdown_set_selected(s_music_list, (uint16_t)idx);
        lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PAUSE);
        break;
    }
    case MUSIC_EVT_PLAYING:
        lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PAUSE);
        break;
    case MUSIC_EVT_PAUSED:
        lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PLAY);
        break;
    default:
        break;
    }
}

/* ---------- 返回按钮 ---------- */
static void s_btn_back_cb(lv_event_t *e)
{
    (void)e;
    if (s_folder_page) {
        lv_obj_del(s_folder_page);
        s_folder_page = NULL;
    }
    if (s_progress_timer) {
        lv_timer_del(s_progress_timer);
        s_progress_timer = NULL;
    }
    music_ctrl_deinit();

    lv_obj_del(icon_in_obj);
    icon_in_obj    = NULL;
    icon_flag      = 0;
    s_music_list   = NULL;
    s_progress_slider = NULL;
    s_label_time_cur  = NULL;
    s_label_time_total = NULL;
}

/* ---------- 播放/暂停按钮 ---------- */
static void s_btn_play_pause_cb(lv_event_t *event)
{
    (void)event;
    if (music_ctrl_get_file_count() == 0) return;

    audio_player_state_t state = audio_player_get_state();
    if (state == AUDIO_PLAYER_STATE_IDLE) {
        lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PAUSE);
        music_ctrl_play_index(music_ctrl_get_current_index());
    } else if (state == AUDIO_PLAYER_STATE_PAUSE) {
        lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PAUSE);
        music_ctrl_resume();
    } else if (state == AUDIO_PLAYER_STATE_PLAYING) {
        lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PLAY);
        music_ctrl_pause();
    }
}

/* ---------- 上一首/下一首（user_data: false=prev, true=next） ---------- */
static void s_btn_prev_next_cb(lv_event_t *e)
{
    bool is_next = (bool)(uintptr_t)lv_event_get_user_data(e);
    if (is_next) {
        music_ctrl_next();
    } else {
        music_ctrl_prev();
    }
    lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PAUSE);
    if (s_music_list) {
        lv_dropdown_set_selected(s_music_list, (uint16_t)music_ctrl_get_current_index());
    }
}

/* ---------- 下拉列表选曲 ---------- */
static void s_music_list_cb(lv_event_t *event)
{
    (void)event;
    if (!s_music_list) return;
    uint16_t idx = lv_dropdown_get_selected(s_music_list);
    audio_player_state_t state = audio_player_get_state();
    if (state == AUDIO_PLAYER_STATE_PAUSE) {
        music_ctrl_play_index((int32_t)idx);
        music_ctrl_pause();
    } else if (state == AUDIO_PLAYER_STATE_PLAYING) {
        music_ctrl_play_index((int32_t)idx);
    } else {
        /* IDLE: just update index, don't start playing */
        /* play_index updates s_current_index via ctrl */
        music_ctrl_play_index((int32_t)idx);
        music_ctrl_pause(); /* immediately pause to keep IDLE-like state */
    }
}

/* ---------- 音量滑动条 ---------- */
static void s_volume_cb(lv_event_t *e)
{
    (void)e;
    int32_t vol = lv_slider_get_value(s_volume_slider);
    music_ctrl_set_volume((uint8_t)vol);
}

/* ---------- 进度条 ---------- */
static void s_progress_pressed_cb(lv_event_t *e)  { (void)e; s_user_seeking = true; }

static void s_progress_released_cb(lv_event_t *e)
{
    (void)e;
    if (!s_progress_slider) { s_user_seeking = false; return; }
    int32_t val = lv_slider_get_value(s_progress_slider);
    music_ctrl_seek(val);
    lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PAUSE);
    s_user_seeking = false;
}

/* ================================================================== */
/* 文件夹选择覆盖层                                                   */
/* ================================================================== */

static void s_rebuild_dropdown(void)
{
    int32_t cnt = music_ctrl_get_file_count();
    if (cnt > 0) {
        if (!s_music_list) {
            s_music_list = lv_dropdown_create(icon_in_obj);
            lv_obj_set_style_text_font(s_music_list, &font_alipuhui20, LV_STATE_ANY);
            lv_obj_set_width(s_music_list, 200);
            lv_obj_align(s_music_list, LV_ALIGN_TOP_MID, 0, 74);
            lv_obj_add_event_cb(s_music_list, s_music_list_cb, LV_EVENT_VALUE_CHANGED, NULL);
        }
        lv_dropdown_clear_options(s_music_list);
        for (int32_t i = 0; i < cnt; i++) {
            lv_dropdown_add_option(s_music_list, music_ctrl_get_filename(i), (uint16_t)i);
        }
        lv_dropdown_set_selected(s_music_list, 0);
    } else {
        if (s_music_list) { lv_obj_del(s_music_list); s_music_list = NULL; }
        lv_label_set_text(s_label_folder_select, "该文件夹无MP3文件");
    }
    /* 重置进度显示 */
    lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PLAY);
    if (s_progress_slider) lv_slider_set_value(s_progress_slider, 0, LV_ANIM_OFF);
    if (s_label_time_cur)  lv_label_set_text(s_label_time_cur,  "0:00");
    if (s_label_time_total)lv_label_set_text(s_label_time_total,"0:00");
}

static void s_folder_btn_cb(lv_event_t *e);
static void s_refresh_folder_list(void);

static void s_folder_list_bg_cb(lv_event_t *e)
{
    (void)e;
    if (s_selected_btn) {
        lv_obj_set_style_bg_opa(s_selected_btn, LV_OPA_TRANSP, 0);
        s_selected_btn = NULL;
    }
    lv_obj_add_flag(s_bottom_bar, LV_OBJ_FLAG_HIDDEN);
}

static void s_folder_btn_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    if (s_selected_btn) lv_obj_set_style_bg_opa(s_selected_btn, LV_OPA_TRANSP, 0);
    s_selected_btn = btn;
    lv_obj_set_style_bg_opa(s_selected_btn, LV_OPA_50, 0);
    lv_obj_set_style_bg_color(s_selected_btn, lv_color_hex(0x4fc3f7), 0);
    lv_obj_clear_flag(s_bottom_bar, LV_OBJ_FLAG_HIDDEN);
}

static void s_btn_folder_enter_cb(lv_event_t *e)
{
    (void)e;
    if (!s_selected_btn) return;
    const char *name = lv_list_get_btn_text(s_folder_list, s_selected_btn);
    if (!name) return;
    size_t cur_len  = strlen(s_folder_nav.current);
    size_t name_len = strlen(name);
    if (cur_len + 1 + name_len >= sizeof(s_folder_nav.current)) return;
    snprintf(s_folder_nav.current + cur_len,
             sizeof(s_folder_nav.current) - cur_len, "/%s", name);
    s_folder_nav.depth++;
    lvgl_port_lock(0);
    s_refresh_folder_list();
    lvgl_port_unlock();
}

static void s_btn_folder_confirm_cb(lv_event_t *e)
{
    (void)e;
    char target[512];
    if (s_selected_btn) {
        const char *name = lv_list_get_btn_text(s_folder_list, s_selected_btn);
        if (name) snprintf(target, sizeof(target), "%s/%s", s_folder_nav.current, name);
        else strncpy(target, s_folder_nav.current, sizeof(target) - 1);
    } else {
        strncpy(target, s_folder_nav.current, sizeof(target) - 1);
    }
    target[sizeof(target) - 1] = '\0';

    if (audio_player_get_state() == AUDIO_PLAYER_STATE_PLAYING) audio_player_pause();
    music_ctrl_scan_dir(target);

    lvgl_port_lock(0);
    lv_obj_del(s_folder_page);
    s_folder_page = NULL;
    lv_label_set_text(s_label_folder_select, target);
    s_rebuild_dropdown();
    lvgl_port_unlock();
}

static void s_btn_folder_back_cb(lv_event_t *e)
{
    (void)e;
    if (s_folder_nav.depth > 0) {
        char *slash = strrchr(s_folder_nav.current, '/');
        if (slash && slash != s_folder_nav.current) *slash = '\0';
        s_folder_nav.depth--;
        lvgl_port_lock(0);
        s_refresh_folder_list();
        lvgl_port_unlock();
    } else {
        lvgl_port_lock(0);
        lv_obj_del(s_folder_page);
        s_folder_page = NULL;
        lvgl_port_unlock();
    }
}

static void s_refresh_folder_list(void)
{
    lv_obj_clean(s_folder_list);
    s_selected_btn = NULL;
    lv_obj_add_flag(s_bottom_bar, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(s_folder_path_label, s_folder_nav.current);

    DIR *dir = opendir(s_folder_nav.current);
    if (!dir) {
        lv_list_add_text(s_folder_list, "无法打开目录");
        return;
    }
    struct dirent *ent;
    bool has_folder = false;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_type != DT_DIR) continue;
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        lv_obj_t *btn = lv_list_add_btn(s_folder_list, LV_SYMBOL_DIRECTORY, ent->d_name);
        lv_obj_t *icon = lv_obj_get_child(btn, 0);
        lv_obj_set_style_text_font(icon, &lv_font_montserrat_24, 0);
        lv_obj_add_event_cb(btn, s_folder_btn_cb, LV_EVENT_CLICKED, NULL);
        has_folder = true;
    }
    closedir(dir);
    if (!has_folder) lv_list_add_text(s_folder_list, "（无子文件夹）");
}

static void s_open_folder_select(void)
{
    s_folder_nav.depth = 0;
    strncpy(s_folder_nav.current, SD_MOUNT_POINT, sizeof(s_folder_nav.current) - 1);
    s_folder_nav.current[sizeof(s_folder_nav.current) - 1] = '\0';
    s_selected_btn = NULL;

    lvgl_port_lock(0);

    s_folder_page = lv_obj_create(lv_scr_act());
    lv_obj_set_size(s_folder_page, 320, 240);
    lv_obj_set_style_radius(s_folder_page, 0, 0);
    lv_obj_set_style_pad_all(s_folder_page, 0, 0);
    lv_obj_set_style_border_width(s_folder_page, 0, 0);
    lv_obj_set_style_bg_color(s_folder_page, lv_color_hex(0xffffff), 0);

    lv_obj_t *title_bar = lv_obj_create(s_folder_page);
    lv_obj_set_size(title_bar, 320, 40);
    lv_obj_set_style_pad_all(title_bar, 0, 0);
    lv_obj_align(title_bar, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(title_bar, lv_color_hex(0xf87c30), 0);
    lv_obj_set_style_border_width(title_bar, 0, 0);

    lv_obj_t *btn_back = lv_btn_create(title_bar);
    lv_obj_align(btn_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_size(btn_back, 60, 30);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, s_btn_folder_back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_back, LV_ALIGN_CENTER, -10, 0);

    s_folder_path_label = lv_label_create(title_bar);
    lv_label_set_text(s_folder_path_label, s_folder_nav.current);
    lv_obj_set_style_text_color(s_folder_path_label, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(s_folder_path_label, &font_alipuhui20, 0);
    lv_label_set_long_mode(s_folder_path_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(s_folder_path_label, 200);
    lv_obj_align(s_folder_path_label, LV_ALIGN_CENTER, 20, 0);

    s_folder_list = lv_list_create(s_folder_page);
    lv_obj_set_size(s_folder_list, 320, 160);
    lv_obj_align(s_folder_list, LV_ALIGN_TOP_LEFT, 0, 40);
    lv_obj_set_style_border_width(s_folder_list, 0, 0);
    lv_obj_set_style_text_font(s_folder_list, &font_alipuhui20, 0);
    lv_obj_set_scrollbar_mode(s_folder_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_folder_list, s_folder_list_bg_cb, LV_EVENT_CLICKED, NULL);

    s_bottom_bar = lv_obj_create(s_folder_page);
    lv_obj_set_size(s_bottom_bar, 320, 40);
    lv_obj_align(s_bottom_bar, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_pad_all(s_bottom_bar, 5, 0);
    lv_obj_set_style_bg_color(s_bottom_bar, lv_color_hex(0xeeeeee), 0);
    lv_obj_set_style_border_width(s_bottom_bar, 0, 0);
    lv_obj_add_flag(s_bottom_bar, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *btn_enter = lv_btn_create(s_bottom_bar);
    lv_obj_set_size(btn_enter, 100, 30);
    lv_obj_align(btn_enter, LV_ALIGN_LEFT_MID, 20, 0);
    lv_obj_set_style_bg_color(btn_enter, lv_color_hex(0xf87c30), 0);
    lv_obj_add_event_cb(btn_enter, s_btn_folder_enter_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_enter = lv_label_create(btn_enter);
    lv_label_set_text(lbl_enter, "进入");
    lv_obj_set_style_text_font(lbl_enter, &font_alipuhui20, 0);
    lv_obj_center(lbl_enter);

    lv_obj_t *btn_confirm = lv_btn_create(s_bottom_bar);
    lv_obj_set_size(btn_confirm, 100, 30);
    lv_obj_align(btn_confirm, LV_ALIGN_RIGHT_MID, -20, 0);
    lv_obj_set_style_bg_color(btn_confirm, lv_color_hex(0x4caf50), 0);
    lv_obj_add_event_cb(btn_confirm, s_btn_folder_confirm_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_confirm = lv_label_create(btn_confirm);
    lv_label_set_text(lbl_confirm, "选择");
    lv_obj_set_style_text_font(lbl_confirm, &font_alipuhui20, 0);
    lv_obj_center(lbl_confirm);

    s_refresh_folder_list();
    lvgl_port_unlock();
}

static void s_btn_open_folder_cb(lv_event_t *e) { (void)e; s_open_folder_select(); }

/* ================================================================== */
/* 公共入口                                                           */
/* ================================================================== */

void view_music_show(lv_event_t *e)
{
    (void)e;

    /* 挂载 SD 卡并初始化 audio_player */
    bsp_sdcard_mount();
    music_ctrl_init(s_on_music_evt);

    s_init_btn_styles();
    s_music_list        = NULL;
    s_progress_slider   = NULL;
    s_label_time_cur    = NULL;
    s_label_time_total  = NULL;
    s_folder_page       = NULL;
    s_user_seeking      = false;

    static lv_style_t s_style;
    lv_style_init(&s_style);
    lv_style_set_radius(&s_style, 10);
    lv_style_set_bg_opa(&s_style, LV_OPA_COVER);
    lv_style_set_bg_color(&s_style, lv_color_hex(0xffffff));
    lv_style_set_border_width(&s_style, 0);
    lv_style_set_pad_all(&s_style, 0);
    lv_style_set_width(&s_style, 320);
    lv_style_set_height(&s_style, 240);

    icon_in_obj = lv_obj_create(lv_scr_act());
    lv_obj_add_style(icon_in_obj, &s_style, 0);
    icon_flag = 2;

    /* 标题栏 */
    lv_obj_t *title_bar = lv_obj_create(icon_in_obj);
    lv_obj_set_size(title_bar, 320, 40);
    lv_obj_set_style_pad_all(title_bar, 0, 0);
    lv_obj_align(title_bar, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(title_bar, lv_color_hex(0xf87c30), 0);
    lv_obj_set_style_border_width(title_bar, 0, 0);

    lv_obj_t *title_label = lv_label_create(title_bar);
    lv_label_set_text(title_label, "音乐播放器");
    lv_obj_set_style_text_color(title_label, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(title_label, &font_alipuhui20, 0);
    lv_obj_align(title_label, LV_ALIGN_CENTER, 0, 0);

    lv_obj_t *btn_back = lv_btn_create(title_bar);
    lv_obj_align(btn_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_size(btn_back, 60, 30);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, s_btn_back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_back, LV_ALIGN_CENTER, -10, 0);

    /* 文件夹选择按钮 */
    lv_obj_t *btn_folder = lv_btn_create(icon_in_obj);
    lv_obj_set_size(btn_folder, 250, 30);
    lv_obj_align(btn_folder, LV_ALIGN_TOP_MID, 0, 42);
    lv_obj_set_style_bg_color(btn_folder, lv_color_hex(0xf0f0f0), 0);
    lv_obj_set_style_shadow_width(btn_folder, 0, 0);
    lv_obj_add_event_cb(btn_folder, s_btn_open_folder_cb, LV_EVENT_CLICKED, NULL);

    s_label_folder_select = lv_label_create(btn_folder);
    lv_label_set_text(s_label_folder_select, "点击选择音乐文件夹");
    lv_obj_set_style_text_font(s_label_folder_select, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(s_label_folder_select, lv_color_hex(0x333333), 0);
    lv_label_set_long_mode(s_label_folder_select, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_label_folder_select, 230);
    lv_obj_center(s_label_folder_select);

    /* 播放 / 暂停按钮 */
    s_btn_play_pause = lv_btn_create(icon_in_obj);
    lv_obj_align(s_btn_play_pause, LV_ALIGN_CENTER, 0, 50);
    lv_obj_set_size(s_btn_play_pause, 50, 50);
    lv_obj_set_style_radius(s_btn_play_pause, 25, LV_STATE_DEFAULT);
    lv_obj_add_flag(s_btn_play_pause, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_add_style(s_btn_play_pause, &s_btn_styles.style_no_outline, LV_STATE_FOCUSED);
    s_label_play_pause = lv_label_create(s_btn_play_pause);
    lv_label_set_text_static(s_label_play_pause, LV_SYMBOL_PLAY);
    lv_obj_center(s_label_play_pause);
    lv_obj_set_user_data(s_btn_play_pause, (void *)s_label_play_pause);
    lv_obj_add_event_cb(s_btn_play_pause, s_btn_play_pause_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* 上一首 */
    lv_obj_t *btn_prev = lv_btn_create(icon_in_obj);
    lv_obj_set_size(btn_prev, 50, 50);
    lv_obj_set_style_radius(btn_prev, 25, LV_STATE_DEFAULT);
    lv_obj_clear_flag(btn_prev, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_align_to(btn_prev, s_btn_play_pause, LV_ALIGN_OUT_LEFT_MID, -40, 0);
    lv_obj_add_style(btn_prev, &s_btn_styles.style_bg, LV_STATE_DEFAULT);
    lv_obj_add_event_cb(btn_prev, s_btn_prev_next_cb, LV_EVENT_CLICKED, (void *)false);
    lv_obj_t *lbl_prev = lv_label_create(btn_prev);
    lv_label_set_text_static(lbl_prev, LV_SYMBOL_PREV);
    lv_obj_set_style_text_font(lbl_prev, &lv_font_montserrat_24, LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(lbl_prev, lv_color_make(0, 0, 0), LV_STATE_DEFAULT);
    lv_obj_center(lbl_prev);

    /* 下一首 */
    lv_obj_t *btn_next = lv_btn_create(icon_in_obj);
    lv_obj_set_size(btn_next, 50, 50);
    lv_obj_set_style_radius(btn_next, 25, LV_STATE_DEFAULT);
    lv_obj_clear_flag(btn_next, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_align_to(btn_next, s_btn_play_pause, LV_ALIGN_OUT_RIGHT_MID, 40, 0);
    lv_obj_add_style(btn_next, &s_btn_styles.style_bg, LV_STATE_DEFAULT);
    lv_obj_add_event_cb(btn_next, s_btn_prev_next_cb, LV_EVENT_CLICKED, (void *)true);
    lv_obj_t *lbl_next = lv_label_create(btn_next);
    lv_label_set_text_static(lbl_next, LV_SYMBOL_NEXT);
    lv_obj_set_style_text_font(lbl_next, &lv_font_montserrat_24, LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(lbl_next, lv_color_make(0, 0, 0), LV_STATE_DEFAULT);
    lv_obj_center(lbl_next);

    /* 进度条 */
    s_progress_slider = lv_slider_create(icon_in_obj);
    lv_obj_set_size(s_progress_slider, 200, 8);
    lv_obj_set_ext_click_area(s_progress_slider, 15);
    lv_obj_align(s_progress_slider, LV_ALIGN_TOP_MID, 0, 108);
    lv_slider_set_range(s_progress_slider, 0, 1000);
    lv_slider_set_value(s_progress_slider, 0, LV_ANIM_OFF);
    lv_obj_add_event_cb(s_progress_slider, s_progress_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_progress_slider, s_progress_released_cb, LV_EVENT_RELEASED, NULL);

    s_label_time_cur = lv_label_create(icon_in_obj);
    lv_label_set_text(s_label_time_cur, "0:00");
    lv_obj_set_style_text_font(s_label_time_cur, &lv_font_montserrat_14, 0);
    lv_obj_align_to(s_label_time_cur, s_progress_slider, LV_ALIGN_OUT_LEFT_MID, -5, 0);

    s_label_time_total = lv_label_create(icon_in_obj);
    lv_label_set_text(s_label_time_total, "0:00");
    lv_obj_set_style_text_font(s_label_time_total, &lv_font_montserrat_14, 0);
    lv_obj_align_to(s_label_time_total, s_progress_slider, LV_ALIGN_OUT_RIGHT_MID, 5, 0);

    s_progress_timer = lv_timer_create(s_progress_timer_cb, 500, NULL);

    /* 音量滑动条 */
    s_volume_slider = lv_slider_create(icon_in_obj);
    lv_obj_set_size(s_volume_slider, 200, 10);
    lv_obj_set_ext_click_area(s_volume_slider, 15);
    lv_obj_align(s_volume_slider, LV_ALIGN_BOTTOM_MID, 0, -15);
    lv_slider_set_range(s_volume_slider, 0, 100);
    lv_slider_set_value(s_volume_slider, (int32_t)music_ctrl_get_volume(), LV_ANIM_ON);
    lv_obj_add_event_cb(s_volume_slider, s_volume_cb, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *lbl_vol_min = lv_label_create(icon_in_obj);
    lv_label_set_text_static(lbl_vol_min, LV_SYMBOL_VOLUME_MID);
    lv_obj_set_style_text_font(lbl_vol_min, &lv_font_montserrat_20, LV_STATE_DEFAULT);
    lv_obj_align_to(lbl_vol_min, s_volume_slider, LV_ALIGN_OUT_LEFT_MID, -10, 0);

    lv_obj_t *lbl_vol_max = lv_label_create(icon_in_obj);
    lv_label_set_text_static(lbl_vol_max, LV_SYMBOL_VOLUME_MAX);
    lv_obj_set_style_text_font(lbl_vol_max, &lv_font_montserrat_20, LV_STATE_DEFAULT);
    lv_obj_align_to(lbl_vol_max, s_volume_slider, LV_ALIGN_OUT_RIGHT_MID, 10, 0);
}
