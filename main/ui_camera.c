/******************************** 第4个图标 摄像头 应用程序 *********************/
#include "app_ui_common.h"
#include "img_converters.h"
#include "jpeg_decoder.h"
#include "freertos/stream_buffer.h"
#include "freertos/semphr.h"
#include <sys/stat.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "ui_camera";

// ============================================================
//  视频录制状态机
// ============================================================
typedef enum { REC_IDLE, REC_RECORDING, REC_FINALIZING } rec_state_t;

static volatile rec_state_t rec_state      = REC_IDLE;
static FILE                *avi_fp         = NULL;
static uint32_t             rec_frame_count = 0;
static uint32_t             rec_start_tick  = 0;
static uint32_t             last_rec_tick   = 0;
static int                  video_counter   = 0;
static lv_obj_t            *label_rec_status = NULL;
static lv_obj_t            *btn_record_obj  = NULL;
static lv_obj_t            *lbl_record_icon = NULL;
static lv_obj_t            *btn_shutter_obj = NULL;
static lv_timer_t          *rec_timer       = NULL;

// 音频录制相关
static StreamBufferHandle_t audio_stream_buf  = NULL;
static TaskHandle_t         audio_task_handle = NULL;
static uint32_t             rec_audio_samples = 0;

// 音频缓冲区（静态 BSS，避免重复 malloc）
static int16_t  s_raw4ch_buf[4 * 256];      // 4ch 原始 PCM，2048 字节/次
static int16_t  s_stereo_buf[2 * 256];      // 提取后立体声，1024 字节/次
static uint8_t  s_audio_drain_buf[6 * 1024]; // 排空缓冲区

// 诊断计数器（每次录制重置）
static uint32_t dbg_audio_send_ok   = 0;  // StreamBuffer 发送成功次数
static uint32_t dbg_audio_send_fail = 0;  // StreamBuffer 溢出丢弃次数

// 预览专用缓冲（防撕裂：LVGL 异步 flush 时 Camera DMA 不再复用该内存）
static uint8_t *s_preview_buf = NULL;

// 写入任务三缓冲（防果冻 + 吸收 SD 写入毛刺）
// 空闲队列初始含全部索引；预览任务每次取一个空闲槽复制帧后放入就绪队列；
// 写入任务从就绪队列取帧编码完成后归还空闲队列。
// 三缓冲最多可积压 3 帧，吸收 SD 写入时延尖峰（FAT 分配/GC），大幅降低丢帧率。
#define REC_BUF_COUNT  3
static uint8_t      *s_rec_bufs[REC_BUF_COUNT] = {NULL};
static QueueHandle_t s_rec_ready_queue          = NULL;  // 含待编码帧索引（0/1/2 或哨兵 0xFF）
static QueueHandle_t s_rec_free_queue           = NULL;  // 含空闲槽索引
static TaskHandle_t  s_write_task_handle        = NULL;

// 前向声明（两者均定义在 btn_record_cb 之后，btn_record_cb 需引用）
static void task_audio_record(void *arg);
static void task_record_write(void *arg);

// AVI 头部固定偏移（由 avi_write_header 写入 324 字节固定头后各字段位置）
#define AVI_RIFF_SIZE_OFFSET      4    // RIFF 块总大小字段
#define AVI_AVIH_OFFSET           32   // avih 数据起始偏移
#define AVI_STRH_OFFSET           108  // 视频 strh 数据起始偏移
#define AVI_MOVI_OFFSET           312  // LIST 'movi' 起始偏移（含音频 strl：原212+100）
#define AVI_TARGET_FPS            15   // 目标录制帧率

// 音频流头部偏移
#define AVI_AUDIO_STRH_OFFSET     232  // 音频 strh 数据起始偏移
#define AVI_AUDIO_DWLEN_OFFSET    264  // 音频 strh.dwLength 文件偏移（STRH_OFFSET+32）
// 音频格式参数
// bsp_codec_set_fs(16000,16,2) 将 I2S 重配为 16-bit 2ch，物理率=64kB/s
// ES7210 时分塞4ch：帧2k=[MIC0][MIC1]，帧2k+1=[MIC2][MIC3]
// 每次 bsp_get_feed_data(2048B) 阻塞 32ms，输出 256 组4ch数据
// 逻辑采样率 = 256 / 0.032s = 8000 Hz（非16000Hz）
#define AVI_AUDIO_SAMPLE_RATE     8000
#define AVI_AUDIO_CHANNELS        2
#define AVI_AUDIO_BITS            16
#define AVI_AUDIO_BLOCK_ALIGN     (AVI_AUDIO_CHANNELS * AVI_AUDIO_BITS / 8)        // 4
#define AVI_AUDIO_BYTE_RATE       (AVI_AUDIO_SAMPLE_RATE * AVI_AUDIO_BLOCK_ALIGN)  // 64000
#define AVI_AUDIO_BUF_SIZE        (32 * 1024)  // StreamBuffer 大小（约 500ms）

// ============================================================
//  拍照相关
// ============================================================
static lv_obj_t    *img_camera;
static volatile bool capture_requested = false;
static lv_obj_t    *label_cam_status   = NULL;
static lv_timer_t  *cam_status_timer   = NULL;
static int          photo_counter      = 0;

// ============================================================
//  相册 / 查看器状态
// ============================================================
static lv_obj_t        *album_obj      = NULL;
static lv_obj_t        *viewer_obj     = NULL;
static uint8_t         *viewer_rgb_buf = NULL;
static lv_img_dsc_t     viewer_img_dsc;
static char             view_filepath[64];
static volatile bool    view_task_running = false;

extern sdmmc_card_t *sdmmc_card;

static lv_img_dsc_t img_camera_dsc = {
    .header.cf = LV_IMG_CF_TRUE_COLOR,
    .header.always_zero = 0,
    .header.reserved = 0,
    .header.w = 320,
    .header.h = 240,
    .data_size = 240 * 320 * 2,
};

// ============================================================
//  AVI 写入辅助函数
// ============================================================

static void write_u32le(FILE *fp, uint32_t v)
{
    fwrite(&v, 4, 1, fp);
}

static void write_u16le(FILE *fp, uint16_t v)
{
    fwrite(&v, 2, 1, fp);
}

static void write_fourcc(FILE *fp, const char *cc)
{
    fwrite(cc, 1, 4, fp);
}

// 写入 224 字节的 AVI/MJPEG 文件头，大小/帧数字段以 0 占位
// 文件偏移布局（均为固定值，用 #define 宏记录）：
//   4   : RIFF 总大小（占位）
//   32  : avih 数据（+0 dwMicroSecPerFrame，+16 dwTotalFrames 占位）
//   108 : strh 数据（+32 dwLength 占位）
//   212 : LIST 'movi'（+4 movi 大小占位）
//   224 : 第一帧数据起始
static void avi_write_header(FILE *fp, uint16_t w, uint16_t h)
{
    // ---- RIFF 'AVI ' ----
    write_fourcc(fp, "RIFF");
    write_u32le(fp, 0);           // [4]  RIFF 总大小（占位）
    write_fourcc(fp, "AVI ");

    // ---- LIST 'hdrl'  size=292（含视频 strl 124B + 音频 strl 100B + avih 68B + "hdrl" 4B = 292）----
    write_fourcc(fp, "LIST");
    write_u32le(fp, 292);         // hdrl LIST 大小（含双流 strl）
    write_fourcc(fp, "hdrl");

    // ---- avih chunk  size=56 ----
    write_fourcc(fp, "avih");
    write_u32le(fp, 56);
    // avih 数据 @32
    write_u32le(fp, 1000000u / AVI_TARGET_FPS);  // dwMicroSecPerFrame（固定 15fps）
    write_u32le(fp, (uint32_t)(AVI_TARGET_FPS * w * h * 3u / 8u)); // dwMaxBytesPerSec
    write_u32le(fp, 0);           // dwPaddingGranularity
    write_u32le(fp, 0);           // dwFlags（无 idx1）
    write_u32le(fp, 0);           // [48] dwTotalFrames（占位）
    write_u32le(fp, 0);           // dwInitialFrames
    write_u32le(fp, 2);           // dwStreams = 2（视频 + 音频）
    write_u32le(fp, (uint32_t)(w * h * 3u)); // dwSuggestedBufferSize
    write_u32le(fp, w);           // dwWidth
    write_u32le(fp, h);           // dwHeight
    write_u32le(fp, 0); write_u32le(fp, 0);
    write_u32le(fp, 0); write_u32le(fp, 0); // dwReserved[4]

    // ---- LIST 视频 'strl'  size=116 ----
    write_fourcc(fp, "LIST");
    write_u32le(fp, 116);         // video strl LIST 大小（固定）
    write_fourcc(fp, "strl");

    // ---- strh chunk  size=56 ----
    write_fourcc(fp, "strh");
    write_u32le(fp, 56);
    // strh 数据 @108
    write_fourcc(fp, "vids");                     // +0  fccType
    write_fourcc(fp, "MJPG");                     // +4  fccHandler
    write_u32le(fp, 0);                           // +8  dwFlags
    write_u16le(fp, 0);                           // +12 wPriority
    write_u16le(fp, 0);                           // +14 wLanguage
    write_u32le(fp, 0);                           // +16 dwInitialFrames
    write_u32le(fp, 1);                           // +20 dwScale
    write_u32le(fp, AVI_TARGET_FPS);              // +24 dwRate
    write_u32le(fp, 0);                           // +28 dwStart
    write_u32le(fp, 0);                           // +32 dwLength（占位）
    write_u32le(fp, (uint32_t)(w * h * 3u));      // +36 dwSuggestedBufferSize
    write_u32le(fp, 0xffffffffu);                 // +40 dwQuality
    write_u32le(fp, 0);                           // +44 dwSampleSize
    write_u16le(fp, 0); write_u16le(fp, 0);       // +48 rcFrame.left/top
    write_u16le(fp, w); write_u16le(fp, h);       // +52 rcFrame.right/bottom

    // ---- strf chunk（BITMAPINFOHEADER）size=40 ----
    write_fourcc(fp, "strf");
    write_u32le(fp, 40);
    // BITMAPINFOHEADER @172
    write_u32le(fp, 40);                          // biSize
    write_u32le(fp, w);                           // biWidth
    write_u32le(fp, h);                           // biHeight
    write_u16le(fp, 1);                           // biPlanes
    write_u16le(fp, 24);                          // biBitCount
    write_fourcc(fp, "MJPG");                     // biCompression
    write_u32le(fp, (uint32_t)(w * h * 3u));      // biSizeImage
    write_u32le(fp, 0); write_u32le(fp, 0);       // biXPelsPerMeter / biYPelsPerMeter
    write_u32le(fp, 0); write_u32le(fp, 0);       // biClrUsed / biClrImportant

    // ---- LIST 音频 'strl'  size=92（"strl"4 + strh 64 + strf 24） ----
    // 此 LIST 起始 @212，音频 strh 数据 @232，movi LIST @312
    write_fourcc(fp, "LIST");
    write_u32le(fp, 92);          // audio strl LIST 大小
    write_fourcc(fp, "strl");

    // ---- 音频 strh chunk  size=56 ----
    write_fourcc(fp, "strh");
    write_u32le(fp, 56);
    // 音频 strh 数据 @232（AVI_AUDIO_STRH_OFFSET）
    write_fourcc(fp, "auds");                         // +0  fccType
    write_u32le(fp, 1);                               // +4  fccHandler (WAVE_FORMAT_PCM=1)
    write_u32le(fp, 0);                               // +8  dwFlags
    write_u16le(fp, 0);                               // +12 wPriority
    write_u16le(fp, 0);                               // +14 wLanguage
    write_u32le(fp, 0);                               // +16 dwInitialFrames
    write_u32le(fp, 1);                               // +20 dwScale
    write_u32le(fp, AVI_AUDIO_SAMPLE_RATE);           // +24 dwRate
    write_u32le(fp, 0);                               // +28 dwStart
    write_u32le(fp, 0);                               // +32 dwLength（占位，@264）
    write_u32le(fp, AVI_AUDIO_BUF_SIZE / 4);          // +36 dwSuggestedBufferSize
    write_u32le(fp, 0xffffffffu);                     // +40 dwQuality
    write_u32le(fp, AVI_AUDIO_BLOCK_ALIGN);           // +44 dwSampleSize
    write_u16le(fp, 0); write_u16le(fp, 0);           // +48 rcFrame.left/top
    write_u16le(fp, 0); write_u16le(fp, 0);           // +52 rcFrame.right/bottom

    // ---- 音频 strf（PCMWAVEFORMAT，16 字节）----
    write_fourcc(fp, "strf");
    write_u32le(fp, 16);
    write_u16le(fp, 1);                               // wFormatTag = WAVE_FORMAT_PCM
    write_u16le(fp, AVI_AUDIO_CHANNELS);              // nChannels = 2
    write_u32le(fp, AVI_AUDIO_SAMPLE_RATE);           // nSamplesPerSec = 16000
    write_u32le(fp, AVI_AUDIO_BYTE_RATE);             // nAvgBytesPerSec = 64000
    write_u16le(fp, AVI_AUDIO_BLOCK_ALIGN);           // nBlockAlign = 4
    write_u16le(fp, AVI_AUDIO_BITS);                  // wBitsPerSample = 16

    // ---- LIST 'movi' 起始 @312 ----
    write_fourcc(fp, "LIST");
    write_u32le(fp, 0);           // [316] movi 大小（占位）
    write_fourcc(fp, "movi");
    // 首帧数据从 @324 开始
}

// 录制结束时回填所有占位字段并关闭文件
static void avi_finalize(void)
{
    if (avi_fp == NULL) return;
    long file_end = ftell(avi_fp);

    // 回填 RIFF 总大小
    fseek(avi_fp, AVI_RIFF_SIZE_OFFSET, SEEK_SET);
    write_u32le(avi_fp, (uint32_t)(file_end - 8));

    // 回填 avih.dwTotalFrames（偏移 +16）
    fseek(avi_fp, AVI_AVIH_OFFSET + 16, SEEK_SET);
    write_u32le(avi_fp, rec_frame_count);

    // 回填 strh.dwLength（偏移 +32）
    fseek(avi_fp, AVI_STRH_OFFSET + 32, SEEK_SET);
    write_u32le(avi_fp, rec_frame_count);

    // 回填 LIST 'movi' 大小
    fseek(avi_fp, AVI_MOVI_OFFSET + 4, SEEK_SET);
    write_u32le(avi_fp, (uint32_t)(file_end - AVI_MOVI_OFFSET - 8));

    // 回填音频 strh.dwLength（总立体声采样块数）
    if (rec_audio_samples > 0) {
        fseek(avi_fp, AVI_AUDIO_DWLEN_OFFSET, SEEK_SET);
        write_u32le(avi_fp, rec_audio_samples);
    }

    // 回填实际帧率（解决固定 15fps 与实际帧率不符导致的播放速度异常）
    if (rec_frame_count > 0) {
        uint32_t elapsed_ms = (xTaskGetTickCount() - rec_start_tick) * portTICK_PERIOD_MS;
        if (elapsed_ms > 0) {
            uint32_t usec_per_frame = (elapsed_ms * 1000u) / rec_frame_count;
            // avih.dwMicroSecPerFrame
            fseek(avi_fp, AVI_AVIH_OFFSET, SEEK_SET);
            write_u32le(avi_fp, usec_per_frame);
            // 视频 strh.dwScale = elapsed_ms, dwRate = rec_frame_count * 1000
            // 这样 dwRate/dwScale = 实际帧率（单位：fps）
            fseek(avi_fp, AVI_STRH_OFFSET + 20, SEEK_SET);
            write_u32le(avi_fp, elapsed_ms);               // dwScale
            write_u32le(avi_fp, rec_frame_count * 1000u);  // dwRate
        }
    }

    // ---- 诊断日志：汇总所有关键指标 ----
    if (rec_frame_count > 0) {
        uint32_t el_ms = (xTaskGetTickCount() - rec_start_tick) * portTICK_PERIOD_MS;
        uint32_t audio_dur_ms = (rec_audio_samples * 1000u) / AVI_AUDIO_SAMPLE_RATE;
        int32_t  av_diff_ms   = (int32_t)el_ms - (int32_t)audio_dur_ms;
        uint32_t upf = (el_ms > 0) ? (el_ms * 1000u / rec_frame_count) : 0;
        ESP_LOGI(TAG, "[FINALIZE] frames=%"PRIu32" elapsed_ms=%"PRIu32""
                 " actual_fps=%"PRIu32".%02"PRIu32" usec/frame=%"PRIu32,
                 rec_frame_count, el_ms,
                 (rec_frame_count * 1000u) / el_ms,
                 ((rec_frame_count * 100000u) / el_ms) % 100,
                 upf);
        ESP_LOGI(TAG, "[FINALIZE] audio_samples=%"PRIu32" audio_dur=%"PRIu32"ms"
                 " video_dur=%"PRIu32"ms AV_diff=%"PRId32"ms",
                 rec_audio_samples, audio_dur_ms, el_ms, av_diff_ms);
        ESP_LOGI(TAG, "[FINALIZE] audio_send_ok=%"PRIu32" audio_drop=%"PRIu32""
                 " file_size=%ld B",
                 dbg_audio_send_ok, dbg_audio_send_fail, file_end);
        if (av_diff_ms > 500 || av_diff_ms < -500) {
            ESP_LOGW(TAG, "[FINALIZE] WARNING: AV sync off by %"PRId32"ms!", av_diff_ms);
        }
    }
    fclose(avi_fp);
    avi_fp = NULL;
    ESP_LOGI(TAG, "AVI finalized: %"PRIu32" frames, %ld bytes", rec_frame_count, file_end);
}

// ============================================================
//  JPEG 流式写入回调（用于拍照）
// ============================================================
static size_t jpg_write_cb(void *arg, size_t index, const void *data, size_t len)
{
    FILE *fp = (FILE *)arg;
    return fwrite(data, 1, len, fp);
}

// ============================================================
//  状态标签 timer 回调（LVGL 上下文，无需加锁）
// ============================================================
static void cam_status_timer_cb(lv_timer_t *timer)
{
    if (label_cam_status != NULL) {
        lv_label_set_text(label_cam_status, "");
    }
    lv_timer_del(timer);
    cam_status_timer = NULL;
}

// ============================================================
//  计数器初始化
// ============================================================
static void init_photo_counter(void)
{
    struct stat st;
    if (stat("/sdcard/picture", &st) != 0) { photo_counter = 0; return; }
    DIR *dir = opendir("/sdcard/picture");
    if (dir == NULL) { photo_counter = 0; return; }
    int max_num = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        int num = 0;
        if (sscanf(ent->d_name, "picture_%d.jpg", &num) == 1 && num > max_num) max_num = num;
    }
    closedir(dir);
    photo_counter = max_num;
    ESP_LOGI(TAG, "Photo counter → %d", photo_counter);
}

static void init_video_counter(void)
{
    struct stat st;
    if (stat("/sdcard/picture", &st) != 0) { video_counter = 0; return; }
    DIR *dir = opendir("/sdcard/picture");
    if (dir == NULL) { video_counter = 0; return; }
    int max_num = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        int num = 0;
        if (sscanf(ent->d_name, "video_%d.avi", &num) == 1 && num > max_num) max_num = num;
    }
    closedir(dir);
    video_counter = max_num;
    ESP_LOGI(TAG, "Video counter → %d", video_counter);
}

// ============================================================
//  无 SD 卡提示框（调用者已持 LVGL 锁或在 LVGL 上下文中）
// ============================================================
static void popup_confirm_cb(lv_event_t *e)
{
    lv_obj_t *popup = (lv_obj_t *)lv_event_get_user_data(e);
    lv_obj_del(popup);
}

static void show_no_sdcard_popup(void)
{
    lv_obj_t *popup = lv_obj_create(icon_in_obj);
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
    lv_obj_add_event_cb(btn_ok, popup_confirm_cb, LV_EVENT_CLICKED, popup);

    lv_obj_t *lbl_ok = lv_label_create(btn_ok);
    lv_label_set_text(lbl_ok, "确认");
    lv_obj_set_style_text_color(lbl_ok, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(lbl_ok, &font_alipuhui20, 0);
    lv_obj_align(lbl_ok, LV_ALIGN_CENTER, 0, 0);
}

// ============================================================
//  拍照（在 task_process_camera 中同步调用）
// ============================================================
static void do_capture(camera_fb_t *frame)
{
    ESP_LOGI(TAG, "Capture: %dx%d len=%zu", frame->width, frame->height, frame->len);

    lvgl_port_lock(0);
    if (label_cam_status != NULL) lv_label_set_text(label_cam_status, "正在保存...");
    lvgl_port_unlock();

    if (sdmmc_card == NULL) {
        esp_err_t ret = bsp_sdcard_mount();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "SD mount failed: %s", esp_err_to_name(ret));
            lvgl_port_lock(0);
            show_no_sdcard_popup();
            if (label_cam_status != NULL) lv_label_set_text(label_cam_status, "");
            lvgl_port_unlock();
            return;
        }
        init_photo_counter();
    }

    struct stat st;
    if (stat("/sdcard/picture", &st) != 0) {
        if (mkdir("/sdcard/picture", 0755) != 0) {
            ESP_LOGE(TAG, "mkdir /sdcard/picture failed");
            lvgl_port_lock(0);
            if (label_cam_status != NULL) lv_label_set_text(label_cam_status, "目录创建失败");
            lvgl_port_unlock();
            return;
        }
    }

    char filepath[64];
    do {
        photo_counter++;
        snprintf(filepath, sizeof(filepath), "/sdcard/picture/picture_%03d.jpg", photo_counter);
    } while (stat(filepath, &st) == 0);

    FILE *fp = fopen(filepath, "wb");
    bool save_ok = false;
    if (fp != NULL) {
        save_ok = frame2jpg_cb(frame, 80, jpg_write_cb, fp);
        fclose(fp);
        if (!save_ok) { remove(filepath); photo_counter--; }
        else ESP_LOGI(TAG, "Photo saved: %s", filepath);
    } else {
        ESP_LOGE(TAG, "Cannot open: %s", filepath);
    }

    lvgl_port_lock(0);
    if (label_cam_status != NULL) {
        if (save_ok) {
            const char *fname = strrchr(filepath, '/');
            lv_label_set_text_fmt(label_cam_status, "已保存 %s", fname ? fname + 1 : filepath);
        } else {
            lv_label_set_text(label_cam_status, "保存失败");
        }
        if (cam_status_timer != NULL) lv_timer_del(cam_status_timer);
        cam_status_timer = lv_timer_create(cam_status_timer_cb, 2000, NULL);
    }
    lvgl_port_unlock();
}

// ============================================================
//  相册 / 照片查看器
// ============================================================
static void btn_viewer_close_cb(lv_event_t *e)
{
    if (viewer_rgb_buf != NULL) { heap_caps_free(viewer_rgb_buf); viewer_rgb_buf = NULL; }
    if (viewer_obj != NULL) { lv_obj_del(viewer_obj); viewer_obj = NULL; }
}

static void task_view_photo(void *arg)
{
    ESP_LOGI(TAG, "Loading photo: %s", view_filepath);

    FILE *fp = fopen(view_filepath, "rb");
    if (fp == NULL) {
        ESP_LOGE(TAG, "Cannot open: %s", view_filepath);
        lvgl_port_lock(0);
        if (viewer_obj != NULL) { lv_obj_del(viewer_obj); viewer_obj = NULL; }
        lvgl_port_unlock();
        view_task_running = false;
        vTaskDelete(NULL);
        return;
    }
    fseek(fp, 0, SEEK_END);
    long jpg_size = ftell(fp);
    fseek(fp, 0, SEEK_SET);

    uint8_t *jpeg_buf = heap_caps_malloc((size_t)jpg_size, MALLOC_CAP_SPIRAM);
    if (jpeg_buf == NULL) {
        fclose(fp);
        lvgl_port_lock(0);
        if (viewer_obj != NULL) { lv_obj_del(viewer_obj); viewer_obj = NULL; }
        lvgl_port_unlock();
        view_task_running = false;
        vTaskDelete(NULL);
        return;
    }
    fread(jpeg_buf, 1, (size_t)jpg_size, fp);
    fclose(fp);

    uint8_t *rgb_buf = heap_caps_malloc(320 * 240 * 2, MALLOC_CAP_SPIRAM);
    if (rgb_buf == NULL) {
        heap_caps_free(jpeg_buf);
        lvgl_port_lock(0);
        if (viewer_obj != NULL) { lv_obj_del(viewer_obj); viewer_obj = NULL; }
        lvgl_port_unlock();
        view_task_running = false;
        vTaskDelete(NULL);
        return;
    }

    esp_jpeg_image_cfg_t jpeg_cfg = {
        .indata      = jpeg_buf,
        .indata_size = (uint32_t)jpg_size,
        .outbuf      = rgb_buf,
        .outbuf_size = 320 * 240 * 2,
        .out_format  = JPEG_IMAGE_FORMAT_RGB565,
        .out_scale   = JPEG_IMAGE_SCALE_0,
        .flags       = { .swap_color_bytes = 1 },
    };
    esp_jpeg_image_output_t out_info = {0};
    esp_err_t ret = esp_jpeg_decode(&jpeg_cfg, &out_info);
    heap_caps_free(jpeg_buf);

    if (ret != ESP_OK) {
        heap_caps_free(rgb_buf);
        lvgl_port_lock(0);
        if (viewer_obj != NULL) { lv_obj_del(viewer_obj); viewer_obj = NULL; }
        lvgl_port_unlock();
        view_task_running = false;
        vTaskDelete(NULL);
        return;
    }

    viewer_rgb_buf                    = rgb_buf;
    viewer_img_dsc.header.cf          = LV_IMG_CF_TRUE_COLOR;
    viewer_img_dsc.header.always_zero = 0;
    viewer_img_dsc.header.reserved    = 0;
    viewer_img_dsc.header.w           = out_info.width;
    viewer_img_dsc.header.h           = out_info.height;
    viewer_img_dsc.data_size          = out_info.output_len;
    viewer_img_dsc.data               = rgb_buf;

    lvgl_port_lock(0);
    if (viewer_obj != NULL) { lv_obj_del(viewer_obj); }
    viewer_obj = lv_obj_create(lv_scr_act());
    lv_obj_set_size(viewer_obj, 320, 240);
    lv_obj_set_pos(viewer_obj, 0, 0);
    lv_obj_set_style_bg_color(viewer_obj, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(viewer_obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(viewer_obj, 0, 0);
    lv_obj_set_style_pad_all(viewer_obj, 0, 0);
    lv_obj_set_style_radius(viewer_obj, 0, 0);
    lv_obj_clear_flag(viewer_obj, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *img_view = lv_img_create(viewer_obj);
    lv_img_set_src(img_view, &viewer_img_dsc);
    lv_obj_set_pos(img_view, 0, 0);
    lv_obj_set_size(img_view, (lv_coord_t)out_info.width, (lv_coord_t)out_info.height);

    lv_obj_t *btn_close = lv_btn_create(viewer_obj);
    lv_obj_align(btn_close, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_size(btn_close, 60, 36);
    lv_obj_set_style_border_width(btn_close, 0, 0);
    lv_obj_set_style_pad_all(btn_close, 0, 0);
    lv_obj_set_style_bg_opa(btn_close, LV_OPA_40, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn_close, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_close, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_close, btn_viewer_close_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_close = lv_label_create(btn_close);
    lv_label_set_text(lbl_close, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_close, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_close, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_close, LV_ALIGN_CENTER, 0, 0);
    lvgl_port_unlock();

    view_task_running = false;
    vTaskDelete(NULL);
}

static void album_file_btn_cb(lv_event_t *e)
{
    if (view_task_running) return;

    const char *file_name = lv_list_get_btn_text(lv_obj_get_parent(e->target), e->target);
    snprintf(view_filepath, sizeof(view_filepath), "/sdcard/picture/%s", file_name);

    viewer_obj = lv_obj_create(lv_scr_act());
    lv_obj_set_size(viewer_obj, 320, 240);
    lv_obj_set_pos(viewer_obj, 0, 0);
    lv_obj_set_style_bg_color(viewer_obj, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(viewer_obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(viewer_obj, 0, 0);
    lv_obj_set_style_pad_all(viewer_obj, 0, 0);
    lv_obj_set_style_radius(viewer_obj, 0, 0);
    lv_obj_clear_flag(viewer_obj, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lbl_loading = lv_label_create(viewer_obj);
    lv_label_set_text(lbl_loading, "加载中...");
    lv_obj_set_style_text_color(lbl_loading, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(lbl_loading, &font_alipuhui20, 0);
    lv_obj_align(lbl_loading, LV_ALIGN_CENTER, 0, 0);

    view_task_running = true;
    xTaskCreatePinnedToCore(task_view_photo, "task_view_photo", 8 * 1024, NULL, 4, NULL, 1);
}

static void build_album_list(lv_obj_t *list)
{
    struct stat st;
    bool has_items = false;

    if (stat("/sdcard/picture", &st) == 0) {
        DIR *dir = opendir("/sdcard/picture");
        if (dir != NULL) {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                if (ent->d_type != DT_REG) continue;
                const char *ext = strrchr(ent->d_name, '.');
                if (ext == NULL) continue;
                if (strcmp(ext, ".jpg") != 0 && strcmp(ext, ".jpeg") != 0 &&
                    strcmp(ext, ".JPG") != 0 && strcmp(ext, ".JPEG") != 0) continue;
                lv_obj_t *btn = lv_list_add_btn(list, LV_SYMBOL_IMAGE, ent->d_name);
                lv_obj_add_event_cb(btn, album_file_btn_cb, LV_EVENT_CLICKED, NULL);
                has_items = true;
            }
            closedir(dir);
        }
    }

    if (!has_items) {
        lv_obj_t *empty_label = lv_label_create(list);
        lv_label_set_text(empty_label, "暂无照片");
        lv_obj_set_style_text_font(empty_label, &font_alipuhui20, 0);
        lv_obj_set_style_text_color(empty_label, lv_color_hex(0x888888), 0);
        lv_obj_align(empty_label, LV_ALIGN_CENTER, 0, 0);
    }
}

static void btn_album_close_cb(lv_event_t *e)
{
    if (album_obj != NULL) { lv_obj_del(album_obj); album_obj = NULL; }
}

static void btn_album_open_cb(lv_event_t *e)
{
    if (sdmmc_card == NULL) {
        esp_err_t ret = bsp_sdcard_mount();
        if (ret != ESP_OK) { show_no_sdcard_popup(); return; }
        init_photo_counter();
        init_video_counter();
    }

    album_obj = lv_obj_create(lv_scr_act());
    lv_obj_set_size(album_obj, 320, 240);
    lv_obj_set_pos(album_obj, 0, 0);
    lv_obj_set_style_bg_color(album_obj, lv_color_hex(0xf5f5f5), 0);
    lv_obj_set_style_bg_opa(album_obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(album_obj, 0, 0);
    lv_obj_set_style_pad_all(album_obj, 0, 0);
    lv_obj_set_style_radius(album_obj, 0, 0);
    lv_obj_clear_flag(album_obj, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title_bar = lv_obj_create(album_obj);
    lv_obj_set_size(title_bar, 320, 40);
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
    lv_obj_add_event_cb(btn_back, btn_album_close_cb, LV_EVENT_CLICKED, NULL);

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

    lv_obj_t *file_list = lv_list_create(album_obj);
    lv_obj_set_size(file_list, 320, 200);
    lv_obj_set_pos(file_list, 0, 40);
    lv_obj_set_style_border_width(file_list, 0, 0);
    lv_obj_set_style_radius(file_list, 0, 0);

    build_album_list(file_list);
}

// ============================================================
//  录制控制回调（LVGL 事件上下文，无需加锁）
// ============================================================

// 1 秒计时 timer 回调：刷新录制时长，检测 5 分钟超时
static void rec_timer_cb(lv_timer_t *t)
{
    if (rec_state != REC_RECORDING) return;

    uint32_t elapsed_s = (xTaskGetTickCount() - rec_start_tick) / configTICK_RATE_HZ;
    uint32_t h = elapsed_s / 3600u;
    uint32_t m = (elapsed_s % 3600u) / 60u;
    uint32_t s = elapsed_s % 60u;

    if (label_rec_status != NULL) {
        lv_label_set_text_fmt(label_rec_status, "● REC %02"PRIu32":%02"PRIu32":%02"PRIu32, h, m, s);
    }

    // 5 分钟安全上限
    if (elapsed_s >= 300u) {
        ESP_LOGI(TAG, "Recording timeout: 5 min limit reached");
        rec_state = REC_FINALIZING;
    }
}

// 录制 / 停止按钮回调
static void btn_record_cb(lv_event_t *e)
{
    if (rec_state == REC_IDLE) {
        // ---- 开始录制 ----
        if (sdmmc_card == NULL) {
            esp_err_t ret = bsp_sdcard_mount();
            if (ret != ESP_OK) {
                show_no_sdcard_popup();
                return;
            }
            init_photo_counter();
            init_video_counter();
        }

        struct stat st;
        if (stat("/sdcard/picture", &st) != 0) {
            if (mkdir("/sdcard/picture", 0755) != 0) {
                ESP_LOGE(TAG, "mkdir /sdcard/picture failed");
                return;
            }
        }

        char filepath[64];
        do {
            video_counter++;
            snprintf(filepath, sizeof(filepath), "/sdcard/picture/video_%03d.avi", video_counter);
        } while (stat(filepath, &st) == 0);

        FILE *fp = fopen(filepath, "wb");
        if (fp == NULL) {
            ESP_LOGE(TAG, "Cannot create video file: %s", filepath);
            video_counter--;
            return;
        }

        avi_write_header(fp, 320, 240);
        fflush(fp);  // 确保头部落盘

        // avi_fp 就绪后立即设置 rec_state，确保音频任务启动时已进入 RECORDING 状态
        avi_fp          = fp;
        rec_frame_count = 0;
        rec_start_tick  = xTaskGetTickCount();
        last_rec_tick   = rec_start_tick;
        rec_state       = REC_RECORDING;  // 必须在音频任务创建之前设置，避免竞态

        // 创建音频 StreamBuffer 并启动采集任务（Core 0，优先级 6）
        // 注：无需任何 I2S/ES7210 初始化，bsp_codec_init() 在 main.c 启动时已完成
        audio_stream_buf   = xStreamBufferCreate(AVI_AUDIO_BUF_SIZE, 1);
        rec_audio_samples  = 0;
        audio_task_handle  = NULL;
        dbg_audio_send_ok   = 0;  // 诊断计数器清零
        dbg_audio_send_fail = 0;
        xTaskCreatePinnedToCore(task_audio_record, "task_audio_rec",
                                4 * 1024, NULL, 6, &audio_task_handle, 0);

        // 创建三缓冲队列并启动写入任务（Core 0，优先级 3）
        // 空闲队列初始放入所有槽索引（0/1/2），写入任务编码完毕后归还
        s_rec_ready_queue = xQueueCreate(REC_BUF_COUNT + 1, sizeof(uint8_t));
        s_rec_free_queue  = xQueueCreate(REC_BUF_COUNT,     sizeof(uint8_t));
        for (uint8_t i = 0; i < REC_BUF_COUNT; i++) {
            xQueueSend(s_rec_free_queue, &i, 0);
        }
        s_write_task_handle = NULL;
        xTaskCreatePinnedToCore(task_record_write, "task_rec_write",
                                12 * 1024, NULL, 4, &s_write_task_handle, 1);

        // 更新按钮：变红 + 停止符号
        if (btn_record_obj != NULL) {
            lv_obj_set_style_bg_color(btn_record_obj, lv_color_hex(0xff4444), LV_PART_MAIN);
        }
        if (lbl_record_icon != NULL) {
            lv_label_set_text(lbl_record_icon, LV_SYMBOL_STOP);
        }
        // 录制期间禁用快门，防止 SD 卡写冲突
        if (btn_shutter_obj != NULL) {
            lv_obj_add_state(btn_shutter_obj, LV_STATE_DISABLED);
        }
        // 显示录制状态标签
        if (label_rec_status != NULL) {
            lv_label_set_text(label_rec_status, "● REC 00:00:00");
            lv_obj_clear_flag(label_rec_status, LV_OBJ_FLAG_HIDDEN);
        }
        rec_timer = lv_timer_create(rec_timer_cb, 1000, NULL);

        ESP_LOGI(TAG, "Recording started: %s", filepath);
        // rec_state 已在音频任务创建前设置，此处无需重复赋值

    } else if (rec_state == REC_RECORDING) {
        // ---- 请求停止（preview task 负责 finalize）----
        ESP_LOGI(TAG, "Stop recording requested");
        // 禁用按钮防止重复触发
        if (btn_record_obj != NULL) {
            lv_obj_add_state(btn_record_obj, LV_STATE_DISABLED);
        }
        rec_state = REC_FINALIZING;
    }
}

// ============================================================
//  音频采集任务（运行在 Core 0，直接使用已初始化的 BSP 录音通道）
//  不需要任何 I2S/ES7210 初始化：bsp_codec_init() 在 main.c 启动时已完成
// ============================================================
static void task_audio_record(void *arg)
{
    ESP_LOGI(TAG, "Audio task started on core %d", xPortGetCoreID());

    while (rec_state == REC_RECORDING) {
        // 读取 4 声道原始 PCM：256 帧 × 4ch × 2B = 2048 字节
        esp_err_t ret = bsp_get_feed_data(true, s_raw4ch_buf, (int)sizeof(s_raw4ch_buf));
        if (ret != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        // 提取 CH0（左）+ CH1（右），跳过 CH2/CH3
        for (int i = 0; i < 256; i++) {
            s_stereo_buf[2 * i]     = s_raw4ch_buf[4 * i];
            s_stereo_buf[2 * i + 1] = s_raw4ch_buf[4 * i + 1];
        }
        // 送入 StreamBuffer，timeout=0：满时直接丢弃，避免阻塞视频任务
        size_t sent = xStreamBufferSend(audio_stream_buf, s_stereo_buf, sizeof(s_stereo_buf), 0);
        if (sent == sizeof(s_stereo_buf)) {
            dbg_audio_send_ok++;
        } else {
            dbg_audio_send_fail++;
            // 首次及每100次丢弃时打印警告
            if (dbg_audio_send_fail == 1 || dbg_audio_send_fail % 100 == 0) {
                ESP_LOGW(TAG, "[AUDIO] StreamBuffer FULL, drop#%"PRIu32" buf_free=%u B",
                         dbg_audio_send_fail,
                         (unsigned)xStreamBufferSpacesAvailable(audio_stream_buf));
            }
        }
        // 每 ~5 秒打印一次统计（5000ms / 16ms ≈ 313次调用）
        uint32_t _total = dbg_audio_send_ok + dbg_audio_send_fail;
        if (_total > 0 && _total % 313 == 0) {
            ESP_LOGI(TAG, "[AUDIO STAT] ok=%"PRIu32" drop=%"PRIu32" buf_used=%u B",
                     dbg_audio_send_ok, dbg_audio_send_fail,
                     (unsigned)xStreamBufferBytesAvailable(audio_stream_buf));
        }
    }

    audio_task_handle = NULL;
    uint32_t _drop_rate = (dbg_audio_send_ok + dbg_audio_send_fail > 0)
        ? (dbg_audio_send_fail * 100u) / (dbg_audio_send_ok + dbg_audio_send_fail) : 0;
    ESP_LOGI(TAG, "[AUDIO EXIT] ok=%"PRIu32" drop=%"PRIu32" drop_rate=%"PRIu32"%%",
             dbg_audio_send_ok, dbg_audio_send_fail, _drop_rate);
    vTaskDelete(NULL);
}

// ============================================================
//  写入任务（Core 0，优先级 3）：专责 JPEG 编码 + SD 写入 + 音频排空
//  采用三缓冲队列方案：从 s_rec_ready_queue 获取帧索引，编码后归还 s_rec_free_queue
//  哨兵值 0xFF 表示停止信号（保证队列中所有真实帧先于哨兵处理完毕再退出）
// ============================================================
static void task_record_write(void *arg)
{
    ESP_LOGI(TAG, "Write task started on core %d", xPortGetCoreID());

    camera_fb_t rec_fb;
    memset(&rec_fb, 0, sizeof(rec_fb));
    rec_fb.width  = 320;
    rec_fb.height = 240;
    rec_fb.len    = 320u * 240u * 2u;
    rec_fb.format = PIXFORMAT_RGB565;

    while (true) {
        uint8_t buf_idx = 0xFF;
        xQueueReceive(s_rec_ready_queue, &buf_idx, portMAX_DELAY);

        // 0xFF 为哨兵：所有真实帧已处理完毕，退出
        if (buf_idx >= REC_BUF_COUNT) break;

        rec_fb.buf = s_rec_bufs[buf_idx];

        if (avi_fp != NULL && rec_fb.buf != NULL) {
            uint8_t *jpg_buf = NULL;
            size_t   jpg_len = 0;
            if (frame2jpg(&rec_fb, 60, &jpg_buf, &jpg_len)) {
                write_fourcc(avi_fp, "00dc");
                write_u32le(avi_fp, (uint32_t)jpg_len);
                fwrite(jpg_buf, 1, jpg_len, avi_fp);
                if (jpg_len & 1u) fputc(0, avi_fp);
                free(jpg_buf);
                rec_frame_count++;

                // 排空所有积累的音频
                if (audio_stream_buf != NULL) {
                    size_t avail = xStreamBufferBytesAvailable(audio_stream_buf);
                    while (avail >= (size_t)AVI_AUDIO_BLOCK_ALIGN) {
                        size_t to_get = (avail > sizeof(s_audio_drain_buf))
                                        ? sizeof(s_audio_drain_buf) : avail;
                        to_get = (to_get / AVI_AUDIO_BLOCK_ALIGN) * AVI_AUDIO_BLOCK_ALIGN;
                        size_t got = xStreamBufferReceive(audio_stream_buf,
                                                          s_audio_drain_buf, to_get, 0);
                        got = (got / AVI_AUDIO_BLOCK_ALIGN) * AVI_AUDIO_BLOCK_ALIGN;
                        if (got == 0) break;
                        write_fourcc(avi_fp, "01wb");
                        write_u32le(avi_fp, (uint32_t)got);
                        fwrite(s_audio_drain_buf, 1, got, avi_fp);
                        if (got & 1u) fputc(0, avi_fp);
                        rec_audio_samples += got / AVI_AUDIO_BLOCK_ALIGN;
                        avail = xStreamBufferBytesAvailable(audio_stream_buf);
                    }
                }
                ESP_LOGD(TAG, "[FRAME %"PRIu32"] jpg=%zuB audio_smp=%"PRIu32,
                         rec_frame_count, jpg_len, rec_audio_samples);
            } else {
                ESP_LOGE(TAG, "[WRITE TASK] frame2jpg failed at frame %"PRIu32, rec_frame_count);
            }
        }

        // 归还缓冲槽
        xQueueSend(s_rec_free_queue, &buf_idx, portMAX_DELAY);
    }

    ESP_LOGI(TAG, "Write task exiting: frames=%"PRIu32, rec_frame_count);
    s_write_task_handle = NULL;
    vTaskDelete(NULL);
}

// ============================================================
//  摄像头预览任务（同时处理拍照 / 录制 / 收尾）
// ============================================================
static void task_process_camera(void *arg)
{
    ESP_LOGI(TAG, "Preview task started on core %d", xPortGetCoreID());

    while (icon_flag == 4) {
        camera_fb_t *frame = esp_camera_fb_get();
        if (frame == NULL) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        // ① 快门拍照（录制中禁用，避免 SD 卡写冲突）
        if (capture_requested && rec_state == REC_IDLE) {
            capture_requested = false;
            do_capture(frame);
        }

        // ② 以目标帧率触发录制帧（非阻塞：取空闲槽 → memcpy → 放入就绪队列）
        // 若三个槽均被写入任务占用（SD 写入堵塞），则跳过本帧（预览不受影响）
        if (rec_state == REC_RECORDING && avi_fp != NULL) {
            uint32_t now = xTaskGetTickCount();
            if ((now - last_rec_tick) >= pdMS_TO_TICKS(1000u / AVI_TARGET_FPS)) {
                // 关键修复：使用 += 而非 = now，防止摄像头帧率（如20fps）与目标帧率（15fps）
                // 不整除时触发大规模丢帧（= now 时每2帧录1帧=10fps；+= 时~14.7fps）
                last_rec_tick += pdMS_TO_TICKS(1000u / AVI_TARGET_FPS);
                // 防漂移：若落后超过25ms（发生长时间停顿后），重置到当前-1帧窗口
                if ((int32_t)(now - last_rec_tick) > (int32_t)pdMS_TO_TICKS(1000u / AVI_TARGET_FPS + 25u)) {
                    last_rec_tick = now - pdMS_TO_TICKS(1000u / AVI_TARGET_FPS);
                }
                uint8_t buf_idx;
                if (s_rec_free_queue != NULL &&
                    xQueueReceive(s_rec_free_queue, &buf_idx, 0) == pdTRUE) {
                    memcpy(s_rec_bufs[buf_idx], frame->buf, 320u * 240u * 2u);
                    xQueueSend(s_rec_ready_queue, &buf_idx, 0);
                }
            }
        }

        // ③ 完成录制
        if (rec_state == REC_FINALIZING) {
            // 步骤1：向就绪队列推入哨兵（0xFF），写入任务处理完所有已积压帧后看到哨兵才退出
            if (s_write_task_handle != NULL && s_rec_ready_queue != NULL) {
                uint8_t sentinel = 0xFF;
                xQueueSend(s_rec_ready_queue, &sentinel, pdMS_TO_TICKS(5000));
                while (s_write_task_handle != NULL) { vTaskDelay(pdMS_TO_TICKS(10)); }
            }
            if (s_rec_ready_queue != NULL) { vQueueDelete(s_rec_ready_queue); s_rec_ready_queue = NULL; }
            if (s_rec_free_queue  != NULL) { vQueueDelete(s_rec_free_queue);  s_rec_free_queue  = NULL; }

            // 步骤2：等待音频采集任务自然退出
            while (audio_task_handle != NULL) { vTaskDelay(pdMS_TO_TICKS(10)); }

            // 步骤3：排空 StreamBuffer 中剩余的音频数据
            if (audio_stream_buf != NULL && avi_fp != NULL) {
                size_t avail = xStreamBufferBytesAvailable(audio_stream_buf);
                while (avail >= (size_t)AVI_AUDIO_BLOCK_ALIGN) {
                    size_t to_get = (avail > sizeof(s_audio_drain_buf))
                                    ? sizeof(s_audio_drain_buf) : avail;
                    to_get = (to_get / AVI_AUDIO_BLOCK_ALIGN) * AVI_AUDIO_BLOCK_ALIGN;
                    size_t got = xStreamBufferReceive(audio_stream_buf,
                                                      s_audio_drain_buf, to_get, 0);
                    got = (got / AVI_AUDIO_BLOCK_ALIGN) * AVI_AUDIO_BLOCK_ALIGN;
                    if (got == 0) break;
                    write_fourcc(avi_fp, "01wb");
                    write_u32le(avi_fp, (uint32_t)got);
                    fwrite(s_audio_drain_buf, 1, got, avi_fp);
                    if (got & 1u) fputc(0, avi_fp);
                    rec_audio_samples += got / AVI_AUDIO_BLOCK_ALIGN;
                    avail = xStreamBufferBytesAvailable(audio_stream_buf);
                }
                vStreamBufferDelete(audio_stream_buf);
                audio_stream_buf = NULL;
            }

            avi_finalize();

            lvgl_port_lock(0);
            if (rec_timer != NULL) { lv_timer_del(rec_timer); rec_timer = NULL; }
            if (label_rec_status != NULL) lv_obj_add_flag(label_rec_status, LV_OBJ_FLAG_HIDDEN);
            if (btn_record_obj != NULL) {
                lv_obj_set_style_bg_color(btn_record_obj, lv_color_hex(0xcc0000), LV_PART_MAIN);
                lv_obj_clear_state(btn_record_obj, LV_STATE_DISABLED);
            }
            if (lbl_record_icon != NULL) {
                lv_label_set_text(lbl_record_icon, LV_SYMBOL_VIDEO);
            }
            if (btn_shutter_obj != NULL) {
                lv_obj_clear_state(btn_shutter_obj, LV_STATE_DISABLED);
            }
            lvgl_port_unlock();

            rec_state = REC_IDLE;
        }

        // ④ 预览刷新（先 memcpy 到独立缓冲，再归还 frame，消除 DMA 并发读写撕裂）
        if (s_preview_buf != NULL) {
            memcpy(s_preview_buf, frame->buf, 320u * 240u * 2u);
            esp_camera_fb_return(frame);
            img_camera_dsc.data = s_preview_buf;
        } else {
            img_camera_dsc.data = frame->buf;
            esp_camera_fb_return(frame);
        }
        lv_img_set_src(img_camera, &img_camera_dsc);
    }

    ESP_LOGI(TAG, "Preview task exiting (icon_flag=%d)", icon_flag);

    // 若退出时仍在录制（用户按回退），此处做最终收尾
    if ((rec_state == REC_RECORDING || rec_state == REC_FINALIZING) && avi_fp != NULL) {
        ESP_LOGI(TAG, "Finalizing AVI on exit...");
        // 先停止写入任务（发哨兵，等其排空队列后退出）
        if (s_write_task_handle != NULL && s_rec_ready_queue != NULL) {
            uint8_t sentinel = 0xFF;
            xQueueSend(s_rec_ready_queue, &sentinel, pdMS_TO_TICKS(5000));
            while (s_write_task_handle != NULL) { vTaskDelay(pdMS_TO_TICKS(10)); }
        }
        if (s_rec_ready_queue != NULL) { vQueueDelete(s_rec_ready_queue); s_rec_ready_queue = NULL; }
        if (s_rec_free_queue  != NULL) { vQueueDelete(s_rec_free_queue);  s_rec_free_queue  = NULL; }
        // 等待音频任务退出
        while (audio_task_handle != NULL) { vTaskDelay(pdMS_TO_TICKS(10)); }
        // 释放 StreamBuffer
        if (audio_stream_buf != NULL) {
            vStreamBufferDelete(audio_stream_buf);
            audio_stream_buf = NULL;
        }
        avi_finalize();
    }
    rec_state = REC_IDLE;

    // 等待查看任务结束
    while (view_task_running) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    // 释放预览缓冲和三个录制帧缓冲
    if (s_preview_buf != NULL) { heap_caps_free(s_preview_buf); s_preview_buf = NULL; }
    for (int _i = 0; _i < REC_BUF_COUNT; _i++) {
        if (s_rec_bufs[_i] != NULL) { heap_caps_free(s_rec_bufs[_i]); s_rec_bufs[_i] = NULL; }
    }

    lvgl_port_lock(0);
    // 清理 timers
    if (cam_status_timer != NULL) { lv_timer_del(cam_status_timer); cam_status_timer = NULL; }
    if (rec_timer != NULL)        { lv_timer_del(rec_timer);        rec_timer = NULL; }
    // 释放解码缓冲区
    if (viewer_rgb_buf != NULL)   { heap_caps_free(viewer_rgb_buf); viewer_rgb_buf = NULL; }
    // 删除覆盖层
    if (viewer_obj != NULL)       { lv_obj_del(viewer_obj); viewer_obj = NULL; }
    if (album_obj != NULL)        { lv_obj_del(album_obj);  album_obj = NULL; }
    lv_obj_del(icon_in_obj);
    label_cam_status  = NULL;
    label_rec_status  = NULL;
    btn_record_obj    = NULL;
    lbl_record_icon   = NULL;
    btn_shutter_obj   = NULL;
    lvgl_port_unlock();

    esp_camera_deinit();
    dvp_pwdn(1);
    vTaskDelete(NULL);
}

// ============================================================
//  按钮事件处理
// ============================================================
static void btn_shutter_cb(lv_event_t *e)
{
    if (capture_requested) return;   // 上次未处理完
    if (rec_state != REC_IDLE) return; // 录制中禁用
    capture_requested = true;
}

static void btn_camback_cb(lv_event_t *e)
{
    // 若正在录制，先触发 finalize（preview task 或退出后处理）
    if (rec_state == REC_RECORDING) {
        rec_state = REC_FINALIZING;
    }
    icon_flag = 0;
}

// ============================================================
//  进入摄像头应用
// ============================================================
void camera_event_handler(lv_event_t *e)
{
    ESP_LOGI(TAG, "Entering camera app");
    bsp_camera_init();

    // 分配预览专用缓冲（150KB PSRAM，防撕裂）和三个录制帧缓冲（防果冻+吸收SD毛刺）
    if (s_preview_buf == NULL) {
        s_preview_buf = heap_caps_malloc(320u * 240u * 2u, MALLOC_CAP_SPIRAM);
        if (s_preview_buf == NULL) ESP_LOGE(TAG, "s_preview_buf alloc failed");
    }
    for (int _i = 0; _i < REC_BUF_COUNT; _i++) {
        if (s_rec_bufs[_i] == NULL) {
            s_rec_bufs[_i] = heap_caps_malloc(320u * 240u * 2u, MALLOC_CAP_SPIRAM);
            if (s_rec_bufs[_i] == NULL) ESP_LOGE(TAG, "s_rec_bufs[%d] alloc failed", _i);
        }
    }

    if (sdmmc_card != NULL) {
        init_photo_counter();
        init_video_counter();
    } else {
        photo_counter = 0;
        video_counter = 0;
    }
    capture_requested = false;
    view_task_running = false;
    rec_state         = REC_IDLE;
    avi_fp            = NULL;

    static lv_style_t style;
    lv_style_init(&style);
    lv_style_set_radius(&style, 10);
    lv_style_set_bg_opa(&style, LV_OPA_COVER);
    lv_style_set_bg_color(&style, lv_color_hex(0xcccccc));
    lv_style_set_border_width(&style, 0);
    lv_style_set_pad_all(&style, 0);
    lv_style_set_width(&style, 320);
    lv_style_set_height(&style, 240);

    icon_in_obj = lv_obj_create(lv_scr_act());
    lv_obj_add_style(icon_in_obj, &style, 0);

    // 预览图像（全屏背景）
    img_camera = lv_img_create(icon_in_obj);
    lv_obj_set_pos(img_camera, 0, 0);
    lv_obj_set_size(img_camera, 320, 240);

    // 返回按钮（左上角）
    lv_obj_t *btn_back = lv_btn_create(icon_in_obj);
    lv_obj_align(btn_back, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_size(btn_back, 60, 30);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, btn_camback_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label_back = lv_label_create(btn_back);
    lv_label_set_text(label_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(label_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(label_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(label_back, LV_ALIGN_CENTER, -10, 0);

    // 录制状态标签（右上角，默认隐藏）
    label_rec_status = lv_label_create(icon_in_obj);
    lv_label_set_text(label_rec_status, "");
    lv_obj_set_style_text_color(label_rec_status, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(label_rec_status, &lv_font_montserrat_20, 0);
    lv_obj_set_style_bg_color(label_rec_status, lv_color_hex(0xdd0000), 0);
    lv_obj_set_style_bg_opa(label_rec_status, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(label_rec_status, 6, 0);
    lv_obj_set_style_pad_ver(label_rec_status, 2, 0);
    lv_obj_set_style_radius(label_rec_status, 4, 0);
    lv_obj_align(label_rec_status, LV_ALIGN_TOP_RIGHT, -4, 4);
    lv_obj_add_flag(label_rec_status, LV_OBJ_FLAG_HIDDEN);  // 待录制时再显示

    // ---- 底部工具栏（三个按钮）----
    // 相册按钮（底部最左）
    lv_obj_t *btn_album = lv_btn_create(icon_in_obj);
    lv_obj_align(btn_album, LV_ALIGN_BOTTOM_LEFT, 10, -14);
    lv_obj_set_size(btn_album, 46, 46);
    lv_obj_set_style_radius(btn_album, 23, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn_album, lv_color_hex(0x444444), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn_album, LV_OPA_70, LV_PART_MAIN);
    lv_obj_set_style_border_color(btn_album, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_border_width(btn_album, 1, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_album, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_album, btn_album_open_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label_album = lv_label_create(btn_album);
    lv_label_set_text(label_album, LV_SYMBOL_IMAGE);
    lv_obj_set_style_text_font(label_album, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(label_album, lv_color_hex(0xffffff), 0);
    lv_obj_align(label_album, LV_ALIGN_CENTER, 0, 0);

    // 录制按钮（底部居左中，深红色）
    btn_record_obj = lv_btn_create(icon_in_obj);
    lv_obj_align(btn_record_obj, LV_ALIGN_BOTTOM_LEFT, 66, -14);
    lv_obj_set_size(btn_record_obj, 46, 46);
    lv_obj_set_style_radius(btn_record_obj, 23, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn_record_obj, lv_color_hex(0xcc0000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn_record_obj, LV_OPA_90, LV_PART_MAIN);
    lv_obj_set_style_border_color(btn_record_obj, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_border_width(btn_record_obj, 1, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_record_obj, LV_OPA_TRANSP, LV_PART_MAIN);
    // 禁用状态样式（finalize 过渡期）
    lv_obj_set_style_bg_opa(btn_record_obj, LV_OPA_40, LV_PART_MAIN | LV_STATE_DISABLED);
    lv_obj_add_event_cb(btn_record_obj, btn_record_cb, LV_EVENT_CLICKED, NULL);

    lbl_record_icon = lv_label_create(btn_record_obj);
    lv_label_set_text(lbl_record_icon, LV_SYMBOL_VIDEO);
    lv_obj_set_style_text_font(lbl_record_icon, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_record_icon, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_record_icon, LV_ALIGN_CENTER, 0, 0);

    // 快门按钮（底部右侧，圆形白色半透明）
    btn_shutter_obj = lv_btn_create(icon_in_obj);
    lv_obj_align(btn_shutter_obj, LV_ALIGN_BOTTOM_RIGHT, -10, -10);
    lv_obj_set_size(btn_shutter_obj, 60, 60);
    lv_obj_set_style_radius(btn_shutter_obj, 30, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn_shutter_obj, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn_shutter_obj, LV_OPA_70, LV_PART_MAIN);
    lv_obj_set_style_border_color(btn_shutter_obj, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_border_width(btn_shutter_obj, 2, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_shutter_obj, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn_shutter_obj, LV_OPA_20, LV_PART_MAIN | LV_STATE_DISABLED);
    lv_obj_add_event_cb(btn_shutter_obj, btn_shutter_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label_shutter = lv_label_create(btn_shutter_obj);
    lv_label_set_text(label_shutter, LV_SYMBOL_IMAGE);
    lv_obj_set_style_text_font(label_shutter, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(label_shutter, lv_color_hex(0x333333), 0);
    lv_obj_align(label_shutter, LV_ALIGN_CENTER, 0, 0);

    // 拍照状态提示标签（快门按钮上方）
    label_cam_status = lv_label_create(icon_in_obj);
    lv_label_set_text(label_cam_status, "");
    lv_obj_set_style_text_color(label_cam_status, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(label_cam_status, &font_alipuhui20, 0);
    lv_obj_set_style_bg_opa(label_cam_status, LV_OPA_50, 0);
    lv_obj_set_style_bg_color(label_cam_status, lv_color_hex(0x000000), 0);
    lv_obj_set_style_pad_all(label_cam_status, 4, 0);
    lv_obj_set_style_radius(label_cam_status, 4, 0);
    lv_obj_align(label_cam_status, LV_ALIGN_BOTTOM_RIGHT, -10, -78);

    icon_flag = 4;

    xTaskCreatePinnedToCore(task_process_camera, "task_process_camera", 6 * 1024, NULL, 5, NULL, 1);
}
