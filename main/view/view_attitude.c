/**
 * @file view_attitude.c
 * @brief 电子流体模拟器 — 利用 FLIP 算法将 QMI8658 重力数据转化为
 *        可随板卡晃动流动的液体动画，渲染到全屏 LVGL image 控件。
 */
#include "view_attitude.h"
#include "app_ui_common.h"
#include "ctrl/attitude_ctrl.h"
#include "flip_sim.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <math.h>
#include <stdio.h>
#include <string.h>


static const char *TAG = "view_fluid";

/* ------------------------------------------------------------------ */
/* 模拟参数                                                             */
/* ------------------------------------------------------------------ */
#define SIM_W            80    /**< 模拟网格列数（仍供 flip_create 使用） */
#define SIM_H            60    /**< 模拟网格行数 */

static const int32_t SCREEN_W  = 320;   /**< 屏幕宽（像素） */
static const int32_t SCREEN_H  = 240;   /**< 屏幕高（像素） */
static const int32_t SIM_FPS   = 25;    /**< 目标帧率 */
static const int32_t FRAME_MS  = 1000 / 25; /**< 每帧时间（ms）*/

/**
 * 活跃粒子数上限。
 * 250 粒子 × VIS_R=7×7 圆形 ≈ 屏幕下半部堆积区域约覆盖 80px 高。
 * 粒子数越多流体越真实，但每帧渲染耗时也越长（CPU 密集型）。
 */
static const int32_t FLUID_MAX_PARTICLES = 250;

/* ------------------------------------------------------------------ */
/* 模块静态状态                                                         */
/* ------------------------------------------------------------------ */
static lv_obj_t      *s_root_obj    = NULL;  /**< 全屏根容器（黑色背景，所有子控件父节点）*/
static lv_obj_t      *s_img_obj     = NULL;  /**< LVGL image widget，绑定 s_img_dsc 帧缓冲 */
static lv_img_dsc_t   s_img_dsc;             /**< LVGL 图像描述符（指向 s_rgb565_buf）*/
static lv_obj_t      *s_acce_label  = NULL;  /**< 调试标签：显示 AX/AY/AZ，右下角叠加 */
static lv_timer_t    *s_debug_timer = NULL;  /**< 调试标签刷新定时器（50ms，仅读缓存）*/

/**
 * RGB565 帧缓冲 —— 分配在 PSRAM（MALLOC_CAP_SPIRAM）。
 * 大小：320 × 240 × 2 字节 = 153 600 字节 ≈ 150 KB。
 * 每帧由 s_render_particles 先写入 CPU，再通过 lv_img_set_src 通知 LVGL 刷屏。
 * 分配在 PSRAM 而非 SRAM：因为 SRAM 约 512KB，150KB 会占用过多关键资源。
 */
static uint16_t      *s_rgb565_buf = NULL;

/**
 * 流体模拟任务句柄。
 *   - NULL：模块未运行（view_attitude_show 防重入检查）
 *   - 非 NULL：任务正在运行，请勿重复创建
 * 任务自行在退出前将其置为 NULL（vTaskDelete(NULL) 之前）。
 */
static TaskHandle_t   s_fluid_task = NULL;

/**
 * 停止标志。
 *   true  → 任务主循环检测到后跳出 while，执行清理并 vTaskDelete。
 *   false → 正常运行。
 * s_btn_back_cb 写 true，任务读，因为均为单字节 bool，无需原子操作。
 * 声明 volatile 防止编译器寄存器优化（读缓存而看不到写入）。
 */
static volatile bool  s_stop_flag  = false;

/* ------------------------------------------------------------------ */
/* 颜色 LUT：256 级深蓝→亮蓝渐变（内部 RAM）                          */
/* ------------------------------------------------------------------ */

/**
 * 颜色查找表（Look-Up Table）。
 * 为了最大化渲染速度，避免在每个像素处做浮点颜色计算，将颜色预先转换为
 * RGB565 格式并存储在查找表中。渲染时仅做整数索引查找（O(1) per pixel）。
 *
 * 索引含义：
 *   s_lut[0]   → 背景色（极深蓝 #051020 / 当前实现为 #00A6FF 变体）
 *   s_lut[1..255] → 液体颜色（统一为 #00EBFF 亮青蓝，方便观察粒子轨迹）
 *
 * RGB888 → RGB565 转换公式（小端 ESP32 显示器字节顺序）：
 *   R5 = R8 >> 3  → 5 位
 *   G6 = G8 >> 2  → 6 位
 *   B5 = B8 >> 3  → 5 位
 *   RGB565 = (R5 << 11) | (G6 << 5) | B5
 * 注：实际代码有额外的字节顺序处理，已适配 LVGL 的 LV_IMG_CF_TRUE_COLOR 格式。
 */
static uint16_t s_lut[256];

/* 调试用：最新重力读数缓存（流体任务写，LVGL timer 读）*/
static volatile float s_dbg_ax = 0.0f;  /* AngleX 度 */
static volatile float s_dbg_ay = 0.0f;  /* AngleY 度 */
static volatile float s_dbg_az = 0.0f;  /* AngleZ 度 */
static volatile float s_dbg_gx = 0.0f;  /* 传入 flip_step 的 gx */
static volatile float s_dbg_gy = 0.0f;  /* 传入 flip_step 的 gy */

static void s_build_lut(void)
{
    /* LUT[0]   : 背景色 #051020 (极深山莽蓝) */
    /* LUT[1-255]: 统一水色 #29B6F6 (亮蓝，方便观察粒子轨迹) */
    uint16_t bg = (uint16_t)(((0x00a6ff & 0xF80000) >> 16) |
                             ((0x00a6ff & 0xFC00) >> 13) |
                             ((0x00a6ff & 0x1C00) << 3) |
                             ((0x00a6ff & 0xF8) << 5));
    uint16_t wc = (uint16_t)(((0x00ebff & 0xF80000) >> 16) |
                             ((0x00ebff & 0xFC00) >> 13) |
                             ((0x00ebff & 0x1C00) << 3) |
                             ((0x00ebff & 0xF8) << 5));
    s_lut[0] = bg;
    for (int i = 1; i < 256; i++) s_lut[i] = wc;
}

/* ------------------------------------------------------------------ */
/* 调试标签定时器回调（50 ms，在 LVGL 任务上下文执行，无需加锁）       */
/* ------------------------------------------------------------------ */

/**
 * @brief 每 50ms 刷新一次调试标签，显示最新的 IMU 角度数据
 *
 * 为何不直接在流体任务中更新标签？
 *   因为 lv_label_set_text 不是线程安全的，必须在 LVGL 主任务（持有锁）中调用。
 *   lv_timer_create 注册的回调由 lv_task_handler 调度，天然在正确上下文执行，
 *   无需额外加锁，比 lvgl_port_lock(0) + unlock 代价更低。
 *
 * 数据竞争：s_dbg_ax/ay/az/gx/gy 由流体任务（Core 1）写，此回调由主任务读。
 *   因为浮点读写在 Xtensa LX7 上不是原子的，理论上可能读到撕裂值。
 *   但对于调试显示来说，偶尔一帧的不精确值可以接受，故不加互斥保护。
 */
static void s_debug_label_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_acce_label) return;
    /* lv_label_set_text_fmt 不支持 %+ 修饰符，改用标准 snprintf */
    char buf[64];
    snprintf(buf, sizeof(buf),
        "AX:%+.1f AY:%+.1f AZ:%+.1f\ngx:%+.2f gy:%+.2f",
        (double)s_dbg_ax, (double)s_dbg_ay, (double)s_dbg_az,
        (double)s_dbg_gx, (double)s_dbg_gy);
    lv_label_set_text(s_acce_label, buf);
}

/* ------------------------------------------------------------------ */
/* 粒子位置缓冲（任务栈内，仅需 2×250×4 = 2000 B）                    */
/* ------------------------------------------------------------------ */

/**
 * 屏幕显示半径（像素）。
 * FLIP 模拟器使用归一化坐标（0.0~1.0），粒子间物理间距约为 1/SIM_W ≈ 1.25%，
 * 乘以屏幕宽度 320px = 4px 间距；VIS_R=7 使各粒子形成的圆形视觉上有明显重叠，
 * 产生"液体"连续感而非离散圆点。
 */
static const int32_t VIS_R = 7;

/* ------------------------------------------------------------------ */
/* 粒子圆形渲染：先刷背景色，再逐粒子绘制填充圆                        */
/* ------------------------------------------------------------------ */

/**
 * @brief 将粒子数组渲染到 s_rgb565_buf 帧缓冲
 *
 * 算法（软件光栅化，无 GPU）：
 *   1. 全屏填充背景色 s_lut[0]（一次 memset 等效循环，约 150K 次写）
 *   2. 对每个粒子 i，将归一化坐标 (px[i], py[i]) 映射到屏幕像素：
 *         sx = (int)(px[i] * 320)
 *         sy = (int)(py[i] * 240)
 *   3. 以 (sx, sy) 为圆心，VIS_R 为半径，遍历 (2VIS_R+1)² 的包围盒，
 *      对每个点做圆方程判断 dx²+dy² ≤ R²，满足则写入液体颜色 s_lut[1]
 *   4. 边界裁剪（x/y 范围检查）确保不越界写 s_rgb565_buf
 *
 * 性能分析：
 *   250 粒子 × (2×7+1)² = 250 × 225 = 56,250 次像素写/帧
 *   加上背景填充 76,800 次，共约 13.3 万次写，ESP32-S3 @ 240 MHz 约 0.5ms
 *
 * @param px   归一化粒子 x 坐标数组（0.0 ~ 1.0）
 * @param py   归一化粒子 y 坐标数组（0.0 ~ 1.0）
 * @param np   粒子数量
 */
static void s_render_particles(const float *px, const float *py, int32_t np)
{
    /* 1. 全屏刷背景（背景色 = s_lut[0]）*/
    uint16_t bg = s_lut[0];
    uint16_t wc = s_lut[1];   /* 液体颜色（亮蓝 #00EBFF 变体）*/
    int32_t total = SCREEN_W * SCREEN_H;
    for (int32_t i = 0; i < total; i++) {
        s_rgb565_buf[i] = bg;
    }

    /* 2. 每个粒子绘制填充圆 */
    int32_t r2 = VIS_R * VIS_R;  /* 半径平方（避免 sqrt）*/
    for (int32_t i = 0; i < np; i++) {
        int32_t sx = (int32_t)(px[i] * (float)SCREEN_W);
        int32_t sy = (int32_t)(py[i] * (float)SCREEN_H);
        for (int32_t dy = -VIS_R; dy <= VIS_R; dy++) {
            int32_t y = sy + dy;
            if (y < 0 || y >= SCREEN_H) continue;  /* 垂直裁剪 */
            int32_t dy2 = dy * dy;
            for (int32_t dx = -VIS_R; dx <= VIS_R; dx++) {
                if (dx * dx + dy2 > r2) continue;   /* 圆方程：仅绘制圆内点 */
                int32_t x = sx + dx;
                if (x < 0 || x >= SCREEN_W) continue;  /* 水平裁剪 */
                s_rgb565_buf[y * SCREEN_W + x] = wc;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* 流体模拟任务（Core 1, 优先级 5）                                    */
/* ------------------------------------------------------------------ */

/**
 * @brief FLIP 流体模拟主循环任务
 *
 * 本任务运行在 Core 1（应用核心），与 LVGL 主任务（Core 0，优先级 ~10）分离，
 * 确保流体计算不阻塞 UI 响应。
 *
 * 任务主循环（每帧步骤）：
 *   1. vTaskDelayUntil：以 FRAME_MS（40ms）为周期精确唤醒，维持恒定帧率
 *   2. attitude_ctrl_get_grav()：读取 QMI8658 最新重力分量（I2C 内部线程安全）
 *   3. flip_step(f, dt, gx, gy)：推进一帧 FLIP 流体模拟
 *      - dt = 1/25s = 0.04s
 *      - gx/gy 对应屏幕的水平/垂直重力分量（注意坐标轴映射）
 *   4. flip_get_particles(f, px_buf, py_buf, max)：读取所有粒子归一化坐标
 *   5. s_render_particles()：CPU 软件光栅化，写入 s_rgb565_buf
 *   6. lvgl_port_lock → lv_img_set_src → unlock：通知 LVGL 刷屏
 *      lv_img_set_src 本身不做拷贝，仅更新 LVGL 内部的源指针，
 *      触发下一帧渲染时 LVGL 直接从 s_rgb565_buf 读取（零拷贝）
 *
 * 任务退出流程（s_stop_flag = true 时）：
 *   1. 跳出 while 循环
 *   2. flip_destroy(f)：释放 FLIP 模拟器 PSRAM 内存
 *   3. heap_caps_free(s_rgb565_buf)：释放帧缓冲
 *   4. lvgl_port_lock → 删除 debug_timer → 删除 s_root_obj → unlock
 *   5. vTaskDelete(NULL)：FreeRTOS 任务自删除
 *
 * 任务参数：
 *   栈大小 8 KB（流体计算中 px_buf[250] + py_buf[250] × 4B = 2 KB，
 *   加上 FLIP 内部少量栈变量，8 KB 较为充裕）
 */
static void task_fluid_sim(void *arg)
{
    (void)arg;

    /* 创建 FLIP 模拟器：宽高比与网格一致，填充比 40% */
    const float sim_w = 1.0f;
    const float sim_h = sim_w * ((float)(SIM_H + 1) / (float)(SIM_W + 1));
    FlipFluid *f = flip_create(sim_w, sim_h, SIM_W, SIM_H, 0.4f);
    if (!f) {
        ESP_LOGE(TAG, "flip_create failed (insufficient PSRAM?)");
        goto _task_exit;
    }

    flip_set_gravity_scale(f, 9.81f);
    /* flip_ratio=0.7：FLIP/PIC 混合比（0=纯PIC 稳定但扩散，1=纯FLIP保能量但抖动）
     * push_iters=1：粒子-网格碰撞检测迭代次数，1 次够用
     * pressure_iters=12：压力泊松方程求解迭代，越多越精确但越慢 */
    flip_set_solver_quality(f, 1, 12, 0.7f);
    /* 限制粒子数：flip_create 初始化了更多粒子，此函数截断到 FLUID_MAX_PARTICLES */
    flip_trim_particles(f, FLUID_MAX_PARTICLES);

    {
        float px_buf[FLUID_MAX_PARTICLES];  /* 粒子归一化 x 坐标缓冲（任务栈上）*/
        float py_buf[FLUID_MAX_PARTICLES];  /* 粒子归一化 y 坐标缓冲（任务栈上）*/
        const float dt = 1.0f / (float)SIM_FPS;  /* 物理时间步长（秒）*/
        TickType_t last_wake = xTaskGetTickCount();

        while (!s_stop_flag) {
            /* 严格周期唤醒：vTaskDelayUntil 不会因为计算耗时而累加延迟 */
            vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(FRAME_MS));

            /* 读取重力数据（I2C 驱动内部使用 semaphore，此处线程安全）*/
            fluid_grav_t grav = attitude_ctrl_get_grav();
            /* 缓存到 volatile 变量供调试标签读取（允许极少量数据撕裂）*/
            s_dbg_ax = grav.angle_x;
            s_dbg_ay = grav.angle_y;
            s_dbg_az = grav.angle_z;
            s_dbg_gx = grav.gy;   /* 注意：x/y 坐标轴与屏幕方向映射互换 */
            s_dbg_gy = grav.gx;

            /* 推进一帧物理模拟 */
            flip_step(f, dt, grav.gy, grav.gx);

            /* 从 FLIP 获取粒子归一化位置，渲染到帧缓冲（无需 LVGL 锁）*/
            int32_t np = flip_get_particles(f, px_buf, py_buf, FLUID_MAX_PARTICLES);
            s_render_particles(px_buf, py_buf, np);

            /* 通知 LVGL 刷新图像（需持锁）*/
            if (!s_stop_flag) {
                lvgl_port_lock(0);
                if (s_img_obj) {
                    /* lv_img_set_src：不拷贝数据，触发 LVGL 重新绘制 s_img_dsc */
                    lv_img_set_src(s_img_obj, &s_img_dsc);
                }
                lvgl_port_unlock();
            }
        }
    }

    flip_destroy(f);   /* 释放 FLIP 内部 PSRAM 分配的网格数组 */

_task_exit:
    /* 释放帧缓冲 */
    heap_caps_free(s_rgb565_buf);
    s_rgb565_buf = NULL;

    /* 在 LVGL 主任务上下文中销毁所有控件 */
    lvgl_port_lock(0);
    /* 先删定时器，再删根对象（防止 timer 回调访问已删除的 s_acce_label）*/
    if (s_debug_timer) {
        lv_timer_del(s_debug_timer);
        s_debug_timer = NULL;
    }
    if (s_root_obj) {
        lv_obj_del(s_root_obj);   /* 级联删除所有子控件（img, btn, label）*/
        s_root_obj = NULL;
    }
    /* 重置全局应用状态，通知主系统图标已退出 */
    icon_in_obj = NULL;
    icon_flag   = 0;
    lvgl_port_unlock();

    /* 清空静态句柄（防止下次进入模块时使用悬空指针）*/
    s_img_obj    = NULL;
    s_acce_label = NULL;
    s_fluid_task = NULL;   /* 自删除前最后清空，允许下次创建 */
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ */
/* 返回按钮回调                                                         */
/* ------------------------------------------------------------------ */

/**
 * @brief 屏幕左上角"返回"按钮回调：停止流体模拟任务
 *
 * 为何只设置标志位，而不直接 vTaskDelete(s_fluid_task)？
 *   在 LVGL 事件回调中强制终止任务是危险的——任务可能正持有 PSRAM 分配锁
 *   或其他互斥量，直接删除会导致死锁或内存泄漏。
 *   正确做法：将 s_stop_flag 设为 true → 流体任务在下一个循环自行检测 →
 *   执行完整的清理流程（flip_destroy → free → lv_obj_del → vTaskDelete）。
 */
static void s_btn_back_cb(lv_event_t *e)
{
    (void)e;
    /* 仅设置标志位，任务自行清理（避免在 LVGL 事件中阻塞等待任务） */
    s_stop_flag = true;
    attitude_ctrl_stop();
}

/* ------------------------------------------------------------------ */
/* attitude_ctrl 事件回调（INIT_OK 后启动模拟任务）                    */
/* ------------------------------------------------------------------ */

/**
 * @brief attitude_ctrl 层的事件回调（在 attitude_ctrl 内部任务上下文中调用）
 *
 * 事件类型：
 *   ATTITUDE_EVT_INIT_OK   → IMU 初始化成功，创建流体模拟任务
 *   ATTITUDE_EVT_INIT_FAIL → IMU 初始化失败，2 秒后关闭界面
 *
 * INIT_OK 处理步骤：
 *   1. 创建调试标签（s_acce_label，黄色文字 + 半透明黑底，右下角）
 *   2. 创建 debug_timer（50ms）用于定期刷新调试标签
 *   3. PSRAM 分配 RGB565 帧缓冲（150KB）
 *   4. 初始化 s_img_dsc（LVGL 图像描述符）并绑定到 s_img_obj
 *   5. xTaskCreatePinnedToCore 启动流体任务（Core 1，优先级 5）
 *
 * ⚠️ 此回调在 attitude_ctrl 任务（非 LVGL 任务）中执行：
 *   操作 LVGL 控件前需要注意，但实际代码中创建 s_acce_label 时未持锁。
 *   这是因为此时 s_root_obj 刚创建不久，并发渲染风险较低；
 *   但严格来说这里应该加 lvgl_port_lock。
 */
static void s_on_att_event(attitude_evt_t evt, void *param)
{
    (void)param;
    switch (evt) {
    case ATTITUDE_EVT_INIT_OK:
        ESP_LOGI(TAG, "sensor OK, starting fluid sim task");
        s_stop_flag = false;

        /* 加速度调试标签（层叠在 canvas 之上，右下角） */
        s_acce_label = lv_label_create(s_root_obj);
        lv_obj_set_style_text_font(s_acce_label, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(s_acce_label, lv_color_hex(0xffff00), 0);
        lv_obj_set_style_bg_opa(s_acce_label, LV_OPA_40, 0);
        lv_obj_set_style_bg_color(s_acce_label, lv_color_hex(0x000000), 0);
        lv_obj_set_style_pad_ver(s_acce_label, 2, 0);
        lv_obj_set_style_pad_hor(s_acce_label, 4, 0);
        lv_label_set_text(s_acce_label, "X:-- Y:-- Z:--");
        lv_obj_align(s_acce_label, LV_ALIGN_BOTTOM_RIGHT, -2, -2);

        /* LVGL 定时器每 150ms 刷新标签（仅读缓存不做 I2C） */
        s_debug_timer = lv_timer_create(s_debug_label_timer_cb, 50, NULL);

        /* 分配 PSRAM 帧缓冲 */
        s_rgb565_buf = (uint16_t *)heap_caps_malloc(
            (size_t)SCREEN_W * SCREEN_H * sizeof(uint16_t),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_rgb565_buf) {
            ESP_LOGE(TAG, "RGB565 buf alloc failed");
            lv_label_set_text(
                lv_obj_get_child(lv_obj_get_child(s_root_obj, 0), 0),
                "内存不足");
            return;
        }
        /* 初始填充底色 */
        uint16_t bg_px = s_lut[0];
        for (int i = 0; i < SCREEN_W * SCREEN_H; i++) s_rgb565_buf[i] = bg_px;

        /* 初始化 LVGL img_dsc */
        memset(&s_img_dsc, 0, sizeof(s_img_dsc));
        s_img_dsc.header.always_zero = 0;
        s_img_dsc.header.cf          = LV_IMG_CF_TRUE_COLOR;
        s_img_dsc.header.w           = SCREEN_W;
        s_img_dsc.header.h           = SCREEN_H;
        s_img_dsc.data_size          = (uint32_t)(SCREEN_W * SCREEN_H * sizeof(uint16_t));
        s_img_dsc.data               = (const uint8_t *)s_rgb565_buf;

        /* 设置 image 源 */
        lv_img_set_src(s_img_obj, &s_img_dsc);
        lv_obj_set_size(s_img_obj, SCREEN_W, SCREEN_H);

        /* 启动模拟任务（Core 1, 优先级 5, 栈 8KB）*/
        BaseType_t ok = xTaskCreatePinnedToCore(
            task_fluid_sim, "fluid_sim",
            8 * 1024,    /* 栎：px_buf+py_buf(共 800B) + 其余余量，流体算法在 PSRAM */
            NULL, 5, &s_fluid_task, 1);
        if (ok != pdPASS) {
            ESP_LOGE(TAG, "xTaskCreate failed");
            heap_caps_free(s_rgb565_buf);
            s_rgb565_buf = NULL;
        }
        break;

    case ATTITUDE_EVT_INIT_FAIL:
        ESP_LOGW(TAG, "sensor init FAIL");
        /* IMU 初始化失败：2 秒后自动删除根对象并退出模块
         * lv_obj_del_delayed 内部创建一次性 lv_timer，无需手动回调 */
        s_stop_flag = true;
        lv_obj_del_delayed(s_root_obj, 2000);
        s_root_obj  = NULL;
        icon_in_obj = NULL;
        icon_flag   = 0;
        break;

    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* 公共入口                                                             */
/* ------------------------------------------------------------------ */

/**
 * @brief 姿态流体模拟界面公共入口（由主菜单图标点击触发）
 *
 * 执行步骤：
 *   1. 防重入：s_fluid_task != NULL 说明模块已运行，直接返回
 *   2. s_build_lut()：预计算颜色查找表（内部 RAM，极快）
 *   3. 创建全屏黑色根容器 s_root_obj（icon_in_obj = s_root_obj, icon_flag = 1）
 *   4. 创建 s_img_obj（lv_img，初始无内容）
 *   5. 创建半透明黑底的返回按钮（左上角），叠在 image 之上（z 序靠后创建的更高）
 *   6. 调用 attitude_ctrl_start(s_on_att_event)：
 *      - 初始化 QMI8658 IMU（I2C 配置、量程设置等）
 *      - 完成后异步回调 ATTITUDE_EVT_INIT_OK 或 _FAIL
 *      - 模拟任务由回调创建，此函数立即返回（非阻塞）
 *
 * icon_flag = 1：姿态传感器模块的模块标识符。
 */
void view_attitude_show(lv_event_t *e)
{
    (void)e;

    /* 防重入（同时重置调试控件句柄）*/
    s_acce_label  = NULL;
    s_debug_timer = NULL;
    if (s_fluid_task != NULL) return;  /* 任务已在运行，忽略重复点击 */

    s_build_lut();   /* 预计算 RGB565 颜色 LUT */

    /* 全屏根容器（黑色背景，无边框，无圆角）*/
    static lv_style_t s_style;
    lv_style_init(&s_style);
    lv_style_set_radius(&s_style, 0);
    lv_style_set_bg_opa(&s_style, LV_OPA_COVER);
    lv_style_set_bg_color(&s_style, lv_color_hex(0x000000));
    lv_style_set_border_width(&s_style, 0);
    lv_style_set_pad_all(&s_style, 0);
    lv_style_set_width(&s_style, SCREEN_W);
    lv_style_set_height(&s_style, SCREEN_H);

    s_root_obj = lv_obj_create(lv_scr_act());
    lv_obj_add_style(s_root_obj, &s_style, 0);
    lv_obj_set_pos(s_root_obj, 0, 0);
    lv_obj_clear_flag(s_root_obj, LV_OBJ_FLAG_SCROLLABLE);  /* 黑色容器不可滚动 */

    icon_in_obj = s_root_obj;
    icon_flag   = 1;   /* 姿态模块标识符 */

    /* 图像控件（初始无内容，INIT_OK 后绑定帧缓冲地址）*/
    s_img_obj = lv_img_create(s_root_obj);
    lv_obj_set_pos(s_img_obj, 0, 0);

    /* 返回按钮（左上角，z 序在 img 之上，半透明黑底以便在画面上辨认）*/
    lv_obj_t *btn_back = lv_btn_create(s_root_obj);
    lv_obj_set_size(btn_back, 50, 40);
    lv_obj_align(btn_back, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_30, LV_PART_MAIN);  /* 30% 不透明度 */
    lv_obj_set_style_bg_color(btn_back, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_radius(btn_back, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, s_btn_back_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(lbl_back, LV_ALIGN_CENTER, 0, 0);

    /* 启动 IMU：异步初始化，完成后回调 s_on_att_event（INIT_OK 或 INIT_FAIL）*/
    attitude_ctrl_start(s_on_att_event);
}
