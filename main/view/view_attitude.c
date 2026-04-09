/**
 * @file view_attitude.c
 * @brief 姿态传感器应用 LVGL 界面，不包含任何硬件驱动代码。
 */
#include "view_attitude.h"
#include "app_ui_common.h"
#include "ctrl/attitude_ctrl.h"

static const char *TAG = "view_attitude";

/* ---------- 界面内 LVGL 对象句柄 ---------- */
static lv_obj_t *s_label_x;
static lv_obj_t *s_label_y;
static lv_obj_t *s_label_z;
static lv_obj_t *s_bar_x;
static lv_obj_t *s_bar_y;
static lv_obj_t *s_bar_z;
static lv_obj_t *s_title_label;

/* ---------- 返回按钮 ---------- */
static void s_btn_back_cb(lv_event_t *e)
{
    (void)e;
    attitude_ctrl_stop();
    lv_obj_del(icon_in_obj);
    icon_in_obj = NULL;
    icon_flag   = 0;
}

/* ---------- 初始化成功后创建数据显示控件 ---------- */
static void s_create_data_widgets(void)
{
    /* X 轴 */
    s_label_x = lv_label_create(icon_in_obj);
    lv_label_set_text(s_label_x, "X:");
    lv_obj_set_style_text_color(s_label_x, lv_color_hex(0x000000), 0);
    lv_obj_set_style_text_font(s_label_x, &lv_font_montserrat_20, 0);
    lv_obj_align(s_label_x, LV_ALIGN_TOP_LEFT, 20, 60);

    s_bar_x = lv_bar_create(icon_in_obj);
    lv_obj_set_size(s_bar_x, 200, 25);
    lv_obj_align(s_bar_x, LV_ALIGN_TOP_LEFT, 80, 60);
    lv_bar_set_mode(s_bar_x, LV_BAR_MODE_RANGE);
    lv_bar_set_range(s_bar_x, -101, 101);
    lv_bar_set_start_value(s_bar_x, -10, LV_ANIM_OFF);
    lv_bar_set_value(s_bar_x, 10, LV_ANIM_OFF);

    /* Y 轴 */
    s_label_y = lv_label_create(icon_in_obj);
    lv_label_set_text(s_label_y, "Y:");
    lv_obj_set_style_text_color(s_label_y, lv_color_hex(0x000000), 0);
    lv_obj_set_style_text_font(s_label_y, &lv_font_montserrat_20, 0);
    lv_obj_align(s_label_y, LV_ALIGN_TOP_LEFT, 20, 120);

    s_bar_y = lv_bar_create(icon_in_obj);
    lv_obj_set_size(s_bar_y, 200, 25);
    lv_obj_align(s_bar_y, LV_ALIGN_TOP_LEFT, 80, 120);
    lv_bar_set_mode(s_bar_y, LV_BAR_MODE_RANGE);
    lv_bar_set_range(s_bar_y, -101, 101);
    lv_bar_set_start_value(s_bar_y, -10, LV_ANIM_OFF);
    lv_bar_set_value(s_bar_y, 10, LV_ANIM_OFF);

    /* Z 轴 */
    s_label_z = lv_label_create(icon_in_obj);
    lv_label_set_text(s_label_z, "Z:");
    lv_obj_set_style_text_color(s_label_z, lv_color_hex(0x000000), 0);
    lv_obj_set_style_text_font(s_label_z, &lv_font_montserrat_20, 0);
    lv_obj_align(s_label_z, LV_ALIGN_TOP_LEFT, 20, 180);

    s_bar_z = lv_bar_create(icon_in_obj);
    lv_obj_set_size(s_bar_z, 200, 25);
    lv_obj_align(s_bar_z, LV_ALIGN_TOP_LEFT, 80, 180);
    lv_bar_set_mode(s_bar_z, LV_BAR_MODE_RANGE);
    lv_bar_set_range(s_bar_z, -101, 101);
    lv_bar_set_start_value(s_bar_z, -10, LV_ANIM_OFF);
    lv_bar_set_value(s_bar_z, 10, LV_ANIM_OFF);
}

/* ---------- attitude_ctrl 事件回调（在 LVGL 任务上下文中调用） ---------- */
static void s_on_att_event(attitude_evt_t evt, void *param)
{
    switch (evt) {
    case ATTITUDE_EVT_INIT_OK:
        ESP_LOGI(TAG, "sensor init OK, creating data widgets");
        s_create_data_widgets();
        break;

    case ATTITUDE_EVT_INIT_FAIL:
        ESP_LOGW(TAG, "sensor init FAIL");
        lv_label_set_text(s_title_label, "传感器错误");
        /* 2 秒后自动关闭界面 */
        lv_obj_del_delayed(icon_in_obj, 2000);
        icon_in_obj = NULL;
        icon_flag   = 0;
        break;

    case ATTITUDE_EVT_DATA: {
        const attitude_data_t *d = (const attitude_data_t *)param;
        if (!d || !s_label_x) break;

        lv_label_set_text_fmt(s_label_x, "X: %d", (int)d->x);
        lv_label_set_text_fmt(s_label_y, "Y: %d", (int)d->y);
        lv_label_set_text_fmt(s_label_z, "Z: %d", (int)d->z);
        lv_bar_set_start_value(s_bar_x, (int32_t)d->x - 10, LV_ANIM_OFF);
        lv_bar_set_value(s_bar_x,       (int32_t)d->x + 10, LV_ANIM_OFF);
        lv_bar_set_start_value(s_bar_y, (int32_t)d->y - 10, LV_ANIM_OFF);
        lv_bar_set_value(s_bar_y,       (int32_t)d->y + 10, LV_ANIM_OFF);
        lv_bar_set_start_value(s_bar_z, (int32_t)d->z - 10, LV_ANIM_OFF);
        lv_bar_set_value(s_bar_z,       (int32_t)d->z + 10, LV_ANIM_OFF);

        /* 运动状态文字 */
        if (d->motion_status & 0x80) {
            lv_label_set_text(s_title_label, "剧烈运动");
        } else if (d->motion_status & 0x40) {
            lv_label_set_text(s_title_label, "静止");
        } else if (d->motion_status & 0x20) {
            lv_label_set_text(s_title_label, "运动或震动");
        } else {
            lv_label_set_text(s_title_label, "运动监测");
        }
        break;
    }

    default:
        break;
    }
}

/* ---------- 公共入口 ---------- */
void view_attitude_show(lv_event_t *e)
{
    (void)e;

    /* 重置控件指针 */
    s_label_x = s_label_y = s_label_z = NULL;
    s_bar_x   = s_bar_y   = s_bar_z   = NULL;

    /* 创建全屏根对象 */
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
    icon_flag = 1;

    /* 标题栏 */
    lv_obj_t *title_bar = lv_obj_create(icon_in_obj);
    lv_obj_set_size(title_bar, 320, 40);
    lv_obj_set_style_pad_all(title_bar, 0, 0);
    lv_obj_align(title_bar, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(title_bar, lv_color_hex(0x30a830), 0);
    lv_obj_set_style_border_width(title_bar, 0, 0);

    s_title_label = lv_label_create(title_bar);
    lv_label_set_text(s_title_label, "运动监测");
    lv_obj_set_style_text_color(s_title_label, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(s_title_label, &font_alipuhui20, 0);
    lv_obj_align(s_title_label, LV_ALIGN_CENTER, 0, 0);

    /* 返回按钮 */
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

    /* 启动传感器控制层 */
    attitude_ctrl_start(s_on_att_event);
}
