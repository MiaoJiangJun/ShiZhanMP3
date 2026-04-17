/**
 * @file camera_ctrl.h
 * @brief 摄像头控制层公共接口
 *
 * 定义摄像头模块的操作 API 与事件回调类型。
 * View 层通过本头文件发起操作（同步调用），ctrl 层完成后通过
 * 已注册的事件回调（在 LVGL 上下文中执行）通知 View 刷新 UI。
 *
 * ## 模块整体架构
 * ```
 * ┌──────────────────────────────────────────────────────────────┐
 * │                    camera_ctrl 多任务架构                    │
 * ├────────────────────────┬─────────────────────────────────────┤
 * │     预览/拍照/录制      │          视频播放                    │
 * │                        │                                     │
 * │ task_process_camera     │  _task_video_decode (Core-1, P5)   │
 * │   (Core-1, P5)         │   └─ MJPEG 解码 → s_vid_rgb_buf    │
 * │   ├─ 拍照请求处理       │      + 音频推入 s_vid_audio_buf     │
 * │   ├─ 录制触发(三缓冲)   │                                     │
 * │   └─ 预览帧 + AI叠加    │  _task_video_audio (Core-0, P6)   │
 * │                        │   └─ StreamBuffer → I2S 输出       │
 * │ _task_audio_record      │                                     │
 * │   (Core-0, P6)         │                                     │
 * │   └─ 4ch→2ch + Stream  │                                     │
 * │                        │                                     │
 * │ _task_record_write      │                                     │
 * │   (Core-1, P4)         │                                     │
 * │   └─ Queue → JPEG → AVI│                                     │
 * └────────────────────────┴─────────────────────────────────────┘
 * ```
 *
 * ## 事件回调执行上下文
 * `camera_event_cb_t` 通过 `lv_async_call()` 投入 LVGL 任务队列执行，
 * 调用时已持有 LVGL 锁，可直接操作任意 LVGL 控件。
 *
 * ## 三缓冲录制原理（简要）
 * 预览任务从 `s_rec_free_queue` 取空闲缓冲 → memcpy 原始帧 →
 * 推入 `s_rec_ready_queue`。写入任务从队列取出 → JPEG 压缩 →
 * 写入 AVI → 归还到 free_queue。队列满时丢弃当前帧（无阻塞），
 * 确保预览帧率不受磁盘写入速度影响。
 *
 * 依赖层级：ctrl → service → bsp（单向，不得反向依赖 lvgl）
 *
 * @author Team
 * @date 2026-04-09
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "esp_camera.h"

/* ================================================================
 *  摄像头预览分辨率（固定为 320×240 RGB565）
 * ================================================================ */
#define CAMERA_PREVIEW_W   320
#define CAMERA_PREVIEW_H   240

/* ================================================================
 *  录制状态枚举
 * ================================================================ */
typedef enum {
    CAMERA_REC_IDLE,        /**< 空闲（未录制）*/
    CAMERA_REC_RECORDING,   /**< 正在录制 */
    CAMERA_REC_FINALIZING   /**< 正在写文件结尾（停止过渡态）*/
} camera_rec_state_t;

/* ================================================================
 *  播放状态枚举
 * ================================================================ */
typedef enum {
    CAMERA_VID_IDLE,        /**< 播放器空闲 */
    CAMERA_VID_PLAYING,     /**< 正在播放 */
    CAMERA_VID_PAUSED,      /**< 暂停 */
    CAMERA_VID_STOPPING     /**< 正在停止（过渡态）*/
} camera_vid_state_t;

/* ================================================================
 *  事件类型：ctrl 完成异步操作后通知 View 刷新用
 * ================================================================ */
typedef enum {
    CAMERA_EVT_CAPTURE_OK,      /**< 拍照成功，参数：filename（char*）*/
    CAMERA_EVT_CAPTURE_FAIL,    /**< 拍照失败，参数：NULL */
    CAMERA_EVT_NO_SDCARD,       /**< 未检测到 SD 卡，参数：NULL */
    CAMERA_EVT_REC_STARTED,     /**< 录制开始，参数：NULL */
    CAMERA_EVT_REC_STOPPED,     /**< 录制结束（文件已保存），参数：NULL */
    CAMERA_EVT_REC_TICK,        /**< 录制计时 tick，参数：elapsed_sec（uint32_t*）*/
    CAMERA_EVT_PREVIEW_FRAME,   /**< 摄像头预览帧就绪，参数：rgb565 像素指针（uint8_t*）*/
    CAMERA_EVT_VID_FRAME,       /**< 解码视频帧就绪，参数：rgb565 像素指针（uint8_t*）*/
    CAMERA_EVT_VID_PROGRESS,    /**< 播放进度更新，参数：progress 0-1000（uint32_t*）*/
    CAMERA_EVT_VID_STOPPED,     /**< 视频播放结束，参数：NULL */
} camera_event_t;

/**
 * @brief View 层注册的事件回调函数类型
 *
 * @note 该回调由 ctrl 层通过 lv_async_call() 派发，运行在 LVGL 任务上下文，
 *       可安全操作 LVGL 控件，无需额外加锁。
 *
 * @param event  事件类型
 * @param param  事件参数指针（生命期仅在回调内有效，回调返回后由 ctrl 层释放）
 */
typedef void (*camera_event_cb_t)(camera_event_t event, void *param);

/* ================================================================
 *  生命周期 API
 * ================================================================ */

/**
 * @brief 初始化摄像头控制层，分配预览/录制所需的静态缓冲区
 *
 * @param event_cb View 层注册的事件回调，不得为 NULL
 * @return ESP_OK / ESP_ERR_NO_MEM
 */
esp_err_t camera_ctrl_init(camera_event_cb_t event_cb);

/**
 * @brief 启动摄像头预览任务（开始捕获帧并投影到预览缓冲区）
 *
 * @param preview_buf 由 View 层提供的 RGB565 预览帧缓冲（大小需 ≥ 320×240×2）
 */
void camera_ctrl_preview_start(uint8_t *preview_buf);

/**
 * @brief 停止摄像头预览任务
 */
void camera_ctrl_preview_stop(void);

/* ================================================================
 *  拍照 API
 * ================================================================ */

/**
 * @brief 发出拍照请求（非阻塞）
 *
 * 调用后预览任务在下一帧时触发保存流程，完成后通过
 * CAMERA_EVT_CAPTURE_OK 或 CAMERA_EVT_CAPTURE_FAIL 通知 View。
 */
void camera_ctrl_capture_request(void);

/* ================================================================
 *  录制 API
 * ================================================================ */

/**
 * @brief 开始录制（非阻塞）
 *
 * 依次完成：SD 卡挂载检查 → 文件创建 → 启动音频/写入任务。
 * 成功后发送 CAMERA_EVT_REC_STARTED。
 *
 * @return ESP_OK / ESP_FAIL（SD 卡未就绪等）
 */
esp_err_t camera_ctrl_rec_start(void);

/**
 * @brief 请求停止录制（非阻塞）
 *
 * 将录制状态置为 FINALIZING，由写入任务检测后完成文件收尾，
 * 收尾完成后发送 CAMERA_EVT_REC_STOPPED。
 */
void camera_ctrl_rec_stop_request(void);

/**
 * @brief 获取当前录制状态（线程安全的只读访问）
 */
camera_rec_state_t camera_ctrl_rec_get_state(void);

/* ================================================================
 *  视频播放 API
 * ================================================================ */

/**
 * @brief 启动视频播放任务
 *
 * @param filepath AVI 文件路径（以 "/sdcard/" 为前缀的绝对路径）
 */
void camera_ctrl_vid_play(const char *filepath);

/**
 * @brief 请求停止视频播放（非阻塞）
 */
void camera_ctrl_vid_stop_request(void);

/**
 * @brief 请求 seek 到指定帧（非阻塞）
 *
 * @param frame_index 目标帧序号（0 起始，超出范围时钳至末帧）
 */
void camera_ctrl_vid_seek(uint32_t frame_index);

/**
 * @brief 获取当前视频总帧数
 */
uint32_t camera_ctrl_vid_get_total_frames(void);

/**
 * @brief 设置视频播放音量（0-100）
 */
void camera_ctrl_vid_set_volume(uint8_t volume);

/**
 * @brief 获取当前视频播放音量
 */
uint8_t camera_ctrl_vid_get_volume(void);

/* ================================================================
 *  人脸识别 API
 * ================================================================ */

/**
 * @brief 运行时开启或关闭人脸识别叠加框。
 *
 * 开启时：预览帧在复制到 s_preview_buf 后执行 AI 推理，
 *         识别框原地绘制在预览缓冲区上，拍照/录制路径不受影响。
 * 关闭时：跳过 AI 推理，下一帧立即显示无标注的干净画面（无残影）。
 *
 * @param[in] enable true = 开启，false = 关闭
 */
void camera_ctrl_face_detect_enable(bool enable);

/**
 * @brief 返回人脸识别当前是否已开启。
 */
bool camera_ctrl_face_detect_is_enabled(void);
