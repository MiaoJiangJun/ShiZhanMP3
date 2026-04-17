/**
 * @file view_novel.c
 * @brief 小说阅读器界面层：TF 卡文件浏览器（仅显示 .txt）+ 分块翻页阅读器
 *
 * ─────────────────────────────────────────────────────────────────
 * 【模块架构】
 *   ┌────────────────────────────────────────────────────────────┐
 *   │  view_novel.c（UI 层）                                      │
 *   │    ├── 文件浏览器（lv_list + POSIX dirent）                │
 *   │    └── 阅读器（lv_label + 分区翻页 + 深色模式 + 跳页弹窗）  │
 *   └─────────────────────── 调用 ───────────────────────────────┘
 *         │
 *   ┌─────┼──────────────────────────────────┐
 *   │  ctrl/novel_ctrl.c（控制层）             │
 *   │    ├── novel_ctrl_open/close            │
 *   │    ├── novel_ctrl_fill_buf：顺序读取     │
 *   │    ├── novel_ctrl_advance_page          │
 *   │    ├── novel_ctrl_back_page             │
 *   │    └── novel_ctrl_jump_to_page          │
 *   └──────────────────────────────────────────┘
 *
 * 【分页算法（s_measure_fit_bytes）】
 *   每次翻页时，novel_ctrl_fill_buf 从文件中读取约 4KB 内容到 s_read_buf。
 *   然后通过 lv_txt_get_size + 二分查找确定：在当前字体 + 行距 + 页面宽度下，
 *   s_read_buf 中最多能填满 S_TEXT_H=196px 高度的字符数。
 *   找到字节分割点 → 截断 → 用 lv_label_set_text_static 展示。
 *   注意：UTF-8 对齐（避免切断多字节字符）通过向前回退到首字节实现。
 *
 * 【布局结构（320×240）】
 *   浏览器界面：
 *     [标题栏 40px][lv_list 200px（目录+.txt 文件）]
 *   阅读器界面：
 *     [文本阅读区 208px（固定大小，不可滚动，clip 截断溢出部分）]
 *     [底部导航 32px（<上页 | 页码 | 下页> | 跳页按钮）]
 *     [顶栏 40px，默认隐藏，点击阅读区中部浮出（覆盖在文本区顶部）]
 *
 * 【分区点击翻页】
 *   点击阅读区 x < 80：上一页
 *   点击阅读区 x > 240：下一页
 *   点击阅读区中间部分：切换顶栏显示/隐藏（3 秒后自动隐藏）
 *
 * ─────────────────────────────────────────────────────────────────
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
 * 布局常量（单位：像素）
 *
 *   ┌──────────────────────────────────────────────────┐ y=0
 *   │             文本阅读区  S_PAGE_H = 208px          │
 *   │  [PAD_VER=6]                                      │
 *   │  [PAD_HOR=10] 文字 [PAD_HOR=10]                  │  文字宽 S_PAGE_W=300
 *   │  (S_TEXT_H = 208 - 2×6 = 196px 可用)             │
 *   ├──────────────────────────────────────────────────┤ y=208
 *   │         底部导航栏  S_BOT_NAV_H = 32px            │
 *   └──────────────────────────────────────────────────┘ y=240
 *
 * 顶栏（S_TOP_BAR_H = 40px）以 z-order 叠加在文本区上方，默认隐藏。
 * 注意：文本阅读区不包含顶栏高度（顶栏是浮层，不压缩文本区）。
 * ================================================================ */
#define S_SCREEN_W      320
#define S_SCREEN_H      240
#define S_TOP_BAR_H     40
#define S_BOT_NAV_H     32    /**< 底部导航栏高度（始终可见）*/
#define S_PAGE_H        (S_SCREEN_H - S_BOT_NAV_H)   /**< 文本阅读区高度 = 208px */
#define S_PAGE_PAD_HOR  10    /**< 文本区左右内边距（各 10px，总减少 20px）*/
#define S_PAGE_PAD_VER  6     /**< 文本区上下内边距（各 6px，总减少 12px）*/
#define S_PAGE_W        (S_SCREEN_W - 2 * S_PAGE_PAD_HOR)  /**< 文字换行宽 = 300px */
#define S_LINE_SPACE    4     /**< 行间距（须与 lv_label style 保持严格一致，否则测量结果偏差）*/
#define S_TEXT_H        (S_PAGE_H - 2 * S_PAGE_PAD_VER)    /**< 文字可用高度 ≈ 196px */
#define S_PATH_BUF_LEN  512
#define S_READ_BUF_LEN  (NOVEL_READ_BUF_BYTES + 8)  /**< 预读缓冲 +8 字节余量用于 '\0' 截断 */

/* 深色模式配色（"夜间"模式）*/
#define S_COLOR_DARK_BG     0x1A1A2E  /**< 深海蓝背景 */
#define S_COLOR_DARK_TEXT   0xE0E0E0  /**< 浅灰文字 */
/* 亮色模式配色（"米白纸"风格）*/
#define S_COLOR_LIGHT_BG    0xFFFFF0  /**< 米白背景（护眼）*/
#define S_COLOR_LIGHT_TEXT  0x1A1A2E  /**< 深海蓝文字 */
/* 顶底栏公共配色 */
#define S_COLOR_BAR_BG      0x000000  /**< 黑色栏背景 */
#define S_COLOR_NOVEL_THEME 0x7B68EE  /**< 中紫色主题色（标题栏、按钮）*/

/* ================================================================
 * 文件浏览器状态
 * ================================================================ */
#define S_BROWSER_PATH_BACK_DEPTH  16  /**< （预留，当前仅支持单步回退）*/

/**
 * @brief 文件浏览器目录导航状态
 * 与 view_sdcard.c 中的 s_path_info_t 类似，
 * 但小说浏览器只过滤 .txt 文件，目录结构相同。
 */
typedef struct {
    uint8_t depth;                    /**< 当前目录深度（0 = SD 根目录）*/
    char    path_now[S_PATH_BUF_LEN]; /**< 当前路径 */
    char    path_back[S_PATH_BUF_LEN];/**< 上级路径（单步回退）*/
} s_browser_nav_t;

static s_browser_nav_t s_nav;
static lv_obj_t       *s_browser_title_bar;    /**< 浏览器标题栏 */
static lv_obj_t       *s_browser_title_label;  /**< 标题文字 */
static lv_obj_t       *s_browser_list;         /**< 文件列表（lv_list）*/

/* ================================================================
 * 阅读器状态
 * ================================================================ */
static lv_obj_t    *s_reader_cont    = NULL;  /**< 阅读器全屏根容器（覆盖在 icon_in_obj 之上）*/
static lv_obj_t    *s_page_cont      = NULL;  /**< 文本阅读区（固定 320×208px，clip 截断溢出）*/
static lv_obj_t    *s_text_label     = NULL;  /**< lv_label，使用 lv_label_set_text_static 零拷贝展示 */
static lv_obj_t    *s_top_bar        = NULL;  /**< 顶栏（默认隐藏，叠加在文本区上方，不压缩文本区）*/
static lv_obj_t    *s_bot_nav        = NULL;  /**< 底部导航栏（始终可见，黑底，高 32px）*/
static lv_obj_t    *s_lbl_page       = NULL;  /**< 页码标签（"当前页/总页数"）*/
static lv_obj_t    *s_btn_dark       = NULL;  /**< 深色/亮色模式切换按钮 */
static lv_obj_t    *s_btn_prev       = NULL;  /**< 上一页按钮 */
static lv_obj_t    *s_btn_next       = NULL;  /**< 下一页按钮 */
static lv_timer_t  *s_bar_hide_timer = NULL;  /**< 顶栏 3 秒自动隐藏定时器（one-shot）*/

/**
 * s_read_buf：预读缓冲区（约 4KB，由 NOVEL_READ_BUF_BYTES 决定）。
 * 声明为 static 全局变量而非局部变量：
 *   1. 栈空间限制：ESP32 任务默认栈 ~8KB，4KB 静态缓冲占用太多栈空间
 *   2. lv_label_set_text_static：LVGL 不拷贝字符串，直接保存指针，
 *      指针必须在整个 label 生命周期内有效。局部变量离开函数后失效。
 *   3. 读写隔离：s_refresh_page 将内容写入此缓冲，截断后设置到 label；
 *      lv_label 持有指针，因此缓冲内容在翻页前不可被覆写。
 */
static char         s_read_buf[S_READ_BUF_LEN];

/**
 * s_cur_fit_bytes：上次 s_measure_fit_bytes 的测量结果（当前页实际消耗字节数）。
 * novel_ctrl_advance_page(n) 需要传入本页消耗字节数，以便文件指针推进正确偏移量。
 */
static int32_t      s_cur_fit_bytes  = 0;
static bool         s_dark_mode      = false; /**< 深色模式状态（false = 亮色）*/
static bool         s_bars_visible   = false; /**< 顶栏当前可见状态 */

/* 跳页弹窗 */
static lv_obj_t    *s_jump_mask      = NULL;  /**< 模态半透明蒙层（拦截背景操作）*/
static lv_obj_t    *s_jump_popup     = NULL;  /**< 跳页弹窗容器（flex column 布局）*/
static lv_obj_t    *s_jump_lbl_page  = NULL;  /**< 弹窗内当前目标页码显示标签 */
static int32_t      s_jump_target    = 0;     /**< 跳页目标页（0-indexed）*/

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

/**
 * @brief 浏览器返回按钮回调
 *
 * 双重逻辑：
 *   depth==0（根目录）：bsp_sdcard_unmount 卸载 FAT 文件系统 → 删除 icon_in_obj
 *   depth>0（子目录）：lv_obj_clean 清空列表 → s_list_files 重建父目录
 *       → 回退 path_now → 截断 path_back（单步历史，仅支持退一级）
 */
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
            /* 将 path_back 向上截断一级（找最后一个 '/' 并置 '\0'） */
            char *slash = strrchr(s_nav.path_back, '/');
            if (slash) {
                *slash = '\0';
            }
        }
    }
}

/**
 * @brief 文件/目录列表条目点击回调
 *
 * 流程：
 *  1. lv_list_get_btn_text 获取条目名称（lv_list 内部存于子 label）。
 *  2. 备份 path_now→path_back，拼接 /name，stat() 判断 S_ISDIR。
 *  3. 目录：清空列表 → s_list_files → depth++
 *  4. 文件：novel_ctrl_open → novel_ctrl_is_utf8 检测
 *     - 非 UTF-8：关闭文件，回退路径，弹出编码错误提示
 *     - UTF-8：隐藏浏览器（保留对象供退出还原），调用 s_open_reader
 */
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

/**
 * @brief 遍历目录，向 s_browser_list 填充子目录和 .txt 文件条目
 *
 * @param path  POSIX 绝对路径（如 "/sdcard" 或 "/sdcard/novels"）
 * @return ESP_OK 成功 / ESP_FAIL opendir 失败
 *
 * 实现要点：
 *  1. POSIX opendir/readdir/closedir：ESP-IDF FatFS 虚拟文件系统提供。
 *     d_type == DT_DIR 表示子目录，D_TYPE == DT_REG 表示普通文件。
 *  2. 跳过 '.' 开头的条目（隐藏文件/目录及 "."、".."）。
 *  3. 普通文件用 strrchr 取扩展名，strcasecmp 大小写不敏感比对 "txt"，
 *     其余类型全部跳过（不显示 .mp3/.jpg 等）。
 *  4. lv_list_add_btn：icon（子控件 0）设置 Montserrat 20 字体放大图标，
 *     文本标签（子控件 1）继承列表全局字体 font_alipuhui20。
 *  5. 每次 lv_list_add_btn 须持 lvgl_port_lock，因本函数在后台任务中调用。
 */
static esp_err_t s_list_files(const char *path)
{
    DIR *dir = opendir(path);
    if (!dir) {
        ESP_LOGE(TAG, "opendir failed: %s", path);
        return ESP_FAIL;
    }
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        /* 跳过隐藏条目（'.'、'..'、及以 '.' 开头的文件）*/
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
            /* 只显示 .txt 扩展名（大小写不敏感） */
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

/**
 * @brief 异步 SD 卡挂载任务（Core 1，栈 4KB）
 *
 * 为何设计为独立任务？
 *  - bsp_sdcard_mount 内含 SPI/SDIO 初始化 + FatFS 挂载，耗时 300~800 ms。
 *  - LVGL 主渲染周期 ~16 ms，在渲染任务中同步挂载会严重卡帧。
 *  - 独立任务完成后通过 lvgl_port_lock 安全更新 UI。
 *
 * 容量显示公式：
 *   cap (bytes) = csd.capacity × csd.sector_size
 *   GB          = cap >> 30  （即 ÷ 1 073 741 824）
 *
 * @note 此任务结束时必须调用 vTaskDelete(NULL) 释放自身 TCB 和栈内存。
 */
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

/**
 * @brief 编码错误弹窗关闭回调
 *
 * user_data 传入遮罩根对象（mask），删除 mask 即递归删除其上所有子对象
 *（popup、label、btn），无需分别释放。
 */
static void s_encoding_err_close_cb(lv_event_t *e)
{
    lv_obj_t *popup = (lv_obj_t *)lv_event_get_user_data(e);
    if (popup) {
        lv_obj_del(popup);
    }
}

/**
 * @brief 显示 GBK 编码不支持错误弹窗
 *
 * 弹窗层次（从下到上）：
 *  icon_in_obj（浏览器）
 *  └─ mask（60% 不透明黑色覆盖层，拦截后层触摸）
 *     └─ popup（深色圆角容器）
 *        ├─ lbl（提示文字，LV_LABEL_LONG_WRAP 自动换行）
 *        └─ btn（确定按钮，回调删除 mask 即关闭弹窗）
 *
 * 为何遮罩传入回调而非 popup？
 *  删除 mask 会同时删除 popup（父子关系），确保遮罩也被清除。
 */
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

/**
 * @brief 退出阅读器，恢复文件浏览器界面
 *
 * 清理顺序（不可颠倒）：
 *  1. lv_obj_del(s_reader_cont)：递归删除阅读器所有子控件。
 *  2. 9 个子指针全部置 NULL：防止后续偶发回调访问悬空指针。
 *  3. lv_timer_del(s_bar_hide_timer)：lv_timer 与 lv_obj 无父子关系，
 *     删除控件不会自动删除定时器，必须手动清理。
 *  4. novel_ctrl_close()：关闭文件句柄，释放 ctrl 层缓冲。
 *  5. lv_obj_clear_flag(icon_in_obj, LV_OBJ_FLAG_HIDDEN)：还原浏览器。
 */
static void s_show_browser(void)
{
    /* 删除阅读器及其全部子控件（如果存在）*/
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
        /* lv_timer 与控件无父子关系，须单独删除 */
        if (s_bar_hide_timer) {
            lv_timer_del(s_bar_hide_timer);
            s_bar_hide_timer = NULL;
        }
    }
    novel_ctrl_close();
    /* 恢复浏览器可见 */
    lv_obj_clear_flag(icon_in_obj, LV_OBJ_FLAG_HIDDEN);
}

/* ================================================================
 * 阅读器回调
 * ================================================================ */

/**
 * @brief 顶栏 3 秒自动隐藏定时器回调（one-shot）
 *
 * 为什么用 one-shot 而非循环定时器？
 *  顶栏仅在用户点击屏幕中部时弹出，随后 3 秒无操作自动消失。
 *  若使用循环定时器需在每次触发后手动检查是否应继续，逻辑复杂，
 *  用 lv_timer_set_repeat_count(s_bar_hide_timer, 1) 确保只触发一次，
 *  触发后手动 del 定时器以释放资源（lv_timer_del 才是真正的释放）。
 *
 * @note 此回调在 LVGL 渲染线程内调用，无需 lvgl_port_lock。
 */
static void s_bar_hide_timer_cb(lv_timer_t *t)
{
    (void)t;
    s_hide_bars();
    lv_timer_del(s_bar_hide_timer);
    s_bar_hide_timer = NULL;
}

/**
 * @brief 应用深色/亮色模式样式到阅读区控件
 *
 * 受影响的控件：
 *  - s_page_cont：背景色（深色 #1A1A2E / 亮色 #FDF6E3）
 *  - s_text_label：文字颜色（深色 #E8E8E8 / 亮色 #333333）
 *  - s_btn_dark（子 label 0）：图标切换（EYE_OPEN=关掉亮色 / EYE_CLOSE=打开亮色）
 *
 * @note 此函数在用户点击按钮（LVGL 渲染线程）中调用，无需额外加锁。
 *       若日后需要在任务中调用须加 lvgl_port_lock。
 */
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

/**
 * @brief 显示顶栏，并重置/创建 3 秒自动隐藏定时器
 *
 * 顶栏以叠加方式浮在文本区顶部（同为 s_reader_cont 的子对象，Z 序更高），
 * 不压缩 s_page_cont 的高度，因此显示/隐藏顶栏不会触发文本重排。
 *
 * 定时器策略：
 *  - 若定时器已存在（上次 show_bars 创建但未到期）→ lv_timer_reset 重新计时
 *  - 若不存在 → lv_timer_create + lv_timer_set_repeat_count(1) 创建 one-shot
 */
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

/**
 * @brief 隐藏顶栏
 *
 * 使用 LV_OBJ_FLAG_HIDDEN 而非 lv_obj_del：
 *  - 隐藏仅令控件不参与渲染，不释放内存，下次 s_show_bars 可直接 unhide，
 *    无需重新构建顶栏 UI（构建一次，复用多次）。
 */
static void s_hide_bars(void)
{
    if (!s_reader_cont) {
        return;
    }
    s_bars_visible = false;
    lv_obj_add_flag(s_top_bar, LV_OBJ_FLAG_HIDDEN);
}

/**
 * @brief 阅读区分区触控点击回调（翻页 / 切换顶栏）
 *
 * 屏幕宽度 320px，分三个区域：
 *  ┌──────────┬──────────────────────┬──────────┐
 *  │ x < 80   │   80 ≤ x ≤ 240       │ x > 240  │
 *  │ 上一页   │ 切换顶栏 show/hide    │ 下一页   │
 *  └──────────┴──────────────────────┴──────────┘
 *
 * 获取触摸坐标：
 *  lv_indev_get_act()     → 当前活跃输入设备（触摸屏）
 *  lv_indev_get_point()   → 填充 lv_point_t（屏幕绝对坐标）
 *
 * 中间区域逻辑：
 *  - 顶栏可见时：del 定时器 → 立即隐藏（取消自动倒计时）
 *  - 顶栏不可见时：调用 s_show_bars（创建定时器 + unhide）
 */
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

/**
 * @brief 退出阅读器按钮回调（顶栏左侧"«退出"按钮）
 */
static void s_exit_btn_cb(lv_event_t *e)
{
    (void)e;
    s_show_browser();
}

/**
 * @brief 深色/亮色模式切换按钮回调
 *
 * 翻转 s_dark_mode 布尔值，调用 s_apply_dark_mode 更新样式，
 * 并重置自动隐藏定时器（防止用户操作后顶栏立刻消失）。
 */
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

/**
 * @brief 下一页动作
 *
 * novel_ctrl_advance_page(n)：将文件指针向后推进 n 字节，
 * n 即本页实际消耗字节数（s_cur_fit_bytes）。
 * 随后 s_refresh_page 读取新内容并测量，s_update_page_label 更新页码。
 */
static void s_next_page_action(void)
{
    if (!s_text_label) { return; }
    novel_ctrl_advance_page(s_cur_fit_bytes > 0 ? s_cur_fit_bytes : 1);
    s_refresh_page();
    s_update_page_label();
}

/**
 * @brief 上一页动作
 *
 * novel_ctrl_is_first_page()：已在首页时不做回退（避免文件指针下溢）。
 * novel_ctrl_back_page()：将文件指针回退到上一页起始偏移量（由 ctrl 层记录）。
 */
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

/**
 * @brief 更新底部导航条页码标签
 *
 * novel_ctrl_get_cur_page() 返回 0-indexed 当前页，+1 后显示。
 * novel_ctrl_get_total_pages() 返回按当前字体/行距算出的总页数估计值
 *（非精确值，随文件滚动动态更新）。
 */
static void s_update_page_label(void)
{
    if (!s_lbl_page) { return; }
    int32_t cur   = novel_ctrl_get_cur_page() + 1;
    int32_t total = novel_ctrl_get_total_pages();
    lv_label_set_text_fmt(s_lbl_page, "%ld/%ld", (long)cur, (long)total);
}

/**
 * @brief 二分查找当前缓冲中能在阅读区（高度 S_TEXT_H）内完整显示的最大字节数
 *
 * @param buf      待测量字符串缓冲（可被临时修改再还原）
 * @param buf_len  缓冲有效字节数
 * @return 能放入 S_TEXT_H 像素高度的最大字节数
 *
 * 算法详解：
 *  ┌─────────────────────────────────────────┐
 *  │ lv_txt_get_size(buf, font, 0, S_LINE_SPACE, S_PAGE_W, flags) │
 *  │  → 返回 lv_point_t：x=最大行宽, y=总高度（含最后行间距）    │
 *  └─────────────────────────────────────────┘
 *
 *  步骤：
 *  1. 先测量全部内容：若 sz.y ≤ S_TEXT_H，全部能放入，直接返回 buf_len。
 *  2. 否则进行二分查找 [lo=0, hi=buf_len]：
 *     a. mid = (lo+hi)/2，从 mid 向前找 UTF-8 首字节（跳过 10xxxxxx 续字节），
 *        得到对齐截断点 split。
 *     b. 临时 buf[split]='\0' → lv_txt_get_size → 还原 buf[split]。
 *     c. sz.y ≤ S_TEXT_H → best=split, lo=mid+1（尝试放更多）
 *        sz.y > S_TEXT_H → hi=mid-1（内容太多，减少）
 *  3. 返回 best（保证是有效 UTF-8 截断点）。
 *
 * UTF-8 对齐关键：
 *  中文字符占 3 字节（0xE0 xx xx），在字节边界切断会产生乱码。
 *  检测 (buf[split] & 0xC0) == 0x80 可识别 UTF-8 续字节，向前退直到首字节。
 *
 * ⚠️ 重要约束：
 *  S_LINE_SPACE 此处传入值必须与 lv_label 的 text_line_space 样式完全一致，
 *  否则测量高度与实际渲染高度不符，导致部分内容被 clip 截断而不显示。
 */
static int32_t s_measure_fit_bytes(char *buf, int32_t buf_len)
{
    if (buf_len <= 0) { return 0; }
    lv_point_t sz;
    /* 先尝试全部内容 */
    lv_txt_get_size(&sz, buf, &font_alipuhui20, 0, S_LINE_SPACE,
                    S_PAGE_W, LV_TEXT_FLAG_NONE);
    if (sz.y <= S_TEXT_H) { return buf_len; }
    /* 二分查找最大可容纳字节数 */
    int32_t lo = 0, hi = buf_len, best = 0;
    while (lo <= hi) {
        int32_t mid   = (lo + hi) / 2;
        int32_t split = mid;
        /* UTF-8 对齐：向前回退到首字节（跳过 10xxxxxx 续字节）*/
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

/**
 * @brief 读取当前页内容，测量可显示字节数，将文本零拷贝展示到 s_text_label
 *
 * 流程：
 *  1. novel_ctrl_fill_buf：从文件当前偏移读取最多 S_READ_BUF_LEN 字节到 s_read_buf。
 *     返回实际读取字节数 n；n≤0 表示文件已读完。
 *  2. s_measure_fit_bytes：二分查找 + UTF-8 对齐，得到本页最大可放字节数。
 *     安全兜底：若返回 0（极罕见，字体极大或单字超过一页），强制使用全部 n 字节。
 *  3. s_read_buf[s_cur_fit_bytes] = '\0'：原地截断字符串，不需要额外缓冲。
 *  4. lv_label_set_text_static(s_text_label, s_read_buf)：
 *     ⚠️ "static" 变体：LVGL 直接保存指针而非拷贝字符串，
 *        因此 s_read_buf 必须是 static 全局变量，在 label 整个生命周期内有效。
 *        若用 lv_label_set_text（非 static），LVGL 会在内部 heap_malloc 并拷贝内容，
 *        但对于频繁翻页操作会造成大量碎片申请/释放，使用 static 版本避免此问题。
 *
 * "全书完"分支：文件已读完时显示结尾标记，s_cur_fit_bytes 置 0 防止 advance。
 */
static void s_refresh_page(void)
{
    if (!s_text_label) { return; }
    int32_t n = novel_ctrl_fill_buf(s_read_buf, S_READ_BUF_LEN);
    if (n <= 0) {
        lv_label_set_text(s_text_label, "—全书完—");
        s_cur_fit_bytes = 0;
        return;
    }
    /* 动态测量本页实际能容纳的字节数（二分 + UTF-8 对齐）*/
    s_cur_fit_bytes = s_measure_fit_bytes(s_read_buf, n);
    if (s_cur_fit_bytes <= 0) { s_cur_fit_bytes = n; }  /* 安全兜底 */
    s_read_buf[s_cur_fit_bytes] = '\0';
    /* s_read_buf 为 static 全局变量，生命周期覆盖整个阅读器，可安全零拷贝 */
    lv_label_set_text_static(s_text_label, s_read_buf);
}

/* ================================================================
 * 跳页弹窗
 * ================================================================ */

/**
 * @brief 关闭跳页弹窗：删除模态覆盖层（递归清除所有子控件），归零指针。
 */
static void s_jump_mask_close(void)
{
    if (s_jump_mask) {
        lv_obj_del(s_jump_mask);
        s_jump_mask  = NULL;
        s_jump_popup = NULL;
        s_jump_lbl_page = NULL;
    }
}

/**
 * @brief 跳页确认回调：跳转到 s_jump_target 页并刷新显示
 *
 * novel_ctrl_jump_to_page(page)：将文件指针移到指定页的字节偏移
 *（ctrl 层通过历史记录或线性扫描实现，首次跳远页可能稍慢）。
 * 跳转后调用 s_refresh_page + s_update_page_label 刷新 UI。
 * 关闭弹窗后重置自动隐藏定时器，防止顶栏立刻消失影响操作体验。
 */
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

/**
 * @brief 取消跳页回调（点击蒙层空白或"取消"按钮触发）
 */
static void s_jump_cancel_cb(lv_event_t *e)
{
    (void)e;
    s_jump_mask_close();
    if (s_bar_hide_timer) {
        lv_timer_reset(s_bar_hide_timer);
    }
}

/**
 * @brief 跳页步长按钮回调（±1/±10/±100 页）
 *
 * 关键技巧：(void*)(intptr_t)delta 传递整数值为指针
 *  - lv_obj_add_event_cb 最后一个参数 user_data 是 void*（指针）。
 *  - 这里并不是传入真正的地址，而是把整数 delta 强制转换为指针宽度整数再转为指针。
 *  - 回调中 delta = (int32_t)(intptr_t)lv_event_get_user_data(e) 还原整数。
 *  - 这是 C 语言中在不增加额外内存分配的情况下传递小整数的惯用模式。
 *  - intptr_t：确保整数和指针宽度相同（64 位平台 8 字节，32 位平台 4 字节）。
 *  - 为每个按钮共用同一个回调函数，通过 user_data 区分步长，
 *    避免为 6 个按钮分别写 6 个回调函数的冗余。
 *
 * 边界钳制：s_jump_target 被限制在 [0, total_pages-1]，防止越界。
 */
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

/**
 * @brief 创建跳页弹窗（模态覆盖层 + flex 布局弹窗）
 *
 * 弹窗层次结构：
 *  s_reader_cont（阅读器全屏根）
 *  └─ s_jump_mask（模态蒙层 320×240，LV_OBJ_FLAG_CLICKABLE + s_jump_cancel_cb）
 *     └─ s_jump_popup（居中弹窗，LV_FLEX_FLOW_COLUMN）
 *        ├─ lbl_title（"跳转到页："）
 *        ├─ s_jump_lbl_page（当前目标页显示）
 *        ├─ btn_row（水平 flex，6 个步长按钮 ±1/±10/±100）
 *        └─ act_row（水平 flex，确认 + 取消按钮）
 *
 * 防穿透设计：
 *  - s_jump_mask 设 LV_OBJ_FLAG_CLICKABLE 并注册 s_jump_cancel_cb：
 *    点击蒙层空白→取消跳页。
 *  - s_jump_popup 清除 LV_OBJ_FLAG_EVENT_BUBBLE：
 *    点击弹窗内部不向上冒泡到蒙层，防止弹窗内点击意外触发取消。
 *
 * static lv_style_t s_dbtn_style：
 *  使用 static + bool 防重复初始化标记，避免每次打开弹窗重复调用 lv_style_init
 *（lv_style_init 会分配内存，重复调用导致内存泄漏）。
 */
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

/**
 * @brief 底部导航"跳页"按钮回调
 *
 * 打开跳页弹窗前先删除自动隐藏定时器：
 * 防止用户操作弹窗期间顶栏被自动隐藏（弹窗本身覆盖顶栏，但行为一致性更好）。
 */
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

/**
 * @brief 构建阅读器界面并加载首页
 *
 * 控件层级（从下到上）：
 *  lv_scr_act()（屏幕）
 *  └─ s_reader_cont（全屏 320×240，clip_corner=true）
 *     ├─ s_page_cont（文本区 320×208，y=0，不可滚动）
 *     │   └─ s_text_label（lv_label，LONG_WRAP，宽 S_PAGE_W=300px）
 *     ├─ s_bot_nav（底部导航栏 320×32，y=208，始终可见）
 *     │   ├─ s_btn_prev（上一页）
 *     │   ├─ s_lbl_page（页码，居中）
 *     │   ├─ s_btn_next（下一页）
 *     │   └─ btn_jump（跳页）
 *     └─ s_top_bar（顶栏 320×40，y=0，LV_OBJ_FLAG_HIDDEN，Z序最高）
 *         ├─ btn_exit（«退出）
 *         ├─ lbl_fname（文件名，长省略）
 *         └─ s_btn_dark（深色模式）
 *
 * 关键设计点：
 *  1. s_page_cont 设 LV_OBJ_FLAG_SCROLLABLE 清除（lv_obj_clear_flag）：
 *     LVGL lv_obj 默认可滚动，清除后内容超出边界时被 clip 截断而非滚动，
 *     这正是分页阅读器所需的行为（溢出部分由 s_measure_fit_bytes 提前截断）。
 *  2. s_text_label 使用 LV_LABEL_LONG_WRAP + 固定宽度 S_PAGE_W：
 *     label 高度由内容撑开，被 s_page_cont 的 clip 截断，无需手动控制高度。
 *  3. s_top_bar 与 s_page_cont 在同一父容器中，s_top_bar Z 序更高（后创建），
 *     以叠加方式覆盖文本区顶部，不影响 s_page_cont 的布局尺寸。
 *  4. 首次进入：调用 s_refresh_page 加载第 1 页，s_update_page_label 更新页码。
 */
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

/**
 * @brief 小说模块入口（从主菜单图标点击触发）
 *
 * 职责：
 *  1. 设置 icon_flag=7（全局模块标识，用于 app_ui.c 多态路由）。
 *  2. 重置 s_dark_mode=false（每次进入模块从亮色模式开始）。
 *  3. 创建白色全屏背景 icon_in_obj（static s_bg_style，避免每次重复 init）。
 *  4. 构建浏览器标题栏（s_browser_title_bar / s_browser_title_label）。
 *  5. 启动 s_mount_task（Core 1，优先级 5）异步挂载 SD 卡并填充文件列表。
 *
 * 路径状态初始化：
 *  s_nav.depth=0, path_now="" → 挂载任务完成后由 s_mount_task 设置
 *  s_browser_list=NULL → 挂载完成后由 s_mount_task 创建并填充
 *
 * icon_in_obj 生命周期：
 *  view_novel_show 创建 → s_file_btn_cb 隐藏 → s_show_browser 还原
 *  → s_browser_back_cb(depth==0) 删除
 */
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