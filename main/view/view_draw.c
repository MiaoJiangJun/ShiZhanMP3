/**
 * @file view_draw.c
 * @brief 画图应用 View 层实现。
 *
 * 应用内使用水平 TileView（2 个 Tile）分担 UI 密度：
 *   Tile 0（画布页）：白色 lv_canvas + 底部绘制模式工具栏（笔/橡皮/矩形/圆/清空/保存）
 *   Tile 1（工具设置页）：lv_colorwheel HSV 取色器 + 粗细选择 + 快捷颜色
 *
 * 画布缓冲在 PSRAM 中分配（RGB565，320×170 px ≈ 106 KB）。
 * 保存格式为标准 24 位 BMP（BGR24），写入 /sdcard/picture/drawing_NNN.bmp。
 *
 * 该文件不依赖任何 ctrl 层，所有逻辑均在 LVGL 任务上下文中完成。
 */

#include "view_draw.h"
#include "view_common.h"
#include "app_ui_common.h"
#include "service/sdcard_service.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdbool.h>
#include <dirent.h>
#include <sys/stat.h>

static const char *TAG = "view_draw";

/* ================================================================
 *  UI 尺寸常量
 * ================================================================ */
static const int32_t CANVAS_W        = 320;  /**< 画布宽度（像素）*/
static const int32_t CANVAS_H        = 170;  /**< 画布高度（像素）*/
static const int32_t TOP_BAR_H       = 30;   /**< 顶栏高度（像素）*/
static const int32_t TOOLBAR_H       = 40;   /**< 底部工具栏高度（像素）*/
static const int32_t TOOL_BTN_W      = 53;   /**< 工具按钮宽度（6 个均分 320 px）*/
static const int32_t SIZE_BTN_W      = 48;   /**< 粗细按钮宽度（Tile1）*/
static const int32_t SIZE_BTN_H      = 26;   /**< 粗细按钮高度（Tile1）*/
static const int32_t QUICK_CLR_W     = 28;   /**< 快捷色圆点宽高（Tile1）*/
static const int32_t COLORWHEEL_SZ   = 150;  /**< 色环尺寸（正方形 px）*/
static const int32_t COLOR_PREVIEW_W = 50;   /**< 当前色预览块尺寸 */

/* 画册文件列表容量限制 */
#define GALLERY_MAX_FILES 30
#define GALLERY_FNAME_LEN 32

/* ================================================================
 *  颜色常量
 * ================================================================ */
static const uint32_t CLR_TOOLBAR_BG   = 0x222222u;
static const uint32_t CLR_BTN_INACTIVE = 0x555555u;
static const uint32_t CLR_BTN_PEN      = 0x4CAF50u;
static const uint32_t CLR_BTN_ERASER   = 0xFF5722u;
static const uint32_t CLR_BTN_RECT     = 0x2196F3u;
static const uint32_t CLR_BTN_CIRCLE   = 0x9C27B0u;
static const uint32_t CLR_BTN_CLEAR    = 0xFF9800u;
static const uint32_t CLR_BTN_SAVE     = 0x607D8Bu;
static const uint32_t CLR_SIZE_ACTIVE  = 0x0078D7u;
static const uint32_t CLR_SIZE_INACTIVE = 0x444444u;

/* 10 个快捷颜色（RGB888） */
static const uint32_t s_quick_colors[10] = {
    0x000000u, 0xFFFFFFu, 0xF44336u, 0xFF9800u, 0xFFEB3Bu,
    0x4CAF50u, 0x00BCD4u, 0x2196F3u, 0x9C27B0u, 0x795548u,
};

/* 5 档粗细（线条像素宽度） */
static const int32_t s_pen_sizes[5] = {1, 4, 8, 13, 20};

/* ================================================================
 *  绘制模式枚举
 * ================================================================ */

/**
 * @brief 画布绘制模式枚举
 *
 * - PEN：自由绘笔（lv_canvas_draw_line 连接前后两点）
 * - ERASER：橡皮（等同 PEN 但颜色强制为白色）
 * - RECT：矩形（PRESSED 时快照缓冲，PRESSING 时预览，RELEASED 时提交）
 * - CIRCLE：圆形（同 RECT 策略，利用 lv_canvas_draw_arc 360°绘圆）
 */
typedef enum {
    DRAW_MODE_PEN    = 0,
    DRAW_MODE_ERASER = 1,
    DRAW_MODE_RECT   = 2,
    DRAW_MODE_CIRCLE = 3,
} draw_mode_t;

/* ================================================================
 *  静态控件 & 状态变量（s_ 前缀）
 *
 *  命名规则：s_ 前缀表示 static 文件级变量，_ 前缀内部函数。
 *
 *  页面（Page）管理策略：
 *   本应用使用"手动页面切换"而非 lv_tabview/lv_tileview：
 *   同一时刻只有一个页面可见（通过 LV_OBJ_FLAG_HIDDEN 控制），
 *   优点是不受 tileview 在低内存设备上的滚动限制，控制更精确。
 *
 *  s_snapshot_buf（查看器/形状预览双用途）：
 *   1. 矩形/圆形拖拽预览：PRESSED 时快照画布 → PRESSING 时恢复快照+绘预览
 *   2. 图像查看器：解码 BMP 文件到此缓冲 → lv_canvas_set_buffer 展示
 *   两种用途不同时发生（互斥），因此可以复用同一块 PSRAM。
 * ================================================================ */

/* 根容器 & 页面 */
static lv_obj_t     *s_root_obj      = NULL;
static lv_obj_t     *s_page_canvas   = NULL;  /**< 画布页容器 */
static lv_obj_t     *s_page_tools    = NULL;  /**< 工具设置页容器（默认隐藏）*/
static lv_obj_t     *s_page_gallery  = NULL;  /**< 画册页容器（默认隐藏）*/
static lv_obj_t     *s_page_viewer   = NULL;  /**< 图像查看器容器（默认隐藏）*/
static lv_obj_t     *s_lbl_title     = NULL;  /**< 顶栏标题（切页时更新文字）*/
static bool          s_tools_visible  = false; /**< 当前是否显示工具页 */
static bool          s_gallery_visible= false; /**< 当前是否显示画册页 */
static bool          s_viewer_visible = false; /**< 当前是否显示查看器页 */

/* 顶栏功能按钮（非画布页时隐藏）*/
static lv_obj_t     *s_btn_tool_bar    = NULL;  /**< 顶栏"工具"按钮 */
static lv_obj_t     *s_btn_gallery_bar = NULL;  /**< 顶栏"画册"按钮 */

/* 启动选择页 */
static lv_obj_t     *s_page_launch      = NULL;  /**< 启动选择页容器 */
static bool          s_launch_visible    = false; /**< 当前是否在启动选择页 */
static bool          s_gallery_open_mode = false; /**< 画册是否处于"打开编辑"模式 */

/* 画布 */
static lv_obj_t     *s_canvas         = NULL;
static uint16_t     *s_canvas_buf     = NULL;  /**< RGB565 画布缓冲（PSRAM）*/

/* 工具状态 */
static lv_color_t    s_pen_color;
static int32_t       s_pen_size       = 4;    /**< 线条宽度（px），默认 4px */
static draw_mode_t   s_draw_mode      = DRAW_MODE_PEN;

/* 触摸辅助 */
static lv_point_t    s_prev_point;             /**< 笔/橡皮模式前一点（-1,-1=无效）*/
static lv_point_t    s_shape_start;            /**< 矩形/圆形起点 */
static uint16_t     *s_snapshot_buf  = NULL;   /**< 矩形/圆形预览快照缓冲（PSRAM），查看器模式下复用为图像缓冲 */

/* 画册文件列表（静态，避免堆婆分配）*/
static char          s_gallery_names[GALLERY_MAX_FILES][GALLERY_FNAME_LEN];
static int           s_gallery_count  = 0;

/* 查看器控件 */
static lv_obj_t     *s_viewer_canvas  = NULL;  /**< 查看器 lv_canvas */
static lv_obj_t     *s_gallery_cont   = NULL;  /**< 画册列表滚动容器 */

/* Tile 0 按钮（用于激活态高亮） */
static lv_obj_t     *s_mode_btns[4]   = {NULL, NULL, NULL, NULL};

/* Tile 1 控件 */
static lv_obj_t     *s_colorwheel     = NULL;
static lv_obj_t     *s_color_preview  = NULL;
static lv_obj_t     *s_size_btns[5]   = {NULL, NULL, NULL, NULL, NULL};
static int32_t       s_active_size_idx = 1;   /**< 默认 4 px（索引 1）*/

/* ================================================================
 *  前向声明（内部函数）
 * ================================================================ */
static void _destroy_app(void);
static void _fill_canvas_white(void);
static void _update_mode_btn_colors(void);
static void _update_size_btn_colors(void);
static void _draw_stroke(lv_point_t from, lv_point_t to);
static void _draw_rect(lv_point_t a, lv_point_t b);
static void _draw_circle(lv_point_t a, lv_point_t b);
static void _save_bmp(void);
static void _show_popup(const char *msg);
static void _switch_to_canvas(void);
static void _switch_to_tools(void);
static void _btn_tool_cb(lv_event_t *e);
static void _btn_confirm_cb(lv_event_t *e);
static void _switch_to_gallery(void);
static void _switch_to_launch(void);
static void _switch_from_viewer(void);
static void _load_and_show_bmp(int idx);
static void _load_bmp_to_canvas(int idx);
static void _build_page_gallery(lv_obj_t *page);
static void _build_page_viewer(lv_obj_t *page);
static void _build_page_launch(lv_obj_t *page);
static void _refresh_gallery(void);
static void _gallery_item_cb(lv_event_t *e);

/* ================================================================
 *  内部工具函数
 * ================================================================ */

/**
 * @brief 销毁整个画图应用（释放 PSRAM + 删除 LVGL 树）。
 */
static void _destroy_app(void)
{
    /* 先清零所有指向 LVGL 对象的指针，防止悬空访问 */
    s_canvas        = NULL;
    s_page_canvas   = NULL;
    s_page_tools    = NULL;
    s_page_gallery  = NULL;
    s_page_viewer   = NULL;
    s_lbl_title     = NULL;
    s_tools_visible  = false;
    s_gallery_visible= false;
    s_viewer_visible = false;
    s_viewer_canvas  = NULL;
    s_gallery_cont   = NULL;
    s_gallery_count  = 0;
    s_btn_tool_bar    = NULL;
    s_btn_gallery_bar = NULL;
    s_page_launch      = NULL;
    s_launch_visible    = false;
    s_gallery_open_mode = false;
    s_colorwheel    = NULL;
    s_color_preview = NULL;
    for (int i = 0; i < 4; i++) {
        s_mode_btns[i] = NULL;
    }
    for (int i = 0; i < 5; i++) {
        s_size_btns[i] = NULL;
    }

    if (s_root_obj != NULL) {
        lv_obj_del(s_root_obj);
        s_root_obj = NULL;
    }

    if (s_canvas_buf != NULL) {
        heap_caps_free(s_canvas_buf);
        s_canvas_buf = NULL;
    }

    if (s_snapshot_buf != NULL) {
        heap_caps_free(s_snapshot_buf);
        s_snapshot_buf = NULL;
    }

    icon_in_obj = NULL;
    icon_flag   = 0;
}

/**
 * @brief 将画布填充为纯白色（初始化 / 清空时使用）。
 */
static void _fill_canvas_white(void)
{
    if (s_canvas == NULL || s_canvas_buf == NULL) {
        return;
    }
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color      = lv_color_white();
    dsc.bg_opa        = LV_OPA_COVER;
    dsc.border_width  = 0;
    dsc.radius        = 0;
    lv_canvas_draw_rect(s_canvas, 0, 0, CANVAS_W, CANVAS_H, &dsc);
}

/**
 * @brief 更新 4 个绘制模式按钮的背景色，高亮当前模式。
 */
static void _update_mode_btn_colors(void)
{
    static const uint32_t active_colors[4] = {
        CLR_BTN_PEN, CLR_BTN_ERASER, CLR_BTN_RECT, CLR_BTN_CIRCLE,
    };
    for (int i = 0; i < 4; i++) {
        if (s_mode_btns[i] == NULL) {
            continue;
        }
        uint32_t clr = ((int32_t)s_draw_mode == i) ?
                       active_colors[i] : CLR_BTN_INACTIVE;
        lv_obj_set_style_bg_color(s_mode_btns[i], lv_color_hex(clr), 0);
    }
}

/**
 * @brief 更新粗细按钮的背景色，高亮当前选中档。
 */
static void _update_size_btn_colors(void)
{
    for (int i = 0; i < 5; i++) {
        if (s_size_btns[i] == NULL) {
            continue;
        }
        uint32_t clr = (i == s_active_size_idx) ?
                       CLR_SIZE_ACTIVE : CLR_SIZE_INACTIVE;
        lv_obj_set_style_bg_color(s_size_btns[i], lv_color_hex(clr), 0);
    }
}

/* ================================================================
 *  绘制操作函数
 * ================================================================ */

/**
 * @brief 在画布上绘制一段线条（连接 from → to），笔/橡皮共用。
 *        橡皮模式下颜色强制为白色，宽度同 s_pen_size。
 */
static void _draw_stroke(lv_point_t from, lv_point_t to)
{
    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.color       = (s_draw_mode == DRAW_MODE_ERASER) ?
                      lv_color_white() : s_pen_color;
    dsc.width       = (lv_coord_t)s_pen_size;
    dsc.round_start = 1;
    dsc.round_end   = 1;
    lv_point_t pts[2] = {from, to};
    lv_canvas_draw_line(s_canvas, pts, 2, &dsc);
}

/**
 * @brief 在画布上绘制空心矩形。
 *        a、b 为对角点（任意顺序），自动计算左上角与宽高。
 */
static void _draw_rect(lv_point_t a, lv_point_t b)
{
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_opa       = LV_OPA_TRANSP;
    dsc.border_color = s_pen_color;
    dsc.border_width = (lv_coord_t)s_pen_size;
    dsc.radius       = 0;

    lv_coord_t x = (lv_coord_t)LV_MIN(a.x, b.x);
    lv_coord_t y = (lv_coord_t)LV_MIN(a.y, b.y);
    lv_coord_t w = (lv_coord_t)LV_MAX(1, LV_ABS(b.x - a.x));
    lv_coord_t h = (lv_coord_t)LV_MAX(1, LV_ABS(b.y - a.y));
    lv_canvas_draw_rect(s_canvas, x, y, w, h, &dsc);
}

/**
 * @brief 在画布上绘制空心圆（以两点矩形的外切圆为参数，取长边为直径）。
 */
static void _draw_circle(lv_point_t a, lv_point_t b)
{
    lv_draw_arc_dsc_t dsc;
    lv_draw_arc_dsc_init(&dsc);
    dsc.color = s_pen_color;
    dsc.width = (lv_coord_t)s_pen_size;

    lv_coord_t cx = (lv_coord_t)((a.x + b.x) / 2);
    lv_coord_t cy = (lv_coord_t)((a.y + b.y) / 2);
    lv_coord_t r  = (lv_coord_t)LV_MAX(1,
        LV_MAX(LV_ABS(b.x - a.x), LV_ABS(b.y - a.y)) / 2);
    lv_canvas_draw_arc(s_canvas, cx, cy, (uint16_t)r, 0, 360, &dsc);
}

/* ================================================================
 *  BMP 保存
 * ================================================================ */

/**
 * @brief 扫描 /sdcard/picture 目录，返回 drawing_NNN.bmp 中最大的 NNN（无文件返回 0）。
 */
static int32_t _scan_drawing_counter(void)
{
    DIR *dir = opendir(SDCARD_PICTURE_DIR);
    if (!dir) {
        return 0;
    }
    int32_t max_num = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_type != DT_REG) {
            continue;
        }
        int n = 0;
        /* 文件名格式：drawing_NNN.bmp */
        if (sscanf(ent->d_name, "drawing_%d.bmp", &n) == 1) {
            if (n > max_num) {
                max_num = (int32_t)n;
            }
        }
    }
    closedir(dir);
    return max_num;
}

/**
 * @brief 将画布内容保存为标准 24 位 BMP 文件（保存到 SD 卡）
 *
 * BMP 文件格式简介（共 54 字节头部）：
 *  ┌─── 14 字节 BMP FileHeader ───┐
 *  │ "BM"（2B）│ 文件大小（4B LE）│ 保留（4B）│ 像素偏移=54（4B LE）│
 *  └──────────────────────────────┘
 *  ┌─── 40 字节 BITMAPINFOHEADER ─┐
 *  │ 头大小=40 │ 宽 │ 高（正值=行由下到上）│ planes=1 │ bpp=24 │ 压缩=0 │ ... │
 *  └──────────────────────────────┘
 *  ┌─── 像素数据（BGR24，行从下到上）─┐
 *  │ Y=H-1 到 Y=0 逐行，每行 Row_Stride=W×3 字节                        │
 *  └──────────────────────────────────┘
 *
 * RGB565 → BGR24 转换：
 *  r = (px >> 11 & 0x1F) << 3   （5bit → 8bit，低 3 位补 0）
 *  g = (px >>  5 & 0x3F) << 2   （6bit → 8bit，低 2 位补 0）
 *  b = (px       & 0x1F) << 3   （5bit → 8bit，低 3 位补 0）
 *  写入顺序：B, G, R（BMP 规范是 BGR 而非 RGB）
 *
 * row_buf[320×3] 用 static 而非局部，避免栈溢出（960 字节）。
 * LVGL 单线程保证此 static 不会发生竞争。
 */
static void _save_bmp(void)
{
    /* ① 检查 SD 卡 */
    if (sdcard_service_ensure_mounted() != ESP_OK) {
        ESP_LOGW(TAG, "SD card not mounted");
        _show_popup("保存失败：未检测到内存卡");
        return;
    }

    /* ② 确保目录存在 */
    if (sdcard_service_ensure_picture_dir() != ESP_OK) {
        _show_popup("保存失败：无法创建目录");
        return;
    }

    /* ③ 生成唯一文件名 */
    int32_t num = _scan_drawing_counter() + 1;
    char path[64];
    snprintf(path, sizeof(path), "%s/drawing_%03d.bmp", SDCARD_PICTURE_DIR, (int)num);

    /* ④ 写入 BMP 文件头（54 字节：14 字节文件头 + 40 字节 DIB 头） */
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        ESP_LOGE(TAG, "fopen failed: %s", path);
        _show_popup("保存失败：无法创建文件");
        return;
    }

    const int32_t bmp_w       = CANVAS_W;
    const int32_t bmp_h       = CANVAS_H;
    const int32_t row_stride  = bmp_w * 3;          /* 每行字节数（3 = BGR24，320×3=960，已4字节对齐）*/
    const int32_t pixel_bytes = row_stride * bmp_h; /* 像素数据总长度 */
    const int32_t file_size   = 54 + pixel_bytes;   /* 文件总大小 */

    /* BMP FileHeader（14 字节，小端序手写） */
    uint8_t file_header[14];
    file_header[0]  = 'B';
    file_header[1]  = 'M';
    file_header[2]  = (uint8_t)(file_size & 0xFF);
    file_header[3]  = (uint8_t)((file_size >> 8) & 0xFF);
    file_header[4]  = (uint8_t)((file_size >> 16) & 0xFF);
    file_header[5]  = (uint8_t)((file_size >> 24) & 0xFF);
    file_header[6]  = 0; /* reserved */
    file_header[7]  = 0;
    file_header[8]  = 0;
    file_header[9]  = 0;
    file_header[10] = 54; /* 像素数据偏移 */
    file_header[11] = 0;
    file_header[12] = 0;
    file_header[13] = 0;
    fwrite(file_header, 1, sizeof(file_header), fp);

    /* BITMAPINFOHEADER（40 字节，小端序手写） */
    uint8_t dib_header[40];
    memset(dib_header, 0, sizeof(dib_header));
    dib_header[0]  = 40; /* header size */
    dib_header[4]  = (uint8_t)(bmp_w & 0xFF);
    dib_header[5]  = (uint8_t)((bmp_w >> 8) & 0xFF);
    dib_header[6]  = (uint8_t)((bmp_w >> 16) & 0xFF);
    dib_header[7]  = (uint8_t)((bmp_w >> 24) & 0xFF);
    dib_header[8]  = (uint8_t)(bmp_h & 0xFF);   /* 正值 = 行从下到上 */
    dib_header[9]  = (uint8_t)((bmp_h >> 8) & 0xFF);
    dib_header[10] = (uint8_t)((bmp_h >> 16) & 0xFF);
    dib_header[11] = (uint8_t)((bmp_h >> 24) & 0xFF);
    dib_header[12] = 1;  /* planes */
    dib_header[14] = 24; /* bits per pixel */
    /* 其余字段为 0（BI_RGB，无压缩，像素尺寸等由 0 表示未设置） */
    fwrite(dib_header, 1, sizeof(dib_header), fp);

    /* ⑤ 逐行写入像素（BMP 行从下到上） */
    static uint8_t row_buf[320 * 3]; /* 960 字节，static 避免栈溢出（LVGL 单线程安全）*/
    for (int y = CANVAS_H - 1; y >= 0; y--) {
        const uint16_t *src = s_canvas_buf + (y * CANVAS_W);
        for (int x = 0; x < CANVAS_W; x++) {
            uint16_t px = src[x];
            uint8_t  r  = (uint8_t)(((px >> 11) & 0x1Fu) << 3u);
            uint8_t  g  = (uint8_t)(((px >>  5) & 0x3Fu) << 2u);
            uint8_t  b  = (uint8_t)(( px        & 0x1Fu) << 3u);
            row_buf[x * 3 + 0] = b;
            row_buf[x * 3 + 1] = g;
            row_buf[x * 3 + 2] = r;
        }
        fwrite(row_buf, 1, (size_t)row_stride, fp);
    }

    /* ⑥ 关闭文件 */
    fclose(fp);

    ESP_LOGI(TAG, "BMP saved: %s", path);

    /* ⑦ 提取文件名（去掉路径前缀）给用户看 */
    const char *fname = strrchr(path, '/');
    fname = fname ? (fname + 1) : path;
    char msg[96];
    snprintf(msg, sizeof(msg), "已保存为\n%s", fname);
    _show_popup(msg);
}

/* ================================================================
 *  弹窗
 * ================================================================ */

static void _popup_ok_cb(lv_event_t *e)
{
    lv_obj_t *popup = (lv_obj_t *)lv_event_get_user_data(e);
    if (popup != NULL) {
        lv_obj_del(popup);
    }
}

/**
 * @brief 显示居中弹窗，包含文本提示和"确定"按钮。
 * @param[in] msg 要显示的文本（支持 '\\n' 换行）
 */
static void _show_popup(const char *msg)
{
    if (s_root_obj == NULL) {
        return;
    }
    lv_obj_t *popup = lv_obj_create(s_root_obj);
    lv_obj_set_size(popup, 220, 110);
    lv_obj_align(popup, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(popup, 10, 0);
    lv_obj_set_style_bg_color(popup, lv_color_hex(0x333333), 0);
    lv_obj_set_style_border_width(popup, 0, 0);
    lv_obj_set_style_pad_all(popup, 8, 0);
    lv_obj_clear_flag(popup, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lbl = lv_label_create(popup);
    lv_label_set_text(lbl, msg);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl, 204);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(lbl, &font_alipuhui20, 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 0);

    lv_obj_t *btn_ok = lv_btn_create(popup);
    lv_obj_set_size(btn_ok, 80, 30);
    lv_obj_align(btn_ok, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(btn_ok, lv_color_hex(0x0078D7), 0);
    lv_obj_set_style_border_width(btn_ok, 0, 0);
    lv_obj_add_event_cb(btn_ok, _popup_ok_cb, LV_EVENT_CLICKED, popup);

    lv_obj_t *lbl_ok = lv_label_create(btn_ok);
    lv_label_set_text(lbl_ok, "确定");
    lv_obj_set_style_text_color(lbl_ok, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(lbl_ok, &font_alipuhui20, 0);
    lv_obj_align(lbl_ok, LV_ALIGN_CENTER, 0, 0);
}

/* ================================================================
 *  LVGL 事件回调
 * ================================================================ */

/**
 * @brief 返回主界面按钮回调（销毁整个应用）。
 */
static void _btn_back_cb(lv_event_t *e)
{
    (void)e;
    if (s_viewer_visible) {
        _switch_from_viewer();
    } else if (s_gallery_visible) {
        if (s_gallery_open_mode) {
            /* 打开编辑模式：返回启动选择页 */
            _switch_to_launch();
        } else {
            /* 查看模式：返回画布页 */
            lv_obj_add_flag(s_page_gallery, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(s_page_canvas, LV_OBJ_FLAG_HIDDEN);
            s_gallery_visible = false;
            if (s_lbl_title != NULL) { lv_label_set_text(s_lbl_title, "画图"); }
            if (s_btn_tool_bar)    lv_obj_clear_flag(s_btn_tool_bar,    LV_OBJ_FLAG_HIDDEN);
            if (s_btn_gallery_bar) lv_obj_clear_flag(s_btn_gallery_bar, LV_OBJ_FLAG_HIDDEN);
        }
    } else if (s_tools_visible) {
        _switch_to_canvas();
    } else {
        /* 启动选择页或画布页均直接退出 */
        _destroy_app();
    }
}

/**
 * @brief 画布触摸事件处理（PRESSED / PRESSING / RELEASED）
 *
 * 坐标说明：
 *  lv_indev_get_point 返回的是屏幕绝对坐标（相对屏幕左上角）。
 *  画布位于顶栏下方，偏移 TOP_BAR_H=30px，因此需要减去该偏移：
 *    pt.y = abs_pt.y - TOP_BAR_H
 *  随后对 [0, CANVAS_W/H-1] 做边界裁剪，防止越界写入 s_canvas_buf。
 *
 * 形状预览机制（矩形/圆形）：
 *  "快照-恢复-预览-提交"四步模式：
 *  1. PRESSED：将当前 s_canvas_buf 拷贝到 s_snapshot_buf（快照保存）
 *  2. PRESSING：将 s_snapshot_buf 还原到 s_canvas_buf，
 *               再在其上绘制当前形状（实时预览），调用 lv_obj_invalidate 触发重绘
 *  3. RELEASED：最后一次还原 + 绘制最终形状（提交）
 *  这样每帧预览形状都从干净的底图上重绘，避免形状叠加产生残影。
 *
 * 笔/橡皮折线平滑：
 *  s_prev_point 记录前一触摸点，连线 prev→cur 实现连续笔迹。
 *  s_prev_point.x=-1 时（刚按下或释放后）只绘制单点，避免跟上一次笔触连线。
 */
static void _canvas_touch_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (s_canvas == NULL) {
        return;
    }

    /* 获取触摸点绝对坐标 */
    lv_indev_t *indev = lv_indev_get_act();
    if (indev == NULL) {
        return;
    }
    lv_point_t abs_pt;
    lv_indev_get_point(indev, &abs_pt);

    /* 转换为画布本地坐标（画布 y 起点 = TOP_BAR_H） */
    lv_point_t pt;
    pt.x = abs_pt.x;
    pt.y = abs_pt.y - (lv_coord_t)TOP_BAR_H;

    /* 边界裁剪 */
    if (pt.x < 0) { pt.x = 0; }
    if (pt.x >= (lv_coord_t)CANVAS_W) { pt.x = (lv_coord_t)(CANVAS_W - 1); }
    if (pt.y < 0) { pt.y = 0; }
    if (pt.y >= (lv_coord_t)CANVAS_H) { pt.y = (lv_coord_t)(CANVAS_H - 1); }

    if (code == LV_EVENT_PRESSED) {
        s_shape_start    = pt;
        s_prev_point.x   = -1;
        s_prev_point.y   = -1;
        /* 形状模式：保存快照，后续拖拽可实时预览 */
        if ((s_draw_mode == DRAW_MODE_RECT || s_draw_mode == DRAW_MODE_CIRCLE)
                && s_snapshot_buf != NULL && s_canvas_buf != NULL) {
            memcpy(s_snapshot_buf, s_canvas_buf,
                   (size_t)(CANVAS_W * CANVAS_H) * sizeof(uint16_t));
        }

    } else if (code == LV_EVENT_PRESSING) {
        if (s_draw_mode == DRAW_MODE_PEN || s_draw_mode == DRAW_MODE_ERASER) {
            if (s_prev_point.x >= 0 && s_prev_point.y >= 0) {
                _draw_stroke(s_prev_point, pt);
            } else {
                /* 第一个点：绘制一个点而非线段，避免漏点 */
                _draw_stroke(pt, pt);
            }
            s_prev_point = pt;
        } else if (s_draw_mode == DRAW_MODE_RECT || s_draw_mode == DRAW_MODE_CIRCLE) {
            /* 形状预览：恢复快照后绘制当前预览形状 */
            if (s_snapshot_buf != NULL && s_canvas_buf != NULL) {
                memcpy(s_canvas_buf, s_snapshot_buf,
                       (size_t)(CANVAS_W * CANVAS_H) * sizeof(uint16_t));
            }
            if (s_draw_mode == DRAW_MODE_RECT) {
                _draw_rect(s_shape_start, pt);
            } else {
                _draw_circle(s_shape_start, pt);
            }
            lv_obj_invalidate(s_canvas);
        }

    } else if (code == LV_EVENT_RELEASED) {
        if (s_draw_mode == DRAW_MODE_RECT || s_draw_mode == DRAW_MODE_CIRCLE) {
            /* 恢复快照，绘制最终形状 */
            if (s_snapshot_buf != NULL && s_canvas_buf != NULL) {
                memcpy(s_canvas_buf, s_snapshot_buf,
                       (size_t)(CANVAS_W * CANVAS_H) * sizeof(uint16_t));
            }
            if (s_draw_mode == DRAW_MODE_RECT) {
                _draw_rect(s_shape_start, pt);
            } else {
                _draw_circle(s_shape_start, pt);
            }
        }
        s_prev_point.x = -1;
        s_prev_point.y = -1;
        lv_obj_invalidate(s_canvas);
    }
}

/**
 * @brief 绘制模式按钮回调（笔/橡皮/矩形/圆形）
 *
 * 使用 (void*)(intptr_t)draw_mode_t 传递枚举值（同 view_novel.c 的 delta 模式），
 * 避免为 4 个模式分别写 4 个回调函数。
 */
static void _mode_btn_cb(lv_event_t *e)
{
    draw_mode_t mode = (draw_mode_t)(intptr_t)lv_event_get_user_data(e);
    s_draw_mode = mode;
    _update_mode_btn_colors();
}

/**
 * @brief 清空画布按钮回调。
 */
static void _btn_clear_cb(lv_event_t *e)
{
    (void)e;
    _fill_canvas_white();
    lv_obj_invalidate(s_canvas);
}

/**
 * @brief 保存按钮回调。
 */
static void _btn_save_cb(lv_event_t *e)
{
    (void)e;
    _save_bmp();
}

/**
 * @brief 粗细按钮回调。
 *        user_data 携带档位索引（0~4）。
 */
static void _size_btn_cb(lv_event_t *e)
{
    int32_t idx = (int32_t)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= 5) {
        return;
    }
    s_active_size_idx = idx;
    s_pen_size        = s_pen_sizes[idx];
    _update_size_btn_colors();
    ESP_LOGI(TAG, "pen/eraser size = %d px", (int)s_pen_size);
}

/**
 * @brief 快捷颜色按钮回调。
 *        user_data 携带颜色索引（0~9）。
 */
static void _quick_color_cb(lv_event_t *e)
{
    int32_t idx = (int32_t)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= 10) {
        return;
    }
    lv_color_t clr = lv_color_hex(s_quick_colors[idx]);
    s_pen_color = clr;
    /* 同步到色环 */
    if (s_colorwheel != NULL) {
        lv_colorwheel_set_rgb(s_colorwheel, clr);
    }
    /* 同步到预览块 */
    if (s_color_preview != NULL) {
        lv_obj_set_style_bg_color(s_color_preview, clr, 0);
    }
}

/**
 * @brief lv_colorwheel 颜色变化回调。
 */
static void _colorwheel_cb(lv_event_t *e)
{
    (void)e;
    if (s_colorwheel == NULL) {
        return;
    }
    lv_color_t clr = lv_colorwheel_get_rgb(s_colorwheel);
    s_pen_color = clr;
    if (s_color_preview != NULL) {
        lv_obj_set_style_bg_color(s_color_preview, clr, 0);
    }
}

/**
 * @brief 顶栏"工具"按钮回调。
 */
static void _btn_tool_cb(lv_event_t *e)
{
    (void)e;
    _switch_to_tools();
}

/**
 * @brief 工具页"返回画布"按钮回调。
 */
static void _btn_confirm_cb(lv_event_t *e)
{
    (void)e;
    _switch_to_canvas();
}

/**
 * @brief 切换到画布页。
 */
static void _switch_to_canvas(void)
{
    if (s_page_tools == NULL || s_page_canvas == NULL) {
        return;
    }
    lv_obj_add_flag(s_page_tools, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_page_canvas, LV_OBJ_FLAG_HIDDEN);
    s_tools_visible = false;
    if (s_lbl_title != NULL) {
        lv_label_set_text(s_lbl_title, "画图");
    }
    if (s_btn_tool_bar)    lv_obj_clear_flag(s_btn_tool_bar,    LV_OBJ_FLAG_HIDDEN);
    if (s_btn_gallery_bar) lv_obj_clear_flag(s_btn_gallery_bar, LV_OBJ_FLAG_HIDDEN);
}

/**
 * @brief 切换到工具设置页。
 */
static void _switch_to_tools(void)
{
    if (s_page_tools == NULL || s_page_canvas == NULL) {
        return;
    }
    lv_obj_add_flag(s_page_canvas, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_page_tools, LV_OBJ_FLAG_HIDDEN);
    s_tools_visible = true;
    if (s_lbl_title != NULL) {
        lv_label_set_text(s_lbl_title, "画笔设置");
    }
    if (s_btn_tool_bar)    lv_obj_add_flag(s_btn_tool_bar,    LV_OBJ_FLAG_HIDDEN);
    if (s_btn_gallery_bar) lv_obj_add_flag(s_btn_gallery_bar, LV_OBJ_FLAG_HIDDEN);
}

/**
 * @brief 切换到画册页（展示已保存画作列表）。
 */
static void _switch_to_gallery(void)
{
    if (s_page_gallery == NULL || s_page_canvas == NULL) {
        return;
    }
    lv_obj_add_flag(s_page_canvas, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_page_gallery, LV_OBJ_FLAG_HIDDEN);
    s_gallery_visible = true;
    if (s_lbl_title != NULL) { lv_label_set_text(s_lbl_title, "画册"); }
    if (s_btn_tool_bar)    lv_obj_add_flag(s_btn_tool_bar,    LV_OBJ_FLAG_HIDDEN);
    if (s_btn_gallery_bar) lv_obj_add_flag(s_btn_gallery_bar, LV_OBJ_FLAG_HIDDEN);
    _refresh_gallery();
}

/**
 * @brief 切换到启动选择页（可从画册打开模式返回）。
 */
static void _switch_to_launch(void)
{
    if (s_page_launch == NULL) { return; }
    if (s_page_canvas)  lv_obj_add_flag(s_page_canvas,  LV_OBJ_FLAG_HIDDEN);
    if (s_page_gallery) lv_obj_add_flag(s_page_gallery, LV_OBJ_FLAG_HIDDEN);
    if (s_page_viewer)  lv_obj_add_flag(s_page_viewer,  LV_OBJ_FLAG_HIDDEN);
    if (s_page_tools)   lv_obj_add_flag(s_page_tools,   LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_page_launch, LV_OBJ_FLAG_HIDDEN);
    s_launch_visible    = true;
    s_gallery_visible   = false;
    s_tools_visible     = false;
    s_viewer_visible    = false;
    s_gallery_open_mode = false;
    if (s_lbl_title != NULL) { lv_label_set_text(s_lbl_title, "画图"); }
    if (s_btn_tool_bar)    lv_obj_add_flag(s_btn_tool_bar,    LV_OBJ_FLAG_HIDDEN);
    if (s_btn_gallery_bar) lv_obj_add_flag(s_btn_gallery_bar, LV_OBJ_FLAG_HIDDEN);
}

/**
 * @brief 从查看器返回画册页。
 */
static void _switch_from_viewer(void)
{
    if (s_page_viewer == NULL || s_page_gallery == NULL) {
        return;
    }
    lv_obj_add_flag(s_page_viewer, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_page_gallery, LV_OBJ_FLAG_HIDDEN);
    s_viewer_visible  = false;
    s_gallery_visible = true;
    if (s_lbl_title != NULL) { lv_label_set_text(s_lbl_title, "画册"); }
}

/**
 * @brief 扫描目录并刚新画册列表。
 */
static void _refresh_gallery(void)
{
    if (s_gallery_cont == NULL) {
        return;
    }
    lv_obj_clean(s_gallery_cont);
    s_gallery_count = 0;

    /* 检查 SD 卡 */
    if (sdcard_service_ensure_mounted() != ESP_OK) {
        lv_obj_t *lbl = lv_label_create(s_gallery_cont);
        lv_label_set_text(lbl, "未检测到内存卡");
        lv_obj_set_style_text_color(lbl, lv_color_hex(0xaaaaaa), 0);
        lv_obj_set_style_text_font(lbl, &font_alipuhui20, 0);
        return;
    }

    DIR *dir = opendir(SDCARD_PICTURE_DIR);
    if (dir == NULL) {
        lv_obj_t *lbl = lv_label_create(s_gallery_cont);
        lv_label_set_text(lbl, "目录不存在\n请先保存一张画作");
        lv_obj_set_style_text_color(lbl, lv_color_hex(0xaaaaaa), 0);
        lv_obj_set_style_text_font(lbl, &font_alipuhui20, 0);
        return;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && s_gallery_count < GALLERY_MAX_FILES) {
        if (ent->d_type != DT_REG) { continue; }
        int n = 0;
        if (sscanf(ent->d_name, "drawing_%d.bmp", &n) != 1) { continue; }
        /* 将文件名存入静态数组 */
        strncpy(s_gallery_names[s_gallery_count], ent->d_name, GALLERY_FNAME_LEN - 1);
        s_gallery_names[s_gallery_count][GALLERY_FNAME_LEN - 1] = '\0';
        s_gallery_count++;
    }
    closedir(dir);

    if (s_gallery_count == 0) {
        lv_obj_t *lbl = lv_label_create(s_gallery_cont);
        lv_label_set_text(lbl, "暂无保存的画作\n请先保存一张画作");
        lv_obj_set_style_text_color(lbl, lv_color_hex(0xaaaaaa), 0);
        lv_obj_set_style_text_font(lbl, &font_alipuhui20, 0);
        return;
    }

    /* 为每个文件创建列表按钮 */
    for (int i = 0; i < s_gallery_count; i++) {
        lv_obj_t *btn = lv_btn_create(s_gallery_cont);
        lv_obj_set_size(btn, VIEW_SCREEN_W - 16, 36);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0x333333), 0);
        lv_obj_set_style_border_width(btn, 0, 0);
        lv_obj_set_style_radius(btn, 6, 0);
        lv_obj_set_style_pad_ver(btn, 4, 0);
        lv_obj_add_event_cb(btn, _gallery_item_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);

        lv_obj_t *lbl = lv_label_create(btn);
        lv_label_set_text(lbl, s_gallery_names[i]);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
        lv_obj_set_style_text_font(lbl, &font_alipuhui20, 0);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 4, 0);
    }
}

/**
 * @brief 读取指定索引的 BMP 文件，解码到 s_snapshot_buf（RGB565）并显示查看器
 *
 * BMP 加载流程（与保存逆向）：
 *  1. fseek(fp, 54, SEEK_SET)：跳过 54 字节文件头直接读取像素数据。
 *  2. 逐行读取（y 从 CANVAS_H-1 到 0，BMP 行序从下到上），
 *     每行 CANVAS_W×3 字节，存入静态 row_buf。
 *  3. BGR24 → RGB565：
 *     b = row_buf[x*3+0], g = row_buf[x*3+1], r = row_buf[x*3+2]
 *     px = (r>>3)<<11 | (g>>2)<<5 | (b>>3)
 *  4. 写入 s_snapshot_buf（复用形状预览缓冲）。
 *  5. lv_canvas_set_buffer 将 s_viewer_canvas 指向新数据 → lv_obj_invalidate 触发重绘。
 *
 * @note s_snapshot_buf 在此被用作图像查看缓冲，
 *       因此查看器显示期间不能进行形状绘制预览（互斥使用）。
 */
static void _load_and_show_bmp(int idx)
{
    if (idx < 0 || idx >= s_gallery_count) { return; }
    if (s_snapshot_buf == NULL || s_viewer_canvas == NULL) {
        _show_popup("内存不足，无法查看图像");
        return;
    }

    char path[80];
    snprintf(path, sizeof(path), "%s/%s", SDCARD_PICTURE_DIR, s_gallery_names[idx]);

    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        _show_popup("无法打开文件");
        return;
    }

    /* 跳过 54 字节 BMP 文件头 */
    if (fseek(fp, 54L, SEEK_SET) != 0) {
        fclose(fp);
        _show_popup("文件格式错误");
        return;
    }

    /* 逐行读取（BMP 行序从下到上），转换为 RGB565 */
    static uint8_t row_buf[320 * 3];  /* static 避免栈溢出 */
    for (int y = (int)CANVAS_H - 1; y >= 0; y--) {
        size_t rd = fread(row_buf, 1, (size_t)(CANVAS_W * 3), fp);
        if (rd < (size_t)(CANVAS_W * 3)) {
            break;
        }
        uint16_t *dst_row = s_snapshot_buf + (y * (int)CANVAS_W);
        for (int x = 0; x < (int)CANVAS_W; x++) {
            uint8_t b = row_buf[x * 3 + 0];
            uint8_t g = row_buf[x * 3 + 1];
            uint8_t r = row_buf[x * 3 + 2];
            uint16_t px = ((uint16_t)(r >> 3u) << 11u)
                        | ((uint16_t)(g >> 2u) <<  5u)
                        |  (uint16_t)(b >> 3u);
            dst_row[x] = px;
        }
    }
    fclose(fp);

    /* 将解码数据设置到查看器 canvas */
    lv_canvas_set_buffer(s_viewer_canvas, s_snapshot_buf,
                         (lv_coord_t)CANVAS_W, (lv_coord_t)CANVAS_H,
                         LV_IMG_CF_TRUE_COLOR);
    lv_obj_invalidate(s_viewer_canvas);

    /* 切换到查看器页 */
    lv_obj_add_flag(s_page_gallery, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_page_viewer, LV_OBJ_FLAG_HIDDEN);
    s_viewer_visible  = true;
    s_gallery_visible = true;  /* 返回时还审画册页 */
    if (s_lbl_title != NULL) {
        lv_label_set_text(s_lbl_title, s_gallery_names[idx]);
    }
}

/**
 * @brief 读取指定索引的 BMP 文件，解码到 s_canvas_buf（RGB565）并进入绘图页
 *
 * 与 _load_and_show_bmp 的区别：
 *  - 目标缓冲是 s_canvas_buf（而非 s_snapshot_buf），直接覆盖当前画布内容。
 *  - 解码完成后调用 lv_canvas_set_buffer + lv_obj_invalidate 刷新画布显示。
 *  - 切换到画布页，用户可以在已有图像上继续绘制（"打开画布"功能）。
 *
 * 此函数仅在 s_gallery_open_mode=true 时由 _gallery_item_cb 调用。
 */
static void _load_bmp_to_canvas(int idx)
{
    if (idx < 0 || idx >= s_gallery_count) { return; }
    if (s_canvas_buf == NULL || s_canvas == NULL) {
        _show_popup("画布未初始化，无法打开");
        return;
    }

    char path[80];
    snprintf(path, sizeof(path), "%s/%s", SDCARD_PICTURE_DIR, s_gallery_names[idx]);

    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        _show_popup("无法打开文件");
        return;
    }

    /* 跳过 54 字节 BMP 文件头 */
    if (fseek(fp, 54L, SEEK_SET) != 0) {
        fclose(fp);
        _show_popup("文件格式错误");
        return;
    }

    /* 逐行读取（BMP 行序从下到上），直接写入 s_canvas_buf */
    static uint8_t row_buf[320 * 3];  /* static 避免栈溢出 */
    for (int y = (int)CANVAS_H - 1; y >= 0; y--) {
        size_t rd = fread(row_buf, 1, (size_t)(CANVAS_W * 3), fp);
        if (rd < (size_t)(CANVAS_W * 3)) {
            break;
        }
        uint16_t *dst_row = s_canvas_buf + (y * (int)CANVAS_W);
        for (int x = 0; x < (int)CANVAS_W; x++) {
            uint8_t b = row_buf[x * 3 + 0];
            uint8_t g = row_buf[x * 3 + 1];
            uint8_t r = row_buf[x * 3 + 2];
            dst_row[x] = ((uint16_t)(r >> 3u) << 11u)
                       | ((uint16_t)(g >> 2u) <<  5u)
                       |  (uint16_t)(b >> 3u);
        }
    }
    fclose(fp);

    /* 刷新 lv_canvas 指向最新数据 */
    lv_canvas_set_buffer(s_canvas, s_canvas_buf,
                         (lv_coord_t)CANVAS_W, (lv_coord_t)CANVAS_H,
                         LV_IMG_CF_TRUE_COLOR);
    lv_obj_invalidate(s_canvas);

    /* 切换到画布页 */
    s_gallery_open_mode = false;
    s_gallery_visible   = false;
    lv_obj_add_flag(s_page_gallery, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_page_canvas, LV_OBJ_FLAG_HIDDEN);
    if (s_lbl_title != NULL) { lv_label_set_text(s_lbl_title, "画图"); }
    if (s_btn_tool_bar)    lv_obj_clear_flag(s_btn_tool_bar,    LV_OBJ_FLAG_HIDDEN);
    if (s_btn_gallery_bar) lv_obj_clear_flag(s_btn_gallery_bar, LV_OBJ_FLAG_HIDDEN);
}

/**
 * @brief 顶栏"画册"按钮回调。
 */
static void _btn_gallery_cb(lv_event_t *e)
{
    (void)e;
    s_gallery_open_mode = false;  /* 查看模式 */
    _switch_to_gallery();
}

/**
 * @brief 启动页"新建画布"按钮回调。
 */
static void _btn_new_canvas_cb(lv_event_t *e)
{
    (void)e;
    lv_obj_add_flag(s_page_launch, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_page_canvas, LV_OBJ_FLAG_HIDDEN);
    s_launch_visible = false;
    if (s_lbl_title != NULL) { lv_label_set_text(s_lbl_title, "画图"); }
    if (s_btn_tool_bar)    lv_obj_clear_flag(s_btn_tool_bar,    LV_OBJ_FLAG_HIDDEN);
    if (s_btn_gallery_bar) lv_obj_clear_flag(s_btn_gallery_bar, LV_OBJ_FLAG_HIDDEN);
}

/**
 * @brief 启动页"打开画布"按钮回调。
 */
static void _btn_open_canvas_cb(lv_event_t *e)
{
    (void)e;
    s_gallery_open_mode = true;
    lv_obj_add_flag(s_page_launch, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_page_gallery, LV_OBJ_FLAG_HIDDEN);
    s_launch_visible  = false;
    s_gallery_visible = true;
    if (s_lbl_title != NULL) { lv_label_set_text(s_lbl_title, "打开画布"); }
    _refresh_gallery();
}

/**
 * @brief 画册列表项点击回调
 *
 * user_data 存储列表项索引（(void*)(intptr_t)i），用于查找 s_gallery_names[i]。
 * 根据 s_gallery_open_mode 模式区分：
 *  - false（查看模式）：解码到 s_snapshot_buf → 查看器页展示
 *  - true（打开编辑）  ：解码到 s_canvas_buf  → 画布页继续绘制
 */
static void _gallery_item_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_gallery_open_mode) {
        _load_bmp_to_canvas(idx);   /* 解码到 s_canvas_buf，进入绘图页 */
    } else {
        _load_and_show_bmp(idx);    /* 解码到 s_snapshot_buf，进入查看器页 */
    }
}

/* ================================================================
 *  UI 构建函数
 * ================================================================ */

/**
 * @brief 构建共享顶栏（返回按钮 + 标题 + 页面指示点）。
 * @param[in] parent 顶栏挂载到 s_root_obj
 * @param[in] title  标题文本
 */
static lv_obj_t *_build_top_bar(lv_obj_t *parent, const char *title)
{
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_set_size(bar, VIEW_SCREEN_W, (lv_coord_t)TOP_BAR_H);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(CLR_TOOLBAR_BG), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    /* 返回按钮 */
    lv_obj_t *btn_back = lv_btn_create(bar);
    lv_obj_set_size(btn_back, 50, (lv_coord_t)(TOP_BAR_H - 4));
    lv_obj_align(btn_back, LV_ALIGN_LEFT_MID, 4, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_add_event_cb(btn_back, _btn_back_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, LV_SYMBOL_LEFT " 返回");
    lv_obj_set_style_text_color(lbl_back, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(lbl_back, &font_alipuhui20, 0);
    lv_obj_align(lbl_back, LV_ALIGN_CENTER, 0, 0);

    /* 标题（保存指针，切页时更新文字）*/
    s_lbl_title = lv_label_create(bar);
    lv_label_set_text(s_lbl_title, title);
    lv_obj_set_style_text_color(s_lbl_title, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(s_lbl_title, &font_alipuhui20, 0);
    lv_obj_align(s_lbl_title, LV_ALIGN_CENTER, 0, 0);

    /* 工具按钮（右侧第 2，点击进入画笔设置页）*/
    lv_obj_t *btn_tool = lv_btn_create(bar);
    lv_obj_set_size(btn_tool, 46, (lv_coord_t)(TOP_BAR_H - 4));
    lv_obj_align(btn_tool, LV_ALIGN_RIGHT_MID, -4, 0);
    lv_obj_set_style_bg_color(btn_tool, lv_color_hex(0x444444), 0);
    lv_obj_set_style_border_width(btn_tool, 0, 0);
    lv_obj_set_style_pad_all(btn_tool, 2, 0);
    lv_obj_set_style_radius(btn_tool, 6, 0);
    lv_obj_add_event_cb(btn_tool, _btn_tool_cb, LV_EVENT_CLICKED, NULL);
    s_btn_tool_bar = btn_tool;
    lv_obj_add_flag(s_btn_tool_bar, LV_OBJ_FLAG_HIDDEN);  /* 启动页不显示 */

    lv_obj_t *lbl_tool = lv_label_create(btn_tool);
    lv_label_set_text(lbl_tool, "工具");
    lv_obj_set_style_text_color(lbl_tool, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(lbl_tool, &font_alipuhui20, 0);
    lv_obj_align(lbl_tool, LV_ALIGN_CENTER, 0, 0);

    /* 画册按钮（工具按钮左侧）*/
    lv_obj_t *btn_gallery = lv_btn_create(bar);
    lv_obj_set_size(btn_gallery, 46, (lv_coord_t)(TOP_BAR_H - 4));
    lv_obj_align(btn_gallery, LV_ALIGN_RIGHT_MID, -54, 0);
    lv_obj_set_style_bg_color(btn_gallery, lv_color_hex(0x5d4037), 0);
    lv_obj_set_style_border_width(btn_gallery, 0, 0);
    lv_obj_set_style_pad_all(btn_gallery, 2, 0);
    lv_obj_set_style_radius(btn_gallery, 6, 0);
    lv_obj_add_event_cb(btn_gallery, _btn_gallery_cb, LV_EVENT_CLICKED, NULL);
    s_btn_gallery_bar = btn_gallery;
    lv_obj_add_flag(s_btn_gallery_bar, LV_OBJ_FLAG_HIDDEN);  /* 启动页不显示 */

    lv_obj_t *lbl_gallery = lv_label_create(btn_gallery);
    lv_label_set_text(lbl_gallery, "画册");
    lv_obj_set_style_text_color(lbl_gallery, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(lbl_gallery, &font_alipuhui20, 0);
    lv_obj_align(lbl_gallery, LV_ALIGN_CENTER, 0, 0);

    return bar;
}

/**
 * @brief 构建画布页内容。
 */
static void _build_page_canvas(lv_obj_t *tile)
{
    /* -- 画布（lv_canvas）-- */
    s_canvas = lv_canvas_create(tile);
    lv_obj_set_pos(s_canvas, 0, 0);
    lv_canvas_set_buffer(s_canvas, s_canvas_buf,
                         (lv_coord_t)CANVAS_W, (lv_coord_t)CANVAS_H,
                         LV_IMG_CF_TRUE_COLOR);
    _fill_canvas_white();

    /* 注册触摸事件 */
    lv_obj_add_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_canvas, _canvas_touch_cb, LV_EVENT_PRESSED,  NULL);
    lv_obj_add_event_cb(s_canvas, _canvas_touch_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_canvas, _canvas_touch_cb, LV_EVENT_RELEASED, NULL);

    /* -- 底部工具栏 -- */
    lv_obj_t *toolbar = lv_obj_create(tile);
    lv_obj_set_size(toolbar, VIEW_SCREEN_W, (lv_coord_t)TOOLBAR_H);
    lv_obj_set_pos(toolbar, 0, (lv_coord_t)CANVAS_H);
    lv_obj_set_style_bg_color(toolbar, lv_color_hex(CLR_TOOLBAR_BG), 0);
    lv_obj_set_style_bg_opa(toolbar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(toolbar, 0, 0);
    lv_obj_set_style_pad_all(toolbar, 0, 0);
    lv_obj_set_style_radius(toolbar, 0, 0);
    lv_obj_clear_flag(toolbar, LV_OBJ_FLAG_SCROLLABLE);

    /* 各工具按钮参数 */
    static const char *mode_labels[4]     = {"✏笔", "橡皮", "▭矩形", "○圆"};
    static const draw_mode_t mode_vals[4] = {
        DRAW_MODE_PEN, DRAW_MODE_ERASER, DRAW_MODE_RECT, DRAW_MODE_CIRCLE,
    };

    for (int i = 0; i < 4; i++) {
        lv_obj_t *btn = lv_btn_create(toolbar);
        lv_obj_set_size(btn, (lv_coord_t)TOOL_BTN_W, (lv_coord_t)(TOOLBAR_H - 4));
        lv_obj_set_pos(btn, (lv_coord_t)(i * TOOL_BTN_W + 1), 2);
        lv_obj_set_style_border_width(btn, 0, 0);
        lv_obj_set_style_pad_all(btn, 2, 0);
        lv_obj_set_style_radius(btn, 6, 0);
        uint32_t clr = (i == 0) ? CLR_BTN_PEN : CLR_BTN_INACTIVE;
        lv_obj_set_style_bg_color(btn, lv_color_hex(clr), 0);
        lv_obj_add_event_cb(btn, _mode_btn_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)mode_vals[i]);
        s_mode_btns[i] = btn;

        lv_obj_t *lbl = lv_label_create(btn);
        lv_label_set_text(lbl, mode_labels[i]);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
        lv_obj_set_style_text_font(lbl, &font_alipuhui20, 0);
        lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
    }

    /* 清空按钮 */
    lv_obj_t *btn_clear = lv_btn_create(toolbar);
    lv_obj_set_size(btn_clear, (lv_coord_t)TOOL_BTN_W,
                    (lv_coord_t)(TOOLBAR_H - 4));
    lv_obj_set_pos(btn_clear, (lv_coord_t)(4 * TOOL_BTN_W + 1), 2);
    lv_obj_set_style_border_width(btn_clear, 0, 0);
    lv_obj_set_style_pad_all(btn_clear, 2, 0);
    lv_obj_set_style_radius(btn_clear, 6, 0);
    lv_obj_set_style_bg_color(btn_clear, lv_color_hex(CLR_BTN_CLEAR), 0);
    lv_obj_add_event_cb(btn_clear, _btn_clear_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_clear = lv_label_create(btn_clear);
    lv_label_set_text(lbl_clear, "清空");
    lv_obj_set_style_text_color(lbl_clear, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(lbl_clear, &font_alipuhui20, 0);
    lv_obj_align(lbl_clear, LV_ALIGN_CENTER, 0, 0);

    /* 保存按钮 */
    lv_obj_t *btn_save = lv_btn_create(toolbar);
    lv_obj_set_size(btn_save, (lv_coord_t)TOOL_BTN_W,
                    (lv_coord_t)(TOOLBAR_H - 4));
    lv_obj_set_pos(btn_save, (lv_coord_t)(5 * TOOL_BTN_W + 1), 2);
    lv_obj_set_style_border_width(btn_save, 0, 0);
    lv_obj_set_style_pad_all(btn_save, 2, 0);
    lv_obj_set_style_radius(btn_save, 6, 0);
    lv_obj_set_style_bg_color(btn_save, lv_color_hex(CLR_BTN_SAVE), 0);
    lv_obj_add_event_cb(btn_save, _btn_save_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_save = lv_label_create(btn_save);
    lv_label_set_text(lbl_save, "保存");
    lv_obj_set_style_text_color(lbl_save, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(lbl_save, &font_alipuhui20, 0);
    lv_obj_align(lbl_save, LV_ALIGN_CENTER, 0, 0);
}

/**
 * @brief 构建画册页内容。
 */
static void _build_page_gallery(lv_obj_t *page)
{
    /* 提示数量标题 */
    lv_obj_t *lbl_hint = lv_label_create(page);
    lv_label_set_text(lbl_hint, "点击图片可查看");
    lv_obj_set_style_text_font(lbl_hint, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(lbl_hint, lv_color_hex(0x888888), 0);
    lv_obj_set_pos(lbl_hint, 8, 4);

    /* 滚动容器（展示文件列表）*/
    s_gallery_cont = lv_obj_create(page);
    lv_obj_set_size(s_gallery_cont, VIEW_SCREEN_W,
                    (lv_coord_t)(VIEW_SCREEN_H - TOP_BAR_H - 28));
    lv_obj_set_pos(s_gallery_cont, 0, 28);
    lv_obj_set_style_bg_color(s_gallery_cont, lv_color_hex(0x1a1a1a), 0);
    lv_obj_set_style_bg_opa(s_gallery_cont, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_gallery_cont, 0, 0);
    lv_obj_set_style_pad_all(s_gallery_cont, 8, 0);
    lv_obj_set_style_pad_row(s_gallery_cont, 6, 0);
    lv_obj_set_style_radius(s_gallery_cont, 0, 0);
    lv_obj_set_flex_flow(s_gallery_cont, LV_FLEX_FLOW_COLUMN);
    /* 内容动态填充，此处不预先添加按钮 */
}

/**
 * @brief 构建图像查看器页内容。
 */
static void _build_page_viewer(lv_obj_t *page)
{
    /* lv_canvas 占满可用区域（320×170）。缓冲待需要时设置。*/
    s_viewer_canvas = lv_canvas_create(page);
    lv_obj_set_pos(s_viewer_canvas, 0, 0);
    /* 默认射入空白缓冲，实际加载时更换为 s_snapshot_buf */
    lv_canvas_set_buffer(s_viewer_canvas, s_snapshot_buf,
                         (lv_coord_t)CANVAS_W, (lv_coord_t)CANVAS_H,
                         LV_IMG_CF_TRUE_COLOR);
}

/**
 * @brief 构建工具设置页内容。
 */
static void _build_page_tools(lv_obj_t *tile)
{
    /* ---- 左侧：lv_colorwheel (150×150, 左上 y=5) ---- */
    s_colorwheel = lv_colorwheel_create(tile, true);
    lv_obj_set_size(s_colorwheel, (lv_coord_t)COLORWHEEL_SZ,
                    (lv_coord_t)COLORWHEEL_SZ);
    lv_obj_set_pos(s_colorwheel, 0, 5);
    /* 默认颜色为黑色 */
    lv_colorwheel_set_rgb(s_colorwheel, s_pen_color);
    lv_obj_add_event_cb(s_colorwheel, _colorwheel_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* ---- 右侧：当前色预览 (y=5, x=158) ---- */
    s_color_preview = lv_obj_create(tile);
    lv_obj_set_size(s_color_preview,
                    (lv_coord_t)COLOR_PREVIEW_W, (lv_coord_t)COLOR_PREVIEW_W);
    lv_obj_set_pos(s_color_preview, 158, 5);
    lv_obj_set_style_radius(s_color_preview, 8, 0);
    lv_obj_set_style_border_color(s_color_preview,
                                  lv_color_hex(0xaaaaaa), 0);
    lv_obj_set_style_border_width(s_color_preview, 1, 0);
    lv_obj_set_style_bg_color(s_color_preview, s_pen_color, 0);
    lv_obj_set_style_bg_opa(s_color_preview, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_color_preview, LV_OBJ_FLAG_SCROLLABLE);

    /* 提示文字：长按中心切模式 */
    lv_obj_t *lbl_hint = lv_label_create(tile);
    lv_label_set_text(lbl_hint, "长按中心\n切换模式");
    lv_obj_set_style_text_font(lbl_hint, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(lbl_hint, lv_color_hex(0xcccccc), 0);
    lv_obj_set_pos(lbl_hint, 158, 65);

    /* ---- 粗细标题 ---- */
    lv_obj_t *lbl_size_title = lv_label_create(tile);
    lv_label_set_text(lbl_size_title, "笔/橡皮粗细");
    lv_obj_set_style_text_font(lbl_size_title, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(lbl_size_title, lv_color_hex(0xffffff), 0);
    lv_obj_set_pos(lbl_size_title, 158, 120);

    /* ---- 粗细按钮（5 档，分两行排列：3+2）---- */
    static const char *size_labels[5] = {"1px", "4px", "8px", "13px", "20px"};
    for (int i = 0; i < 5; i++) {
        int32_t row = i / 3;
        int32_t col = i % 3;
        lv_obj_t *btn = lv_btn_create(tile);
        lv_obj_set_size(btn, (lv_coord_t)SIZE_BTN_W, (lv_coord_t)SIZE_BTN_H);
        lv_obj_set_pos(btn,
                       (lv_coord_t)(158 + col * (SIZE_BTN_W + 2)),
                       (lv_coord_t)(143 + row * (SIZE_BTN_H + 3)));
        lv_obj_set_style_border_width(btn, 0, 0);
        lv_obj_set_style_pad_all(btn, 2, 0);
        lv_obj_set_style_radius(btn, 4, 0);
        uint32_t clr = (i == s_active_size_idx) ?
                       CLR_SIZE_ACTIVE : CLR_SIZE_INACTIVE;
        lv_obj_set_style_bg_color(btn, lv_color_hex(clr), 0);
        lv_obj_add_event_cb(btn, _size_btn_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);
        s_size_btns[i] = btn;

        lv_obj_t *lbl = lv_label_create(btn);
        lv_label_set_text(lbl, size_labels[i]);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
        lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
    }

    /* ---- 快捷颜色（10 个圆点，y=165）---- */
    lv_obj_t *lbl_quick = lv_label_create(tile);
    lv_label_set_text(lbl_quick, "快捷色");
    lv_obj_set_style_text_font(lbl_quick, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(lbl_quick, lv_color_hex(0xffffff), 0);
    lv_obj_set_pos(lbl_quick, 2, 163);

    /* 10 个快捷色圆点，水平排列从 x=2 开始 */
    for (int i = 0; i < 10; i++) {
        lv_obj_t *cbtn = lv_btn_create(tile);
        lv_obj_set_size(cbtn, (lv_coord_t)QUICK_CLR_W,
                        (lv_coord_t)QUICK_CLR_W);
        lv_obj_set_pos(cbtn, (lv_coord_t)(2 + i * (QUICK_CLR_W + 3)), 185);
        lv_obj_set_style_radius(cbtn, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(cbtn, 1, 0);
        lv_obj_set_style_border_color(cbtn, lv_color_hex(0xaaaaaa), 0);
        lv_obj_set_style_bg_color(cbtn,
                                  lv_color_hex(s_quick_colors[i]), 0);
        lv_obj_set_style_bg_opa(cbtn, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_all(cbtn, 0, 0);
        lv_obj_add_event_cb(cbtn, _quick_color_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);
    }

    /* ---- 返回画布（全宽按钮，y=216）---- */
    lv_obj_t *btn_confirm = lv_btn_create(tile);
    lv_obj_set_size(btn_confirm, VIEW_SCREEN_W, 22);
    lv_obj_set_pos(btn_confirm, 0, 218);
    lv_obj_set_style_bg_color(btn_confirm, lv_color_hex(0x4CAF50), 0);
    lv_obj_set_style_border_width(btn_confirm, 0, 0);
    lv_obj_set_style_pad_all(btn_confirm, 0, 0);
    lv_obj_set_style_radius(btn_confirm, 4, 0);
    lv_obj_add_event_cb(btn_confirm, _btn_confirm_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_confirm = lv_label_create(btn_confirm);
    lv_label_set_text(lbl_confirm, "← 返回画布");
    lv_obj_set_style_text_color(lbl_confirm, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(lbl_confirm, &font_alipuhui20, 0);
    lv_obj_align(lbl_confirm, LV_ALIGN_CENTER, 0, 0);
}

/**
 * @brief 构建启动选择页（新建画布 / 打开画布）。
 */
static void _build_page_launch(lv_obj_t *page)
{
    /* 新建画布按钮 */
    lv_obj_t *btn_new = lv_btn_create(page);
    lv_obj_set_size(btn_new, VIEW_SCREEN_W - 32, 50);
    lv_obj_align(btn_new, LV_ALIGN_CENTER, 0, -40);
    lv_obj_set_style_bg_color(btn_new, lv_color_hex(0x1565C0), 0);
    lv_obj_set_style_border_width(btn_new, 0, 0);
    lv_obj_set_style_radius(btn_new, 12, 0);
    lv_obj_add_event_cb(btn_new, _btn_new_canvas_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_new = lv_label_create(btn_new);
    lv_label_set_text(lbl_new, "新建画布");
    lv_obj_set_style_text_color(lbl_new, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(lbl_new, &font_alipuhui20, 0);
    lv_obj_align(lbl_new, LV_ALIGN_CENTER, 0, 0);

    /* 打开画布按钮 */
    lv_obj_t *btn_open = lv_btn_create(page);
    lv_obj_set_size(btn_open, VIEW_SCREEN_W - 32, 50);
    lv_obj_align(btn_open, LV_ALIGN_CENTER, 0, 30);
    lv_obj_set_style_bg_color(btn_open, lv_color_hex(0x2E7D32), 0);
    lv_obj_set_style_border_width(btn_open, 0, 0);
    lv_obj_set_style_radius(btn_open, 12, 0);
    lv_obj_add_event_cb(btn_open, _btn_open_canvas_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_open = lv_label_create(btn_open);
    lv_label_set_text(lbl_open, "打开画布");
    lv_obj_set_style_text_color(lbl_open, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(lbl_open, &font_alipuhui20, 0);
    lv_obj_align(lbl_open, LV_ALIGN_CENTER, 0, 0);

    /* 提示文字 */
    lv_obj_t *lbl_hint = lv_label_create(page);
    lv_label_set_text(lbl_hint, "选择后可在画布上续写或修改");
    lv_obj_set_style_text_font(lbl_hint, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(lbl_hint, lv_color_hex(0x666666), 0);
    lv_obj_align(lbl_hint, LV_ALIGN_BOTTOM_MID, 0, -10);
}

/* ================================================================
 *  公开入口函数
 * ================================================================ */

/**
 * @brief 打开画图应用（公共入口）
 *
 * 内存申请策略：
 *  - s_canvas_buf（~106KB）和 s_snapshot_buf（~106KB）均从 PSRAM 分配
 *    （MALLOC_CAP_SPIRAM：使用 8MB PSRAM，ESP32-S3 内部 SRAM 不足以容纳）。
 *  - s_snapshot_buf 分配失败时不视为致命错误，仅禁用形状预览功能。
 *
 * 防重入：若 s_root_obj != NULL 表示已有实例运行，调用 lv_obj_move_foreground
 *  将已有界面置顶（不重新创建，避免内存泄漏）。
 *
 * 页面裁剪（clip_corner / clip）：
 *  所有页面容器的坐标从 (0, TOP_BAR_H) 开始（顶栏下方），
 *  高度 = VIEW_SCREEN_H - TOP_BAR_H，确保内容不覆盖顶栏。
 *
 * icon_in_obj = s_root_obj, icon_flag = 8：
 *  与其他模块保持一致，供全局状态管理使用（如 AI 语音退出）。
 */
void view_draw_show(lv_event_t *e)
{
    (void)e;

    /* 若已打开，则直接置前（防止重复创建） */
    if (s_root_obj != NULL) {
        lv_obj_move_foreground(s_root_obj);
        return;
    }

    /* ---- 分配 PSRAM 画布缓冲 ---- */
    size_t buf_size = (size_t)(CANVAS_W * CANVAS_H) * sizeof(uint16_t);
    s_canvas_buf = (uint16_t *)heap_caps_malloc(buf_size, MALLOC_CAP_SPIRAM);
    if (s_canvas_buf == NULL) {
        ESP_LOGE(TAG, "PSRAM alloc failed (%u bytes)", (unsigned int)buf_size);
        _show_popup("内存不足，无法打开画图");
        return;
    }
    /* 形状预览快照缓冲（非致命，分配失败时预览功能降级为无预览）*/
    s_snapshot_buf = (uint16_t *)heap_caps_malloc(buf_size, MALLOC_CAP_SPIRAM);
    if (s_snapshot_buf == NULL) {
        ESP_LOGW(TAG, "snapshot buf alloc failed, shape preview disabled");
    }

    /* ---- 初始化工具状态 ---- */
    s_pen_color           = lv_color_black();
    s_pen_size            = s_pen_sizes[s_active_size_idx];
    s_draw_mode           = DRAW_MODE_PEN;
    s_tools_visible       = false;
    s_launch_visible      = false;
    s_gallery_open_mode   = false;
    s_prev_point.x        = -1;
    s_prev_point.y        = -1;
    s_shape_start.x       = 0;
    s_shape_start.y       = 0;

    /* ---- 根容器（覆盖全屏）---- */
    s_root_obj = lv_obj_create(lv_scr_act());
    lv_obj_set_size(s_root_obj, VIEW_SCREEN_W, VIEW_SCREEN_H);
    lv_obj_set_pos(s_root_obj, 0, 0);
    lv_obj_set_style_bg_color(s_root_obj, lv_color_hex(0x1a1a1a), 0);
    lv_obj_set_style_bg_opa(s_root_obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_root_obj, 0, 0);
    lv_obj_set_style_pad_all(s_root_obj, 0, 0);
    lv_obj_set_style_radius(s_root_obj, 0, 0);
    lv_obj_clear_flag(s_root_obj, LV_OBJ_FLAG_SCROLLABLE);

    icon_in_obj = s_root_obj;
    icon_flag   = 8;

    /* ---- 共享顶栏 ---- */
    _build_top_bar(s_root_obj, "画图");

    /* ---- 启动选择页容器（默认显示）---- */
    s_page_launch = lv_obj_create(s_root_obj);
    lv_obj_set_size(s_page_launch, VIEW_SCREEN_W,
                    (lv_coord_t)(VIEW_SCREEN_H - TOP_BAR_H));
    lv_obj_set_pos(s_page_launch, 0, (lv_coord_t)TOP_BAR_H);
    lv_obj_set_style_bg_color(s_page_launch, lv_color_hex(0x1a1a1a), 0);
    lv_obj_set_style_bg_opa(s_page_launch, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_page_launch, 0, 0);
    lv_obj_set_style_pad_all(s_page_launch, 0, 0);
    lv_obj_set_style_radius(s_page_launch, 0, 0);
    lv_obj_clear_flag(s_page_launch, LV_OBJ_FLAG_SCROLLABLE);
    s_launch_visible = true;

    /* ---- 画布页容器（默认隐藏，由启动页按钮触发显示）---- */
    s_page_canvas = lv_obj_create(s_root_obj);
    lv_obj_set_size(s_page_canvas, VIEW_SCREEN_W,
                    (lv_coord_t)(VIEW_SCREEN_H - TOP_BAR_H));
    lv_obj_set_pos(s_page_canvas, 0, (lv_coord_t)TOP_BAR_H);
    lv_obj_set_style_bg_opa(s_page_canvas, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_page_canvas, 0, 0);
    lv_obj_set_style_pad_all(s_page_canvas, 0, 0);
    lv_obj_set_style_radius(s_page_canvas, 0, 0);
    lv_obj_clear_flag(s_page_canvas, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_page_canvas, LV_OBJ_FLAG_HIDDEN);

    /* ---- 工具设置页容器（默认隐藏）---- */
    s_page_tools = lv_obj_create(s_root_obj);
    lv_obj_set_size(s_page_tools, VIEW_SCREEN_W,
                    (lv_coord_t)(VIEW_SCREEN_H - TOP_BAR_H));
    lv_obj_set_pos(s_page_tools, 0, (lv_coord_t)TOP_BAR_H);
    lv_obj_set_style_bg_color(s_page_tools, lv_color_hex(0x1a1a1a), 0);
    lv_obj_set_style_bg_opa(s_page_tools, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_page_tools, 0, 0);
    lv_obj_set_style_pad_all(s_page_tools, 0, 0);
    lv_obj_set_style_radius(s_page_tools, 0, 0);
    lv_obj_clear_flag(s_page_tools, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_page_tools, LV_OBJ_FLAG_HIDDEN);

    /* ---- 构建各页面内容 ---- */
    _build_page_launch(s_page_launch);
    _build_page_canvas(s_page_canvas);
    _build_page_tools(s_page_tools);

    /* ---- 画册页容器（默认隐藏）---- */
    s_page_gallery = lv_obj_create(s_root_obj);
    lv_obj_set_size(s_page_gallery, VIEW_SCREEN_W,
                    (lv_coord_t)(VIEW_SCREEN_H - TOP_BAR_H));
    lv_obj_set_pos(s_page_gallery, 0, (lv_coord_t)TOP_BAR_H);
    lv_obj_set_style_bg_color(s_page_gallery, lv_color_hex(0x1a1a1a), 0);
    lv_obj_set_style_bg_opa(s_page_gallery, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_page_gallery, 0, 0);
    lv_obj_set_style_pad_all(s_page_gallery, 0, 0);
    lv_obj_set_style_radius(s_page_gallery, 0, 0);
    lv_obj_clear_flag(s_page_gallery, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_page_gallery, LV_OBJ_FLAG_HIDDEN);

    /* ---- 查看器页容器（默认隐藏）---- */
    s_page_viewer = lv_obj_create(s_root_obj);
    lv_obj_set_size(s_page_viewer, VIEW_SCREEN_W,
                    (lv_coord_t)(VIEW_SCREEN_H - TOP_BAR_H));
    lv_obj_set_pos(s_page_viewer, 0, (lv_coord_t)TOP_BAR_H);
    lv_obj_set_style_bg_color(s_page_viewer, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_page_viewer, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_page_viewer, 0, 0);
    lv_obj_set_style_pad_all(s_page_viewer, 0, 0);
    lv_obj_set_style_radius(s_page_viewer, 0, 0);
    lv_obj_clear_flag(s_page_viewer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_page_viewer, LV_OBJ_FLAG_HIDDEN);

    _build_page_gallery(s_page_gallery);
    _build_page_viewer(s_page_viewer);

    ESP_LOGI(TAG, "draw app opened, canvas buf %u bytes",
             (unsigned int)buf_size);
}
