/**
 * @file main.c
 * @brief 系统入口：硬件初始化、FreeRTOS 任务启动与事件组管理
 *
 * ─────────────────────────────────────────────────────────────────
 * 【架构地位】
 *   本文件位于五层架构的最顶层（APP Layer）。
 *   它是固件的唯一真正意义上的"入口"，负责：
 *     1. 系统级资源初始化（NVS、I2C、外设、LVGL）
 *     2. 创建跨模块 FreeRTOS 事件组
 *     3. 创建核心 FreeRTOS 任务
 *     4. 进入系统监控主循环（memory health check）
 *
 * 【任务关系图】
 *
 *   app_main()
 *       │
 *       ├─▶ view_boot_show()          ← 显示开机动画（同步，在主任务直接调用）
 *       │
 *       ├─▶ xTaskCreate(power_music_task, Core1, prio5)
 *       │         └─ 播放开机音效 (/spiffs/sword.pcm)
 *       │             完成后 xEventGroupSetBits(START_MUSIC_COMPLETED)
 *       │
 *       ├─▶ xTaskCreate(main_page_task, Core0, prio5)
 *       │         └─ 等待 START_MUSIC_COMPLETED 位
 *       │             → view_main_show()  ← 切换到主界面
 *       │
 *       └─▶ while(1) { display_memory_usage(); vTaskDelay(5s); }
 *
 * 【为什么两个任务分别绑定 Core 0 和 Core 1？】
 *   - LVGL 渲染任务（esp_lvgl_port）默认运行在 Core 0。
 *     将 main_page_task 也固定在 Core 0，可确保 view_main_show()
 *     结束后任务删除时不会与 LVGL 任务产生调度竞争。
 *   - power_music_task 使用 I2S DMA，将其绑定到 Core 1 可避免
 *     音频播放期间与 LVGL 占用同一 CPU 导致帧率下降。
 *
 * @author Team
 * @date 2026-04-09
 */

#include <stdio.h>
#include "esp32_s3_szp.h"  /* BSP 层：所有硬件驱动的统一入口 */
#include "app_ui.h"        /* APP 层对外接口：view_boot_show, view_main_show, ai_xxx 函数 */
#include "nvs_flash.h"     /* ESP-IDF NVS（Non-Volatile Storage）Flash 操作 API */
#include <esp_system.h>    /* heap_caps_xxx 内存查询 API */

/**
 * 全局事件组句柄，用于任务间同步信号。
 *
 * 当前已定义事件位（见 esp32_s3_szp.h）：
 *   - START_MUSIC_COMPLETED (bit 0)：开机音乐播放完毕，通知 main_page_task 切换 UI
 *
 * 为什么用事件组而不用信号量？
 *   EventGroup 允许多个任务同时等待同一个事件位（广播语义），
 *   而二值信号量的 Take 会消耗信号，只能通知单个等待者。
 *   如果将来需要多处等待"音乐完成"，事件组比信号量更灵活。
 */
EventGroupHandle_t my_event_group;

/** 日志 TAG，出现在串口日志中，格式：I (xxx) MAIN: ... */
static const char *TAG = "MAIN";

/**
 * @brief 打印当前 DRAM 与 PSRAM 的使用情况
 *
 * 用于系统运行时监控内存健康状态，每 5 秒在 app_main 循环中调用一次。
 *
 * 【为什么需要分开统计 DRAM 和 PSRAM？】
 *   ESP32-S3 有两种堆内存：
 *     - DRAM（内部 RAM）：速度快，约 512 KB，用于栈、关键数据、DMA 缓冲
 *     - PSRAM（外部 SPIRAM）：速度略慢，8 MB，用于图像缓冲、音频缓冲等大块内存
 *   如果 DRAM 使用率 > 90%，系统可能发生栈溢出或 malloc 失败。
 *   如果 PSRAM 最大空闲块 < 预期缓冲大小，下一次开启摄像头/音乐可能失败。
 *
 * 【largest_free_block vs free_size】
 *   free_size 是所有空闲碎片之和，largest_free_block 是最大的连续空闲块。
 *   内存碎片化严重时，free_size 可能很大但所有 malloc(大块) 都会失败。
 *   因此 largest_free_block 比 free_size 更能反映实际可用性。
 */
static void display_memory_usage(void)
{
    /* heap_caps_get_total_size / heap_caps_get_free_size 是线程安全的 */
    size_t total_dram  = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
    size_t free_dram   = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t used_dram   = total_dram - free_dram;   /* 已用 = 总量 - 空闲 */

    size_t total_psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    size_t free_psram  = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t used_psram  = total_psram - free_psram;

    /* 最大连续空闲块，用于判断碎片化程度 */
    size_t dram_largest  = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t psram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);

    /* 计算使用率百分比（cast 到 float 以保留小数位） */
    float dram_pct  = (float)used_dram  / total_dram  * 100.0f;
    float psram_pct = (float)used_psram / total_psram * 100.0f;

    ESP_LOGI(TAG,
             "DRAM  total=%zu used=%zu free=%zu largest_block=%zu",
             total_dram, used_dram, free_dram, dram_largest);
    ESP_LOGI(TAG, "DRAM  used=%.2f%%", dram_pct);
    ESP_LOGI(TAG,
             "PSRAM total=%zu used=%zu free=%zu largest_block=%zu",
             total_psram, used_psram, free_psram, psram_largest);
    ESP_LOGI(TAG, "PSRAM used=%.2f%%", psram_pct);
}

/**
 * @brief 主界面任务：等待开机音乐播放完成后切换到主界面
 *
 * 【任务生命周期】
 *   创建 → xEventGroupWaitBits 阻塞 → 音乐完成后唤醒 → view_main_show() → vTaskDelete()
 *   该任务是"一次性任务"，完成 UI 切换后立即自删除，不再占用任务栈。
 *
 * 【为什么要等 START_MUSIC_COMPLETED 而不直接延时？】
 *   开机音乐时长可能因 PCM 文件大小变化。使用事件组而非固定 vTaskDelay，
 *   确保 UI 切换精确发生在音乐结束后，而非提前或等太久。
 *
 * 【xEventGroupWaitBits 参数说明】
 *   pdFALSE (第3个参数): 等待返回后不清除事件位，允许其他任务复用该事件
 *   pdFALSE (第4个参数): 等待"任意一个"位满足（这里只有一位，无区别）
 *   portMAX_DELAY: 永久阻塞，直到事件位被置位
 *
 * @param pvParameters FreeRTOS 任务参数（未使用）
 */
static void main_page_task(void *pvParameters)
{
    /* 阻塞等待开机音乐完成事件位（不清除该位，供其他任务复用） */
    xEventGroupWaitBits(my_event_group, START_MUSIC_COMPLETED,
                        pdFALSE, pdFALSE, portMAX_DELAY);
    /* 切换主界面：在 LVGL 任务上下文中构建背景、图标、状态栏 */
    view_main_show();
    /* 自删除本任务，释放 4 KB 任务栈 */
    vTaskDelete(NULL);
}

/**
 * @brief 程序主入口
 *
 * 按顺序完成 NVS、I2C、外设、LVGL 初始化，然后创建 FreeRTOS 任务并进入
 * 内存监控循环。所有任务线程安全，主循环仅做状态打印，不执行业务逻辑。
 *
 * 【初始化顺序说明】
 *   1. nvs_flash_init()   ← 必须最先初始化，WiFi/BT 驱动依赖 NVS 存储配置
 *   2. bsp_i2c_init()     ← I2C 总线初始化，QMI8658 / PCA9557 均挂在此总线
 *   3. qmi8658_device_init() ← 可选，失败不中断启动（传感器硬件可能未焊接）
 *   4. pca9557_init()     ← IO 扩展芯片，控制 camera/audio 电源使能引脚
 *   5. bsp_lvgl_start()   ← 初始化 SPI LCD + LVGL + 触摸屏 + lvgl_port 任务
 *   6. bsp_spiffs_mount() ← 挂载 SPIFFS 分区读取 sword.pcm 开机音乐
 *   7. bsp_codec_init()   ← ES8311 音频编解码器，需要先有 SPIFFS（不严格要求）
 *
 * 【FEATURE_MUSIC_EN 条件编译】
 *   SPIFFS 和 codec 初始化被包裹在 #if FEATURE_MUSIC_EN 中，
 *   当功能关闭时不执行，节省约 30 ms 的启动时间和少量内存。
 *
 * 【主循环为什么只打印内存？】
 *   所有业务逻辑都在独立 FreeRTOS 任务中运行，app_main 本身实际上
 *   会成为 "main" 任务，继续运行。若它执行 return 则该任务被删除，
 *   但全局状态不会受影响。这里让它保持运行并监控内存，方便调试。
 */
void app_main(void)
{
    /* ---- NVS 初始化：若分区已满或版本不匹配则擦除重建 ----
     * nvs_flash_init() 可能返回以下错误：
     *   ESP_ERR_NVS_NO_FREE_PAGES   : NVS 分区没有空闲页（存储满了）
     *   ESP_ERR_NVS_NEW_VERSION_FOUND: NVS 格式版本与当前不兼容
     * 两种情况都通过 nvs_flash_erase() 格式化后重新初始化。
     * 注意：擦除会清空所有已保存的 WiFi 密码！*/
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);  /* 初始化彻底失败则 panic（不可恢复） */

    bsp_i2c_init();  /* I2C 总线初始化：SDA=GPIO1, SCL=GPIO2，400 kHz 快速模式 */

    /* QMI8658 姿态传感器初始化（挂载到 I2C 总线）
     * 失败时仅打印警告，不中断启动——有些出厂板子可能没有焊接该芯片，
     * 或者地址配置不同，这种情况只是姿态应用不可用, 其他功能正常。 */
    if (qmi8658_device_init() != ESP_OK) {
        ESP_LOGW(TAG, "QMI8658 init failed, attitude app will be unavailable");
    }

    pca9557_init();   /* IO 扩展芯片 PCA9557 初始化（用于 PA 使能、摄像头供电等）*/
    bsp_lvgl_start(); /* LCD SPI 初始化 + LVGL 缓存分配 + lvgl_port 渲染任务启动 */

#if FEATURE_MUSIC_EN
    bsp_spiffs_mount(); /* 挂载 SPIFFS 分区（分区名 "storage"），读取 sword.pcm 开机音乐 */
    bsp_codec_init();   /* 初始化 ES8311 编解码器（I2S + I2C 配置，采样率 44100 Hz） */
#endif

    view_boot_show(); /* 在屏幕中央显示旋转 Logo 开机动画（LVGL 动画，5 圈后停止）*/

    /* 创建跨任务事件组（在 xTaskCreate 之前创建，确保任务启动时可立即访问）*/
    my_event_group = xEventGroupCreate();

    /* 开机音乐任务（Core 1，优先级 5）
     * 职责：从 SPIFFS 读取 sword.pcm → bsp_i2s_write → 置位 START_MUSIC_COMPLETED
     * 绑定 Core 1 以避免与 LVGL 渲染任务（Core 0）抢占 CPU 导致 LCD 刷新卡顿 */
    xTaskCreatePinnedToCore(power_music_task, "power_music_task",
                            4 * 1024, NULL, 5, NULL, 1);

    /* 主界面任务（Core 0，优先级 5）
     * 职责：阻塞等待音乐完成 → view_main_show() → 自删除
     * 绑定 Core 0 以便与 LVGL 渲染任务协同（同核调度，减少缓存竞争）*/
    xTaskCreatePinnedToCore(main_page_task,   "main_page_task",
                            4 * 1024, NULL, 5, NULL, 0);

    /* 主循环：每 5 秒打印一次内存使用情况，不执行任何业务逻辑
     * vTaskDelay 使主任务阻塞，让出 CPU 给其他更高优先级任务 */
    while (true) {
        display_memory_usage();
        vTaskDelay(pdMS_TO_TICKS(5 * 1000));  /* pdMS_TO_TICKS 将毫秒转换为 Tick 数 */
    }
}
