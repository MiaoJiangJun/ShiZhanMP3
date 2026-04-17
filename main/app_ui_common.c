/**
 * @file app_ui_common.c
 * @brief 全局 UI 状态变量定义 + 功能开关桩函数（Feature Guard Stubs）
 *
 * ─────────────────────────────────────────────────────────────────
 * 【本文件的两大职责】
 *
 * 1. 全局变量实体定义
 *    app_ui_common.h 用 extern 声明这些变量，本文件提供它们的实体定义。
 *    只有一个 .c 文件可以定义（不加 extern），通常选公共 .c 文件：
 *      lv_obj_t *main_obj;      ← 主界面背景对象
 *      lv_obj_t *icon_in_obj;   ← 当前打开的应用容器
 *      int       icon_flag;     ← 当前应用编号（0=主界面）
 *      ...
 *
 * 2. Feature Guard 桩函数
 *    每个功能由 sdkconfig 中的 FEATURE_XXX_EN 宏控制：
 *      CONFIG_FEATURE_XXX_EN = 1 → 编译真正的 view_xxx.c
 *      CONFIG_FEATURE_XXX_EN = 0 → 编译此处的桩函数（空实现）
 *    桩函数调用 _show_disabled_page() 显示一个"功能未开启"提示页，
 *    确保用户点击图标后有反馈而非崩溃。
 *
 * 【为什么桩函数要放在这里而不是各 view_xxx.c？】
 *    当 FEATURE_XXX_EN=0 时，view_xxx.c 整个文件不参与编译。
 *    但 view_main.c 仍然调用了 view_xxx_show() 函数，链接器需要找到其符号。
 *    将桩函数集中在本文件，使用条件编译选择性地提供符号，解决链接问题。
 *
 * ─────────────────────────────────────────────────────────────────
 * @author Team
 * @date 2026-04-09
 */
#include "app_ui_common.h"
#include <time.h>  /* struct tm（供 wifi_ctrl_set_sntp_cb 桩函数使用）*/

/* ================================================================
 * 全局变量实体定义
 * 声明在 app_ui_common.h 中（extern），在此处提供唯一实体
 * ================================================================ */

/** 主界面根背景对象（view_main.c 创建，跨模块共享只读句柄）*/
lv_obj_t *main_obj;

/** 主界面欢迎语/时间标签（SNTP 就绪后被日期时间替换）*/
lv_obj_t *main_text_label;

/** 当前激活应用的全屏容器（进入应用时赋值，退出时置 NULL）*/
lv_obj_t *icon_in_obj;

/**
 * 当前进入的应用编号：
 *   0 = 主界面（无应用），1-8 = 各应用（对应主界面图标位置顺序）
 * 类型使用 int（而非 int32_t）是历史遗留，TODO: 后续统一为 int32_t
 */
int icon_flag;

/** 开机 Logo 图像控件（view_main_show 中 lv_obj_del 此对象）*/
lv_obj_t *lckfb_logo;

/* ================================================================
 * Feature Guard 通用桩实现
 *
 * 只有在至少一个功能被关闭时才编译这段代码（节省 Flash 空间）。
 * 条件：任意一个 FEATURE_XXX_EN 为 0
 * ================================================================ */
#if !FEATURE_ATTITUDE_EN || !FEATURE_MUSIC_EN || !FEATURE_SDCARD_EN || \
    !FEATURE_CAMERA_EN  || !FEATURE_WIFI_EN   || !FEATURE_BLUETOOTH_EN || \
    !FEATURE_NOVEL_EN

/**
 * @brief 用户按下"返回"按钮时，删除"功能未开启"提示页并回到主界面
 */
static void _disabled_back_cb(lv_event_t *e)
{
    (void)e;
    /* 删除提示页，icon_in_obj 置 NULL 标记回到主界面 */
    lv_obj_del(icon_in_obj);
    icon_flag = 0;  /* 重置为主界面状态 */
}

/**
 * @brief 创建"功能未开启"提示页（通用桩 UI）
 *
 * 当某功能宏为 0 时，用户点击对应图标会看到此页面而非崩溃。
 * 页面包含：居中的"功能未开启"文字 + 左上角返回按钮。
 *
 * @param flag_val 应用编号（1-8），用于设置 icon_flag 以跟踪导航状态
 */
static void _show_disabled_page(int flag_val)
{
    /* 设置全局应用标志，通知系统当前"进入了"某个应用（即使只是提示页）*/
    icon_flag = flag_val;

    /* 创建全屏覆盖层（浮层覆盖主界面） */
    icon_in_obj = lv_obj_create(lv_scr_act());
    lv_obj_set_size(icon_in_obj, 320, 240);   /* 与屏幕同尺寸 */
    lv_obj_set_pos(icon_in_obj, 0, 0);        /* 左上角对齐屏幕 */
    lv_obj_set_style_radius(icon_in_obj, 0, 0);        /* 直角（无圆角）*/
    lv_obj_set_style_border_width(icon_in_obj, 0, 0);  /* 无边框 */
    lv_obj_set_style_pad_all(icon_in_obj, 0, 0);       /* 无内边距 */

    /* 左上角返回按钮（60×30 px） */
    lv_obj_t *btn_back = lv_btn_create(icon_in_obj);
    lv_obj_set_size(btn_back, 60, 30);
    lv_obj_align(btn_back, LV_ALIGN_TOP_LEFT, 5, 5);
    lv_obj_add_event_cb(btn_back, _disabled_back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, "返回");
    lv_obj_center(lbl_back);  /* 标签居中于按钮 */

    /* 居中提示文字（使用中文字体） */
    lv_obj_t *label = lv_label_create(icon_in_obj);
    lv_obj_set_style_text_font(label, &font_alipuhui20, 0);
    lv_label_set_text(label, "功能未开启");
    lv_obj_center(label);  /* 标签居中于父容器（即屏幕中央）*/
}
#endif

/* ================================================================
 * 各功能关闭时的桩函数
 * 每个 #if !FEATURE_XXX_EN 块提供该功能关闭时的"空实现"
 * ================================================================ */

/* ---- 姿态传感器 ---- */
#if !FEATURE_ATTITUDE_EN
/** 姿态功能关闭时的占位函数：显示"功能未开启"页面 */
void view_attitude_show(lv_event_t *e) { (void)e; _show_disabled_page(1); }
#endif

/* ---- 音乐播放器 ---- */
#if !FEATURE_MUSIC_EN
/** 音乐功能关闭时：显示"功能未开启"页面 */
void view_music_show(lv_event_t *e)    { (void)e; _show_disabled_page(2); }

/*
 * AI 语音控制接口桩函数（音乐关闭时提供空实现）
 * 这些函数在 app_ui.h 中声明，由语音识别模块调用。
 * 当 FEATURE_MUSIC_EN=0 时，编译器看不到 view_music.c 中的真正实现，
 * 链接器需要在此找到这些符号，否则链接失败。
 */
void ai_gui_in(void)        {}
void ai_gui_out(void)       {}
void ai_play(void)          {}
void ai_pause(void)         {}
void ai_resume(void)        {}
void ai_prev_music(void)    {}
void ai_next_music(void)    {}
void ai_volume_up(void)     {}
void ai_volume_down(void)   {}
/* 注意：ai_open_icon1~8 和 ai_tuichu 定义在 view_main.c，始终编译，无需桩 */
#endif

/* ---- SD 卡文件浏览 ---- */
#if !FEATURE_SDCARD_EN
void view_sdcard_show(lv_event_t *e)   { (void)e; _show_disabled_page(3); }
#endif

/* ---- 摄像头 ---- */
#if !FEATURE_CAMERA_EN
void view_camera_show(lv_event_t *e)   { (void)e; _show_disabled_page(4); }
#endif

/* ---- WiFi 设置 ---- */
#if !FEATURE_WIFI_EN
void view_wifi_show(lv_event_t *e)     { (void)e; _show_disabled_page(5); }
/**
 * WiFi ctrl 的 SNTP 回调注册接口桩函数。
 * 当 FEATURE_WIFI_EN=0 时，wifi_ctrl.c 不编译，但 view_main.c 中仍有：
 *   #if FEATURE_WIFI_EN
 *     wifi_ctrl_set_sntp_cb(...)
 *   #endif
 * 这一段被条件编译保护，所以此桩在 WiFi 关闭时不需要——
 * 但历史上曾不加保护，保留此桩以防万一 view_main.c 忘记加 #if。
 */
void wifi_ctrl_set_sntp_cb(void (*cb)(struct tm *ti)) { (void)cb; }
#endif

/* ---- 蓝牙设置 ---- */
#if !FEATURE_BLUETOOTH_EN
void view_bluetooth_show(lv_event_t *e) { (void)e; _show_disabled_page(6); }
#endif

/* ---- 小说阅读器 ---- */
#if !FEATURE_NOVEL_EN
void view_novel_show(lv_event_t *e)    { (void)e; _show_disabled_page(7); }
#endif

