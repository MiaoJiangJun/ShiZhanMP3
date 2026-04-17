/**
 * @file view_camera.c
 * @brief 摄像头视图层实现（OV2640 + LVGL + PSRAM 双缓冲预览）
 *
 * ─────────────────────────────────────────────────────────────────
 * 【系统架构】
 *
 *   摄像头任务（camera_ctrl）在 Core1 上运行，采集 JPEG 帧后：
 *     1. 在 ctrl 内部解码为 RGB565 到 s_preview_buf（PSRAM，~150KB）
 *     2. 通过 _camera_event_handler（CAMERA_EVT_PREVIEW_FRAME）通知 View
 *     3. View 在 LVGL 上下文中调用 lv_img_set_src 更新屏幕
 *
 *   s_preview_dsc.data 始终指向 s_preview_buf，只需更新指针本身
 *   （实际上每帧原地解码到同一块 PSRAM），LVGL 刷新时直接读取。
 *
 * 【预览缓冲 PSRAM 原因】
 *   320×240×2（RGB565）= 153600 字节 ≈ 150 KB。
 *   ESP32-S3 DRAM 堆剩余约 200~300KB，若各模块都从 DRAM 分配大缓冲
 *   则容易 OOM，因此预览缓冲强制从 PSRAM（MALLOC_CAP_SPIRAM）申请。
 *
 * 【JPEG 解码（照片查看器）】
 *   用 espressif__esp_jpeg 组件硬件解码 JPEG，在独立 FreeRTOS 任务中执行：
 *     _task_view_photo → esp_jpeg_decode → lv_img_create（LVGL 上下文）
 *   之所以用独立任务：JPEG 文件可能达到数百 KB，fread + 解码耗时数十到数百 ms，
 *   在 LVGL 任务中同步执行会冻结 UI。
 *
 * 【录制状态机】
 *   CAMERA_REC_IDLE → CAMERA_REC_RECORDING → CAMERA_REC_IDLE
 *   UI 响应：
 *     IDLE：录制按钮灰色 + VIDEO 图标，快门按钮可用
 *     RECORDING：录制按钮红色 + STOP 图标，快门按钮禁用，REC 计时标签显示
 *   停止时按钮先 DISABLED 防止重复触发，等 CAMERA_EVT_REC_STOPPED 解禁。
 *
 * ─────────────────────────────────────────────────────────────────
 * @author Team
 * @date 2026-04-09
 */

#include "view_camera.h"
#include "view_common.h"
#include "../ctrl/camera_ctrl.h"
#include "app_ui_common.h"
#include "esp_log.h"
#include "lvgl.h"
#include "esp_lvgl_port.h"
#include "jpeg_decoder.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>
#include <inttypes.h>

/* ================================================================
 *  模块 TAG
 * ================================================================ */
static const char *TAG = "view_camera";

/* ================================================================
 *  外部符号声明
 * ================================================================ */
LV_FONT_DECLARE(font_alipuhui20);

/* ================================================================
 *  视图层静态控件持有（s_ 前缀）
 *
 *  所有控件指针在进入/退出摄像头应用时被明确设为 NULL。
 *  _camera_event_handler 对所有指针判 NULL，保证即使 UI 已被
 *  销毁、ctrl 仍有异步事件传来也不会崩溃。
 * ================================================================ */

/** 顶层容器（整个摄像头 UI 根对象），等同 icon_in_obj */
static lv_obj_t *s_root_obj       = NULL;

/* ——— 预览区 ——— */
/**
 * s_img_preview：全屏 lv_img 对象，每帧通过 lv_img_set_src 刷新。
 * s_preview_dsc：LVGL 图像描述符，header 只初始化一次，data 每帧更新。
 * s_preview_buf：PSRAM 缓冲（camera_ctrl 在此原地 JPEG 解码），~150KB。
 */
static lv_obj_t    *s_img_preview  = NULL;
static lv_img_dsc_t s_preview_dsc;
static uint8_t     *s_preview_buf  = NULL;  /**< PSRAM 预览缓冲，由 camera_ctrl 填充 */

/* ——— 控件 ——— */
static lv_obj_t *s_lbl_rec_status    = NULL;  /**< "● REC HH:MM:SS" 计时标签（右上角，录制时可见）*/
static lv_obj_t *s_lbl_cam_status    = NULL;  /**< 拍照结果提示（如"已保存 001.jpg"，2s后清空）*/
static lv_obj_t *s_btn_record        = NULL;  /**< 录制按钮（深红色圆形）*/
static lv_obj_t *s_lbl_rec_icon      = NULL;  /**< 录制按钮图标（VIDEO→STOP 切换）*/
static lv_obj_t *s_btn_shutter       = NULL;  /**< 快门按钮（白色圆形，录制时禁用）*/
static lv_obj_t *s_album_obj         = NULL;  /**< 相册全屏浮层（打开时叠加在预览之上）*/
static lv_obj_t *s_btn_face_detect   = NULL;  /**< 人脸识别开关（右上角，绿=开/灰=关）*/

/* ——— 照片查看器 ——— */
/**
 * s_photo_viewer：独立全屏容器（叠加在 lv_scr_act），显示解码后的 JPEG。
 * s_photo_rgb_buf：PSRAM RGB565 解码输出缓冲（320×240×2），关闭查看器时 free。
 * s_photo_img_dsc：照片 LVGL 图像描述符（w/h 由 esp_jpeg_decode 输出决定）。
 * s_photo_path：待打开照片路径（字符串），在 _task_view_photo 任务中使用。
 */
static lv_obj_t    *s_photo_viewer    = NULL;
static uint8_t     *s_photo_rgb_buf   = NULL;
static lv_img_dsc_t s_photo_img_dsc;
static char         s_photo_path[64];

/* ——— 视频播放器 ——— */
/**
 * s_vid_viewer：视频播放全屏容器（同样叠加在 lv_scr_act）。
 * s_vid_img：视频帧显示的 lv_img 对象（每帧由 CAMERA_EVT_VID_FRAME 更新）。
 * s_vid_img_dsc：视频帧图像描述符（data 指向 camera_ctrl 的解码输出缓冲）。
 * s_vid_slider：进度条（0..1000），CAMERA_EVT_VID_PROGRESS 更新它。
 * s_vid_vol_popup：临时音量提示标签（调音后短暂显示）。
 */
static lv_obj_t    *s_vid_viewer    = NULL;
static lv_obj_t    *s_vid_img       = NULL;
static lv_img_dsc_t s_vid_img_dsc;
static lv_obj_t    *s_vid_slider    = NULL;
static lv_obj_t    *s_vid_vol_popup = NULL;

/** 拍照提示自动清除定时器（2000ms 后清空 s_lbl_cam_status 文本）*/
static lv_timer_t *s_cam_status_timer = NULL;

/* ================================================================
 *  前向声明（内部函数之间相互调用）
 *
 *  _camera_event_handler 在 camera_ctrl_init 时注册，是 View 层与
 *  Controller 层的唯一接口，由 camera_ctrl 保证在 LVGL 上下文中调用。
 * ================================================================ */
static void _camera_event_handler(camera_event_t event, void *param);

/* ================================================================
 *  内部辅助函数
 * ================================================================ */

/**
 * @brief 无 SD 卡弹出框的"确认"按钮回调：删除弹出框本身
 *
 * lv_event_get_user_data 传入的是 popup 对象指针（在创建按钮时传入）。
 */
static void _popup_confirm_cb(lv_event_t *e)
{
    lv_obj_t *popup = (lv_obj_t *)lv_event_get_user_data(e);
    lv_obj_del(popup);
}

/**
 * @brief 显示"未插入内存卡"弹出框（快门/录制时若无 SD 卡则调用）
 *
 * 弹出框叠加在 s_root_obj 之上（不阻断预览，仅提示）。
 * 使用深色半透明背景（#333333），符合摄像头应用风格。
 */
static void _show_no_sdcard_popup(void)
{
    if (s_root_obj == NULL) { return; }
    lv_obj_t *popup = lv_obj_create(s_root_obj);
    lv_obj_set_size(popup, 240, 120);
    lv_obj_align(popup, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(popup, 10, 0);
    lv_obj_set_style_bg_color(popup, lv_color_hex(0x333333), 0);
    lv_obj_set_style_border_width(popup, 0, 0);
    lv_obj_set_style_pad_all(popup, 10, 0);

    lv_obj_t *lbl = lv_label_create(popup);
    lv_label_set_text(lbl, "未插入内存卡\n请先插入 SD 卡");
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(lbl, &font_alipuhui20, 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 0);

    lv_obj_t *btn_ok = lv_btn_create(popup);
    lv_obj_set_size(btn_ok, 80, 32);
    lv_obj_align(btn_ok, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(btn_ok, lv_color_hex(0x0078d7), 0);
    lv_obj_set_style_border_width(btn_ok, 0, 0);
    /* 将 popup 指针通过 user_data 传给按钮回调，避免使用全局变量 */
    lv_obj_add_event_cb(btn_ok, _popup_confirm_cb, LV_EVENT_CLICKED, popup);

    lv_obj_t *lbl_ok = lv_label_create(btn_ok);
    lv_label_set_text(lbl_ok, "确认");
    lv_obj_set_style_text_color(lbl_ok, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(lbl_ok, &font_alipuhui20, 0);
    lv_obj_align(lbl_ok, LV_ALIGN_CENTER, 0, 0);
}

/**
 * @brief 拍照状态标签自动清除定时器回调（2000ms 后触发）
 *
 * 清空拍照结果提示文字并自删（lv_timer_del(s_cam_status_timer)）。
 * 使用 lv_timer_del 而非 lv_timer_pause，是因为此定时器仅需触发一次。
 */
static void _cam_status_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (s_lbl_cam_status != NULL) {
        lv_label_set_text(s_lbl_cam_status, "");
    }
    lv_timer_del(s_cam_status_timer);
    s_cam_status_timer = NULL;
}

/* ================================================================
 *  LVGL 按钮回调
 *
 *  所有回调运行在 LVGL 任务上下文，可直接操作 LVGL 控件。
 *  向 camera_ctrl 发出请求（非阻塞），实际 I/O 由 camera_ctrl 任务执行。
 * ================================================================ */

/**
 * @brief 快门按钮回调：向 ctrl 发出拍照请求（非阻塞）
 *
 * camera_ctrl_capture_request 将拍照事件放入 ctrl 任务队列，
 * 真正的 JPEG 保存在 ctrl 任务（Core1）中执行，不阻塞 UI。
 */
static void _btn_shutter_cb(lv_event_t *e)
{
    (void)e;
    camera_ctrl_capture_request();
}

/**
 * @brief 录制按钮回调：启动或停止视频录制
 *
 * 状态机：
 *   CAMERA_REC_IDLE      → camera_ctrl_rec_start()      → RECORDING
 *   CAMERA_REC_RECORDING → camera_ctrl_rec_stop_request() → 按钮先 DISABLED
 *                          等 CAMERA_EVT_REC_STOPPED 后 UI 恢复 IDLE 状态
 *
 * 停止时先禁用按钮（LV_STATE_DISABLED），防止用户快速双击导致重复停止请求。
 */
static void _btn_record_cb(lv_event_t *e)
{
    (void)e;
    camera_rec_state_t state = camera_ctrl_rec_get_state();
    if (state == CAMERA_REC_IDLE) {
        camera_ctrl_rec_start();
    } else if (state == CAMERA_REC_RECORDING) {
        /* 禁用按钮防止重复触发，等待 CAMERA_EVT_REC_STOPPED 解禁 */
        if (s_btn_record != NULL) {
            lv_obj_add_state(s_btn_record, LV_STATE_DISABLED);
        }
        camera_ctrl_rec_stop_request();
    }
}

/**
 * @brief 返回主界面按钮回调：安全地停止摄像头并销毁所有 UI
 *
 * 执行顺序（顺序不可颠倒）：
 *   1. 若录制中，先请求停止（否则文件句柄未关会损坏录像文件）
 *   2. camera_ctrl_preview_stop() → 停止 OV2640 DMA 传输，camera 任务退出
 *   3. 清零所有控件指针（在 LVGL 上下文中是原子性的，camera 任务此时未运行）
 *   4. lv_obj_del(s_root_obj) → 级联删除所有子控件
 *   5. 清零全局状态（icon_in_obj=NULL, icon_flag=0）
 *
 * "先清零再删除"的原因：
 *   camera 任务可能在 camera_ctrl_preview_stop 返回后才真正退出，
 *   若有延迟事件仍到达 _camera_event_handler，NULL 检查会跳过，不会崩溃。
 */
static void _btn_camback_cb(lv_event_t *e)
{
    (void)e;
    /* 如果正在录制，先请求停止 */
    if (camera_ctrl_rec_get_state() == CAMERA_REC_RECORDING) {
        camera_ctrl_rec_stop_request();
    }
    /* 通知 ctrl 停止预览（camera 任务停止投递帧事件）*/
    camera_ctrl_preview_stop();
    /*
     * 先将所有 UI 子对象指针清零，再删除根对象。
     * 摄像头任务在回调 _camera_event_handler 前会先获取 LVGL 锁，
     * 而此处执行时已在 LVGL 上下文中（持有锁），所以清零操作是线程安全的。
     * 回调函数对每个指针都有 NULL 判断，清零后不会再访问已释放的 LVGL 对象。
     */
    s_img_preview        = NULL;
    s_lbl_rec_status     = NULL;
    s_lbl_rec_icon       = NULL;
    s_btn_record         = NULL;
    s_btn_shutter        = NULL;
    s_lbl_cam_status     = NULL;
    s_cam_status_timer   = NULL;
    s_btn_face_detect    = NULL;

    if (s_root_obj != NULL) {
        lv_obj_del(s_root_obj); /* 级联删除所有子控件 */
        s_root_obj = NULL;
    }
    icon_in_obj = NULL;
    icon_flag   = 0; /* 恢复主界面状态 */
}

/**
 * @brief 更新人脸识别开关按钮的外观（颜色 + 图标）
 */
static void _update_face_detect_btn(bool enabled)
{
    if (s_btn_face_detect == NULL) { return; }
    lv_obj_set_style_bg_color(s_btn_face_detect,
        enabled ? lv_color_hex(0x4caf50) : lv_color_hex(0x888888), LV_PART_MAIN);
    lv_obj_t *icon = lv_obj_get_child(s_btn_face_detect, 0);
    if (icon != NULL) {
        lv_label_set_text(icon,
            enabled ? LV_SYMBOL_EYE_OPEN : LV_SYMBOL_EYE_CLOSE);
    }
}

/**
 * @brief 人脸识别开关按钮回调
 */
static void _btn_face_detect_cb(lv_event_t *e)
{
    (void)e;
    bool cur = camera_ctrl_face_detect_is_enabled();
    camera_ctrl_face_detect_enable(!cur);
    _update_face_detect_btn(!cur);
}

/* ---- 相册相关回调 ---- */

/**
 * @brief 关闭相册浮层
 */
static void _btn_album_close_cb(lv_event_t *e)
{
    (void)e;
    if (s_album_obj != NULL) {
        lv_obj_del(s_album_obj); /* 删除相册浮层及所有子控件 */
        s_album_obj = NULL;
    }
}

static void _build_album_list(lv_obj_t *list);

/**
 * @brief 打开相册浮层（全屏覆盖在预览之上）
 *
 * 相册浮层挂在 s_root_obj 之下（而非 lv_scr_act），这样：
 *   - 关闭相册后预览继续在背景显示
 *   - s_root_obj 被删除时相册也被级联删除
 */
static void _btn_album_open_cb(lv_event_t *e)
{
    (void)e;
    if (s_root_obj == NULL) { return; }

    s_album_obj = lv_obj_create(s_root_obj);
    lv_obj_set_size(s_album_obj, VIEW_SCREEN_W, VIEW_SCREEN_H);
    lv_obj_set_pos(s_album_obj, 0, 0);
    lv_obj_set_style_bg_color(s_album_obj, lv_color_hex(0xf5f5f5), 0);
    lv_obj_set_style_bg_opa(s_album_obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_album_obj, 0, 0);
    lv_obj_set_style_pad_all(s_album_obj, 0, 0);
    lv_obj_set_style_radius(s_album_obj, 0, 0);
    lv_obj_clear_flag(s_album_obj, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title_bar = lv_obj_create(s_album_obj);
    lv_obj_set_size(title_bar, VIEW_SCREEN_W, VIEW_TITLE_BAR_H);
    lv_obj_set_pos(title_bar, 0, 0);
    lv_obj_set_style_bg_color(title_bar, lv_color_hex(0x222222), 0);
    lv_obj_set_style_bg_opa(title_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(title_bar, 0, 0);
    lv_obj_set_style_pad_all(title_bar, 0, 0);
    lv_obj_set_style_radius(title_bar, 0, 0);
    lv_obj_clear_flag(title_bar, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *btn_back = lv_btn_create(title_bar);
    lv_obj_align(btn_back, LV_ALIGN_LEFT_MID, 4, 0);
    lv_obj_set_size(btn_back, 56, 32);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, _btn_album_close_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_back, LV_ALIGN_CENTER, 0, 0);

    lv_obj_t *lbl_title = lv_label_create(title_bar);
    lv_label_set_text(lbl_title, "相册");
    lv_obj_set_style_text_color(lbl_title, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(lbl_title, &font_alipuhui20, 0);
    lv_obj_align(lbl_title, LV_ALIGN_CENTER, 0, 0);

    lv_obj_t *file_list = lv_list_create(s_album_obj);
    lv_obj_set_size(file_list, VIEW_SCREEN_W, VIEW_SCREEN_H - VIEW_TITLE_BAR_H);
    lv_obj_set_pos(file_list, 0, VIEW_TITLE_BAR_H);
    lv_obj_set_style_border_width(file_list, 0, 0);
    lv_obj_set_style_radius(file_list, 0, 0);

    _build_album_list(file_list);
}

/* ---- 视频播放回调 ---- */

/**
 * @brief 退出视频播放回调：请求 camera_ctrl 停止视频任务
 *
 * 真正的 UI 删除在 CAMERA_EVT_VID_STOPPED 事件中进行（非此处），
 * 确保视频任务已完全退出后再删除 LVGL 控件。
 */
static void _btn_vid_back_cb(lv_event_t *e)
{
    (void)e;
    camera_ctrl_vid_stop_request();
}

/**
 * @brief 视频音量减 10（最小 0）
 *
 * 调用 camera_ctrl_vid_set_volume 设置 ES8311 音量，
 * 同时更新音量弹出标签（短暂显示）。
 */
static void _btn_vid_vol_minus_cb(lv_event_t *e)
{
    (void)e;
    uint8_t vol = camera_ctrl_vid_get_volume();
    vol = (vol >= 10) ? (vol - 10) : 0;
    camera_ctrl_vid_set_volume(vol);
    if (s_vid_vol_popup != NULL) {
        char buf[24];
        snprintf(buf, sizeof(buf), "音量: %d", (int)vol);
        lv_label_set_text(s_vid_vol_popup, buf);
        lv_obj_clear_flag(s_vid_vol_popup, LV_OBJ_FLAG_HIDDEN); /* 显示弹出提示 */
    }
}

/**
 * @brief 视频音量加 10（最大 100）
 */
static void _btn_vid_vol_plus_cb(lv_event_t *e)
{
    (void)e;
    uint8_t vol = camera_ctrl_vid_get_volume();
    vol = (vol <= 90) ? (vol + 10) : 100;
    camera_ctrl_vid_set_volume(vol);
    if (s_vid_vol_popup != NULL) {
        char buf[24];
        snprintf(buf, sizeof(buf), "音量: %d", (int)vol);
        lv_label_set_text(s_vid_vol_popup, buf);
        lv_obj_clear_flag(s_vid_vol_popup, LV_OBJ_FLAG_HIDDEN);
    }
}

/**
 * @brief 视频进度条释放：拖动后跳转到指定帧
 *
 * val（0..1000）→ 按比例换算为帧号 tgt = total_frames × val / 1000
 */
static void _vid_progress_released_cb(lv_event_t *e)
{
    (void)e;
    if (s_vid_slider == NULL) { return; }
    int32_t val        = lv_slider_get_value(s_vid_slider);
    uint32_t total     = camera_ctrl_vid_get_total_frames();
    if (total == 0) { return; }
    uint32_t tgt = (uint32_t)((int64_t)total * val / 1000);
    camera_ctrl_vid_seek(tgt);
}

/* ================================================================
 *  相册：文件列表构建
 *
 *  扫描 /sdcard/picture 目录，将 JPG/JPEG 和 AVI 文件加入 lv_list：
 *    - JPG  → lv_list + IMAGE 图标 → _album_photo_btn_cb
 *    - AVI  → lv_list + VIDEO 图标 → _album_video_btn_cb
 *  若无文件显示空提示标签。
 * ================================================================ */
#include <sys/stat.h>
#include <dirent.h>

static void _album_video_btn_cb(lv_event_t *e);
static void _album_photo_btn_cb(lv_event_t *e);

static void _build_album_list(lv_obj_t *list)
{
    struct stat st;
    bool has_items = false;

    if (stat("/sdcard/picture", &st) == 0) {
        DIR *dir = opendir("/sdcard/picture");
        if (dir != NULL) {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                if (ent->d_type != DT_REG) { continue; }
                const char *ext = strrchr(ent->d_name, '.');
                if (ext == NULL) { continue; }
                if (strcmp(ext, ".jpg") == 0 || strcmp(ext, ".jpeg") == 0 ||
                    strcmp(ext, ".JPG") == 0 || strcmp(ext, ".JPEG") == 0) {
                    lv_obj_t *btn = lv_list_add_btn(list, LV_SYMBOL_IMAGE, ent->d_name);
                    lv_obj_add_event_cb(btn, _album_photo_btn_cb, LV_EVENT_CLICKED, NULL);
                    has_items = true;
                } else if (strcmp(ext, ".avi") == 0 || strcmp(ext, ".AVI") == 0) {
                    lv_obj_t *btn = lv_list_add_btn(list, LV_SYMBOL_VIDEO, ent->d_name);
                    lv_obj_add_event_cb(btn, _album_video_btn_cb, LV_EVENT_CLICKED, NULL);
                    has_items = true;
                }
            }
            closedir(dir);
        }
    }

    if (!has_items) {
        lv_obj_t *empty_lbl = lv_label_create(list);
        lv_label_set_text(empty_lbl, "暂无照片或视频");
        lv_obj_set_style_text_font(empty_lbl, &font_alipuhui20, 0);
        lv_obj_set_style_text_color(empty_lbl, lv_color_hex(0x888888), 0);
        lv_obj_align(empty_lbl, LV_ALIGN_CENTER, 0, 0);
    }
}

/* ---- 相册：打开视频播放器 ---- */
static void _open_video_player(const char *filepath);

/**
 * @brief 相册列表中 AVI 视频按钮回调：构造完整路径后调用 _open_video_player
 */
static void _album_video_btn_cb(lv_event_t *e)
{
    const char *file_name = lv_list_get_btn_text(lv_obj_get_parent(e->target), e->target);
    char path[64];
    snprintf(path, sizeof(path), "/sdcard/picture/%s", file_name);
    _open_video_player(path);
}

/* ---- 相册：关闭照片查看器 ---- */
/**
 * @brief 关闭照片查看器：释放 PSRAM RGB 缓冲并删除 LVGL 容器
 *
 * 必须先 free s_photo_rgb_buf 再 lv_obj_del（实际上 LVGL 只持有指针，
 * 并不管理 data 所指的外部内存），顺序很重要。
 */
static void _btn_viewer_close_cb(lv_event_t *e)
{
    (void)e;
    if (s_photo_rgb_buf != NULL) {
        heap_caps_free(s_photo_rgb_buf); /* 释放 PSRAM 解码缓冲 */
        s_photo_rgb_buf = NULL;
    }
    if (s_photo_viewer != NULL) {
        lv_obj_del(s_photo_viewer);
        s_photo_viewer = NULL;
    }
}

/* ---- 相册：异步加载并显示照片（独立 FreeRTOS 任务）---- */
/**
 * @brief 照片加载任务（在单独 FreeRTOS 任务中运行）
 *
 * 设计原因：JPEG 文件可能达到数百 KB，fread + esp_jpeg_decode 耗时
 * 数十到数百 ms，同步在 LVGL 任务执行会冻结整个 UI（屏幕无响应）。
 * 因此放在独立任务（Core1，优先级 4）中异步执行：
 *
 * 步骤：
 *   1. fopen + fread JPEG 文件到临时缓冲（PSRAM）
 *   2. esp_jpeg_decode → 输出 RGB565 到 s_photo_rgb_buf（PSRAM）
 *   3. lvgl_port_lock + lv_obj_create 构建照片查看器
 *   4. vTaskDelete(NULL) 自删除
 *
 * 失败时跳转 _cleanup_no_buf，显示加载失败提示。
 *
 * swap_color_bytes=1：esp_jpeg 默认输出 RGB565 大端，LVGL 需要小端，
 * 此标志使解码器在输出时交换每个像素的高低字节。
 */
static void _task_view_photo(void *arg)
{
    ESP_LOGI(TAG, "Loading photo: %s", s_photo_path);

    FILE *fp = fopen(s_photo_path, "rb");
    if (fp == NULL) {
        ESP_LOGE(TAG, "Cannot open: %s", s_photo_path);
        goto _cleanup_no_buf;
    }
    fseek(fp, 0, SEEK_END);
    long jpg_size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (jpg_size <= 0) { fclose(fp); goto _cleanup_no_buf; }

    uint8_t *jpeg_buf = heap_caps_malloc((size_t)jpg_size, MALLOC_CAP_SPIRAM);
    if (jpeg_buf == NULL) {
        fclose(fp);
        goto _cleanup_no_buf;
    }
    fread(jpeg_buf, 1, (size_t)jpg_size, fp);
    fclose(fp);

    uint8_t *rgb_buf = heap_caps_malloc(
        (size_t)(VIEW_SCREEN_W * VIEW_SCREEN_H * 2), MALLOC_CAP_SPIRAM);
    if (rgb_buf == NULL) {
        heap_caps_free(jpeg_buf);
        goto _cleanup_no_buf;
    }

    esp_jpeg_image_cfg_t jpeg_cfg = {
        .indata      = jpeg_buf,
        .indata_size = (uint32_t)jpg_size,
        .outbuf      = rgb_buf,
        .outbuf_size = (uint32_t)(VIEW_SCREEN_W * VIEW_SCREEN_H * 2),
        .out_format  = JPEG_IMAGE_FORMAT_RGB565,
        .out_scale   = JPEG_IMAGE_SCALE_0,
        .flags       = { .swap_color_bytes = 1 },
    };
    esp_jpeg_image_output_t out_info = {0};
    esp_err_t ret = esp_jpeg_decode(&jpeg_cfg, &out_info);
    heap_caps_free(jpeg_buf);

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "JPEG decode failed: %s", esp_err_to_name(ret));
        heap_caps_free(rgb_buf);
        goto _cleanup_no_buf;
    }

    s_photo_rgb_buf = rgb_buf;
    s_photo_img_dsc.header.cf          = LV_IMG_CF_TRUE_COLOR;
    s_photo_img_dsc.header.always_zero = 0;
    s_photo_img_dsc.header.reserved    = 0;
    s_photo_img_dsc.header.w           = (lv_coord_t)out_info.width;
    s_photo_img_dsc.header.h           = (lv_coord_t)out_info.height;
    s_photo_img_dsc.data_size          = out_info.output_len;
    s_photo_img_dsc.data               = rgb_buf;

    lvgl_port_lock(0);
    /* 如果用户已关闭查看器，放弃 */
    if (s_root_obj == NULL) {
        lvgl_port_unlock();
        heap_caps_free(s_photo_rgb_buf);
        s_photo_rgb_buf = NULL;
        vTaskDelete(NULL);
        return;
    }

    s_photo_viewer = lv_obj_create(lv_scr_act());
    lv_obj_set_size(s_photo_viewer, VIEW_SCREEN_W, VIEW_SCREEN_H);
    lv_obj_set_pos(s_photo_viewer, 0, 0);
    lv_obj_set_style_bg_color(s_photo_viewer, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_photo_viewer, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_photo_viewer, 0, 0);
    lv_obj_set_style_pad_all(s_photo_viewer, 0, 0);
    lv_obj_set_style_radius(s_photo_viewer, 0, 0);
    lv_obj_clear_flag(s_photo_viewer, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *img_view = lv_img_create(s_photo_viewer);
    lv_img_set_src(img_view, &s_photo_img_dsc);
    lv_obj_set_pos(img_view, 0, 0);
    lv_obj_set_size(img_view,
                    (lv_coord_t)out_info.width,
                    (lv_coord_t)out_info.height);

    lv_obj_t *btn_close = lv_btn_create(s_photo_viewer);
    lv_obj_align(btn_close, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_size(btn_close, 60, 36);
    lv_obj_set_style_border_width(btn_close, 0, 0);
    lv_obj_set_style_pad_all(btn_close, 0, 0);
    lv_obj_set_style_bg_opa(btn_close, LV_OPA_40, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn_close, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_close, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_close, _btn_viewer_close_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_close = lv_label_create(btn_close);
    lv_label_set_text(lbl_close, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_close, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_close, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_close, LV_ALIGN_CENTER, 0, 0);
    lvgl_port_unlock();

    vTaskDelete(NULL);
    return;

_cleanup_no_buf:
    lvgl_port_lock(0);
    if (s_photo_viewer != NULL) {
        lv_obj_del(s_photo_viewer);
        s_photo_viewer = NULL;
    }
    /* 显示加载失败提示 */
    if (s_root_obj != NULL) {
        lv_obj_t *err_lbl = lv_label_create(lv_scr_act());
        lv_label_set_text(err_lbl, "照片加载失败");
        lv_obj_set_style_text_color(err_lbl, lv_color_hex(0xff4444), 0);
        lv_obj_align(err_lbl, LV_ALIGN_CENTER, 0, 0);
    }
    lvgl_port_unlock();
    vTaskDelete(NULL);
}

/* ---- 相册：打开照片 ---- */
/**
 * @brief 相册列表中照片按钮回调：记录路径并启动异步加载任务
 */
static void _album_photo_btn_cb(lv_event_t *e)
{
    const char *file_name = lv_list_get_btn_text(lv_obj_get_parent(e->target), e->target);
    if (!file_name) return;
    snprintf(s_photo_path, sizeof(s_photo_path), "/sdcard/picture/%s", file_name);
    /* 在单独任务中进行 JPEG 解码，避免阻塞 LVGL 主循环 */
    xTaskCreate(_task_view_photo, "task_view_photo", 6 * 1024, NULL, 4, NULL);
}

/* ---- 视频播放：创建播放器 UI ---- */
/**
 * @brief 创建视频播放器 UI 并启动 camera_ctrl 视频播放任务
 *
 * 视频帧由 CAMERA_EVT_VID_FRAME 事件更新（每帧调用 lv_img_set_src）。
 * 进度由 CAMERA_EVT_VID_PROGRESS 事件更新（0..1000 映射到 lv_slider）。
 * 播放结束时 CAMERA_EVT_VID_STOPPED 触发 lv_obj_del 关闭播放器。
 *
 * @param filepath 视频文件完整路径（如 "/sdcard/picture/001.avi"）
 */
static void _open_video_player(const char *filepath)
{
    /* 分配解码双缓冲（在 camera_ctrl_init 时已分配，此处直接使用） */
    /* 构建全屏播放器容器 */
    s_vid_viewer = lv_obj_create(lv_scr_act());
    lv_obj_set_size(s_vid_viewer, VIEW_SCREEN_W, VIEW_SCREEN_H);
    lv_obj_set_pos(s_vid_viewer, 0, 0);
    lv_obj_set_style_bg_color(s_vid_viewer, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_vid_viewer, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_vid_viewer, 0, 0);
    lv_obj_set_style_pad_all(s_vid_viewer, 0, 0);
    lv_obj_set_style_radius(s_vid_viewer, 0, 0);
    lv_obj_clear_flag(s_vid_viewer, LV_OBJ_FLAG_SCROLLABLE);

    /* 视频帧显示 */
    s_vid_img_dsc.header.cf          = LV_IMG_CF_TRUE_COLOR;
    s_vid_img_dsc.header.always_zero = 0;
    s_vid_img_dsc.header.reserved    = 0;
    s_vid_img_dsc.header.w           = VIEW_SCREEN_W;
    s_vid_img_dsc.header.h           = VIEW_SCREEN_H;
    s_vid_img_dsc.data_size          = (uint32_t)(VIEW_SCREEN_W * VIEW_SCREEN_H * 2);
    s_vid_img_dsc.data               = NULL;

    s_vid_img = lv_img_create(s_vid_viewer);
    lv_obj_set_pos(s_vid_img, 0, 0);
    lv_obj_set_size(s_vid_img, VIEW_SCREEN_W, VIEW_SCREEN_H);

    /* 底部控制栏 */
    lv_obj_t *ctrl_bar = lv_obj_create(s_vid_viewer);
    lv_obj_set_size(ctrl_bar, VIEW_SCREEN_W, 40);
    lv_obj_align(ctrl_bar, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_bg_color(ctrl_bar, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(ctrl_bar, LV_OPA_60, 0);
    lv_obj_set_style_border_width(ctrl_bar, 0, 0);
    lv_obj_set_style_pad_all(ctrl_bar, 4, 0);
    lv_obj_set_style_radius(ctrl_bar, 0, 0);
    lv_obj_clear_flag(ctrl_bar, LV_OBJ_FLAG_SCROLLABLE);

    /* 退出按钮 */
    lv_obj_t *btn_back = lv_btn_create(ctrl_bar);
    lv_obj_set_size(btn_back, 44, 32);
    lv_obj_align(btn_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_add_event_cb(btn_back, _btn_vid_back_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_back, LV_ALIGN_CENTER, 0, 0);

    /* 进度条 */
    s_vid_slider = lv_slider_create(ctrl_bar);
    lv_obj_set_size(s_vid_slider, 188, 14);
    lv_obj_align(s_vid_slider, LV_ALIGN_LEFT_MID, 48, 0);
    lv_slider_set_range(s_vid_slider, 0, 1000);
    lv_slider_set_value(s_vid_slider, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_vid_slider, lv_color_hex(0x555555), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_vid_slider, lv_color_hex(0xff8c00), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_vid_slider, lv_color_hex(0xffffff), LV_PART_KNOB);
    lv_obj_add_event_cb(s_vid_slider, _vid_progress_released_cb, LV_EVENT_RELEASED, NULL);

    /* 音量减 */
    lv_obj_t *btn_vol_m = lv_btn_create(ctrl_bar);
    lv_obj_set_size(btn_vol_m, 34, 32);
    lv_obj_align(btn_vol_m, LV_ALIGN_RIGHT_MID, -34, 0);
    lv_obj_set_style_bg_color(btn_vol_m, lv_color_hex(0x444444), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn_vol_m, LV_OPA_80, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_vol_m, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(btn_vol_m, 0, 0);
    lv_obj_set_style_pad_all(btn_vol_m, 0, 0);
    lv_obj_add_event_cb(btn_vol_m, _btn_vid_vol_minus_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_vol_m = lv_label_create(btn_vol_m);
    lv_label_set_text(lbl_vol_m, "-");
    lv_obj_set_style_text_font(lbl_vol_m, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_vol_m, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_vol_m, LV_ALIGN_CENTER, 0, 0);

    /* 音量加 */
    lv_obj_t *btn_vol_p = lv_btn_create(ctrl_bar);
    lv_obj_set_size(btn_vol_p, 34, 32);
    lv_obj_align(btn_vol_p, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(btn_vol_p, lv_color_hex(0x444444), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn_vol_p, LV_OPA_80, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_vol_p, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(btn_vol_p, 0, 0);
    lv_obj_set_style_pad_all(btn_vol_p, 0, 0);
    lv_obj_add_event_cb(btn_vol_p, _btn_vid_vol_plus_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_vol_p = lv_label_create(btn_vol_p);
    lv_label_set_text(lbl_vol_p, "+");
    lv_obj_set_style_text_font(lbl_vol_p, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_vol_p, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_vol_p, LV_ALIGN_CENTER, 0, 0);

    /* 音量弹出标签 */
    s_vid_vol_popup = lv_label_create(s_vid_viewer);
    lv_label_set_text(s_vid_vol_popup, "音量: 50");
    lv_obj_set_style_text_color(s_vid_vol_popup, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(s_vid_vol_popup, &font_alipuhui20, 0);
    lv_obj_set_style_bg_color(s_vid_vol_popup, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_vid_vol_popup, LV_OPA_70, 0);
    lv_obj_set_style_pad_all(s_vid_vol_popup, 6, 0);
    lv_obj_set_style_radius(s_vid_vol_popup, 6, 0);
    lv_obj_align(s_vid_vol_popup, LV_ALIGN_BOTTOM_MID, 0, -44);
    lv_obj_add_flag(s_vid_vol_popup, LV_OBJ_FLAG_HIDDEN);

    /* 启动 ctrl 播放 */
    camera_ctrl_vid_play(filepath);
}

/* ================================================================
 *  ctrl 事件回调（在 LVGL 上下文执行，可安全操作控件）
 *
 *  _camera_event_handler 是 camera_ctrl 层与 View 层唯一的接口。
 *  camera_ctrl 内部保证所有事件在 LVGL 锁保护下回调（通过 lv_async_call
 *  或直接在 LVGL 任务中调用），因此此函数内可直接调用 LVGL API。
 *
 *  所有指针判 NULL 是防御性编程：退出摄像头时先清零指针，
 *  再删除控件，防止在指针清零后才到达的延迟事件导致崩溃。
 * ================================================================ */
static void _camera_event_handler(camera_event_t event, void *param)
{
    switch (event) {

    /* ---- 摄像头预览帧（每帧更新预览图）---- */
    case CAMERA_EVT_PREVIEW_FRAME:
        /* param 指向 camera_ctrl 已解码好的 RGB565 缓冲（即 s_preview_buf）*/
        if (s_img_preview != NULL && param != NULL) {
            s_preview_dsc.data = (uint8_t *)param; /* 更新图像描述符的数据指针 */
            lv_img_set_src(s_img_preview, &s_preview_dsc); /* 触发 LVGL 重绘 */
        }
        break;

    /* ---- 视频帧（更新视频播放器的帧显示）---- */
    case CAMERA_EVT_VID_FRAME:
        /* 同上，data 指向 camera_ctrl 的帧缓存 */
        if (s_vid_viewer != NULL && s_vid_img != NULL && param != NULL) {
            s_vid_img_dsc.data = (uint8_t *)param;
            lv_img_set_src(s_vid_img, &s_vid_img_dsc);
        }
        break;

    /* ---- 拍照成功：显示文件名 2s ---- */
    case CAMERA_EVT_CAPTURE_OK:
        if (s_lbl_cam_status != NULL && param != NULL) {
            lv_label_set_text_fmt(s_lbl_cam_status, "已保存 %s", (const char *)param);
            /* 若已有定时器则先删除，避免定时器回调累积 */
            if (s_cam_status_timer != NULL) { lv_timer_del(s_cam_status_timer); }
            s_cam_status_timer = lv_timer_create(_cam_status_timer_cb, 2000, NULL);
        }
        break;

    /* ---- 拍照处理中（SD 卡写入尚未完成）---- */
    case CAMERA_EVT_CAPTURE_FAIL:
        if (s_lbl_cam_status != NULL) {
            lv_label_set_text(s_lbl_cam_status, "正在保存...");
        }
        break;

    /* ---- 无 SD 卡：弹窗提示 ---- */
    case CAMERA_EVT_NO_SDCARD:
        _show_no_sdcard_popup();
        if (s_lbl_cam_status != NULL) {
            lv_label_set_text(s_lbl_cam_status, "");
        }
        break;

    /* ---- 录制开始：按钮变红+STOP图标，快门禁用，显示计时标签 ---- */
    case CAMERA_EVT_REC_STARTED:
        if (s_btn_record != NULL) {
            lv_obj_set_style_bg_color(s_btn_record, lv_color_hex(0xff4444), LV_PART_MAIN);
        }
        if (s_lbl_rec_icon != NULL) {
            lv_label_set_text(s_lbl_rec_icon, LV_SYMBOL_STOP); /* VIDEO → STOP */
        }
        if (s_btn_shutter != NULL) {
            lv_obj_add_state(s_btn_shutter, LV_STATE_DISABLED); /* 录制中禁止拍照 */
        }
        if (s_lbl_rec_status != NULL) {
            lv_label_set_text(s_lbl_rec_status, "● REC 00:00:00");
            lv_obj_clear_flag(s_lbl_rec_status, LV_OBJ_FLAG_HIDDEN);
        }
        break;

    /* ---- 录制计时 tick（每秒）：更新 HH:MM:SS 计时标签 ---- */
    case CAMERA_EVT_REC_TICK:
        if (s_lbl_rec_status != NULL && param != NULL) {
            uint32_t elapsed_s = *(uint32_t *)param;
            uint32_t h = elapsed_s / 3600u;
            uint32_t m = (elapsed_s % 3600u) / 60u;
            uint32_t s = elapsed_s % 60u;
            lv_label_set_text_fmt(s_lbl_rec_status,
                                  "● REC %02" PRIu32 ":%02" PRIu32 ":%02" PRIu32,
                                  h, m, s);
        }
        break;

    /* ---- 录制停止：恢复按钮状态，隐藏计时标签 ---- */
    case CAMERA_EVT_REC_STOPPED:
        if (s_lbl_rec_status != NULL) {
            lv_obj_add_flag(s_lbl_rec_status, LV_OBJ_FLAG_HIDDEN);
        }
        if (s_btn_record != NULL) {
            lv_obj_set_style_bg_color(s_btn_record, lv_color_hex(0xcc0000), LV_PART_MAIN);
            lv_obj_clear_state(s_btn_record, LV_STATE_DISABLED); /* 解除录制按钮禁用 */
        }
        if (s_lbl_rec_icon != NULL) {
            lv_label_set_text(s_lbl_rec_icon, LV_SYMBOL_VIDEO); /* 恢复 VIDEO 图标 */
        }
        if (s_btn_shutter != NULL) {
            lv_obj_clear_state(s_btn_shutter, LV_STATE_DISABLED); /* 拍照按钮恢复可用 */
        }
        break;

    /* ---- 视频播放进度（0..1000）---- */
    case CAMERA_EVT_VID_PROGRESS:
        if (s_vid_slider != NULL && param != NULL) {
            int32_t prog = (int32_t)(*(uint32_t *)param);
            lv_slider_set_value(s_vid_slider, prog, LV_ANIM_OFF);
        }
        break;

    /* ---- 视频播放结束：删除播放器容器 ---- */
    case CAMERA_EVT_VID_STOPPED:
        if (s_vid_viewer != NULL) {
            lv_obj_del(s_vid_viewer);
            s_vid_viewer    = NULL;
            s_vid_img       = NULL;
            s_vid_slider    = NULL;
            s_vid_vol_popup = NULL;
        }
        break;

    default:
        break;
    }
}

/* ================================================================
 *  公共 API：进入摄像头应用
 *
 *  初始化顺序：
 *    1. 为 s_preview_buf 申请 PSRAM（~150KB），仅第一次申请
 *    2. 初始化 s_preview_dsc 图像描述符（header 固定，data 每帧更新）
 *    3. camera_ctrl_init（启动摄像头任务，注册事件回调）
 *    4. 构建 LVGL UI（s_root_obj, s_img_preview, 按钮等）
 *    5. camera_ctrl_preview_start（开始采集帧，data 写入 s_preview_buf）
 *
 *  icon_flag = 4：标识当前打开的是摄像头模块（主界面通过此值路由 AI 指令）
 * ================================================================ */
void view_camera_show(lv_event_t *e)
{
    (void)e;
    ESP_LOGI(TAG, "Entering camera view");

    /* 分配预览缓冲（PSRAM，320×240×2 ≈ 150KB）
     * MALLOC_CAP_SPIRAM 强制从外部 PSRAM 分配，避免占用宝贵的内部 DRAM */
    if (s_preview_buf == NULL) {
        s_preview_buf = heap_caps_malloc(
            (size_t)(VIEW_SCREEN_W * VIEW_SCREEN_H * 2), MALLOC_CAP_SPIRAM);
        if (s_preview_buf == NULL) {
            ESP_LOGE(TAG, "s_preview_buf alloc failed");
            return;
        }
    }

    /* 初始化预览图像描述符（LV_IMG_CF_TRUE_COLOR = RGB565，LVGL 默认色彩格式）
     * data 此处指向空缓冲，待 camera_ctrl_preview_start 后每帧更新 */
    s_preview_dsc.header.cf          = LV_IMG_CF_TRUE_COLOR;
    s_preview_dsc.header.always_zero = 0;
    s_preview_dsc.header.reserved    = 0;
    s_preview_dsc.header.w           = VIEW_SCREEN_W;
    s_preview_dsc.header.h           = VIEW_SCREEN_H;
    s_preview_dsc.data_size          = (uint32_t)(VIEW_SCREEN_W * VIEW_SCREEN_H * 2);
    s_preview_dsc.data               = s_preview_buf;

    /* 初始化 ctrl 层（启动 OV2640 初始化，创建摄像头任务，注册事件回调）*/
    if (camera_ctrl_init(_camera_event_handler) != ESP_OK) {
        ESP_LOGE(TAG, "camera_ctrl_init failed");
        heap_caps_free(s_preview_buf);
        s_preview_buf = NULL;
        return;
    }

    /* ---- 构建 UI ----
     * s_root_style 使用 static，避免栈上分配导致的样式悬空指针问题 */
    static lv_style_t s_root_style;
    lv_style_init(&s_root_style);
    lv_style_set_radius(&s_root_style, 10);
    lv_style_set_bg_opa(&s_root_style, LV_OPA_COVER);
    lv_style_set_bg_color(&s_root_style, lv_color_hex(0xcccccc));
    lv_style_set_border_width(&s_root_style, 0);
    lv_style_set_pad_all(&s_root_style, 0);
    lv_style_set_width(&s_root_style, VIEW_SCREEN_W);
    lv_style_set_height(&s_root_style, VIEW_SCREEN_H);

    s_root_obj = lv_obj_create(lv_scr_act());
    lv_obj_add_style(s_root_obj, &s_root_style, 0);
    icon_in_obj = s_root_obj;  /* 注册为全局根对象，供 app_ui_common.c 路由 */
    icon_flag   = 4;           /* 4 = 摄像头模块（主界面图标枚举）*/

    /* 预览图（全屏背景） */
    s_img_preview = lv_img_create(s_root_obj);
    lv_obj_set_pos(s_img_preview, 0, 0);
    lv_obj_set_size(s_img_preview, VIEW_SCREEN_W, VIEW_SCREEN_H);
    lv_img_set_src(s_img_preview, &s_preview_dsc);

    /* 返回按钮（左上角） */
    lv_obj_t *btn_back = lv_btn_create(s_root_obj);
    lv_obj_align(btn_back, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_size(btn_back, 60, 30);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, _btn_camback_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_back, LV_ALIGN_CENTER, -10, 0);

    /* REC 状态标签（右上角，默认隐藏） */
    s_lbl_rec_status = lv_label_create(s_root_obj);
    lv_label_set_text(s_lbl_rec_status, "");
    lv_obj_set_style_text_color(s_lbl_rec_status, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(s_lbl_rec_status, &lv_font_montserrat_20, 0);
    lv_obj_set_style_bg_color(s_lbl_rec_status, lv_color_hex(0xdd0000), 0);
    lv_obj_set_style_bg_opa(s_lbl_rec_status, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(s_lbl_rec_status, 6, 0);
    lv_obj_set_style_pad_ver(s_lbl_rec_status, 2, 0);
    lv_obj_set_style_radius(s_lbl_rec_status, 4, 0);
    lv_obj_align(s_lbl_rec_status, LV_ALIGN_TOP_RIGHT, -4, 4);
    lv_obj_add_flag(s_lbl_rec_status, LV_OBJ_FLAG_HIDDEN);

    /* ---- 底部工具栏：相册按钮 ---- */
    lv_obj_t *btn_album = lv_btn_create(s_root_obj);
    lv_obj_align(btn_album, LV_ALIGN_BOTTOM_LEFT, 10, -14);
    lv_obj_set_size(btn_album, 46, 46);
    lv_obj_set_style_radius(btn_album, 23, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn_album, lv_color_hex(0x444444), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn_album, LV_OPA_70, LV_PART_MAIN);
    lv_obj_set_style_border_color(btn_album, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_border_width(btn_album, 1, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_album, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_album, _btn_album_open_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_album = lv_label_create(btn_album);
    lv_label_set_text(lbl_album, LV_SYMBOL_IMAGE);
    lv_obj_set_style_text_font(lbl_album, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_album, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_album, LV_ALIGN_CENTER, 0, 0);

    /* ---- 录制按钮 ---- */
    s_btn_record = lv_btn_create(s_root_obj);
    lv_obj_align(s_btn_record, LV_ALIGN_BOTTOM_LEFT, 66, -14);
    lv_obj_set_size(s_btn_record, 46, 46);
    lv_obj_set_style_radius(s_btn_record, 23, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_btn_record, lv_color_hex(0xcc0000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_btn_record, LV_OPA_90, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_btn_record, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_btn_record, 1, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(s_btn_record, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_btn_record, LV_OPA_40,
                            LV_PART_MAIN | LV_STATE_DISABLED);
    lv_obj_add_event_cb(s_btn_record, _btn_record_cb, LV_EVENT_CLICKED, NULL);

    s_lbl_rec_icon = lv_label_create(s_btn_record);
    lv_label_set_text(s_lbl_rec_icon, LV_SYMBOL_VIDEO);
    lv_obj_set_style_text_font(s_lbl_rec_icon, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_lbl_rec_icon, lv_color_hex(0xffffff), 0);
    lv_obj_align(s_lbl_rec_icon, LV_ALIGN_CENTER, 0, 0);

    /* ---- 快门按钮（右下角圆形）---- */
    s_btn_shutter = lv_btn_create(s_root_obj);
    lv_obj_align(s_btn_shutter, LV_ALIGN_BOTTOM_RIGHT, -10, -10);
    lv_obj_set_size(s_btn_shutter, 60, 60);
    lv_obj_set_style_radius(s_btn_shutter, 30, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_btn_shutter, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_btn_shutter, LV_OPA_70, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_btn_shutter, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_btn_shutter, 2, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(s_btn_shutter, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_btn_shutter, LV_OPA_20,
                            LV_PART_MAIN | LV_STATE_DISABLED);
    lv_obj_add_event_cb(s_btn_shutter, _btn_shutter_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_shutter = lv_label_create(s_btn_shutter);
    lv_label_set_text(lbl_shutter, LV_SYMBOL_IMAGE);
    lv_obj_set_style_text_font(lbl_shutter, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_shutter, lv_color_hex(0x333333), 0);
    lv_obj_align(lbl_shutter, LV_ALIGN_CENTER, 0, 0);

    /* ---- 拍照状态标签（快门按钮上方）---- */
    s_lbl_cam_status = lv_label_create(s_root_obj);
    lv_label_set_text(s_lbl_cam_status, "");
    lv_obj_set_style_text_color(s_lbl_cam_status, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(s_lbl_cam_status, &font_alipuhui20, 0);
    lv_obj_set_style_bg_opa(s_lbl_cam_status, LV_OPA_50, 0);
    lv_obj_set_style_bg_color(s_lbl_cam_status, lv_color_hex(0x000000), 0);
    lv_obj_set_style_pad_all(s_lbl_cam_status, 4, 0);
    lv_obj_set_style_radius(s_lbl_cam_status, 4, 0);
    lv_obj_align(s_lbl_cam_status, LV_ALIGN_BOTTOM_RIGHT, -10, -78);

    /* ---- 人脸识别开关按钮（左上角）---- */
    s_btn_face_detect = lv_btn_create(s_root_obj);
    lv_obj_align(s_btn_face_detect, LV_ALIGN_TOP_RIGHT, -4, 38);
    lv_obj_set_size(s_btn_face_detect, 40, 30);
    lv_obj_set_style_radius(s_btn_face_detect, 4, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_btn_face_detect, lv_color_hex(0x888888), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_btn_face_detect, LV_OPA_80, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_btn_face_detect, 0, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(s_btn_face_detect, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_btn_face_detect, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(s_btn_face_detect, _btn_face_detect_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_face = lv_label_create(s_btn_face_detect);
    lv_label_set_text(lbl_face, LV_SYMBOL_EYE_CLOSE);
    lv_obj_set_style_text_font(lbl_face, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(lbl_face, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_face, LV_ALIGN_CENTER, 0, 0);

    /* 启动摄像头预览任务（OV2640 开始输出 JPEG 帧，ctrl 解码后通过回调推送到 View）*/
    camera_ctrl_preview_start(s_preview_buf);

    ESP_LOGI(TAG, "Camera view built OK");
}
