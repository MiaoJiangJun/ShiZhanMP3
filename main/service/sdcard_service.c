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

/**
 * @brief 幂等挂载：若 SD 卡已挂载则直接返回 ESP_OK，否则执行挂载。
 *
 * 设计原则：调用方无需判断当前挂载状态，每次使用 SD 卡前
 * 都可安全调用此函数，确保文件系统处于就绪状态。
 * 通过检查全局句柄 sdmmc_card != NULL 判断挂载状态
 *（由 bsp_sdcard_mount 赋值，bsp_sdcard_unmount 后置 NULL）。
 */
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

/**
 * @brief 扫描照片目录，找出最大编号并初始化照片计数器。
 *
 * 算法（线性扫描）：
 *   1. stat() 检查目录是否存在
 *   2. opendir() + readdir() 遍历所有条目
 *   3. sscanf(name, "picture_%d.jpg", &num) 解析文件名
 *      — 仅匹配格式完全符合 "picture_NNN.jpg" 的条目
 *      — 解析结果为 1 时（恰好匹配一个整数）与 max_num 比较
 *   4. 将 max_num 写入 *out_counter
 *
 * 设计意图：断电重启后不从 0 开始编号，避免覆盖已有照片。
 * 启动时调用一次，后续每拍一张照片 (*out_counter)++ 即可。
 *
 * @param out_counter [out] 写入当前最大序号（若目录为空则为 0）。
 */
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

/**
 * @brief 扫描照片目录，找出最大视频编号并初始化视频计数器。
 *
 * 算法与 sdcard_service_init_photo_counter 完全相同，
 * 区别仅在匹配格式为 "video_%d.avi"。
 * 断电重启后不从 0 重新录制，避免覆盖已有视频文件。
 *
 * @param out_counter [out] 写入当前最大序号（若目录为空则为 0）。
 */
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
