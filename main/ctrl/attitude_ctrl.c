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
#include <math.h>
#include <stdlib.h>

static const char *TAG = "attitude_ctrl";

static attitude_cb_t    s_cb        = NULL;
static lv_timer_t      *s_timer     = NULL;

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
                                            2 * 1024, NULL, 5, NULL, 1);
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
