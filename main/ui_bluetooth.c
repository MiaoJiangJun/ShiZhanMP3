/******************************** 第6个图标 蓝牙设置 应用程序 *********************/
#include "app_ui_common.h"
#include "bt/ble_hidd_demo.h"

static lv_obj_t *ble_label;
static lv_obj_t *btn_ble_back;
static lv_obj_t *ble_menu_panel;
// 标记当前是否已进入 HID 控制子界面（用于返回时决定是否调用 bt_hid_end）
static bool      ble_bt_started = false;

// 返回按钮事件处理函数
// 在菜单页时直接关闭界面；在 HID 功能页时先关闭蓝牙再关闭界面
static void btn_ble_back_cb(lv_event_t *e)
{
    if (ble_bt_started) {
        bt_hid_end();
        ble_bt_started = false;
    }
    lv_obj_del(icon_in_obj);
    icon_flag = 0;
}

// 点击"蓝牙音量调节器"：隐藏菜单页，跳转到 HID 音量控制界面
static void btn_volume_ctrl_cb(lv_event_t *e)
{
    lv_obj_add_flag(ble_menu_panel, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(ble_label, "蓝牙音量控制器");
    ble_bt_started = true;
    app_hid_ctrl();
}

// 点击"搜索蓝牙设备"（功能待实现）
static void btn_scan_dev_cb(lv_event_t *e)
{
    (void)e;
    // 预留：后续在这里创建扫描页并初始化 BLE 扫描流程
    // TODO: 搜索蓝牙设备功能
}

// 进入蓝牙设置应用
void btset_event_handler(lv_event_t *e)
{
    ble_bt_started = false;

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

    // -------- 标题栏 --------
    lv_obj_t *ble_title = lv_obj_create(icon_in_obj);
    lv_obj_set_size(ble_title, 320, 40);
    lv_obj_set_style_pad_all(ble_title, 0, 0);
    lv_obj_align(ble_title, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(ble_title, lv_color_hex(0xb87fa8), 0);

    ble_label = lv_label_create(ble_title);
    lv_label_set_text(ble_label, "蓝牙设置");
    lv_obj_set_style_text_color(ble_label, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(ble_label, &font_alipuhui20, 0);
    lv_obj_align(ble_label, LV_ALIGN_CENTER, 0, 0);

    btn_ble_back = lv_btn_create(ble_title);
    lv_obj_align(btn_ble_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_size(btn_ble_back, 60, 30);
    lv_obj_set_style_border_width(btn_ble_back, 0, 0);
    lv_obj_set_style_pad_all(btn_ble_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_ble_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_ble_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_ble_back, btn_ble_back_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label_back = lv_label_create(btn_ble_back);
    lv_label_set_text(label_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(label_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(label_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(label_back, LV_ALIGN_CENTER, -10, 0);

    // -------- 菜单选择面板（标题栏下方 320×200 区域）--------
    ble_menu_panel = lv_obj_create(icon_in_obj);
    lv_obj_set_size(ble_menu_panel, 320, 200);
    lv_obj_align(ble_menu_panel, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_pad_all(ble_menu_panel, 0, 0);
    lv_obj_set_style_border_width(ble_menu_panel, 0, 0);
    lv_obj_set_style_radius(ble_menu_panel, 0, 0);
    lv_obj_set_style_bg_color(ble_menu_panel, lv_color_hex(0xffffff), 0);
    lv_obj_clear_flag(ble_menu_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(ble_menu_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(ble_menu_panel, LV_FLEX_ALIGN_SPACE_EVENLY,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    // 蓝牙音量调节器按钮
    lv_obj_t *btn_vol = lv_btn_create(ble_menu_panel);
    lv_obj_set_size(btn_vol, 280, 70);
    lv_obj_set_style_bg_color(btn_vol, lv_color_hex(0xb87fa8), 0);
    lv_obj_set_style_radius(btn_vol, 10, 0);
    lv_obj_set_style_border_width(btn_vol, 0, 0);
    lv_obj_set_style_shadow_opa(btn_vol, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_vol, btn_volume_ctrl_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label_vol = lv_label_create(btn_vol);
    lv_label_set_text(label_vol, LV_SYMBOL_BLUETOOTH "  蓝牙音量调节器");
    lv_obj_set_style_text_font(label_vol, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(label_vol, lv_color_hex(0xffffff), 0);
    lv_obj_align(label_vol, LV_ALIGN_CENTER, 0, 0);

    // 搜索蓝牙设备按钮
    lv_obj_t *btn_scan = lv_btn_create(ble_menu_panel);
    lv_obj_set_size(btn_scan, 280, 70);
    lv_obj_set_style_bg_color(btn_scan, lv_color_hex(0x8a6fa0), 0);
    lv_obj_set_style_radius(btn_scan, 10, 0);
    lv_obj_set_style_border_width(btn_scan, 0, 0);
    lv_obj_set_style_shadow_opa(btn_scan, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_scan, btn_scan_dev_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label_scan = lv_label_create(btn_scan);
    lv_label_set_text(label_scan, LV_SYMBOL_BLUETOOTH "  搜索蓝牙设备");
    lv_obj_set_style_text_font(label_scan, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(label_scan, lv_color_hex(0xffffff), 0);
    lv_obj_align(label_scan, LV_ALIGN_CENTER, 0, 0);

    icon_flag = 6;
}
