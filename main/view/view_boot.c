/**
 * @file view_boot.c
 * @brief 开机 Logo 旋转动画实现
 *
 * 【唯一依赖】
 *   - LVGL（lv_img_create, lv_anim_t）
 *   - app_ui_common.h（引入全局 lckfb_logo 指针和 lvgl_port_lock/unlock）
 *
 * 【不包含的内容】
 *   - 任何 BSP 驱动调用
 *   - 任何文件系统操作
 *   - 任何 FreeRTOS 任务创建
 *   ← 符合 View 层职责约束
 *
 * @author Team
 * @date 2026-04-09
 */
#include "view_boot.h"
#include "app_ui_common.h"  /* lckfb_logo 全局画柄、lvgl_port_lock/unlock、font_alipuhui20 */

/**
 * @brief LVGL 动画执行回调：每帧更新图片旋转角度
 *
 * LVGL 动画系统通过此回调函数在每个动画 tick 设置目标属性。
 * 函数签名固定为 (void *target, int32_t value)，由动画引擎自动调用。
 *
 * @param img   动画目标对象（此处为 lv_obj_t *，即 lckfb_logo）
 * @param v     当前帧的角度值（0~3600，单位：0.1°，即 3600 = 360°）
 *
 * 【为什么传 void * 而不是 lv_obj_t *？】
 *   LVGL 动画 API lv_anim_set_exec_cb 要求回调签名为：
 *     void (*exec_cb)(void *obj, int32_t val)
 *   因此必须接受 void* 然后在内部强转为 lv_obj_t*。
 */
static void s_set_angle(void *img, int32_t v)
{
    lv_img_set_angle((lv_obj_t *)img, v);
    /* lv_img_set_angle：
     *   - 角度单位为 0.1 度（即 v=3600 等于旋转 360°）
     *   - 旋转中心由 lv_img_set_pivot 指定 */
}

void view_boot_show(void)
{
    /* ---------- 获取 LVGL 互斥锁 ----------
     * lvgl_port_lock(0) 表示永久等待（0 = 不指定超时，即 portMAX_DELAY）。
     * LVGL 不是线程安全的，所有 LVGL API 调用都必须在 lock/unlock 块内进行。
     * app_main 在启动后直接调用此函数，此时 LVGL 渲染任务已在 Core 0 运行，
     * 因此必须加锁防止并发修改对象树。
     */
    lvgl_port_lock(0);

    /* 声明外部图像资源（生成于 assets/image_lckfb_logo.c，C 数组形式存储 RGB565 数据）
     * LV_IMG_DECLARE 宏展开为：extern const lv_img_dsc_t image_lckfb_logo;
     * 实际图片数据存储在 Flash 中，LVGL 渲染时直接从 Flash 读取 */
    LV_IMG_DECLARE(image_lckfb_logo);

    /* 在当前活动屏幕上创建图像控件，并赋值到全局 lckfb_logo
     * lv_scr_act() 返回当前 LVGL 活动屏幕对象 */
    lckfb_logo = lv_img_create(lv_scr_act());
    lv_img_set_src(lckfb_logo, &image_lckfb_logo);  /* 绑定图像数据 */
    lv_obj_align(lckfb_logo, LV_ALIGN_CENTER, 0, 0); /* 居中对齐，偏移(0,0) */

    /* 设置旋转轴心为图片 (60, 60) 像素处
     * 图片尺寸为 120×120 px，(60,60) 正好是图片中心，
     * 使 Logo 以自身中心点为轴旋转（而非左上角）。
     * lv_img_set_pivot 的坐标以图片左上角为原点。 */
    lv_img_set_pivot(lckfb_logo, 60, 60);

    /* ---------- 配置旋转动画 ---------- */
    lv_anim_t a;
    lv_anim_init(&a);                     /* 清零动画描述符（等价于 memset(&a, 0, ...)）*/
    lv_anim_set_var(&a, lckfb_logo);      /* 动画目标：Logo 控件 */
    lv_anim_set_exec_cb(&a, s_set_angle); /* 每帧执行 s_set_angle() 更新角度 */
    lv_anim_set_values(&a, 0, 3600);      /* 起始值 0°，结束值 360°（单位 0.1°）*/
    lv_anim_set_time(&a, 200);            /* 每圈 200 ms（即 5 圈 = 1 秒）*/
    lv_anim_set_repeat_count(&a, 5);      /* 重复 5 次（总计 1 秒旋转）*/
    /* 注意：未设置 lv_anim_set_path_cb，默认使用线性插值（匀速旋转）*/
    lv_anim_start(&a);                    /* 提交动画到 LVGL 动画引擎队列 */

    lvgl_port_unlock();  /* 释放锁，允许 LVGL 渲染任务继续执行后续帧 */
}
