/**
 * @file attitude_ctrl.h
 * @brief 姿态传感器控制层（QMI8658），不依赖 LVGL。
 *
 * ## 模块职责
 * 封装 QMI8658 六轴传感器的倾角读取，对上层提供两类接口：
 *   1. **事件驱动定时更新**：`attitude_ctrl_start()` 启动后每 200 ms 触发一次
 *      `ATTITUDE_EVT_DATA` 回调，数据在 LVGL 任务上下文中安全可用。
 *   2. **主动采样**：`attitude_ctrl_get_grav()` 在任意任务中实时读取重力分量，
 *      内部经过异常帧过滤 + EMA 低通平滑处理，适合作为物理仿真的输入。
 *
 * ## 线程模型
 * ```
 *  Core-1 init_task ──初始化完成──► lv_timer_create(200ms)
 *                                        │
 *                                  LVGL 任务  ─► s_timer_cb ─► 回调上层
 *  任意任务 ──────────────────────────────────► attitude_ctrl_get_grav()
 * ```
 *
 * @note `attitude_ctrl_stop()` 必须在持有 LVGL 锁时（或 LVGL 任务内）调用，
 *       因为它会删除 LVGL 定时器。
 */
#pragma once

#include "esp_err.h"
#include <stdint.h>

/** 姿态传感器事件类型 */
typedef enum {
    ATTITUDE_EVT_INIT_OK,    /**< 传感器初始化成功 */
    ATTITUDE_EVT_INIT_FAIL,  /**< 传感器初始化失败 */
    ATTITUDE_EVT_DATA,       /**< 周期性数据更新（200 ms），param: attitude_data_t* */
} attitude_evt_t;

/** 姿态数据包 */
typedef struct {
    int32_t x;             /**< X 轴角度（度，取整） */
    int32_t y;             /**< Y 轴角度（度，取整） */
    int32_t z;             /**< Z 轴角度（度，取整） */
    uint8_t motion_status; /**< qmi8658_fetch_motion() 原始值 */
} attitude_data_t;

/** 事件回调函数类型 */
typedef void (*attitude_cb_t)(attitude_evt_t evt, void *param);

/**
 * @brief 启动姿态传感器：创建 RTOS 任务执行初始化，成功后启动 LVGL 定时器。
 * @param cb  事件回调（将在 LVGL 任务上下文中调用）
 * @return ESP_OK / ESP_ERR_NO_MEM
 */
esp_err_t attitude_ctrl_start(attitude_cb_t cb);

/**
 * @brief 停止姿态传感器：删除 LVGL 定时器并关闭 QMI8658。
 *        必须在 LVGL 任务上下文（或持有 LVGL 锁时）调用。
 */
void attitude_ctrl_stop(void);

/**
 * @brief 直接读取传感器并返回归一化重力分量（线程安全，可在任意任务中调用）。
 *        仅在 attitude_ctrl_start 成功（收到 ATTITUDE_EVT_INIT_OK）后才可用。
 *
 * 返回值 gx/gy 为 g 单位（约 -1.0 ~ +1.0，对应 ±90° 倾斜）。
 */
typedef struct {
    float gx;       /**< flip_step 重力 X 输入：sin(AngleX)，范围 -1~+1 */
    float gy;       /**< flip_step 重力 Y 输入：sin(AngleY)，范围 -1~+1 */
    float angle_x;  /**< QMI8658 倾角 X（度），用于调试显示 */
    float angle_y;  /**< QMI8658 倾角 Y（度） */
    float angle_z;  /**< QMI8658 倾角 Z（度） */
} fluid_grav_t;

fluid_grav_t attitude_ctrl_get_grav(void);
