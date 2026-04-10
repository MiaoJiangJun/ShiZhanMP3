/**
 * @file attitude_ctrl.c
 * @brief 姿态传感器控制层实现，仅包含硬件驱动和数据逻辑，不依赖 LVGL。
 */
#include "attitude_ctrl.h"
#include "esp32_s3_szp.h"
#include "esp_log.h"
#include "lvgl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#define _USE_MATH_DEFINES
#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <stdlib.h>

static const char *TAG = "attitude_ctrl";

static attitude_cb_t    s_cb        = NULL;
static lv_timer_t      *s_timer     = NULL;

/* ------------------------------------------------------------------ */
/* attitude_ctrl_get_grav 内部状态                                     */
/* ------------------------------------------------------------------ */
/* 上一帧合法读数，用于异常帧丢弃 */
static float s_last_angle_x = 0.0f;
static float s_last_angle_y = 0.0f;
static float s_last_angle_z = 0.0f;
/* EMA 平滑后的 gx/gy（传给 flip_step） */
static float s_ema_gx = 0.0f;
static float s_ema_gy = 0.0f;
static bool  s_grav_inited = false;
/* 连续 spike 计数：同一"超限"读数连续出现 SPIKE_ACCEPT_CNT 帧
 * 则判定为真实位移（设备快速翻转），强制接受并更新基准。
 * QMI8658 故障帧通常只持续 1~2 帧，< SPIKE_ACCEPT_CNT 时仍丢弃。 */
static int   s_spike_cnt = 0;
/* EMA 系数：越大跟得越快，越小越平滑；0.3 ≈ 3 帧时间常数 */
static const float    GRAV_EMA_ALPHA   = 0.35f;
/* 认为是故障帧的单帧最大角度突变量（度）*/
static const float    GRAV_SPIKE_DEG   = 45.0f;
/* 连续超过 GRAV_SPIKE_DEG 帧数达到此值时，强制接受为真实位置 */
static const int      SPIKE_ACCEPT_CNT = 3;

/* ------------------------------------------------------------------ */
/* 内部辅助：在 LVGL 上下文中安全触发回调                             */
/* ------------------------------------------------------------------ */

/** lv_async_call 负载：将事件类型+可选数据派发给回调 */
typedef struct {
    attitude_evt_t     evt;
    attitude_data_t    data; /**< 仅 ATTITUDE_EVT_DATA 时有效 */
} s_async_ctx_t;

static void s_async_dispatch(void *arg)
{
    s_async_ctx_t *ctx = (s_async_ctx_t *)arg;
    if (s_cb) {
        s_cb(ctx->evt, (ctx->evt == ATTITUDE_EVT_DATA) ? &ctx->data : NULL);
    }
    free(ctx);
}

/** 从任意任务安全地把事件投递到 LVGL 任务 */
static void s_post_event(attitude_evt_t evt, const attitude_data_t *data)
{
    s_async_ctx_t *ctx = (s_async_ctx_t *)malloc(sizeof(s_async_ctx_t));
    if (!ctx) {
        ESP_LOGE(TAG, "malloc failed in s_post_event");
        return;
    }
    ctx->evt = evt;
    if (data) {
        ctx->data = *data;
    }
    lv_async_call(s_async_dispatch, ctx);
}

/* ------------------------------------------------------------------ */
/* LVGL 定时器回调（200 ms，在 LVGL 任务上下文中执行）                */
/* ------------------------------------------------------------------ */

static void s_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    t_sQMI8658 qmi;
    qmi8658_fetch_angleFromAcc(&qmi);

    attitude_data_t d;
    d.x             = (int32_t)roundf(qmi.AngleX);
    d.y             = (int32_t)roundf(qmi.AngleY);
    d.z             = (int32_t)roundf(qmi.AngleZ);
    d.motion_status = qmi8658_fetch_motion();

    /* 已在 LVGL 任务上下文，直接调用回调 */
    if (s_cb) {
        s_cb(ATTITUDE_EVT_DATA, &d);
    }
}

/* ------------------------------------------------------------------ */
/* 初始化任务（运行于 Core-1，结束后自删除）                           */
/* ------------------------------------------------------------------ */

static void s_init_task(void *arg)
{
    esp_err_t ret = qmi8658_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "qmi8658_init failed: %d", (int)ret);
        s_post_event(ATTITUDE_EVT_INIT_FAIL, NULL);
    } else {
        ESP_LOGI(TAG, "qmi8658_init OK");
        /* lv_timer_create 线程安全，可在非 LVGL 任务中调用 */
        s_timer = lv_timer_create(s_timer_cb, 200, NULL);
        s_post_event(ATTITUDE_EVT_INIT_OK, NULL);
    }
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ */
/* 公共接口                                                             */
/* ------------------------------------------------------------------ */

esp_err_t attitude_ctrl_start(attitude_cb_t cb)
{
    s_cb    = cb;
    s_timer = NULL;

    BaseType_t ok = xTaskCreatePinnedToCore(s_init_task, "att_init",
                                            4 * 1024, NULL, 5, NULL, 1);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "xTaskCreatePinnedToCore failed");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void attitude_ctrl_stop(void)
{
    if (s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    qmi8658_close();
    s_cb = NULL;
    ESP_LOGI(TAG, "stopped");
}

fluid_grav_t attitude_ctrl_get_grav(void)
{
    fluid_grav_t g = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    t_sQMI8658 qmi;
    qmi8658_fetch_angleFromAcc(&qmi);

    /* ── 第一层：异常帧丢弃 ──────────────────────────────────────────
     * QMI8658 偶发 AX=0, AY=-90, AZ=+90 的初始化/故障帧；
     * 另外检测单帧角度突变超过 GRAV_SPIKE_DEG 度的毛刺。
     * 任一条件成立则沿用上一帧读数，并打 WARN 日志方便排查。 */
    bool spike = false;
    if (s_grav_inited) {
        float dax = fabsf(qmi.AngleX - s_last_angle_x);
        float day = fabsf(qmi.AngleY - s_last_angle_y);
        float daz = fabsf(qmi.AngleZ - s_last_angle_z);
        if (dax > GRAV_SPIKE_DEG || day > GRAV_SPIKE_DEG || daz > GRAV_SPIKE_DEG) {
            s_spike_cnt++;
            if (s_spike_cnt >= SPIKE_ACCEPT_CNT) {
                /* 连续多帧超限 → 真实位移，强制接受并重置基准 */
                ESP_LOGW(TAG, "spike x%d accepted as real move: AX=%.1f AY=%.1f AZ=%.1f",
                         s_spike_cnt,
                         (double)qmi.AngleX, (double)qmi.AngleY, (double)qmi.AngleZ);
                s_spike_cnt = 0;
                /* spike=false → 下方代码会更新 s_last_angle */
            } else {
                spike = true;
                ESP_LOGW(TAG, "spike[%d/%d]: dAX=%.1f dAY=%.1f dAZ=%.1f — dropped",
                         s_spike_cnt, SPIKE_ACCEPT_CNT,
                         (double)dax, (double)day, (double)daz);
            }
        } else {
            s_spike_cnt = 0;  /* 正常帧，重置计数 */
        }
    }

    if (!spike) {
        s_last_angle_x = qmi.AngleX;
        s_last_angle_y = qmi.AngleY;
        s_last_angle_z = qmi.AngleZ;
    }
    /* 始终用经过异常过滤后的最后合法读数计算原始 gx/gy */
    float raw_gx = sinf(s_last_angle_x * ((float)M_PI / 180.0f));
    float raw_gy = sinf(s_last_angle_y * ((float)M_PI / 180.0f));

    /* ── 第二层：EMA 低通平滑 ────────────────────────────────────────
     * 过滤正常抖动，让重力向量平滑过渡，避免快速翻转产生速度脉冲。 */
    if (!s_grav_inited) {
        s_ema_gx    = raw_gx;
        s_ema_gy    = raw_gy;
        s_grav_inited = true;
    } else {
        s_ema_gx = s_ema_gx + GRAV_EMA_ALPHA * (raw_gx - s_ema_gx);
        s_ema_gy = s_ema_gy + GRAV_EMA_ALPHA * (raw_gy - s_ema_gy);
    }

    g.angle_x = s_last_angle_x;
    g.angle_y = s_last_angle_y;
    g.angle_z = s_last_angle_z;
    g.gx      = s_ema_gx;
    g.gy      = s_ema_gy;
    return g;
}
