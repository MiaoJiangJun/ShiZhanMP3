/**
 * @file main.c
 * @brief 系统入口：硬件初始化、FreeRTOS 任务启动与事件组管理
 * @author Team
 * @date 2026-04-09
 */

#include <stdio.h>
#include "esp32_s3_szp.h"
#include "app_ui.h"
#include "nvs_flash.h"
#include <esp_system.h>

EventGroupHandle_t my_event_group;

static const char *TAG = "MAIN";

/**
 * @brief 打印当前 DRAM 与 PSRAM 的使用情况
 *
 * 用于系统运行时监控内存健康状态，每 5 秒在 app_main 循环中调用一次。
 */
static void display_memory_usage(void)
{
    size_t total_dram  = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
    size_t free_dram   = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t used_dram   = total_dram - free_dram;

    size_t total_psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    size_t free_psram  = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t used_psram  = total_psram - free_psram;

    size_t dram_largest  = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t psram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);

    float dram_pct  = (float)used_dram  / total_dram  * 100.0f;
    float psram_pct = (float)used_psram / total_psram * 100.0f;

    ESP_LOGI(TAG,
             "DRAM  total=%zu used=%zu free=%zu largest_block=%zu",
             total_dram, used_dram, free_dram, dram_largest);
    ESP_LOGI(TAG, "DRAM  used=%.2f%%", dram_pct);
    ESP_LOGI(TAG,
             "PSRAM total=%zu used=%zu free=%zu largest_block=%zu",
             total_psram, used_psram, free_psram, psram_largest);
    ESP_LOGI(TAG, "PSRAM used=%.2f%%", psram_pct);
}

/**
 * @brief 主界面任务：等待开机音乐播放完成后切换到主界面
 *
 * @param pvParameters FreeRTOS 任务参数（未使用）
 */
static void main_page_task(void *pvParameters)
{
    /* 阻塞等待开机音乐完成事件位（不清除该位，供其他任务复用） */
    xEventGroupWaitBits(my_event_group, START_MUSIC_COMPLETED,
                        pdFALSE, pdFALSE, portMAX_DELAY);
    view_main_show();
    vTaskDelete(NULL);
}

/**
 * @brief 程序主入口
 *
 * 按顺序完成 NVS、I2C、外设、LVGL 初始化，然后创建 FreeRTOS 任务并进入
 * 内存监控循环。所有任务线程安全，主循环仅做状态打印，不执行业务逻辑。
 */
void app_main(void)
{
    /* ---- NVS 初始化：若分区已满或版本不匹配则擦除重建 ---- */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    bsp_i2c_init();  /* I2C 总线初始化：SDA=GPIO1, SCL=GPIO2 */

    /* QMI8658 姿态传感器初始化（挂载到 I2C 总线，失败时仅打印警告，不中断启动） */
    if (qmi8658_device_init() != ESP_OK) {
        ESP_LOGW(TAG, "QMI8658 init failed, attitude app will be unavailable");
    }

    pca9557_init();   /* IO 扩展芯片 PCA9557 初始化 */
    bsp_lvgl_start(); /* LCD 初始化 + LVGL 端口挂载 */

#if FEATURE_MUSIC_EN
    bsp_spiffs_mount(); /* SPIFFS 挂载（开机音乐存储分区） */
    bsp_codec_init();   /* ES8311/ES7210 音频编解码器初始化 */
#endif

    view_boot_show(); /* 显示开机 Logo 动画 */

    my_event_group = xEventGroupCreate();

    /* 开机音乐任务（Core 1，优先级 5）：播放完成后置位 START_MUSIC_COMPLETED */
    xTaskCreatePinnedToCore(power_music_task, "power_music_task",
                            4 * 1024, NULL, 5, NULL, 1);
    /* 主界面任务（Core 0，优先级 5）：等待开机音乐完成后切换 UI */
    xTaskCreatePinnedToCore(main_page_task,   "main_page_task",
                            4 * 1024, NULL, 5, NULL, 0);

    /* 主循环：每 5 秒打印一次内存使用情况，不执行任何业务逻辑 */
    while (true) {
        display_memory_usage();
        vTaskDelay(pdMS_TO_TICKS(5 * 1000));
    }
}
