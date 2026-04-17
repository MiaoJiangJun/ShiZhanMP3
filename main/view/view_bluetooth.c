/**
 * @file view_bluetooth.c
 * @brief 蓝牙设置界面 —— 提供"蓝牙音量调节器"（BLE HID）等功能入口
 *
 * ─────────────────────────────────────────────────────────────────
 * 【功能说明】
 *   本模块实现一个简易蓝牙功能选择菜单，目前仅有一项功能可用：
 *   "蓝牙音量调节器" — 将设备模拟为 BLE HID（Human Interface Device）
 *   外设，可连接到 PC/手机，通过按键发送音量上/下指令（HID Usage Code）。
 *
 * 【界面结构】
 *   ┌────────────────────────────────────────────────┐ top: 40px
 *   │ [←]   标题文字（蓝牙设置 / 蓝牙音量控制器）   │
 *   ├────────────────────────────────────────────────┤
 *   │                                                 │
 *   │  [🔵 蓝牙音量调节器]   (270×70，紫色 #B87FA8) │
 *   │  [🔵 搜索蓝牙设备  ]   (270×70，深紫 #8A6FA0) │
 *   │                                                 │
 *   └────────────────────────────────────────────────┘
 *
 * 【状态变量】
 *   s_bt_started：防止重复初始化 BLE 栈，也用于退出时决定是否 bt_hid_end()。
 *   s_menu_panel：点击"音量调节器"后通过 LV_OBJ_FLAG_HIDDEN 隐藏，
 *                 标题栏文字切换为"蓝牙音量控制器"，无需跳转新页面。
 *
 * ─────────────────────────────────────────────────────────────────
 */
#include "view_bluetooth.h"
#include "app_ui_common.h"
#include "bt/ble_hidd_demo.h"

static const char *TAG = "view_bluetooth";

/**
 * s_title_label：标题栏中间的文字标签。
 *   初始值 "蓝牙设置"，点击"音量调节器"后改为 "蓝牙音量控制器"。
 *   这样用户知道当前已进入音量控制模式，无需新建页面。
 */
static lv_obj_t *s_title_label;

/**
 * s_menu_panel：主菜单功能选项面板（flex column 布局）。
 *   点击具体功能后通过 lv_obj_add_flag(..., LV_OBJ_FLAG_HIDDEN) 隐藏，
 *   而不是 lv_obj_del，方便将来"返回菜单"时重新显示。
 */
static lv_obj_t *s_menu_panel;

/**
 * s_bt_started：BLE HID 是否已启动的标志。
 *   - false：尚未调用 app_hid_ctrl()，BLE 栈未初始化
 *   - true ：已调用 app_hid_ctrl()，退出时需调用 bt_hid_end() 清理 BLE 栈
 *   防止用户多次点击同一功能导致 BLE 栈重复初始化（bt_hid_start 通常不幂等）。
 */
static bool      s_bt_started = false;

/* ---------- 返回按钮 ---------- */

/**
 * @brief 标题栏"返回"按钮回调：清理 BLE 栈并退出蓝牙模块
 *
 * 操作序列：
 *   1. 若 BLE HID 已启动（s_bt_started=true），调用 bt_hid_end() 关闭 BLE 广播
 *      并释放 BT 驱动资源，防止蓝牙任务在后台继续运行
 *   2. lv_obj_del(icon_in_obj)：删除整个蓝牙模块根容器及所有子控件
 *   3. 清零 icon_in_obj 和 icon_flag，通知主菜单蓝牙图标已退出
 */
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

/**
 * @brief "蓝牙音量调节器"菜单项回调
 *
 * 操作：
 *   1. 隐藏 s_menu_panel（改为隐藏而非删除，便于可能的"返回菜单"扩展）
 *   2. 更新 s_title_label 文字，告知用户当前处于音量控制模式
 *   3. 置 s_bt_started = true（返回时触发 bt_hid_end 清理）
 *   4. 调用 app_hid_ctrl()：
 *      - 初始化 BLE HID Profile（GAP、GATT、HID Service）
 *      - 开始 BLE 广播，等待主机（PC/手机）连接
 *      - 配对成功后，后续通过 app_hid_ctrl 的内部 API 发送音量 HID 报告帧
 *
 * BLE HID 工作原理简述：
 *   设备模拟为蓝牙 HID Consumer Control 设备，发送 Usage Code 0xE9（音量+）
 *   或 0xEA（音量-）的短报告帧，主机将其解释为媒体音量操作。
 */
static void s_btn_volume_ctrl_cb(lv_event_t *e)
{
    (void)e;
    lv_obj_add_flag(s_menu_panel, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(s_title_label, "蓝牙音量控制器");
    s_bt_started = true;
    app_hid_ctrl();
}

/* ---------- 搜索蓝牙设备按钮（预留，功能待实现）---------- */

/**
 * @brief "搜索蓝牙设备"菜单项回调（尚未实现）
 *
 * TODO：实现 BLE/Classic BT 扫描，显示附近设备列表。
 *   可能需要切换到 BT Host 模式（GAP Observer role），
 *   与当前的 HID Peripheral 模式互斥，需先 bt_hid_end()。
 */
static void s_btn_scan_dev_cb(lv_event_t *e)
{
    (void)e;
    /* TODO: 搜索蓝牙设备功能待实现 */
    ESP_LOGI(TAG, "BLE scan not implemented yet");
}

/* ---------- 公共入口 ---------- */

/**
 * @brief 蓝牙设置界面公共入口（由主菜单图标点击触发）
 *
 * 布局构建步骤：
 *   1. 创建全屏白色根容器（icon_in_obj，icon_flag=6）
 *   2. 标题栏（紫色 #B87FA8，40px 高）：左侧返回按钮 + 居中标题文字
 *   3. 菜单面板（flex column 布局，200px 高，等分行间距）：
 *      - "蓝牙音量调节器"按钮（紫色，280×70）
 *      - "搜索蓝牙设备"按钮（深紫，280×70，未实现）
 *
 * LV_FLEX_FLOW_COLUMN：子控件纵向排列
 * LV_FLEX_ALIGN_SPACE_EVENLY：行间距均等（类似 CSS justify-content: space-evenly）
 *
 * icon_flag = 6：蓝牙模块标识符（与主菜单图标索引对应）。
 */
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
    icon_flag = 6;   /* 蓝牙模块标识符 */

    /* -------- 标题栏（紫色，40px 高）-------- */
    lv_obj_t *title_bar = lv_obj_create(icon_in_obj);
    lv_obj_set_size(title_bar, 320, 40);
    lv_obj_set_style_pad_all(title_bar, 0, 0);
    lv_obj_align(title_bar, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(title_bar, lv_color_hex(0xb87fa8), 0);  /* 柔和紫 */
    lv_obj_set_style_border_width(title_bar, 0, 0);

    s_title_label = lv_label_create(title_bar);
    lv_label_set_text(s_title_label, "蓝牙设置");
    lv_obj_set_style_text_color(s_title_label, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(s_title_label, &font_alipuhui20, 0);
    lv_obj_align(s_title_label, LV_ALIGN_CENTER, 0, 0);

    /* 返回按钮（透明背景，左对齐） */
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

    /* -------- 菜单面板（flex column，纵向等分布局）-------- */
    s_menu_panel = lv_obj_create(icon_in_obj);
    lv_obj_set_size(s_menu_panel, 320, 200);
    lv_obj_align(s_menu_panel, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_pad_all(s_menu_panel, 0, 0);
    lv_obj_set_style_border_width(s_menu_panel, 0, 0);
    lv_obj_set_style_radius(s_menu_panel, 0, 0);
    lv_obj_set_style_bg_color(s_menu_panel, lv_color_hex(0xffffff), 0);
    lv_obj_clear_flag(s_menu_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(s_menu_panel, LV_FLEX_FLOW_COLUMN);
    /* LV_FLEX_ALIGN_SPACE_EVENLY：每行之间（及首尾）等分剩余高度 */
    lv_obj_set_flex_align(s_menu_panel, LV_FLEX_ALIGN_SPACE_EVENLY,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    /* 蓝牙音量调节器按钮（当前唯一可用功能）*/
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

    /* 搜索蓝牙设备按钮（功能待实现，颜色稍深以示区分）*/
    lv_obj_t *btn_scan = lv_btn_create(s_menu_panel);
    lv_obj_set_size(btn_scan, 280, 70);
    lv_obj_set_style_bg_color(btn_scan, lv_color_hex(0x8a6fa0), 0);  /* 深紫 */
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
