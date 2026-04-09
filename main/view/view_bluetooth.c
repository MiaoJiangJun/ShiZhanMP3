/**
 * @file view_bluetooth.c
 * @brief 蓝牙设置应用 LVGL 界面，调用 bt/ble_hidd_demo.h 提供的蓝牙 API。
 */
#include "view_bluetooth.h"
#include "app_ui_common.h"
#include "bt/ble_hidd_demo.h"

static const char *TAG = "view_bluetooth";

static lv_obj_t *s_title_label;
static lv_obj_t *s_menu_panel;
static bool      s_bt_started = false;

/* ---------- 返回按钮 ---------- */
static void s_btn_back_cb(lv_event_t *e)
{
    (void)e;
    if (s_bt_started) {
        bt_hid_end();
        s_bt_started = false;
    }
    lv_obj_del(icon_in_obj);
    icon_in_obj = NULL;
    icon_flag   = 0;
}

/* ---------- 蓝牙音量调节器按钮 ---------- */
static void s_btn_volume_ctrl_cb(lv_event_t *e)
{
    (void)e;
    lv_obj_add_flag(s_menu_panel, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(s_title_label, "蓝牙音量控制器");
    s_bt_started = true;
    app_hid_ctrl();
}

/* ---------- 搜索蓝牙设备按钮（预留） ---------- */
static void s_btn_scan_dev_cb(lv_event_t *e)
{
    (void)e;
    /* TODO: 搜索蓝牙设备功能待实现 */
    ESP_LOGI(TAG, "BLE scan not implemented yet");
}

/* ---------- 公共入口 ---------- */
void view_bluetooth_show(lv_event_t *e)
{
    (void)e;
    s_bt_started = false;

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
    icon_flag = 6;

    /* -------- 标题栏 -------- */
    lv_obj_t *title_bar = lv_obj_create(icon_in_obj);
    lv_obj_set_size(title_bar, 320, 40);
    lv_obj_set_style_pad_all(title_bar, 0, 0);
    lv_obj_align(title_bar, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(title_bar, lv_color_hex(0xb87fa8), 0);
    lv_obj_set_style_border_width(title_bar, 0, 0);

    s_title_label = lv_label_create(title_bar);
    lv_label_set_text(s_title_label, "蓝牙设置");
    lv_obj_set_style_text_color(s_title_label, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(s_title_label, &font_alipuhui20, 0);
    lv_obj_align(s_title_label, LV_ALIGN_CENTER, 0, 0);

    lv_obj_t *btn_back = lv_btn_create(title_bar);
    lv_obj_align(btn_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_size(btn_back, 60, 30);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, s_btn_back_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label_back = lv_label_create(btn_back);
    lv_label_set_text(label_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(label_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(label_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(label_back, LV_ALIGN_CENTER, -10, 0);

    /* -------- 菜单面板 -------- */
    s_menu_panel = lv_obj_create(icon_in_obj);
    lv_obj_set_size(s_menu_panel, 320, 200);
    lv_obj_align(s_menu_panel, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_pad_all(s_menu_panel, 0, 0);
    lv_obj_set_style_border_width(s_menu_panel, 0, 0);
    lv_obj_set_style_radius(s_menu_panel, 0, 0);
    lv_obj_set_style_bg_color(s_menu_panel, lv_color_hex(0xffffff), 0);
    lv_obj_clear_flag(s_menu_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(s_menu_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_menu_panel, LV_FLEX_ALIGN_SPACE_EVENLY,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    /* 蓝牙音量调节器 */
    lv_obj_t *btn_vol = lv_btn_create(s_menu_panel);
    lv_obj_set_size(btn_vol, 280, 70);
    lv_obj_set_style_bg_color(btn_vol, lv_color_hex(0xb87fa8), 0);
    lv_obj_set_style_radius(btn_vol, 10, 0);
    lv_obj_set_style_border_width(btn_vol, 0, 0);
    lv_obj_set_style_shadow_opa(btn_vol, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_vol, s_btn_volume_ctrl_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label_vol = lv_label_create(btn_vol);
    lv_label_set_text(label_vol, LV_SYMBOL_BLUETOOTH "  蓝牙音量调节器");
    lv_obj_set_style_text_font(label_vol, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(label_vol, lv_color_hex(0xffffff), 0);
    lv_obj_align(label_vol, LV_ALIGN_CENTER, 0, 0);

    /* 搜索蓝牙设备 */
    lv_obj_t *btn_scan = lv_btn_create(s_menu_panel);
    lv_obj_set_size(btn_scan, 280, 70);
    lv_obj_set_style_bg_color(btn_scan, lv_color_hex(0x8a6fa0), 0);
    lv_obj_set_style_radius(btn_scan, 10, 0);
    lv_obj_set_style_border_width(btn_scan, 0, 0);
    lv_obj_set_style_shadow_opa(btn_scan, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_scan, s_btn_scan_dev_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label_scan = lv_label_create(btn_scan);
    lv_label_set_text(label_scan, LV_SYMBOL_BLUETOOTH "  搜索蓝牙设备");
    lv_obj_set_style_text_font(label_scan, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(label_scan, lv_color_hex(0xffffff), 0);
    lv_obj_align(label_scan, LV_ALIGN_CENTER, 0, 0);
}
