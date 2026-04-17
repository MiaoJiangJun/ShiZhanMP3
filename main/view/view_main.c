/**
 * @file view_main.c
 * @brief 主界面实现：双页 TileView 图标网格 + 状态栏 + SNTP 时间显示
 *
 * ─────────────────────────────────────────────────────────────────
 * 【界面布局（320×240 px 屏幕）】
 *
 *   ┌────────────────────────────────────────┐  row 0
 *   │  欢迎语/时间日期         🔵 📶         │  h=38px（状态栏）
 *   ├────────────────────────────────────────┤  y=38
 *   │                                        │
 *   │  [姿态] [音乐] [SD卡]                  │  y=50（row1）图标 80×80
 *   │                                        │
 *   │  [摄像] [WiFi] [蓝牙]                  │  y=147（row2）
 *   │                                        │
 *   │                                        │  TileView h=192
 *   ├────────────────────────────────────────┤  y=230
 *   │             ⚪ ⚫                        │  h=10px（页面指示点）
 *   └────────────────────────────────────────┘  y=240
 *
 *   第 1 页（向右滑）：[小说] [画图] ...（占位图标）
 *
 * ─────────────────────────────────────────────────────────────────
 * 【SNTP 时间同步流程】
 *   1. view_main_show() 注册 s_on_sntp_ready 回调到 wifi_ctrl
 *   2. 用户打开 WiFi 设置连接网络后，wifi_ctrl 完成 SNTP 同步
 *   3. wifi_ctrl 在 sntp_task 中调用回调（非 LVGL 上下文）
 *   4. s_on_sntp_ready() 内部通过 lvgl_port_lock 切换到 LVGL 上下文
 *   5. 删除欢迎语标签，创建日期/时间标签，并启动 1 秒更新定时器
 *
 * ─────────────────────────────────────────────────────────────────
 * 【AI 语音接口实现】
 *   ai_open_iconN() / ai_tuichu() 定义在本文件底部，
 *   因为这些函数需要直接调用 view_xxx_show() 并访问 icon_in_obj / icon_flag。
 *
 * @author Team
 * @date 2026-04-09
 */
#include "view_main.h"
#include "app_ui_common.h"     /* icon_in_obj, icon_flag, main_obj 等全局 UI 状态 */
#include "view_attitude.h"     /* view_attitude_show() - 姿态传感器应用入口 */
#include "view_music.h"        /* view_music_show() - 音乐播放器入口 */
#include "view_sdcard.h"       /* view_sdcard_show() - SD 卡文件浏览入口 */
#include "view_camera.h"       /* view_camera_show() - 摄像头入口 */
#include "view_wifi.h"         /* view_wifi_show() - WiFi 设置入口 */
#include "view_bluetooth.h"    /* view_bluetooth_show() - 蓝牙设置入口 */
#include "view_novel.h"        /* view_novel_show() - 小说阅读器入口 */
#include "view_draw.h"         /* view_draw_show() - 画图应用入口 */
#if FEATURE_WIFI_EN
#include "ctrl/wifi_ctrl.h"    /* wifi_ctrl_set_sntp_cb() - 注册 SNTP 就绪回调 */
#endif
#include <time.h>              /* time_t, struct tm, localtime_r() */

/** 日志 TAG */
static const char *TAG = "view_main";

/* ================================================================
 * 时间/日期显示控件（SNTP 就绪后动态创建）
 *
 * 这两个控件在 view_main_show() 时不创建，而是等 WiFi 连接 + SNTP
 * 同步完成后才由回调函数创建。在此之前，s_date_label 和 s_time_label
 * 均为 NULL，s_time_timer 也为 NULL。
 * ================================================================ */
static lv_obj_t  *s_date_label     = NULL;  /**< 日期标签："2026年04月17日" */
static lv_obj_t  *s_time_label     = NULL;  /**< 时间标签："14:30:05" */
static lv_timer_t *s_time_timer    = NULL;  /**< 1 秒周期定时器，驱动时间更新 */

/* ================================================================
 * TileView 翻页相关控件
 *
 * lv_tileview 是 LVGL 内置的多页容器，支持触摸滑动翻页。
 * 每个 tile 是一个独立的"页面"容器，图标创建在对应 tile 上。
 * ================================================================ */
static lv_obj_t  *s_tileview       = NULL;          /**< TileView 根容器 */
static lv_obj_t  *s_tile[2]        = {NULL, NULL};  /**< tile[0]=第0页, tile[1]=第1页 */
static lv_obj_t  *s_dot[2]         = {NULL, NULL};  /**< 底部页面指示圆点 */

/* ================================================================
 * 时钟定时器回调（每 1 秒触发一次）
 * ================================================================ */

/**
 * @brief LVGL 定时器回调：刷新屏幕上的时间/日期标签
 *
 * 此函数由 LVGL 定时器框架在 LVGL 任务上下文中调用，
 * 无需加锁（已在 LVGL 上下文中）。
 *
 * 【time() + localtime_r() 说明】
 *   time(&now)      : 获取 Unix 时间戳（UTC 秒数，自 1970-01-01 起）
 *   localtime_r()   : 将 Unix 时间转换为本地时区的 struct tm
 *   localtime_r 是线程安全版本（相比 localtime），通过调用者提供缓冲 ti
 *
 * 【时区配置】
 *   时区通过 wifi_ctrl.c 中的 setenv("TZ", "CST-8", 1); tzset(); 设置。
 *   在 SNTP 同步前调用此函数会显示 00:00:00（Unix 纪元，不正确），
 *   但此函数只在 SNTP 就绪后才被 s_on_sntp_ready() 创建，所以没问题。
 *
 * @param timer LVGL 定时器句柄（未使用，加 (void) 消除警告）
 */
static void s_time_update_cb(lv_timer_t *timer)
{
    (void)timer;  /* 未使用参数，消除编译警告 */
    time_t     now;
    struct tm  ti;
    time(&now);
    localtime_r(&now, &ti);  /* 线程安全地转换为本地时间 */

    /* 更新时间标签（格式：HH:MM:SS） */
    if (s_time_label) {
        lv_label_set_text_fmt(s_time_label, "%02d:%02d:%02d",
                              ti.tm_hour, ti.tm_min, ti.tm_sec);
    }
    /* 更新日期标签（格式：YYYY年MM月DD日）*/
    if (s_date_label) {
        lv_label_set_text_fmt(s_date_label, "%d年%02d月%02d日",
                              ti.tm_year + 1900,  /* tm_year 从 1900 年算起，需加 1900 */
                              ti.tm_mon + 1,      /* tm_mon 从 0 算起（0=1月），需加 1 */
                              ti.tm_mday);
    }
}

/* ================================================================
 * SNTP 就绪回调（非 LVGL 上下文，需手动加锁）
 * ================================================================ */

/**
 * @brief SNTP 时间同步完成后的回调（由 wifi_ctrl 的 sntp_task 触发）
 *
 * 【调用时机与线程安全】
 *   此函数在 wifi_ctrl.c 内部的 sntp_task（FreeRTOS 任务）中被调用，
 *   不在 LVGL 任务上下文中，因此必须手动调用 lvgl_port_lock/unlock。
 *
 * 执行流程：
 *   1. lvgl_port_lock(0)  —— 获取 LVGL 互斥锁
 *   2. 删除欢迎语标签（main_text_label）
 *   3. 创建 s_date_label（日期）和 s_time_label（时间）
 *   4. 创建 s_time_timer（1 秒周期，调用 s_time_update_cb）
 *   5. lvgl_port_unlock() —— 释放锁
 *
 * @param ti 指向已同步完成的本地时间结构（由 localtime_r 填充）
 */
static void s_on_sntp_ready(struct tm *ti)
{
    lvgl_port_lock(0);  /* 进入 LVGL 互斥区 */

    /* 删除欢迎语标签，避免与日期标签在同位置重叠 */
    if (main_text_label) {
        lv_obj_del(main_text_label);
        main_text_label = NULL;  /* 清零防止悬空指针 */
    }

    /* 创建日期标签，挂载到主界面背景对象 */
    s_date_label = lv_label_create(main_obj);
    lv_obj_set_style_text_font(s_date_label, &font_alipuhui20, 0);  /* 中文字体 20px */
    lv_obj_set_style_text_color(s_date_label, lv_color_hex(0xffffff), 0);  /* 白色 */
    lv_label_set_text_fmt(s_date_label, "%d年%02d月%02d日",
                          ti->tm_year + 1900, ti->tm_mon + 1, ti->tm_mday);
    lv_obj_align(s_date_label, LV_ALIGN_TOP_LEFT, 10, 5);  /* 左上角偏移 */

    /* 创建时间标签，紧靠日期标签右侧 */
    s_time_label = lv_label_create(main_obj);
    lv_obj_set_style_text_font(s_time_label, &font_alipuhui20, 0);
    lv_obj_set_style_text_color(s_time_label, lv_color_hex(0xffffff), 0);
    lv_label_set_text_fmt(s_time_label, "%02d:%02d:%02d",
                          ti->tm_hour, ti->tm_min, ti->tm_sec);
    /* LV_ALIGN_OUT_RIGHT_MID：与 s_date_label 右侧中点对齐，水平偏移 10 px */
    lv_obj_align_to(s_time_label, s_date_label, LV_ALIGN_OUT_RIGHT_MID, 10, 0);

    /* 启动 1 秒定时器持续更新时间 */
    s_time_timer = lv_timer_create(s_time_update_cb, 1000, NULL);

    lvgl_port_unlock();
    ESP_LOGI(TAG, "SNTP ready, date/time labels created");
}

/* ================================================================
 * TileView 切页回调（更新页面指示点颜色）
 * ================================================================ */

/**
 * @brief TileView 页面切换时更新底部指示点的颜色
 *
 * LVGL TileView 在滑动切换页面时触发 LV_EVENT_VALUE_CHANGED 事件。
 * 此回调：
 *   - 获取当前活跃 tile（lv_tileview_get_tile_act）
 *   - 将对应圆点设为白色，其余置灰
 *
 * @param e LVGL 事件（事件目标为 s_tileview）
 */
static void s_tileview_change_cb(lv_event_t *e)
{
    lv_obj_t *tv   = lv_event_get_target(e);          /* 获取 TileView 对象 */
    lv_obj_t *tile = lv_tileview_get_tile_act(tv);    /* 当前活跃页 */
    for (int i = 0; i < 2; i++) {
        /* 当前页对应的圆点设为白色（激活），其余设为深灰（非激活）*/
        lv_color_t c = (tile == s_tile[i]) ? lv_color_hex(0xffffff)
                                           : lv_color_hex(0x888888);
        lv_obj_set_style_bg_color(s_dot[i], c, 0);
    }
}

/* ================================================================
 * 主界面构建函数（公共入口）
 * ================================================================ */
void view_main_show(void)
{
#if FEATURE_WIFI_EN
    /* 向 wifi_ctrl 注册 SNTP 就绪回调。
     * 此回调在 WiFi 成功连接并 SNTP 同步后被调用（非 LVGL 上下文）。
     * 必须在 view_main_show() 中注册（而非 view_wifi_show() 中），
     * 因为 SNTP 可能在用户已经退出 WiFi 设置界面后才完成同步，
     * 届时需要更新的是主界面的时间标签，而非 WiFi 设置界面。 */
    wifi_ctrl_set_sntp_cb(s_on_sntp_ready);
#endif

    lvgl_port_lock(0);  /* 进入 LVGL 互斥区，下方所有 LVGL 操作受保护 */

    /* ---- 删除开机 Logo，设置屏幕黑色背景 ---- */
    lv_obj_del(lckfb_logo);   /* lckfb_logo 由 view_boot.c 创建，在此统一销毁 */
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0x000000), 0);

    /* ---- 创建主背景容器（渐变矩形，覆盖整个屏幕）---- */
    /* lv_style_t 对象使用 static，避免每次调用此函数重复分配
     * 注意：static 意味着样式只被初始化一次，如果多次调用 view_main_show()
     * 会因重复 lv_style_init() 导致样式属性重置。当前架构不存在重复调用。 */
    static lv_style_t s_bg_style;
    lv_style_init(&s_bg_style);
    lv_style_set_radius(&s_bg_style, 10);                             /* 轻微圆角 */
    lv_style_set_bg_opa(&s_bg_style, LV_OPA_COVER);                  /* 完全不透明 */
    lv_style_set_bg_color(&s_bg_style, lv_color_hex(0x00BFFF));      /* 渐变起始色：天蓝 */
    lv_style_set_bg_grad_color(&s_bg_style, lv_color_hex(0x00BF00)); /* 渐变结束色：草绿 */
    lv_style_set_bg_grad_dir(&s_bg_style, LV_GRAD_DIR_VER);          /* 垂直方向渐变 */
    lv_style_set_border_width(&s_bg_style, 0);                       /* 无边框 */
    lv_style_set_pad_all(&s_bg_style, 0);                             /* 无内边距 */
    lv_style_set_width(&s_bg_style, 320);                             /* 与屏幕等宽 */
    lv_style_set_height(&s_bg_style, 240);                            /* 与屏幕等高 */

    main_obj = lv_obj_create(lv_scr_act());  /* 创建背景对象，挂到活跃屏幕 */
    lv_obj_add_style(main_obj, &s_bg_style, 0);  /* 应用渐变样式 */

    /* ---- 状态栏：右上角蓝牙/WiFi 图标 ---- */
    lv_obj_t *sym_label = lv_label_create(main_obj);
    lv_obj_set_style_text_font(sym_label, &lv_font_montserrat_20, 0);  /* LVGL 内置英文字体 */
    lv_obj_set_style_text_color(sym_label, lv_color_hex(0xffffff), 0);
    /* LV_SYMBOL_BLUETOOTH 和 LV_SYMBOL_WIFI 是 LVGL 内置符号字符串（UTF-8 编码）*/
    lv_label_set_text(sym_label, LV_SYMBOL_BLUETOOTH " " LV_SYMBOL_WIFI);
    lv_obj_align_to(sym_label, main_obj, LV_ALIGN_TOP_RIGHT, -10, 10);

    /* ---- 欢迎语标签（SNTP 就绪后会被 s_on_sntp_ready 删除并替换）---- */
    main_text_label = lv_label_create(main_obj);
    lv_obj_set_style_text_font(main_text_label, &font_alipuhui20, 0);
    /* LV_LABEL_LONG_SCROLL_CIRCULAR：文字超出宽度时自动滚动循环显示 */
    lv_label_set_long_mode(main_text_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(main_text_label, 280);  /* 留出右侧 40px 给图标 */
    lv_label_set_text(main_text_label, "欢迎使用立创实战派开发板");
    lv_obj_align_to(main_text_label, main_obj, LV_ALIGN_TOP_LEFT, 8, 5);

    /* ---- 图标按钮公共样式（所有图标共享此样式，减少内存） ---- */
    static lv_style_t s_btn_style;
    lv_style_init(&s_btn_style);
    lv_style_set_radius(&s_btn_style, 16);              /* 圆角按钮（近似方形圆角）*/
    lv_style_set_bg_opa(&s_btn_style, LV_OPA_COVER);   /* 完全不透明 */
    lv_style_set_text_color(&s_btn_style, lv_color_hex(0xffffff));  /* 白色文字 */
    lv_style_set_border_width(&s_btn_style, 0);         /* 无边框 */
    lv_style_set_pad_all(&s_btn_style, 5);              /* 5px 内边距（图标与边缘间距）*/
    lv_style_set_width(&s_btn_style, 80);               /* 80px 正方形图标按钮 */
    lv_style_set_height(&s_btn_style, 80);

    /* ================================================================
     * TileView 翻页容器配置
     *
     * 布局说明：
     *   - TileView 起始 y=38（状态栏高度），高度=192
     *   - 192 = 240(屏幕高) - 38(状态栏) - 10(底部留白)
     *   - 图标第一行 y=12（相对于 tile），第二行 y=109
     *     对应绝对坐标：38+12=50，38+109=147
     *
     * lv_tileview 内部使用 lv_obj_t 的滚动机制，设置
     * LV_DIR_HOR 后只允许水平方向滑动翻页。
     * ================================================================ */
    s_tileview = lv_tileview_create(main_obj);
    lv_obj_set_size(s_tileview, 320, 192);
    lv_obj_set_pos(s_tileview, 0, 38);                                /* 状态栏下方 */
    lv_obj_set_style_bg_opa(s_tileview, LV_OPA_TRANSP, 0);           /* 透明背景（显示渐变）*/
    lv_obj_set_style_border_width(s_tileview, 0, 0);
    lv_obj_set_style_pad_all(s_tileview, 0, 0);
    lv_obj_set_scrollbar_mode(s_tileview, LV_SCROLLBAR_MODE_OFF);    /* 不显示滚动条 */
    lv_obj_set_scroll_dir(s_tileview, LV_DIR_HOR);                   /* 仅允许水平滑动 */
    /* 注册翻页回调，用于更新底部指示点颜色 */
    lv_obj_add_event_cb(s_tileview, s_tileview_change_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* 第 0 页（可向右滑到第 1 页，LV_DIR_HOR 表示本页支持水平滑动）*/
    s_tile[0] = lv_tileview_add_tile(s_tileview, 0, 0, LV_DIR_HOR);
    lv_obj_set_style_bg_opa(s_tile[0], LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(s_tile[0], 0, 0);

    /* 第 1 页（可向左滑回第 0 页）*/
    s_tile[1] = lv_tileview_add_tile(s_tileview, 1, 0, LV_DIR_HOR);
    lv_obj_set_style_bg_opa(s_tile[1], LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(s_tile[1], 0, 0);

    /* ================================================================
     * 第 0 页图标（6 个应用，两行三列布局）
     * 位置说明（相对于 tile 容器）：
     *   列0: x=15,  列1: x=120, 列2: x=225
     *   行1: y=12,  行2: y=109
     *   间距 = (320 - 3×80) / 4 ≈ 20px（两端各约 15px，中间约 20px）
     * ================================================================ */

    /* 图标1: 姿态传感器（绿色，电子流体仿真）*/
    lv_obj_t *icon1 = lv_btn_create(s_tile[0]);
    lv_obj_add_style(icon1, &s_btn_style, 0);
    lv_obj_set_style_bg_color(icon1, lv_color_hex(0x30a830), 0);  /* 深绿色 */
    lv_obj_set_pos(icon1, 15, 12);
    /* 按钮点击事件：传入 e（LVGL 事件指针），view_attitude_show 直接作为回调 */
    lv_obj_add_event_cb(icon1, view_attitude_show, LV_EVENT_CLICKED, NULL);
    lv_obj_t *img1 = lv_img_create(icon1);
    LV_IMG_DECLARE(img_att_icon);              /* 声明外部图像资源（assets/ 目录）*/
    lv_img_set_src(img1, &img_att_icon);       /* 设置图标图片 */
    lv_obj_align(img1, LV_ALIGN_CENTER, 0, 0); /* 图标居中 */

    /* 图标2: 音乐播放器（橙色）*/
    lv_obj_t *icon2 = lv_btn_create(s_tile[0]);
    lv_obj_add_style(icon2, &s_btn_style, 0);
    lv_obj_set_style_bg_color(icon2, lv_color_hex(0xf87c30), 0);  /* 橙色 */
    lv_obj_set_pos(icon2, 120, 12);
    lv_obj_add_event_cb(icon2, view_music_show, LV_EVENT_CLICKED, NULL);
    lv_obj_t *img2 = lv_img_create(icon2);
    LV_IMG_DECLARE(img_music_icon);
    lv_img_set_src(img2, &img_music_icon);
    lv_obj_align(img2, LV_ALIGN_CENTER, 0, 0);

    /* 图标3: SD 卡文件浏览（深青色）*/
    lv_obj_t *icon3 = lv_btn_create(s_tile[0]);
    lv_obj_add_style(icon3, &s_btn_style, 0);
    lv_obj_set_style_bg_color(icon3, lv_color_hex(0x008b8b), 0);  /* 亚克力青 */
    lv_obj_set_pos(icon3, 225, 12);
    lv_obj_add_event_cb(icon3, view_sdcard_show, LV_EVENT_CLICKED, NULL);
    lv_obj_t *img3 = lv_img_create(icon3);
    LV_IMG_DECLARE(img_sd_icon);
    lv_img_set_src(img3, &img_sd_icon);
    lv_obj_align(img3, LV_ALIGN_CENTER, 0, 0);

    /* 图标4: 摄像头（金黄色）*/
    lv_obj_t *icon4 = lv_btn_create(s_tile[0]);
    lv_obj_add_style(icon4, &s_btn_style, 0);
    lv_obj_set_style_bg_color(icon4, lv_color_hex(0xd8b010), 0);  /* 金黄色 */
    lv_obj_set_pos(icon4, 15, 109);
    lv_obj_add_event_cb(icon4, view_camera_show, LV_EVENT_CLICKED, NULL);
    lv_obj_t *img4 = lv_img_create(icon4);
    LV_IMG_DECLARE(img_camera_icon);
    lv_img_set_src(img4, &img_camera_icon);
    lv_obj_align(img4, LV_ALIGN_CENTER, 0, 0);

    /* 图标5: WiFi 设置（红色）*/
    lv_obj_t *icon5 = lv_btn_create(s_tile[0]);
    lv_obj_add_style(icon5, &s_btn_style, 0);
    lv_obj_set_style_bg_color(icon5, lv_color_hex(0xcd5c5c), 0);  /* 印度红 */
    lv_obj_set_pos(icon5, 120, 109);
    lv_obj_add_event_cb(icon5, view_wifi_show, LV_EVENT_CLICKED, NULL);
    lv_obj_t *img5 = lv_img_create(icon5);
    LV_IMG_DECLARE(img_wifiset_icon);
    lv_img_set_src(img5, &img_wifiset_icon);
    lv_obj_align(img5, LV_ALIGN_CENTER, 0, 0);

    /* 图标6: 蓝牙设置（紫色）*/
    lv_obj_t *icon6 = lv_btn_create(s_tile[0]);
    lv_obj_add_style(icon6, &s_btn_style, 0);
    lv_obj_set_style_bg_color(icon6, lv_color_hex(0xb87fa8), 0);  /* 梅紫色 */
    lv_obj_set_pos(icon6, 225, 109);
    lv_obj_add_event_cb(icon6, view_bluetooth_show, LV_EVENT_CLICKED, NULL);
    lv_obj_t *img6 = lv_img_create(icon6);
    LV_IMG_DECLARE(img_btset_icon);
    lv_img_set_src(img6, &img_btset_icon);
    lv_obj_align(img6, LV_ALIGN_CENTER, 0, 0);

    /* ================================================================
     * 第 1 页图标（扩展应用，使用文字标签替代图标图片）
     * ================================================================ */

    /* 图标7: 小说阅读器（紫蓝色，以文字"小说"代替图片图标）
     * TODO: 待 img_novel_icon.c 资源文件生成后替换为 LV_IMG_DECLARE */
    lv_obj_t *icon7 = lv_btn_create(s_tile[1]);
    lv_obj_add_style(icon7, &s_btn_style, 0);
    lv_obj_set_style_bg_color(icon7, lv_color_hex(0x7B68EE), 0);  /* 中石板蓝 */
    lv_obj_set_pos(icon7, 15, 12);
    lv_obj_add_event_cb(icon7, view_novel_show, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl7 = lv_label_create(icon7);
    lv_obj_set_style_text_font(lbl7, &font_alipuhui20, 0);
    lv_label_set_text(lbl7, "小说");
    lv_obj_align(lbl7, LV_ALIGN_CENTER, 0, 0);

    /* 图标8: 画图（深蓝色）*/
    lv_obj_t *icon8 = lv_btn_create(s_tile[1]);
    lv_obj_add_style(icon8, &s_btn_style, 0);
    lv_obj_set_style_bg_color(icon8, lv_color_hex(0x4169E1), 0);  /* 皇家蓝 */
    lv_obj_set_pos(icon8, 120, 12);
    lv_obj_add_event_cb(icon8, view_draw_show, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl8 = lv_label_create(icon8);
    lv_obj_set_style_text_font(lbl8, &font_alipuhui20, 0);
    lv_label_set_text(lbl8, "画图");
    lv_obj_align(lbl8, LV_ALIGN_CENTER, 0, 0);

    /* ================================================================
     * 页面指示点（2 个 8×8 圆点，底部居中）
     *
     * 布局计算：
     *   2 个圆点 + 1 间距 = 8+6+8 = 22 px
     *   起始 x = (320 - 22) / 2 = 149
     *   第 0 个圆点 x=149，第 1 个 x=149+14=163
     *   圆点 y=232（屏幕底部留 8px）
     * ================================================================ */
    for (int i = 0; i < 2; i++) {
        s_dot[i] = lv_obj_create(main_obj);
        lv_obj_set_size(s_dot[i], 8, 8);                          /* 8×8 px 正方形 */
        lv_obj_set_style_radius(s_dot[i], LV_RADIUS_CIRCLE, 0);   /* 变成正圆 */
        lv_obj_set_style_border_width(s_dot[i], 0, 0);            /* 无边框 */
        lv_obj_set_style_bg_opa(s_dot[i], LV_OPA_COVER, 0);       /* 完全不透明 */
        lv_obj_set_pos(s_dot[i], 149 + i * 14, 232);              /* 水平均布 */
        /* 第 0 个（当前页）为白色，其余为深灰色 */
        lv_obj_set_style_bg_color(s_dot[i],
            (i == 0) ? lv_color_hex(0xffffff) : lv_color_hex(0x888888), 0);
    }

    lvgl_port_unlock();  /* 释放 LVGL 互斥锁，渲染任务继续刷新屏幕 */
}

/* ================================================================
 * AI 语音控制接口实现
 *
 * 这些函数是 app_ui.h 中声明的 ai_open_iconN() 系列的真正实现。
 * 每个函数直接调用对应的 view_xxx_show(NULL)，传 NULL 因为不是
 * 来自 LVGL 事件（没有 lv_event_t 对象）。
 *
 * 为什么定义在 view_main.c 而非各自的 view_xxx.c？
 *   1. ai_tuichu() 需要访问 icon_in_obj 和 icon_flag，这些是主界面状态
 *   2. 将入口集中在主界面文件，体现主界面是应用调度中心的职责
 *   3. 无论 FEATURE_XXX_EN 是否为 0，ai_open_iconN() 都有实现
 *      （当功能关闭时，view_xxx_show() 调用的是 app_ui_common.c 的桩函数）
 * ================================================================ */

/** AI 语音：打开应用 1（姿态传感器）*/
void ai_open_icon1(void) { view_attitude_show(NULL);  }
/** AI 语音：打开应用 2（音乐播放器）*/
void ai_open_icon2(void) { view_music_show(NULL);     }
/** AI 语音：打开应用 3（SD 卡文件浏览）*/
void ai_open_icon3(void) { view_sdcard_show(NULL);    }
/** AI 语音：打开应用 4（摄像头）*/
void ai_open_icon4(void) { view_camera_show(NULL);    }
/** AI 语音：打开应用 5（WiFi 设置）*/
void ai_open_icon5(void) { view_wifi_show(NULL);      }
/** AI 语音：打开应用 6（蓝牙设置）*/
void ai_open_icon6(void) { view_bluetooth_show(NULL); }
/** AI 语音：打开应用 7（小说阅读器）*/
void ai_open_icon7(void) { view_novel_show(NULL);     }
/** AI 语音：打开应用 8（画图）*/
void ai_open_icon8(void) { view_draw_show(NULL);      }

/**
 * @brief AI 语音控制：退出当前应用，返回主界面
 *
 * 等同于用户手动点击了当前应用的"返回"按钮。
 * 通过检查 icon_flag 确认当前是否有应用处于激活状态，
 * 然后删除 icon_in_obj（即当前应用的全屏容器）。
 *
 * 【并发安全】
 *   此函数由 AI 语音识别任务调用（非 LVGL 上下文），
 *   但操作 LVGL 对象（lv_obj_del）必须在 LVGL 上下文中进行。
 *   TODO: 重构时应通过 lv_async_call() 将此操作转移到 LVGL 上下文。
 */
void ai_tuichu(void)
{
    if (icon_flag != 0 && icon_in_obj) {
        lv_obj_del(icon_in_obj);  /* 删除当前应用的全屏容器（递归删除所有子对象）*/
        icon_in_obj = NULL;       /* 防止悬空指针 */
        icon_flag   = 0;          /* 重置到主界面状态 */
    }
}

/** AI 语音：进入某应用（预留接口，当前未实现具体逻辑）*/
void ai_gui_in(void)  { /* 预留 */ }
/** AI 语音：退出当前视图（ai_tuichu 的别名接口，当前预留）*/
void ai_gui_out(void) { /* 预留 */ }
