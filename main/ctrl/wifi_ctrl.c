/**
 * @file wifi_ctrl.c
 * @brief WiFi 控制层实现：扫描、连接、SNTP 同步，不依赖 LVGL。
 *
 * ## ESP-IDF WiFi 事件位（s_evt_grp）说明
 * ```
 *  S_WIFI_CONNECTED_BIT (BIT0) — IP 已获取，连接成功
 *  S_WIFI_FAIL_BIT      (BIT1) — 重试耗尽，连接彻底失败
 *  S_WIFI_START_BIT     (BIT2) — Station 已启动（当前仅内部使用）
 * ```
 *
 * ## 多任务协作关系
 * - `s_scan_task`    (Core-0, Prio-5): 一次性，扫描完成后创建 connect_task 并退出
 * - `s_connect_task` (Core-1, Prio-5): 长驻，等待队列中的连接请求，完成后退出
 * - `s_sntp_task`    (Core-0, Prio-5): 一次性，SNTP 同步完成后退出
 *
 * ## 连接请求队列（s_conn_queue）
 * `wifi_ctrl_connect()` 直接入队后立即返回，不阻塞调用方（通常是 LVGL 任务）。
 * `s_connect_task` 阻塞在 xQueueReceive 等待，收到请求后执行实际连接。
 * `back_flag=1` 是伪请求，用于 deinit 时优雅地终止 connect_task。
 */
#include "wifi_ctrl.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include <string.h>
#include <time.h>

static const char *TAG = "wifi_ctrl";

/* ------------------------------------------------------------------ */
/* 内部常量与类型                                                      */
/* ------------------------------------------------------------------ */

#define S_WIFI_CONNECTED_BIT BIT0  /**< EventGroup 位：IP 已获取 */
#define S_WIFI_FAIL_BIT      BIT1  /**< EventGroup 位：连接彻底失败（重试耗尽） */
#define S_WIFI_START_BIT     BIT2  /**< EventGroup 位：STA 已启动（内部用） */
#define S_MAX_RETRIES        5     /**< 断开后最大自动重连次数 */

/**
 * @brief 连接请求包（通过 s_conn_queue 传递）。
 *        back_flag=1 时为退出信号，connect_task 收到后自删除。
 */
typedef struct {
    char    ssid[33];
    char    password[64];
    uint8_t back_flag;   /**< 1 = 取消连接请求（deinit 时使用） */
} s_wifi_account_t;

/* ------------------------------------------------------------------ */
/* 内部状态                                                            */
/* ------------------------------------------------------------------ */

static EventGroupHandle_t  s_evt_grp       = NULL;
static QueueHandle_t       s_conn_queue    = NULL;
static esp_netif_t        *s_sta_netif     = NULL;
static esp_event_handler_instance_t s_hdl_any;
static esp_event_handler_instance_t s_hdl_ip;

static wifi_ctrl_cb_t  s_scan_cb    = NULL;
static wifi_ctrl_cb_t  s_conn_cb    = NULL;
static wifi_sntp_cb_t  s_sntp_cb    = NULL;
static bool            s_connected  = false;

/* ------------------------------------------------------------------ */
/* ESP-IDF WiFi 事件处理                                               */
/* ------------------------------------------------------------------ */

/**
 * @brief ESP-IDF WiFi/IP 事件处理回调，运行于 esp_event_loop 任务。
 *
 * 事件处理逻辑：
 *   - WIFI_EVENT_STA_START：SET S_WIFI_START_BIT（当前仅内部记录）
 *   - WIFI_EVENT_STA_DISCONNECTED：
 *       s_retry < S_MAX_RETRIES → esp_wifi_connect 重试
 *       s_retry >= S_MAX_RETRIES → SET FAIL_BIT + 重置计数
 *   - IP_EVENT_STA_GOT_IP：
 *       s_connected = true + SET CONNECTED_BIT
 *
 * @note s_retry 是函数内 static 变量，仅被此函数修改，无竞态风险。
 */
static void s_event_handler(void *arg, esp_event_base_t base,
                             int32_t id, void *data)
{
    static int32_t s_retry = 0;

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        xEventGroupSetBits(s_evt_grp, S_WIFI_START_BIT);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_retry < S_MAX_RETRIES) {
            esp_wifi_connect();
            s_retry++;
            ESP_LOGI(TAG, "retrying (%d/%d)", (int)s_retry, S_MAX_RETRIES);
        } else {
            xEventGroupSetBits(s_evt_grp, S_WIFI_FAIL_BIT);
            s_retry = 0;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *evt = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "got IP: " IPSTR, IP2STR(&evt->ip_info.ip));
        s_retry = 0;
        s_connected = true;
        xEventGroupSetBits(s_evt_grp, S_WIFI_CONNECTED_BIT);
    }
}

/* ------------------------------------------------------------------ */
/* SNTP 同步任务（Core-0，一次性，同步完成后自删除）                   */
/* ------------------------------------------------------------------ */

/**
 * @brief 异步 SNTP 时间同步任务。
 *
 * 工作流程：
 *   1. 初始化 SNTP 客户端，NTP 服务器：cn.pool.ntp.org
 *   2. 每 2 秒轮询一次同步状态，最多重试 20 次（约 40 秒超时）
 *   3. 同步成功（或超时）后：
 *      - 设置时区：CST-8（北京时间）
 *      - 调用 tzset() 使 TZ 环境变量生效
 *      - 获取本地时间，调用 s_sntp_cb 通知上层刷新界面时钟
 *   4. 自删除任务
 *
 * @param arg 未使用
 */
static void s_sntp_task(void *arg)
{
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("cn.pool.ntp.org");
    esp_netif_sntp_init(&cfg);

    int32_t retry = 0;
    while (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(2000)) == ESP_ERR_TIMEOUT) {
        ESP_LOGI(TAG, "waiting for SNTP... (%d)", (int)++retry);
        if (retry > 20) break;
    }
    esp_netif_sntp_deinit();

    setenv("TZ", "CST-8", 1);
    tzset();
    time_t now = time(NULL);
    struct tm timeinfo;
    localtime_r(&now, &timeinfo);
    ESP_LOGI(TAG, "SNTP: %04d-%02d-%02d %02d:%02d:%02d",
             timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday,
             timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);

    if (s_sntp_cb) {
        s_sntp_cb(&timeinfo);
    }
    vTaskDelete(NULL);
}

/* ================================================================
 * WiFi 多任务连接架构说明（s_connect_task）
 * ================================================================
 *
 * ## 设计目标
 *   - wifi_ctrl_connect() 在 LVGL 任务中调用，必须快速返回，不能阻塞
 *   - 实际的 esp_wifi_connect + xEventGroupWaitBits 可能阻塞数秒
 *   - 通过 FreeRTOS Queue 解耦：调用方入队即返回，由专用任务阻塞等待
 *
 * ## 工作流
 *   wifi_ctrl_connect()  ──入队──►  s_conn_queue
 *                                        │
 *   s_connect_task（Core-1）◄─出队──────┘
 *     │
 *     ├─ esp_wifi_set_config(STA, ssid/pwd)
 *     ├─ esp_wifi_connect()
 *     └─ xEventGroupWaitBits(CONNECTED | FAIL, portMAX_DELAY)
 *          │
 *          ├─ CONNECTED → conn_cb(CONNECTED) + xTaskCreate(s_sntp_task)
 *          │              break（connect_task 退出）
 *          └─ FAIL      → conn_cb(FAIL)
 *                         xEventGroupClearBits(FAIL_BIT)（清位以免影响下次）
 *                         continue（继续等待下次连接请求）
 *
 * ## back_flag 退出机制
 *   wifi_ctrl_deinit() 向队列发送 back_flag=1 的伪请求。
 *   s_connect_task 收到后直接 break，执行 vTaskDelete(NULL) 退出。
 *   这比调用 vTaskDelete(handle) 更安全，避免任务在等待中被强制删除。
 *
 * ## EventGroup 位的清除时机
 *   CONNECTED_BIT：永不清除（连接状态持续到 deinit）
 *   FAIL_BIT：在连接失败后由 connect_task 立即清除，以便下次尝试
 * ================================================================ */

/**
 * @brief WiFi 连接监听任务，长驻 Core-1，等待并处理连接请求队列。
 * @param arg 未使用
 */
static void s_connect_task(void *arg)
{
    s_wifi_account_t acct;

    while (true) {
        if (xQueueReceive(s_conn_queue, &acct, portMAX_DELAY) != pdTRUE) continue;

        if (acct.back_flag) {
            ESP_LOGI(TAG, "connect task: got exit signal");
            break;
        }

        wifi_config_t wifi_cfg = {
            .sta = {
                .threshold.authmode = WIFI_AUTH_WPA2_PSK,
                .sae_pwe_h2e        = WPA3_SAE_PWE_BOTH,
                .sae_h2e_identifier = "",
            },
        };
        strncpy((char *)wifi_cfg.sta.ssid,     acct.ssid,     sizeof(wifi_cfg.sta.ssid)     - 1);
        strncpy((char *)wifi_cfg.sta.password,  acct.password, sizeof(wifi_cfg.sta.password) - 1);
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
        esp_wifi_connect();

        EventBits_t bits = xEventGroupWaitBits(s_evt_grp,
                                               S_WIFI_CONNECTED_BIT | S_WIFI_FAIL_BIT,
                                               pdFALSE, pdFALSE, portMAX_DELAY);

        if (s_conn_cb) {
            if (bits & S_WIFI_CONNECTED_BIT) {
                s_conn_cb(WIFI_CTRL_EVT_CONNECTED, NULL);
            } else {
                s_conn_cb(WIFI_CTRL_EVT_CONN_FAIL, NULL);
                xEventGroupClearBits(s_evt_grp, S_WIFI_FAIL_BIT);
                /* 继续等待下次连接尝试 */
                continue;
            }
        }

        /* 连接成功，启动 SNTP */
        xTaskCreatePinnedToCore(s_sntp_task, "sntp", 4 * 1024, NULL, 5, NULL, 0);
        break;
    }

    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ */
/* 扫描任务（Core-0，一次性，扫描结束后创建 connect_task 并退出）      */
/* ------------------------------------------------------------------ */

/**
 * @brief WiFi 扫描任务：初始化 WiFi Stack → 扫描 → 创建连接任务 → 通知 View。
 *
 * 此任务完成以下全部工作后自删除：
 *   1. esp_netif_init / esp_event_loop_create_default（全局，只初始化一次）
 *   2. esp_wifi_init / esp_wifi_set_mode(STA) / esp_wifi_start
 *   3. esp_wifi_scan_start(NULL, true) — blocking 模式，等待扫描完成
 *   4. esp_wifi_scan_get_ap_records 收集 AP 信息到堆分配的 result
 *   5. xQueueCreate(s_conn_queue) + xTaskCreatePinnedToCore(connect_task)
 *   6. scan_cb(SCAN_DONE, result) 通知 View 层显示 AP 列表
 *   7. free(result) + vTaskDelete(NULL)
 *
 * @param arg 未使用
 */
static void s_scan_task(void *arg)
{
    /* 初始化 WiFi */
    s_evt_grp = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, s_event_handler, NULL, &s_hdl_any));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, s_event_handler, NULL, &s_hdl_ip));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_scan_start(NULL, true);

    /* 收集扫描结果 */
    wifi_ctrl_scan_result_t *result = malloc(sizeof(wifi_ctrl_scan_result_t));
    if (result) {
        memset(result, 0, sizeof(*result));
        wifi_ap_record_t raw[WIFI_CTRL_SCAN_MAX];
        uint16_t cnt = WIFI_CTRL_SCAN_MAX;
        esp_wifi_scan_get_ap_records(&cnt, raw);
        result->count = (int32_t)(cnt < WIFI_CTRL_SCAN_MAX ? cnt : WIFI_CTRL_SCAN_MAX);
        for (int32_t i = 0; i < result->count; i++) {
            strncpy(result->aps[i].ssid, (const char *)raw[i].ssid, 32);
            result->aps[i].rssi = raw[i].rssi;
        }
    }

    /* 启动连接监听任务 */
    s_conn_queue = xQueueCreate(2, sizeof(s_wifi_account_t));
    xTaskCreatePinnedToCore(s_connect_task, "wifi_conn", 6 * 1024, NULL, 5, NULL, 1);

    /* 通知 view 层 */
    if (s_scan_cb && result) {
        s_scan_cb(WIFI_CTRL_EVT_SCAN_DONE, result);
    }
    free(result);

    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ */
/* 公共接口                                                            */
/* ------------------------------------------------------------------ */

/**
 * @brief 启动 WiFi 扫描（创建扫描任务，立即返回，不阻塞调用方）。
 * @param cb 扫描完成回调，在 s_scan_task 上下文执行（非 LVGL 任务）
 */
void wifi_ctrl_scan_start(wifi_ctrl_cb_t cb)
{
    s_scan_cb   = cb;
    s_connected = false;
    xTaskCreatePinnedToCore(s_scan_task, "wifi_scan", 8 * 1024, NULL, 5, NULL, 0);
}

/**
 * @brief 将连接请求入队（立即返回，不阻塞 LVGL 任务）。
 *        s_connect_task 从队列取出后执行实际连接流程。
 * @param ssid      目标 AP 的 SSID（最长 32 字节）
 * @param password  AP 密码（WPA2-PSK，最长 63 字节）
 * @param cb        连接结果回调，在 s_connect_task 上下文执行
 */
void wifi_ctrl_connect(const char *ssid, const char *password, wifi_ctrl_cb_t cb)
{
    s_conn_cb = cb;
    s_wifi_account_t acct = {0};
    strncpy(acct.ssid,     ssid,     sizeof(acct.ssid)     - 1);
    strncpy(acct.password, password, sizeof(acct.password) - 1);
    acct.back_flag = 0;
    if (s_conn_queue) {
        xQueueSend(s_conn_queue, &acct, portMAX_DELAY);
    }
}

/**
 * @brief 停止 WiFi，释放所有资源（netif / event_loop / EventGroup）。
 *
 * 通过发送 back_flag=1 伪请求优雅地终止 connect_task，
 * 然后依次反注册事件处理器、停止/反初始化 WiFi、销毁 netif 和 event_loop。
 *
 * @note 若扫描或连接任务仍在运行，短暂等待（50ms）后强制清理资源。
 *       此函数可重入，重复调用会因 esp_wifi_stop 返回 ESP_ERR_WIFI_NOT_INIT 而打印警告，但不崩溃。
 */
void wifi_ctrl_deinit(void)
{
    /* 发送退出信号给 connect_task（back_flag=1 触发任务退出循环） */
    if (s_conn_queue) {
        s_wifi_account_t acct = {.back_flag = 1};
        xQueueSend(s_conn_queue, &acct, pdMS_TO_TICKS(200));
        vTaskDelay(pdMS_TO_TICKS(50));
        vQueueDelete(s_conn_queue);
        s_conn_queue = NULL;
    }

    esp_err_t err;
    err = esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &s_hdl_any);
    if (err != ESP_OK) ESP_LOGW(TAG, "unregister WIFI_EVENT: %s", esp_err_to_name(err));
    err = esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &s_hdl_ip);
    if (err != ESP_OK) ESP_LOGW(TAG, "unregister IP_EVENT: %s", esp_err_to_name(err));

    err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT) {
        ESP_LOGW(TAG, "wifi stop: %s", esp_err_to_name(err));
    }
    err = esp_wifi_deinit();
    if (err != ESP_OK) ESP_LOGW(TAG, "wifi deinit: %s", esp_err_to_name(err));

    if (s_sta_netif) {
        esp_wifi_clear_default_wifi_driver_and_handlers(s_sta_netif);
        esp_netif_destroy(s_sta_netif);
        s_sta_netif = NULL;
    }

    err = esp_event_loop_delete_default();
    if (err != ESP_OK) ESP_LOGW(TAG, "event loop delete: %s", esp_err_to_name(err));

    if (s_evt_grp) {
        vEventGroupDelete(s_evt_grp);
        s_evt_grp = NULL;
    }

    s_connected = false;
    ESP_LOGI(TAG, "deinit OK");
}

void wifi_ctrl_set_sntp_cb(wifi_sntp_cb_t cb) { s_sntp_cb = cb; }

bool wifi_ctrl_is_connected(void) { return s_connected; }
