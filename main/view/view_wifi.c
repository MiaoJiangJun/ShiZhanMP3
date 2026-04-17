/**
 * @file view_wifi.c
 * @brief WiFi 设置三页式向导 LVGL 实现
 *
 * ─────────────────────────────────────────────────────────────────
 * 【页面跳转流程】
 *
 *   view_wifi_show → 已连接? → 显示"已连接"标签（2s后lv_obj_del_delayed）
 *                  → 未连接 → 扫描页（s_scan_page）骨架 + wifi_ctrl_scan_start
 *                              ↓ s_on_scan_done（RTOS任务上下文，需加锁）
 *                  → 显示 AP 列表（lv_list）
 *                              ↓ 用户点击 AP → s_list_btn_cb
 *                  → 密码输入页（s_pass_page）
 *                              ↓ 点击 OK → s_btn_connect_cb
 *                  → 连接中页（s_conn_page）+ wifi_ctrl_connect（后台任务）
 *                              ↓ s_on_connect_result（RTOS任务上下文，需加锁）
 *                  → 成功：文字提示 → 1s → 关闭所有页面，退出模块
 *                  → 失败：文字提示 → 1s → 关闭 s_conn_page，回到扫描页
 *
 * 【roller 密码输入设计】
 *   数字/小写字母/大写字母三个 lv_roller，无限循环（LV_ROLLER_MODE_INFINITE）。
 *   每个 roller 旁有一个"√"按钮，点击后将 roller 当前选中字符追加到密码框。
 *   roller 使用自定义渐隐遮罩（s_mask_event_cb），使上下两端半透明淡出，
 *   视觉效果类似 iOS 滚轮选择器。
 *
 * 【线程安全】
 *   s_on_scan_done 和 s_on_connect_result 均在 wifi_ctrl 的 RTOS 任务中
 *   被回调，需要手动 lvgl_port_lock(0) 后才能操作 LVGL 控件。
 *   两者都使用了 vTaskDelay，原因：需要等待 LVGL 完成当前帧渲染后再删除对象，
 *   否则可能出现渲染中途对象被删除的竞争。
 *
 * ─────────────────────────────────────────────────────────────────
 * @author Team
 * @date 2026-04-09
 */
#include "view_wifi.h"
#include "app_ui_common.h"
#include "ctrl/wifi_ctrl.h"
#include <string.h>

static const char *TAG = "view_wifi";

/* ---------- 界面内 LVGL 对象句柄 ----------
 * 三页对象的生命周期相互独立，各页创建时赋值，销毁时清 NULL。
 * s_scan_page 作为整个模块的根容器（icon_in_obj），模块退出时最后删除。
 * ---------- */
static lv_obj_t *s_scan_page;    /**< 扫描页（AP 列表，标题栏）*/
static lv_obj_t *s_pass_page;    /**< 密码输入页（roller + textarea）*/
static lv_obj_t *s_conn_page;    /**< 连接中提示页（全屏白底+状态文字）*/
static lv_obj_t *s_label_status; /**< 标题栏 "扫描中..." / "N WLAN" 标签 */
static lv_obj_t *s_wifi_list;    /**< AP 列表（lv_list，扫描完成后创建）*/
static lv_obj_t *s_label_conn;   /**< 连接结果标签（"连接中.." / "成功" / "失败"）*/

/* 密码输入控件 */
static lv_obj_t *s_ta_pass;      /**< 密码文本框（单行，非隐藏模式，便于调试）*/
static lv_obj_t *s_roller_num;   /**< 数字 roller（0-9，无限循环）*/
static lv_obj_t *s_roller_low;   /**< 小写字母 roller（a-z，无限循环）*/
static lv_obj_t *s_roller_up;    /**< 大写字母 roller（A-Z，无限循环）*/
static lv_obj_t *s_label_ap_name;/**< 密码页顶部 AP 名称标签 */

/**
 * 当前选中的 AP SSID（在 s_list_btn_cb 中写入，s_btn_connect_cb 中读取）。
 * WiFi SSID 最长 32 字节 + '\0' = 33 字节（IEEE 802.11 规定）。
 */
static char s_selected_ssid[33] = {0};

/* ------------------------------------------------------------------ */
/* roller 渐隐遮罩效果                                                 */
/* ------------------------------------------------------------------ */

/**
 * @brief 为 lv_roller 添加顶部/底部渐隐效果的事件回调
 *
 * 原理：利用 LVGL 绘制遮罩（lv_draw_mask_fade）在 roller 控件的顶部和底部
 * 叠加透明度梯度，模拟 iOS 风格的"滚轮消失"效果。
 *
 * 事件处理顺序：
 *   LV_EVENT_COVER_CHECK   → 告诉 LVGL：此控件使用了遮罩，不可跳过绘制
 *   LV_EVENT_DRAW_MAIN_BEGIN → 在控件绘制开始前，向渲染管线注册两个渐隐遮罩：
 *       top_mask:  roller 顶部区域，从 TRANSP（完全透明）渐变到 COVER（完全不透明）
 *       bot_mask:  roller 底部区域，从 COVER（完全不透明）渐变到 TRANSP（完全透明）
 *       遮罩 y 范围基于当前字体行高计算，使中间一行（选中行）始终完全不透明。
 *   LV_EVENT_DRAW_POST_END → 绘制全部完成后，移除并释放两个遮罩，避免内存泄漏
 *
 * 内存管理：
 *   使用 lv_mem_buf_get 从 LVGL 固定内存池（而非系统堆）分配参数结构体，
 *   配合 lv_mem_buf_release 归还。这样做比 heap_caps_malloc 更快且不碎片化。
 *
 * 注意：s_mask_top_id / s_mask_bottom_id 声明为 static，因为在
 * DRAW_MAIN_BEGIN 中添加遮罩，在 DRAW_POST_END 中才释放，跨两次事件调用。
 */
static void s_mask_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *obj        = lv_event_get_target(e);

    /* 遮罩 ID：-1 表示未注册；在 DRAW_MAIN_BEGIN 写入，DRAW_POST_END 清除 */
    static int16_t s_mask_top_id    = -1;
    static int16_t s_mask_bottom_id = -1;

    if (code == LV_EVENT_COVER_CHECK) {
        /* 告知 LVGL：该控件被遮罩覆盖，必须完整绘制（不可被父级剪裁优化掉）*/
        lv_event_set_cover_res(e, LV_COVER_RES_MASKED);
    } else if (code == LV_EVENT_DRAW_MAIN_BEGIN) {
        /* --- 计算顶部渐隐遮罩区域 ---
         * 目标：roller 顶部区域（中间选中行以上）从透明到不透明
         *   rect.y1 = 控件顶边
         *   rect.y2 = 选中行顶边 = (控件高度 - 行高 - 行间距) / 2 + 控件顶边
         * 这样 top_mask 覆盖选中行以上的所有行。
         */
        const lv_font_t *font      = lv_obj_get_style_text_font(obj, LV_PART_MAIN);
        lv_coord_t       line_sp   = lv_obj_get_style_text_line_space(obj, LV_PART_MAIN);
        lv_coord_t       font_h    = lv_font_get_line_height(font);
        lv_area_t        coords;
        lv_obj_get_coords(obj, &coords);

        lv_area_t rect;
        rect.x1 = coords.x1;
        rect.x2 = coords.x2;
        rect.y1 = coords.y1;
        rect.y2 = coords.y1 + (lv_obj_get_height(obj) - font_h - line_sp) / 2;

        /* 顶部遮罩：LV_OPA_TRANSP(0) → LV_OPA_COVER(255)，从上到下渐现 */
        lv_draw_mask_fade_param_t *top = lv_mem_buf_get(sizeof(lv_draw_mask_fade_param_t));
        lv_draw_mask_fade_init(top, &rect, LV_OPA_TRANSP, rect.y1, LV_OPA_COVER, rect.y2);
        s_mask_top_id = lv_draw_mask_add(top, NULL);

        /* --- 计算底部渐隐遮罩区域 ---
         * 目标：选中行以下区域从不透明到透明（镜像对称）
         *   rect.y1 = 选中行底边 + 1
         *   rect.y2 = 控件底边
         */
        rect.y1 = rect.y2 + font_h + line_sp - 1;
        rect.y2 = coords.y2;

        /* 底部遮罩：LV_OPA_COVER(255) → LV_OPA_TRANSP(0)，从上到下渐隐 */
        lv_draw_mask_fade_param_t *bot = lv_mem_buf_get(sizeof(lv_draw_mask_fade_param_t));
        lv_draw_mask_fade_init(bot, &rect, LV_OPA_COVER, rect.y1, LV_OPA_TRANSP, rect.y2);
        s_mask_bottom_id = lv_draw_mask_add(bot, NULL);

    } else if (code == LV_EVENT_DRAW_POST_END) {
        /* 绘制完成后，移除并释放遮罩，防止影响后续控件 */
        lv_draw_mask_fade_param_t *top = lv_draw_mask_remove_id(s_mask_top_id);
        lv_draw_mask_fade_param_t *bot = lv_draw_mask_remove_id(s_mask_bottom_id);
        lv_draw_mask_free_param(top);      /* 释放内部分配的参数 */
        lv_draw_mask_free_param(bot);
        lv_mem_buf_release(top);           /* 归还到 LVGL 内存池 */
        lv_mem_buf_release(bot);
        s_mask_top_id    = -1;             /* 重置为"未注册"状态 */
        s_mask_bottom_id = -1;
    }
}

/* ------------------------------------------------------------------ */
/* 密码页按钮回调                                                      */
/* ------------------------------------------------------------------ */

/**
 * @brief 数字/小写/大写 roller 的"确认"按钮回调
 *
 * 操作：读取当前 roller 选中项的文本（1 个字符），追加到密码文本框。
 *   - lv_roller_get_selected_str(roller, buf, size)：将选中行文字写入 buf
 *   - lv_textarea_add_text(ta, str)：在光标处插入字符串
 *   这三个函数分别对应数字、小写字母、大写字母三个 roller。
 */
static void s_btn_num_cb(lv_event_t *e)      { (void)e; char b[2]; lv_roller_get_selected_str(s_roller_num, b, sizeof(b)); lv_textarea_add_text(s_ta_pass, b); }
static void s_btn_low_cb(lv_event_t *e)      { (void)e; char b[2]; lv_roller_get_selected_str(s_roller_low, b, sizeof(b)); lv_textarea_add_text(s_ta_pass, b); }
static void s_btn_up_cb(lv_event_t *e)       { (void)e; char b[2]; lv_roller_get_selected_str(s_roller_up,  b, sizeof(b)); lv_textarea_add_text(s_ta_pass, b); }

/**
 * @brief 删除密码框最后一个字符（退格键）
 *
 * lv_textarea_del_char：删除光标前的一个字符，等效于键盘的 Backspace。
 */
static void s_btn_del_cb(lv_event_t *e)      { (void)e; lv_textarea_del_char(s_ta_pass); }

/**
 * @brief 密码页的"返回"按钮：销毁密码页，回到扫描页
 *
 * 注意：仅删除 s_pass_page，s_scan_page 保持存在（在屏幕底层）。
 * LVGL 的控件父子关系确保密码页上的所有子控件（textarea、roller）
 * 随父控件一起释放，无需手动逐个删除。
 */
static void s_btn_pass_back_cb(lv_event_t *e)
{
    (void)e;
    if (s_pass_page) { lv_obj_del(s_pass_page); s_pass_page = NULL; }
}

/**
 * @brief WiFi 连接结果回调（由 wifi_ctrl 的连接任务调用，**非 LVGL 上下文**）
 *
 * ⚠️ 线程安全警告：此函数在 wifi_ctrl 内部的 FreeRTOS 任务中被调用，
 * 不在 LVGL 的主循环（app_main 或 lv_task_handler 所在任务）中执行。
 * 访问任何 LVGL 控件前，**必须先获取 LVGL 端口互斥锁**！
 *
 * 执行流程（带时序说明）：
 *
 * 连接成功（WIFI_CTRL_EVT_CONNECTED）：
 *   1. lock  → 更新 s_label_conn 文字为"连接成功"
 *   2. unlock → 让 LVGL 主任务有机会渲染"成功"文字（至少一帧）
 *   3. vTaskDelay(1000ms) → 给用户 1 秒时间阅读提示
 *   4. lock  → 删除 s_conn_page 和 s_scan_page（所有 WiFi 页面）
 *   5. unlock → 完成，WiFi 模块退出
 *
 * 连接失败（其他事件）：
 *   1. lock  → 更新 s_label_conn 文字为"连接失败"
 *   2. unlock, delay, lock → 仅删除 s_conn_page，保留 s_scan_page（用户可重选 AP）
 *
 * 为何 unlock → delay → lock 而非 delay 时持锁？
 *   因为 LVGL 主任务也需要锁才能运行渲染循环。如果在 delay 期间持锁，
 *   主任务将被阻塞 1000ms，期间屏幕完全冻结，用户体验极差。
 */
static void s_on_connect_result(wifi_ctrl_evt_t evt, void *param)
{
    (void)param;
    lvgl_port_lock(0);
    if (evt == WIFI_CTRL_EVT_CONNECTED) {
        if (s_label_conn) lv_label_set_text(s_label_conn, "WLAN 连接成功");
        lvgl_port_unlock();
        vTaskDelay(pdMS_TO_TICKS(1000));   /* 让渲染一帧并保留提示 1 秒 */
        lvgl_port_lock(0);
        /* 连接成功：销毁所有 WiFi 页面，退出模块 */
        if (s_conn_page)  { lv_obj_del(s_conn_page);  s_conn_page  = NULL; }
        if (s_scan_page)  { lv_obj_del(s_scan_page);  s_scan_page  = NULL; }
        icon_in_obj = NULL;
        icon_flag   = 0;
    } else {
        /* 连接失败：关闭 conn 页面，让用户重新选择 AP */
        if (s_label_conn) lv_label_set_text(s_label_conn, "WLAN 连接失败");
        lvgl_port_unlock();
        vTaskDelay(pdMS_TO_TICKS(1000));   /* 保留失败提示 1 秒 */
        lvgl_port_lock(0);
        if (s_conn_page) { lv_obj_del(s_conn_page); s_conn_page = NULL; }
        /* s_scan_page 继续存在，用户可重新选择 AP */
    }
    lvgl_port_unlock();
}

/**
 * @brief 密码输入页"OK"按钮：读取密码，显示连接中页面，发起连接
 *
 * 执行步骤：
 *   1. 读取 s_ta_pass 文字（lv_textarea_get_text 返回常量指针，指向 LVGL 内部）
 *   2. 密码为空时直接返回（不允许空密码连接）
 *   3. 删除密码页（s_pass_page），释放 roller/textarea 内存
 *   4. 创建"连接中"全屏白色蒙层（s_conn_page），显示 s_label_conn 状态文字
 *   5. 调用 wifi_ctrl_connect(ssid, pwd, callback)，后台任务开始 WPA2 握手
 *
 * s_conn_style 为 static：lv_obj_add_style 只存储指针，style 对象必须在
 * 整个控件生命周期内有效，不能为局部变量（离开作用域后内存失效）。
 */
static void s_btn_connect_cb(lv_event_t *e)
{
    (void)e;
    const char *pwd = lv_textarea_get_text(s_ta_pass);
    if (!pwd || *pwd == '\0') return;  /* 空密码不触发连接 */

    /* 销毁密码输入页面，释放 LVGL 内存 */
    if (s_pass_page) { lv_obj_del(s_pass_page); s_pass_page = NULL; }

    /* 创建"连接中"全屏覆盖层 */
    static lv_style_t s_conn_style;
    lv_style_init(&s_conn_style);
    lv_style_set_bg_opa(&s_conn_style, LV_OPA_COVER);
    lv_style_set_border_width(&s_conn_style, 0);
    lv_style_set_pad_all(&s_conn_style, 0);
    lv_style_set_radius(&s_conn_style, 0);
    lv_style_set_width(&s_conn_style, 320);
    lv_style_set_height(&s_conn_style, 240);

    s_conn_page = lv_obj_create(lv_scr_act());
    lv_obj_add_style(s_conn_page, &s_conn_style, 0);

    s_label_conn = lv_label_create(s_conn_page);
    lv_label_set_text(s_label_conn, "WLAN连接中...");
    lv_obj_set_style_text_font(s_label_conn, &font_alipuhui20, 0);
    lv_obj_align(s_label_conn, LV_ALIGN_CENTER, 0, -50);

    /* 发起连接，结果通过 s_on_connect_result 异步返回 */
    wifi_ctrl_connect(s_selected_ssid, pwd, s_on_connect_result);
}

/* ------------------------------------------------------------------ */
/* 密码输入页面构建                                                    */
/* ------------------------------------------------------------------ */

/**
 * @brief 创建密码输入页面（第 2 页）
 *
 * 布局说明（坐标单位：像素，320×240 屏幕）：
 *
 *   ┌─────────────────────────────────────┐  y=0
 *   │ [←]          AP名称                  │  y=0..40
 *   │ [  密码输入框 (w=150) ] [OK] [DEL]   │  y=40..80
 *   │                                      │
 *   │   [num roller]  [low roller]  [up roller]  │  y≈-53(底部对齐，向上53px)
 *   │    x=15          x=115         x=215        │  宽90px各
 *   │   [num OK btn]  [low OK btn]  [up OK btn]  │  y≈-10(底部对齐，向上10px)
 *   └─────────────────────────────────────┘  y=240
 *
 * roller 对齐：LV_ALIGN_BOTTOM_LEFT + (x, negative_y)
 *   负 y 表示从底部向上偏移，这样 roller 和按钮占据页面下半部分。
 *
 * roller 无限循环模式（LV_ROLLER_MODE_INFINITE）：
 *   LVGL 内部会将选项列表复制多份连接，使用户感觉可以无限上下滚动。
 *   lv_roller_set_visible_row_count(3) → 显示 3 行（上下各 1 个非选中行）。
 *
 * s_roller_style 为 static：原因同 s_conn_style，指针生命周期必须覆盖控件生命周期。
 *
 * @param ap_name  被选中的 WiFi AP 名称（SSID），将显示在页面顶部并存入 s_selected_ssid
 */
static void s_show_password_page(const char *ap_name)
{
    /* 保存 SSID，供后续 s_btn_connect_cb 使用 */
    strncpy(s_selected_ssid, ap_name, sizeof(s_selected_ssid) - 1);
    s_selected_ssid[sizeof(s_selected_ssid) - 1] = '\0';

    /* 创建全屏密码页容器（覆盖在扫描页之上） */
    s_pass_page = lv_obj_create(lv_scr_act());
    lv_obj_set_size(s_pass_page, 320, 240);
    lv_obj_set_style_border_width(s_pass_page, 0, 0);
    lv_obj_set_style_pad_all(s_pass_page, 0, 0);
    lv_obj_set_style_radius(s_pass_page, 0, 0);

    /* 返回按钮（透明背景，显示左箭头符号） */
    lv_obj_t *btn_back = lv_btn_create(s_pass_page);
    lv_obj_align(btn_back, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_size(btn_back, 60, 40);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, s_btn_pass_back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_back, lv_color_hex(0x000000), 0);
    lv_obj_align(lbl_back, LV_ALIGN_TOP_LEFT, 10, 10);

    /* AP 名称（居中显示，告知用户正在为哪个 WiFi 输入密码） */
    s_label_ap_name = lv_label_create(s_pass_page);
    lv_obj_set_style_text_font(s_label_ap_name, &lv_font_montserrat_20, 0);
    lv_label_set_text(s_label_ap_name, ap_name);
    lv_obj_align(s_label_ap_name, LV_ALIGN_TOP_MID, 0, 10);

    /* 密码文本框（非隐藏模式便于调试；一行单行输入） */
    s_ta_pass = lv_textarea_create(s_pass_page);
    lv_obj_set_style_text_font(s_ta_pass, &lv_font_montserrat_20, 0);
    lv_textarea_set_one_line(s_ta_pass, true);
    lv_textarea_set_password_mode(s_ta_pass, false);
    lv_textarea_set_placeholder_text(s_ta_pass, "password");
    lv_obj_set_width(s_ta_pass, 150);
    lv_obj_align(s_ta_pass, LV_ALIGN_TOP_LEFT, 10, 40);
    lv_obj_add_state(s_ta_pass, LV_STATE_FOCUSED);  /* 聚焦状态，显示光标 */

    /* OK 按钮 → 触发 s_btn_connect_cb */
    lv_obj_t *btn_ok = lv_btn_create(s_pass_page);
    lv_obj_align(btn_ok, LV_ALIGN_TOP_LEFT, 170, 40);
    lv_obj_set_width(btn_ok, 65);
    lv_obj_add_event_cb(btn_ok, s_btn_connect_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_ok = lv_label_create(btn_ok);
    lv_label_set_text(lbl_ok, "OK");
    lv_obj_set_style_text_font(lbl_ok, &lv_font_montserrat_20, 0);
    lv_obj_center(lbl_ok);

    /* DEL 按钮（退格符号，BACKSPACE）→ 触发 s_btn_del_cb */
    lv_obj_t *btn_del = lv_btn_create(s_pass_page);
    lv_obj_align(btn_del, LV_ALIGN_TOP_LEFT, 245, 40);
    lv_obj_set_width(btn_del, 65);
    lv_obj_add_event_cb(btn_del, s_btn_del_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_del = lv_label_create(btn_del);
    lv_label_set_text(lbl_del, LV_SYMBOL_BACKSPACE);
    lv_obj_set_style_text_font(lbl_del, &lv_font_montserrat_20, 0);
    lv_obj_center(lbl_del);

    /* ---- roller 公共样式：黑底白字，无边框，无圆角 ---- */
    static lv_style_t s_roller_style;
    lv_style_init(&s_roller_style);
    lv_style_set_bg_color(&s_roller_style, lv_color_black());
    lv_style_set_text_color(&s_roller_style, lv_color_white());
    lv_style_set_border_width(&s_roller_style, 0);
    lv_style_set_pad_all(&s_roller_style, 0);
    lv_style_set_radius(&s_roller_style, 0);

    /* ---- 数字 roller (0-9)，位于左侧 x=15 ---- */
    s_roller_num = lv_roller_create(s_pass_page);
    lv_obj_add_style(s_roller_num, &s_roller_style, 0);
    lv_obj_set_style_bg_opa(s_roller_num, LV_OPA_50, LV_PART_SELECTED);  /* 选中行半透明高亮 */
    lv_roller_set_options(s_roller_num, "0\n1\n2\n3\n4\n5\n6\n7\n8\n9", LV_ROLLER_MODE_INFINITE);
    lv_roller_set_visible_row_count(s_roller_num, 3);   /* 显示 3 行：上、中（选中）、下 */
    lv_roller_set_selected(s_roller_num, 5, LV_ANIM_OFF);  /* 默认选中 "5" */
    lv_obj_set_width(s_roller_num, 90);
    lv_obj_set_style_text_font(s_roller_num, &lv_font_montserrat_20, 0);
    lv_obj_align(s_roller_num, LV_ALIGN_BOTTOM_LEFT, 15, -53);  /* 底部上偏 53px */
    lv_obj_add_event_cb(s_roller_num, s_mask_event_cb, LV_EVENT_ALL, NULL);  /* 注册渐隐遮罩 */

    lv_obj_t *btn_num = lv_btn_create(s_pass_page);
    lv_obj_align(btn_num, LV_ALIGN_BOTTOM_LEFT, 15, -10);  /* 底部上偏 10px（roller 下方）*/
    lv_obj_set_width(btn_num, 90);
    lv_obj_add_event_cb(btn_num, s_btn_num_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_num = lv_label_create(btn_num);
    lv_label_set_text(lbl_num, LV_SYMBOL_OK);
    lv_obj_set_style_text_font(lbl_num, &lv_font_montserrat_20, 0);
    lv_obj_center(lbl_num);

    /* ---- 小写字母 roller (a-z)，位于中间 x=115 ---- */
    s_roller_low = lv_roller_create(s_pass_page);
    lv_obj_add_style(s_roller_low, &s_roller_style, 0);
    lv_obj_set_style_bg_opa(s_roller_low, LV_OPA_50, LV_PART_SELECTED);
    lv_roller_set_options(s_roller_low,
        "a\nb\nc\nd\ne\nf\ng\nh\ni\nj\nk\nl\nm\nn\no\np\nq\nr\ns\nt\nu\nv\nw\nx\ny\nz",
        LV_ROLLER_MODE_INFINITE);
    lv_roller_set_visible_row_count(s_roller_low, 3);
    lv_roller_set_selected(s_roller_low, 15, LV_ANIM_OFF);  /* 默认选中 'p'（约中位）*/
    lv_obj_set_width(s_roller_low, 90);
    lv_obj_set_style_text_font(s_roller_low, &lv_font_montserrat_20, 0);
    lv_obj_align(s_roller_low, LV_ALIGN_BOTTOM_LEFT, 115, -53);
    lv_obj_add_event_cb(s_roller_low, s_mask_event_cb, LV_EVENT_ALL, NULL);

    lv_obj_t *btn_low = lv_btn_create(s_pass_page);
    lv_obj_align(btn_low, LV_ALIGN_BOTTOM_LEFT, 115, -10);
    lv_obj_set_width(btn_low, 90);
    lv_obj_add_event_cb(btn_low, s_btn_low_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_low = lv_label_create(btn_low);
    lv_label_set_text(lbl_low, LV_SYMBOL_OK);
    lv_obj_set_style_text_font(lbl_low, &lv_font_montserrat_20, 0);
    lv_obj_center(lbl_low);

    /* ---- 大写字母 roller (A-Z)，位于右侧 x=215 ---- */
    s_roller_up = lv_roller_create(s_pass_page);
    lv_obj_add_style(s_roller_up, &s_roller_style, 0);
    lv_obj_set_style_bg_opa(s_roller_up, LV_OPA_50, LV_PART_SELECTED);
    lv_roller_set_options(s_roller_up,
        "A\nB\nC\nD\nE\nF\nG\nH\nI\nJ\nK\nL\nM\nN\nO\nP\nQ\nR\nS\nT\nU\nV\nW\nX\nY\nZ",
        LV_ROLLER_MODE_INFINITE);
    lv_roller_set_visible_row_count(s_roller_up, 3);
    lv_roller_set_selected(s_roller_up, 15, LV_ANIM_OFF);  /* 默认选中 'P' */
    lv_obj_set_width(s_roller_up, 90);
    lv_obj_set_style_text_font(s_roller_up, &lv_font_montserrat_20, 0);
    lv_obj_align(s_roller_up, LV_ALIGN_BOTTOM_LEFT, 215, -53);
    lv_obj_add_event_cb(s_roller_up, s_mask_event_cb, LV_EVENT_ALL, NULL);

    lv_obj_t *btn_up = lv_btn_create(s_pass_page);
    lv_obj_align(btn_up, LV_ALIGN_BOTTOM_LEFT, 215, -10);
    lv_obj_set_width(btn_up, 90);
    lv_obj_add_event_cb(btn_up, s_btn_up_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_up = lv_label_create(btn_up);
    lv_label_set_text(lbl_up, LV_SYMBOL_OK);
    lv_obj_set_style_text_font(lbl_up, &lv_font_montserrat_20, 0);
    lv_obj_center(lbl_up);
}

/* ------------------------------------------------------------------ */
/* 扫描列表按钮 → 密码页                                              */
/* ------------------------------------------------------------------ */

/**
 * @brief AP 列表中某一项被点击时的回调
 *
 * lv_list_get_btn_text(list, btn)：从 lv_list 的按钮中读取文本标签。
 * 按钮的文本即为 WiFi SSID，在 s_on_scan_done 中通过 lv_list_add_btn 设置。
 *
 * 触发后：保存 SSID → 打开密码输入页面（覆盖在扫描页上方）。
 */
static void s_list_btn_cb(lv_event_t *e)
{
    lv_obj_t *btn    = lv_event_get_target(e);
    const char *name = lv_list_get_btn_text(s_wifi_list, btn);
    if (!name) return;
    ESP_LOGI(TAG, "AP selected: %s", name);
    s_show_password_page(name);
}

/* ------------------------------------------------------------------ */
/* 返回主界面                                                          */
/* ------------------------------------------------------------------ */

/**
 * @brief 扫描页"返回"按钮：退出 WiFi 模块
 *
 * 操作序列：
 *   1. 删除 s_scan_page（及其所有子控件——标题栏、AP 列表等）
 *   2. 调用 wifi_ctrl_deinit：停止扫描任务，释放 WiFi 驱动资源
 *   3. 清除 icon_in_obj 和 icon_flag，通知主菜单 WiFi 图标已退出
 *
 * 注意：此回调只有在扫描完成后才会被注册（在 s_on_scan_done 中创建"返回"按钮）。
 * 在扫描完成前，用户无法通过 UI 退出（防止扫描任务尚未完成时就 deinit）。
 */
static void s_btn_back_main_cb(lv_event_t *e)
{
    (void)e;
    if (s_scan_page) { lv_obj_del(s_scan_page); s_scan_page = NULL; }
    wifi_ctrl_deinit();
    icon_in_obj = NULL;
    icon_flag   = 0;
}

/* ------------------------------------------------------------------ */
/* wifi_ctrl 扫描完成回调（在 wifi_ctrl 扫描任务上下文中调用）         */
/* ------------------------------------------------------------------ */

/**
 * @brief WiFi 扫描完成回调（**非 LVGL 上下文**，需手动加锁）
 *
 * ⚠️ 此函数在 wifi_ctrl_scan_start 启动的后台扫描任务中被调用，
 * 与 LVGL 主任务不在同一个 FreeRTOS 任务。操作任何 LVGL 对象前必须先
 * 调用 lvgl_port_lock(0) 获取互斥锁，操作完成后调用 lvgl_port_unlock。
 *
 * 执行步骤：
 *   1. 校验事件类型和参数非空
 *   2. lock → 更新标题栏文字：从"扫描中..."改为"N WLAN"（N=扫描到的 AP 数量）
 *   3. 创建"返回"按钮（扫描完成前不允许退出，防止 deinit 竞争）
 *   4. 创建 lv_list，遍历 result->aps 数组，为每个 AP 添加一个带 WiFi 图标的按钮
 *      - lv_list_add_btn(list, icon, text)：图标 = LV_SYMBOL_WIFI，文字 = SSID
 *      - 每个按钮注册 s_list_btn_cb，点击后进入密码页
 *   5. unlock
 *
 * lv_list 是 LVGL 内置的可滚动列表控件，自动管理按钮布局和滚动。
 * 高度设为 200px（240 - 40 标题栏），scrollbar_mode = OFF（隐藏滚动条）。
 */
static void s_on_scan_done(wifi_ctrl_evt_t evt, void *param)
{
    if (evt != WIFI_CTRL_EVT_SCAN_DONE || !param) return;
    const wifi_ctrl_scan_result_t *result = (const wifi_ctrl_scan_result_t *)param;

    lvgl_port_lock(0);
    /* 更新标题栏：显示扫描到的 AP 数量 */
    lv_label_set_text_fmt(s_label_status, "%d WLAN", (int)result->count);

    /* 创建"返回"按钮（透明背景，只显示左箭头） */
    lv_obj_t *btn_back = lv_btn_create(s_scan_page);
    lv_obj_set_size(btn_back, 60, 30);
    lv_obj_align(btn_back, LV_ALIGN_TOP_LEFT, 0, 5);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, s_btn_back_main_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_back, LV_ALIGN_CENTER, -10, 0);

    /* 创建 AP 列表（紧接标题栏下方，高度 200px）*/
    s_wifi_list = lv_list_create(s_scan_page);
    lv_obj_set_size(s_wifi_list, 320, 200);
    lv_obj_align(s_wifi_list, LV_ALIGN_TOP_LEFT, 0, 40);  /* 标题栏高 40px */
    lv_obj_set_style_border_width(s_wifi_list, 0, 0);
    lv_obj_set_style_text_font(s_wifi_list, &font_alipuhui20, 0);
    lv_obj_set_scrollbar_mode(s_wifi_list, LV_SCROLLBAR_MODE_OFF);  /* 隐藏滚动条 */

    /* 遍历所有扫描到的 AP，每个 AP 添加一行 */
    for (int32_t i = 0; i < result->count; i++) {
        lv_obj_t *btn = lv_list_add_btn(s_wifi_list, LV_SYMBOL_WIFI,
                                        result->aps[i].ssid);
        lv_obj_add_event_cb(btn, s_list_btn_cb, LV_EVENT_CLICKED, NULL);
    }
    lvgl_port_unlock();
}

/* ------------------------------------------------------------------ */
/* 公共入口                                                            */
/* ------------------------------------------------------------------ */

/**
 * @brief WiFi 设置模块公共入口（从主菜单图标回调触发）
 *
 * 调用时机：用户在主菜单点击 WiFi 图标，由 view_main 的图标点击回调调用。
 *
 * 执行流程：
 *   1. 清空三个页面指针（防止上次遗留的脏指针）
 *   2. 初始化 s_style（全屏白底，无边框，圆角 10）
 *   3. **快速路径**：若当前已连接 WiFi，直接显示"已连接"标签，
 *      并通过 lv_obj_del_delayed(obj, 2000ms) 在 2 秒后自动删除，
 *      无需任何额外回调。icon_flag=5 标识 WiFi 模块占用了图标位置。
 *   4. **扫描路径**：若未连接，创建扫描页骨架（标题栏 + s_label_status），
 *      调用 wifi_ctrl_scan_start(s_on_scan_done) 启动后台扫描任务。
 *      扫描完成后由 s_on_scan_done 填充 AP 列表（异步回调，非此函数完成）。
 *
 * icon_flag = 5：WiFi 模块的模块标识符（与 view_main.c 中的图标索引对应）。
 * icon_in_obj = s_scan_page：告知主系统当前有活跃的图标页面，
 *   返回到主菜单时主系统会检查此指针，决定是否删除。
 *
 * s_style 为 static：本函数可能被多次调用（用户多次进入/退出 WiFi 设置），
 * lv_style_init 每次调用都会重置 style，static 避免在堆栈上反复分配。
 */
void view_wifi_show(lv_event_t *e)
{
    (void)e;

    /* 初始化状态：防止上次退出时遗留的非 NULL 脏指针 */
    s_scan_page = s_pass_page = s_conn_page = NULL;

    static lv_style_t s_style;
    lv_style_init(&s_style);
    lv_style_set_radius(&s_style, 10);
    lv_style_set_bg_opa(&s_style, LV_OPA_COVER);
    lv_style_set_bg_color(&s_style, lv_color_hex(0xFFFFFF));
    lv_style_set_border_width(&s_style, 0);
    lv_style_set_pad_all(&s_style, 0);
    lv_style_set_width(&s_style, 320);
    lv_style_set_height(&s_style, 240);

    /* --- 快速路径：已连接 WiFi --- */
    if (wifi_ctrl_is_connected()) {
        s_scan_page = lv_obj_create(lv_scr_act());
        lv_obj_add_style(s_scan_page, &s_style, 0);
        icon_in_obj = s_scan_page;
        icon_flag   = 5;

        lv_obj_t *lbl = lv_label_create(s_scan_page);
        lv_label_set_text(lbl, "WLAN 已连接");
        lv_obj_set_style_text_font(lbl, &font_alipuhui20, 0);
        lv_obj_align(lbl, LV_ALIGN_CENTER, 0, -50);
        /* lv_obj_del_delayed：LVGL 内部定时器在 2000ms 后自动删除对象，
         * 无需手动创建 lv_timer，也无需额外的回调函数 */
        lv_obj_del_delayed(s_scan_page, 2000);
        return;
    }

    /* --- 扫描路径：创建扫描页骨架 --- */
    s_scan_page = lv_obj_create(lv_scr_act());
    lv_obj_add_style(s_scan_page, &s_style, 0);
    icon_in_obj = s_scan_page;
    icon_flag   = 5;

    /* 标题栏（深青色背景 #008b8b，全宽 320×40）*/
    lv_obj_t *title_bar = lv_obj_create(s_scan_page);
    lv_obj_set_size(title_bar, 320, 40);
    lv_obj_set_style_pad_all(title_bar, 0, 0);
    lv_obj_align(title_bar, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(title_bar, lv_color_hex(0x008b8b), 0);
    lv_obj_set_style_border_width(title_bar, 0, 0);

    /* 标题文字，扫描完成后由 s_on_scan_done 更新为 "N WLAN" */
    s_label_status = lv_label_create(title_bar);
    lv_label_set_text(s_label_status, "WLAN 扫描中...");
    lv_obj_set_style_text_color(s_label_status, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(s_label_status, &font_alipuhui20, 0);
    lv_obj_align(s_label_status, LV_ALIGN_CENTER, 0, 0);

    /* 启动后台扫描任务，完成后回调 s_on_scan_done（运行在扫描任务上下文）*/
    wifi_ctrl_scan_start(s_on_scan_done);
}
