#include "app_ui_common.h"
#include <time.h>

lv_obj_t *main_obj;
lv_obj_t *main_text_label;
lv_obj_t *icon_in_obj;
int icon_flag;
lv_obj_t *lckfb_logo;

/* ================================================================
 * 功能关闭时的通用空白界面桩函数
 * 当某功能宏为 0 时，点击图标将显示带"返回"按钮的空白页面
 * ================================================================ */
#if !FEATURE_ATTITUDE_EN || !FEATURE_MUSIC_EN || !FEATURE_SDCARD_EN || \
    !FEATURE_CAMERA_EN  || !FEATURE_WIFI_EN   || !FEATURE_BLUETOOTH_EN || \
    !FEATURE_NOVEL_EN

static void _disabled_back_cb(lv_event_t *e)
{
    lv_obj_del(icon_in_obj);
    icon_flag = 0;
}

static void _show_disabled_page(int flag_val)
{
    icon_flag = flag_val;

    icon_in_obj = lv_obj_create(lv_scr_act());
    lv_obj_set_size(icon_in_obj, 320, 240);
    lv_obj_set_pos(icon_in_obj, 0, 0);
    lv_obj_set_style_radius(icon_in_obj, 0, 0);
    lv_obj_set_style_border_width(icon_in_obj, 0, 0);
    lv_obj_set_style_pad_all(icon_in_obj, 0, 0);

    lv_obj_t *btn_back = lv_btn_create(icon_in_obj);
    lv_obj_set_size(btn_back, 60, 30);
    lv_obj_align(btn_back, LV_ALIGN_TOP_LEFT, 5, 5);
    lv_obj_add_event_cb(btn_back, _disabled_back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, "返回");
    lv_obj_center(lbl_back);

    lv_obj_t *label = lv_label_create(icon_in_obj);
    lv_obj_set_style_text_font(label, &font_alipuhui20, 0);
    lv_label_set_text(label, "功能未开启");
    lv_obj_center(label);
}
#endif

/* 姿态传感器 */
#if !FEATURE_ATTITUDE_EN
void view_attitude_show(lv_event_t *e)   { _show_disabled_page(1); }
#endif

/* 音乐播放器 */
#if !FEATURE_MUSIC_EN
void view_music_show(lv_event_t *e)      { _show_disabled_page(2); }
void ai_gui_in(void)        {}
void ai_gui_out(void)       {}
void ai_play(void)          {}
void ai_pause(void)         {}
void ai_resume(void)        {}
void ai_prev_music(void)    {}
void ai_next_music(void)    {}
void ai_volume_up(void)     {}
void ai_volume_down(void)   {}
/* ai_open_icon1~6 和 ai_tuichu 定义在 view_main.c，始终编译，此处不需要桩 */
#endif

/* SD 卡 */
#if !FEATURE_SDCARD_EN
void view_sdcard_show(lv_event_t *e)     { _show_disabled_page(3); }
#endif

/* 摄像头 */
#if !FEATURE_CAMERA_EN
void view_camera_show(lv_event_t *e)     { _show_disabled_page(4); }
#endif

/* WiFi 设置 */
#if !FEATURE_WIFI_EN
void view_wifi_show(lv_event_t *e)                       { _show_disabled_page(5); }
/* wifi_ctrl 未编译时提供空桩，保证 view_main.c 链接成功 */
void wifi_ctrl_set_sntp_cb(void (*cb)(struct tm *ti))    { (void)cb; }
#endif

/* 蓝牙控制器 */
#if !FEATURE_BLUETOOTH_EN
void view_bluetooth_show(lv_event_t *e)  { _show_disabled_page(6); }
#endif

/* 小说阅读器 */
#if !FEATURE_NOVEL_EN
void view_novel_show(lv_event_t *e)      { _show_disabled_page(7); }
#endif
