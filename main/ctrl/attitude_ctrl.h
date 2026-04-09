/**
 * @file attitude_ctrl.h
 * @brief 姿态传感器控制层（QMI8658），不依赖 LVGL。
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
