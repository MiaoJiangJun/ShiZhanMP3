/******************************** 第3个图标 SD卡 应用程序 *******************/
#include "app_ui_common.h"
#include "string.h"
#include <dirent.h>
#include <sys/stat.h>

static const char *TAG = "ui_sdcard";

static lv_obj_t *sdcard_title;
static lv_obj_t *sdcard_label;
static lv_obj_t *sdcard_file_list;

extern sdmmc_card_t *sdmmc_card;

struct file_path_info {
    uint8_t path_index;
    char path_now[512];
    char path_back[512];
};
static struct file_path_info file_path_info;

// 函数声明
static esp_err_t list_sdcard_files(char *path);
static void file_list_btn_cb(lv_event_t *e);

// 返回主界面按钮事件处理函数
static void btn_sdback_cb(lv_event_t *e)
{
    if (file_path_info.path_index == 0) {
        bsp_sdcard_unmount();
        lv_obj_del(icon_in_obj);
    } else {
        lv_obj_clean(sdcard_file_list);
        esp_err_t ret = list_sdcard_files(file_path_info.path_back);
        if (ret == ESP_OK) {
            strcpy(file_path_info.path_now, file_path_info.path_back);
            file_path_info.path_index--;
            char *slash = strrchr(file_path_info.path_back, '/');
            if (slash != NULL) {
                *slash = '\0';
            }
            ESP_LOGI(TAG, "path_index: %d", file_path_info.path_index);
            ESP_LOGI(TAG, "path_now: %s", file_path_info.path_now);
            ESP_LOGI(TAG, "path_back: %s", file_path_info.path_back);
        }
    }
}

// 列出SD卡中的文件
static esp_err_t list_sdcard_files(char *path)
{
    esp_err_t ret;
    DIR *dir;
    struct dirent *ent;
    lv_obj_t *btn;
    if ((dir = opendir(path)) != NULL) {
        while ((ent = readdir(dir)) != NULL) {
            if (ent->d_type == DT_REG) {
                int file_type_flag = 0;
                const char *extension = strrchr(ent->d_name, '.');
                if (extension != NULL) {
                    extension++;
                    if (strcmp(extension, "mp3") == 0) {
                        file_type_flag = 1;
                    } else if (strcmp(extension, "wav") == 0) {
                        file_type_flag = 1;
                    } else if (strcmp(extension, "mp4") == 0) {
                        file_type_flag = 2;
                    } else if (strcmp(extension, "avi") == 0) {
                        file_type_flag = 2;
                    } else if (strcmp(extension, "jpg") == 0) {
                        file_type_flag = 3;
                    } else if (strcmp(extension, "jpeg") == 0) {
                        file_type_flag = 3;
                    } else if (strcmp(extension, "png") == 0) {
                        file_type_flag = 3;
                    } else if (strcmp(extension, "bmp") == 0) {
                        file_type_flag = 3;
                    } else if (strcmp(extension, "gif") == 0) {
                        file_type_flag = 3;
                    } else {
                        file_type_flag = 0;
                    }
                }
                lvgl_port_lock(0);
                switch (file_type_flag) {
                case 1:
                    btn = lv_list_add_btn(sdcard_file_list, LV_SYMBOL_AUDIO, (const char *)ent->d_name);
                    break;
                case 2:
                    btn = lv_list_add_btn(sdcard_file_list, LV_SYMBOL_VIDEO, (const char *)ent->d_name);
                    break;
                case 3:
                    btn = lv_list_add_btn(sdcard_file_list, LV_SYMBOL_IMAGE, (const char *)ent->d_name);
                    break;
                default:
                    btn = lv_list_add_btn(sdcard_file_list, LV_SYMBOL_FILE, (const char *)ent->d_name);
                    break;
                }
                lv_obj_t *icon = lv_obj_get_child(btn, 0);
                lv_obj_set_style_text_font(icon, &lv_font_montserrat_24, 0);
                lv_obj_add_event_cb(btn, file_list_btn_cb, LV_EVENT_CLICKED, NULL);
                lvgl_port_unlock();
            } else if (ent->d_type == DT_DIR) {
                lvgl_port_lock(0);
                btn = lv_list_add_btn(sdcard_file_list, LV_SYMBOL_DIRECTORY, (const char *)ent->d_name);
                lv_obj_t *icon = lv_obj_get_child(btn, 0);
                lv_obj_set_style_text_font(icon, &lv_font_montserrat_24, 0);
                lv_obj_add_event_cb(btn, file_list_btn_cb, LV_EVENT_CLICKED, NULL);
                lvgl_port_unlock();
            }
        }
        closedir(dir);
        ret = ESP_OK;
    } else {
        ESP_LOGE(TAG, "Failed to open directory %s.", path);
        ret = ESP_FAIL;
    }
    return ret;
}

// 文件点击 事件处理函数
static void file_list_btn_cb(lv_event_t *e)
{
    const char *file_name = NULL;
    file_name = lv_list_get_btn_text(lv_obj_get_parent(e->target), e->target);
    ESP_LOGI(TAG, "file name: %s", file_name);
    struct stat st;
    strcpy(file_path_info.path_back, file_path_info.path_now);
    strcat(file_path_info.path_now, "/");
    strcat(file_path_info.path_now, file_name);
    if (stat(file_path_info.path_now, &st) == 0) {
        if (S_ISDIR(st.st_mode)) {
            lv_obj_clean(sdcard_file_list);
            esp_err_t ret = list_sdcard_files(file_path_info.path_now);
            if (ret == ESP_OK) {
                file_path_info.path_index++;
                ESP_LOGI(TAG, "path_index: %d", file_path_info.path_index);
                ESP_LOGI(TAG, "path_now: %s", file_path_info.path_now);
                ESP_LOGI(TAG, "path_back: %s", file_path_info.path_back);
            }
            return;
        }
    }
    strcpy(file_path_info.path_now, file_path_info.path_back);
    char *slash = strrchr(file_path_info.path_back, '/');
    if (slash != NULL) {
        *slash = '\0';
    }
    ESP_LOGI(TAG, "path_index: %d", file_path_info.path_index);
    ESP_LOGI(TAG, "path_now: %s", file_path_info.path_now);
    ESP_LOGI(TAG, "path_back: %s", file_path_info.path_back);
}

// SD卡处理任务
static void task_process_sdcard(void *arg)
{
    esp_err_t ret;

    ret = bsp_sdcard_mount();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount filesystem.");
        lvgl_port_lock(0);
        lv_label_set_text(sdcard_label, "SD卡挂载不成功");
        lvgl_port_unlock();
        vTaskDelay(1000 / portTICK_PERIOD_MS);
        lvgl_port_lock(0);
        lv_obj_del(icon_in_obj);
        lvgl_port_unlock();
    } else {
        sdmmc_card_print_info(stdout, sdmmc_card);
        lvgl_port_lock(0);
        lv_label_set_text_fmt(sdcard_label, "SD: %lluGB",
            (((uint64_t)sdmmc_card->csd.capacity) * sdmmc_card->csd.sector_size) >> 30);
        lvgl_port_unlock();

        lvgl_port_lock(0);
        lv_obj_t *btn_back = lv_btn_create(sdcard_title);
        lv_obj_align(btn_back, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_size(btn_back, 60, 30);
        lv_obj_set_style_border_width(btn_back, 0, 0);
        lv_obj_set_style_pad_all(btn_back, 0, 0);
        lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_add_event_cb(btn_back, btn_sdback_cb, LV_EVENT_CLICKED, NULL);

        lv_obj_t *label_back = lv_label_create(btn_back);
        lv_label_set_text(label_back, LV_SYMBOL_LEFT);
        lv_obj_set_style_text_font(label_back, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(label_back, lv_color_hex(0xffffff), 0);
        lv_obj_align(label_back, LV_ALIGN_CENTER, -10, 0);

        sdcard_file_list = lv_list_create(icon_in_obj);
        lv_obj_set_size(sdcard_file_list, 320, 200);
        lv_obj_align(sdcard_file_list, LV_ALIGN_TOP_LEFT, 0, 40);
        lv_obj_set_style_border_width(sdcard_file_list, 0, 0);
        lv_obj_set_style_text_font(sdcard_file_list, &font_alipuhui20, 0);
        lv_obj_set_scrollbar_mode(sdcard_file_list, LV_SCROLLBAR_MODE_OFF);
        lvgl_port_unlock();

        file_path_info.path_index = 0;
        strcpy(file_path_info.path_now, SD_MOUNT_POINT);
        list_sdcard_files(file_path_info.path_now);
    }

    vTaskDelete(NULL);
}

// 进入SD卡应用程序
void sdcard_event_handler(lv_event_t *e)
{
    static lv_style_t style;
    lv_style_init(&style);
    lv_style_set_radius(&style, 10);
    lv_style_set_bg_opa(&style, LV_OPA_COVER);
    lv_style_set_bg_color(&style, lv_color_hex(0xffffff));
    lv_style_set_border_width(&style, 0);
    lv_style_set_pad_all(&style, 0);
    lv_style_set_width(&style, 320);
    lv_style_set_height(&style, 240);

    icon_in_obj = lv_obj_create(lv_scr_act());
    lv_obj_add_style(icon_in_obj, &style, 0);

    sdcard_title = lv_obj_create(icon_in_obj);
    lv_obj_set_size(sdcard_title, 320, 40);
    lv_obj_set_style_pad_all(sdcard_title, 0, 0);
    lv_obj_align(sdcard_title, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(sdcard_title, lv_color_hex(0x008b8b), 0);

    sdcard_label = lv_label_create(sdcard_title);
    lv_label_set_text(sdcard_label, "TF卡扫描中...");
    lv_obj_set_style_text_color(sdcard_label, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(sdcard_label, &font_alipuhui20, 0);
    lv_obj_align(sdcard_label, LV_ALIGN_CENTER, 0, 0);

    icon_flag = 3;

    xTaskCreatePinnedToCore(task_process_sdcard, "task_process_sdcard", 3 * 1024, NULL, 5, NULL, 1);
}
