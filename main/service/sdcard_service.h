/**
 * @file sdcard_service.h
 * @brief SD 卡服务层：挂载/卸载、目录创建、文件编号初始化
 *
 * 该模块封装所有与 SD 卡文件系统相关的操作，供 ctrl 层调用。
 * 本层严禁包含任何 LVGL 代码。
 *
 * @author Team
 * @date 2026-04-09
 */

#pragma once

#include <stdint.h>
#include "esp_err.h"

/* ---- SD 卡目录路径常量 ---- */
#define SDCARD_PICTURE_DIR  "/sdcard/picture"  /**< 图片/视频存储目录 */

/**
 * @brief 确保 SD 卡已挂载，如未挂载则尝试挂载
 *
 * @return
 *      - ESP_OK: SD 卡已就绪
 *      - 其他:   挂载失败，错误码来自 bsp_sdcard_mount()
 */
esp_err_t sdcard_service_ensure_mounted(void);

/**
 * @brief 确保图片目录存在，不存在时自动创建
 *
 * @return
 *      - ESP_OK:   目录已存在或创建成功
 *      - ESP_FAIL: 创建失败
 */
esp_err_t sdcard_service_ensure_picture_dir(void);

/**
 * @brief 扫描图片目录，初始化照片文件编号计数器
 *
 * 通过遍历目录中 picture_NNN.jpg 文件名，找出当前最大编号，
 * 后续拍照时从该编号 + 1 开始命名，避免文件名冲突。
 *
 * @param[out] out_counter 输出当前最大编号（若无文件则为 0）
 */
void sdcard_service_init_photo_counter(int32_t *out_counter);

/**
 * @brief 扫描图片目录，初始化视频文件编号计数器
 *
 * 通过遍历目录中 video_NNN.avi 文件名，找出当前最大编号。
 *
 * @param[out] out_counter 输出当前最大编号（若无文件则为 0）
 */
void sdcard_service_init_video_counter(int32_t *out_counter);
