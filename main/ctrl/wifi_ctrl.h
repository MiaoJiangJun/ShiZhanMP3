/**
 * @file wifi_ctrl.h
 * @brief WiFi 连接控制层：扫描 / 连接 / SNTP，不依赖 LVGL。
 */
#pragma once

#include "esp_err.h"
#include "esp_wifi.h"
#include <time.h>
#include <stdint.h>

/** WiFi 扫描列表最大条目数 */
#define WIFI_CTRL_SCAN_MAX 20

/** WiFi 控制层事件类型 */
typedef enum {
    WIFI_CTRL_EVT_SCAN_DONE,    /**< 扫描完成，param: wifi_ctrl_scan_result_t* */
    WIFI_CTRL_EVT_CONNECTED,    /**< 连接成功 */
    WIFI_CTRL_EVT_CONN_FAIL,    /**< 连接失败 */
} wifi_ctrl_evt_t;

/** 单个 AP 信息 */
typedef struct {
    char    ssid[33];
    int8_t  rssi;
} wifi_ctrl_ap_t;

/** 扫描结果（WIFI_CTRL_EVT_SCAN_DONE 回调的 param） */
typedef struct {
    wifi_ctrl_ap_t aps[WIFI_CTRL_SCAN_MAX];
    int32_t        count;
} wifi_ctrl_scan_result_t;

/** 事件回调（在调用它的 FreeRTOS 任务上下文中执行，需自行调用 lvgl_port_lock） */
typedef void (*wifi_ctrl_cb_t)(wifi_ctrl_evt_t evt, void *param);

/** SNTP 就绪回调，param 为 struct tm*（在任务上下文，需自行加锁） */
typedef void (*wifi_sntp_cb_t)(struct tm *timeinfo);

/**
 * @brief 开始 WiFi 扫描。完成后通过 cb 通知调用层。
 *        内部创建 RTOS 任务，同时启动 wifi_connect 监听任务。
 * @param cb  WIFI_CTRL_EVT_SCAN_DONE 回调
 */
void wifi_ctrl_scan_start(wifi_ctrl_cb_t cb);

/**
 * @brief 发起 WiFi 连接请求。
 *        连接成功/失败后均通过 cb 回调通知。
 * @param ssid      AP SSID（最长 32 字节）
 * @param password  AP 密码
 * @param cb        WIFI_CTRL_EVT_CONNECTED / WIFI_CTRL_EVT_CONN_FAIL 回调
 */
void wifi_ctrl_connect(const char *ssid, const char *password, wifi_ctrl_cb_t cb);

/**
 * @brief 取消连接并清理 WiFi 资源（包括 netif / event loop）。
 *        可在任意状态下调用。
 */
void wifi_ctrl_deinit(void);

/**
 * @brief 注册持久 SNTP 就绪回调。连接成功后自动启动 SNTP 同步，
 *        同步完成后调用此回调通知外部（如主界面刷新日历）。
 *        设为 NULL 可取消注册。
 */
void wifi_ctrl_set_sntp_cb(wifi_sntp_cb_t cb);

/** @brief 返回当前 WiFi 是否已连接 */
bool wifi_ctrl_is_connected(void);
