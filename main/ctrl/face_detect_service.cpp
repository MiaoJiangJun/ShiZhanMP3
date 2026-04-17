/**
 * @file face_detect_service.cpp
 * @brief 人脸检测服务实现（C++ 封装 esp-dl，对外暴露 C 接口）
 *
 * ## 双阶段检测算法（Two-Stage Cascade Detector）
 *
 * ### 第一阶段：HumanFaceDetectMSR01（多尺度候选框提取）
 *   - 算法：MSR（Multi-Scale Regression），基于 MobileNet 骨干网络
 *   - 作用：在图像上滑动窗口，快速过筛出可能含人脸的候选区域（proposals）
 *   - 参数 (0.3F, 0.3F, 10, 0.3F)：
 *     - score_threshold=0.3：置信度低于此的候选框直接丢弃
 *     - nms_threshold=0.3：NMS（非极大值抑制）阈值，去除重叠框
 *     - top_n=10：最多保留 10 个候选框
 *     - scale=0.3：图像缩放因子（降采样提速）
 *   - 速度快，召回率高，但精度一般（假阳性多）
 *
 * ### 第二阶段：HumanFaceDetectMNP01（精细化 + 关键点定位）
 *   - 算法：MNP（Multi-scale Network with Points），精细化 proposals
 *   - 作用：对第一阶段输出的候选框做精细分类和关键点回归
 *   - 关键点：5个（左眼/右眼/鼻尖/左嘴角/右嘴角 → 10个坐标值）
 *   - 参数 (0.4F, 0.3F, 10)：
 *     - score_threshold=0.4：高于第一阶段（减少误判）
 *     - nms_threshold=0.3：NMS 阈值
 *     - top_n=10：最多保留 10 个结果
 *   - 速度较慢，但精度高，只处理少量候选区域
 *
 * ### 两阶段协作流
 * ```
 *  RGB565 帧 (320×240)
 *       │
 *       ▼
 *  MSR01.infer(frame, {H,W,3})
 *       │ candidates（粗糙候选框列表）
 *       ▼
 *  MNP01.infer(frame, {H,W,3}, candidates)
 *       │ results（精化后的检测结果）
 *       ▼
 *  缓存到 s_face_cache[5]
 *       │
 *       ▼
 *  _draw_cached() 原地绘制矩形框 + 5个关键点
 * ```
 *
 * ### 输入格式说明
 * esp-dl 接受 RGB565（16bit）格式，形状参数为 {height, width, channels}。
 * 注意：esp-dl 内部将 channels=3 理解为 RGB888，但实际传入的是 RGB565，
 * 因此 width/height 须对应 RGB565 帧尺寸（320×240 时传 {240, 320, 3}）。
 *
 * ### 绘制颜色（RGB565 格式）
 * - 矩形框：0b1110000000000111（青色 / Teal）
 * - 左眼/右眼关键点：0b0000000011111000（绿色）
 * - 鼻尖：0b1110000000000111（青色）
 * - 左嘴角/右嘴角：0b0001111100000000（橙色）
 *
 * ### 跳帧缓存机制（face_cache）
 * face_detect_run() 执行推理后将结果存入 s_face_cache[5]。
 * face_detect_draw_last() 在跳帧期间直接重绘缓存，无需重新推理，
 * 使识别框在每帧预览中持续可见（AI_SKIP_FRAMES=3 时，1 次推理 + 2 次重绘）。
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
static HumanFaceDetectMSR01 *s_detector1 = nullptr;  /**< 第一阶段：多尺度候选框提取器（速度快，召回高）*/
static HumanFaceDetectMNP01 *s_detector2 = nullptr;  /**< 第二阶段：精细化 + 5关键点检测（精度高）*/
static bool                   s_inited   = false;     /**< 防重复 init/deinit 保护标志 */

/* 上次检测结果缓存（用于跳帧期间持续绘框） */
#define FACE_CACHE_MAX 5  /**< 同时最多缓存 5 张人脸（超出丢弃，满足一般场景需求）*/

/**
 * @brief 单张人脸缓存结构体
 *   box[4]  ：边界框坐标 [x1, y1, x2, y2]（左上角 + 右下角，像素坐标）
 *   kp[10]  ：5个关键点坐标 [le_x, le_y, re_x, re_y, nose_x, nose_y,
 *             lm_x, lm_y, rm_x, rm_y]（左眼/右眼/鼻/左口角/右口角）
 *   has_kp  ：关键点是否有效（MNP01 正常输出为 true）
 */
typedef struct {
    int box[4];
    int kp[10];
    bool has_kp;
} face_cache_t;

static face_cache_t s_face_cache[FACE_CACHE_MAX]; /**< 最近一次推理的人脸检测缓存 */
static int32_t      s_face_cache_count = 0;        /**< 当前缓存中有效的人脸数量 */

/* ================================================================
 *  内部绘制辅助：将缓存结果绘制到 buf
 * ================================================================ */
/**
 * @brief 将 s_face_cache 中缓存的检测结果绘制到 RGB565 缓冲区（原地绘制）
 *
 * 颜色编码（RGB565，16位）：
 *   - 矩形框    0b1110000000000111 → R高3位=7, G=0, B低3位=7 → 青蓝色边框
 *   - 左/右眼   0b0000000011111000 → G中5位全1 → 纯绿色
 *   - 鼻尖      0b1110000000000111 → 青蓝色（同框色）
 *   - 左/右嘴角 0b0001111100000000 → G高5位=15 → 橙黄色
 *
 * @note 使用 DL_MAX 将坐标钳位到 0，防止负值坐标越界访问缓冲区。
 *
 * @param rgb565_buf  目标 RGB565 帧缓冲区（原地修改）
 * @param width       帧宽度（像素）
 * @param height      帧高度（像素）
 */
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

    /* 步骤1：第一阶段推理——提取候选框（MSR01）
     * infer() 返回引用，候选框存在 detector1 内部 list，直接转给第二阶段 */
    std::list<dl::detect::result_t> &candidates =
        s_detector1->infer(rgb565_buf, {(int)height, (int)width, 3});

    /* 步骤2：第二阶段推理——精细化 + 关键点回归（MNP01）
     * 传入 candidates，只对候选区域推理，大幅减少计算量 */
    std::list<dl::detect::result_t> &results =
        s_detector2->infer(rgb565_buf, {(int)height, (int)width, 3}, candidates);

    /* 步骤3：将结果缓存，供后续跳帧重绘使用（超出 FACE_CACHE_MAX 丢弃） */
    s_face_cache_count = 0;
    for (auto &r : results) {
        if (s_face_cache_count >= FACE_CACHE_MAX) { break; }
        face_cache_t &f = s_face_cache[s_face_cache_count++];
        f.box[0] = r.box[0]; f.box[1] = r.box[1];
        f.box[2] = r.box[2]; f.box[3] = r.box[3];
        f.has_kp = (r.keypoint.size() == 10); /* MNP01 正常输出正好 10 个关键点坐标 */
        if (f.has_kp) {
            for (int i = 0; i < 10; i++) { f.kp[i] = r.keypoint[i]; }
        }
    }

    /* 原地绘制 */
    _draw_cached(rgb565_buf, width, height);

    ESP_LOGD(TAG, "detected %d face(s)", (int)s_face_cache_count);
    return s_face_cache_count;
}

/**
 * @brief 重绘上次推理结果（跳帧期间调用，无推理耗时）
 *
 * 直接将 s_face_cache 中的缓存绘制到新帧，使识别框在视觉上"持续存在"。
 * 配合 AI_SKIP_FRAMES=3：每4帧中1帧推理（face_detect_run），3帧重绘（此函数）。
 *
 * @param rgb565_buf  目标 RGB565 帧缓冲区
 * @param width       帧宽度
 * @param height      帧高度
 * @return 当前缓存中的人脸数量
 */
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
