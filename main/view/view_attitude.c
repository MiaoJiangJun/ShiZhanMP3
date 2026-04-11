/**
 * @file view_attitude.c
 * @brief 电子流体模拟器 — 利用 FLIP 算法将 QMI8658 重力数据转化为
 *        可随板卡晃动流动的液体动画，渲染到全屏 LVGL image 控件。
 */
#include "view_attitude.h"
#include "app_ui_common.h"
#include "ctrl/attitude_ctrl.h"
#include "flip_sim.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <math.h>
#include <stdio.h>
#include <string.h>


static const char *TAG = "view_fluid";

/* ------------------------------------------------------------------ */
/* 模拟参数                                                             */
/* ------------------------------------------------------------------ */
#define SIM_W            80    /**< 模拟网格列数（仍供 flip_create 使用） */
#define SIM_H            60    /**< 模拟网格行数 */

static const int32_t SCREEN_W  = 320;   /**< 屏幕宽（像素） */
static const int32_t SCREEN_H  = 240;   /**< 屏幕高（像素） */
static const int32_t SIM_FPS   = 25;    /**< 目标帧率 */
static const int32_t FRAME_MS  = 1000 / 25; /**< 每帧时间（ms）*/

/** 活跃粒子上限：250 粒子 + VIS_R=5 时底部堆积约占1/3屏幕 */
static const int32_t FLUID_MAX_PARTICLES = 250;
/* ------------------------------------------------------------------ */
static lv_obj_t      *s_root_obj    = NULL;  /* 全屏根容器 */
static lv_obj_t      *s_img_obj     = NULL;  /* image widget */
static lv_img_dsc_t   s_img_dsc;
static lv_obj_t      *s_acce_label  = NULL;  /* 加速度调试标签 */
static lv_timer_t    *s_debug_timer = NULL;  /* 标签刷新定时器 */

static uint16_t      *s_rgb565_buf = NULL;  /* 320×240×2 = 150 KB, PSRAM */
static TaskHandle_t   s_fluid_task = NULL;
static volatile bool  s_stop_flag  = false;

/* 密度网格（任务栈内，float[80×60] ≈ 19 KB）*/

/* ------------------------------------------------------------------ */
/* 颜色 LUT：256 级深蓝→亮蓝渐变（内部 RAM）                          */
/* ------------------------------------------------------------------ */
static uint16_t s_lut[256];

/* 调试用：最新重力读数缓存（流体任务写，LVGL timer 读）*/
static volatile float s_dbg_ax = 0.0f;  /* AngleX 度 */
static volatile float s_dbg_ay = 0.0f;  /* AngleY 度 */
static volatile float s_dbg_az = 0.0f;  /* AngleZ 度 */
static volatile float s_dbg_gx = 0.0f;  /* 传入 flip_step 的 gx */
static volatile float s_dbg_gy = 0.0f;  /* 传入 flip_step 的 gy */

static void s_build_lut(void)
{
    /* LUT[0]   : 背景色 #051020 (极深山莽蓝) */
    /* LUT[1-255]: 统一水色 #29B6F6 (亮蓝，方便观察粒子轨迹) */
    uint16_t bg = (uint16_t)(((0x00a6ff & 0xF80000) >> 16) |
                             ((0x00a6ff & 0xFC00) >> 13) |
                             ((0x00a6ff & 0x1C00) << 3) |
                             ((0x00a6ff & 0xF8) << 5));
    uint16_t wc = (uint16_t)(((0x00ebff & 0xF80000) >> 16) |
                             ((0x00ebff & 0xFC00) >> 13) |
                             ((0x00ebff & 0x1C00) << 3) |
                             ((0x00ebff & 0xF8) << 5));
    s_lut[0] = bg;
    for (int i = 1; i < 256; i++) s_lut[i] = wc;
}

/* ------------------------------------------------------------------ */
/* 调试标签定时器回调（100~150 ms，在 LVGL 任务上下文执行，无需加锁）*/
/* ------------------------------------------------------------------ */
static void s_debug_label_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_acce_label) return;
    /* lv_label_set_text_fmt 不支持 %+ 修饰符，改用标准 snprintf */
    char buf[64];
    snprintf(buf, sizeof(buf),
        "AX:%+.1f AY:%+.1f AZ:%+.1f\ngx:%+.2f gy:%+.2f",
        (double)s_dbg_ax, (double)s_dbg_ay, (double)s_dbg_az,
        (double)s_dbg_gx, (double)s_dbg_gy);
    lv_label_set_text(s_acce_label, buf);
}

/* ------------------------------------------------------------------ */
/* 粒子位置缓冲（任务栈内，仅需 2×100×4 = 800 B）                        */
/* ------------------------------------------------------------------ */

/** 屏幕显示半径（像素），配合 r=1.2h 的物理间距 9.5px：225粒子底部堆积约覆盖 80px */
static const int32_t VIS_R = 7;

/* ------------------------------------------------------------------ */
/* 粒子圆形渲染：先初始化背景，再绘制每个圆形小球                */
/* ------------------------------------------------------------------ */
static void s_render_particles(const float *px, const float *py, int32_t np)
{
    /* 1. 全屏刷背景 */
    uint16_t bg = s_lut[0];
    uint16_t wc = s_lut[1];   /* 水色 #29B6F6 */
    int32_t total = SCREEN_W * SCREEN_H;
    for (int32_t i = 0; i < total; i++) {
        s_rgb565_buf[i] = bg;
    }

    /* 2. 每个粒子绘制填充圆 */
    int32_t r2 = VIS_R * VIS_R;
    for (int32_t i = 0; i < np; i++) {
        int32_t sx = (int32_t)(px[i] * (float)SCREEN_W);
        int32_t sy = (int32_t)(py[i] * (float)SCREEN_H);
        for (int32_t dy = -VIS_R; dy <= VIS_R; dy++) {
            int32_t y = sy + dy;
            if (y < 0 || y >= SCREEN_H) continue;
            int32_t dy2 = dy * dy;
            for (int32_t dx = -VIS_R; dx <= VIS_R; dx++) {
                if (dx * dx + dy2 > r2) continue;
                int32_t x = sx + dx;
                if (x < 0 || x >= SCREEN_W) continue;
                s_rgb565_buf[y * SCREEN_W + x] = wc;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* 流体模拟任务（Core 1, 优先级 5）                                    */
/* ------------------------------------------------------------------ */
static void task_fluid_sim(void *arg)
{
    (void)arg;

    /* 创建 FLIP 模拟器：宽高比与网格一致，填充比 40% */
    const float sim_w = 1.0f;
    const float sim_h = sim_w * ((float)(SIM_H + 1) / (float)(SIM_W + 1));
    FlipFluid *f = flip_create(sim_w, sim_h, SIM_W, SIM_H, 0.4f);
    if (!f) {
        ESP_LOGE(TAG, "flip_create failed (insufficient PSRAM?)");
        goto _task_exit;
    }

    flip_set_gravity_scale(f, 9.81f);
    /* flip_ratio=0.7 引入足够鄰尼；push_iters=1 防止位置-速度不一致加剧外力；pressure_iters=12 平衡精度和能耗 */
    flip_set_solver_quality(f, 1, 12, 0.7f);
    /* 限制粒子数量，方便调试 */
    flip_trim_particles(f, FLUID_MAX_PARTICLES);

    {
        float px_buf[FLUID_MAX_PARTICLES];  /* 粒子归一化 x 坐标 */
        float py_buf[FLUID_MAX_PARTICLES];  /* 粒子归一化 y 坐标 */
        const float dt = 1.0f / (float)SIM_FPS;
        TickType_t last_wake = xTaskGetTickCount();

        while (!s_stop_flag) {
            vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(FRAME_MS));

            /* 读取重力（直接调用，I2C 驱动内部线程安全） */
            fluid_grav_t grav = attitude_ctrl_get_grav();
            /* 缓存调试数据（不加锁，显示允许极少误差） */
            s_dbg_ax = grav.angle_x;
            s_dbg_ay = grav.angle_y;
            s_dbg_az = grav.angle_z;
            s_dbg_gx = grav.gy;
            s_dbg_gy = grav.gx;

            /* 推进一帧 */
            flip_step(f, dt, grav.gy, grav.gx);

            /* 获取粒子归一化坐标并渲染为圆形小球（无需持有 LVGL 锁） */
            int32_t np = flip_get_particles(f, px_buf, py_buf, FLUID_MAX_PARTICLES);
            s_render_particles(px_buf, py_buf, np);

            /* 通知 LVGL 重绘 */
            if (!s_stop_flag) {
                lvgl_port_lock(0);
                if (s_img_obj) {
                    lv_img_set_src(s_img_obj, &s_img_dsc);
                }
                lvgl_port_unlock();
            }
        }
    }

    flip_destroy(f);

_task_exit:
    /* 释放帧缓冲并删除 LVGL 根对象 */
    heap_caps_free(s_rgb565_buf);
    s_rgb565_buf = NULL;

    lvgl_port_lock(0);
    /* 先删定时器，再删根对象（根对象销毁会连带删标签） */
    if (s_debug_timer) {
        lv_timer_del(s_debug_timer);
        s_debug_timer = NULL;
    }
    if (s_root_obj) {
        lv_obj_del(s_root_obj);
        s_root_obj = NULL;
    }
    /* 重置全局应用状态 */
    icon_in_obj = NULL;
    icon_flag   = 0;
    lvgl_port_unlock();

    s_img_obj    = NULL;
    s_acce_label = NULL;
    s_fluid_task = NULL;
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ */
/* 返回按钮回调                                                         */
/* ------------------------------------------------------------------ */
static void s_btn_back_cb(lv_event_t *e)
{
    (void)e;
    /* 仅设置标志位，任务自行清理（避免在 LVGL 事件中阻塞等待任务） */
    s_stop_flag = true;
    attitude_ctrl_stop();
}

/* ------------------------------------------------------------------ */
/* attitude_ctrl 事件回调（INIT_OK 后启动模拟任务）                    */
/* ------------------------------------------------------------------ */
static void s_on_att_event(attitude_evt_t evt, void *param)
{
    (void)param;
    switch (evt) {
    case ATTITUDE_EVT_INIT_OK:
        ESP_LOGI(TAG, "sensor OK, starting fluid sim task");
        s_stop_flag = false;

        /* 加速度调试标签（层叠在 canvas 之上，右下角） */
        s_acce_label = lv_label_create(s_root_obj);
        lv_obj_set_style_text_font(s_acce_label, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(s_acce_label, lv_color_hex(0xffff00), 0);
        lv_obj_set_style_bg_opa(s_acce_label, LV_OPA_40, 0);
        lv_obj_set_style_bg_color(s_acce_label, lv_color_hex(0x000000), 0);
        lv_obj_set_style_pad_ver(s_acce_label, 2, 0);
        lv_obj_set_style_pad_hor(s_acce_label, 4, 0);
        lv_label_set_text(s_acce_label, "X:-- Y:-- Z:--");
        lv_obj_align(s_acce_label, LV_ALIGN_BOTTOM_RIGHT, -2, -2);

        /* LVGL 定时器每 150ms 刷新标签（仅读缓存不做 I2C） */
        s_debug_timer = lv_timer_create(s_debug_label_timer_cb, 50, NULL);

        /* 分配 PSRAM 帧缓冲 */
        s_rgb565_buf = (uint16_t *)heap_caps_malloc(
            (size_t)SCREEN_W * SCREEN_H * sizeof(uint16_t),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_rgb565_buf) {
            ESP_LOGE(TAG, "RGB565 buf alloc failed");
            lv_label_set_text(
                lv_obj_get_child(lv_obj_get_child(s_root_obj, 0), 0),
                "内存不足");
            return;
        }
        /* 初始填充底色 */
        uint16_t bg_px = s_lut[0];
        for (int i = 0; i < SCREEN_W * SCREEN_H; i++) s_rgb565_buf[i] = bg_px;

        /* 初始化 LVGL img_dsc */
        memset(&s_img_dsc, 0, sizeof(s_img_dsc));
        s_img_dsc.header.always_zero = 0;
        s_img_dsc.header.cf          = LV_IMG_CF_TRUE_COLOR;
        s_img_dsc.header.w           = SCREEN_W;
        s_img_dsc.header.h           = SCREEN_H;
        s_img_dsc.data_size          = (uint32_t)(SCREEN_W * SCREEN_H * sizeof(uint16_t));
        s_img_dsc.data               = (const uint8_t *)s_rgb565_buf;

        /* 设置 image 源 */
        lv_img_set_src(s_img_obj, &s_img_dsc);
        lv_obj_set_size(s_img_obj, SCREEN_W, SCREEN_H);

        /* 启动模拟任务 */
        BaseType_t ok = xTaskCreatePinnedToCore(
            task_fluid_sim, "fluid_sim",
            8 * 1024,    /* 栎：px_buf+py_buf(共 800B) + 其余余量，流体算法在 PSRAM */
            NULL, 5, &s_fluid_task, 1);
        if (ok != pdPASS) {
            ESP_LOGE(TAG, "xTaskCreate failed");
            heap_caps_free(s_rgb565_buf);
            s_rgb565_buf = NULL;
        }
        break;

    case ATTITUDE_EVT_INIT_FAIL:
        ESP_LOGW(TAG, "sensor init FAIL");
        /* 2 秒后关闭界面 */
        s_stop_flag = true;
        lv_obj_del_delayed(s_root_obj, 2000);
        s_root_obj  = NULL;
        icon_in_obj = NULL;
        icon_flag   = 0;
        break;

    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* 公共入口                                                             */
/* ------------------------------------------------------------------ */
void view_attitude_show(lv_event_t *e)
{
    (void)e;

    /* 防重入（同时重置调试控件句柄） */
    s_acce_label  = NULL;
    s_debug_timer = NULL;
    if (s_fluid_task != NULL) return;

    s_build_lut();

    /* 全屏根容器（黑色背景） */
    static lv_style_t s_style;
    lv_style_init(&s_style);
    lv_style_set_radius(&s_style, 0);
    lv_style_set_bg_opa(&s_style, LV_OPA_COVER);
    lv_style_set_bg_color(&s_style, lv_color_hex(0x000000));
    lv_style_set_border_width(&s_style, 0);
    lv_style_set_pad_all(&s_style, 0);
    lv_style_set_width(&s_style, SCREEN_W);
    lv_style_set_height(&s_style, SCREEN_H);

    s_root_obj = lv_obj_create(lv_scr_act());
    lv_obj_add_style(s_root_obj, &s_style, 0);
    lv_obj_set_pos(s_root_obj, 0, 0);
    lv_obj_clear_flag(s_root_obj, LV_OBJ_FLAG_SCROLLABLE);

    icon_in_obj = s_root_obj;
    icon_flag   = 1;

    /* 图像控件（初始无内容，等 INIT_OK 后绑定缓冲区） */
    s_img_obj = lv_img_create(s_root_obj);
    lv_obj_set_pos(s_img_obj, 0, 0);

    /* 返回按钮（置于 image 之上，半透明黑底） */
    lv_obj_t *btn_back = lv_btn_create(s_root_obj);
    lv_obj_set_size(btn_back, 50, 40);
    lv_obj_align(btn_back, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_30, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn_back, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_radius(btn_back, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, s_btn_back_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_back, LV_ALIGN_CENTER, 0, 0);

    /* 启动传感器（回调中创建模拟任务） */
    attitude_ctrl_start(s_on_att_event);
}
