/**
 * @file wifi_ctrl.h
 * @brief WiFi 连接控制层：扫描 / 连接 / SNTP，不依赖 LVGL。
 *
 * ## 模块架构
 * ```
 *  wifi_ctrl_scan_start(scan_cb)
 *    └─► Core-0: s_scan_task
 *          ├─ 初始化 WiFi stack（netif / event_loop / wifi_init）
 *          ├─ esp_wifi_scan_start(blocking)
 *          ├─ 收集扫描结果 → heap 分配 wifi_ctrl_scan_result_t
 *          ├─ xQueueCreate(s_conn_queue)
 *          ├─ Core-1: s_connect_task（长驻）
 *          └─ scan_cb(SCAN_DONE, result)  ← 通知 View 显示 AP 列表
 *
 *  wifi_ctrl_connect(ssid, pwd, conn_cb)
 *    └─► xQueueSend(s_conn_queue, &acct)  ← 非阻塞，立即返回
 *
 *  s_connect_task（长驻于 Core-1，优先级 5）：
 *    ├─ xQueueReceive(s_conn_queue, ..., portMAX_DELAY)
 *    ├─ esp_wifi_set_config + esp_wifi_connect()
 *    ├─ xEventGroupWaitBits(CONNECTED | FAIL, portMAX_DELAY)
 *    ├─ 成功 → conn_cb(CONNECTED) + Core-0: s_sntp_task
 *    └─ 失败 → conn_cb(FAIL) + xEventGroupClearBits(FAIL) + continue
 *
 *  s_event_handler：
 *    STA_DISCONNECTED → 重试（最多 S_MAX_RETRIES=5 次）
 *                     → 超限 SET FAIL_BIT
 *    GOT_IP           → SET CONNECTED_BIT, s_connected=true
 *
 *  wifi_ctrl_deinit()：
 *    → acct.back_flag=1 入队 → 终止 connect_task
 *    → 反注册事件处理器 → stop/deinit WiFi
 *    → destroy netif + event_loop
 * ```
 *
 * ## 回调执行上下文说明
 * `wifi_ctrl_cb_t` 回调在各 RTOS 任务（而非 LVGL 任务）中执行，
 * 若需操作 LVGL 控件，调用方须自行调用 `lvgl_port_lock(0)`。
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
