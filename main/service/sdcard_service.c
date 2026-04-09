/**
 * @file sdcard_service.c
 * @brief SD 卡服务层实现：挂载、目录管理、文件编号初始化
 *
 * 调用 BSP 层提供的 bsp_sdcard_mount() 完成硬件操作，
 * 使用 POSIX 文件接口完成目录扫描。本文件不包含任何 LVGL 代码。
 *
 * @author Team
 * @date 2026-04-09
 */

#include "sdcard_service.h"
#include "esp32_s3_szp.h"
#include "esp_log.h"
#include <sys/stat.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>

static const char *TAG = "sdcard_svc";

/* ---- 外部变量：BSP 层暴露的 SD 卡卡片句柄 ---- */
extern sdmmc_card_t *sdmmc_card;

/* ================================================================
 *  公开 API 实现
 * ================================================================ */

esp_err_t sdcard_service_ensure_mounted(void)
{
    if (sdmmc_card != NULL) {
        return ESP_OK;  /* 已挂载，直接返回 */
    }
    esp_err_t ret = bsp_sdcard_mount();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SD card mount failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t sdcard_service_ensure_picture_dir(void)
{
    struct stat st;
    if (stat(SDCARD_PICTURE_DIR, &st) == 0) {
        return ESP_OK;  /* 目录已存在 */
    }
    if (mkdir(SDCARD_PICTURE_DIR, 0755) != 0) {
        ESP_LOGE(TAG, "Failed to create directory: %s (errno=%d)", SDCARD_PICTURE_DIR, errno);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Created directory: %s", SDCARD_PICTURE_DIR);
    return ESP_OK;
}

void sdcard_service_init_photo_counter(int32_t *out_counter)
{
    if (out_counter == NULL) {
        return;
    }
    *out_counter = 0;

    struct stat st;
    if (stat(SDCARD_PICTURE_DIR, &st) != 0) {
        return;  /* 目录不存在，计数器保持 0 */
    }

    DIR *dir = opendir(SDCARD_PICTURE_DIR);
    if (dir == NULL) {
        ESP_LOGW(TAG, "Cannot open dir: %s", SDCARD_PICTURE_DIR);
        return;
    }

    int32_t max_num = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        int num = 0;
        /* 只解析符合 picture_NNN.jpg 格式的文件名 */
        if (sscanf(ent->d_name, "picture_%d.jpg", &num) == 1 && num > max_num) {
            max_num = num;
        }
    }
    closedir(dir);

    *out_counter = max_num;
    ESP_LOGI(TAG, "Photo counter initialized to %"PRId32, *out_counter);
}

void sdcard_service_init_video_counter(int32_t *out_counter)
{
    if (out_counter == NULL) {
        return;
    }
    *out_counter = 0;

    struct stat st;
    if (stat(SDCARD_PICTURE_DIR, &st) != 0) {
        return;
    }

    DIR *dir = opendir(SDCARD_PICTURE_DIR);
    if (dir == NULL) {
        ESP_LOGW(TAG, "Cannot open dir: %s", SDCARD_PICTURE_DIR);
        return;
    }

    int32_t max_num = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        int num = 0;
        /* 只解析符合 video_NNN.avi 格式的文件名 */
        if (sscanf(ent->d_name, "video_%d.avi", &num) == 1 && num > max_num) {
            max_num = num;
        }
    }
    closedir(dir);

    *out_counter = max_num;
    ESP_LOGI(TAG, "Video counter initialized to %"PRId32, *out_counter);
}
