/**
 * @file face_detect_service.cpp
 * @brief 人脸检测服务实现（C++ 封装 esp-dl，对外暴露 C 接口）
 *
 * 使用双阶段检测器：
 *   - 第一阶段：HumanFaceDetectMSR01（候选框提取，速度快）
 *   - 第二阶段：HumanFaceDetectMNP01（精细化 + 关键点，精度高）
 *
 * 检测结果原地绘制在 RGB565 预览缓冲区上，不影响拍照/录制的原始帧。
 *
 * @author Team
 * @date 2026-04-15
 */

#include "face_detect_service.h"
#include "human_face_detect_msr01.hpp"
#include "human_face_detect_mnp01.hpp"
#include "dl_image.hpp"
#include "esp_log.h"
#include <list>

static const char *TAG = "face_detect";

/* ================================================================
 *  模块静态状态
 * ================================================================ */

/* 静态指针：避免反复构造/析构的开销；init/deinit 管理生命周期 */
static HumanFaceDetectMSR01 *s_detector1 = nullptr;
static HumanFaceDetectMNP01 *s_detector2 = nullptr;
static bool                   s_inited   = false;

/* 上次检测结果缓存（用于跳帧期间持续绘框） */
#define FACE_CACHE_MAX 5
typedef struct {
    int box[4];
    int kp[10];
    bool has_kp;
} face_cache_t;

static face_cache_t s_face_cache[FACE_CACHE_MAX];
static int32_t      s_face_cache_count = 0;

/* ================================================================
 *  内部绘制辅助：将缓存结果绘制到 buf
 * ================================================================ */
static void _draw_cached(uint16_t *rgb565_buf, int32_t width, int32_t height)
{
    for (int32_t i = 0; i < s_face_cache_count; i++) {
        face_cache_t &f = s_face_cache[i];
        dl::image::draw_hollow_rectangle(
            rgb565_buf, (int)height, (int)width,
            DL_MAX(f.box[0], 0), DL_MAX(f.box[1], 0),
            DL_MAX(f.box[2], 0), DL_MAX(f.box[3], 0),
            0b1110000000000111);
        if (f.has_kp) {
            dl::image::draw_point(rgb565_buf, (int)height, (int)width,
                DL_MAX(f.kp[0], 0), DL_MAX(f.kp[1], 0), 4, 0b0000000011111000);
            dl::image::draw_point(rgb565_buf, (int)height, (int)width,
                DL_MAX(f.kp[2], 0), DL_MAX(f.kp[3], 0), 4, 0b0000000011111000);
            dl::image::draw_point(rgb565_buf, (int)height, (int)width,
                DL_MAX(f.kp[4], 0), DL_MAX(f.kp[5], 0), 4, 0b1110000000000111);
            dl::image::draw_point(rgb565_buf, (int)height, (int)width,
                DL_MAX(f.kp[6], 0), DL_MAX(f.kp[7], 0), 4, 0b0001111100000000);
            dl::image::draw_point(rgb565_buf, (int)height, (int)width,
                DL_MAX(f.kp[8], 0), DL_MAX(f.kp[9], 0), 4, 0b0001111100000000);
        }
    }
}

/* ================================================================
 *  C 接口实现
 * ================================================================ */

extern "C" void face_detect_init(void)
{
    if (s_inited) {
        return;
    }
    s_detector1 = new HumanFaceDetectMSR01(0.3F, 0.3F, 10, 0.3F);
    s_detector2 = new HumanFaceDetectMNP01(0.4F, 0.3F, 10);
    s_inited = true;
    ESP_LOGI(TAG, "face detect initialized");
}

extern "C" void face_detect_deinit(void)
{
    if (!s_inited) {
        return;
    }
    delete s_detector1;
    s_detector1 = nullptr;
    delete s_detector2;
    s_detector2 = nullptr;
    s_inited = false;
    ESP_LOGI(TAG, "face detect deinitialized");
}

extern "C" int32_t face_detect_run(uint16_t *rgb565_buf, int32_t width, int32_t height)
{
    if (!s_inited || s_detector1 == nullptr || s_detector2 == nullptr) {
        return 0;
    }

    /* 两阶段推理：candidates → results */
    std::list<dl::detect::result_t> &candidates =
        s_detector1->infer(rgb565_buf, {(int)height, (int)width, 3});
    std::list<dl::detect::result_t> &results =
        s_detector2->infer(rgb565_buf, {(int)height, (int)width, 3}, candidates);

    /* 将结果缓存，供后续帧重绘使用 */
    s_face_cache_count = 0;
    for (auto &r : results) {
        if (s_face_cache_count >= FACE_CACHE_MAX) { break; }
        face_cache_t &f = s_face_cache[s_face_cache_count++];
        f.box[0] = r.box[0]; f.box[1] = r.box[1];
        f.box[2] = r.box[2]; f.box[3] = r.box[3];
        f.has_kp = (r.keypoint.size() == 10);
        if (f.has_kp) {
            for (int i = 0; i < 10; i++) { f.kp[i] = r.keypoint[i]; }
        }
    }

    /* 原地绘制 */
    _draw_cached(rgb565_buf, width, height);

    ESP_LOGD(TAG, "detected %d face(s)", (int)s_face_cache_count);
    return s_face_cache_count;
}

extern "C" int32_t face_detect_draw_last(uint16_t *rgb565_buf, int32_t width, int32_t height)
{
    if (s_face_cache_count > 0) {
        _draw_cached(rgb565_buf, width, height);
    }
    return s_face_cache_count;
}

extern "C" void face_detect_clear_last(void)
{
    s_face_cache_count = 0;
}
