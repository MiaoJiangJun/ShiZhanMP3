/*********************** 开机界面 ****************************/
#include "app_ui_common.h"

// 设置角度的回调函数
static void set_angle(void *img, int32_t v)
{
    lv_img_set_angle(img, v);
}

// 开机界面
void lv_gui_start(void)
{
    lvgl_port_lock(0);
    // 显示logo
    LV_IMG_DECLARE(image_lckfb_logo);
    lckfb_logo = lv_img_create(lv_scr_act());
    lv_img_set_src(lckfb_logo, &image_lckfb_logo);
    lv_obj_align(lckfb_logo, LV_ALIGN_CENTER, 0, 0);
    lv_img_set_pivot(lckfb_logo, 60, 60);

    // 设置旋转动画
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, lckfb_logo);
    lv_anim_set_exec_cb(&a, set_angle);
    lv_anim_set_values(&a, 0, 3600);
    lv_anim_set_time(&a, 200);
    lv_anim_set_repeat_count(&a, 5);
    lv_anim_start(&a);
    lvgl_port_unlock();
}
