/**
 * @file wifi_ctrl.c
 * @brief WiFi 控制层实现：扫描、连接、SNTP 同步，不依赖 LVGL。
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

#define S_WIFI_CONNECTED_BIT BIT0
#define S_WIFI_FAIL_BIT      BIT1
#define S_WIFI_START_BIT     BIT2
#define S_MAX_RETRIES        5

typedef struct {
    char    ssid[33];
    char    password[64];
    uint8_t back_flag;   /**< 1 = 取消连接请求 */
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
/* SNTP 任务                                                           */
/* ------------------------------------------------------------------ */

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

/* ------------------------------------------------------------------ */
/* WiFi 连接监听任务                                                   */
/* ------------------------------------------------------------------ */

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
/* 扫描任务                                                            */
/* ------------------------------------------------------------------ */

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

void wifi_ctrl_scan_start(wifi_ctrl_cb_t cb)
{
    s_scan_cb   = cb;
    s_connected = false;
    xTaskCreatePinnedToCore(s_scan_task, "wifi_scan", 8 * 1024, NULL, 5, NULL, 0);
}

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

void wifi_ctrl_deinit(void)
{
    /* 发送退出信号给 connect_task */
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
