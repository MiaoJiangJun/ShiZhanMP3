/**
 * @file attitude_ctrl.c
 * @brief 姿态传感器控制层实现，仅包含硬件驱动和数据逻辑，不依赖 LVGL。
 *
 * ## 实现概览
 * 本文件通过两条独立路径向上层提供姿态数据：
 *
 * ### 路径一：定时事件（每 200 ms，LVGL 任务上下文）
 * ```
 *  attitude_ctrl_start()
 *    └─► Core-1: s_init_task
 *          ├─ qmi8658_init()  成功 ──► lv_timer_create(200ms, s_timer_cb)
 *          │                          s_post_event(INIT_OK)
 *          └─ 失败 ──────────────────► s_post_event(INIT_FAIL)
 *
 *  s_timer_cb(每200ms，LVGL任务)
 *    └─► qmi8658_fetch_angleFromAcc(&qmi)
 *         └─► 直接回调 s_cb(ATTITUDE_EVT_DATA, &data)
 * ```
 *
 * ### 路径二：主动采样（任意任务，实时）
 * ```
 *  attitude_ctrl_get_grav()
 *    ├─► qmi8658_fetch_angleFromAcc()    // 原始角度
 *    ├─► [异常帧丢弃 Spike Detection]    // 过滤瞬间故障
 *    ├─► [EMA 低通平滑]                  // 平滑抖动
 *    └─► 返回 fluid_grav_t{gx, gy, ...} // sin(angle)重力分量
 * ```
 *
 * ## 跨任务通信机制
 * `s_post_event()` 使用 `lv_async_call()` 将回调投递到 LVGL 任务队列，
 * 确保回调始终在 LVGL 任务上下文中执行，无需额外加锁。
 * 负载结构体 `s_async_ctx_t` 由堆分配，`s_async_dispatch` 执行后释放。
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
/* EMA 系数：越大跟得越快，越小越平滑；0.35 ≈ 2~3 帧时间常数 */
static const float    GRAV_EMA_ALPHA   = 0.35f;
/* 认为是故障帧的单帧最大角度突变量（度）；
 * 超过此阈值时触发 spike 检测流程 */
static const float    GRAV_SPIKE_DEG   = 45.0f;
/* 连续超过 GRAV_SPIKE_DEG 的帧数达到此值时，强制接受为真实位置变化 */
static const int      SPIKE_ACCEPT_CNT = 3;

/* ------------------------------------------------------------------ */
/* 内部辅助：在 LVGL 上下文中安全触发回调                             */
/* ------------------------------------------------------------------ */

/** lv_async_call 负载：将事件类型+可选数据打包为一次跨任务派发 */
typedef struct {
    attitude_evt_t     evt;
    attitude_data_t    data; /**< 仅 ATTITUDE_EVT_DATA 时有效，其他事件忽略此字段 */
} s_async_ctx_t;

/**
 * @brief lv_async_call 的实际执行体，运行在 LVGL 任务上下文中。
 *
 * lv_async_call 将本函数投入 LVGL 的异步队列，在 LVGL 下次调度时执行。
 * 此时可以安全调用任何 LVGL API，也可以直接调用上层回调。
 *
 * @param arg 堆分配的 s_async_ctx_t*，本函数执行后负责释放。
 */
static void s_async_dispatch(void *arg)
{
    s_async_ctx_t *ctx = (s_async_ctx_t *)arg;
    if (s_cb) {
        s_cb(ctx->evt, (ctx->evt == ATTITUDE_EVT_DATA) ? &ctx->data : NULL);
    }
    free(ctx);
}

/**
 * @brief 从任意 RTOS 任务安全地将事件投递到 LVGL 任务队列。
 *
 * 使用 `lv_async_call()` 将 `s_async_dispatch` 加入 LVGL 异步队列：
 * - 不阻塞当前任务
 * - 回调保证在 LVGL 任务中执行，无需调用方持有 LVGL 互斥锁
 *
 * @param evt   事件类型
 * @param data  数据指针（ATTITUDE_EVT_DATA 时非空，其他事件传 NULL）
 */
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

/**
 * @brief LVGL 定时器回调，每 200 ms 由 LVGL 调度器调用一次。
 *
 * 因为已在 LVGL 任务上下文中，可以直接同步调用 s_cb，
 * 无需再通过 lv_async_call 中转（避免额外堆分配和调度延迟）。
 *
 * @param timer LVGL 定时器句柄（本函数不使用）
 */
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

/**
 * @brief QMI8658 初始化任务，固定运行在 Core-1 以避免与 LVGL (Core-0) 竞争 I2C 总线。
 *
 * 初始化流程：
 *   1. `qmi8658_init()` — 配置传感器寄存器（线性加速模式）
 *   2. 成功 → `lv_timer_create(200ms)` 启动周期读取定时器
 *   3. 发送 INIT_OK/INIT_FAIL 事件通知上层
 *   4. `vTaskDelete(NULL)` 自删除（初始化是一次性操作）
 *
 * @param arg 未使用
 */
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

/**
 * @brief 启动姿态传感器控制器。
 *
 * 创建 Core-1 初始化任务，任务成功完成后自动启动 200ms LVGL 定时器。
 * 结果通过 cb (INIT_OK/INIT_FAIL) 异步通知，不会阻塞调用方。
 *
 * @param cb 事件回调（在 LVGL 任务上下文中调用，可安全操作 UI）
 * @return ESP_OK：任务创建成功；ESP_ERR_NO_MEM：任务创建失败
 */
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

/**
 * @brief 停止姿态传感器控制器，释放定时器和传感器资源。
 *
 * @warning 必须在 LVGL 任务上下文中（或持有 LVGL 互斥锁时）调用，
 *          因为 `lv_timer_del()` 不是线程安全的。
 */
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

/* ================================================================
 * attitude_ctrl_get_grav() 核心算法说明
 * ================================================================
 *
 * 本函数从 QMI8658 读取原始倾角，经过两层处理后返回归一化重力分量。
 *
 * ── 第一层：Spike Detection（异常帧丢弃）────────────────────────
 *
 * 问题背景：
 *   QMI8658 在上电/复位后偶发输出错误帧（如 AX=0, AY=-90, AZ=+90），
 *   机械振动也会产生单帧毛刺。若直接使用这些数据，物理仿真会瞬间跳变。
 *
 * 判据：
 *   单帧角度增量 |ΔAngleX|、|ΔAngleY|、|ΔAngleZ| 任一超过 GRAV_SPIKE_DEG=45°
 *   → 疑似异常帧，触发 spike 计数。
 *
 * 决策逻辑（s_spike_cnt 计数器）：
 *
 *   spike_cnt < SPIKE_ACCEPT_CNT(3)  →  判定为传感器故障帧
 *     ├─ 丢弃该帧，沿用 s_last_angle（上一帧合法读数）
 *     └─ 打印 WARN 日志（帧序/阈值/增量）
 *
 *   spike_cnt >= SPIKE_ACCEPT_CNT(3) →  判定为真实位移（设备快速翻转）
 *     ├─ 打印 WARN 日志（接受）
 *     ├─ 重置 spike_cnt = 0
 *     └─ 接受该帧，更新 s_last_angle 基准
 *
 *   正常帧（增量 < 45°）：
 *     └─ 重置 spike_cnt = 0，更新 s_last_angle
 *
 *   时序示意（▲=超限，○=正常）：
 *   帧：  ○  ○  ▲  ▲  ○  ○  ▲  ▲  ▲  ○
 *   cnt:  0  0  1  2  0  0  1  2  3  0
 *   动作: √  √  ✗  ✗  √  √  ✗  ✗  强制√  √
 *
 * ── 第二层：EMA 低通滤波（指数移动平均）────────────────────────
 *
 * 公式：
 *   ema_new = ema_old + α × (raw - ema_old)
 *   等价：ema_new = (1-α)×ema_old + α×raw
 *
 * 参数：GRAV_EMA_ALPHA = 0.35
 *   - α 越大：响应越快，抖动越大（α=1 等同于不滤波）
 *   - α 越小：滤波越强，但跟踪延迟越明显
 *   - 0.35 对应有效时间常数 τ ≈ (1/α)-1 ≈ 2 帧（约 400~600ms@3~5Hz调用率）
 *
 * 首帧特殊处理（s_grav_inited == false）：
 *   - 直接赋值 ema = raw，避免从 0 缓慢收敛到真实值的启动暂态
 *
 * ── 角度 → 重力分量转换 ─────────────────────────────────────────
 *
 *   raw_gx = sin(angle_x × π/180)
 *   raw_gy = sin(angle_y × π/180)
 *
 *   物理含义：设备水平放置时倾角=0，重力分量=0；
 *            倾斜 90° 时重力分量 = ±1.0g，与 flip_step 期望输入一致。
 *
 * ── 调用约束 ────────────────────────────────────────────────────
 *   - 可在任意任务中调用（不持有任何 LVGL 锁）
 *   - s_last_angle / s_ema 仅在此函数中修改，非多任务并发更新，无竞态风险
 *   - 应在 ATTITUDE_EVT_INIT_OK 后调用，否则 QMI8658 未初始化将读到全零
 * ================================================================ */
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
