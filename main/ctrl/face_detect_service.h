/**
 * @file face_detect_service.h
 * @brief 人脸检测服务 C 接口
 *
 * 内部由 C++ 实现（封装 esp-dl HumanFaceDetectMSR01 + MNP01），
 * 对外仅暴露纯 C API，camera_ctrl.c 可直接 include 调用。
 *
 * 架构约束：本文件及其实现中禁止出现任何 LVGL API。
 *
 * @author Team
 * @date 2026-04-15
 */

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化人脸检测器（创建 MSR01 + MNP01 实例）。
 *        幂等：已初始化时再次调用直接返回，不重复分配。
 */
void face_detect_init(void);

/**
 * @brief 释放人脸检测器资源，重置初始化标志。
 *        幂等：未初始化时调用直接返回。
 */
void face_detect_deinit(void);

/**
 * @brief 对 RGB565 帧执行人脸检测，并在帧上**原地**绘制矩形框和关键点。
 *        同时将结果缓存，供 face_detect_draw_last() 使用。
 *
 * @note  此函数在预览专用缓冲区上操作，与拍照/录制的原始帧完全隔离。
 *        调用耗时约 100~200 ms（ESP32-S3），建议上层采用跳帧策略。
 *
 * @param[in,out] rgb565_buf  RGB565 像素缓冲（原地修改，绘制标注框）
 * @param[in]     width       图像宽度（像素）
 * @param[in]     height      图像高度（像素）
 * @return 检测到的人脸数量；0 表示未检测到人脸
 */
int32_t face_detect_run(uint16_t *rgb565_buf, int32_t width, int32_t height);

/**
 * @brief 将上次 face_detect_run() 检测到的人脸框**重绘**到缓冲区，不重新推理。
 *        用于跳帧期间保持识别框持续显示。
 *
 * @param[in,out] rgb565_buf  RGB565 像素缓冲（原地修改）
 * @param[in]     width       图像宽度（像素）
 * @param[in]     height      图像高度（像素）
 * @return 上次检测到的人脸数量
 */
int32_t face_detect_draw_last(uint16_t *rgb565_buf, int32_t width, int32_t height);

/**
 * @brief 清除缓存的识别结果（关闭识别开关时调用，避免残留框显示）。
 */
void face_detect_clear_last(void);

#ifdef __cplusplus
}
#endif
