/******************************** 第4个图标 摄像头 应用程序 *********************/
#include "app_ui_common.h"
#include "img_converters.h"
#include "jpeg_decoder.h"
#include <sys/stat.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "ui_camera";

// ---- 拍照相关 ----
static lv_obj_t    *img_camera;
static volatile bool capture_requested = false;  // 快门请求标志
static lv_obj_t    *label_cam_status = NULL;
static lv_timer_t  *cam_status_timer = NULL;
static int          photo_counter = 0;

// ---- 相册 / 查看器状态 ----
static lv_obj_t        *album_obj = NULL;
static lv_obj_t        *viewer_obj = NULL;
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

// JPEG 流式写入回调
static size_t jpg_write_cb(void *arg, size_t index, const void *data, size_t len)
{
    FILE *fp = (FILE *)arg;
    return fwrite(data, 1, len, fp);
}

// 状态标签自动清除 timer（在 LVGL 任务上下文中执行，无需加锁）
static void cam_status_timer_cb(lv_timer_t *timer)
{
    if (label_cam_status != NULL) {
        lv_label_set_text(label_cam_status, "");
    }
    lv_timer_del(timer);
    cam_status_timer = NULL;
}

// 扫描 /sdcard/picture，初始化 photo_counter 以避免覆盖已有文件
static void init_photo_counter(void)
{
    struct stat st;
    if (stat("/sdcard/picture", &st) != 0) {
        photo_counter = 0;
        return;
    }
    DIR *dir = opendir("/sdcard/picture");
    if (dir == NULL) {
        photo_counter = 0;
        return;
    }
    int max_num = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        int num = 0;
        if (sscanf(ent->d_name, "picture_%d.jpg", &num) == 1) {
            if (num > max_num) max_num = num;
        }
    }
    closedir(dir);
    photo_counter = max_num;
    ESP_LOGI(TAG, "Photo counter initialized to %d", photo_counter);
}

// 弹框确认按钮
static void popup_confirm_cb(lv_event_t *e)
{
    lv_obj_t *popup = (lv_obj_t *)lv_event_get_user_data(e);
    lv_obj_del(popup);
}

// 弹出无 SD 卡提示框
// 注意：调用者须确保在 LVGL 任务或已持锁的上下文中调用，此函数本身不再重复加锁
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

// 将当前帧保存为 JPEG（在 task_process_camera 中同步调用，持有 frame 指针）
static void do_capture(camera_fb_t *frame)
{
    ESP_LOGI(TAG, "Capture start: %dx%d fmt=%d len=%zu",
             frame->width, frame->height, frame->format, frame->len);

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
        ESP_LOGI(TAG, "SD card mounted successfully");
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
        if (!save_ok) {
            remove(filepath);
            photo_counter--;
            ESP_LOGE(TAG, "JPEG encoding failed");
        } else {
            ESP_LOGI(TAG, "Photo saved: %s", filepath);
        }
    } else {
        ESP_LOGE(TAG, "Failed to open file for writing: %s", filepath);
    }

    lvgl_port_lock(0);
    if (label_cam_status != NULL) {
        if (save_ok) {
            const char *fname = strrchr(filepath, '/');
            lv_label_set_text_fmt(label_cam_status, "已保存 %s",
                                  fname ? fname + 1 : filepath);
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

// 关闭查看器（LVGL 事件回调，无需加锁）
static void btn_viewer_close_cb(lv_event_t *e)
{
    if (viewer_rgb_buf != NULL) {
        heap_caps_free(viewer_rgb_buf);
        viewer_rgb_buf = NULL;
    }
    if (viewer_obj != NULL) {
        lv_obj_del(viewer_obj);
        viewer_obj = NULL;
    }
}

// 照片查看任务：读文件 → JPEG 解码 → 构建查看层
static void task_view_photo(void *arg)
{
    ESP_LOGI(TAG, "Loading photo: %s", view_filepath);

    // 1. 打开文件，获取大小
    FILE *fp = fopen(view_filepath, "rb");
    if (fp == NULL) {
        ESP_LOGE(TAG, "Cannot open photo: %s", view_filepath);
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
    ESP_LOGI(TAG, "JPEG file size: %ld B", jpg_size);

    // 2. 分配 JPEG 读取缓冲区（PSRAM）
    uint8_t *jpeg_buf = heap_caps_malloc((size_t)jpg_size, MALLOC_CAP_SPIRAM);
    if (jpeg_buf == NULL) {
        ESP_LOGE(TAG, "No PSRAM for jpeg_buf (%ld B)", jpg_size);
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

    // 3. 分配 RGB565 输出缓冲区（PSRAM）
    uint8_t *rgb_buf = heap_caps_malloc(320 * 240 * 2, MALLOC_CAP_SPIRAM);
    if (rgb_buf == NULL) {
        ESP_LOGE(TAG, "No PSRAM for rgb565_buf");
        heap_caps_free(jpeg_buf);
        lvgl_port_lock(0);
        if (viewer_obj != NULL) { lv_obj_del(viewer_obj); viewer_obj = NULL; }
        lvgl_port_unlock();
        view_task_running = false;
        vTaskDelete(NULL);
        return;
    }

    // 4. JPEG 解码 → RGB565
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
        ESP_LOGE(TAG, "JPEG decode failed: %s", esp_err_to_name(ret));
        heap_caps_free(rgb_buf);
        lvgl_port_lock(0);
        if (viewer_obj != NULL) { lv_obj_del(viewer_obj); viewer_obj = NULL; }
        lvgl_port_unlock();
        view_task_running = false;
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "Decoded %dx%d (%zu B)", out_info.width, out_info.height, out_info.output_len);

    // 5. 构建 lv_img_dsc_t
    viewer_rgb_buf              = rgb_buf;
    viewer_img_dsc.header.cf         = LV_IMG_CF_TRUE_COLOR;
    viewer_img_dsc.header.always_zero = 0;
    viewer_img_dsc.header.reserved    = 0;
    viewer_img_dsc.header.w           = out_info.width;
    viewer_img_dsc.header.h           = out_info.height;
    viewer_img_dsc.data_size          = out_info.output_len;
    viewer_img_dsc.data               = rgb_buf;

    // 6. 创建查看器 UI（替换加载提示层）
    lvgl_port_lock(0);

    if (viewer_obj != NULL) {
        lv_obj_del(viewer_obj);
    }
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

    // 左上角半透明返回按钮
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

// 相册文件列表中某个文件按钮的点击回调（LVGL 事件回调，无需加锁）
static void album_file_btn_cb(lv_event_t *e)
{
    if (view_task_running) return;  // 已有任务在运行，忽略

    const char *file_name = lv_list_get_btn_text(lv_obj_get_parent(e->target), e->target);
    snprintf(view_filepath, sizeof(view_filepath), "/sdcard/picture/%s", file_name);
    ESP_LOGI(TAG, "Opening photo: %s", view_filepath);

    // 创建加载提示层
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

// 扫描目录并填充相册列表（在 LVGL 事件回调上下文中调用，无需加锁）
static void build_album_list(lv_obj_t *list)
{
    struct stat st;
    bool has_photos = false;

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
                has_photos = true;
            }
            closedir(dir);
        }
    }

    if (!has_photos) {
        lv_obj_t *empty_label = lv_label_create(list);
        lv_label_set_text(empty_label, "暂无照片");
        lv_obj_set_style_text_font(empty_label, &font_alipuhui20, 0);
        lv_obj_set_style_text_color(empty_label, lv_color_hex(0x888888), 0);
        lv_obj_align(empty_label, LV_ALIGN_CENTER, 0, 0);
    }
}

// 关闭相册（LVGL 事件回调）
static void btn_album_close_cb(lv_event_t *e)
{
    if (album_obj != NULL) {
        lv_obj_del(album_obj);
        album_obj = NULL;
    }
}

// 打开相册按钮事件回调（LVGL 事件回调，无需加锁）
static void btn_album_open_cb(lv_event_t *e)
{
    ESP_LOGI(TAG, "Opening album");

    // SD 卡检测
    if (sdmmc_card == NULL) {
        esp_err_t ret = bsp_sdcard_mount();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "SD mount failed: %s", esp_err_to_name(ret));
            show_no_sdcard_popup();
            return;
        }
        init_photo_counter();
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

    // 顶部标题栏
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

    // 文件列表
    lv_obj_t *file_list = lv_list_create(album_obj);
    lv_obj_set_size(file_list, 320, 200);
    lv_obj_set_pos(file_list, 0, 40);
    lv_obj_set_style_border_width(file_list, 0, 0);
    lv_obj_set_style_radius(file_list, 0, 0);

    build_album_list(file_list);
}

// ============================================================
//  摄像头预览任务（同时处理拍照请求）
// ============================================================
static void task_process_camera(void *arg)
{
    ESP_LOGI(TAG, "Preview task started on core %d", xPortGetCoreID());
    while (icon_flag == 4) {
        camera_fb_t *frame = esp_camera_fb_get();
        if (frame == NULL) {
            ESP_LOGE(TAG, "Frame get failed (timeout), retrying...");
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        // 快门请求：在返回帧之前保存（复用同一帧，避免二次 fb_get 超时）
        if (capture_requested) {
            capture_requested = false;
            ESP_LOGI(TAG, "Shutter triggered");
            do_capture(frame);
        }

        img_camera_dsc.data = frame->buf;
        lv_img_set_src(img_camera, &img_camera_dsc);
        esp_camera_fb_return(frame);
    }

    ESP_LOGI(TAG, "Preview task exiting");

    // 等待查看任务结束后再清场，避免悬空指针
    while (view_task_running) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    lvgl_port_lock(0);
    if (cam_status_timer != NULL) {
        lv_timer_del(cam_status_timer);
        cam_status_timer = NULL;
    }
    // 释放 JPEG 解码缓冲区
    if (viewer_rgb_buf != NULL) {
        heap_caps_free(viewer_rgb_buf);
        viewer_rgb_buf = NULL;
    }
    // 删除覆盖层（若用户退出时仍打开）
    if (viewer_obj != NULL) {
        lv_obj_del(viewer_obj);
        viewer_obj = NULL;
    }
    if (album_obj != NULL) {
        lv_obj_del(album_obj);
        album_obj = NULL;
    }
    lv_obj_del(icon_in_obj);
    label_cam_status = NULL;
    lvgl_port_unlock();

    esp_camera_deinit();
    dvp_pwdn(1);
    vTaskDelete(NULL);
}

// 快门按钮事件处理函数
static void btn_shutter_cb(lv_event_t *e)
{
    if (capture_requested) {
        ESP_LOGW(TAG, "Previous capture still pending");
        return;
    }
    ESP_LOGI(TAG, "Shutter pressed");
    capture_requested = true;
}

// 返回主界面按钮事件处理函数
static void btn_camback_cb(lv_event_t *e)
{
    icon_flag = 0;
}

// 进入摄像头应用
void camera_event_handler(lv_event_t *e)
{
    ESP_LOGI(TAG, "Entering camera app");
    bsp_camera_init();

    if (sdmmc_card != NULL) {
        init_photo_counter();
    } else {
        ESP_LOGI(TAG, "SD card not mounted at camera entry, counter reset to 0");
        photo_counter = 0;
    }
    capture_requested  = false;
    view_task_running  = false;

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

    // 预览图像（全屏）
    img_camera = lv_img_create(icon_in_obj);
    lv_obj_set_pos(img_camera, 0, 0);
    lv_obj_set_size(img_camera, 320, 240);

    // 返回按钮（左上角，透明叠加）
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

    // 快门按钮（底部偏右，圆形白色半透明）
    lv_obj_t *btn_shutter = lv_btn_create(icon_in_obj);
    lv_obj_align(btn_shutter, LV_ALIGN_BOTTOM_MID, 40, -10);
    lv_obj_set_size(btn_shutter, 60, 60);
    lv_obj_set_style_radius(btn_shutter, 30, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn_shutter, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn_shutter, LV_OPA_70, LV_PART_MAIN);
    lv_obj_set_style_border_color(btn_shutter, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_border_width(btn_shutter, 2, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_shutter, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_shutter, btn_shutter_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label_shutter = lv_label_create(btn_shutter);
    lv_label_set_text(label_shutter, LV_SYMBOL_IMAGE);
    lv_obj_set_style_text_font(label_shutter, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(label_shutter, lv_color_hex(0x333333), 0);
    lv_obj_align(label_shutter, LV_ALIGN_CENTER, 0, 0);

    // 拍照状态标签（快门按钮上方）
    label_cam_status = lv_label_create(icon_in_obj);
    lv_label_set_text(label_cam_status, "");
    lv_obj_set_style_text_color(label_cam_status, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(label_cam_status, &font_alipuhui20, 0);
    lv_obj_set_style_bg_opa(label_cam_status, LV_OPA_50, 0);
    lv_obj_set_style_bg_color(label_cam_status, lv_color_hex(0x000000), 0);
    lv_obj_set_style_pad_all(label_cam_status, 4, 0);
    lv_obj_set_style_radius(label_cam_status, 4, 0);
    lv_obj_align(label_cam_status, LV_ALIGN_BOTTOM_MID, 40, -80);

    // 相册按钮（底部偏左，圆形深色半透明）
    lv_obj_t *btn_album = lv_btn_create(icon_in_obj);
    lv_obj_align(btn_album, LV_ALIGN_BOTTOM_MID, -60, -18);
    lv_obj_set_size(btn_album, 50, 50);
    lv_obj_set_style_radius(btn_album, 25, LV_PART_MAIN);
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

    icon_flag = 4;

    xTaskCreatePinnedToCore(task_process_camera, "task_process_camera", 4 * 1024, NULL, 5, NULL, 1);
}
