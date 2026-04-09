/**
 * @file view_sdcard.c
 * @brief SD 卡文件浏览应用 LVGL 界面，挂载 / 卸载操作通过 bsp 完成。
 */
#include "view_sdcard.h"
#include "app_ui_common.h"
#include "string.h"
#include <dirent.h>
#include <sys/stat.h>

static const char *TAG = "view_sdcard";

/* ---------- 界面内 LVGL 对象句柄 ---------- */
static lv_obj_t *s_title_bar;
static lv_obj_t *s_title_label;
static lv_obj_t *s_file_list;

/* ---------- 路径导航状态 ---------- */
#define S_PATH_BUF_LEN 512

typedef struct {
    uint8_t depth;
    char    path_now[S_PATH_BUF_LEN];
    char    path_back[S_PATH_BUF_LEN];
} s_path_info_t;

static s_path_info_t s_path;

/* ---------- 前向声明 ---------- */
static esp_err_t s_list_files(const char *path);

/* ---------- 文件列表项回调 ---------- */
static void s_file_btn_cb(lv_event_t *e)
{
    lv_obj_t *btn    = lv_event_get_target(e);
    const char *name = lv_list_get_btn_text(lv_obj_get_parent(btn), btn);
    if (!name) return;

    struct stat st;
    /* 保存当前 path_now 到 path_back，拼接新路径到 path_now */
    strncpy(s_path.path_back, s_path.path_now, S_PATH_BUF_LEN - 1);
    size_t cur_len = strlen(s_path.path_now);
    snprintf(s_path.path_now + cur_len, S_PATH_BUF_LEN - cur_len, "/%s", name);

    if (stat(s_path.path_now, &st) == 0 && S_ISDIR(st.st_mode)) {
        lv_obj_clean(s_file_list);
        if (s_list_files(s_path.path_now) == ESP_OK) {
            s_path.depth++;
            ESP_LOGI(TAG, "enter dir depth=%d path=%s", s_path.depth, s_path.path_now);
        }
    } else {
        /* 是文件，回退 path_now */
        strncpy(s_path.path_now, s_path.path_back, S_PATH_BUF_LEN - 1);
        char *slash = strrchr(s_path.path_back, '/');
        if (slash) *slash = '\0';
        ESP_LOGI(TAG, "file tapped: %s", name);
    }
}

/* ---------- 遍历目录并填充列表 ---------- */
static esp_err_t s_list_files(const char *path)
{
    DIR *dir = opendir(path);
    if (!dir) {
        ESP_LOGE(TAG, "opendir failed: %s", path);
        return ESP_FAIL;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        lv_obj_t *btn = NULL;
        if (ent->d_type == DT_DIR) {
            lvgl_port_lock(0);
            btn = lv_list_add_btn(s_file_list, LV_SYMBOL_DIRECTORY, ent->d_name);
            lv_obj_t *icon = lv_obj_get_child(btn, 0);
            lv_obj_set_style_text_font(icon, &lv_font_montserrat_24, 0);
            lv_obj_add_event_cb(btn, s_file_btn_cb, LV_EVENT_CLICKED, NULL);
            lvgl_port_unlock();
        } else if (ent->d_type == DT_REG) {
            const char *ext = strrchr(ent->d_name, '.');
            const char *sym = LV_SYMBOL_FILE;
            if (ext) {
                ext++;
                if (strcasecmp(ext, "mp3") == 0 || strcasecmp(ext, "wav") == 0) {
                    sym = LV_SYMBOL_AUDIO;
                } else if (strcasecmp(ext, "mp4") == 0 || strcasecmp(ext, "avi") == 0) {
                    sym = LV_SYMBOL_VIDEO;
                } else if (strcasecmp(ext, "jpg") == 0 || strcasecmp(ext, "jpeg") == 0 ||
                           strcasecmp(ext, "png") == 0 || strcasecmp(ext, "bmp")  == 0 ||
                           strcasecmp(ext, "gif") == 0) {
                    sym = LV_SYMBOL_IMAGE;
                }
            }
            lvgl_port_lock(0);
            btn = lv_list_add_btn(s_file_list, sym, ent->d_name);
            lv_obj_t *icon = lv_obj_get_child(btn, 0);
            lv_obj_set_style_text_font(icon, &lv_font_montserrat_24, 0);
            lv_obj_add_event_cb(btn, s_file_btn_cb, LV_EVENT_CLICKED, NULL);
            lvgl_port_unlock();
        }
    }
    closedir(dir);
    return ESP_OK;
}

/* ---------- 返回按钮 ---------- */
static void s_btn_back_cb(lv_event_t *e)
{
    (void)e;
    if (s_path.depth == 0) {
        /* 根目录：卸载 SD 卡并关闭界面 */
        bsp_sdcard_unmount();
        lv_obj_del(icon_in_obj);
        icon_in_obj = NULL;
        icon_flag   = 0;
    } else {
        /* 上级目录 */
        lv_obj_clean(s_file_list);
        if (s_list_files(s_path.path_back) == ESP_OK) {
            strncpy(s_path.path_now, s_path.path_back, S_PATH_BUF_LEN - 1);
            s_path.depth--;
            char *slash = strrchr(s_path.path_back, '/');
            if (slash) *slash = '\0';
        }
    }
}

/* ---------- 挂载任务 ---------- */
static void s_mount_task(void *arg)
{
    extern sdmmc_card_t *sdmmc_card;

    esp_err_t ret = bsp_sdcard_mount();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SD mount failed");
        lvgl_port_lock(0);
        lv_label_set_text(s_title_label, "SD卡挂载不成功");
        lvgl_port_unlock();
        vTaskDelay(pdMS_TO_TICKS(1000));
        lvgl_port_lock(0);
        lv_obj_del(icon_in_obj);
        lvgl_port_unlock();
        icon_in_obj = NULL;
        icon_flag   = 0;
        vTaskDelete(NULL);
        return;
    }

    /* 显示容量 */
    uint64_t capacity = (uint64_t)sdmmc_card->csd.capacity * sdmmc_card->csd.sector_size;
    lvgl_port_lock(0);
    lv_label_set_text_fmt(s_title_label, "SD: %lluGB", capacity >> 30);
    lvgl_port_unlock();

    /* 在标题栏追加返回按钮 */
    lvgl_port_lock(0);
    lv_obj_t *btn_back = lv_btn_create(s_title_bar);
    lv_obj_align(btn_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_size(btn_back, 60, 30);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, s_btn_back_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label_back = lv_label_create(btn_back);
    lv_label_set_text(label_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(label_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(label_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(label_back, LV_ALIGN_CENTER, -10, 0);

    s_file_list = lv_list_create(icon_in_obj);
    lv_obj_set_size(s_file_list, 320, 200);
    lv_obj_align(s_file_list, LV_ALIGN_TOP_LEFT, 0, 40);
    lv_obj_set_style_border_width(s_file_list, 0, 0);
    lv_obj_set_style_text_font(s_file_list, &font_alipuhui20, 0);
    lv_obj_set_scrollbar_mode(s_file_list, LV_SCROLLBAR_MODE_OFF);
    lvgl_port_unlock();

    s_path.depth = 0;
    strncpy(s_path.path_now, SD_MOUNT_POINT, S_PATH_BUF_LEN - 1);
    s_path.path_now[S_PATH_BUF_LEN - 1]   = '\0';
    s_path.path_back[0] = '\0';
    s_list_files(s_path.path_now);

    vTaskDelete(NULL);
}

/* ---------- 公共入口 ---------- */
void view_sdcard_show(lv_event_t *e)
{
    (void)e;

    s_file_list = NULL;

    static lv_style_t s_style;
    lv_style_init(&s_style);
    lv_style_set_radius(&s_style, 10);
    lv_style_set_bg_opa(&s_style, LV_OPA_COVER);
    lv_style_set_bg_color(&s_style, lv_color_hex(0xffffff));
    lv_style_set_border_width(&s_style, 0);
    lv_style_set_pad_all(&s_style, 0);
    lv_style_set_width(&s_style, 320);
    lv_style_set_height(&s_style, 240);

    icon_in_obj = lv_obj_create(lv_scr_act());
    lv_obj_add_style(icon_in_obj, &s_style, 0);
    icon_flag = 3;

    /* 标题栏 */
    s_title_bar = lv_obj_create(icon_in_obj);
    lv_obj_set_size(s_title_bar, 320, 40);
    lv_obj_set_style_pad_all(s_title_bar, 0, 0);
    lv_obj_align(s_title_bar, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(s_title_bar, lv_color_hex(0x008b8b), 0);
    lv_obj_set_style_border_width(s_title_bar, 0, 0);

    s_title_label = lv_label_create(s_title_bar);
    lv_label_set_text(s_title_label, "TF卡扫描中...");
    lv_obj_set_style_text_color(s_title_label, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(s_title_label, &font_alipuhui20, 0);
    lv_obj_align(s_title_label, LV_ALIGN_CENTER, 0, 0);

    xTaskCreatePinnedToCore(s_mount_task, "sd_mount", 3 * 1024, NULL, 5, NULL, 1);
}
