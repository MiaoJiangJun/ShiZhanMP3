/**
 * @file view_main.c
 * @brief 主界面：多页应用图标网格（左右滑动翻页） + 状态栏 + SNTP 时间显示。
 *        各应用通过 view_xxx_show() 调用，不再依赖 xxx_event_handler 命名。
 *        第 0 页：姿态、音乐、SD 卡、摄像头、WiFi、蓝牙；
 *        第 1 页：小说阅读器（后续扩展）。
 */
#include "view_main.h"
#include "app_ui_common.h"
#include "view_attitude.h"
#include "view_music.h"
#include "view_sdcard.h"
#include "view_camera.h"
#include "view_wifi.h"
#include "view_bluetooth.h"
#include "view_novel.h"
#include "view_draw.h"
#if FEATURE_WIFI_EN
#include "ctrl/wifi_ctrl.h"
#endif
#include <time.h>

static const char *TAG = "view_main";

/* ---------- 时间标签（SNTP 就绪后创建） ---------- */
static lv_obj_t  *s_date_label     = NULL;
static lv_obj_t  *s_time_label     = NULL;
static lv_timer_t *s_time_timer    = NULL;

/* ---------- 翻页相关对象 ---------- */
static lv_obj_t  *s_tileview       = NULL;
static lv_obj_t  *s_tile[2]        = {NULL, NULL};  /* 第0页、第1页 */
static lv_obj_t  *s_dot[2]         = {NULL, NULL};  /* 页面指示点   */

/* ---------- 时钟定时器（1 s 更新时间） ---------- */
static void s_time_update_cb(lv_timer_t *timer)
{
    (void)timer;
    time_t     now;
    struct tm  ti;
    time(&now);
    localtime_r(&now, &ti);

    if (s_time_label) {
        lv_label_set_text_fmt(s_time_label, "%02d:%02d:%02d",
                              ti.tm_hour, ti.tm_min, ti.tm_sec);
    }
    if (s_date_label) {
        lv_label_set_text_fmt(s_date_label, "%d年%02d月%02d日",
                              ti.tm_year + 1900, ti.tm_mon + 1, ti.tm_mday);
    }
}

/* ---------- SNTP 就绪回调（从 sntp_task 调用，非 LVGL 上下文） ---------- */
static void s_on_sntp_ready(struct tm *ti)
{
    lvgl_port_lock(0);

    /* 删除欢迎语标签，替换为日期/时间 */
    if (main_text_label) {
        lv_obj_del(main_text_label);
        main_text_label = NULL;
    }

    s_date_label = lv_label_create(main_obj);
    lv_obj_set_style_text_font(s_date_label, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(s_date_label, lv_color_hex(0xffffff), 0);
    lv_label_set_text_fmt(s_date_label, "%d年%02d月%02d日",
                          ti->tm_year + 1900, ti->tm_mon + 1, ti->tm_mday);
    lv_obj_align(s_date_label, LV_ALIGN_TOP_LEFT, 10, 5);

    s_time_label = lv_label_create(main_obj);
    lv_obj_set_style_text_font(s_time_label, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(s_time_label, lv_color_hex(0xffffff), 0);
    lv_label_set_text_fmt(s_time_label, "%02d:%02d:%02d",
                          ti->tm_hour, ti->tm_min, ti->tm_sec);
    lv_obj_align_to(s_time_label, s_date_label, LV_ALIGN_OUT_RIGHT_MID, 10, 0);

    s_time_timer = lv_timer_create(s_time_update_cb, 1000, NULL);

    lvgl_port_unlock();
    ESP_LOGI(TAG, "SNTP ready, date/time labels created");
}

/* ---------- 翻页指示点更新回调 ---------- */
static void s_tileview_change_cb(lv_event_t *e)
{
    lv_obj_t *tv   = lv_event_get_target(e);
    lv_obj_t *tile = lv_tileview_get_tile_act(tv);
    for (int i = 0; i < 2; i++) {
        lv_color_t c = (tile == s_tile[i]) ? lv_color_hex(0xffffff)
                                           : lv_color_hex(0x888888);
        lv_obj_set_style_bg_color(s_dot[i], c, 0);
    }
}

/* ---------- 公共入口 ---------- */
void view_main_show(void)
{
#if FEATURE_WIFI_EN
    /* 注册 SNTP 回调（持久，在 WiFi 连接后自动触发） */
    wifi_ctrl_set_sntp_cb(s_on_sntp_ready);
#endif

    lvgl_port_lock(0);

    lv_obj_del(lckfb_logo);
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0x000000), 0);

    static lv_style_t s_bg_style;
    lv_style_init(&s_bg_style);
    lv_style_set_radius(&s_bg_style, 10);
    lv_style_set_bg_opa(&s_bg_style, LV_OPA_COVER);
    lv_style_set_bg_color(&s_bg_style, lv_color_hex(0x00BFFF));
    lv_style_set_bg_grad_color(&s_bg_style, lv_color_hex(0x00BF00));
    lv_style_set_bg_grad_dir(&s_bg_style, LV_GRAD_DIR_VER);
    lv_style_set_border_width(&s_bg_style, 0);
    lv_style_set_pad_all(&s_bg_style, 0);
    lv_style_set_width(&s_bg_style, 320);
    lv_style_set_height(&s_bg_style, 240);

    main_obj = lv_obj_create(lv_scr_act());
    lv_obj_add_style(main_obj, &s_bg_style, 0);

    /* 状态栏图标（右上角） */
    lv_obj_t *sym_label = lv_label_create(main_obj);
    lv_obj_set_style_text_font(sym_label, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(sym_label, lv_color_hex(0xffffff), 0);
    lv_label_set_text(sym_label, LV_SYMBOL_BLUETOOTH " " LV_SYMBOL_WIFI);
    lv_obj_align_to(sym_label, main_obj, LV_ALIGN_TOP_RIGHT, -10, 10);

    /* 欢迎语（SNTP 就绪后会被日期/时间替换） */
    main_text_label = lv_label_create(main_obj);
    lv_obj_set_style_text_font(main_text_label, &font_alipuhui20, 0);
    lv_label_set_long_mode(main_text_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(main_text_label, 280);
    lv_label_set_text(main_text_label, "欢迎使用立创实战派开发板");
    lv_obj_align_to(main_text_label, main_obj, LV_ALIGN_TOP_LEFT, 8, 5);

    /* 图标按钮公共样式 */
    static lv_style_t s_btn_style;
    lv_style_init(&s_btn_style);
    lv_style_set_radius(&s_btn_style, 16);
    lv_style_set_bg_opa(&s_btn_style, LV_OPA_COVER);
    lv_style_set_text_color(&s_btn_style, lv_color_hex(0xffffff));
    lv_style_set_border_width(&s_btn_style, 0);
    lv_style_set_pad_all(&s_btn_style, 5);
    lv_style_set_width(&s_btn_style, 80);
    lv_style_set_height(&s_btn_style, 80);

    /* ---- 翻页容器（tileview）：位于状态栏下方，底部留出页面指示点空间 ---- */
    /* 高度 192 = 240 - 38（状态栏）- 10（底部留白）；各行在 tile 内的 y 坐标
     * 等于原 main_obj 坐标减去 tileview 起始偏移 38：row1=12，row2=109。     */
    s_tileview = lv_tileview_create(main_obj);
    lv_obj_set_size(s_tileview, 320, 192);
    lv_obj_set_pos(s_tileview, 0, 38);
    lv_obj_set_style_bg_opa(s_tileview, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_tileview, 0, 0);
    lv_obj_set_style_pad_all(s_tileview, 0, 0);
    lv_obj_set_scrollbar_mode(s_tileview, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(s_tileview, LV_DIR_HOR);
    lv_obj_add_event_cb(s_tileview, s_tileview_change_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* 第 0 页（LV_DIR_HOR：可向右翻到第 1 页） */
    s_tile[0] = lv_tileview_add_tile(s_tileview, 0, 0, LV_DIR_HOR);
    lv_obj_set_style_bg_opa(s_tile[0], LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(s_tile[0], 0, 0);

    /* 第 1 页（LV_DIR_HOR：可向左翻回第 0 页） */
    s_tile[1] = lv_tileview_add_tile(s_tileview, 1, 0, LV_DIR_HOR);
    lv_obj_set_style_bg_opa(s_tile[1], LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(s_tile[1], 0, 0);

    /* ---- 第 0 页：原有 6 个应用图标 ---- */

    /* 图标1: 姿态传感器 */
    lv_obj_t *icon1 = lv_btn_create(s_tile[0]);
    lv_obj_add_style(icon1, &s_btn_style, 0);
    lv_obj_set_style_bg_color(icon1, lv_color_hex(0x30a830), 0);
    lv_obj_set_pos(icon1, 15, 12);
    lv_obj_add_event_cb(icon1, view_attitude_show, LV_EVENT_CLICKED, NULL);
    lv_obj_t *img1 = lv_img_create(icon1);
    LV_IMG_DECLARE(img_att_icon);
    lv_img_set_src(img1, &img_att_icon);
    lv_obj_align(img1, LV_ALIGN_CENTER, 0, 0);

    /* 图标2: 音乐播放器 */
    lv_obj_t *icon2 = lv_btn_create(s_tile[0]);
    lv_obj_add_style(icon2, &s_btn_style, 0);
    lv_obj_set_style_bg_color(icon2, lv_color_hex(0xf87c30), 0);
    lv_obj_set_pos(icon2, 120, 12);
    lv_obj_add_event_cb(icon2, view_music_show, LV_EVENT_CLICKED, NULL);
    lv_obj_t *img2 = lv_img_create(icon2);
    LV_IMG_DECLARE(img_music_icon);
    lv_img_set_src(img2, &img_music_icon);
    lv_obj_align(img2, LV_ALIGN_CENTER, 0, 0);

    /* 图标3: SD 卡 */
    lv_obj_t *icon3 = lv_btn_create(s_tile[0]);
    lv_obj_add_style(icon3, &s_btn_style, 0);
    lv_obj_set_style_bg_color(icon3, lv_color_hex(0x008b8b), 0);
    lv_obj_set_pos(icon3, 225, 12);
    lv_obj_add_event_cb(icon3, view_sdcard_show, LV_EVENT_CLICKED, NULL);
    lv_obj_t *img3 = lv_img_create(icon3);
    LV_IMG_DECLARE(img_sd_icon);
    lv_img_set_src(img3, &img_sd_icon);
    lv_obj_align(img3, LV_ALIGN_CENTER, 0, 0);

    /* 图标4: 摄像头 */
    lv_obj_t *icon4 = lv_btn_create(s_tile[0]);
    lv_obj_add_style(icon4, &s_btn_style, 0);
    lv_obj_set_style_bg_color(icon4, lv_color_hex(0xd8b010), 0);
    lv_obj_set_pos(icon4, 15, 109);
    lv_obj_add_event_cb(icon4, view_camera_show, LV_EVENT_CLICKED, NULL);
    lv_obj_t *img4 = lv_img_create(icon4);
    LV_IMG_DECLARE(img_camera_icon);
    lv_img_set_src(img4, &img_camera_icon);
    lv_obj_align(img4, LV_ALIGN_CENTER, 0, 0);

    /* 图标5: WiFi */
    lv_obj_t *icon5 = lv_btn_create(s_tile[0]);
    lv_obj_add_style(icon5, &s_btn_style, 0);
    lv_obj_set_style_bg_color(icon5, lv_color_hex(0xcd5c5c), 0);
    lv_obj_set_pos(icon5, 120, 109);
    lv_obj_add_event_cb(icon5, view_wifi_show, LV_EVENT_CLICKED, NULL);
    lv_obj_t *img5 = lv_img_create(icon5);
    LV_IMG_DECLARE(img_wifiset_icon);
    lv_img_set_src(img5, &img_wifiset_icon);
    lv_obj_align(img5, LV_ALIGN_CENTER, 0, 0);

    /* 图标6: 蓝牙 */
    lv_obj_t *icon6 = lv_btn_create(s_tile[0]);
    lv_obj_add_style(icon6, &s_btn_style, 0);
    lv_obj_set_style_bg_color(icon6, lv_color_hex(0xb87fa8), 0);
    lv_obj_set_pos(icon6, 225, 109);
    lv_obj_add_event_cb(icon6, view_bluetooth_show, LV_EVENT_CLICKED, NULL);
    lv_obj_t *img6 = lv_img_create(icon6);
    LV_IMG_DECLARE(img_btset_icon);
    lv_img_set_src(img6, &img_btset_icon);
    lv_obj_align(img6, LV_ALIGN_CENTER, 0, 0);

    /* ---- 第 1 页：新增应用图标 ---- */

    /* 图标7: 小说阅读器（当前为占位文本，后续可替换为 img_novel_icon 图片） */
    /* TODO: 待小说功能实现后，将文字占位替换为 LV_IMG_DECLARE(img_novel_icon) */
    lv_obj_t *icon7 = lv_btn_create(s_tile[1]);
    lv_obj_add_style(icon7, &s_btn_style, 0);
    lv_obj_set_style_bg_color(icon7, lv_color_hex(0x7B68EE), 0);
    lv_obj_set_pos(icon7, 15, 12);
    lv_obj_add_event_cb(icon7, view_novel_show, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl7 = lv_label_create(icon7);
    lv_obj_set_style_text_font(lbl7, &font_alipuhui20, 0);
    lv_label_set_text(lbl7, "小说");
    lv_obj_align(lbl7, LV_ALIGN_CENTER, 0, 0);

    /* 图标8: 画图 */
    lv_obj_t *icon8 = lv_btn_create(s_tile[1]);
    lv_obj_add_style(icon8, &s_btn_style, 0);
    lv_obj_set_style_bg_color(icon8, lv_color_hex(0x4169E1), 0);
    lv_obj_set_pos(icon8, 120, 12);
    lv_obj_add_event_cb(icon8, view_draw_show, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl8 = lv_label_create(icon8);
    lv_obj_set_style_text_font(lbl8, &font_alipuhui20, 0);
    lv_label_set_text(lbl8, "画图");
    lv_obj_align(lbl8, LV_ALIGN_CENTER, 0, 0);

    /* ---- 页面指示点（居中，位于 tileview 下方底部）---- */
    /* 2 个 8×8 圆点，间距 6 px，整体水平居中于 320 px 宽屏幕 */
    for (int i = 0; i < 2; i++) {
        s_dot[i] = lv_obj_create(main_obj);
        lv_obj_set_size(s_dot[i], 8, 8);
        lv_obj_set_style_radius(s_dot[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(s_dot[i], 0, 0);
        lv_obj_set_style_bg_opa(s_dot[i], LV_OPA_COVER, 0);
        lv_obj_set_pos(s_dot[i], 149 + i * 14, 232);
        lv_obj_set_style_bg_color(s_dot[i],
            (i == 0) ? lv_color_hex(0xffffff) : lv_color_hex(0x888888), 0);
    }

    lvgl_port_unlock();
}

/* ------------------------------------------------------------------ */
/* AI 语音控制接口（保持与 app_ui.h 声明的签名一致）                  */
/* ------------------------------------------------------------------ */

void ai_open_icon1(void) { view_attitude_show(NULL);  }
void ai_open_icon2(void) { view_music_show(NULL);     }
void ai_open_icon3(void) { view_sdcard_show(NULL);    }
void ai_open_icon4(void) { view_camera_show(NULL);    }
void ai_open_icon5(void) { view_wifi_show(NULL);      }
void ai_open_icon6(void) { view_bluetooth_show(NULL); }
void ai_open_icon7(void) { view_novel_show(NULL);     }
void ai_open_icon8(void) { view_draw_show(NULL);      }

void ai_tuichu(void)
{
    if (icon_flag != 0 && icon_in_obj) {
        lv_obj_del(icon_in_obj);
        icon_in_obj = NULL;
        icon_flag   = 0;
    }
}

void ai_gui_in(void)  { /* 预留 */ }
void ai_gui_out(void) { /* 预留 */ }
