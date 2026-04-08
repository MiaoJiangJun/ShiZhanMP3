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

// 前向声明（任务函数定义在 btn_record_cb 之后，btn_record_cb 需引用）
static void task_audio_record(void *arg);
static void task_record_write(void *arg);
static void task_video_decode(void *arg);
static void task_video_audio(void *arg);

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

// idx1 索引（录制侧：task_record_write 积累，finalize 时写入文件末尾）
typedef struct {
    uint8_t  ckid[4];    // "00dc" 或 "01wb"
    uint32_t dwFlags;    // 0x10=KEYFRAME（视频），0x00（音频）
    uint32_t dwOffset;   // chunk FOURCC 相对 AVI_MOVI_OFFSET 的字节偏移
    uint32_t dwLength;   // chunk 数据大小（不含头部 8 字节）
} avi_idx1_entry_t;      // 16 字节/条

static avi_idx1_entry_t *s_idx1_buf      = NULL;
static uint32_t          s_idx1_count    = 0;
static uint32_t          s_idx1_capacity = 0;
#define IDX1_MAX_ENTRIES  10000  // 5min@15fps ≈ 4500视频+4500音频≈9000条，留余量

// ============================================================
//  视频播放器
// ============================================================
typedef enum { VID_IDLE, VID_PLAYING, VID_PAUSED, VID_STOPPING } vid_state_t;

static volatile vid_state_t vid_state          = VID_IDLE;
static char                 vid_filepath[64];
static uint32_t             vid_total_frames   = 0;
static volatile uint32_t    vid_cur_frame      = 0;
static uint32_t             vid_usec_per_frame = 66667;
static uint32_t             vid_audio_rate     = AVI_AUDIO_SAMPLE_RATE;
static uint8_t              g_video_volume     = 50;

// 播放侧帧偏移查找表：vid_frame_offsets[i] = 第 i 帧 chunk 在文件中的绝对偏移
static uint32_t            *vid_frame_offsets  = NULL;

static TaskHandle_t          vid_decode_task   = NULL;
static TaskHandle_t          vid_audio_task    = NULL;
static StreamBufferHandle_t  vid_audio_buf     = NULL;
// 双缓冲：索引 0/1 交替，解码写 back，LVGL 读 front，彻底消除帧撕裂
static uint8_t              *vid_rgb_buf[2]    = {NULL, NULL};
static int                   vid_rgb_back_idx  = 0;

static lv_obj_t    *vid_viewer_obj      = NULL;
static lv_obj_t    *vid_img_obj         = NULL;
static lv_img_dsc_t vid_img_dsc;
static lv_obj_t    *vid_progress_slider = NULL;
static lv_obj_t    *vid_vol_popup       = NULL;
static lv_timer_t  *vid_vol_timer       = NULL;
static lv_timer_t  *vid_progress_timer  = NULL;

static volatile bool     vid_seek_requested    = false;
static volatile uint32_t vid_seek_target_frame = 0;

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
    write_u32le(fp, 0x10);        // dwFlags = AVIF_HASINDEX（包含 idx1 索引）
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
    // 写入 idx1 chunk（文件末尾）
    if (s_idx1_buf != NULL && s_idx1_count > 0) {
        fseek(avi_fp, 0, SEEK_END);
        uint32_t idx1_data_size = s_idx1_count * 16u;
        write_fourcc(avi_fp, "idx1");
        write_u32le(avi_fp, idx1_data_size);
        fwrite(s_idx1_buf, 16, s_idx1_count, avi_fp);
        long final_end = ftell(avi_fp);
        // 更新 RIFF 总大小（含 idx1）
        fseek(avi_fp, AVI_RIFF_SIZE_OFFSET, SEEK_SET);
        write_u32le(avi_fp, (uint32_t)(final_end - 8));
        ESP_LOGI(TAG, "idx1 written: %"PRIu32" entries (%"PRIu32" bytes)",
                 s_idx1_count, idx1_data_size);
    }
    if (s_idx1_buf != NULL) {
        heap_caps_free(s_idx1_buf);
        s_idx1_buf      = NULL;
        s_idx1_count    = 0;
        s_idx1_capacity = 0;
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

// ============================================================
//  视频播放器实现
// ============================================================

static void vid_vol_timer_cb(lv_timer_t *t)
{
    if (vid_vol_popup != NULL) lv_obj_add_flag(vid_vol_popup, LV_OBJ_FLAG_HIDDEN);
    vid_vol_timer = NULL;
}

static void vid_progress_timer_cb(lv_timer_t *t)
{
    if (!vid_progress_slider || vid_total_frames == 0) return;
    if (vid_state == VID_STOPPING || vid_state == VID_IDLE) return;
    int progress = (int)((int64_t)vid_cur_frame * 1000 / vid_total_frames);
    if (progress > 1000) progress = 1000;
    lv_slider_set_value(vid_progress_slider, progress, LV_ANIM_OFF);
}

static void show_vid_vol_popup(void)
{
    if (vid_vol_popup == NULL) return;
    char buf[20];
    snprintf(buf, sizeof(buf), "音量: %d", (int)g_video_volume);
    lv_label_set_text(vid_vol_popup, buf);
    lv_obj_clear_flag(vid_vol_popup, LV_OBJ_FLAG_HIDDEN);
    if (vid_vol_timer != NULL) { lv_timer_del(vid_vol_timer); vid_vol_timer = NULL; }
    vid_vol_timer = lv_timer_create(vid_vol_timer_cb, 2000, NULL);
    lv_timer_set_repeat_count(vid_vol_timer, 1);
}

static void btn_vid_back_cb(lv_event_t *e)
{
    // 仅标记停止，解码任务检测到后自行清理 UI
    vid_state = VID_STOPPING;
}

static void btn_vid_vol_minus_cb(lv_event_t *e)
{
    if (g_video_volume >= 10) g_video_volume -= 10;
    else g_video_volume = 0;
    bsp_codec_volume_set(g_video_volume, NULL);
    show_vid_vol_popup();
}

static void btn_vid_vol_plus_cb(lv_event_t *e)
{
    if (g_video_volume <= 90) g_video_volume += 10;
    else g_video_volume = 100;
    bsp_codec_volume_set(g_video_volume, NULL);
    show_vid_vol_popup();
}

static void vid_progress_slider_released_cb(lv_event_t *e)
{
    if (!vid_progress_slider || vid_total_frames == 0 || vid_frame_offsets == NULL) return;
    int val = lv_slider_get_value(vid_progress_slider);
    uint32_t tgt = (uint32_t)((int64_t)vid_total_frames * val / 1000);
    if (tgt >= vid_total_frames) tgt = vid_total_frames - 1;
    vid_seek_target_frame = tgt;
    vid_seek_requested    = true;
}

// ---- 音频输出任务（Core 0，优先级 6） ----
static void task_video_audio(void *arg)
{
    // 分配 4KB 输出缓冲（堆分配，避免占用任务栈）
    uint8_t *chunk = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (chunk == NULL) {
        ESP_LOGE(TAG, "[AUD] chunk alloc failed");
        vid_audio_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "[AUD] task created, pre-buffering 200ms...");

    // 预缓冲：等待解码任务先填入约 200ms 的音频数据再开始输出，
    // 避免 StreamBuffer 为空时 bsp_i2s_write 立即饥饿。
    vTaskDelay(pdMS_TO_TICKS(200));

    ESP_LOGI(TAG, "[AUD] start output, vid_state=%d vid_audio_buf=%p",
             (int)vid_state, (void *)vid_audio_buf);
    uint32_t dbg_loop        = 0;
    uint32_t dbg_got_total   = 0;
    uint32_t dbg_written_total = 0;
    uint32_t dbg_empty_cnt   = 0;   // 缓冲为空次数（饥饿计数）
    size_t   dbg_peak_avail  = 0;   // 历史最高水位（已填入但未读出的字节数）
    // StreamBuffer 总容量（用于计算使用率）
    const size_t buf_capacity = 64 * 1024;
    while (vid_state != VID_STOPPING) {
        if (vid_state == VID_PAUSED) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (vid_audio_buf == NULL) {
            ESP_LOGW(TAG, "[AUD] vid_audio_buf is NULL, waiting...");
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        // 采样当前缓冲水位，记录峰值
        size_t cur_avail = xStreamBufferBytesAvailable(vid_audio_buf);
        if (cur_avail > dbg_peak_avail) dbg_peak_avail = cur_avail;

        // 每次尽量读满 4KB；超时 20ms（短超时确保停止信号响应及时）
        size_t got = xStreamBufferReceive(vid_audio_buf, chunk, 4096,
                                          pdMS_TO_TICKS(20));
        if (got > 0) {
            size_t written = 0;
            esp_err_t i2s_ret = bsp_i2s_write(chunk, got, &written, pdMS_TO_TICKS(500));
            dbg_got_total     += got;
            dbg_written_total += written;
            // 每 100 次循环打印一次统计（约每秒一次）
            if (++dbg_loop % 100 == 0) {
                ESP_LOGI(TAG, "[AUD-STAT] loop=%"PRIu32
                         " peak=%u/%u(%u%%) empty_cnt=%"PRIu32
                         " got=%"PRIu32"B written=%"PRIu32"B i2s=%d",
                         dbg_loop,
                         (unsigned)dbg_peak_avail, (unsigned)buf_capacity,
                         (unsigned)(dbg_peak_avail * 100 / buf_capacity),
                         dbg_empty_cnt,
                         dbg_got_total, dbg_written_total, (int)i2s_ret);
                // 每次报告后重置峰值，观察各时段峰值
                dbg_peak_avail = 0;
            }
        } else {
            dbg_empty_cnt++;
            // StreamBuffer 为空：写一块静音，防止 I2S DMA 欠载产生爆音
            // 256 B = 32 采样帧 × 4B(2ch×16bit) ≈ 8ms @8000Hz
            memset(chunk, 0, 256);
            size_t _w = 0;
            bsp_i2s_write(chunk, 256, &_w, pdMS_TO_TICKS(50));
            // 每 50 次空转打印一次（避免刷屏）
            if (dbg_empty_cnt % 50 == 1) {
                ESP_LOGW(TAG, "[AUD-STAT] hungry! empty_cnt=%"PRIu32" cur_avail=%u",
                         dbg_empty_cnt, (unsigned)cur_avail);
            }
        }
    }
    ESP_LOGI(TAG, "[AUD-STAT] done: peak=%u/%u(%u%%) empty_cnt=%"PRIu32
             " total_got=%"PRIu32"B total_written=%"PRIu32"B",
             (unsigned)dbg_peak_avail, (unsigned)buf_capacity,
             (unsigned)(dbg_peak_avail * 100 / buf_capacity),
             dbg_empty_cnt, dbg_got_total, dbg_written_total);
    heap_caps_free(chunk);
    vid_audio_task = NULL;
    vTaskDelete(NULL);
}

// ---- MJPEG 解码 + AVI 播放主任务（Core 1，优先级 5） ----
static void task_video_decode(void *arg)
{
    ESP_LOGI(TAG, "Video decode task started: %s", vid_filepath);

    FILE *fp = fopen(vid_filepath, "rb");
    if (fp == NULL) {
        ESP_LOGE(TAG, "Cannot open: %s", vid_filepath);
        goto cleanup_exit;
    }

    // 读取 AVI 头部
    {
        uint32_t usec = 0, total_f = 0, audio_r = 0;
        fseek(fp, AVI_AVIH_OFFSET,            SEEK_SET); fread(&usec,    4, 1, fp);
        fseek(fp, AVI_AVIH_OFFSET + 16,       SEEK_SET); fread(&total_f, 4, 1, fp);
        fseek(fp, AVI_AUDIO_STRH_OFFSET + 24, SEEK_SET); fread(&audio_r, 4, 1, fp);
        vid_usec_per_frame = (usec    > 0) ? usec    : 66667;
        vid_total_frames   = total_f;
        vid_audio_rate     = (audio_r > 0) ? audio_r : AVI_AUDIO_SAMPLE_RATE;
        ESP_LOGI(TAG, "AVI: total_frames=%"PRIu32" usec/f=%"PRIu32" audio_rate=%"PRIu32,
                 vid_total_frames, vid_usec_per_frame, vid_audio_rate);
    }
    if (vid_total_frames == 0) {
        ESP_LOGE(TAG, "Invalid AVI: total_frames=0");
        fclose(fp); fp = NULL;
        goto cleanup_exit;
    }

    // 读取 idx1 建立帧偏移查找表
    {
        uint32_t movi_size = 0;
        fseek(fp, AVI_MOVI_OFFSET + 4, SEEK_SET);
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
            vid_frame_offsets = heap_caps_malloc(vid_total_frames * sizeof(uint32_t),
                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (vid_frame_offsets) {
                uint32_t entry_count = idx1_size / 16;
                uint32_t vi = 0;
                for (uint32_t i = 0; i < entry_count && vi < vid_total_frames; i++) {
                    avi_idx1_entry_t ent;
                    if (fread(&ent, 16, 1, fp) != 1) break;
                    if (memcmp(ent.ckid, "00dc", 4) == 0) {
                        // dwOffset 相对 AVI_MOVI_OFFSET，转换为文件绝对偏移
                        vid_frame_offsets[vi++] = (uint32_t)(AVI_MOVI_OFFSET + 8) + ent.dwOffset;
                    }
                }
                ESP_LOGI(TAG, "idx1 loaded: %"PRIu32" video frames indexed", vi);
            }
        } else {
            ESP_LOGW(TAG, "No idx1 found, seek disabled (sequential playback only)");
        }
    }

    // 配置音频输出（播放视频时切换为 AVI 录制的音频格式）
    esp_err_t fs_ret = bsp_codec_set_fs((uint32_t)vid_audio_rate, AVI_AUDIO_BITS, I2S_SLOT_MODE_STEREO);
    esp_err_t mute_ret = bsp_codec_mute_set(false);
    esp_err_t vol_ret = bsp_codec_volume_set(g_video_volume, NULL);
    pa_en(1);  // 使能功率放大器，喇叭出声
    ESP_LOGI(TAG, "[AUD-INIT] rate=%"PRIu32" bits=%d ch=stereo vol=%d "
             "codec_set_fs=%d mute_set=%d vol_set=%d pa_en=1",
             (uint32_t)vid_audio_rate, AVI_AUDIO_BITS, (int)g_video_volume,
             (int)fs_ret, (int)mute_ret, (int)vol_ret);

    // 创建音频 StreamBuffer（64KB ≈ 2 秒缓冲，分配在 PSRAM 避免内部 SRAM 碎片导致申请失败）
    vid_audio_buf = xStreamBufferCreateWithCaps(64 * 1024, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "[AUD-INIT] StreamBuffer=%p", (void *)vid_audio_buf);
    if (vid_audio_buf == NULL) {
        ESP_LOGE(TAG, "[AUD-INIT] StreamBuffer alloc failed! free PSRAM=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        goto cleanup_exit;
    }
    vid_audio_task = NULL;
    xTaskCreatePinnedToCore(task_video_audio, "task_vid_audio",
                            4 * 1024, NULL, 6, &vid_audio_task, 0);

    // 定位到 movi 数据区第一个 chunk（偏移 324 = AVI_MOVI_OFFSET + 12）
    fseek(fp, 324, SEEK_SET);
    vid_cur_frame = 0;
    vid_state     = VID_PLAYING;

    // ======== 主解码循环 ========
    int back_idx = vid_rgb_back_idx;  // 当前解码写入缓冲索引（双缓冲）
    while (vid_state != VID_STOPPING) {
        // 暂停
        if (vid_state == VID_PAUSED) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        // Seek（idx1 O(1) 查表）
        if (vid_seek_requested) {
            if (vid_frame_offsets != NULL) {
                uint32_t tgt = vid_seek_target_frame;
                if (tgt >= vid_total_frames) tgt = vid_total_frames - 1;
                fseek(fp, (long)vid_frame_offsets[tgt], SEEK_SET);
                // 清空音频缓冲防止残留杂音
                if (vid_audio_buf != NULL) {
                    vStreamBufferDelete(vid_audio_buf);
                    vid_audio_buf = xStreamBufferCreateWithCaps(64 * 1024, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                }
                vid_cur_frame = tgt;
                ESP_LOGI(TAG, "Seek to frame=%"PRIu32" fpos=%"PRIu32,
                         tgt, vid_frame_offsets[tgt]);
            }
            vid_seek_requested = false;
        }

        // 读取 chunk 头部（8 字节：FOURCC + size）
        char     ckid[4];
        uint32_t ck_size = 0;
        if (fread(ckid, 1, 4, fp) != 4) break;  // EOF 或读取失败
        if (fread(&ck_size, 4, 1, fp) != 1) break;

        if (memcmp(ckid, "00dc", 4) == 0) {
            // ---- 视频帧：MJPEG 解码 ----
            if (ck_size == 0 || ck_size > 200 * 1024u) {
                fseek(fp, (long)(ck_size + (ck_size & 1u)), SEEK_CUR);
                vid_cur_frame++;
                continue;
            }
            uint8_t *jpg_buf = heap_caps_malloc(ck_size,
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (jpg_buf == NULL) {
                fseek(fp, (long)(ck_size + (ck_size & 1u)), SEEK_CUR);
                vid_cur_frame++;
                continue;
            }
            if (fread(jpg_buf, 1, ck_size, fp) == ck_size) {
                if (ck_size & 1u) fseek(fp, 1, SEEK_CUR);
                esp_jpeg_image_cfg_t jpeg_cfg = {
                    .indata      = jpg_buf,
                    .indata_size = ck_size,
                    .outbuf      = vid_rgb_buf[back_idx],  // 解码到 back 缓冲
                    .outbuf_size = 320 * 240 * 2,
                    .out_format  = JPEG_IMAGE_FORMAT_RGB565,
                    .out_scale   = JPEG_IMAGE_SCALE_0,
                    .flags       = { .swap_color_bytes = 1 },
                };
                esp_jpeg_image_output_t out_info = {0};
                if (esp_jpeg_decode(&jpeg_cfg, &out_info) == ESP_OK) {
                    // 持锁期间 LVGL 不渲染，安全地将 dsc 指针切换到刚解码完的 back 缓冲
                    lvgl_port_lock(0);
                    if (vid_img_obj != NULL) {
                        vid_img_dsc.data = vid_rgb_buf[back_idx];
                        lv_img_set_src(vid_img_obj, &vid_img_dsc);
                    }
                    lvgl_port_unlock();
                    // 解锁后 LVGL 从 back 缓冲渲染；下一帧解码进另一个缓冲，互不干扰
                    back_idx = 1 - back_idx;
                }
            } else {
                if (ck_size & 1u) fseek(fp, 1, SEEK_CUR);
            }
            heap_caps_free(jpg_buf);
            vid_cur_frame++;

            // 帧率控制：先算出本帧截止时刻，再在等待期间贪婪读取后续音频块。
            // 原来直接 vTaskDelay(167ms)，睡眠期间没有读文件，导致音频任务持续饥饿。
            uint32_t delay_ms = vid_usec_per_frame / 1000;
            if (delay_ms < 5)   delay_ms = 5;
            if (delay_ms > 200) delay_ms = 200;
            TickType_t frame_deadline = xTaskGetTickCount() + pdMS_TO_TICKS(delay_ms);

            // 贪婪读取：把紧跟在本视频帧后面的所有 01wb 音频块全部送入 StreamBuffer，
            // 然后等剩余帧时间，保证音频数据连续供给。
            while (vid_state == VID_PLAYING) {
                char     nxt_id[4];
                uint32_t nxt_sz = 0;
                if (fread(nxt_id, 1, 4, fp) != 4) { vid_state = VID_STOPPING; break; }
                if (fread(&nxt_sz, 4, 1, fp) != 1) { vid_state = VID_STOPPING; break; }
                if (memcmp(nxt_id, "01wb", 4) == 0) {
                    uint32_t rem = nxt_sz;
                    uint8_t  abuf[512];
                    while (rem > 0 && vid_state == VID_PLAYING) {
                        uint32_t to_rd = (rem > sizeof(abuf)) ? (uint32_t)sizeof(abuf) : rem;
                        size_t rd = fread(abuf, 1, to_rd, fp);
                        if (rd == 0) { rem = 0; break; }
                        if (vid_audio_buf) {
                            xStreamBufferSend(vid_audio_buf, abuf, rd, pdMS_TO_TICKS(50));
                        }
                        rem -= (uint32_t)rd;
                    }
                    if (nxt_sz & 1u) fseek(fp, 1, SEEK_CUR);
                } else {
                    // 遇到非音频 chunk（下一帧视频等），退回文件指针由主循环处理
                    fseek(fp, -8, SEEK_CUR);
                    break;
                }
            }
            // 等待剩余帧间隔
            TickType_t now = xTaskGetTickCount();
            if (now < frame_deadline) {
                vTaskDelay(frame_deadline - now);
            }

        } else if (memcmp(ckid, "01wb", 4) == 0) {
            // ---- 音频块：送入 StreamBuffer ----
            uint32_t remaining = ck_size;
            uint8_t  tmp[512];
            uint32_t sent_this_chunk = 0;
            while (remaining > 0 && vid_state == VID_PLAYING) {
                uint32_t to_rd = (remaining > sizeof(tmp))
                                 ? (uint32_t)sizeof(tmp) : remaining;
                size_t rd = fread(tmp, 1, to_rd, fp);
                if (rd == 0) break;
                if (vid_audio_buf != NULL) {
                    size_t s = xStreamBufferSend(vid_audio_buf, tmp, rd, pdMS_TO_TICKS(50));
                    sent_this_chunk += s;
                    if (s < rd) {
                        ESP_LOGW(TAG, "[AUD-SEND] StreamBuffer full! tried=%u sent=%u avail=%u",
                                 (unsigned)rd, (unsigned)s,
                                 (unsigned)xStreamBufferSpacesAvailable(vid_audio_buf));
                    }
                }
                remaining -= (uint32_t)rd;
            }
            if (remaining > 0) fseek(fp, (long)remaining, SEEK_CUR);
            if (ck_size & 1u) fseek(fp, 1, SEEK_CUR);

        } else if (memcmp(ckid, "idx1", 4) == 0) {
            // movi 数据已全部播完
            break;
        } else {
            // 未知 chunk，跳过
            fseek(fp, (long)(ck_size + (ck_size & 1u)), SEEK_CUR);
        }
    }

    if (fp != NULL) { fclose(fp); fp = NULL; }

cleanup_exit:
    // 确保音频停止
    vid_state = VID_STOPPING;
    if (vid_audio_buf != NULL) {
        // 等待音频任务退出（最多 500ms）
        for (int _w = 0; _w < 50 && vid_audio_task != NULL; _w++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        vStreamBufferDelete(vid_audio_buf);
        vid_audio_buf = NULL;
    }
    bsp_codec_mute_set(true);
    pa_en(0);  // 关闭功率放大器

    // 释放帧偏移查找表
    if (vid_frame_offsets != NULL) {
        heap_caps_free(vid_frame_offsets);
        vid_frame_offsets = NULL;
    }

    // LVGL 清理：删除播放器 UI
    lvgl_port_lock(0);
    if (vid_progress_timer != NULL) { lv_timer_del(vid_progress_timer); vid_progress_timer = NULL; }
    if (vid_vol_timer != NULL)      { lv_timer_del(vid_vol_timer);      vid_vol_timer = NULL; }
    if (vid_viewer_obj != NULL)     { lv_obj_del(vid_viewer_obj);       vid_viewer_obj = NULL; }
    vid_img_obj         = NULL;
    vid_progress_slider = NULL;
    vid_vol_popup       = NULL;
    lvgl_port_unlock();

    vid_state        = VID_IDLE;
    vid_cur_frame    = 0;
    vid_total_frames = 0;
    view_task_running = false;
    ESP_LOGI(TAG, "Video decode task exiting");
    vid_decode_task = NULL;
    vTaskDelete(NULL);
}

static void open_video_player(void)
{
    if (view_task_running) return;

    // 分配 RGB565 双解码缓冲（PSRAM，各约 150KB，交替使用防帧撕裂）
    for (int _i = 0; _i < 2; _i++) {
        if (vid_rgb_buf[_i] == NULL) {
            vid_rgb_buf[_i] = heap_caps_malloc(320 * 240 * 2, MALLOC_CAP_SPIRAM);
        }
    }
    if (vid_rgb_buf[0] == NULL || vid_rgb_buf[1] == NULL) {
        ESP_LOGE(TAG, "vid_rgb_buf alloc failed");
        return;
    }
    vid_rgb_back_idx = 0;

    // 初始化图像描述符（全屏 320×240）
    vid_img_dsc.header.cf          = LV_IMG_CF_TRUE_COLOR;
    vid_img_dsc.header.always_zero = 0;
    vid_img_dsc.header.reserved    = 0;
    vid_img_dsc.header.w           = 320;
    vid_img_dsc.header.h           = 240;
    vid_img_dsc.data_size          = 320 * 240 * 2;
    vid_img_dsc.data               = vid_rgb_buf[0];

    // 全屏播放器容器
    vid_viewer_obj = lv_obj_create(lv_scr_act());
    lv_obj_set_size(vid_viewer_obj, 320, 240);
    lv_obj_set_pos(vid_viewer_obj, 0, 0);
    lv_obj_set_style_bg_color(vid_viewer_obj, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(vid_viewer_obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(vid_viewer_obj, 0, 0);
    lv_obj_set_style_pad_all(vid_viewer_obj, 0, 0);
    lv_obj_set_style_radius(vid_viewer_obj, 0, 0);
    lv_obj_clear_flag(vid_viewer_obj, LV_OBJ_FLAG_SCROLLABLE);

    // 视频帧显示区（全屏，置于最底层）
    vid_img_obj = lv_img_create(vid_viewer_obj);
    lv_obj_set_pos(vid_img_obj, 0, 0);
    lv_obj_set_size(vid_img_obj, 320, 240);

    // 底部半透明控制栏（叠加在视频底部，高 40px）
    lv_obj_t *ctrl_bar = lv_obj_create(vid_viewer_obj);
    lv_obj_set_size(ctrl_bar, 320, 40);
    lv_obj_align(ctrl_bar, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_bg_color(ctrl_bar, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(ctrl_bar, LV_OPA_60, 0);
    lv_obj_set_style_border_width(ctrl_bar, 0, 0);
    lv_obj_set_style_pad_all(ctrl_bar, 4, 0);
    lv_obj_set_style_radius(ctrl_bar, 0, 0);
    lv_obj_clear_flag(ctrl_bar, LV_OBJ_FLAG_SCROLLABLE);

    // 退出按钮（左侧）
    lv_obj_t *btn_back = lv_btn_create(ctrl_bar);
    lv_obj_set_size(btn_back, 44, 32);
    lv_obj_align(btn_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_add_event_cb(btn_back, btn_vid_back_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_back, LV_ALIGN_CENTER, 0, 0);

    // 进度条（中间区域，宽 188px）
    vid_progress_slider = lv_slider_create(ctrl_bar);
    lv_obj_set_size(vid_progress_slider, 188, 14);
    lv_obj_align(vid_progress_slider, LV_ALIGN_LEFT_MID, 48, 0);
    lv_slider_set_range(vid_progress_slider, 0, 1000);
    lv_slider_set_value(vid_progress_slider, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(vid_progress_slider, lv_color_hex(0x555555), LV_PART_MAIN);
    lv_obj_set_style_bg_color(vid_progress_slider, lv_color_hex(0xff8c00), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(vid_progress_slider, lv_color_hex(0xffffff), LV_PART_KNOB);
    lv_obj_add_event_cb(vid_progress_slider, vid_progress_slider_released_cb,
                        LV_EVENT_RELEASED, NULL);

    // 音量减按钮 [-]
    lv_obj_t *btn_vol_m = lv_btn_create(ctrl_bar);
    lv_obj_set_size(btn_vol_m, 34, 32);
    lv_obj_align(btn_vol_m, LV_ALIGN_RIGHT_MID, -34, 0);
    lv_obj_set_style_bg_color(btn_vol_m, lv_color_hex(0x444444), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn_vol_m, LV_OPA_80, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_vol_m, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(btn_vol_m, 0, 0);
    lv_obj_set_style_pad_all(btn_vol_m, 0, 0);
    lv_obj_add_event_cb(btn_vol_m, btn_vid_vol_minus_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_vol_m = lv_label_create(btn_vol_m);
    lv_label_set_text(lbl_vol_m, "-");
    lv_obj_set_style_text_font(lbl_vol_m, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_vol_m, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_vol_m, LV_ALIGN_CENTER, 0, 0);

    // 音量加按钮 [+]
    lv_obj_t *btn_vol_p = lv_btn_create(ctrl_bar);
    lv_obj_set_size(btn_vol_p, 34, 32);
    lv_obj_align(btn_vol_p, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(btn_vol_p, lv_color_hex(0x444444), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn_vol_p, LV_OPA_80, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_vol_p, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(btn_vol_p, 0, 0);
    lv_obj_set_style_pad_all(btn_vol_p, 0, 0);
    lv_obj_add_event_cb(btn_vol_p, btn_vid_vol_plus_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_vol_p = lv_label_create(btn_vol_p);
    lv_label_set_text(lbl_vol_p, "+");
    lv_obj_set_style_text_font(lbl_vol_p, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_vol_p, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_vol_p, LV_ALIGN_CENTER, 0, 0);

    // 音量弹出标签（初始隐藏，点击音量键后显示 2 秒）
    vid_vol_popup = lv_label_create(vid_viewer_obj);
    lv_label_set_text(vid_vol_popup, "音量: 50");
    lv_obj_set_style_text_color(vid_vol_popup, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(vid_vol_popup, &font_alipuhui20, 0);
    lv_obj_set_style_bg_color(vid_vol_popup, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(vid_vol_popup, LV_OPA_70, 0);
    lv_obj_set_style_pad_all(vid_vol_popup, 6, 0);
    lv_obj_set_style_radius(vid_vol_popup, 6, 0);
    lv_obj_align(vid_vol_popup, LV_ALIGN_BOTTOM_MID, 0, -44);
    lv_obj_add_flag(vid_vol_popup, LV_OBJ_FLAG_HIDDEN);

    // 进度定时器（每 200ms 更新一次进度条）
    vid_progress_timer = lv_timer_create(vid_progress_timer_cb, 200, NULL);

    // 初始化状态并启动解码任务
    vid_state          = VID_IDLE;
    vid_cur_frame      = 0;
    vid_total_frames   = 0;
    vid_seek_requested = false;
    view_task_running  = true;
    xTaskCreatePinnedToCore(task_video_decode, "task_vid_dec",
                            14 * 1024, NULL, 5, &vid_decode_task, 1);
}

static void album_video_btn_cb(lv_event_t *e)
{
    if (view_task_running) return;
    const char *file_name = lv_list_get_btn_text(lv_obj_get_parent(e->target), e->target);
    snprintf(vid_filepath, sizeof(vid_filepath), "/sdcard/picture/%s", file_name);
    open_video_player();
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
                if (strcmp(ext, ".jpg") == 0 || strcmp(ext, ".jpeg") == 0 ||
                    strcmp(ext, ".JPG") == 0 || strcmp(ext, ".JPEG") == 0) {
                    lv_obj_t *btn = lv_list_add_btn(list, LV_SYMBOL_IMAGE, ent->d_name);
                    lv_obj_add_event_cb(btn, album_file_btn_cb, LV_EVENT_CLICKED, NULL);
                    has_items = true;
                } else if (strcmp(ext, ".avi") == 0 || strcmp(ext, ".AVI") == 0) {
                    lv_obj_t *btn = lv_list_add_btn(list, LV_SYMBOL_VIDEO, ent->d_name);
                    lv_obj_add_event_cb(btn, album_video_btn_cb, LV_EVENT_CLICKED, NULL);
                    has_items = true;
                }
            }
            closedir(dir);
        }
    }

    if (!has_items) {
        lv_obj_t *empty_label = lv_label_create(list);
        lv_label_set_text(empty_label, "暂无照片或视频");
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

        // 分配 idx1 缓冲（PSRAM，约 160KB，仅录制期间占用）
        s_idx1_buf = heap_caps_malloc(IDX1_MAX_ENTRIES * sizeof(avi_idx1_entry_t),
                                      MALLOC_CAP_SPIRAM);
        if (s_idx1_buf == NULL) {
            ESP_LOGW(TAG, "idx1 buf alloc failed, video seek will be disabled");
        }
        s_idx1_count    = 0;
        s_idx1_capacity = (s_idx1_buf != NULL) ? IDX1_MAX_ENTRIES : 0;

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
                // 记录视频 chunk 起始文件偏移（用于 idx1）
                long vc_pos = ftell(avi_fp);
                write_fourcc(avi_fp, "00dc");
                write_u32le(avi_fp, (uint32_t)jpg_len);
                fwrite(jpg_buf, 1, jpg_len, avi_fp);
                if (jpg_len & 1u) fputc(0, avi_fp);
                free(jpg_buf);
                rec_frame_count++;

                // 追加视频 idx1 条目（KEYFRAME）
                if (s_idx1_buf != NULL && s_idx1_count < s_idx1_capacity) {
                    avi_idx1_entry_t *e = &s_idx1_buf[s_idx1_count++];
                    memcpy(e->ckid, "00dc", 4);
                    e->dwFlags  = 0x10u;  // AVIIF_KEYFRAME
                    e->dwOffset = (uint32_t)((unsigned long)vc_pos - (AVI_MOVI_OFFSET + 8));
                    e->dwLength = (uint32_t)jpg_len;
                }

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
                        // 记录音频 chunk 起始文件偏移
                        long ac_pos = ftell(avi_fp);
                        write_fourcc(avi_fp, "01wb");
                        write_u32le(avi_fp, (uint32_t)got);
                        fwrite(s_audio_drain_buf, 1, got, avi_fp);
                        if (got & 1u) fputc(0, avi_fp);
                        rec_audio_samples += got / AVI_AUDIO_BLOCK_ALIGN;
                        // 追加音频 idx1 条目
                        if (s_idx1_buf != NULL && s_idx1_count < s_idx1_capacity) {
                            avi_idx1_entry_t *e = &s_idx1_buf[s_idx1_count++];
                            memcpy(e->ckid, "01wb", 4);
                            e->dwFlags  = 0x00u;
                            e->dwOffset = (uint32_t)((unsigned long)ac_pos - (AVI_MOVI_OFFSET + 8));
                            e->dwLength = (uint32_t)got;
                        }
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

    // 若视频正在播放，先发停止信号（解码任务自行清理并置 view_task_running=false）
    if (vid_state == VID_PLAYING || vid_state == VID_PAUSED) {
        vid_state = VID_STOPPING;
    }

    // 等待查看任务结束（包含照片查看和视频播放）
    while (view_task_running) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    // 释放预览缓冲和三个录制帧缓冲
    if (s_preview_buf != NULL) { heap_caps_free(s_preview_buf); s_preview_buf = NULL; }
    for (int _i = 0; _i < REC_BUF_COUNT; _i++) {
        if (s_rec_bufs[_i] != NULL) { heap_caps_free(s_rec_bufs[_i]); s_rec_bufs[_i] = NULL; }
    }
    // 释放视频播放器缓冲（防御性清理：解码任务正常退出时已释放）
    for (int _vi = 0; _vi < 2; _vi++) {
        if (vid_rgb_buf[_vi] != NULL) { heap_caps_free(vid_rgb_buf[_vi]); vid_rgb_buf[_vi] = NULL; }
    }
    if (vid_frame_offsets != NULL) { heap_caps_free(vid_frame_offsets); vid_frame_offsets = NULL; }

    lvgl_port_lock(0);
    // 清理 timers
    if (cam_status_timer != NULL) { lv_timer_del(cam_status_timer); cam_status_timer = NULL; }
    if (rec_timer != NULL)        { lv_timer_del(rec_timer);        rec_timer = NULL; }
    if (vid_progress_timer != NULL) { lv_timer_del(vid_progress_timer); vid_progress_timer = NULL; }
    if (vid_vol_timer != NULL)      { lv_timer_del(vid_vol_timer);      vid_vol_timer = NULL; }
    // 释放解码缓冲区
    if (viewer_rgb_buf != NULL)   { heap_caps_free(viewer_rgb_buf); viewer_rgb_buf = NULL; }
    // 删除覆盖层
    if (vid_viewer_obj != NULL)   { lv_obj_del(vid_viewer_obj); vid_viewer_obj = NULL; }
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
