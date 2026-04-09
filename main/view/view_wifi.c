/**
 * @file view_wifi.c
 * @brief WiFi 设置应用 LVGL 界面，所有 WiFi 操作通过 wifi_ctrl 完成。
 */
#include "view_wifi.h"
#include "app_ui_common.h"
#include "ctrl/wifi_ctrl.h"
#include <string.h>

static const char *TAG = "view_wifi";

/* ---------- 界面内 LVGL 对象句柄 ---------- */
static lv_obj_t *s_scan_page;
static lv_obj_t *s_pass_page;
static lv_obj_t *s_conn_page;
static lv_obj_t *s_label_status;
static lv_obj_t *s_wifi_list;
static lv_obj_t *s_label_conn;

/* 密码输入控件 */
static lv_obj_t *s_ta_pass;
static lv_obj_t *s_roller_num;
static lv_obj_t *s_roller_low;
static lv_obj_t *s_roller_up;
static lv_obj_t *s_label_ap_name;

/* 当前 AP 名称（在 list_btn_cb → connect_cb 之间传递） */
static char s_selected_ssid[33] = {0};

/* ------------------------------------------------------------------ */
/* roller 渐隐遮罩效果（与 ui_wifi.c 保持一致）                       */
/* ------------------------------------------------------------------ */

static void s_mask_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *obj        = lv_event_get_target(e);

    static int16_t s_mask_top_id    = -1;
    static int16_t s_mask_bottom_id = -1;

    if (code == LV_EVENT_COVER_CHECK) {
        lv_event_set_cover_res(e, LV_COVER_RES_MASKED);
    } else if (code == LV_EVENT_DRAW_MAIN_BEGIN) {
        const lv_font_t *font      = lv_obj_get_style_text_font(obj, LV_PART_MAIN);
        lv_coord_t       line_sp   = lv_obj_get_style_text_line_space(obj, LV_PART_MAIN);
        lv_coord_t       font_h    = lv_font_get_line_height(font);
        lv_area_t        coords;
        lv_obj_get_coords(obj, &coords);

        lv_area_t rect;
        rect.x1 = coords.x1;
        rect.x2 = coords.x2;
        rect.y1 = coords.y1;
        rect.y2 = coords.y1 + (lv_obj_get_height(obj) - font_h - line_sp) / 2;

        lv_draw_mask_fade_param_t *top = lv_mem_buf_get(sizeof(lv_draw_mask_fade_param_t));
        lv_draw_mask_fade_init(top, &rect, LV_OPA_TRANSP, rect.y1, LV_OPA_COVER, rect.y2);
        s_mask_top_id = lv_draw_mask_add(top, NULL);

        rect.y1 = rect.y2 + font_h + line_sp - 1;
        rect.y2 = coords.y2;

        lv_draw_mask_fade_param_t *bot = lv_mem_buf_get(sizeof(lv_draw_mask_fade_param_t));
        lv_draw_mask_fade_init(bot, &rect, LV_OPA_COVER, rect.y1, LV_OPA_TRANSP, rect.y2);
        s_mask_bottom_id = lv_draw_mask_add(bot, NULL);

    } else if (code == LV_EVENT_DRAW_POST_END) {
        lv_draw_mask_fade_param_t *top = lv_draw_mask_remove_id(s_mask_top_id);
        lv_draw_mask_fade_param_t *bot = lv_draw_mask_remove_id(s_mask_bottom_id);
        lv_draw_mask_free_param(top);
        lv_draw_mask_free_param(bot);
        lv_mem_buf_release(top);
        lv_mem_buf_release(bot);
        s_mask_top_id    = -1;
        s_mask_bottom_id = -1;
    }
}

/* ------------------------------------------------------------------ */
/* 密码页按钮回调                                                      */
/* ------------------------------------------------------------------ */

static void s_btn_num_cb(lv_event_t *e)      { (void)e; char b[2]; lv_roller_get_selected_str(s_roller_num, b, sizeof(b)); lv_textarea_add_text(s_ta_pass, b); }
static void s_btn_low_cb(lv_event_t *e)      { (void)e; char b[2]; lv_roller_get_selected_str(s_roller_low, b, sizeof(b)); lv_textarea_add_text(s_ta_pass, b); }
static void s_btn_up_cb(lv_event_t *e)       { (void)e; char b[2]; lv_roller_get_selected_str(s_roller_up,  b, sizeof(b)); lv_textarea_add_text(s_ta_pass, b); }
static void s_btn_del_cb(lv_event_t *e)      { (void)e; lv_textarea_del_char(s_ta_pass); }

static void s_btn_pass_back_cb(lv_event_t *e)
{
    (void)e;
    if (s_pass_page) { lv_obj_del(s_pass_page); s_pass_page = NULL; }
}

/* wifi_ctrl 连接回调（从 wifi_connect 任务上下文调用，非 LVGL 上下文） */
static void s_on_connect_result(wifi_ctrl_evt_t evt, void *param)
{
    (void)param;
    lvgl_port_lock(0);
    if (evt == WIFI_CTRL_EVT_CONNECTED) {
        if (s_label_conn) lv_label_set_text(s_label_conn, "WLAN 连接成功");
        lvgl_port_unlock();
        vTaskDelay(pdMS_TO_TICKS(1000));
        lvgl_port_lock(0);
        if (s_conn_page)  { lv_obj_del(s_conn_page);  s_conn_page  = NULL; }
        if (s_scan_page)  { lv_obj_del(s_scan_page);  s_scan_page  = NULL; }
        icon_in_obj = NULL;
        icon_flag   = 0;
    } else {
        /* 连接失败：关闭 conn 页面，让用户重新选择 AP */
        if (s_label_conn) lv_label_set_text(s_label_conn, "WLAN 连接失败");
        lvgl_port_unlock();
        vTaskDelay(pdMS_TO_TICKS(1000));
        lvgl_port_lock(0);
        if (s_conn_page) { lv_obj_del(s_conn_page); s_conn_page = NULL; }
    }
    lvgl_port_unlock();
}

static void s_btn_connect_cb(lv_event_t *e)
{
    (void)e;
    const char *pwd = lv_textarea_get_text(s_ta_pass);
    if (!pwd || *pwd == '\0') return;

    /* 显示连接中页面 */
    if (s_pass_page) { lv_obj_del(s_pass_page); s_pass_page = NULL; }

    static lv_style_t s_conn_style;
    lv_style_init(&s_conn_style);
    lv_style_set_bg_opa(&s_conn_style, LV_OPA_COVER);
    lv_style_set_border_width(&s_conn_style, 0);
    lv_style_set_pad_all(&s_conn_style, 0);
    lv_style_set_radius(&s_conn_style, 0);
    lv_style_set_width(&s_conn_style, 320);
    lv_style_set_height(&s_conn_style, 240);

    s_conn_page = lv_obj_create(lv_scr_act());
    lv_obj_add_style(s_conn_page, &s_conn_style, 0);

    s_label_conn = lv_label_create(s_conn_page);
    lv_label_set_text(s_label_conn, "WLAN连接中...");
    lv_obj_set_style_text_font(s_label_conn, &font_alipuhui20, 0);
    lv_obj_align(s_label_conn, LV_ALIGN_CENTER, 0, -50);

    wifi_ctrl_connect(s_selected_ssid, pwd, s_on_connect_result);
}

/* ------------------------------------------------------------------ */
/* 密码输入页面                                                        */
/* ------------------------------------------------------------------ */

static void s_show_password_page(const char *ap_name)
{
    strncpy(s_selected_ssid, ap_name, sizeof(s_selected_ssid) - 1);
    s_selected_ssid[sizeof(s_selected_ssid) - 1] = '\0';

    s_pass_page = lv_obj_create(lv_scr_act());
    lv_obj_set_size(s_pass_page, 320, 240);
    lv_obj_set_style_border_width(s_pass_page, 0, 0);
    lv_obj_set_style_pad_all(s_pass_page, 0, 0);
    lv_obj_set_style_radius(s_pass_page, 0, 0);

    lv_obj_t *btn_back = lv_btn_create(s_pass_page);
    lv_obj_align(btn_back, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_size(btn_back, 60, 40);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, s_btn_pass_back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_back, lv_color_hex(0x000000), 0);
    lv_obj_align(lbl_back, LV_ALIGN_TOP_LEFT, 10, 10);

    s_label_ap_name = lv_label_create(s_pass_page);
    lv_obj_set_style_text_font(s_label_ap_name, &lv_font_montserrat_20, 0);
    lv_label_set_text(s_label_ap_name, ap_name);
    lv_obj_align(s_label_ap_name, LV_ALIGN_TOP_MID, 0, 10);

    s_ta_pass = lv_textarea_create(s_pass_page);
    lv_obj_set_style_text_font(s_ta_pass, &lv_font_montserrat_20, 0);
    lv_textarea_set_one_line(s_ta_pass, true);
    lv_textarea_set_password_mode(s_ta_pass, false);
    lv_textarea_set_placeholder_text(s_ta_pass, "password");
    lv_obj_set_width(s_ta_pass, 150);
    lv_obj_align(s_ta_pass, LV_ALIGN_TOP_LEFT, 10, 40);
    lv_obj_add_state(s_ta_pass, LV_STATE_FOCUSED);

    lv_obj_t *btn_ok = lv_btn_create(s_pass_page);
    lv_obj_align(btn_ok, LV_ALIGN_TOP_LEFT, 170, 40);
    lv_obj_set_width(btn_ok, 65);
    lv_obj_add_event_cb(btn_ok, s_btn_connect_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_ok = lv_label_create(btn_ok);
    lv_label_set_text(lbl_ok, "OK");
    lv_obj_set_style_text_font(lbl_ok, &lv_font_montserrat_20, 0);
    lv_obj_center(lbl_ok);

    lv_obj_t *btn_del = lv_btn_create(s_pass_page);
    lv_obj_align(btn_del, LV_ALIGN_TOP_LEFT, 245, 40);
    lv_obj_set_width(btn_del, 65);
    lv_obj_add_event_cb(btn_del, s_btn_del_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_del = lv_label_create(btn_del);
    lv_label_set_text(lbl_del, LV_SYMBOL_BACKSPACE);
    lv_obj_set_style_text_font(lbl_del, &lv_font_montserrat_20, 0);
    lv_obj_center(lbl_del);

    /* ---- roller 样式 ---- */
    static lv_style_t s_roller_style;
    lv_style_init(&s_roller_style);
    lv_style_set_bg_color(&s_roller_style, lv_color_black());
    lv_style_set_text_color(&s_roller_style, lv_color_white());
    lv_style_set_border_width(&s_roller_style, 0);
    lv_style_set_pad_all(&s_roller_style, 0);
    lv_style_set_radius(&s_roller_style, 0);

    /* 数字 roller */
    s_roller_num = lv_roller_create(s_pass_page);
    lv_obj_add_style(s_roller_num, &s_roller_style, 0);
    lv_obj_set_style_bg_opa(s_roller_num, LV_OPA_50, LV_PART_SELECTED);
    lv_roller_set_options(s_roller_num, "0\n1\n2\n3\n4\n5\n6\n7\n8\n9", LV_ROLLER_MODE_INFINITE);
    lv_roller_set_visible_row_count(s_roller_num, 3);
    lv_roller_set_selected(s_roller_num, 5, LV_ANIM_OFF);
    lv_obj_set_width(s_roller_num, 90);
    lv_obj_set_style_text_font(s_roller_num, &lv_font_montserrat_20, 0);
    lv_obj_align(s_roller_num, LV_ALIGN_BOTTOM_LEFT, 15, -53);
    lv_obj_add_event_cb(s_roller_num, s_mask_event_cb, LV_EVENT_ALL, NULL);

    lv_obj_t *btn_num = lv_btn_create(s_pass_page);
    lv_obj_align(btn_num, LV_ALIGN_BOTTOM_LEFT, 15, -10);
    lv_obj_set_width(btn_num, 90);
    lv_obj_add_event_cb(btn_num, s_btn_num_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_num = lv_label_create(btn_num);
    lv_label_set_text(lbl_num, LV_SYMBOL_OK);
    lv_obj_set_style_text_font(lbl_num, &lv_font_montserrat_20, 0);
    lv_obj_center(lbl_num);

    /* 小写字母 roller */
    s_roller_low = lv_roller_create(s_pass_page);
    lv_obj_add_style(s_roller_low, &s_roller_style, 0);
    lv_obj_set_style_bg_opa(s_roller_low, LV_OPA_50, LV_PART_SELECTED);
    lv_roller_set_options(s_roller_low,
        "a\nb\nc\nd\ne\nf\ng\nh\ni\nj\nk\nl\nm\nn\no\np\nq\nr\ns\nt\nu\nv\nw\nx\ny\nz",
        LV_ROLLER_MODE_INFINITE);
    lv_roller_set_visible_row_count(s_roller_low, 3);
    lv_roller_set_selected(s_roller_low, 15, LV_ANIM_OFF);
    lv_obj_set_width(s_roller_low, 90);
    lv_obj_set_style_text_font(s_roller_low, &lv_font_montserrat_20, 0);
    lv_obj_align(s_roller_low, LV_ALIGN_BOTTOM_LEFT, 115, -53);
    lv_obj_add_event_cb(s_roller_low, s_mask_event_cb, LV_EVENT_ALL, NULL);

    lv_obj_t *btn_low = lv_btn_create(s_pass_page);
    lv_obj_align(btn_low, LV_ALIGN_BOTTOM_LEFT, 115, -10);
    lv_obj_set_width(btn_low, 90);
    lv_obj_add_event_cb(btn_low, s_btn_low_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_low = lv_label_create(btn_low);
    lv_label_set_text(lbl_low, LV_SYMBOL_OK);
    lv_obj_set_style_text_font(lbl_low, &lv_font_montserrat_20, 0);
    lv_obj_center(lbl_low);

    /* 大写字母 roller */
    s_roller_up = lv_roller_create(s_pass_page);
    lv_obj_add_style(s_roller_up, &s_roller_style, 0);
    lv_obj_set_style_bg_opa(s_roller_up, LV_OPA_50, LV_PART_SELECTED);
    lv_roller_set_options(s_roller_up,
        "A\nB\nC\nD\nE\nF\nG\nH\nI\nJ\nK\nL\nM\nN\nO\nP\nQ\nR\nS\nT\nU\nV\nW\nX\nY\nZ",
        LV_ROLLER_MODE_INFINITE);
    lv_roller_set_visible_row_count(s_roller_up, 3);
    lv_roller_set_selected(s_roller_up, 15, LV_ANIM_OFF);
    lv_obj_set_width(s_roller_up, 90);
    lv_obj_set_style_text_font(s_roller_up, &lv_font_montserrat_20, 0);
    lv_obj_align(s_roller_up, LV_ALIGN_BOTTOM_LEFT, 215, -53);
    lv_obj_add_event_cb(s_roller_up, s_mask_event_cb, LV_EVENT_ALL, NULL);

    lv_obj_t *btn_up = lv_btn_create(s_pass_page);
    lv_obj_align(btn_up, LV_ALIGN_BOTTOM_LEFT, 215, -10);
    lv_obj_set_width(btn_up, 90);
    lv_obj_add_event_cb(btn_up, s_btn_up_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_up = lv_label_create(btn_up);
    lv_label_set_text(lbl_up, LV_SYMBOL_OK);
    lv_obj_set_style_text_font(lbl_up, &lv_font_montserrat_20, 0);
    lv_obj_center(lbl_up);
}

/* ------------------------------------------------------------------ */
/* 扫描列表按钮 → 密码页                                              */
/* ------------------------------------------------------------------ */

static void s_list_btn_cb(lv_event_t *e)
{
    lv_obj_t *btn    = lv_event_get_target(e);
    const char *name = lv_list_get_btn_text(s_wifi_list, btn);
    if (!name) return;
    ESP_LOGI(TAG, "AP selected: %s", name);
    s_show_password_page(name);
}

/* ------------------------------------------------------------------ */
/* 返回主界面                                                          */
/* ------------------------------------------------------------------ */

static void s_btn_back_main_cb(lv_event_t *e)
{
    (void)e;
    if (s_scan_page) { lv_obj_del(s_scan_page); s_scan_page = NULL; }
    wifi_ctrl_deinit();
    icon_in_obj = NULL;
    icon_flag   = 0;
}

/* ------------------------------------------------------------------ */
/* wifi_ctrl 扫描完成回调（从 scan RTOS 任务上下文调用）               */
/* ------------------------------------------------------------------ */

static void s_on_scan_done(wifi_ctrl_evt_t evt, void *param)
{
    if (evt != WIFI_CTRL_EVT_SCAN_DONE || !param) return;
    const wifi_ctrl_scan_result_t *result = (const wifi_ctrl_scan_result_t *)param;

    lvgl_port_lock(0);
    lv_label_set_text_fmt(s_label_status, "%d WLAN", (int)result->count);

    /* 返回按钮 */
    lv_obj_t *btn_back = lv_btn_create(s_scan_page);
    lv_obj_set_size(btn_back, 60, 30);
    lv_obj_align(btn_back, LV_ALIGN_TOP_LEFT, 0, 5);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, s_btn_back_main_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_back, LV_ALIGN_CENTER, -10, 0);

    /* AP 列表 */
    s_wifi_list = lv_list_create(s_scan_page);
    lv_obj_set_size(s_wifi_list, 320, 200);
    lv_obj_align(s_wifi_list, LV_ALIGN_TOP_LEFT, 0, 40);
    lv_obj_set_style_border_width(s_wifi_list, 0, 0);
    lv_obj_set_style_text_font(s_wifi_list, &font_alipuhui20, 0);
    lv_obj_set_scrollbar_mode(s_wifi_list, LV_SCROLLBAR_MODE_OFF);

    for (int32_t i = 0; i < result->count; i++) {
        lv_obj_t *btn = lv_list_add_btn(s_wifi_list, LV_SYMBOL_WIFI,
                                        result->aps[i].ssid);
        lv_obj_add_event_cb(btn, s_list_btn_cb, LV_EVENT_CLICKED, NULL);
    }
    lvgl_port_unlock();
}

/* ------------------------------------------------------------------ */
/* 公共入口                                                            */
/* ------------------------------------------------------------------ */

void view_wifi_show(lv_event_t *e)
{
    (void)e;

    s_scan_page = s_pass_page = s_conn_page = NULL;

    static lv_style_t s_style;
    lv_style_init(&s_style);
    lv_style_set_radius(&s_style, 10);
    lv_style_set_bg_opa(&s_style, LV_OPA_COVER);
    lv_style_set_bg_color(&s_style, lv_color_hex(0xFFFFFF));
    lv_style_set_border_width(&s_style, 0);
    lv_style_set_pad_all(&s_style, 0);
    lv_style_set_width(&s_style, 320);
    lv_style_set_height(&s_style, 240);

    /* 若已连接，显示提示后直接退出 */
    if (wifi_ctrl_is_connected()) {
        s_scan_page = lv_obj_create(lv_scr_act());
        lv_obj_add_style(s_scan_page, &s_style, 0);
        icon_in_obj = s_scan_page;
        icon_flag   = 5;

        lv_obj_t *lbl = lv_label_create(s_scan_page);
        lv_label_set_text(lbl, "WLAN 已连接");
        lv_obj_set_style_text_font(lbl, &font_alipuhui20, 0);
        lv_obj_align(lbl, LV_ALIGN_CENTER, 0, -50);
        lv_obj_del_delayed(s_scan_page, 2000);
        return;
    }

    /* 扫描页面骨架 */
    s_scan_page = lv_obj_create(lv_scr_act());
    lv_obj_add_style(s_scan_page, &s_style, 0);
    icon_in_obj = s_scan_page;
    icon_flag   = 5;

    /* 标题栏 */
    lv_obj_t *title_bar = lv_obj_create(s_scan_page);
    lv_obj_set_size(title_bar, 320, 40);
    lv_obj_set_style_pad_all(title_bar, 0, 0);
    lv_obj_align(title_bar, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(title_bar, lv_color_hex(0x008b8b), 0);
    lv_obj_set_style_border_width(title_bar, 0, 0);

    s_label_status = lv_label_create(title_bar);
    lv_label_set_text(s_label_status, "WLAN 扫描中...");
    lv_obj_set_style_text_color(s_label_status, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(s_label_status, &font_alipuhui20, 0);
    lv_obj_align(s_label_status, LV_ALIGN_CENTER, 0, 0);

    wifi_ctrl_scan_start(s_on_scan_done);
}
