/**
 * @file camera_ctrl.c
 * @brief 摄像头控制层实现
 *
 * 负责：
 *  - 摄像头预览帧抓取（_task_process_camera）
 *  - 拍照保存（JPEG 编码 + SD 写入）
 *  - AVI 视频录制：音频采集任务、写入任务、三缓冲协调
 *  - AVI 视频播放：MJPEG 解码任务、音频输出任务
 *
 * ## 录制系统总体设计
 * ```
 * ┌─────────────────────────────────────────────────────────┐
 * │            AVI 录制三缓冲生产者-消费者架构               │
 * │                                                         │
 * │  预览任务（Core-1）                                      │
 * │    ├─ xQueueReceive(free_queue, 0)  非阻塞取空闲槽       │
 * │    ├─ memcpy(s_rec_bufs[idx], frame->buf)               │
 * │    └─ xQueueSend(ready_queue, idx) 推送给写入任务        │
 * │                                                         │
 * │  写入任务（Core-1）                                      │
 * │    ├─ xQueueReceive(ready_queue, portMAX_DELAY) 阻塞等待 │
 * │    ├─ frame2jpg() JPEG 压缩                             │
 * │    ├─ avi_service_append_video()                        │
 * │    ├─ 从 StreamBuffer 排空积压音频                       │
 * │    └─ xQueueSend(free_queue, idx) 归还空闲槽             │
 * │                                                         │
 * │  音频任务（Core-0）                                      │
 * │    ├─ bsp_get_feed_data() 读 4 声道 PCM                 │
 * │    ├─ 提取 CH0+CH1（丢弃 CH2/CH3）                      │
 * │    └─ xStreamBufferSend(audio_stream_buf, 0)            │
 * │         timeout=0：满则丢弃，保证不阻塞预览帧            │
 * └─────────────────────────────────────────────────────────┘
 *
 * 队列深度 = REC_BUF_COUNT = 3，任何时刻：
 *   free_queue + ready_queue + 写入任务手中 = 3（不变量）
 * ```
 *
 * ## 音频4通道→双声道降混
 * ```
 * bsp_get_feed_data 返回 4 声道交织 PCM：
 *   [CH0 CH1 CH2 CH3] [CH0 CH1 CH2 CH3] ...
 * 只取 CH0（左）和 CH1（右），跳过 CH2/CH3：
 *   for i in range(AUDIO_BUF_FRAMES):
 *     stereo[2i  ] = raw4ch[4i  ]   // 左声道
 *     stereo[2i+1] = raw4ch[4i+1]   // 右声道
 * AVI 音频以立体声格式写入。
 * ```
 *
 * ## 人脸识别跳帧策略
 * ```
 * AI_SKIP_FRAMES = 3（每 3 帧执行一次完整推理）
 *
 * frame 0: face_detect_run()         → 推理+绘框+缓存结果
 * frame 1: face_detect_draw_last()   → 重绘上次缓存的框（不推理）
 * frame 2: face_detect_draw_last()   → 重绘上次缓存的框
 * frame 3: face_detect_run()         → 推理+绘框+更新缓存
 * ...
 *
 * 优势：AI 推理耗时约 100-200ms，以 3:1 跳帧降低 CPU 占用，
 *       而识别框仍以帧率刷新，视觉上无明显卡顿。
 *       识别框仅绘制在 s_preview_buf 上，拍照/录制路径使用未标注的原始帧。
 * ```
 *
 * ## MJPEG 视频播放设计
 * ```
 * _task_video_decode (Core-1):
 *   ├─ 解析 AVI 头（帧率、帧数、音频采样率）
 *   ├─ 读取 idx1 建立帧偏移查找表（供 Seek 使用）
 *   ├─ 主解码循环：
 *   │   ├─ 读 chunk 头（4字节 ckid + 4字节 size）
 *   │   ├─ "00dc" → MJPEG 帧：malloc→fread→esp_jpeg_decode→通知View→free
 *   │   │           贪婪读取紧随的 "01wb" 音频块推入 StreamBuffer
 *   │   ├─ "01wb" → 直接推入 StreamBuffer（无解码，已是 PCM）
 *   │   └─ "idx1" → 播放结束
 *   └─ 帧率控制：每帧后等待至 deadline = tick + usec_per_frame/1000
 *
 * _task_video_audio (Core-0):
 *   └─ xStreamBufferReceive(vid_audio_buf) → bsp_i2s_write
 *      空时填充静音（防 I2S DMA 欠载爆音）
 *
 * 双缓冲 s_vid_rgb_buf[2]：
 *   解码任务写入 back_idx，View 显示 front_idx（1-back_idx）
 *   写完后 back_idx = 1 - back_idx 翻转
 * ```
 *
 * 本层不调用任何 LVGL API，UI 刷新均通过 lv_async_call() 派发给 View 层
 * 或在持有 lvgl_port_lock 时直接调用 s_event_cb。
 *
 * @author Team
 * @date 2026-04-09
 */

#include "camera_ctrl.h"
#include "face_detect_service.h"
#include "../service/avi_service.h"
#include "../service/sdcard_service.h"
#include "../bsp/esp32_s3_szp.h"
#include "esp_log.h"
#include "esp_camera.h"
#include "img_converters.h"
#include "jpeg_decoder.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/stream_buffer.h"
#include "esp_heap_caps.h"
#include "lvgl.h"
#include <sys/stat.h>
#include <stdio.h>
#include <string.h>
#include <inttypes.h>

/* ================================================================
 *  内部宏
 * ================================================================ */
#define TAG               "camera_ctrl"
#define REC_BUF_COUNT     3    /**< 录制帧三缓冲数量：预览任务写、写入任务读，空/就绪队列各1个 */
#define AUDIO_BUF_FRAMES  256  /**< bsp_get_feed_data 单次读取帧数（4ch × 256 × 2B = 2KB） */
#define AVI_VIDEO_DIR     SDCARD_PICTURE_DIR  /**< 视频/照片存储目录 */
#define AI_SKIP_FRAMES    3    /**< 人脸识别跳帧数：每 N 帧推理一次，降低 CPU 占用约 67% */

/* ================================================================
 *  内部事件通知结构体（堆分配，回调返回后释放）
 * ================================================================ */
typedef struct {
    camera_event_t event;
    union {
        char     filename[48];   /**< CAMERA_EVT_CAPTURE_OK */
        uint32_t elapsed_sec;    /**< CAMERA_EVT_REC_TICK   */
        uint32_t progress;       /**< CAMERA_EVT_VID_PROGRESS（0-1000）*/
    } data;
} _evt_param_t;

/* ================================================================
 *  模块静态状态（s_ 前缀）
 * ================================================================ */

/* -- 生命周期 -- */
static camera_event_cb_t s_event_cb = NULL;  /**< View 层回调，由 camera_ctrl_init() 注册 */

/* -- 预览 -- */
static uint8_t          *s_preview_buf     = NULL;  /**< View 层提供的预览缓冲 */
static lv_img_dsc_t      s_img_camera_dsc;          /**< 传给 View 的图像描述符 */
static volatile bool     s_preview_running = false; /**< 预览任务运行标志 */

/* -- 拍照 -- */
static volatile bool  s_capture_requested = false;
static int32_t        s_photo_counter     = 0;

/* -- 录制 -- */
static volatile camera_rec_state_t s_rec_state      = CAMERA_REC_IDLE;
static FILE                       *s_avi_fp          = NULL;
static avi_ctx_t                   s_avi_ctx;
static uint32_t                    s_rec_start_tick  = 0;
static uint32_t                    s_last_rec_tick   = 0;
static int32_t                     s_video_counter   = 0;

/* 三缓冲 */
static uint8_t      *s_rec_bufs[REC_BUF_COUNT];
static QueueHandle_t s_rec_ready_queue = NULL;
static QueueHandle_t s_rec_free_queue  = NULL;
static TaskHandle_t  s_write_task      = NULL;

/* 音频录制 */
static StreamBufferHandle_t s_audio_stream_buf  = NULL;
static TaskHandle_t         s_audio_task        = NULL;
static uint32_t             s_rec_audio_samples = 0;
static int16_t              s_raw4ch_buf[4 * AUDIO_BUF_FRAMES];
static int16_t              s_stereo_buf[2 * AUDIO_BUF_FRAMES];
static uint8_t              s_audio_drain_buf[6 * 1024];
static uint32_t             s_dbg_audio_ok   = 0;
static uint32_t             s_dbg_audio_fail = 0;

/* -- 视频播放 -- */
static volatile camera_vid_state_t  s_vid_state          = CAMERA_VID_IDLE;
static char                         s_vid_filepath[64];
static uint32_t                     s_vid_total_frames   = 0;
static volatile uint32_t            s_vid_cur_frame      = 0;
static uint32_t                     s_vid_usec_per_frame = 66667;
static uint32_t                     s_vid_audio_rate     = AVI_AUDIO_SAMPLE_RATE;
static uint8_t                      s_vid_volume         = 50;
static uint32_t                    *s_vid_frame_offsets  = NULL;
static TaskHandle_t                 s_vid_decode_task    = NULL;
static TaskHandle_t                 s_vid_audio_task     = NULL;
static StreamBufferHandle_t         s_vid_audio_buf      = NULL;
static uint8_t                     *s_vid_rgb_buf[2];
static int32_t                      s_vid_rgb_back_idx   = 0;
static volatile bool                s_vid_seek_req       = false;
static volatile uint32_t            s_vid_seek_target    = 0;
static volatile bool                s_view_task_running  = false;

/* -- 人脸识别 -- */
static volatile bool s_face_detect_enabled = false; /**< 人脸识别开关（可运行时修改）*/
static uint32_t      s_ai_frame_counter    = 0;      /**< 跳帧计数器 */

/* ================================================================
 *  LVGL 异步通知辅助
 * ================================================================ *
 *
 * 本模块所有异步事件的派发流程：
 *   1. 任意 FreeRTOS 任务调用 _post_XXX()
 *   2. heap_caps_malloc 分配 _evt_param_t（携带事件类型和数据）
 *   3. lv_async_call(_dispatch_event, p) 将结构体推入 LVGL 队列
 *   4. LVGL 任务在下次调度时执行 _dispatch_event
 *      → s_event_cb(event, data) → View 层更新 UI
 *      → heap_caps_free(p)  释放分配的结构体
 *
 * 注意：堆分配由投递方负责，_dispatch_event 负责释放，如分配失败
 *       则事件静默丢弃（不崩溃，但 UI 不更新）。
 */

/**
 * @brief lv_async_call 回调：在 LVGL 任务上下文分发事件给 View 层。
 *        根据事件类型从 p->data 中取出适当参数传给 s_event_cb。
 * @param param 堆分配的 _evt_param_t*，本函数执行后释放。
 */
static void _dispatch_event(void *param)
{
    _evt_param_t *p = (_evt_param_t *)param;
    if (s_event_cb != NULL) {
        switch (p->event) {
        case CAMERA_EVT_CAPTURE_OK:
            s_event_cb(CAMERA_EVT_CAPTURE_OK, p->data.filename);
            break;
        case CAMERA_EVT_REC_TICK:
            s_event_cb(CAMERA_EVT_REC_TICK, &p->data.elapsed_sec);
            break;
        case CAMERA_EVT_VID_PROGRESS:
            s_event_cb(CAMERA_EVT_VID_PROGRESS, &p->data.progress);
            break;
        default:
            s_event_cb(p->event, NULL);
            break;
        }
    }
    heap_caps_free(p);
}

/**
 * @brief 投递简单事件（无附加数据）
 */
static void _post_event(camera_event_t event)
{
    _evt_param_t *p = heap_caps_malloc(sizeof(_evt_param_t), MALLOC_CAP_DEFAULT);
    if (p == NULL) { return; }
    p->event = event;
    lv_async_call(_dispatch_event, p);
}

/**
 * @brief 投递 CAPTURE_OK 事件（携带文件名）
 */
static void _post_capture_ok(const char *filename)
{
    _evt_param_t *p = heap_caps_malloc(sizeof(_evt_param_t), MALLOC_CAP_DEFAULT);
    if (p == NULL) { return; }
    p->event = CAMERA_EVT_CAPTURE_OK;
    strncpy(p->data.filename, filename, sizeof(p->data.filename) - 1);
    p->data.filename[sizeof(p->data.filename) - 1] = '\0';
    lv_async_call(_dispatch_event, p);
}

/**
 * @brief 投递录制计时事件（携带秒数）
 */
static void _post_rec_tick(uint32_t elapsed_sec)
{
    _evt_param_t *p = heap_caps_malloc(sizeof(_evt_param_t), MALLOC_CAP_DEFAULT);
    if (p == NULL) { return; }
    p->event            = CAMERA_EVT_REC_TICK;
    p->data.elapsed_sec = elapsed_sec;
    lv_async_call(_dispatch_event, p);
}

/**
 * @brief 投递播放进度事件（0-1000）
 */
static void _post_vid_progress(uint32_t progress)
{
    _evt_param_t *p = heap_caps_malloc(sizeof(_evt_param_t), MALLOC_CAP_DEFAULT);
    if (p == NULL) { return; }
    p->event         = CAMERA_EVT_VID_PROGRESS;
    p->data.progress = progress;
    lv_async_call(_dispatch_event, p);
}

/* ================================================================
 *  JPEG 写入回调（用于拍照）
 * ================================================================ */

/**
 * @brief `frame2jpg_cb()` 的底层写回调，每次有 JPEG 数据块时被调用。
 *        将数据块追加写入到拍照输出文件中。
 * @param arg   传入的 FILE* 文件句柄
 * @param index 当前块在 JPEG 流中的偏移（本函数忽略，顺序追加即可）
 * @param data  JPEG 数据块指针
 * @param len   数据块长度
 * @return 实际写入字节数（供 frame2jpg_cb 判断是否成功）
 */
static size_t _jpg_write_cb(void *arg, size_t index, const void *data, size_t len)
{
    (void)index;
    FILE *fp = (FILE *)arg;
    return fwrite(data, 1, len, fp);
}

/* ================================================================
 *  拍照（在 _task_process_camera 同步调用，非独立任务）
 * ================================================================ */

/**
 * @brief 执行拍照：将当前摄像头帧 JPEG 编码后保存到 SD 卡。
 *
 * 执行流程：
 *   1. _post_event(CAPTURE_FAIL)  — 先投递"失败"作为占位（异步到 LVGL 任务）
 *                                    若后续成功则通过 _post_capture_ok 覆盖
 *   2. SD 卡挂载检测与目录创建
 *   3. 用计数器自增生成唯一文件名 picture_XXX.jpg（冲突时跳号）
 *   4. frame2jpg_cb(frame, 80, _jpg_write_cb, fp) 边解码边写入文件
 *      - quality=80：好的 JPEG 质量与文件大小的权衡点
 *      - 流式写入避免在内存中保存完整 JPEG 缓冲（节省 PSRAM）
 *   5. 保存成功 → _post_capture_ok(filename)
 *
 * @note 此函数在预览任务中同步调用（占用预览帧），期间录制处于挂起状态。
 * @param frame  当前摄像头帧（借用，函数内部不释放）
 */
static void _do_capture(camera_fb_t *frame)
{
    ESP_LOGI(TAG, "Capture: %dx%d len=%zu", frame->width, frame->height, frame->len);

    _post_event(CAMERA_EVT_CAPTURE_FAIL);  /* 先投递失败，成功后覆盖（占位提示"保存中"）*/

    /* SD 卡检查与挂载 */
    if (sdcard_service_ensure_mounted() != ESP_OK) {
        _post_event(CAMERA_EVT_NO_SDCARD);
        return;
    }
    if (sdcard_service_ensure_picture_dir() != ESP_OK) {
        _post_event(CAMERA_EVT_CAPTURE_FAIL);
        return;
    }

    /* 更新照片计数器（初次） */
    if (s_photo_counter == 0) {
        sdcard_service_init_photo_counter(&s_photo_counter);
    }

    /* 生成唯一文件路径 */
    char filepath[64];
    struct stat st;
    do {
        s_photo_counter++;
        snprintf(filepath, sizeof(filepath),
                 SDCARD_PICTURE_DIR "/picture_%03" PRId32 ".jpg", s_photo_counter);
    } while (stat(filepath, &st) == 0);

    /* JPEG 编码并写入文件 */
    FILE *fp = fopen(filepath, "wb");
    bool save_ok = false;
    if (fp != NULL) {
        save_ok = frame2jpg_cb(frame, 80, _jpg_write_cb, fp);
        fclose(fp);
        if (!save_ok) {
            remove(filepath);
            s_photo_counter--;
        } else {
            ESP_LOGI(TAG, "Photo saved: %s", filepath);
        }
    } else {
        ESP_LOGE(TAG, "Cannot open: %s", filepath);
    }

    if (save_ok) {
        const char *fname = strrchr(filepath, '/');
        _post_capture_ok(fname ? fname + 1 : filepath);
    } else {
        _post_event(CAMERA_EVT_CAPTURE_FAIL);
    }
}

/* ================================================================
 *  录制：音频采集任务（Core 0，优先级 6）
 * ================================================================ */

/**
 * @brief 音频录制任务：从麦克风读取 4 声道 PCM，降混到立体声后推入 StreamBuffer。
 *
 * 工作流（循环，直到 s_rec_state != CAMERA_REC_RECORDING）：
 *   1. bsp_get_feed_data(AUDIO_BUF_FRAMES) → 读取 4ch×256帧×2字节 = 2048字节
 *   2. 降混：只取 CH0（左）和 CH1（右），s_stereo_buf[2i]=raw[4i], [2i+1]=raw[4i+1]
 *   3. xStreamBufferSend(audio_stream_buf, timeout=0)：
 *      - 成功：s_dbg_audio_ok++
 *      - 失败（缓冲区满）：s_dbg_audio_fail++，丢弃该块（不阻塞）
 *        这确保了音频采集不会阻塞视频预览帧率
 *
 * @note 运行于 Core-0，优先级 6（高于写入任务 Prio-4），
 *       保证音频数据持续填入 StreamBuffer，不因 JPEG 压缩的非均匀延迟而断流。
 */
static void _task_audio_record(void *arg)
{
    ESP_LOGI(TAG, "[AUDIO] task started on core %d", xPortGetCoreID());

    while (s_rec_state == CAMERA_REC_RECORDING) {
        /* 读取 4ch 原始 PCM：AUDIO_BUF_FRAMES 帧 × 4ch × 2B */
        esp_err_t ret = bsp_get_feed_data(true, s_raw4ch_buf, (int)sizeof(s_raw4ch_buf));
        if (ret != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        /* 提取 CH0（左）+ CH1（右），跳过 CH2/CH3 */
        for (int32_t i = 0; i < AUDIO_BUF_FRAMES; i++) {
            s_stereo_buf[2 * i]     = s_raw4ch_buf[4 * i];
            s_stereo_buf[2 * i + 1] = s_raw4ch_buf[4 * i + 1];
        }
        /* 发送到 StreamBuffer，timeout=0：满时丢弃，避免阻塞视频预览任务 */
        size_t sent = xStreamBufferSend(s_audio_stream_buf,
                                        s_stereo_buf, sizeof(s_stereo_buf), 0);
        if (sent == sizeof(s_stereo_buf)) {
            s_dbg_audio_ok++;
        } else {
            s_dbg_audio_fail++;
            if (s_dbg_audio_fail == 1 || s_dbg_audio_fail % 100 == 0) {
                ESP_LOGW(TAG, "[AUDIO] StreamBuffer FULL, drop#%" PRIu32 " free=%u B",
                         s_dbg_audio_fail,
                         (unsigned)xStreamBufferSpacesAvailable(s_audio_stream_buf));
            }
        }
        uint32_t total = s_dbg_audio_ok + s_dbg_audio_fail;
        if (total > 0 && total % 313 == 0) {
            ESP_LOGI(TAG, "[AUDIO STAT] ok=%" PRIu32 " drop=%" PRIu32 " buf=%u B",
                     s_dbg_audio_ok, s_dbg_audio_fail,
                     (unsigned)xStreamBufferBytesAvailable(s_audio_stream_buf));
        }
    }

    uint32_t drop_rate = ((s_dbg_audio_ok + s_dbg_audio_fail) > 0)
        ? (s_dbg_audio_fail * 100u) / (s_dbg_audio_ok + s_dbg_audio_fail) : 0u;
    ESP_LOGI(TAG, "[AUDIO EXIT] ok=%" PRIu32 " drop=%" PRIu32 " rate=%" PRIu32 "%%",
             s_dbg_audio_ok, s_dbg_audio_fail, drop_rate);
    s_audio_task = NULL;
    vTaskDelete(NULL);
}

/* ================================================================
 *  录制：写入任务（Core 1，优先级 4）
 *  三缓冲方案：从 s_rec_ready_queue 取帧索引 → 编码写盘 → 归还 s_rec_free_queue
 *  哨兵值 0xFF 表示停止信号
 * ================================================================ */

/**
 * @brief AVI 视频/音频写入任务，持续从就绪队列取帧并写入 SD 卡。
 *
 * 循环逻辑：
 *   1. xQueueReceive(ready_queue, portMAX_DELAY) — 阻塞等待预览任务填充
 *   2. buf_idx == 0xFF → 哨兵信号，退出任务（此为 _finalize_recording 触发的终止）
 *   3. frame2jpg(rec_bufs[buf_idx], quality=60) → JPEG 压缩到 jpg_buf
 *   4. avi_service_append_video() 写入视频帧
 *   5. 排空 StreamBuffer 中积压的音频数据（每次整 block_align 字节）
 *      → avi_service_append_audio() 交织写入
 *   6. xQueueSend(free_queue, buf_idx) → 归还空闲缓冲给预览任务
 *
 * @note JPEG quality=60（低于拍照的80），降低磁盘带宽占用，
 *       录制帧率约 15fps，JPEG 单帧约 8-15 KB。
 */
static void _task_record_write(void *arg)
{
    ESP_LOGI(TAG, "[WRITE] task started on core %d", xPortGetCoreID());

    camera_fb_t rec_fb;
    memset(&rec_fb, 0, sizeof(rec_fb));
    rec_fb.width  = CAMERA_PREVIEW_W;
    rec_fb.height = CAMERA_PREVIEW_H;
    rec_fb.len    = (size_t)(CAMERA_PREVIEW_W * CAMERA_PREVIEW_H * 2);
    rec_fb.format = PIXFORMAT_RGB565;

    while (true) {
        uint8_t buf_idx = 0xFF;
        xQueueReceive(s_rec_ready_queue, &buf_idx, portMAX_DELAY);
        if (buf_idx >= REC_BUF_COUNT) { break; }  /* 哨兵：退出 */

        rec_fb.buf = s_rec_bufs[buf_idx];

        if (s_avi_fp != NULL && rec_fb.buf != NULL) {
            uint8_t *jpg_buf = NULL;
            size_t   jpg_len = 0;
            if (frame2jpg(&rec_fb, 60, &jpg_buf, &jpg_len)) {
                avi_service_append_video(&s_avi_ctx, jpg_buf, jpg_len);
                free(jpg_buf);

                /* 排空音频 StreamBuffer */
                if (s_audio_stream_buf != NULL) {
                    size_t avail = xStreamBufferBytesAvailable(s_audio_stream_buf);
                    while (avail >= (size_t)AVI_AUDIO_BLOCK_ALIGN) {
                        size_t to_get = (avail > sizeof(s_audio_drain_buf))
                                        ? sizeof(s_audio_drain_buf) : avail;
                        to_get = (to_get / AVI_AUDIO_BLOCK_ALIGN) * AVI_AUDIO_BLOCK_ALIGN;
                        size_t got = xStreamBufferReceive(s_audio_stream_buf,
                                                          s_audio_drain_buf, to_get, 0);
                        got = (got / AVI_AUDIO_BLOCK_ALIGN) * AVI_AUDIO_BLOCK_ALIGN;
                        if (got == 0) { break; }
                        avi_service_append_audio(&s_avi_ctx, s_audio_drain_buf, got);
                        s_rec_audio_samples += (uint32_t)(got / AVI_AUDIO_BLOCK_ALIGN);
                        avail = xStreamBufferBytesAvailable(s_audio_stream_buf);
                    }
                }
                ESP_LOGD(TAG, "[FRAME %" PRIu32 "] jpg=%zuB audio_smp=%" PRIu32,
                         s_avi_ctx.frame_count, jpg_len, s_rec_audio_samples);
            } else {
                ESP_LOGE(TAG, "[WRITE] frame2jpg failed at frame %" PRIu32,
                         s_avi_ctx.frame_count);
            }
        }

        xQueueSend(s_rec_free_queue, &buf_idx, portMAX_DELAY);
    }

    ESP_LOGI(TAG, "[WRITE] exiting: frames=%" PRIu32, s_avi_ctx.frame_count);
    s_write_task = NULL;
    vTaskDelete(NULL);
}

/* ================================================================
 *  录制收尾（在预览任务中调用）
 * ================================================================ */

/**
 * @brief 安全地停止所有录制相关任务并完成 AVI 文件收尾。
 *
 * 必须在预览任务（_task_process_camera）中调用，不可在外部任务中调用。
 *
 * 顺序：
 *   1. 向 ready_queue 发送哨兵 0xFF → 等待写入任务处理完所有积压帧并退出
 *   2. 删除 ready_queue 和 free_queue
 *   3. 等待音频采集任务退出（捕获的音频流已停止）
 *   4. 排空 StreamBuffer 中剩余的音频数据写入 AVI（防止末尾音频丢失）
 *   5. avi_service_finalize() → 写 AVI movi 尺寸、帧数等尾部信息
 *   6. s_rec_state = CAMERA_REC_IDLE + _post_event(REC_STOPPED)
 *
 * @note 此函数会阻塞直到写入任务完全退出，期间预览帧被暂停（图像冻结一帧）。
 */
static void _finalize_recording(void)
{
    /* 步骤1：发哨兵，等写入任务处理完所有积压帧后退出 */
    if (s_write_task != NULL && s_rec_ready_queue != NULL) {
        uint8_t sentinel = 0xFF;
        xQueueSend(s_rec_ready_queue, &sentinel, pdMS_TO_TICKS(5000));
        while (s_write_task != NULL) { vTaskDelay(pdMS_TO_TICKS(10)); }
    }
    if (s_rec_ready_queue != NULL) { vQueueDelete(s_rec_ready_queue); s_rec_ready_queue = NULL; }
    if (s_rec_free_queue  != NULL) { vQueueDelete(s_rec_free_queue);  s_rec_free_queue  = NULL; }

    /* 步骤2：等待音频采集任务退出 */
    while (s_audio_task != NULL) { vTaskDelay(pdMS_TO_TICKS(10)); }

    /* 步骤3：排空 StreamBuffer 剩余音频 */
    if (s_audio_stream_buf != NULL && s_avi_fp != NULL) {
        size_t avail = xStreamBufferBytesAvailable(s_audio_stream_buf);
        while (avail >= (size_t)AVI_AUDIO_BLOCK_ALIGN) {
            size_t to_get = (avail > sizeof(s_audio_drain_buf))
                            ? sizeof(s_audio_drain_buf) : avail;
            to_get = (to_get / AVI_AUDIO_BLOCK_ALIGN) * AVI_AUDIO_BLOCK_ALIGN;
            size_t got = xStreamBufferReceive(s_audio_stream_buf,
                                              s_audio_drain_buf, to_get, 0);
            got = (got / AVI_AUDIO_BLOCK_ALIGN) * AVI_AUDIO_BLOCK_ALIGN;
            if (got == 0) { break; }
            avi_service_append_audio(&s_avi_ctx, s_audio_drain_buf, got);
            s_rec_audio_samples += (uint32_t)(got / AVI_AUDIO_BLOCK_ALIGN);
            avail = xStreamBufferBytesAvailable(s_audio_stream_buf);
        }
        vStreamBufferDelete(s_audio_stream_buf);
        s_audio_stream_buf = NULL;
    }

    /* 步骤4：收尾 AVI 文件 */
    avi_service_finalize(&s_avi_ctx);
    s_avi_fp = NULL;

    s_rec_state = CAMERA_REC_IDLE;
    _post_event(CAMERA_EVT_REC_STOPPED);
}

/* ================================================================
 *  视频播放：音频输出任务（Core 0，优先级 6）
 * ================================================================ */

/**
 * @brief 视频播放音频输出任务，持续从 s_vid_audio_buf 读取 PCM 并送 I2S。
 *
 * 工作流（直到 s_vid_state == CAMERA_VID_STOPPING）：
 *   - 暂停状态：vTaskDelay(20ms) 等待
 *   - xStreamBufferReceive(4096B, 20ms 超时)：
 *     - 有数据 → bsp_i2s_write()
 *     - 无数据 → 填充 256 字节静音（防 I2S DMA 欠载时产生爆音）
 *
 * @note 预缓冲：启动时先 vTaskDelay(200ms)，等解码任务先行填入足够数据，
 *       避免解码还没追上就开始播放导致的断续感。
 */
static void _task_video_audio(void *arg)
{
    uint8_t *chunk = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (chunk == NULL) {
        ESP_LOGE(TAG, "[VID_AUD] chunk alloc failed");
        s_vid_audio_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    /* 预缓冲 200ms，确保解码任务先行填入数据 */
    vTaskDelay(pdMS_TO_TICKS(200));

    uint32_t dbg_empty = 0;
    while (s_vid_state != CAMERA_VID_STOPPING) {
        if (s_vid_state == CAMERA_VID_PAUSED) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (s_vid_audio_buf == NULL) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        size_t got = xStreamBufferReceive(s_vid_audio_buf, chunk, 4096, pdMS_TO_TICKS(20));
        if (got > 0) {
            size_t written = 0;
            bsp_i2s_write(chunk, got, &written, pdMS_TO_TICKS(500));
        } else {
            dbg_empty++;
            /* 静音填充，防止 I2S DMA 欠载爆音 */
            memset(chunk, 0, 256);
            size_t _w = 0;
            bsp_i2s_write(chunk, 256, &_w, pdMS_TO_TICKS(50));
            if (dbg_empty % 50 == 1) {
                ESP_LOGW(TAG, "[VID_AUD] hungry empty=%" PRIu32, dbg_empty);
            }
        }
    }
    heap_caps_free(chunk);
    s_vid_audio_task = NULL;
    vTaskDelete(NULL);
}

/* ================================================================
 *  视频播放：MJPEG 解码 + AVI 播放主任务（Core 1，优先级 5）
 * ================================================================ */

/**
 * @brief AVI 视频解码与播放主任务。
 *
 * 初始化阶段：
 *   1. 解析 AVI 主头（帧率 usec_per_frame、总帧数、音频采样率）
 *   2. 读取 idx1 块建立帧偏移查找表 s_vid_frame_offsets[]
 *      - idx1 是 AVI 标准的帧索引，每条 16 字节：ckid(4) + flags(4) + offset(4) + size(4)
 *      - 只记录视频帧 "00dc" 的偏移，音频帧 "01wb" 依序随视频帧出现
 *      - 此查找表用于 Seek：将百分比转换成帧序号→再得到文件偏移
 *   3. 配置音频 codec 采样率、创建 64KB PSRAM StreamBuffer
 *   4. 启动 _task_video_audio（Core-0）
 *
 * 主解码循环：
 *   - Seek 请求：从 s_vid_frame_offsets 查表后 fseek（不重建 StreamBuffer）
 *   - 读 chunk 头（8字节）区分视频/音频块：
 *     - "00dc"：MJPEG 解码 → esp_jpeg_decode → 通知 View + 更新进度条
 *     - "01wb"：直接推入 StreamBuffer（音频无需解码，已是 PCM）
 *     - "idx1"：播放结束标志
 *   - 帧率控制：每帧后等待到 deadline 时刻（usec_per_frame → ms）
 *   - 帧间贪婪读取：解码视频帧后立即尽量多读随后的音频块，
 *     保持 StreamBuffer 充足，避免音频任务饥饿
 *
 * 双缓冲 s_vid_rgb_buf[2]：
 *   解码任务写 back_idx，View 层读 1-back_idx（前缓冲），
 *   写完后 back_idx 翻转，实现无撕裂帧切换。
 */
static void _task_video_decode(void *arg)
{
    ESP_LOGI(TAG, "[VID_DEC] started: %s", s_vid_filepath);

    FILE *fp = fopen(s_vid_filepath, "rb");
    if (fp == NULL) {
        ESP_LOGE(TAG, "[VID_DEC] cannot open: %s", s_vid_filepath);
        goto _cleanup;
    }

    /* 读取 AVI 头参数 */
    {
        uint32_t usec = 0, total_f = 0, audio_r = 0;
        fseek(fp, (long)AVI_AVIH_OFFSET,            SEEK_SET); fread(&usec,    4, 1, fp);
        fseek(fp, (long)AVI_AVIH_OFFSET + 16,       SEEK_SET); fread(&total_f, 4, 1, fp);
        fseek(fp, (long)AVI_AUDIO_STRH_OFFSET + 24, SEEK_SET); fread(&audio_r, 4, 1, fp);
        s_vid_usec_per_frame = (usec    > 0) ? usec    : 66667u;
        s_vid_total_frames   = total_f;
        s_vid_audio_rate     = (audio_r > 0) ? audio_r : AVI_AUDIO_SAMPLE_RATE;
        ESP_LOGI(TAG, "[VID_DEC] total_frames=%" PRIu32 " usec/f=%" PRIu32
                 " audio_rate=%" PRIu32,
                 s_vid_total_frames, s_vid_usec_per_frame, s_vid_audio_rate);
    }
    if (s_vid_total_frames == 0) {
        ESP_LOGE(TAG, "[VID_DEC] invalid AVI: total_frames=0");
        fclose(fp); fp = NULL;
        goto _cleanup;
    }

    /* 读取 idx1 建立帧偏移查找表 */
    {
        uint32_t movi_size = 0;
        fseek(fp, (long)AVI_MOVI_OFFSET + 4, SEEK_SET);
        fread(&movi_size, 4, 1, fp);
        long idx1_pos = (long)AVI_MOVI_OFFSET + 8 + (long)movi_size;
        fseek(fp, idx1_pos, SEEK_SET);
        char     idx1_ck[4] = {0};
        uint32_t idx1_size  = 0;
        bool has_idx1 = (fread(idx1_ck, 1, 4, fp) == 4 &&
                         memcmp(idx1_ck, "idx1", 4) == 0 &&
                         fread(&idx1_size, 4, 1, fp) == 1 &&
                         idx1_size >= 16);
        if (has_idx1) {
            s_vid_frame_offsets = heap_caps_malloc(s_vid_total_frames * sizeof(uint32_t),
                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (s_vid_frame_offsets != NULL) {
                uint32_t entry_count = idx1_size / 16u;
                uint32_t vi = 0;
                for (uint32_t i = 0; i < entry_count && vi < s_vid_total_frames; i++) {
                    avi_idx1_entry_t ent;
                    if (fread(&ent, 16, 1, fp) != 1) { break; }
                    if (memcmp(ent.ckid, "00dc", 4) == 0) {
                        s_vid_frame_offsets[vi++] =
                            (uint32_t)(AVI_MOVI_OFFSET + 8u) + ent.dw_offset;
                    }
                }
                ESP_LOGI(TAG, "[VID_DEC] idx1 loaded: %" PRIu32 " frames", vi);
            }
        } else {
            ESP_LOGW(TAG, "[VID_DEC] no idx1, seek disabled");
        }
    }

    /* 配置音频输出 */
    bsp_codec_set_fs((uint32_t)s_vid_audio_rate, AVI_AUDIO_BITS, I2S_SLOT_MODE_STEREO);
    bsp_codec_mute_set(false);
    bsp_codec_volume_set(s_vid_volume, NULL);
    pa_en(1);

    /* 创建音频 StreamBuffer（64KB ≈ 2s 缓冲，PSRAM） */
    s_vid_audio_buf = xStreamBufferCreateWithCaps(64 * 1024, 1,
                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_vid_audio_buf == NULL) {
        ESP_LOGE(TAG, "[VID_DEC] StreamBuffer alloc failed");
        goto _cleanup;
    }
    s_vid_audio_task = NULL;
    xTaskCreatePinnedToCore(_task_video_audio, "task_vid_aud",
                            4 * 1024, NULL, 6, &s_vid_audio_task, 0);

    /* 定位到 movi 首帧（AVI_MOVI_OFFSET + 12 = 324） */
    fseek(fp, (long)(AVI_MOVI_OFFSET + 12), SEEK_SET);
    s_vid_cur_frame = 0;
    s_vid_state     = CAMERA_VID_PLAYING;

    int32_t back_idx = s_vid_rgb_back_idx;
    uint32_t prog_throttle = 0;

    /* ---- 主解码循环 ---- */
    while (s_vid_state != CAMERA_VID_STOPPING) {
        if (s_vid_state == CAMERA_VID_PAUSED) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        /* Seek */
        if (s_vid_seek_req) {
            if (s_vid_frame_offsets != NULL) {
                uint32_t tgt = s_vid_seek_target;
                if (tgt >= s_vid_total_frames) { tgt = s_vid_total_frames - 1; }
                fseek(fp, (long)s_vid_frame_offsets[tgt], SEEK_SET);
                /* 不在此删除/重建 s_vid_audio_buf：音频任务可能正阻塞在
                   xStreamBufferReceive() 中，vStreamBufferDelete() 会损坏堆。
                   残余旧音频数据量微小，由音频任务自然消耗即可。 */
                s_vid_cur_frame = tgt;
                prog_throttle   = 0;  /* seek 后立即刷新一次进度条 */
            }
            s_vid_seek_req = false;
        }

        /* 读取 chunk 头（8 字节） */
        char     ckid[4];
        uint32_t ck_size = 0;
        if (fread(ckid, 1, 4, fp) != 4) { break; }
        if (fread(&ck_size, 4, 1, fp) != 1) { break; }

        if (memcmp(ckid, "00dc", 4) == 0) {
            /* ---- 视频帧 MJPEG 解码 ---- */
            if (ck_size == 0 || ck_size > 200u * 1024u) {
                fseek(fp, (long)(ck_size + (ck_size & 1u)), SEEK_CUR);
                s_vid_cur_frame++;
                continue;
            }
            uint8_t *jpg_buf = heap_caps_malloc(ck_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (jpg_buf == NULL) {
                fseek(fp, (long)(ck_size + (ck_size & 1u)), SEEK_CUR);
                s_vid_cur_frame++;
                continue;
            }
            if (fread(jpg_buf, 1, ck_size, fp) == ck_size) {
                if (ck_size & 1u) { fseek(fp, 1, SEEK_CUR); }
                esp_jpeg_image_cfg_t jpeg_cfg = {
                    .indata      = jpg_buf,
                    .indata_size = ck_size,
                    .outbuf      = s_vid_rgb_buf[back_idx],
                    .outbuf_size = CAMERA_PREVIEW_W * CAMERA_PREVIEW_H * 2,
                    .out_format  = JPEG_IMAGE_FORMAT_RGB565,
                    .out_scale   = JPEG_IMAGE_SCALE_0,
                    .flags       = { .swap_color_bytes = 1 },
                };
                esp_jpeg_image_output_t out_info = {0};
                if (esp_jpeg_decode(&jpeg_cfg, &out_info) == ESP_OK) {
                    /* 通知 View 新帧就绪，同时在同一把 LVGL 锁内更新进度条
                       （直接调用比 lv_async_call 更可靠，避免 heap 分配失败时静默丢失）*/
                    if (s_event_cb != NULL) {
                        lvgl_port_lock(0);
                        s_event_cb(CAMERA_EVT_VID_FRAME, s_vid_rgb_buf[back_idx]);
                        /* 每 6 帧（~0.4 s @ 15fps）刷新一次进度条 */
                        if (++prog_throttle >= 6 && s_vid_total_frames > 0) {
                            prog_throttle = 0;
                            uint32_t prog = (uint32_t)((uint64_t)s_vid_cur_frame * 1000u
                                                       / s_vid_total_frames);
                            s_event_cb(CAMERA_EVT_VID_PROGRESS, &prog);
                        }
                        lvgl_port_unlock();
                    }
                    back_idx = 1 - back_idx;
                }
            } else {
                if (ck_size & 1u) { fseek(fp, 1, SEEK_CUR); }
            }
            heap_caps_free(jpg_buf);
            s_vid_cur_frame++;

            /* 帧率控制 + 贪婪读取紧随的音频 chunk */
            uint32_t delay_ms = s_vid_usec_per_frame / 1000u;
            if (delay_ms < 5)   { delay_ms = 5; }
            if (delay_ms > 200) { delay_ms = 200; }
            TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(delay_ms);

            while (s_vid_state == CAMERA_VID_PLAYING) {
                char     nxt_id[4];
                uint32_t nxt_sz = 0;
                if (fread(nxt_id, 1, 4, fp) != 4) { s_vid_state = CAMERA_VID_STOPPING; break; }
                if (fread(&nxt_sz, 4, 1, fp) != 1) { s_vid_state = CAMERA_VID_STOPPING; break; }
                if (memcmp(nxt_id, "01wb", 4) == 0) {
                    uint32_t rem = nxt_sz;
                    uint8_t  abuf[512];
                    while (rem > 0 && s_vid_state == CAMERA_VID_PLAYING) {
                        uint32_t to_rd = (rem > sizeof(abuf)) ? (uint32_t)sizeof(abuf) : rem;
                        size_t rd = fread(abuf, 1, to_rd, fp);
                        if (rd == 0) { rem = 0; break; }
                        if (s_vid_audio_buf != NULL) {
                            xStreamBufferSend(s_vid_audio_buf, abuf, rd, pdMS_TO_TICKS(50));
                        }
                        rem -= (uint32_t)rd;
                    }
                    if (nxt_sz & 1u) { fseek(fp, 1, SEEK_CUR); }
                } else {
                    fseek(fp, -8, SEEK_CUR);
                    break;
                }
            }

            TickType_t now = xTaskGetTickCount();
            if (now < deadline) { vTaskDelay(deadline - now); }

        } else if (memcmp(ckid, "01wb", 4) == 0) {
            /* ---- 音频块 ---- */
            uint32_t remaining = ck_size;
            uint8_t  tmp[512];
            while (remaining > 0 && s_vid_state == CAMERA_VID_PLAYING) {
                uint32_t to_rd = (remaining > sizeof(tmp))
                                 ? (uint32_t)sizeof(tmp) : remaining;
                size_t rd = fread(tmp, 1, to_rd, fp);
                if (rd == 0) { break; }
                if (s_vid_audio_buf != NULL) {
                    xStreamBufferSend(s_vid_audio_buf, tmp, rd, pdMS_TO_TICKS(50));
                }
                remaining -= (uint32_t)rd;
            }
            if (remaining > 0) { fseek(fp, (long)remaining, SEEK_CUR); }
            if (ck_size & 1u)  { fseek(fp, 1, SEEK_CUR); }

        } else if (memcmp(ckid, "idx1", 4) == 0) {
            break;  /* movi 播完 */
        } else {
            fseek(fp, (long)(ck_size + (ck_size & 1u)), SEEK_CUR);
        }
    }

    if (fp != NULL) { fclose(fp); fp = NULL; }

_cleanup:
    s_vid_state = CAMERA_VID_STOPPING;

    /* 等待音频任务退出 */
    if (s_vid_audio_buf != NULL) {
        for (int32_t _w = 0; _w < 50 && s_vid_audio_task != NULL; _w++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        vStreamBufferDelete(s_vid_audio_buf);
        s_vid_audio_buf = NULL;
    }
    bsp_codec_mute_set(true);
    pa_en(0);

    if (s_vid_frame_offsets != NULL) {
        heap_caps_free(s_vid_frame_offsets);
        s_vid_frame_offsets = NULL;
    }

    s_vid_state        = CAMERA_VID_IDLE;
    s_vid_cur_frame    = 0;
    s_vid_total_frames = 0;
    s_view_task_running = false;

    _post_event(CAMERA_EVT_VID_STOPPED);
    ESP_LOGI(TAG, "[VID_DEC] exiting");
    s_vid_decode_task = NULL;
    vTaskDelete(NULL);
}

/* ================================================================
 *  摄像头预览任务（Core 1，优先级 5）
 * ================================================================ */

/**
 * @brief 摄像头预览主任务：帧采集 + 拍照/录制/预览/AI 四路逻辑。
 *
 * 每帧循环（轮询 esp_camera_fb_get）：
 *
 *   ① 拍照请求检测（录制中禁用，防止录制帧被意外替换）
 *      - s_capture_requested=true → _do_capture(frame) → 返回
 *
 *   ② 录制触发（三缓冲，帧率受控）
 *      - 按目标帧率（AVI_TARGET_FPS）计算间隔，用 Tick 差防漂移
 *      - xQueueReceive(free_queue, 0) 非阻塞取空闲槽
 *        成功 → memcpy → xQueueSend(ready_queue, 0) 非阻塞提交
 *        失败（写入任务来不及处理）→ 直接丢帧，不阻塞预览
 *      - 每秒派发 REC_TICK 事件（携带 elapsed_sec）
 *      - 5分钟超时自动停止（录制安全保护）
 *
 *   ③ 录制收尾检测（状态 = FINALIZING）
 *      - esp_camera_fb_return(frame) → _finalize_recording()
 *
 *   ④ 预览帧刷新 + AI 人脸识别叠加
 *      - memcpy(s_preview_buf, frame->buf)（复制，原始帧仍可用于拍照/录制）
 *      - AI 开启时（跳帧计数器控制 AI_SKIP_FRAMES=3）：
 *          计数器归零 → face_detect_run()（完整推理+绘框+缓存）
 *          计数器未归零 → face_detect_draw_last()（重绘缓存框，无推理）
 *      - lvgl_port_lock(0) + s_event_cb(PREVIEW_FRAME, s_preview_buf)
 *
 * 退出时清理：
 *   - 若仍在录制（用户按返回键），自动触发录制收尾
 *   - 释放三缓冲、视频双缓冲、帧偏移查找表的 PSRAM
 *   - face_detect_deinit() + esp_camera_deinit()
 */
static void _task_process_camera(void *arg)
{
    ESP_LOGI(TAG, "[PREVIEW] task started on core %d", xPortGetCoreID());

    while (s_preview_running) {
        camera_fb_t *frame = esp_camera_fb_get();
        if (frame == NULL) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        /* ① 拍照请求（录制中禁用）*/
        if (s_capture_requested && s_rec_state == CAMERA_REC_IDLE) {
            s_capture_requested = false;
            _do_capture(frame);
        }

        /* ② 录制帧触发（三缓冲非阻塞） */
        if (s_rec_state == CAMERA_REC_RECORDING && s_avi_fp != NULL) {
            uint32_t now = xTaskGetTickCount();
            if ((now - s_last_rec_tick) >= pdMS_TO_TICKS(1000u / AVI_TARGET_FPS)) {
                s_last_rec_tick += pdMS_TO_TICKS(1000u / AVI_TARGET_FPS);
                /* 防漂移 */
                if ((int32_t)(now - s_last_rec_tick) >
                    (int32_t)pdMS_TO_TICKS(1000u / AVI_TARGET_FPS + 25u)) {
                    s_last_rec_tick = now - pdMS_TO_TICKS(1000u / AVI_TARGET_FPS);
                }
                uint8_t buf_idx;
                if (s_rec_free_queue != NULL &&
                    xQueueReceive(s_rec_free_queue, &buf_idx, 0) == pdTRUE) {
                    memcpy(s_rec_bufs[buf_idx], frame->buf,
                           (size_t)(CAMERA_PREVIEW_W * CAMERA_PREVIEW_H * 2));
                    xQueueSend(s_rec_ready_queue, &buf_idx, 0);
                }

                /* 每秒投递录制计时事件 */
                uint32_t elapsed_s = (xTaskGetTickCount() - s_rec_start_tick)
                                     / configTICK_RATE_HZ;
                _post_rec_tick(elapsed_s);

                /* 5 分钟超时保护 */
                if (elapsed_s >= 300u && s_rec_state == CAMERA_REC_RECORDING) {
                    ESP_LOGI(TAG, "[PREVIEW] recording timeout, auto-stop");
                    s_rec_state = CAMERA_REC_FINALIZING;
                }
            }
        }

        /* ③ 录制收尾 */
        if (s_rec_state == CAMERA_REC_FINALIZING) {
            esp_camera_fb_return(frame);
            _finalize_recording();
            /* _finalize_recording 内部重置 s_rec_state = CAMERA_REC_IDLE */
            continue;
        }

        /* ④ 预览帧刷新 */
        if (s_preview_buf != NULL) {
            /* 先将原始帧复制到预览缓冲区（拍照/录制均使用 frame->buf，此后不再访问）*/
            memcpy(s_preview_buf, frame->buf,
                   (size_t)(CAMERA_PREVIEW_W * CAMERA_PREVIEW_H * 2));
            esp_camera_fb_return(frame);

            /* 人脸识别叠加：仅修改 s_preview_buf，不影响拍照/录制路径 */
            if (s_face_detect_enabled) {
                s_ai_frame_counter++;
                if (s_ai_frame_counter >= AI_SKIP_FRAMES) {
                    s_ai_frame_counter = 0;
                    /* 完整推理：结果同时缓存并绘制 */
                    face_detect_run((uint16_t *)s_preview_buf,
                                    CAMERA_PREVIEW_W, CAMERA_PREVIEW_H);
                } else {
                    /* 跳帧期间：重绘上次缓存的识别框，保持框持续可见 */
                    face_detect_draw_last((uint16_t *)s_preview_buf,
                                         CAMERA_PREVIEW_W, CAMERA_PREVIEW_H);
                }
            }

            if (s_event_cb != NULL) {
                /* 直接调用（LVGL 任务与本任务不同，需加锁；
                   若性能允许可改用 lv_async_call 避免持锁） */
                lvgl_port_lock(0);
                s_img_camera_dsc.data = s_preview_buf;
                s_event_cb(CAMERA_EVT_PREVIEW_FRAME, s_preview_buf);
                lvgl_port_unlock();
            }
        } else {
            esp_camera_fb_return(frame);
        }
    }

    /* ---- 任务退出时的清理 ---- */
    ESP_LOGI(TAG, "[PREVIEW] exiting (s_preview_running=false)");

    /* 如果退出时仍在录制（用户按返回键） */
    if (s_rec_state == CAMERA_REC_RECORDING ||
        s_rec_state == CAMERA_REC_FINALIZING) {
        s_rec_state = CAMERA_REC_FINALIZING;
        _finalize_recording();
    }

    /* 通知视频播放任务停止 */
    if (s_vid_state == CAMERA_VID_PLAYING || s_vid_state == CAMERA_VID_PAUSED) {
        s_vid_state = CAMERA_VID_STOPPING;
    }
    while (s_view_task_running) { vTaskDelay(pdMS_TO_TICKS(50)); }

    /* 释放预览缓冲和录制帧缓冲（由 ctrl 层管理） */
    /* 注：s_preview_buf 由 View 层传入，不在此释放 */
    for (int32_t i = 0; i < REC_BUF_COUNT; i++) {
        if (s_rec_bufs[i] != NULL) {
            heap_caps_free(s_rec_bufs[i]);
            s_rec_bufs[i] = NULL;
        }
    }
    for (int32_t i = 0; i < 2; i++) {
        if (s_vid_rgb_buf[i] != NULL) {
            heap_caps_free(s_vid_rgb_buf[i]);
            s_vid_rgb_buf[i] = NULL;
        }
    }
    if (s_vid_frame_offsets != NULL) {
        heap_caps_free(s_vid_frame_offsets);
        s_vid_frame_offsets = NULL;
    }

    face_detect_deinit();
    esp_camera_deinit();
    dvp_pwdn(1);

    vTaskDelete(NULL);
}

/* ================================================================
 *  公共 API 实现
 * ================================================================ */

/**
 * @brief 初始化摄像头控制层。
 *
 * 分配所有静态缓冲区（PSRAM）：
 *   - s_rec_bufs[3]：三个录制帧缓冲，每个 320×240×2 = 153600 字节
 *   - s_vid_rgb_buf[2]：视频播放双缓冲，同样大小
 *
 * 初始化图像描述符（供 View 层 lv_imgbtn/lv_img 使用）。
 * 初始化 SD 卡照片/视频计数器（用于生成唯一文件名）。
 * 调用 face_detect_init() 预分配检测器（不执行推理）。
 *
 * @param event_cb View 层事件回调，不得为 NULL
 * @return ESP_OK / ESP_ERR_NO_MEM
 */
esp_err_t camera_ctrl_init(camera_event_cb_t event_cb)
{
    if (event_cb == NULL) { return ESP_ERR_INVALID_ARG; }
    s_event_cb = event_cb;

    /* 分配三个录制帧缓冲（PSRAM） */
    for (int32_t i = 0; i < REC_BUF_COUNT; i++) {
        if (s_rec_bufs[i] == NULL) {
            s_rec_bufs[i] = heap_caps_malloc(
                (size_t)(CAMERA_PREVIEW_W * CAMERA_PREVIEW_H * 2),
                MALLOC_CAP_SPIRAM);
            if (s_rec_bufs[i] == NULL) {
                ESP_LOGE(TAG, "s_rec_bufs[%" PRId32 "] alloc failed", (int32_t)i);
                return ESP_ERR_NO_MEM;
            }
        }
    }

    /* 分配视频解码双缓冲 */
    for (int32_t i = 0; i < 2; i++) {
        if (s_vid_rgb_buf[i] == NULL) {
            s_vid_rgb_buf[i] = heap_caps_malloc(
                (size_t)(CAMERA_PREVIEW_W * CAMERA_PREVIEW_H * 2),
                MALLOC_CAP_SPIRAM);
            if (s_vid_rgb_buf[i] == NULL) {
                ESP_LOGE(TAG, "s_vid_rgb_buf[%" PRId32 "] alloc failed", (int32_t)i);
                return ESP_ERR_NO_MEM;
            }
        }
    }

    /* 初始化图像描述符 */
    s_img_camera_dsc.header.cf          = LV_IMG_CF_TRUE_COLOR;
    s_img_camera_dsc.header.always_zero = 0;
    s_img_camera_dsc.header.reserved    = 0;
    s_img_camera_dsc.header.w           = CAMERA_PREVIEW_W;
    s_img_camera_dsc.header.h           = CAMERA_PREVIEW_H;
    s_img_camera_dsc.data_size          = (uint32_t)(CAMERA_PREVIEW_W * CAMERA_PREVIEW_H * 2);
    s_img_camera_dsc.data               = NULL;

    /* 初始化计数器 */
    if (sdcard_service_ensure_mounted() == ESP_OK) {
        sdcard_service_init_photo_counter(&s_photo_counter);
        sdcard_service_init_video_counter(&s_video_counter);
    } else {
        s_photo_counter = 0;
        s_video_counter = 0;
    }

    s_capture_requested  = false;
    s_rec_state          = CAMERA_REC_IDLE;
    s_avi_fp             = NULL;
    s_vid_state          = CAMERA_VID_IDLE;
    s_view_task_running  = false;
    s_preview_running    = false;
    s_face_detect_enabled = false;
    s_ai_frame_counter   = 0;

    /* 初始化人脸检测服务（仅分配检测器对象，不执行推理）*/
    face_detect_init();

    ESP_LOGI(TAG, "camera_ctrl_init OK");
    return ESP_OK;
}

void camera_ctrl_face_detect_enable(bool enable)
{
    s_face_detect_enabled = enable;
    s_ai_frame_counter    = 0;  /* 重置计数器：开启后立即检测第一帧 */
    if (!enable) {
        face_detect_clear_last();  /* 清除缓存结果，避免关闭后残留显示 */
    }
    ESP_LOGI(TAG, "face detect %s", enable ? "ON" : "OFF");
}

bool camera_ctrl_face_detect_is_enabled(void)
{
    return s_face_detect_enabled;
}

void camera_ctrl_preview_start(uint8_t *preview_buf)
{
    s_preview_buf     = preview_buf;
    s_preview_running = true;
    bsp_camera_init();
    xTaskCreatePinnedToCore(_task_process_camera, "task_preview",
                            6 * 1024, NULL, 5, NULL, 1);
}

void camera_ctrl_preview_stop(void)
{
    s_preview_running = false;
    /* 任务检测到 s_preview_running=false 后自行退出并 deinit */
}

void camera_ctrl_capture_request(void)
{
    if (!s_capture_requested) {
        s_capture_requested = true;
    }
}

esp_err_t camera_ctrl_rec_start(void)
{
    if (s_rec_state != CAMERA_REC_IDLE) { return ESP_ERR_INVALID_STATE; }

    if (sdcard_service_ensure_mounted() != ESP_OK) {
        _post_event(CAMERA_EVT_NO_SDCARD);
        return ESP_FAIL;
    }
    if (sdcard_service_ensure_picture_dir() != ESP_OK) {
        return ESP_FAIL;
    }
    if (s_video_counter == 0) {
        sdcard_service_init_video_counter(&s_video_counter);
    }

    /* 生成唯一文件路径 */
    char filepath[64];
    struct stat st;
    do {
        s_video_counter++;
        snprintf(filepath, sizeof(filepath),
                 SDCARD_PICTURE_DIR "/video_%03" PRId32 ".avi", s_video_counter);
    } while (stat(filepath, &st) == 0);

    FILE *fp = fopen(filepath, "wb");
    if (fp == NULL) {
        ESP_LOGE(TAG, "Cannot create video: %s", filepath);
        s_video_counter--;
        return ESP_FAIL;
    }

    /* 写 AVI 文件头 */
    avi_service_open(&s_avi_ctx, fp, CAMERA_PREVIEW_W, CAMERA_PREVIEW_H);
    fflush(fp);
    s_avi_fp = fp;

    s_rec_audio_samples = 0;
    s_dbg_audio_ok      = 0;
    s_dbg_audio_fail    = 0;
    s_rec_start_tick    = xTaskGetTickCount();
    s_last_rec_tick     = s_rec_start_tick;
    s_rec_state         = CAMERA_REC_RECORDING;  /* 必须在音频任务创建前设置 */

    /* 创建音频 StreamBuffer + 音频采集任务
     * 用 PSRAM 分配：DRAM 碎片化后连续块不足 32 KB，默认分配会失败 */
    s_audio_stream_buf = xStreamBufferCreateWithCaps(AVI_AUDIO_BUF_SIZE, 1,
                                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_audio_stream_buf == NULL) {
        ESP_LOGE(TAG, "StreamBuffer alloc failed, abort recording");
        fclose(s_avi_fp);
        s_avi_fp    = NULL;
        s_rec_state = CAMERA_REC_IDLE;
        return ESP_ERR_NO_MEM;
    }
    s_audio_task = NULL;
    xTaskCreatePinnedToCore(_task_audio_record, "task_audio_rec",
                            4 * 1024, NULL, 6, &s_audio_task, 0);

    /* 创建三缓冲队列 + 写入任务 */
    s_rec_ready_queue = xQueueCreate(REC_BUF_COUNT + 1, sizeof(uint8_t));
    s_rec_free_queue  = xQueueCreate(REC_BUF_COUNT,     sizeof(uint8_t));
    for (uint8_t i = 0; i < REC_BUF_COUNT; i++) {
        xQueueSend(s_rec_free_queue, &i, 0);
    }
    s_write_task = NULL;
    xTaskCreatePinnedToCore(_task_record_write, "task_rec_write",
                            12 * 1024, NULL, 4, &s_write_task, 1);

    _post_event(CAMERA_EVT_REC_STARTED);
    ESP_LOGI(TAG, "Recording started: %s", filepath);
    return ESP_OK;
}

void camera_ctrl_rec_stop_request(void)
{
    if (s_rec_state == CAMERA_REC_RECORDING) {
        s_rec_state = CAMERA_REC_FINALIZING;
        ESP_LOGI(TAG, "Stop recording requested");
    }
}

camera_rec_state_t camera_ctrl_rec_get_state(void)
{
    return s_rec_state;
}

void camera_ctrl_vid_play(const char *filepath)
{
    if (s_view_task_running) { return; }

    strncpy(s_vid_filepath, filepath, sizeof(s_vid_filepath) - 1);
    s_vid_filepath[sizeof(s_vid_filepath) - 1] = '\0';

    s_vid_state            = CAMERA_VID_IDLE;
    s_vid_cur_frame        = 0;
    s_vid_total_frames     = 0;
    s_vid_seek_req         = false;
    s_vid_rgb_back_idx     = 0;
    s_view_task_running    = true;

    xTaskCreatePinnedToCore(_task_video_decode, "task_vid_dec",
                            14 * 1024, NULL, 5, &s_vid_decode_task, 1);
}

void camera_ctrl_vid_stop_request(void)
{
    s_vid_state = CAMERA_VID_STOPPING;
}

void camera_ctrl_vid_seek(uint32_t frame_index)
{
    s_vid_seek_target = frame_index;
    s_vid_seek_req    = true;
}

uint32_t camera_ctrl_vid_get_total_frames(void)
{
    return s_vid_total_frames;
}

void camera_ctrl_vid_set_volume(uint8_t volume)
{
    s_vid_volume = volume;
    bsp_codec_volume_set(volume, NULL);
}

uint8_t camera_ctrl_vid_get_volume(void)
{
    return s_vid_volume;
}
