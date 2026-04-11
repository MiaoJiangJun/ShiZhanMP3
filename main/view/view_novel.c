/**
 * @file view_novel.c
 * @brief 小说阅读器界面层：文件浏览器（仅显示目录和 .txt）+分块阅读器。
 *        业务逻辑全部封装在 ctrl/novel_ctrl.c，本文件仅含 LVGL UI 代码。
 */
#include "view_novel.h"
#include "app_ui_common.h"
#include "ctrl/novel_ctrl.h"
#include "esp32_s3_szp.h"
#include "misc/lv_txt.h"    /* lv_txt_get_size() — 动态测量文本高度 */
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <stdio.h>

static const char *TAG = "view_novel";

/* ================================================================
 * 常量
 * ================================================================ */
#define S_SCREEN_W      320
#define S_SCREEN_H      240
#define S_TOP_BAR_H     40
#define S_BOT_NAV_H     32    /* 底部导航栏高度（始终可见）*/
#define S_PAGE_H        (S_SCREEN_H - S_BOT_NAV_H)   /* 文本阅读区高度 = 208px */
#define S_PAGE_PAD_HOR  10    /* 文本区左右内边距 */
#define S_PAGE_PAD_VER  6     /* 文本区上下内边距 */
#define S_PAGE_W        (S_SCREEN_W - 2 * S_PAGE_PAD_HOR)  /* 文本换行宽度 = 300px */
#define S_LINE_SPACE    4     /* 行间距（与 label style 保持一致）*/
#define S_TEXT_H        (S_PAGE_H - 2 * S_PAGE_PAD_VER)    /* 文本可用高度 ≈ 196px */
#define S_PATH_BUF_LEN  512
#define S_READ_BUF_LEN  (NOVEL_READ_BUF_BYTES + 8)

/* 深色模式配色 */
#define S_COLOR_DARK_BG     0x1A1A2E
#define S_COLOR_DARK_TEXT   0xE0E0E0
/* 亮色模式配色 */
#define S_COLOR_LIGHT_BG    0xFFFFF0
#define S_COLOR_LIGHT_TEXT  0x1A1A2E
/* 顶底栏公共配色 */
#define S_COLOR_BAR_BG      0x000000
#define S_COLOR_NOVEL_THEME 0x7B68EE

/* ================================================================
 * 文件浏览器状态
 * ================================================================ */
#define S_BROWSER_PATH_BACK_DEPTH  16

typedef struct {
    uint8_t depth;
    char    path_now[S_PATH_BUF_LEN];
    char    path_back[S_PATH_BUF_LEN];
} s_browser_nav_t;

static s_browser_nav_t s_nav;
static lv_obj_t       *s_browser_title_bar;
static lv_obj_t       *s_browser_title_label;
static lv_obj_t       *s_browser_list;

/* ================================================================
 * 阅读器状态
 * ================================================================ */
static lv_obj_t    *s_reader_cont    = NULL;  /* 阅读器容器 */
static lv_obj_t    *s_page_cont      = NULL;  /* 文本阅读区（固定大小，不可滚动）*/
static lv_obj_t    *s_text_label     = NULL;  /* lv_label */
static lv_obj_t    *s_top_bar        = NULL;  /* 顶栏（默认隐藏）*/
static lv_obj_t    *s_bot_nav        = NULL;  /* 底部导航栏（始终可见）*/
static lv_obj_t    *s_lbl_page       = NULL;  /* 页码标签 */
static lv_obj_t    *s_btn_dark       = NULL;  /* 深色模式按钮 */
static lv_obj_t    *s_btn_prev       = NULL;  /* 上一页按钮 */
static lv_obj_t    *s_btn_next       = NULL;  /* 下一页按钮 */
static lv_timer_t  *s_bar_hide_timer = NULL;  /* 3s 自动隐藏定时器 */
static char         s_read_buf[S_READ_BUF_LEN]; /* 预读缓冲（静态全局，4 KB）*/
static int32_t      s_cur_fit_bytes  = 0;     /* 当前页测量结果（实际消耗字节数）*/
static bool         s_dark_mode      = false; /* 深色模式开关 */
static bool         s_bars_visible   = false; /* 顶栏当前是否可见 */

/* 跳页弹窗 */
static lv_obj_t    *s_jump_mask      = NULL;  /* 模态褆盖层 */
static lv_obj_t    *s_jump_popup     = NULL;  /* 跳页弹窗主体 */
static lv_obj_t    *s_jump_lbl_page  = NULL;  /* 弹窗内页码显示 */
static int32_t      s_jump_target    = 0;     /* 跳页目标页 */

/* ================================================================
 * 前向声明
 * ================================================================ */
static void s_show_browser(void);
static void s_open_reader(void);
static void s_refresh_page(void);
static void s_update_page_label(void);
static void s_apply_dark_mode(void);
static void s_show_bars(void);
static void s_hide_bars(void);
static void s_next_page_action(void);
static void s_prev_page_action(void);
static esp_err_t s_list_files(const char *path);
static void s_show_encoding_error(void);

/* ================================================================
 * 文件浏览器回调
 * ================================================================ */

/* 返回按钮 */
static void s_browser_back_cb(lv_event_t *e)
{
    (void)e;
    if (s_nav.depth == 0) {
        /* 根目录：卸载 SD 并退出应用 */
        bsp_sdcard_unmount();
        lv_obj_del(icon_in_obj);
        icon_in_obj = NULL;
        icon_flag   = 0;
    } else {
        /* 返回上级目录 */
        lv_obj_clean(s_browser_list);
        if (s_list_files(s_nav.path_back) == ESP_OK) {
            strncpy(s_nav.path_now, s_nav.path_back, S_PATH_BUF_LEN - 1);
            s_nav.depth--;
            char *slash = strrchr(s_nav.path_back, '/');
            if (slash) {
                *slash = '\0';
            }
        }
    }
}

/* 文件/目录 点击回调 */
static void s_file_btn_cb(lv_event_t *e)
{
    lv_obj_t   *btn  = lv_event_get_target(e);
    const char *name = lv_list_get_btn_text(lv_obj_get_parent(btn), btn);
    if (!name) {
        return;
    }

    /* 备份当前路径，拼接新路径到 path_now */
    strncpy(s_nav.path_back, s_nav.path_now, S_PATH_BUF_LEN - 1);
    size_t cur_len = strlen(s_nav.path_now);
    snprintf(s_nav.path_now + cur_len,
             S_PATH_BUF_LEN - cur_len,
             "/%s", name);

    struct stat st;
    if (stat(s_nav.path_now, &st) == 0 && S_ISDIR(st.st_mode)) {
        /* 进入子目录 */
        lv_obj_clean(s_browser_list);
        if (s_list_files(s_nav.path_now) == ESP_OK) {
            s_nav.depth++;
            ESP_LOGI(TAG, "enter dir depth=%d path=%s",
                     s_nav.depth, s_nav.path_now);
        }
    } else {
        /* 是 .txt 文件，打开阅读器 */
        ESP_LOGI(TAG, "open file: %s", s_nav.path_now);
        if (novel_ctrl_open(s_nav.path_now) == ESP_OK) {
            if (!novel_ctrl_is_utf8()) {
                /* 编码不支持（GBK 等），显示错误并关闭 */
                ESP_LOGW(TAG, "non-UTF-8 file: %s", s_nav.path_now);
                novel_ctrl_close();
                strncpy(s_nav.path_now, s_nav.path_back, S_PATH_BUF_LEN - 1);
                s_show_encoding_error();
            } else {
                /* 隐藏浏览器，建立阅读器 */
                lv_obj_add_flag(icon_in_obj, LV_OBJ_FLAG_HIDDEN);
                s_open_reader();
            }
        } else {
            /* 打开失败，回退 path_now */
            strncpy(s_nav.path_now, s_nav.path_back, S_PATH_BUF_LEN - 1);
            ESP_LOGE(TAG, "novel_ctrl_open failed");
        }
    }
}

/* 遗历目录，填充文件列表（仅显示目录和 .txt） */
static esp_err_t s_list_files(const char *path)
{
    DIR *dir = opendir(path);
    if (!dir) {
        ESP_LOGE(TAG, "opendir failed: %s", path);
        return ESP_FAIL;
    }
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        /* 跳过隐藏条目 */
        if (ent->d_name[0] == '.') {
            continue;
        }
        if (ent->d_type == DT_DIR) {
            lvgl_port_lock(0);
            lv_obj_t *btn = lv_list_add_btn(s_browser_list,
                                            LV_SYMBOL_DIRECTORY, ent->d_name);
            lv_obj_set_style_text_font(lv_obj_get_child(btn, 0),
                                       &lv_font_montserrat_20, 0);
            lv_obj_add_event_cb(btn, s_file_btn_cb, LV_EVENT_CLICKED, NULL);
            lvgl_port_unlock();
        } else if (ent->d_type == DT_REG) {
            const char *ext = strrchr(ent->d_name, '.');
            if (!ext) {
                continue;
            }
            if (strcasecmp(ext + 1, "txt") != 0) {
                continue;
            }
            lvgl_port_lock(0);
            lv_obj_t *btn = lv_list_add_btn(s_browser_list,
                                            LV_SYMBOL_LIST, ent->d_name);
            lv_obj_set_style_text_font(lv_obj_get_child(btn, 0),
                                       &lv_font_montserrat_20, 0);
            lv_obj_add_event_cb(btn, s_file_btn_cb, LV_EVENT_CLICKED, NULL);
            lvgl_port_unlock();
        }
    }
    closedir(dir);
    return ESP_OK;
}

/* SD 卡挂载任务 */
static void s_mount_task(void *arg)
{
    extern sdmmc_card_t *sdmmc_card;

    esp_err_t ret = bsp_sdcard_mount();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SD mount failed");
        lvgl_port_lock(0);
        lv_label_set_text(s_browser_title_label, "SD卡挂载失败");
        lvgl_port_unlock();
        vTaskDelay(pdMS_TO_TICKS(1500));
        lvgl_port_lock(0);
        lv_obj_del(icon_in_obj);
        lvgl_port_unlock();
        icon_in_obj = NULL;
        icon_flag   = 0;
        vTaskDelete(NULL);
        return;
    }

    /* 显示容量 */
    uint64_t cap = (uint64_t)sdmmc_card->csd.capacity
                 * sdmmc_card->csd.sector_size;
    lvgl_port_lock(0);
    lv_label_set_text_fmt(s_browser_title_label,
                          "选择小说 (%lluGB)", cap >> 30);
    lvgl_port_unlock();

    /* 返回按钮 */
    lvgl_port_lock(0);
    lv_obj_t *btn_back = lv_btn_create(s_browser_title_bar);
    lv_obj_align(btn_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_size(btn_back, 50, 30);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, s_browser_back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_back, lv_color_hex(0xffffff), 0);
    lv_obj_center(lbl_back);

    /* 文件列表 */
    s_browser_list = lv_list_create(icon_in_obj);
    lv_obj_set_size(s_browser_list, S_SCREEN_W, S_SCREEN_H - S_TOP_BAR_H);
    lv_obj_align(s_browser_list, LV_ALIGN_TOP_LEFT, 0, S_TOP_BAR_H);
    lv_obj_set_style_border_width(s_browser_list, 0, 0);
    lv_obj_set_style_text_font(s_browser_list, &font_alipuhui20, 0);
    lv_obj_set_scrollbar_mode(s_browser_list, LV_SCROLLBAR_MODE_OFF);
    lvgl_port_unlock();

    s_nav.depth = 0;
    strncpy(s_nav.path_now, SD_MOUNT_POINT, S_PATH_BUF_LEN - 1);
    s_nav.path_now[S_PATH_BUF_LEN - 1]  = '\0';
    s_nav.path_back[0] = '\0';
    s_list_files(s_nav.path_now);

    vTaskDelete(NULL);
}

/* 编码错误提示弹窗 */
static void s_encoding_err_close_cb(lv_event_t *e)
{
    lv_obj_t *popup = (lv_obj_t *)lv_event_get_user_data(e);
    if (popup) {
        lv_obj_del(popup);
    }
}

static void s_show_encoding_error(void)
{
    /* 半透明模态遮罩 */
    lv_obj_t *mask = lv_obj_create(icon_in_obj);
    lv_obj_set_size(mask, S_SCREEN_W, S_SCREEN_H);
    lv_obj_align(mask, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(mask, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(mask, LV_OPA_60, 0);
    lv_obj_set_style_border_width(mask, 0, 0);
    lv_obj_set_style_radius(mask, 0, 0);
    lv_obj_clear_flag(mask, LV_OBJ_FLAG_SCROLLABLE);

    /* 弹窗主体 */
    lv_obj_t *popup = lv_obj_create(mask);
    lv_obj_set_size(popup, 280, 140);
    lv_obj_align(popup, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(popup, lv_color_hex(0x2D2D2D), 0);
    lv_obj_set_style_radius(popup, 8, 0);
    lv_obj_set_style_border_width(popup, 0, 0);
    lv_obj_clear_flag(popup, LV_OBJ_FLAG_SCROLLABLE);

    /* 提示文字 */
    lv_obj_t *lbl = lv_label_create(popup);
    lv_obj_set_width(lbl, 260);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_label_set_text(lbl,
        "编码不支持\n"
        "该文件为 GBK 编码，请用电脑\n"
        "将其另存为 UTF-8 格式后重试。");
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xF0F0F0), 0);
    lv_obj_set_style_text_font(lbl, &font_alipuhui20, 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 10);

    /* 关闭按钮 */
    lv_obj_t *btn = lv_btn_create(popup);
    lv_obj_set_size(btn, 100, 32);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_obj_set_style_bg_color(btn, lv_color_hex(S_COLOR_NOVEL_THEME), 0);
    lv_obj_add_event_cb(btn, s_encoding_err_close_cb, LV_EVENT_CLICKED, mask);
    lv_obj_t *btn_lbl = lv_label_create(btn);
    lv_label_set_text(btn_lbl, "确定");
    lv_obj_set_style_text_font(btn_lbl, &font_alipuhui20, 0);
    lv_obj_center(btn_lbl);
}

/* 显示浏览器界面 */
static void s_show_browser(void)
{
    /* 删除阅读器（如果存在）*/
    if (s_reader_cont) {
        lv_obj_del(s_reader_cont);
        s_reader_cont    = NULL;
        s_page_cont      = NULL;
        s_text_label     = NULL;
        s_top_bar        = NULL;
        s_bot_nav        = NULL;
        s_lbl_page       = NULL;
        s_btn_dark       = NULL;
        s_btn_prev       = NULL;
        s_btn_next       = NULL;
        s_bars_visible   = false;
        s_cur_fit_bytes  = 0;
        if (s_bar_hide_timer) {
            lv_timer_del(s_bar_hide_timer);
            s_bar_hide_timer = NULL;
        }
    }
    novel_ctrl_close();
    /* 重新显示浏览器 */
    lv_obj_clear_flag(icon_in_obj, LV_OBJ_FLAG_HIDDEN);
}

/* ================================================================
 * 阅读器回调
 * ================================================================ */

/* 3 秒后自动隐藏顶底栏 */
static void s_bar_hide_timer_cb(lv_timer_t *t)
{
    (void)t;
    s_hide_bars();
    lv_timer_del(s_bar_hide_timer);
    s_bar_hide_timer = NULL;
}

/* 应用深色/亮色模式样式 */
static void s_apply_dark_mode(void)
{
    lv_color_t bg_color   = s_dark_mode ? lv_color_hex(S_COLOR_DARK_BG)
                                        : lv_color_hex(S_COLOR_LIGHT_BG);
    lv_color_t text_color = s_dark_mode ? lv_color_hex(S_COLOR_DARK_TEXT)
                                        : lv_color_hex(S_COLOR_LIGHT_TEXT);
    if (s_page_cont) {
        lv_obj_set_style_bg_color(s_page_cont, bg_color, 0);
        lv_obj_set_style_bg_opa(s_page_cont, LV_OPA_COVER, 0);
    }
    if (s_text_label) {
        lv_obj_set_style_text_color(s_text_label, text_color, 0);
    }
    if (s_btn_dark) {
        lv_obj_t *lbl = lv_obj_get_child(s_btn_dark, 0);
        if (lbl) {
            lv_label_set_text(lbl, s_dark_mode ? LV_SYMBOL_EYE_OPEN : LV_SYMBOL_EYE_CLOSE);
        }
    }
}

/* 显示顶栏（以叠加方式浮在阅读区上方，不改变文本区尺寸）*/
static void s_show_bars(void)
{
    if (!s_reader_cont) {
        return;
    }
    s_bars_visible = true;
    lv_obj_clear_flag(s_top_bar, LV_OBJ_FLAG_HIDDEN);
    /* 重置 3 秒自动隐藏定时器 */
    if (s_bar_hide_timer) {
        lv_timer_reset(s_bar_hide_timer);
    } else {
        s_bar_hide_timer = lv_timer_create(s_bar_hide_timer_cb, 3000, NULL);
        lv_timer_set_repeat_count(s_bar_hide_timer, 1);
    }
}

/* 隐藏顶栏 */
static void s_hide_bars(void)
{
    if (!s_reader_cont) {
        return;
    }
    s_bars_visible = false;
    lv_obj_add_flag(s_top_bar, LV_OBJ_FLAG_HIDDEN);
}

/* 阅读区分区点击：左 1/4 翻上页，右 1/4 翻下页，中间切换顶栏 */
static void s_page_click_cb(lv_event_t *e)
{
    (void)e;
    lv_indev_t  *indev = lv_indev_get_act();
    lv_point_t   pt    = {0, 0};
    if (indev) { lv_indev_get_point(indev, &pt); }

    if (pt.x < 80) {
        s_prev_page_action();
    } else if (pt.x > 240) {
        s_next_page_action();
    } else {
        /* 中间区域：切换顶栏显示/隐藏 */
        if (s_bars_visible) {
            if (s_bar_hide_timer) {
                lv_timer_del(s_bar_hide_timer);
                s_bar_hide_timer = NULL;
            }
            s_hide_bars();
        } else {
            s_show_bars();
        }
    }
}

/* 退出阅读器 返回浏览器 */
static void s_exit_btn_cb(lv_event_t *e)
{
    (void)e;
    s_show_browser();
}

/* 深色模式切换 */
static void s_dark_mode_btn_cb(lv_event_t *e)
{
    (void)e;
    s_dark_mode = !s_dark_mode;
    s_apply_dark_mode();
    /* 重置自动隐藏计时器 */
    if (s_bar_hide_timer) {
        lv_timer_reset(s_bar_hide_timer);
    }
}

/* 下一页和上一页动作 */
static void s_next_page_action(void)
{
    if (!s_text_label) { return; }
    novel_ctrl_advance_page(s_cur_fit_bytes > 0 ? s_cur_fit_bytes : 1);
    s_refresh_page();
    s_update_page_label();
}

static void s_prev_page_action(void)
{
    if (!s_text_label) { return; }
    if (novel_ctrl_is_first_page()) { return; }
    if (novel_ctrl_back_page()) {
        s_refresh_page();
        s_update_page_label();
    }
}

/* 底部导航按钮回调 */
static void s_prev_btn_cb(lv_event_t *e)
{
    (void)e;
    s_prev_page_action();
}

static void s_next_btn_cb(lv_event_t *e)
{
    (void)e;
    s_next_page_action();
}

/* 更新底部导航栏页码标签 */
static void s_update_page_label(void)
{
    if (!s_lbl_page) { return; }
    int32_t cur   = novel_ctrl_get_cur_page() + 1;
    int32_t total = novel_ctrl_get_total_pages();
    lv_label_set_text_fmt(s_lbl_page, "%ld/%ld", (long)cur, (long)total);
}

/* 动态测量当前内容在阅读区内能容纳的最大字节数（二分查找 + UTF-8 对齐）*/
static int32_t s_measure_fit_bytes(char *buf, int32_t buf_len)
{
    if (buf_len <= 0) { return 0; }
    lv_point_t sz;
    /* 先尝试全部内容 */
    lv_txt_get_size(&sz, buf, &font_alipuhui20, 0, S_LINE_SPACE,
                    S_PAGE_W, LV_TEXT_FLAG_NONE);
    if (sz.y <= S_TEXT_H) { return buf_len; }
    /* 二分查找最大可院内字节数 */
    int32_t lo = 0, hi = buf_len, best = 0;
    while (lo <= hi) {
        int32_t mid   = (lo + hi) / 2;
        int32_t split = mid;
        /* UTF-8 对齐：向前回退到首字节 */
        while (split > 0 && ((uint8_t)buf[split] & 0xC0) == 0x80) { split--; }
        if (split == 0 && mid > 0) { lo = mid + 1; continue; }
        char saved  = buf[split];
        buf[split]  = '\0';
        lv_txt_get_size(&sz, buf, &font_alipuhui20, 0, S_LINE_SPACE,
                        S_PAGE_W, LV_TEXT_FLAG_NONE);
        buf[split]  = saved;
        if (sz.y <= S_TEXT_H) {
            best = split;
            lo   = mid + 1;
        } else {
            hi   = mid - 1;
        }
    }
    return best;
}

/* 预读并测量当前页，展示到 s_text_label */
static void s_refresh_page(void)
{
    if (!s_text_label) { return; }
    int32_t n = novel_ctrl_fill_buf(s_read_buf, S_READ_BUF_LEN);
    if (n <= 0) {
        lv_label_set_text(s_text_label, "—全书完—");
        s_cur_fit_bytes = 0;
        return;
    }
    /* 动态测量本页实际能容纳的字节数 */
    s_cur_fit_bytes = s_measure_fit_bytes(s_read_buf, n);
    if (s_cur_fit_bytes <= 0) { s_cur_fit_bytes = n; }  /* 安全墙 */
    s_read_buf[s_cur_fit_bytes] = '\0';
    /* s_read_buf 为静态全局变量，生命周期覆盖整个阅读器，可安全使用 static */
    lv_label_set_text_static(s_text_label, s_read_buf);
}

/* ================================================================
 * 跳页弹窗
 * ================================================================ */

static void s_jump_mask_close(void)
{
    if (s_jump_mask) {
        lv_obj_del(s_jump_mask);
        s_jump_mask  = NULL;
        s_jump_popup = NULL;
        s_jump_lbl_page = NULL;
    }
}

/* 应用跳页并关闭弹窗 */
static void s_jump_confirm_cb(lv_event_t *e)
{
    (void)e;
    novel_ctrl_jump_to_page(s_jump_target);
    s_refresh_page();
    s_update_page_label();
    s_jump_mask_close();
    /* 重置自动隐藏计时器 */
    if (s_bar_hide_timer) {
        lv_timer_reset(s_bar_hide_timer);
    }
}

/* 取消跳页 */
static void s_jump_cancel_cb(lv_event_t *e)
{
    (void)e;
    s_jump_mask_close();
    if (s_bar_hide_timer) {
        lv_timer_reset(s_bar_hide_timer);
    }
}

/* 页码增幅回调（通过 user_data 传入小数 delta） */
static void s_jump_delta_cb(lv_event_t *e)
{
    int32_t delta   = (int32_t)(intptr_t)lv_event_get_user_data(e);
    int32_t total   = novel_ctrl_get_total_pages();
    s_jump_target  += delta;
    if (s_jump_target < 0) {
        s_jump_target = 0;
    } else if (s_jump_target >= total) {
        s_jump_target = total - 1;
    }
    if (s_jump_lbl_page) {
        lv_label_set_text_fmt(s_jump_lbl_page,
                              "第 %ld 页", (long)(s_jump_target + 1));
    }
}

/* 创建跳页弹窗 */
static void s_open_jump_popup(void)
{
    s_jump_target = novel_ctrl_get_cur_page();

    /* 模态覆盖层（拦截浏览器穿透点击） */
    s_jump_mask = lv_obj_create(s_reader_cont);
    lv_obj_set_size(s_jump_mask, S_SCREEN_W, S_SCREEN_H);
    lv_obj_set_pos(s_jump_mask, 0, 0);
    lv_obj_set_style_bg_color(s_jump_mask, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_jump_mask, 120, 0);
    lv_obj_set_style_border_width(s_jump_mask, 0, 0);
    lv_obj_set_style_pad_all(s_jump_mask, 0, 0);
    lv_obj_set_style_radius(s_jump_mask, 0, 0);
    lv_obj_add_flag(s_jump_mask, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_jump_mask, s_jump_cancel_cb, LV_EVENT_CLICKED, NULL);

    /* 弹窗主体（居中，高度自适应） */
    s_jump_popup = lv_obj_create(s_jump_mask);
    lv_obj_set_size(s_jump_popup, 300, LV_SIZE_CONTENT);
    lv_obj_align(s_jump_popup, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_jump_popup,
        s_dark_mode ? lv_color_hex(0x2A2A4E) : lv_color_hex(0xF5F5F5), 0);
    lv_obj_set_style_border_color(s_jump_popup,
        lv_color_hex(S_COLOR_NOVEL_THEME), 0);
    lv_obj_set_style_border_width(s_jump_popup, 2, 0);
    lv_obj_set_style_radius(s_jump_popup, 10, 0);
    lv_obj_set_style_pad_all(s_jump_popup, 10, 0);
    lv_obj_set_flex_flow(s_jump_popup, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_jump_popup, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    /* 防止弹窗点击事件向下传递到覆盖层（从而解除模态）*/
    lv_obj_add_flag(s_jump_popup, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_jump_popup, LV_OBJ_FLAG_EVENT_BUBBLE);

    /* ---- 跳转提示标题 ---- */
    lv_obj_t *lbl_title = lv_label_create(s_jump_popup);
    lv_obj_set_style_text_font(lbl_title, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(lbl_title,
        s_dark_mode ? lv_color_hex(S_COLOR_DARK_TEXT)
                    : lv_color_hex(S_COLOR_LIGHT_TEXT), 0);
    lv_label_set_text(lbl_title, "跳转到页：");

    /* ---- 页码显示行 ---- */
    s_jump_lbl_page = lv_label_create(s_jump_popup);
    lv_obj_set_style_text_font(s_jump_lbl_page, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(s_jump_lbl_page,
        lv_color_hex(S_COLOR_NOVEL_THEME), 0);
    lv_label_set_text_fmt(s_jump_lbl_page,
                          "第 %ld 页", (long)(s_jump_target + 1));

    /* ---- 按钮行求助反向描述 ---- */
    static const struct {
        const char *text;
        int32_t     delta;
    } k_delta_btns[] = {
        { "-100", -100 }, { "-10", -10 }, { "-1", -1 },
        { "+1",    +1  }, { "+10", +10 }, { "+100", +100 },
    };
    static lv_style_t s_dbtn_style;
    static bool s_dbtn_style_init = false;
    if (!s_dbtn_style_init) {
        s_dbtn_style_init = true;
        lv_style_init(&s_dbtn_style);
        lv_style_set_radius(&s_dbtn_style, 6);
        lv_style_set_pad_hor(&s_dbtn_style, 6);
        lv_style_set_pad_ver(&s_dbtn_style, 4);
        lv_style_set_bg_color(&s_dbtn_style, lv_color_hex(S_COLOR_NOVEL_THEME));
        lv_style_set_text_color(&s_dbtn_style, lv_color_hex(0xffffff));
        lv_style_set_border_width(&s_dbtn_style, 0);
    }

    /* 按钮容器（水平排列） */
    lv_obj_t *btn_row = lv_obj_create(s_jump_popup);
    lv_obj_set_size(btn_row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(btn_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btn_row, 0, 0);
    lv_obj_set_style_pad_all(btn_row, 4, 0);
    lv_obj_set_flex_flow(btn_row, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(btn_row, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    for (int32_t i = 0; i < 6; i++) {
        lv_obj_t *btn = lv_btn_create(btn_row);
        lv_obj_add_style(btn, &s_dbtn_style, 0);
        lv_obj_set_size(btn, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_t *lbl = lv_label_create(btn);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_20, 0);
        lv_label_set_text(lbl, k_delta_btns[i].text);
        /* 将 delta 封装为指针整数地址传入回调 */
        lv_obj_add_event_cb(btn, s_jump_delta_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)k_delta_btns[i].delta);
    }

    /* ---- 确认/取消行 ---- */
    lv_obj_t *act_row = lv_obj_create(s_jump_popup);
    lv_obj_set_size(act_row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(act_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(act_row, 0, 0);
    lv_obj_set_style_pad_all(act_row, 4, 0);
    lv_obj_set_flex_flow(act_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(act_row, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *btn_confirm = lv_btn_create(act_row);
    lv_obj_add_style(btn_confirm, &s_dbtn_style, 0);
    lv_obj_set_size(btn_confirm, 110, LV_SIZE_CONTENT);
    lv_obj_add_event_cb(btn_confirm, s_jump_confirm_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_confirm = lv_label_create(btn_confirm);
    lv_obj_set_style_text_font(lbl_confirm, &font_alipuhui20, 0);
    lv_label_set_text(lbl_confirm, "确认跳转");
    lv_obj_center(lbl_confirm);

    lv_obj_t *btn_cancel = lv_btn_create(act_row);
    lv_obj_set_style_bg_color(btn_cancel, lv_color_hex(0x888888), 0);
    lv_obj_set_style_border_width(btn_cancel, 0, 0);
    lv_obj_set_style_radius(btn_cancel, 6, 0);
    lv_obj_set_size(btn_cancel, 90, LV_SIZE_CONTENT);
    lv_obj_add_event_cb(btn_cancel, s_jump_cancel_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_cancel = lv_label_create(btn_cancel);
    lv_obj_set_style_text_font(lbl_cancel, &font_alipuhui20, 0);
    lv_label_set_text(lbl_cancel, "取消");
    lv_obj_center(lbl_cancel);
}

static void s_jump_btn_cb(lv_event_t *e)
{
    (void)e;
    /* 打开弹窗时先忽略自动隐藏定时器 */
    if (s_bar_hide_timer) {
        lv_timer_del(s_bar_hide_timer);
        s_bar_hide_timer = NULL;
    }
    s_open_jump_popup();
}

/* ================================================================
 * 阅读器界面构建
 * ================================================================ */
static void s_open_reader(void)
{
    lv_color_t bg_color   = s_dark_mode ? lv_color_hex(S_COLOR_DARK_BG)
                                        : lv_color_hex(S_COLOR_LIGHT_BG);
    lv_color_t text_color = s_dark_mode ? lv_color_hex(S_COLOR_DARK_TEXT)
                                        : lv_color_hex(S_COLOR_LIGHT_TEXT);

    s_jump_mask     = NULL;
    s_jump_popup    = NULL;
    s_jump_lbl_page = NULL;
    s_bars_visible  = false;
    s_cur_fit_bytes = 0;

    /* ---- 阅读器全屏容器 ---- */
    s_reader_cont = lv_obj_create(lv_scr_act());
    lv_obj_set_size(s_reader_cont, S_SCREEN_W, S_SCREEN_H);
    lv_obj_set_pos(s_reader_cont, 0, 0);
    lv_obj_set_style_radius(s_reader_cont, 0, 0);
    lv_obj_set_style_border_width(s_reader_cont, 0, 0);
    lv_obj_set_style_pad_all(s_reader_cont, 0, 0);
    lv_obj_set_style_clip_corner(s_reader_cont, true, 0);
    lv_obj_set_style_bg_color(s_reader_cont, bg_color, 0);
    lv_obj_set_style_bg_opa(s_reader_cont, LV_OPA_COVER, 0);

    /* ---- 文本阅读区（固定大小，不可滚动）---- */
    s_page_cont = lv_obj_create(s_reader_cont);
    lv_obj_set_size(s_page_cont, S_SCREEN_W, S_PAGE_H);
    lv_obj_set_pos(s_page_cont, 0, 0);
    lv_obj_set_style_radius(s_page_cont, 0, 0);
    lv_obj_set_style_border_width(s_page_cont, 0, 0);
    lv_obj_set_style_pad_hor(s_page_cont, S_PAGE_PAD_HOR, 0);
    lv_obj_set_style_pad_ver(s_page_cont, S_PAGE_PAD_VER, 0);
    lv_obj_set_style_bg_color(s_page_cont, bg_color, 0);
    lv_obj_set_style_bg_opa(s_page_cont, LV_OPA_COVER, 0);
    lv_obj_set_style_clip_corner(s_page_cont, true, 0);
    lv_obj_clear_flag(s_page_cont, LV_OBJ_FLAG_SCROLLABLE);  /* 禁止滚动 */
    /* 分区翻页触控 */
    lv_obj_add_flag(s_page_cont, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_page_cont, s_page_click_cb, LV_EVENT_CLICKED, NULL);

    /* lv_label：固定宽度、自动换行，高度由内容撑开（被容器 clip 截断）*/
    s_text_label = lv_label_create(s_page_cont);
    lv_label_set_long_mode(s_text_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_text_label, S_PAGE_W);
    lv_obj_set_style_text_font(s_text_label, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(s_text_label, text_color, 0);
    lv_obj_set_style_text_line_space(s_text_label, S_LINE_SPACE, 0);
    lv_obj_align(s_text_label, LV_ALIGN_TOP_LEFT, 0, 0);

    /* ---- 始终可见底部导航栏（32px）---- */
    s_bot_nav = lv_obj_create(s_reader_cont);
    lv_obj_set_size(s_bot_nav, S_SCREEN_W, S_BOT_NAV_H);
    lv_obj_set_pos(s_bot_nav, 0, S_PAGE_H);
    lv_obj_set_style_bg_color(s_bot_nav, lv_color_hex(S_COLOR_BAR_BG), 0);
    lv_obj_set_style_bg_opa(s_bot_nav, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_bot_nav, 0, 0);
    lv_obj_set_style_pad_hor(s_bot_nav, 4, 0);
    lv_obj_set_style_pad_ver(s_bot_nav, 2, 0);
    lv_obj_set_style_radius(s_bot_nav, 0, 0);
    lv_obj_clear_flag(s_bot_nav, LV_OBJ_FLAG_SCROLLABLE);

    /* 上一页按钮 */
    s_btn_prev = lv_btn_create(s_bot_nav);
    lv_obj_set_size(s_btn_prev, 58, S_BOT_NAV_H - 6);
    lv_obj_align(s_btn_prev, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_bg_color(s_btn_prev, lv_color_hex(S_COLOR_NOVEL_THEME), 0);
    lv_obj_set_style_border_width(s_btn_prev, 0, 0);
    lv_obj_set_style_radius(s_btn_prev, 4, 0);
    lv_obj_set_style_pad_all(s_btn_prev, 2, 0);
    lv_obj_add_event_cb(s_btn_prev, s_prev_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_prev = lv_label_create(s_btn_prev);
    lv_obj_set_style_text_font(lbl_prev, &font_alipuhui20, 0);
    lv_label_set_text(lbl_prev, "<上页");
    lv_obj_center(lbl_prev);

    /* 页码标签（居中）*/
    s_lbl_page = lv_label_create(s_bot_nav);
    lv_obj_set_style_text_font(s_lbl_page, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(s_lbl_page, lv_color_hex(0xDDDDDD), 0);
    lv_obj_align(s_lbl_page, LV_ALIGN_CENTER, 0, 0);

    /* 下一页按钮 */
    s_btn_next = lv_btn_create(s_bot_nav);
    lv_obj_set_size(s_btn_next, 58, S_BOT_NAV_H - 6);
    lv_obj_align(s_btn_next, LV_ALIGN_RIGHT_MID, -64, 0);
    lv_obj_set_style_bg_color(s_btn_next, lv_color_hex(S_COLOR_NOVEL_THEME), 0);
    lv_obj_set_style_border_width(s_btn_next, 0, 0);
    lv_obj_set_style_radius(s_btn_next, 4, 0);
    lv_obj_set_style_pad_all(s_btn_next, 2, 0);
    lv_obj_add_event_cb(s_btn_next, s_next_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_next = lv_label_create(s_btn_next);
    lv_obj_set_style_text_font(lbl_next, &font_alipuhui20, 0);
    lv_label_set_text(lbl_next, "下页>");
    lv_obj_center(lbl_next);

    /* 跳页按钮 */
    lv_obj_t *btn_jump = lv_btn_create(s_bot_nav);
    lv_obj_set_size(btn_jump, 56, S_BOT_NAV_H - 6);
    lv_obj_align(btn_jump, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(btn_jump, lv_color_hex(0x555577), 0);
    lv_obj_set_style_border_width(btn_jump, 0, 0);
    lv_obj_set_style_radius(btn_jump, 4, 0);
    lv_obj_set_style_pad_all(btn_jump, 2, 0);
    lv_obj_add_event_cb(btn_jump, s_jump_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_jump = lv_label_create(btn_jump);
    lv_obj_set_style_text_font(lbl_jump, &font_alipuhui20, 0);
    lv_label_set_text(lbl_jump, "跳页");
    lv_obj_center(lbl_jump);

    /* ---- 顶栏（默认隐藏，点击阅读区中部呼出）---- */
    s_top_bar = lv_obj_create(s_reader_cont);
    lv_obj_set_size(s_top_bar, S_SCREEN_W, S_TOP_BAR_H);
    lv_obj_set_pos(s_top_bar, 0, 0);
    lv_obj_set_style_bg_color(s_top_bar, lv_color_hex(S_COLOR_BAR_BG), 0);
    lv_obj_set_style_bg_opa(s_top_bar, 210, 0);
    lv_obj_set_style_border_width(s_top_bar, 0, 0);
    lv_obj_set_style_pad_all(s_top_bar, 5, 0);
    lv_obj_set_style_radius(s_top_bar, 0, 0);
    lv_obj_add_flag(s_top_bar, LV_OBJ_FLAG_HIDDEN);

    /* 退出按钮 */
    lv_obj_t *btn_exit = lv_btn_create(s_top_bar);
    lv_obj_set_size(btn_exit, 60, 30);
    lv_obj_align(btn_exit, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_bg_color(btn_exit, lv_color_hex(S_COLOR_NOVEL_THEME), 0);
    lv_obj_set_style_border_width(btn_exit, 0, 0);
    lv_obj_set_style_radius(btn_exit, 6, 0);
    lv_obj_set_style_pad_all(btn_exit, 4, 0);
    lv_obj_add_event_cb(btn_exit, s_exit_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_exit = lv_label_create(btn_exit);
    lv_obj_set_style_text_font(lbl_exit, &font_alipuhui20, 0);
    lv_label_set_text(lbl_exit, "«退出");
    lv_obj_center(lbl_exit);

    /* 文件名标签 */
    lv_obj_t *lbl_fname = lv_label_create(s_top_bar);
    lv_obj_set_style_text_font(lbl_fname, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(lbl_fname, lv_color_hex(0xffffff), 0);
    lv_label_set_long_mode(lbl_fname, LV_LABEL_LONG_DOT);
    lv_obj_set_size(lbl_fname, 170, S_TOP_BAR_H - 10);
    lv_obj_align(lbl_fname, LV_ALIGN_CENTER, -10, 0);
    lv_label_set_text(lbl_fname, novel_ctrl_get_filename());

    /* 深色模式按钮 */
    s_btn_dark = lv_btn_create(s_top_bar);
    lv_obj_set_size(s_btn_dark, 36, 30);
    lv_obj_align(s_btn_dark, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(s_btn_dark, lv_color_hex(0x444466), 0);
    lv_obj_set_style_border_width(s_btn_dark, 0, 0);
    lv_obj_set_style_radius(s_btn_dark, 6, 0);
    lv_obj_set_style_pad_all(s_btn_dark, 4, 0);
    lv_obj_add_event_cb(s_btn_dark, s_dark_mode_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_dark = lv_label_create(s_btn_dark);
    lv_label_set_text(lbl_dark, s_dark_mode ? LV_SYMBOL_EYE_OPEN : LV_SYMBOL_EYE_CLOSE);
    lv_obj_set_style_text_font(lbl_dark, &lv_font_montserrat_20, 0);
    lv_obj_center(lbl_dark);

    /* ---- 加载首页 ---- */
    s_refresh_page();
    s_update_page_label();

    ESP_LOGI(TAG, "reader opened: %s", novel_ctrl_get_filename());
}

/* ================================================================
 * 公共入口
 * ================================================================ */
void view_novel_show(lv_event_t *e)
{
    (void)e;
    icon_flag   = 7;
    s_dark_mode = false;

    static lv_style_t s_bg_style;
    lv_style_init(&s_bg_style);
    lv_style_set_radius(&s_bg_style, 0);
    lv_style_set_bg_opa(&s_bg_style, LV_OPA_COVER);
    lv_style_set_bg_color(&s_bg_style, lv_color_hex(0xffffff));
    lv_style_set_border_width(&s_bg_style, 0);
    lv_style_set_pad_all(&s_bg_style, 0);
    lv_style_set_width(&s_bg_style, S_SCREEN_W);
    lv_style_set_height(&s_bg_style, S_SCREEN_H);

    icon_in_obj = lv_obj_create(lv_scr_act());
    lv_obj_add_style(icon_in_obj, &s_bg_style, 0);

    /* 标题栏 */
    s_browser_title_bar = lv_obj_create(icon_in_obj);
    lv_obj_set_size(s_browser_title_bar, S_SCREEN_W, S_TOP_BAR_H);
    lv_obj_align(s_browser_title_bar, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(s_browser_title_bar,
                              lv_color_hex(S_COLOR_NOVEL_THEME), 0);
    lv_obj_set_style_border_width(s_browser_title_bar, 0, 0);
    lv_obj_set_style_pad_all(s_browser_title_bar, 0, 0);

    s_browser_title_label = lv_label_create(s_browser_title_bar);
    lv_label_set_text(s_browser_title_label, "SD卡扫描中...");
    lv_obj_set_style_text_color(s_browser_title_label,
                                lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(s_browser_title_label, &font_alipuhui20, 0);
    lv_obj_align(s_browser_title_label, LV_ALIGN_CENTER, 0, 0);

    /* 刘表包占位，挂载任务完成后填充 */
    s_browser_list = NULL;

    /* 路径状态初始化 */
    s_nav.depth = 0;
    s_nav.path_now[0]  = '\0';
    s_nav.path_back[0] = '\0';

    xTaskCreatePinnedToCore(s_mount_task, "novel_mount",
                            4 * 1024, NULL, 5, NULL, 1);

}