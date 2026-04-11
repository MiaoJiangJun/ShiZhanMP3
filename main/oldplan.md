# 相册视频播放功能添加计划

> 本文档为新功能计划，旧录制计划（AVI+Audio）已实现，保留于下方供参考。

---

## 一、功能概述

相册（`build_album_list` / `btn_album_open_cb`）目前只显示 JPEG 照片。  
本次在 `ui_camera.c` 中新增视频播放能力：
1. 相册列表同时显示 `.avi` 视频文件（`LV_SYMBOL_VIDEO` 图标区别照片）
2. 点击视频文件进入全屏播放界面（MJPEG 逐帧解码 + PCM 音频输出）
3. 播放界面包含：视频画面、退出按钮、进度条（可拖动 seek）、音量加减按钮（点击弹出当前音量标签）

---

## 二、AVI 格式兼容性确认

录制的 AVI 格式完全已知，直接复用现有宏：

| 宏/偏移 | 值 | 用途 |
|---------|-----|------|
| `AVI_AVIH_OFFSET + 16` | 48 | 读取 `dwTotalFrames`（总帧数） |
| `AVI_AVIH_OFFSET` | 32 | 读取 `dwMicroSecPerFrame`（帧间隔，推算 FPS） |
| `AVI_AUDIO_STRH_OFFSET + 24` | 256 | 读取音频 `dwRate`（=8000） |
| `AVI_MOVI_OFFSET + 12` | 324 | 第一个数据 chunk 起始偏移 |
| `00dc` | FOURCC | MJPEG 视频帧 chunk |
| `01wb` | FOURCC | PCM 音频 chunk（16-bit, 2ch, 8kHz） |

无需新增 AVI 解析库，直接顺序读取 LIST movi 后的 chunk 流即可。

---

## 三、新增全局变量

```c
// ---- 视频播放器 ----
typedef enum { VID_IDLE, VID_PLAYING, VID_PAUSED, VID_STOPPING } vid_state_t;
static volatile vid_state_t vid_state         = VID_IDLE;
static char                 vid_filepath[64];  // 待播放文件路径
static uint32_t             vid_total_frames   = 0;      // avih.dwTotalFrames
static volatile uint32_t    vid_cur_frame      = 0;      // 已播放帧计数
static uint32_t             vid_usec_per_frame = 66667;  // 帧间隔（微秒）
static uint32_t             vid_audio_rate     = 8000;   // 音频采样率
static uint8_t              g_video_volume     = 50;     // 当前音量 0-100

// idx1 帧偏移表（播放侧，仅存视频帧在文件中的偏移）
// 每条 4 字节，5分钟@15fps ≈ 4500帧 ≈ 18KB，从 PSRAM 分配
static uint32_t *vid_frame_offsets = NULL;  // vid_frame_offsets[i] = 该帧相对 AVI_MOVI_OFFSET 的偏移

// 任务与缓冲
static TaskHandle_t          vid_decode_task = NULL;  // MJPEG 解码任务句柄
static TaskHandle_t          vid_audio_task  = NULL;  // 音频输出任务句柄
static StreamBufferHandle_t  vid_audio_buf   = NULL;  // 音频 StreamBuffer（8KB）
static uint8_t              *vid_rgb_buf     = NULL;  // RGB565 解码输出（PSRAM，150KB）

// LVGL UI
static lv_obj_t    *vid_viewer_obj      = NULL;  // 全屏播放器容器
static lv_obj_t    *vid_img_obj         = NULL;  // 视频帧 lv_img
static lv_img_dsc_t vid_img_dsc;
static lv_obj_t    *vid_progress_slider = NULL;  // 进度条（0-1000）
static lv_obj_t    *vid_vol_popup       = NULL;  // 音量弹出标签
static lv_timer_t  *vid_vol_timer       = NULL;  // 音量标签自动隐藏定时器
static lv_timer_t  *vid_progress_timer  = NULL;  // 进度条定时刷新（每200ms）

// seek 请求（解码任务检测）
static volatile bool     vid_seek_requested    = false;
static volatile uint32_t vid_seek_target_frame = 0;

// ---- idx1 录制侧（写入时积累，finalize 时一次性写入文件尾）----
typedef struct {
    uint8_t  ckid[4];    // "00dc" 或 "01wb"
    uint32_t dwFlags;    // 0x10=KEYFRAME（视频帧），0x00（音频）
    uint32_t dwOffset;   // chunk 起始相对 AVI_MOVI_OFFSET 的偏移（字节）
    uint32_t dwLength;   // chunk 数据大小（不含 header 和对齐字节）
} avi_idx1_entry_t;      // 16 字节/条

static avi_idx1_entry_t *s_idx1_buf      = NULL;  // PSRAM，录制期间积累索引
static uint32_t          s_idx1_count    = 0;     // 已写条目数
static uint32_t          s_idx1_capacity = 0;     // 已分配条目上限
#define IDX1_MAX_ENTRIES  10000   // 5min@15fps: ~4500视频+~4500音频 = 约9000条，留余量
```

---

## 四、UI 布局（320×240 屏）

```
+----------------------------------+  y=0
|                                  |
|    视频帧画面区 (320 × 200)      |
|    lv_img，铺满此区域            |
|                                  |
+----------------------------------+  y=200
| [<退出]  [==进度条========]  [-][+] | h=20（y=200~220）
| 半透明黑色底栏，纵向居中          |
+----------------------------------+  y=220
|       （底栏延伸区，20px）        | h=20（y=220~240）
+----------------------------------+  y=240
        ↑ 音量弹出标签：
        点击 [-]/[+] 时在底栏上方弹出
        "音量: XX"，2秒后自动隐藏
```

**控件尺寸参考**：
- 退出按钮：50×40，`LV_ALIGN_BOTTOM_LEFT(0, 0)`
- 进度 slider：宽 190px，高 20px，居中对齐
- 音量减 `[-]`：34×40，右侧 -68 偏移
- 音量加 `[+]`：34×40，右侧 -34 偏移（`LV_ALIGN_BOTTOM_RIGHT`）
- 音量弹出标签：`lv_label`，初始 `LV_OBJ_FLAG_HIDDEN`，位于 slider 上方约 y=178

---

## 五、任务设计

### 5.1 解码任务 `task_video_decode()`（Core 1，优先级 5）

```
① fopen(vid_filepath)
② 读取 AVI 头：总帧数、帧间隔、音频采样率
   fseek(fp, AVI_AVIH_OFFSET,      SEEK_SET); fread → dwMicroSecPerFrame
   fseek(fp, AVI_AVIH_OFFSET + 16, SEEK_SET); fread → dwTotalFrames
   fseek(fp, AVI_AUDIO_STRH_OFFSET + 24, SEEK_SET); fread → vid_audio_rate
③ 读取 idx1 索引，建立 vid_frame_offsets 表：
   // 扫描 movi 列表之后找到 "idx1" chunk
   fseek(fp, AVI_MOVI_OFFSET + 4, SEEK_SET); fread → movi_size
   fseek(fp, AVI_MOVI_OFFSET + 8 + movi_size, SEEK_SET);  // 跳过 movi 到 idx1
   // 读 "idx1" FOURCC + size，分配 vid_frame_offsets[vid_total_frames]
   // 遍历 idx1 条目，只提取 ckid=="00dc" 的 dwOffset 填入 vid_frame_offsets
④ bsp_codec_set_fs(vid_audio_rate, 16, I2S_SLOT_MODE_STEREO)
   bsp_codec_mute_set(false)
   bsp_codec_volume_set(g_video_volume, NULL)
⑤ 创建 vid_audio_buf（8KB StreamBuffer）
⑥ xTaskCreatePinnedToCore(task_video_audio, ...)  // Core 0，优先级 6
⑦ fseek(fp, 324, SEEK_SET)   // 定位到第一个 chunk
⑧ 循环：
   a. 读取 chunk FOURCC + size
   b. "00dc"：
        - malloc jpg_buf（chunk_size）
        - fread 读取 JPEG 数据
        - free(jpg_buf) 后用 vid_rgb_buf 接收解码输出
        - esp_jpeg_decode → RGB565 写入 vid_rgb_buf
        - lvgl_port_lock → lv_img_set_src(vid_img_obj, &vid_img_dsc) → lvgl_port_unlock
        - vid_cur_frame++
        - 帧间距控制：vTaskDelay 补足 usec_per_frame / 1000 ms
   c. "01wb"：
        - fread PCM → xStreamBufferSend(vid_audio_buf, ..., 100ms timeout)
        - AVI 2B 对齐跳过
   d. 其他 FOURCC：fseek 跳过
   e. 检测 vid_seek_requested：执行 seek（见六）
   f. 检测 vid_state == VID_STOPPING 或 VID_PAUSED：
        PAUSED 时循环等待；STOPPING 时 break

⑧ 清理：fclose → vid_state = VID_STOPPING → 等待音频任务退出
   → vStreamBufferDelete(vid_audio_buf)
   → bsp_codec_mute_set(true)
   → LVGL 删除 viewer_obj（lvgl_port_lock 保护）
   → vid_decode_task = NULL → vTaskDelete
```

### 5.2 音频输出任务 `task_video_audio()`（Core 0，优先级 6）

```c
while (vid_state != VID_STOPPING) {
    if (vid_state == VID_PAUSED) { vTaskDelay(20ms); continue; }
    uint8_t chunk[2048];
    size_t got = xStreamBufferReceive(vid_audio_buf, chunk, sizeof(chunk), 100ms);
    if (got > 0) {
        size_t written;
        bsp_i2s_write(chunk, got, &written, 200ms);
    }
}
vid_audio_task = NULL;
vTaskDelete(NULL);
```

---

## 六、进度 Seek 实现（idx1 索引直查）

录制时已在文件尾写入标准 `idx1` 索引块（见第十四节），播放侧在 `task_video_decode` 启动时一次性将所有 `00dc` 条目的 `dwOffset` 读入 `vid_frame_offsets[]`，seek 时 **O(1)** 直接定位：

```c
// 在解码循环内检测到 vid_seek_requested 时执行：
uint32_t tgt = vid_seek_target_frame;
if (tgt >= vid_total_frames) tgt = vid_total_frames - 1;

// 直接从索引表取偏移，换算为文件绝对位置
long chunk_pos = (long)(AVI_MOVI_OFFSET + vid_frame_offsets[tgt]);
fseek(fp, chunk_pos, SEEK_SET);

// 清空音频 StreamBuffer 防止残留杂音
vStreamBufferDelete(vid_audio_buf);
vid_audio_buf = xStreamBufferCreate(8 * 1024, 1);

vid_cur_frame = tgt;
vid_seek_requested = false;
```

**优点**：
- 无 MJPEG 帧大小不均导致的估算偏差，帧精确定位
- 无需任何扫描循环，seek 延迟 < 1ms
- 代码量比线性扫描方案减少约 60 行

---

## 七、进度条定时刷新

注册 LVGL timer（200ms），在 LVGL 上下文中（无需加锁）更新 slider：
```c
static void vid_progress_timer_cb(lv_timer_t *t) {
    if (!vid_progress_slider || vid_total_frames == 0) return;
    int progress = (int)((int64_t)vid_cur_frame * 1000 / vid_total_frames);
    lv_slider_set_value(vid_progress_slider, progress, LV_ANIM_ON);
}
```

---

## 八、音量控制逻辑

```c
static void show_vid_vol_popup(void) {
    char buf[16];
    snprintf(buf, sizeof(buf), "音量: %d", (int)g_video_volume);
    lv_label_set_text(vid_vol_popup, buf);
    lv_obj_clear_flag(vid_vol_popup, LV_OBJ_FLAG_HIDDEN);
    if (vid_vol_timer) lv_timer_del(vid_vol_timer);
    vid_vol_timer = lv_timer_create(vid_vol_timer_cb, 2000, NULL);
    lv_timer_set_repeat_count(vid_vol_timer, 1);  // 只触发一次
}

static void btn_vid_vol_minus_cb(lv_event_t *e) {
    if (g_video_volume >= 10) g_video_volume -= 10;
    else g_video_volume = 0;
    bsp_codec_volume_set(g_video_volume, NULL);
    show_vid_vol_popup();
}

static void btn_vid_vol_plus_cb(lv_event_t *e) {
    if (g_video_volume <= 90) g_video_volume += 10;
    else g_video_volume = 100;
    bsp_codec_volume_set(g_video_volume, NULL);
    show_vid_vol_popup();
}
```

---

## 九、退出与清理 `btn_vid_back_cb()`

```c
static void btn_vid_back_cb(lv_event_t *e) {
    vid_state = VID_STOPPING;
    // 不在 LVGL 事件中等待任务退出（会阻塞 LVGL），
    // 解码任务检测到 VID_STOPPING 后自行清理删除 viewer_obj
    // 此处不做阻塞等待
}
```

解码任务退出时在任务内部负责：
1. 发送 VID_STOPPING → 音频任务退出
2. `lvgl_port_lock` → `lv_obj_del(vid_viewer_obj)` → `lvgl_port_unlock`
3. 清理 timer、释放缓冲、`vid_viewer_obj = NULL`
4. `view_task_running = false`（复用已有标志通知 `task_process_camera` 可以退出）

---

## 十、`build_album_list()` 修改

```c
// 扫描时追加 .avi 文件分支：
if (strcmp(ext, ".avi") == 0 || strcmp(ext, ".AVI") == 0) {
    lv_obj_t *btn = lv_list_add_btn(list, LV_SYMBOL_VIDEO, ent->d_name);
    lv_obj_add_event_cb(btn, album_video_btn_cb, LV_EVENT_CLICKED, NULL);
    has_items = true;
}
```

新增 `album_video_btn_cb()` → 记录 `vid_filepath` → `open_video_player()`

---

## 十一、`open_video_player()` 函数

1. 检查 `view_task_running` 防重入
2. 分配 `vid_rgb_buf`（150KB PSRAM）
3. 创建全屏 `vid_viewer_obj`（黑色背景）
4. 创建 `vid_img_obj`（320×200，y=0）
5. 初始化 `vid_img_dsc`（同 `viewer_img_dsc` 格式）
6. 创建底部控制栏（半透明黑色容器，高40px，y=200）：
   - 退出按钮、进度 slider、音量减/加按钮
7. 创建音量弹出标签（初始隐藏，y≈178）
8. 注册 `vid_progress_timer`（200ms）
9. 初始化播放状态变量
10. `view_task_running = true`
11. `xTaskCreatePinnedToCore(task_video_decode, "task_video_dec", 12*1024, NULL, 5, &vid_decode_task, 1)`

---

## 十二、文件修改摘要

### 播放侧（新增）

| 位置 | 修改内容 |
|------|---------|
| 全局变量区（`ui_camera.c` 顶部） | 新增视频播放器状态、idx1 条目结构体及录制缓冲、LVGL 对象、任务句柄等变量 |
| `build_album_list()` | 增加 `.avi` 扫描分支 |
| `album_video_btn_cb()` | 新增，记录路径并进入播放器 |
| `open_video_player()` | 新增，创建全屏播放 UI |
| `task_video_decode()` | 新增，读 idx1 建表 + AVI 顺序解析 + MJPEG 解码 + 帧显示 |
| `task_video_audio()` | 新增，StreamBuffer → bsp_i2s_write |
| `btn_vid_back_cb()` | 新增，标记 VID_STOPPING |
| `btn_vid_vol_plus/minus_cb()` | 新增，音量增减 |
| `show_vid_vol_popup()` / `vid_vol_timer_cb()` | 新增，音量弹出 |
| `vid_progress_timer_cb()` | 新增，进度刷新 |
| `vid_progress_slider_cb()` | 新增，进度拖动 seek（O(1) 索引查表） |

### 录制侧（修改，以支持 idx1）

| 位置 | 修改内容 |
|------|---------|
| 全局变量区 | 新增 `avi_idx1_entry_t`、`s_idx1_buf`、`s_idx1_count`、`s_idx1_capacity`、`IDX1_MAX_ENTRIES` |
| `avi_write_header()` | `avih.dwFlags` 由 `0` 改为 `0x10`（`AVIF_HASINDEX`），其余不变 |
| `task_record_write()` | 每次成功写入 `00dc` 或 `01wb` chunk 后，追加一条 `s_idx1_buf[]` 记录 |
| `btn_record_cb()` 开始录制分支 | 分配 `s_idx1_buf`（PSRAM，160KB），初始化 `s_idx1_count=0` |
| `avi_finalize()` | 末尾追加写入 `idx1` chunk（`"idx1"` + size + entries），然后释放 `s_idx1_buf` |

---

## 十三、关键注意事项

1. **内存**：
   - 录制侧：`s_idx1_buf` 160KB（PSRAM），仅录制期间存在，finalize 后立即释放
   - 播放侧：`vid_rgb_buf` 150KB（PSRAM）+ `vid_frame_offsets` ~18KB（PSRAM）+ `vid_audio_buf` 8KB
   - MJPEG 帧临时 buf 逐帧 malloc/free，峰值约 30KB
   - 合计峰值约 206KB PSRAM，设备有 8MB 无压力
2. **I2S 配置冲突**：播放视频时需调 `bsp_codec_set_fs(8000, 16, STEREO)` 重配音频输出；不允许同时录制和播放视频（相册打开时相机处于 IDLE 状态，不会并发）
3. **view_task_running**：视频播放任务退出时需将此标志置 false，`task_process_camera` 退出时会等待它
4. **暂停时 I2S 静音**：`VID_PAUSED` 状态下音频任务停止读取 StreamBuffer，I2S 会输出静默（DMA buffer 耗尽后自动静音，ESP-IDF 行为）
5. **idx1 dwOffset 约定**：`dwOffset = 该 chunk "FOURCC" 字段在文件中的绝对偏移 - AVI_MOVI_OFFSET`，与 VLC/Windows Media Player 的读取规范一致
6. **旧文件兼容**：已录制的无 idx1 的旧 AVI 文件，`task_video_decode` 在读 idx1 失败时自动降级为顺序播放（不支持 seek），无需额外处理

---

## 十四、录制侧 idx1 改动详解

### 14.1 `avi_write_header()` — avih.dwFlags 修改

将第 `dwFlags` 字段由 `0` 改为 `0x10`（`AVIF_HASINDEX`），告知播放器文件末尾有 idx1。

```c
// 修改前：
write_u32le(fp, 0);           // dwFlags
// 修改后：
write_u32le(fp, 0x10);        // dwFlags = AVIF_HASINDEX
```

### 14.2 `task_record_write()` — 写 chunk 后追加索引条目

每次成功写入 `00dc` 或 `01wb` 时，在条目数未到上限时追加一条记录：

```c
// 追加索引（在 fwrite 成功、归还 free_queue 之前）
if (s_idx1_buf != NULL && s_idx1_count < s_idx1_capacity) {
    avi_idx1_entry_t *e = &s_idx1_buf[s_idx1_count++];
    memcpy(e->ckid, "00dc", 4);          // 或 "01wb"
    e->dwFlags  = 0x10;                  // KEYFRAME（视频），0x00（音频）
    e->dwOffset = (uint32_t)(chunk_file_pos - AVI_MOVI_OFFSET); // chunk FOURCC 的绝对偏移 - AVI_MOVI_OFFSET
    e->dwLength = (uint32_t)chunk_data_size;
}
```

`chunk_file_pos` = 写 FOURCC 之前的 `ftell(avi_fp)`（即该 chunk 头部在文件中的偏移）。

### 14.3 `btn_record_cb()` 开始录制分支 — 分配 idx1 缓冲

```c
// 在 avi_write_header → rec_state = REC_RECORDING 之前：
s_idx1_buf = heap_caps_malloc(IDX1_MAX_ENTRIES * sizeof(avi_idx1_entry_t), MALLOC_CAP_SPIRAM);
if (s_idx1_buf == NULL) {
    ESP_LOGW(TAG, "idx1 buf alloc failed, seek will be unavailable");
}
s_idx1_count    = 0;
s_idx1_capacity = (s_idx1_buf != NULL) ? IDX1_MAX_ENTRIES : 0;
```

### 14.4 `avi_finalize()` — 写入 idx1 chunk 并释放缓冲

在现有所有回填逻辑完成、`fclose` 之前：

```c
// 写 idx1 到文件末尾（seek 到 file_end）
if (s_idx1_buf != NULL && s_idx1_count > 0) {
    fseek(avi_fp, file_end, SEEK_SET);
    uint32_t idx1_data_size = s_idx1_count * 16u;
    write_fourcc(avi_fp, "idx1");
    write_u32le(avi_fp, idx1_data_size);
    fwrite(s_idx1_buf, 16, s_idx1_count, avi_fp);
    // 更新 RIFF 总大小（idx1 写入后 file_end 增加）
    long new_end = ftell(avi_fp);
    fseek(avi_fp, AVI_RIFF_SIZE_OFFSET, SEEK_SET);
    write_u32le(avi_fp, (uint32_t)(new_end - 8));
    ESP_LOGI(TAG, "idx1 written: %"PRIu32" entries, %"PRIu32" bytes", s_idx1_count, idx1_data_size);
}
if (s_idx1_buf != NULL) {
    heap_caps_free(s_idx1_buf);
    s_idx1_buf      = NULL;
    s_idx1_count    = 0;
    s_idx1_capacity = 0;
}
// 然后 fclose(avi_fp)
```

---

---

# 电子流体模拟器改造计划（view_attitude 重写）

> 将姿态 app（`view_attitude.c`）改造为基于 FLIP 粒子流体算法的液体模拟器，液体随板卡晃动而真实流动。

---

## 一、功能概述

点击姿态应用图标后，全屏显示一片蓝色流体（约占屏幕下半部分）；倾斜/晃动板卡，流体在重力牵引下向低侧聚集，具备真实水面波动和惯性效果。界面仅有一个半透明返回按钮（左上角）。

---

## 二、核心算法来源：`bottle_of_ocean5-main/flip.cpp`

该开源工程使用 **FLIP（Fluid Implicit Particles）粒子-网格流体算法**，是 PIC 与 FLIP 的混合方案，具备真实不可压缩流体表现。

关键结论：
- `flip.h / flip.cpp` 为**纯 C**（仅依赖 `<math.h> <stdlib.h> <string.h>`），**无任何 Arduino 依赖**，可直接移植进 ESP-IDF 工程
- 对外 API 极简，只需 4 个函数：

| 函数 | 说明 |
|------|------|
| `flip_create(sim_w, sim_h, W, H, fill_ratio)` | 创建模拟器，内部一次性分配所有缓冲 |
| `flip_step(f, dt, gx, gy)` | 推进一帧，`gx/gy` 为重力分量（归一化 g 单位） |
| `flip_get_led_grid(f, grid, W, H)` | 输出 W×H 密度网格，每格值域约 [0, 20] |
| `flip_destroy(f)` | 释放所有内存 |

- `flip_set_gravity_scale(f, 9.81f)` 设置重力缩放，传入的 gx/gy 为 **g 单位**（0~1.5）

---

## 三、模拟网格与屏幕分辨率映射

屏幕 320×240，两套备选方案：

| 方案 | 模拟网格 | 每格像素 | 模拟内存（PSRAM） | 渲染负载 | 视觉效果 |
|------|---------|---------|----------------|---------|---------|
| A（保守） | **40×30** | 8×8 px | ~70 KB | 极低 | 较粗糙 |
| **B（推荐）** | **80×60** | **4×4 px** | **~350 KB PSRAM** | **中等** | **细腻** |

选择 **方案 B（80×60）**，设备有 8 MB PSRAM，350 KB 无压力。

---

## 四、重力数据获取

**来源**：已有 QMI8658（`attitude_ctrl`） → `qmi8658_fetch_angleFromAcc()` 读倾角

**转换公式**（角度 → g 单位重力分量，无需额外驱动修改）：
```c
// AngleX/AngleY 单位：度（°），输出为归一化 g（传给 flip_step）
float gx = sinf(qmi.AngleX * (M_PI / 180.0f));  // 范围约 [-1, 1]
float gy = sinf(qmi.AngleY * (M_PI / 180.0f));
```
数学正确性：加速度计静止测量的倾角 θ，水平分量即 g·sin(θ)。

**问题**：现有定时器 200 ms/次（5 Hz），流体需要 30 fps 读取。

**解决方案（最小改动）**：在 `attitude_ctrl.h/c` 新增一个原子读接口，供模拟任务直接轮询，不走 LVGL timer：

```c
// attitude_ctrl.h 新增（2 行）
typedef struct { float gx; float gy; bool valid; } fluid_grav_t;
fluid_grav_t attitude_ctrl_get_grav(void);  // 线程安全，任意任务可调用
```
`attitude_ctrl.c` 中维护 `volatile float s_gx, s_gy; volatile bool s_grav_valid;`，在原 200 ms 定时器中更新（保持现有频率；晃动感知延迟约 200 ms，若效果不佳可将定时器改为 33 ms）。

---

## 五、任务架构

```
[LVGL 主任务]            [流体模拟任务  Core 1, Prio 5]
    |                           |
    | view_attitude_show()      |
    |──启动──────────────────→  ① flip_create(80×60, fill=0.4)
    |                           ② 分配 rgb565_buf[320×240×2] (PSRAM)
    |                           ③ 构建颜色 LUT（256 级）
    |                           ④ 循环 @30 fps:
    |                           │  vTaskDelayUntil(33ms)
    |                           │  grav = attitude_ctrl_get_grav()
    |                           │  flip_step(f, 1/30, grav.gx, grav.gy)
    |                           │  flip_get_led_grid → density_grid
    |                           │  s_render_to_buf()（density→rgb565_buf）
    |                           │  lvgl_port_lock
    |                           │  lv_obj_invalidate(s_canvas)
    |                           │  lvgl_port_unlock
    |                           │  检测 s_stop_flag → break
    |                           ⑤ 清理：flip_destroy; heap_caps_free(buf)
    | s_btn_back_cb()──→ stop   │  lvgl_port_lock→lv_obj_del→unlock
    |   s_stop_flag=true        ⑥ vTaskDelete(NULL)
```

---

## 六、渲染管线（密度 → RGB565 画面）

### 6.1 颜色 LUT（任务初始化时一次性计算）

| 密度值 | 含义 | 颜色（RGB888） |
|--------|------|---------------|
| 0.0    | 无水 / 背景 | #0A1628（极深蓝） |
| 0.3    | 水面边缘 | #0D3A6B |
| 1.0    | 标准水体 | #1565C0 |
| 2.0+   | 密集水 | #29B6F6（亮蓝） |

256 级线性插值，预计算为 `uint16_t s_color_lut[256]`（0.5 KB，内部 RAM）。

### 6.2 单帧渲染伪代码

```c
// density_grid[x*60+y]，值域 [0, 20]（LED_VAL_MAX_F = 20）
for (int cx = 0; cx < 80; cx++) {
    for (int cy = 0; cy < 60; cy++) {
        float d = density_grid[cx * 60 + cy];
        d = fmaxf(0.f, fminf(d, 20.f));
        uint8_t idx = (uint8_t)(d * 255.f / 20.f);  // 归一化 [0,255]
        uint16_t px  = s_color_lut[idx];
        int px_x = cx * 4, px_y = cy * 4;
        for (int dy = 0; dy < 4; dy++)
            for (int dx = 0; dx < 4; dx++)
                s_rgb565_buf[(px_y+dy)*320 + (px_x+dx)] = px;
    }
}
```

### 6.3 LVGL Canvas 接入方式

```c
// view_attitude_show() 初始化时：
s_canvas = lv_canvas_create(lv_scr_act());
lv_canvas_set_buffer(s_canvas, s_rgb565_buf, 320, 240, LV_IMG_CF_TRUE_COLOR);
lv_obj_set_size(s_canvas, 320, 240);
lv_obj_align(s_canvas, LV_ALIGN_TOP_LEFT, 0, 0);

// 模拟任务每帧写入 s_rgb565_buf 后：
lvgl_port_lock(portMAX_DELAY);
lv_obj_invalidate(s_canvas);   // 通知 LVGL 重绘
lvgl_port_unlock();
```

---

## 七、UI 布局（320×240）

```
+----------------------------------+  y=0
|  [← 返回]                       |  ← 半透明黑底按钮（50×40，左上角）
|                                  |
|   LVGL Canvas 320×240（全屏）    |
|   [流体渲染画面]                  |
|                                  |
+----------------------------------+  y=240
```

返回按钮在 canvas 之上（z-order 更高），点击后设 `s_stop_flag = true`。

---

## 八、文件变更摘要

### 8.1 新增文件

| 路径 | 说明 |
|------|------|
| `main/sim/flip.h` | 从 `bottle_of_ocean5-main/flip.h` 直接复制 |
| `main/sim/flip.cpp` | 从 `bottle_of_ocean5-main/flip.cpp` 复制，将所有 `malloc/calloc/free` 替换为 PSRAM 版本（约 20 处，全在 `flip_create/flip_destroy`） |

**PSRAM 替换规则**（flip.cpp 唯一修改点）：
```c
// malloc(bytes)  → heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
// calloc(n, sz)  → ({ void *p=heap_caps_malloc((n)*(sz), MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT); if(p) memset(p,0,(n)*(sz)); p; })
// free(p)        → heap_caps_free(p)
```

### 8.2 修改文件

| 文件 | 修改内容 |
|------|---------|
| `main/CMakeLists.txt` | `SRCS` 中增加 `"sim/flip.cpp"` |
| `main/ctrl/attitude_ctrl.h` | 新增 `fluid_grav_t` 结构体和 `attitude_ctrl_get_grav()` 声明 |
| `main/ctrl/attitude_ctrl.c` | 新增 `s_gx/s_gy/s_grav_valid` 缓存，`s_timer_cb` 同步更新，实现 `attitude_ctrl_get_grav()` |
| `main/view/view_attitude.c` | **完全重写**：删除 XYZ 进度条，改为流体模拟器 |
| `main/view/view_attitude.h` | **无需改动**（`view_attitude_show` 接口不变） |

---

## 九、内存估算

| 缓冲 | 大小 | 位置 |
|------|------|------|
| FlipFluid：网格数组（8 个 float 数组 + cell_type，82×62 格） | ~185 KB | PSRAM |
| FlipFluid：粒子数据（pos/vel/density + 3 个查找表，约 2000 粒子） | ~100 KB | PSRAM |
| RGB565 帧缓冲（320×240×2） | 150 KB | PSRAM |
| density_grid 临时（80×60×4） | ~19 KB | 任务栈（内部 RAM） |
| 颜色 LUT（256×2） | 0.5 KB | 内部 RAM |
| **合计 PSRAM** | **~435 KB** | PSRAM |

与视频播放器（~470 KB）量级相当，均属同一量级，不并发使用无冲突。

---

## 十、关键注意事项

1. **flip.cpp C++ 编译**：文件为 `.cpp`，ESP-IDF 用 C++ 编译器处理。`flip.h` 已有 `extern "C"` 包裹，在 C 文件中 `#include "sim/flip.h"` 无需额外处理。

2. **LVGL 锁策略**：`task_fluid_sim` 写入 `s_rgb565_buf` 时**无需加锁**（LVGL 只在 `lv_obj_invalidate` 后的 render cycle 才读缓冲区，写入期间 LVGL 不读，仅 invalidate 那一行需要锁）。

3. **退出时序**：`s_btn_back_cb` 仅设 flag，不等待任务结束（避免在 LVGL 事件中阻塞）；模拟任务自行负责完整清理和删除 LVGL 对象。

4. **重力轴方向**：QMI8658 的 AngleX/AngleY 与液体流动方向需实测后在 `task_fluid_sim` 中调整符号（`-gx` 或交换 gx/gy），不影响 flip 内核逻辑。

5. **fill_ratio 调参**：`flip_create(..., 0.4f)` 约填充 40% 容积。可在 0.3～0.6 之间调整以改变水量视觉效果。

6. **帧率说明**：由于 `lvgl_port_lock` 竞争，实际帧率约 20-25 fps，视觉流畅度足够。若需提升可将 solver 品质调低：`flip_set_solver_quality(f, 1, 5, 0.9f)`（压力迭代从 10 次降到 5 次）。

---

## 十一、实施顺序

```
Step 1  创建 main/sim/ 目录，复制 flip.h/flip.cpp，修改内存分配函数
Step 2  CMakeLists.txt 添加 "sim/flip.cpp"
Step 3  attitude_ctrl.h/c 新增 fluid_grav_t + attitude_ctrl_get_grav()
Step 4  完全重写 view_attitude.c（保留文件名和 view_attitude_show 函数签名）
Step 5  编译，修复错误（主要是头文件路径、C/C++ 互调）
Step 6  烧录测试，调整重力轴符号和颜色调色板
```



# 蓝牙设备搜索功能

## 一、需求可行性分析

### 1.1 硬件约束：ESP32-S3 仅支持 BLE，无经典蓝牙

这是本次功能中最核心的限制。**ESP32-S3 芯片内部只集成了 BLE 5.0 无线电，不具备经典蓝牙（Classic Bluetooth BR/EDR）无线电**，而市面上 99% 的蓝牙耳机、蓝牙音箱使用的是**经典蓝牙 A2DP 协议**进行音频传输。

项目代码也印证了这一点：`bt_hid_start()` 中第一行就是 `esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT)`，专门释放掉经典蓝牙内存；`sdkconfig` 中只有 `CONFIG_BT_BLE_ENABLED=y`，无任何经典蓝牙相关选项。

| 原始需求 | 是否可行 | 结论 |
|---------|---------|------|
| 扫描并显示周围蓝牙设备 | **可行（仅 BLE 设备）** | 用 `esp_ble_gap_start_scanning()` 扫描 BLE 广播包 |
| 点击设备进行连接 | **部分可行** | 仅能连接 BLE GATT 设备，需健壮处理连接失败 |
| 连接耳机后音乐走蓝牙播放 | **不可行** | 标准耳机使用 Classic BT A2DP，ESP32-S3 无此能力；BLE Audio（LE Audio）需要专用 LC3 硬件/协议栈，ESP-IDF Bluedroid 目前不支持 |

### 1.2 修订后的需求

1. 点击"搜索蓝牙设备"进入扫描界面，定时刷新显示周围 BLE 设备（设备名、MAC 地址、信号强度 RSSI）
2. 点击某设备可尝试建立 GATT 连接，正确处理超时、失败、断连等异常情况
3. ~~连接耳机后音乐走蓝牙播放~~ → **删除（硬件不支持），作为未来扩展预留注释**

---

## 二、现有蓝牙架构兼容性

`bt_hid_start()` 和本次新增扫描模块均以 `ESP_BT_MODE_BLE` 初始化控制器，两者**不能同时运行**（共享同一 bt_controller 实例）。菜单页的互斥设计天然保证了这一点——用户只能进入「蓝牙音量调节器」或「搜索蓝牙设备」之一，无法同时激活两者。

扫描模块需要在进入页面时独立初始化蓝牙控制器，在退出页面时完整 deinit，与 HID 模块的生命周期管理方式对称。

`sdkconfig` 中 `CONFIG_BT_GATTC_ENABLE=y` 已启用，**无需修改 sdkconfig**。

---

## 三、UI 设计（320×240 屏幕）

```
进入扫描页后：
┌─────────────────────────────────┐  y=0
│  ◀    搜索蓝牙设备  [停止/刷新]  │  标题栏 40px，主题色 #8a6fa0
├─────────────────────────────────┤  y=40
│ ▶ MyHeadphone                   │  设备列表（lv_list）
│   AA:BB:CC:DD:EE:FF   -65 dBm  │  每条目两行：名称 + MAC/RSSI
├─────────────────────────────────┤
│ ▶ BLE_Device_2                  │
│   11:22:33:44:55:66   -80 dBm  │
├─────────────────────────────────┤
│ ...（滚动，最多缓存 20 条）       │
└─────────────────────────────────┘  y=240

点击某条目后标题变为"正在连接..."，
连接成功/失败后显示对应提示 2 秒，再恢复扫描列表。
```

扫描列表每 **3 秒**由 `lv_timer` 触发刷新（清空旧列表、重建按钮），避免界面跳动造成误触。

---

## 四、扫描模块设计（`bt/bt_scan.c`）

### 4.1 对外接口

```c
// bt/bt_scan.h
typedef struct {
    char     name[32];
    uint8_t  addr[6];
    uint8_t  addr_type;
    int8_t   rssi;
} bt_scan_result_t;

// 初始化 BLE 控制器 + 注册 GAP/GATTC 回调 + 开始扫描
void bt_scan_start(void);
// 停止扫描 + deinit 控制器（退出扫描页调用）
void bt_scan_stop(void);
// 获取当前扫描结果（线程安全副本）
int  bt_scan_get_results(bt_scan_result_t *out_buf, int max_count);
// 发起 GATT 连接（停止扫描→尝试连接）
void bt_connect_device(uint8_t *addr, uint8_t addr_type);
// 主动断开当前 GATT 连接
void bt_disconnect_device(void);
```

### 4.2 扫描参数

```c
esp_ble_scan_params_t scan_params = {
    .scan_type          = BLE_SCAN_TYPE_ACTIVE,      // 主动扫描获取设备名
    .own_addr_type      = BLE_ADDR_TYPE_PUBLIC,
    .scan_filter_policy = BLE_SCAN_FILTER_ALLOW_ALL,
    .scan_interval      = 0x50,   // 50 ms
    .scan_window        = 0x30,   // 30 ms
    .scan_duplicate     = BLE_SCAN_DUPLICATE_ENABLE, // 同设备去重
};
// 持续扫描（duration = 0）
esp_ble_gap_start_scanning(0);
```

### 4.3 结果缓存与线程安全

内部维护最多 20 条 `bt_scan_result_t` 数组，GAP 扫描回调（在 BT 任务中执行）写入，LVGL timer 回调（在 LVGL 任务中执行）通过 `bt_scan_get_results()` 读取副本。使用 FreeRTOS `SemaphoreHandle_t`（互斥量）保护共享数组。

### 4.4 GATT 连接健壮性

| 情景 | 处理方式 |
|-----|---------|
| 用户快速多次点击 | `is_connecting` flag，连接中忽略点击 |
| 连接超时（无响应） | 10 秒 `lv_timer`，超时后 `esp_ble_gattc_close()` + 提示"连接超时" |
| GAP 连接失败回调 | 解析 `fail_reason`，显示"连接失败"，恢复扫描 |
| 用户在连接中返回 | `btn_back_cb` 中检查 `is_connecting`，先调用 `bt_disconnect_device()` 再 deinit |
| 设备中途断连 | GATTC `ESP_GATTC_DISCONNECT_EVT` 回调中更新 UI 状态并重启扫描 |
| 界面已销毁但回调仍触发 | 所有回调首先检查 `scan_page_active` 标志，为 false 则直接 return |

---

## 五、文件结构与修改列表

| 文件 | 操作 | 内容 |
|-----|------|------|
| `main/bt/bt_scan.c` | **新增** | BLE 扫描逻辑、GAP/GATTC 回调、结果缓存 |
| `main/bt/bt_scan.h` | **新增** | 对外接口声明与数据结构 |
| `main/ui_bluetooth.c` | **修改** | `btn_scan_dev_cb` → 调用 `open_bt_scan_page()`；新增扫描 UI 创建、3秒刷新 timer、连接状态更新函数 |
| `main/CMakeLists.txt` | **修改** | SRCS 列表加入 `bt/bt_scan.c` |

---

## 六、执行步骤

1. 新建 `main/bt/bt_scan.h`：数据结构 + 接口声明
2. 新建 `main/bt/bt_scan.c`：bt_controller 初始化/deinit、GAP 扫描回调、结果缓存（带互斥量）、GATTC 连接与断连逻辑
3. 修改 `main/ui_bluetooth.c`：实现 `open_bt_scan_page()` 和 `close_bt_scan_page()`，lv_list 扫描结果渲染，3 秒刷新 timer，连接状态标题更新
4. 修改 `main/CMakeLists.txt`：加入新 .c 文件

---

## 七、关于需求3的说明与未来扩展

当前 ESP32-S3 无法实现蓝牙耳机音频路由，原因已在 1.1 节说明。

若未来需要此功能，可考虑以下方向（均需更换硬件或采用非标方案）：
- **换用 ESP32（原版）**：支持 Classic BT，可用 A2DP Source + AVRCP，`_audio_player_write_fn` 接管 PCM 数据改写 A2DP 即可
- **外挂 Classic BT 模块**（如 HC-05）：通过 UART 传输音频帧，适配性差
- **BLE Audio（LE Audio）**：需 ESP-IDF 未来版本官方支持 + 支持 LE Audio 的耳机

---

---

# 视频录制添加音频（AVI MJPEG + PCM 双流）

## 一、方案概述

在已实现的无声 AVI MJPEG 录制基础上，增加 ES7210 ADC 麦克风采集通道，将 PCM 音频以 **`01wb`** 块与视频帧交错写入同一 AVI 文件，形成标准 AVI 双流（视频流 `00dc` + 音频流 `01wb`）。播放器（VLC、Windows 媒体播放器、安卓相册）通过 AVI 头部的双 strl 描述自动同步音视频。

无需外部转封装，无需额外存储空间，已有的无声 `.avi` 录制逻辑只需：
1. 扩展 AVI 文件头（新增音频 strl：+100 字节）
2. 每帧视频写完后，把对应帧时间窗口内的 PCM 音频追加为 `01wb` 块
3. Finalize 时回填音频流的 `dwLength`

---

## 二、硬件驱动分析（引脚冲突审查结论）

### 2.1 WavSample 与项目现有音频系统的引脚对比

| 引脚 | WavSample（新建 I2S TDM） | 项目现有（`bsp_codec_init` 占用） | 冲突？ |
|------|--------------------------|----------------------------------|--------|
| GPIO38 | ES7210 MCK（新建） | `GPIO_I2S_MCLK`，I2S1 TX+RX | ✅ **完全冲突** |
| GPIO14 | ES7210 BCK（新建） | `GPIO_I2S_SCLK`，I2S1 TX+RX | ✅ **完全冲突** |
| GPIO13 | ES7210 WS（新建） | `GPIO_I2S_LRCK`，I2S1 TX+RX | ✅ **完全冲突** |
| GPIO12 | ES7210 DI（新建） | `GPIO_I2S_SDIN`，I2S1 RX | ✅ **完全冲突** |
| I2S1 外设 | `i2s_new_channel(I2S_NUM_AUTO)` 会占用 | `BSP_I2S_NUM = I2S_NUM_1` 已占用 | ✅ **完全冲突** |
| ES7210 I2C(0x41) | 重新注册 | `bsp_audio_codec_microphone_init()` 已注册 | ✅ **重复注册崩溃** |

### 2.2 根本原因与正确结论

`main.c` 启动时 `bsp_codec_init()` 已完成：
- `I2S_NUM_1` 的 TX（扬声器）+ RX（麦克风）双向通道已创建并 **enable**
- ES7210 通过 I2C 完成寄存器配置，`record_dev_handle` 已 `esp_codec_dev_open`
- `bsp_get_feed_data(true, buf, len)` **随时可调用**，返回 4 声道 × 16-bit 原始 PCM

**结论：完全不需要创建任何新 I2S 通道或重新配置 ES7210。计划第八节中所有 `mic_init/deinit`、`es7210_write_reg`、`mic_es7210_configure`、I2S TDM 初始化代码全部删除，改为直接调用 `bsp_get_feed_data()`。**

### 2.3 修正后的音频参数

| 参数 | 值 | 来源 |
|------|-----|------|
| 采样率 | **16000 Hz** | `CODEC_DEFAULT_SAMPLE_RATE`，`bsp_codec_set_fs` 已配置 |
| 声道（I2S 输出） | **4 声道**（ES7210 四路 ADC 交错） | `ADC_I2S_CHANNEL = 4` |
| AVI 写入声道 | **2 声道（立体声）** | 取 CH0（MIC1）+ CH1（MIC2），跳过 CH2/CH3 |
| 位宽 | **16-bit** | `CODEC_DEFAULT_BIT_WIDTH` |
| 块对齐（AVI） | 4 字节 | = 2ch × 2B |
| PCM 字节率（AVI） | 16000 × 4 = **64 KB/s** | 1 分钟 ≈ 3.8 MB |
| 读取缓冲单元 | 4 声道 × 256 采样 = 2048 字节 | `bsp_get_feed_data` 每次调用 |
| 提取后立体声单元 | 2 声道 × 256 采样 = 1024 字节 | 送入 StreamBuffer |

---

## 三、音频参数

| 参数 | 取值 | 说明 |
|------|------|------|
| 采样率 | **16000 Hz** | 人声清晰，文件大小合理（vs 48kHz 节省 1/3 空间） |
| 声道 | **2（立体声）** | TDM 双槽天然输出立体声 |
| 位宽 | **16-bit PCM** | I2S 原生输出，无需转换 |
| 块对齐 | 4 字节 | = 2ch × 2B |
| 每视频帧对应音频字节 | 16000×4/15 ≈ **4267 字节** | 15fps 下每帧音频窗口 |
| StreamBuffer 大小 | **32 KB** | ≈ 500ms 缓冲，足覆盖 7 个视频帧 |

---

## 四、扩展后 AVI 文件头布局（324 字节）

原无声版头部为 224 字节（1 个 strl），新版增加音频 strl 后共 324 字节。**视频相关偏移完全不变**，只新增音频部分并将 `AVI_MOVI_OFFSET` 从 212 改为 312。

```
偏移    内容
──────────────────────────────────────────────────
0       "RIFF"
4       [size 占位]                   ← AVI_RIFF_SIZE_OFFSET = 4
8       "AVI "
12      LIST hdrl  size=292
20        "hdrl"
24        avih  size=56
32          avih 数据（56B）          ← AVI_AVIH_OFFSET = 32
              +16 = offset 48  dwTotalFrames 占位
              +24 = offset 56  dwStreams = 2（从1改为2）
88        LIST strl（视频）size=116
96          "strl"
100         strh size=56
108           strh 视频数据（56B）   ← AVI_STRH_VIDEO_OFFSET = 108（不变）
                +32 = offset 140  dwLength 占位
164         strf size=40
172           BITMAPINFOHEADER（40B）
─── 视频部分结束 @ 212 ───────────
212      LIST strl（音频）size=92     ← 新增音频块
220        "strl"
224        strh size=56
232          strh 音频数据（56B）    ← AVI_AUDIO_STRH_OFFSET = 232（新增）
               +0  "auds"
               +4  fccHandler = PCM(0x0001)
               +20 dwScale = 1
               +24 dwRate  = 16000
               +32 = offset 264  dwLength 占位  ← AVI_AUDIO_STRH_LENGTH = 264
               +44 dwSampleSize = 4
288        strf size=16
296          PCMWAVEFORMAT（16B）
               wFormatTag=1, nChannels=2
               nSamplesPerSec=16000, nAvgBytesPerSec=64000
               nBlockAlign=4, wBitsPerSample=16
─── 音频部分结束 @ 312 ──────────
312      LIST movi  size=[占位]       ← AVI_MOVI_OFFSET = 312（原212，+100）
320        "movi"
324      ← 第一帧数据起始（原224）
```

**需新增/修改的宏：**
```c
// 修改：
#define AVI_MOVI_OFFSET          312   // 原 212
// 新增：
#define AVI_AUDIO_STRH_OFFSET    232
#define AVI_AUDIO_STRH_LENGTH    264   // AVI_AUDIO_STRH_OFFSET + 32
#define AVI_AUDIO_SAMPLE_RATE    16000
#define AVI_AUDIO_CHANNELS       2
#define AVI_AUDIO_BITS           16
#define AVI_AUDIO_BLOCK_ALIGN    4     // = CHANNELS × BITS / 8
#define AVI_AUDIO_BYTE_RATE      64000 // = SAMPLE_RATE × BLOCK_ALIGN
#define AVI_AUDIO_BUF_SIZE       (32 * 1024)
```

---

## 五、帧交错写入顺序

每个视频帧时间窗口（67ms @ 15fps）写入如下结构：
```
[00dc][jpg_size][...JPEG 数据...][对齐]    ← 视频帧（同现有逻辑）
[01wb][pcm_size][...PCM 数据... ][对齐]    ← 从 StreamBuffer 取出约 4267 字节
```

音频块大小 = `(实际从 StreamBuffer 读取到的字节数 / BLOCK_ALIGN) × BLOCK_ALIGN`（按块对齐截断）。

---

## 六、线程模型

```
Core 0 — task_audio_record（优先级 6，4KB 栈）
  └─ 持续 i2s_channel_read → xStreamBufferSend（超时 0 即丢弃防死锁）
          ↓ StreamBuffer（32KB）
Core 1 — task_process_camera（优先级 5，6KB 栈，不变）
  ├─ 每帧写视频 00dc
  └─ 每帧后 xStreamBufferReceive → 写音频 01wb
```

音频任务独占 I2S 读，视频任务独占 SD 卡写，通过 StreamBuffer 解耦，无互斥锁竞争。

---

## 七、新增全局变量（精简版）

```c
static StreamBufferHandle_t audio_stream_buf  = NULL;
static TaskHandle_t         audio_task_handle = NULL;
static uint32_t             rec_audio_samples = 0;     // 已写音频采样块数（立体声帧数）
// 音频任务使用 static 区缓冲避免占用任务栈
static int16_t  s_raw4ch_buf[4 * 256];    // 4声道原始读取缓冲（2048B，BSS段）
static int16_t  s_stereo_buf[2 * 256];    // 提取后立体声缓冲（1024B，BSS段）
static uint8_t  s_audio_drain_buf[6 * 1024]; // 视频任务排空 StreamBuffer 用（BSS段）
```

**删除**：`mic_i2s_chan`、`mic_es7210_dev`（不再需要，驱动已由 BSP 接管）。

---

## 八、关键函数设计（修正版）

### 8.1 ~~ES7210 寄存器直写初始化~~ → 删除

`bsp_codec_init()` 在 `main.c` 启动时已完成全部初始化，**本节所有 `es7210_write_reg`、`mic_es7210_configure`、`mic_init`、`mic_deinit` 函数均不需要实现**。

### 8.2 `task_audio_record()`（直接调用 BSP 接口）

```c
static void task_audio_record(void *arg)
{
    ESP_LOGI(TAG, "Audio task started on core %d", xPortGetCoreID());

    while (rec_state == REC_RECORDING) {
        // 读取 4 声道原始 PCM：256 采样点 × 4ch × 2B = 2048 字节
        // bsp_get_feed_data 内部调用 esp_codec_dev_read，已由 bsp_codec_init 打开
        esp_err_t ret = bsp_get_feed_data(true, s_raw4ch_buf, sizeof(s_raw4ch_buf));
        if (ret != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }

        // 提取 CH0（MIC1/左）和 CH1（MIC2/右），跳过 CH2/CH3
        // 4 声道交错排列：[ch0][ch1][ch2][ch3] × 256
        for (int i = 0; i < 256; i++) {
            s_stereo_buf[2 * i]     = s_raw4ch_buf[4 * i];      // 左声道
            s_stereo_buf[2 * i + 1] = s_raw4ch_buf[4 * i + 1];  // 右声道
        }

        // 送入 StreamBuffer（timeout=0：满时丢弃，防止阻塞视频任务）
        xStreamBufferSend(audio_stream_buf, s_stereo_buf, sizeof(s_stereo_buf), 0);
    }

    audio_task_handle = NULL;
    ESP_LOGI(TAG, "Audio task exiting");
    vTaskDelete(NULL);
}
```

### 8.3 `avi_write_header()` 修改要点

- `avih.dwStreams` 改为 **2**
- hdrl LIST size 改为 **292**（原 192）
- 在视频 strl（124B）之后追加音频 strl（100B）：
  - `strh auds`：`dwScale=1`、`dwRate=16000`、`dwSampleSize=4`、`dwLength=0`（占位）
  - `strf PCMWAVEFORMAT`：16 字节（无 cbSize）
- `movi LIST` 偏移从 212 → **312**

### 8.4 `avi_finalize()` 修改要点

在已有的视频回填逻辑之后追加：
```c
// 回填 audio strh.dwLength（总立体声采样数）
fseek(avi_fp, AVI_AUDIO_STRH_LENGTH, SEEK_SET);
write_u32le(avi_fp, rec_audio_samples);
```

### 8.5 `task_process_camera()` 帧循环修改

```c
// 写视频帧 00dc 后立即排空音频 StreamBuffer 写 01wb
if (rec_state == REC_RECORDING && avi_fp != NULL) {
    // ...（原有帧率控制 + 00dc 写入不变）

    // 排空 StreamBuffer 中积累的立体声 PCM 数据
    size_t avail  = xStreamBufferBytesAvailable(audio_stream_buf);
    size_t to_get = (avail > sizeof(s_audio_drain_buf)) ? sizeof(s_audio_drain_buf) : avail;
    if (to_get >= (size_t)AVI_AUDIO_BLOCK_ALIGN) {
        size_t got = xStreamBufferReceive(audio_stream_buf, s_audio_drain_buf, to_get, 0);
        got = (got / AVI_AUDIO_BLOCK_ALIGN) * AVI_AUDIO_BLOCK_ALIGN;  // 块对齐截断
        if (got > 0) {
            write_fourcc(avi_fp, "01wb");
            write_u32le(avi_fp, (uint32_t)got);
            fwrite(s_audio_drain_buf, 1, got, avi_fp);
            if (got & 1u) fputc(0, avi_fp);  // AVI 2 字节对齐
            rec_audio_samples += got / AVI_AUDIO_BLOCK_ALIGN;
        }
    }
}
```

### 8.6 `btn_record_cb()` 修改（开始录制分支，精简版）

在 `fopen → avi_write_header` 之后，`rec_state = REC_RECORDING` 之前，新增：
```c
// 创建音频 StreamBuffer（32KB，>500ms 缓冲）
audio_stream_buf  = xStreamBufferCreate(AVI_AUDIO_BUF_SIZE, 1);
rec_audio_samples = 0;
// 启动音频采集任务（Core 0，优先级 6）
// 注：不需要任何 I2S/ES7210 初始化，bsp_codec_init 已在启动时完成
xTaskCreatePinnedToCore(task_audio_record, "task_audio_rec",
                        4 * 1024, NULL, 6, &audio_task_handle, 0);
```

在 FINALIZING 处理中（task_process_camera），新增：
```c
// 等待音频任务退出（rec_state 已置 FINALIZING，音频任务循环自动结束）
while (audio_task_handle != NULL) { vTaskDelay(pdMS_TO_TICKS(10)); }
// 销毁 StreamBuffer（不需要 mic_deinit，BSP 设备保持常开）
if (audio_stream_buf != NULL) {
    vStreamBufferDelete(audio_stream_buf);
    audio_stream_buf = NULL;
}
// 回填头部并关文件
avi_finalize();
```

---

## 九、文件修改列表

| 文件 | 修改内容 |
|------|---------|
| `main/idf_component.yml` | *无需添加 es7210 组件*（直接写寄存器，依赖已有 driver/i2c_master.h） |
| `main/ui_camera.c` | 修改 `AVI_MOVI_OFFSET`；新增音频宏；新增 `mic_init/deinit`、`mic_es7210_configure`、`es7210_write_reg`、`task_audio_record`；修改 `avi_write_header`、`avi_finalize`、`task_process_camera`、`btn_record_cb` |
| `main/CMakeLists.txt` | 无需修改 |
| `sdkconfig` | 无需修改（`driver/i2s_tdm.h` 由已有 I2S 模块提供） |

---

## 十、执行步骤

1. 修改 `ui_camera.c` 顶部宏（`AVI_MOVI_OFFSET` 212→312，新增音频常量）
2. 新增全局变量（`mic_i2s_chan`、`mic_es7210_dev`、`audio_stream_buf`、`audio_task_handle`、`rec_audio_samples`、`s_audio_drain_buf`）
3. 实现 `es7210_write_reg()` 和 `mic_es7210_configure()` —— 寄存器直写初始化
4. 实现 `mic_init()` —— I2C 设备注册 + I2S TDM 通道初始化
5. 实现 `mic_deinit()` —— 停止 I2S 通道、移除 I2C 设备
6. 实现 `task_audio_record()` —— 持续读 I2S → 写 StreamBuffer
7. 修改 `avi_write_header()` —— 扩展音频 strl，hdrl size 改 292，movi 偏移改 312
8. 修改 `avi_finalize()` —— 追加音频 `dwLength` 回填
9. 修改 `task_process_camera()` 录制分支 —— 每帧后排空 StreamBuffer 写 `01wb`；FINALIZING 时等待音频任务退出、mic_deinit、删除 StreamBuffer
10. 修改 `btn_record_cb()` —— 开始录制时创建 StreamBuffer + mic_init + 创建音频任务
11. 编译验证，烧录测试；若录音静音或噪声大，调整 `mic_es7210_configure()` 中增益寄存器值

---




# 相机应用拍照保存功能

## 一、背景

屏幕尺寸：320×240。相机当前格式：`PIXFORMAT_RGB565`，QVGA（320×240），预览帧通过 `lv_img_set_src` 直接渲染。
目标：在现有预览界面基础上调整布局，添加快门按钮，按下后将当前帧以 JPEG 格式保存到 SD 卡 `/sdcard/picture/` 目录，无 SD 卡时弹框提示。

---

## 二、JPEG 编码方案

**使用 `espressif__esp32-camera` 组件内置的 `img_converters.h`，无需额外下载库。**

该头文件位于 `managed_components/espressif__esp32-camera/conversions/include/img_converters.h`，提供：

```c
// 流式编码（推荐，内存最省）
bool frame2jpg_cb(camera_fb_t *fb, uint8_t quality, jpg_out_cb cb, void *arg);

// 一次性分配输出缓冲区（需要 free）
bool frame2jpg(camera_fb_t *fb, uint8_t quality, uint8_t **out, size_t *out_len);
```

其中 `jpg_out_cb` 签名为：
```c
typedef size_t (*jpg_out_cb)(void *arg, size_t index, const void *data, size_t len);
```

**采用 `frame2jpg_cb` 方案**：将 `FILE *fp` 作为 `arg` 传入，回调中直接 `fwrite`，避免额外的完整 JPEG 缓冲区，节省 PSRAM。

---

## 三、新布局

屏幕 320×240，保持预览全屏（避免画面缩小）。控件以**透明覆盖层**方式叠加：

```
┌─────────────────────────────────┐ y=0
│  ◀ (透明返回按钮，左上角)        │  → 保持原样
│                                 │
│       相机预览画面 320×240       │
│                                 │
│        ●  (快门按钮，底部居中)   │ y≈195
└─────────────────────────────────┘ y=240
```

| 元素 | 坐标/尺寸 | 说明 |
|------|-----------|------|
| 相机预览 `img_camera` | pos (0,0)，320×240 | 不变 |
| 返回按钮 `btn_back` | ALIGN_TOP_LEFT，60×30 | 不变 |
| **快门按钮（新增）** | ALIGN_BOTTOM_MID, 0, -10，60×60 | 圆形，白色半透明 |
| **拍照状态标签（新增）** | ALIGN_BOTTOM_MID, 0, -75 | 短暂显示"正在保存…"/"已保存" |

---

## 四、新增全局变量

```c
static volatile bool is_capturing = false;   // 防止快门连击
static lv_obj_t *label_cam_status = NULL;    // 状态提示标签
static lv_timer_t *cam_status_timer = NULL;  // 状态标签自动清除 timer
static int photo_counter = 0;                // 本次开机内的拍照计数（用于文件命名）
```

---

## 五、SD 卡挂载检测策略

通过 `extern sdmmc_card_t *sdmmc_card` 判断 SD 卡是否已挂；若未挂载则尝试 `bsp_sdcard_mount()`：

```
if (sdmmc_card == NULL) {
    ret = bsp_sdcard_mount();
    if (ret != ESP_OK) → 显示"未插入内存卡"弹框，不保存
    sd_mounted_by_camera = true;  // 标记：是相机自己挂的，退出时酌情处理
}
```

> **注意**：若 SD 卡由相机模块挂载，退出相机应用时不主动卸载（避免影响其他应用后续使用）。若其他应用（音乐/SD卡浏览器）已挂载，直接复用，同样不卸载。

---

## 六、目录创建与文件命名

```c
// 确保 /sdcard/picture 目录存在
struct stat st;
if (stat("/sdcard/picture", &st) != 0) {
    mkdir("/sdcard/picture", 0755);
}

// 文件名：picture_001.jpg, picture_002.jpg ...
// 开机时扫描目录找到最大编号，赋值给 photo_counter（避免覆盖已有文件）
char filepath[64];
snprintf(filepath, sizeof(filepath), "/sdcard/picture/picture_%03d.jpg", ++photo_counter);
```

> `photo_counter` 初始化方式：`camera_event_handler` 调用时扫描 `/sdcard/picture` 目录中已有文件最大序号（若目录不存在则为 0），保证文件不覆盖。

---

## 七、拍照任务流程

快门按钮采用**独立 FreeRTOS 任务**执行，避免阻塞 LVGL 线程：

```
task_capture_photo:
1. 设置 is_capturing = true
2. 显示状态标签 "正在保存..."
3. 获取当前帧：esp_camera_fb_get() —— 此时预览任务仍在运行，取到的是下一帧
4. SD 卡挂载检测（见第五节）
5. 确保 /sdcard/picture 目录存在
6. 生成文件路径
7. fopen(filepath, "wb")
8. frame2jpg_cb(frame, 80, jpg_write_cb, fp)  // quality=80
9. fclose(fp)
10. esp_camera_fb_return(frame)
11. 根据结果更新状态标签："已保存 picture_001.jpg" 或 "保存失败"
12. 启动 2s timer，timer 到期后清空状态标签
13. 设置 is_capturing = false
14. vTaskDelete(NULL)
```

---

## 八、JPEG 写入回调实现

```c
static size_t jpg_write_cb(void *arg, size_t index, const void *data, size_t len)
{
    FILE *fp = (FILE *)arg;
    return fwrite(data, 1, len, fp);
}
```

---

## 九、"无 SD 卡"弹框设计

使用 LVGL `lv_msgbox_create()`（若 LVGL 版本支持）或手动创建一个带确认按钮的 `lv_obj`：

```
┌──────────────────────────┐
│   ⚠ 未插入内存卡          │
│   请先插入 SD 卡再拍照     │
│        [  确认  ]         │
└──────────────────────────┘
```
弹框叠加在 `icon_in_obj` 之上，点击确认后删除弹框，不退出相机应用。

---

## 十、预览任务与快门的协调

预览任务 `task_process_camera` 持续轮询 `esp_camera_fb_get()`，快门任务也调用 `esp_camera_fb_get()`。
由于摄像头配置了 `fb_count = 2`（双帧缓冲），两者可以并发，不需要额外互斥锁。
快门任务取到帧后调用 `esp_camera_fb_return()` 归还，预览任务不受影响。

---

## 十一、退出逻辑修改

`btn_camback_cb` 设置 `icon_flag = 0`，预览任务检测到退出后负责：
- 若 `cam_status_timer` 非 NULL → 先删除 timer
- 删除 `icon_in_obj`（已有逻辑）
- 关闭摄像头电源（已有逻辑）

---

## 十二、执行步骤

1. 在 `ui_camera.c` 顶部新增全局变量（`is_capturing`、`label_cam_status`、`cam_status_timer`、`photo_counter`）
2. 新增 `jpg_write_cb()` —— JPEG 流式写入回调
3. 新增 `init_photo_counter()` —— 扫描目录初始化 `photo_counter`
4. 新增 `show_no_sdcard_popup()` —— 弹出无 SD 卡提示框
5. 新增 `task_capture_photo()` —— 拍照保存任务
6. 新增 `btn_shutter_cb()` —— 快门按钮事件（防连击，启动拍照任务）
7. 修改 `task_process_camera()` —— 退出时删除状态 timer
8. 修改 `camera_event_handler()` —— 添加快门按钮 + 状态标签到界面

---

---

# 相机视频录制功能

## 一、格式选择：AVI MJPEG（无外部库）

**选定方案：AVI 容器 + MJPEG 编码（每帧独立 JPEG）**

| 候选格式 | 是否可行 | 结论 |
|---------|---------|------|
| **AVI MJPEG** | ✅ **可行** | 无外部库，复用现有 `frame2jpg()`，头部手写 60 行代码，所有主流播放器支持 |
| MP4 / H.264 | ❌ 不可行 | ESP32-S3 无硬件 H.264 编码器，软件编码帧率 < 1fps |
| WebM / VP8 | ❌ 不可行 | 同样需要软件编码，性能不足 |
| RAW MJPEG 流 | ❌ 不推荐 | 非标准容器，播放器兼容性差 |

AVI MJPEG 是 ESP32-Camera 项目的既定惯例，`espressif__esp32-camera` 的示例项目同样采用此格式。

---

## 二、AVI 文件结构设计

### 2.1 最小 MJPEG AVI 布局

```
RIFF (file_size-8) 'AVI '
  LIST (size) 'hdrl'              ← 文件头列表
    'avih' (56 bytes)             ← AVI 主头（帧率、总帧数、分辨率）
    LIST (size) 'strl'            ← 视频流列表
      'strh' (56 bytes)           ← 视频流头（vids / MJPG）
      'strf' (40 bytes)           ← BITMAPINFOHEADER（fourCC = MJPG）
  LIST (size) 'movi'              ← 帧数据区
    '00dc' (jpg_size) <JPEG 帧1>  ← 视频压缩帧（dc = 压缩视频）
    '00dc' (jpg_size) <JPEG 帧2>
    ...
    （录制完成后不追加 idx1 索引块，牺牲拖动定位换实现简洁）
```

### 2.2 需在录制结束后 fseek 回填的字段

录制开始时所有大小/帧数字段写零占位，停止录制时寻址回填：

| 文件偏移 | 字段名 | 回填值 |
|---------|--------|--------|
| `4` | RIFF 块大小 | `ftell(fp) - 8` |
| `avih_offset + 0` | `dwMicroSecPerFrame` | `1000000 / actual_fps`（µs/frame）|
| `avih_offset + 16` | `dwTotalFrames` | 实际录制帧数 |
| `movi_offset + 4` | LIST 'movi' 大小 | `ftell(fp) - movi_offset - 8` |
| `strh_offset + 24` | `dwLength` | 同 `dwTotalFrames` |

### 2.3 帧写入格式

```c
// 每帧写入结构：FourCC（4B）+ 帧大小（4B 小端）+ JPEG 数据 + 对齐填充
fwrite("00dc", 1, 4, avi_fp);          // FourCC：视频压缩帧
uint32_t sz = (uint32_t)jpg_len;
fwrite(&sz, 4, 1, avi_fp);             // 帧长（小端 uint32）
fwrite(jpg_buf, 1, jpg_len, avi_fp);   // JPEG 原始数据
if (jpg_len & 1) fputc(0, avi_fp);     // AVI 要求按 2 字节对齐
```

---

## 三、性能与存储约束

| 参数 | 数值 | 说明 |
|------|------|------|
| 分辨率 | QVGA 320×240 | 与预览保持一致，无需额外缩放 |
| 目标帧率 | **15 fps** | JPEG 编码 + SD 卡写入综合上限 |
| 单帧 JPEG 大小（quality=70）| ~8–12 KB | 取决于画面复杂度 |
| 持续写入速率 | ~150 KB/s | 15fps × 10KB，远低于 Class 4 SD（4 MB/s）下限 |
| 1 分钟文件大小 | ~9 MB | 可接受 |
| 最大录制时长 | **5 分钟**（安全上限）| 超时自动停止，防止单文件过大导致 FAT 分配异常 |
| 每帧 PSRAM 临时缓冲 | ~12 KB | `frame2jpg()` 内部 malloc，写完即 free，无持续累积 |

**不写 idx1 的理由**：idx1 需在内存中积累全部帧偏移（5min × 15fps = 4500 帧 × 16B ≈ 72KB），节省这部分 PSRAM；VLC、手机相册等播放器可正常播放无索引的 AVI 文件。

---

## 四、UI 设计（320×240 屏幕）

```
待机模式（预览中）：
┌─────────────────────────────────┐ y=0
│ ◀ (返回)   [●REC] (右上角暗色)  │
│                                 │
│       相机预览 320×240           │
│                                 │
│  [● 录制]          [○ 快门]     │  底部两个按钮
│  深红 #cc0000       白色半透明   │
└─────────────────────────────────┘ y=240

录制中：
┌─────────────────────────────────┐ y=0
│ ◀ (返回)  ● REC  00:01:23      │  红底状态条（每秒刷新）
│                                 │
│       相机预览 320×240           │
│                                 │
│  [■ 停止]    [○ 快门（禁用）]   │  录制时快门禁用，防写冲突
└─────────────────────────────────┘ y=240
```

| 控件 | 位置 | 尺寸 | 样式 |
|------|------|------|------|
| 录制/停止按钮 | `ALIGN_BOTTOM_MID, -60, -18` | 50×50 | 待机：深红 `#cc0000`；录制中：`#ff4444` |
| 录制状态标签 | `ALIGN_TOP_RIGHT, -4, 4` | auto | 红底白字"● REC 00:00:00"；待机时隐藏 |
| 快门按钮（已有）| `ALIGN_BOTTOM_MID, +40, -10` | 60×60 | 录制中设 `LV_STATE_DISABLED` |

---

## 五、录制状态机

```
REC_IDLE ──[按录制键]──→ REC_RECORDING ──[按停止键 / 5分钟超时]──→ REC_FINALIZING
              │                                                           │
         检测SD卡                                                  task_process_camera
         创建文件                                                  内执行 avi_finalize()
         写AVI头                                                   更新UI→ REC_IDLE
         启1秒timer
```

**状态约束**：
- `REC_RECORDING` 期间：`capture_requested` 被忽略（快门禁用）
- `REC_FINALIZING` 期间（< 200ms）：按钮全部禁用
- 用户按返回退出时若仍在 `REC_RECORDING`：`btn_camback_cb` 先将 `rec_state` 置为 `REC_FINALIZING`，`task_process_camera` 主循环检测到后完成 finalize 再退出

---

## 六、代码设计

### 6.1 新增全局变量

```c
typedef enum { REC_IDLE, REC_RECORDING, REC_FINALIZING } rec_state_t;

static volatile rec_state_t rec_state       = REC_IDLE;
static FILE                *avi_fp          = NULL;
static uint32_t             rec_frame_count = 0;
static uint32_t             rec_start_tick  = 0;   // 录制开始时的 tick（用于计时和超时）
static long                 avi_riff_size_offset = 0;  // RIFF 大小字段偏移
static long                 avi_avih_offset = 0;   // avih 块偏移（回填帧率/帧数）
static long                 avi_strh_offset = 0;   // strh 块偏移（回填 dwLength）
static long                 avi_movi_offset = 0;   // LIST 'movi' 起始偏移
static uint32_t             last_rec_tick   = 0;   // 上一次写帧的 tick（节拍控制）
static int                  video_counter   = 0;
static lv_obj_t            *label_rec_status = NULL;
static lv_obj_t            *btn_record_obj  = NULL; // 保存按钮引用以便切换图标
static lv_timer_t          *rec_timer        = NULL;
```

### 6.2 `avi_write_header(FILE *fp, uint16_t w, uint16_t h)`

写入 RIFF / hdrl / avih / strh / strf / LIST 'movi' 起始，全部大小字段写 0 占位；写完后将关键偏移赋值到全局变量 `avi_avih_offset`、`avi_strh_offset`、`avi_movi_offset`、`avi_riff_size_offset`。

```c
// 辅助：写 4 字节小端 uint32
static void write_u32le(FILE *fp, uint32_t v) { fwrite(&v, 4, 1, fp); }
// 辅助：写 FourCC 字符串
static void write_fourcc(FILE *fp, const char *cc) { fwrite(cc, 1, 4, fp); }
```

### 6.3 `avi_write_frame(FILE *fp, camera_fb_t *frame)`

```c
static bool avi_write_frame(FILE *fp, camera_fb_t *frame)
{
    uint8_t *jpg_buf = NULL;
    size_t   jpg_len = 0;
    if (!frame2jpg(frame, 70, &jpg_buf, &jpg_len)) return false;

    write_fourcc(fp, "00dc");
    write_u32le(fp, (uint32_t)jpg_len);
    fwrite(jpg_buf, 1, jpg_len, fp);
    if (jpg_len & 1) fputc(0, fp);          // 对齐

    free(jpg_buf);                           // frame2jpg 内部 malloc，此处释放
    return true;
}
```

### 6.4 `avi_finalize(uint32_t frame_count, uint32_t elapsed_ms)`

```c
static void avi_finalize(uint32_t frame_count, uint32_t elapsed_ms)
{
    if (avi_fp == NULL) return;
    long file_end = ftell(avi_fp);

    uint32_t fps_us = (frame_count > 0 && elapsed_ms > 0)
                      ? (elapsed_ms * 1000 / frame_count)
                      : (1000000 / 15);

    // 回填 RIFF 总大小
    fseek(avi_fp, avi_riff_size_offset, SEEK_SET);
    write_u32le(avi_fp, (uint32_t)(file_end - 8));

    // 回填 avih.dwMicroSecPerFrame 和 avih.dwTotalFrames
    fseek(avi_fp, avi_avih_offset, SEEK_SET);
    write_u32le(avi_fp, fps_us);             // +0  dwMicroSecPerFrame
    fseek(avi_fp, avi_avih_offset + 16, SEEK_SET);
    write_u32le(avi_fp, frame_count);        // +16 dwTotalFrames

    // 回填 strh.dwLength
    fseek(avi_fp, avi_strh_offset + 24, SEEK_SET);
    write_u32le(avi_fp, frame_count);

    // 回填 LIST 'movi' 大小
    fseek(avi_fp, avi_movi_offset + 4, SEEK_SET);
    write_u32le(avi_fp, (uint32_t)(file_end - avi_movi_offset - 8));

    fclose(avi_fp);
    avi_fp = NULL;
}
```

### 6.5 `btn_record_cb(lv_event_t *e)`（LVGL 事件回调）

```c
static void btn_record_cb(lv_event_t *e)
{
    if (rec_state == REC_IDLE) {
        // --- 开始录制 ---
        // 1. SD 卡检测（复用 do_capture 中的逻辑）
        // 2. 确保 /sdcard/picture 目录存在
        // 3. 生成文件路径 video_NNN.avi
        // 4. fopen → avi_write_header → 更新 rec_state
        // 5. 重置 rec_frame_count / rec_start_tick / last_rec_tick
        // 6. 创建 1 秒 lv_timer（rec_timer_cb）
        // 7. 更新按钮图标为 LV_SYMBOL_STOP，快门按钮置 DISABLED
        rec_state = REC_RECORDING;
    } else if (rec_state == REC_RECORDING) {
        // --- 请求停止（task_process_camera 负责 finalize）---
        rec_state = REC_FINALIZING;
    }
}
```

### 6.6 `rec_timer_cb(lv_timer_t *t)`（LVGL 1 秒 timer 回调）

- 计算录制已用时间：`elapsed_s = (xTaskGetTickCount() - rec_start_tick) / configTICK_RATE_HZ`
- 格式化为 `HH:MM:SS`，更新 `label_rec_status`
- 若 `elapsed_s >= 300`（5 分钟）且 `rec_state == REC_RECORDING`，置为 `REC_FINALIZING`

### 6.7 `task_process_camera` 修改

在帧处理循环中增加录制分支（在 `esp_camera_fb_return` 之前执行）：

```c
// ① 快门（录制中禁用以避免 SD 卡写冲突）
if (capture_requested && rec_state == REC_IDLE) {
    capture_requested = false;
    do_capture(frame);
}

// ② 以 15fps 节拍写帧
if (rec_state == REC_RECORDING && avi_fp != NULL) {
    uint32_t now = xTaskGetTickCount();
    if ((now - last_rec_tick) >= pdMS_TO_TICKS(1000 / 15)) {
        last_rec_tick = now;
        if (avi_write_frame(avi_fp, frame)) {
            rec_frame_count++;
        }
        // 5 分钟超时
        if ((now - rec_start_tick) >= pdMS_TO_TICKS(300000)) {
            rec_state = REC_FINALIZING;
        }
    }
}

// ③ Finalize（在本任务内安全执行，不涉及并发 fwrite）
if (rec_state == REC_FINALIZING && avi_fp != NULL) {
    uint32_t elapsed_ms = (xTaskGetTickCount() - rec_start_tick) * portTICK_PERIOD_MS;
    avi_finalize(rec_frame_count, elapsed_ms);
    // 通知 LVGL 恢复 UI（加锁）
    lvgl_port_lock(0);
    if (rec_timer != NULL) { lv_timer_del(rec_timer); rec_timer = NULL; }
    // 恢复快门按钮、录制按钮图标、状态标签
    // ...
    lvgl_port_unlock();
    rec_state = REC_IDLE;
}
```

---

## 七、视频计数器初始化

新增 `init_video_counter()`，扫描 `/sdcard/picture/video_NNN.avi`，取最大序号赋给 `video_counter`，逻辑与 `init_photo_counter()` 完全对称。在 `camera_event_handler()` 中与 `init_photo_counter()` 一同调用。

---

## 八、文件结构与修改列表

| 文件 | 操作 | 内容 |
|------|------|------|
| `main/ui_camera.c` | **修改** | 新增录制状态枚举/变量、AVI 写入三件套函数、录制 UI 控件、`task_process_camera` 帧录制分支 |

无需新增文件，无需修改 `CMakeLists.txt`、`esp32_s3_szp.c/h`、`sdkconfig`。

---

## 九、执行步骤

1. 在 `ui_camera.c` 顶部追加录制状态枚举和所有录制相关全局变量
2. 实现 `write_u32le()` / `write_fourcc()` 辅助函数
3. 实现 `avi_write_header()` —— 写 RIFF/hdrl/movi 起始，记录各偏移
4. 实现 `avi_write_frame()` —— `frame2jpg` 编码 + 写 `00dc` chunk
5. 实现`avi_finalize()` —— fseek 回填所有头部字段并关文件
6. 实现 `init_video_counter()` —— 扫描已有 `video_NNN.avi`
7. 实现 `btn_record_cb()` —— 录制/停止按钮逻辑（SD 卡检测、文件创建、状态切换）
8. 实现 `rec_timer_cb()` —— 1 秒计时刷新 + 5 分钟超时触发
9. 修改 `task_process_camera()` —— 增加帧录制分支和 FINALIZING 处理
10. 修改 `btn_camback_cb()` —— 返回时若正在录制先触发 FINALIZING 再退出
11. 修改 `camera_event_handler()` —— 添加录制按钮、录制状态标签到界面布局

---

---

# 相机应用拍照保存功能

## 一、背景

屏幕尺寸：320×240。相机当前格式：`PIXFORMAT_RGB565`，QVGA（320×240），预览帧通过 `lv_img_set_src` 直接渲染。
目标：在现有预览界面基础上调整布局，添加快门按钮，按下后将当前帧以 JPEG 格式保存到 SD 卡 `/sdcard/picture/` 目录，无 SD 卡时弹框提示。

---

## 二、JPEG 编码方案

**使用 `espressif__esp32-camera` 组件内置的 `img_converters.h`，无需额外下载库。**

该头文件位于 `managed_components/espressif__esp32-camera/conversions/include/img_converters.h`，提供：

```c
// 流式编码（推荐，内存最省）
bool frame2jpg_cb(camera_fb_t *fb, uint8_t quality, jpg_out_cb cb, void *arg);

// 一次性分配输出缓冲区（需要 free）
bool frame2jpg(camera_fb_t *fb, uint8_t quality, uint8_t **out, size_t *out_len);
```

其中 `jpg_out_cb` 签名为：
```c
typedef size_t (*jpg_out_cb)(void *arg, size_t index, const void *data, size_t len);
```

**采用 `frame2jpg_cb` 方案**：将 `FILE *fp` 作为 `arg` 传入，回调中直接 `fwrite`，避免额外的完整 JPEG 缓冲区，节省 PSRAM。

---

## 三、新布局

屏幕 320×240，保持预览全屏（避免画面缩小）。控件以**透明覆盖层**方式叠加：

```
┌─────────────────────────────────┐ y=0
│  ◀ (透明返回按钮，左上角)        │  → 保持原样
│                                 │
│       相机预览画面 320×240       │
│                                 │
│        ●  (快门按钮，底部居中)   │ y≈195
└─────────────────────────────────┘ y=240
```

| 元素 | 坐标/尺寸 | 说明 |
|------|-----------|------|
| 相机预览 `img_camera` | pos (0,0)，320×240 | 不变 |
| 返回按钮 `btn_back` | ALIGN_TOP_LEFT，60×30 | 不变 |
| **快门按钮（新增）** | ALIGN_BOTTOM_MID, 0, -10，60×60 | 圆形，白色半透明 |
| **拍照状态标签（新增）** | ALIGN_BOTTOM_MID, 0, -75 | 短暂显示"正在保存…"/"已保存" |

---

## 四、新增全局变量

```c
static volatile bool is_capturing = false;   // 防止快门连击
static lv_obj_t *label_cam_status = NULL;    // 状态提示标签
static lv_timer_t *cam_status_timer = NULL;  // 状态标签自动清除 timer
static int photo_counter = 0;                // 本次开机内的拍照计数（用于文件命名）
```

---

## 五、SD 卡挂载检测策略

通过 `extern sdmmc_card_t *sdmmc_card` 判断 SD 卡是否已挂；若未挂载则尝试 `bsp_sdcard_mount()`：

```
if (sdmmc_card == NULL) {
    ret = bsp_sdcard_mount();
    if (ret != ESP_OK) → 显示"未插入内存卡"弹框，不保存
    sd_mounted_by_camera = true;  // 标记：是相机自己挂的，退出时酌情处理
}
```

> **注意**：若 SD 卡由相机模块挂载，退出相机应用时不主动卸载（避免影响其他应用后续使用）。若其他应用（音乐/SD卡浏览器）已挂载，直接复用，同样不卸载。

---

## 六、目录创建与文件命名

```c
// 确保 /sdcard/picture 目录存在
struct stat st;
if (stat("/sdcard/picture", &st) != 0) {
    mkdir("/sdcard/picture", 0755);
}

// 文件名：picture_001.jpg, picture_002.jpg ...
// 开机时扫描目录找到最大编号，赋值给 photo_counter（避免覆盖已有文件）
char filepath[64];
snprintf(filepath, sizeof(filepath), "/sdcard/picture/picture_%03d.jpg", ++photo_counter);
```

> `photo_counter` 初始化方式：`camera_event_handler` 调用时扫描 `/sdcard/picture` 目录中已有文件最大序号（若目录不存在则为 0），保证文件不覆盖。

---

## 七、拍照任务流程

快门按钮采用**独立 FreeRTOS 任务**执行，避免阻塞 LVGL 线程：

```
task_capture_photo:
1. 设置 is_capturing = true
2. 显示状态标签 "正在保存..."
3. 获取当前帧：esp_camera_fb_get() —— 此时预览任务仍在运行，取到的是下一帧
4. SD 卡挂载检测（见第五节）
5. 确保 /sdcard/picture 目录存在
6. 生成文件路径
7. fopen(filepath, "wb")
8. frame2jpg_cb(frame, 80, jpg_write_cb, fp)  // quality=80
9. fclose(fp)
10. esp_camera_fb_return(frame)
11. 根据结果更新状态标签："已保存 picture_001.jpg" 或 "保存失败"
12. 启动 2s timer，timer 到期后清空状态标签
13. 设置 is_capturing = false
14. vTaskDelete(NULL)
```

---

## 八、JPEG 写入回调实现

```c
static size_t jpg_write_cb(void *arg, size_t index, const void *data, size_t len)
{
    FILE *fp = (FILE *)arg;
    return fwrite(data, 1, len, fp);
}
```

---

## 九、"无 SD 卡"弹框设计

使用 LVGL `lv_msgbox_create()`（若 LVGL 版本支持）或手动创建一个带确认按钮的 `lv_obj`：

```
┌──────────────────────────┐
│   ⚠ 未插入内存卡          │
│   请先插入 SD 卡再拍照     │
│        [  确认  ]         │
└──────────────────────────┘
```
弹框叠加在 `icon_in_obj` 之上，点击确认后删除弹框，不退出相机应用。

---

## 十、预览任务与快门的协调

预览任务 `task_process_camera` 持续轮询 `esp_camera_fb_get()`，快门任务也调用 `esp_camera_fb_get()`。
由于摄像头配置了 `fb_count = 2`（双帧缓冲），两者可以并发，不需要额外互斥锁。
快门任务取到帧后调用 `esp_camera_fb_return()` 归还，预览任务不受影响。

---

## 十一、退出逻辑修改

`btn_camback_cb` 设置 `icon_flag = 0`，预览任务检测到退出后负责：
- 若 `cam_status_timer` 非 NULL → 先删除 timer
- 删除 `icon_in_obj`（已有逻辑）
- 关闭摄像头电源（已有逻辑）

---

## 十二、执行步骤

1. 在 `ui_camera.c` 顶部新增全局变量（`is_capturing`、`label_cam_status`、`cam_status_timer`、`photo_counter`）
2. 新增 `jpg_write_cb()` —— JPEG 流式写入回调
3. 新增 `init_photo_counter()` —— 扫描目录初始化 `photo_counter`
4. 新增 `show_no_sdcard_popup()` —— 弹出无 SD 卡提示框
5. 新增 `task_capture_photo()` —— 拍照保存任务
6. 新增 `btn_shutter_cb()` —— 快门按钮事件（防连击，启动拍照任务）
7. 修改 `task_process_camera()` —— 退出时删除状态 timer
8. 修改 `camera_event_handler()` —— 添加快门按钮 + 状态标签到界面

---

# 相机应用相册浏览功能

## 一、背景

在已有的拍照功能基础上，新增"相册"入口：在相机预览界面添加一个相册按钮，点击后进入照片列表，再点击单张照片可全屏预览。

---

## 二、JPEG 解码方案

**使用 `espressif__esp_jpeg` 组件提供的 `esp_jpeg_decode()`，无需额外库。**

```c
#include "jpeg_decoder.h"

esp_jpeg_image_cfg_t cfg = {
    .indata      = jpeg_buf,        // 从文件读入的 JPEG 字节流
    .indata_size = jpeg_size,
    .outbuf      = rgb565_buf,      // 解码目标缓冲区（在 PSRAM 分配）
    .outbuf_size = 320 * 240 * 2,
    .out_format  = JPEG_IMAGE_FORMAT_RGB565,
    .out_scale   = JPEG_IMAGE_SCALE_0,
};
esp_jpeg_image_output_t out_info;
esp_jpeg_decode(&cfg, &out_info);    // 解码完成后 out_info.width/height/output_len 有效
```

解码后将 `rgb565_buf` 放入 `lv_img_dsc_t` 并 `lv_img_set_src()`，即可在 LVGL 上显示。

> **内存估算**：读入 JPEG 文件约 30~60 KB（quality=80 的 320×240）；解码输出 RGB565 固定 320×240×2 = 150 KB。两块内存均从 PSRAM 分配（`heap_caps_malloc(... MALLOC_CAP_SPIRAM)`），不占 DRAM。

---

## 三、界面导航结构

```
相机预览界面 (icon_in_obj)
   ├── ◀ 返回主界面
   ├── ● 快门按钮        ← 已有
   └── 🖼 相册按钮（新增）
           │
           ▼
   相册浏览覆盖层 (album_obj，叠加在 icon_in_obj 上)
   ├── ◀ 返回相机预览
   ├── 标题 "相册"
   └── 文件列表 (lv_list)：列出 /sdcard/picture/*.jpg
           │ 点击某一项
           ▼
   照片查看覆盖层 (viewer_obj，叠加在 album_obj 上)
   ├── ◀ 返回相册
   └── lv_img 全屏显示解码后的照片
```

所有覆盖层均直接创建在 `lv_scr_act()` 上（或作为 `icon_in_obj` 的子对象），返回时删除对应层，**不退出相机 / 不停止预览任务**。

---

## 四、布局调整（相机预览界面）

在底部加入相册按钮，与快门按钮左右分布：

```
┌─────────────────────────────────┐ y=0
│  ◀                              │       返回按钮（左上角）
│                                 │
│       相机预览画面 320×240       │
│                                 │
│   🖼              ●             │ y≈185  相册按钮（左）  快门按钮（居中）
└─────────────────────────────────┘ y=240
```

| 元素 | 新坐标/尺寸 | 变化 |
|------|------------|------|
| 快门按钮 | ALIGN_BOTTOM_MID, **+40**, -10，60×60 | 向右偏移 40px |
| **相册按钮（新增）** | ALIGN_BOTTOM_MID, **-80**, -10，60×60 | 左侧，圆形半透明 |
| 状态标签 | ALIGN_BOTTOM_MID, +40, -80 | 跟随快门偏移 |

---

## 五、相册浏览覆盖层

### 5.1 UI 构成

```
album_obj（全屏 lv_obj）
  ├── 标题栏（40px 高，深色背景）
  │    ├── ◀ 返回按钮（左，点击删除 album_obj）
  │    └── "相册" 标题文字（居中）
  └── 文件列表 lv_list（剩余 200px）
        每一行：[图标] picture_001.jpg
```

### 5.2 SD 卡检测

进入相册时先检查 `sdmmc_card != NULL`，若未挂载则弹框提示（复用 `show_no_sdcard_popup()`），不打开相册层。

### 5.3 文件列表加载

扫描 `/sdcard/picture/` 目录，筛选 `.jpg` / `.jpeg` 文件，按文件名排序后逐条加入 `lv_list`（每个按钮的 `user_data` 存文件名字符串，用于后续打开）。

若目录为空则显示"暂无照片"提示标签。

---

## 六、照片查看覆盖层

### 6.1 打开流程（在独立 FreeRTOS 任务中执行，避免阻塞 LVGL）

```
task_view_photo:
1. 显示加载提示 "加载中..."
2. fopen(filepath, "rb") → fread 到 PSRAM 分配的 jpeg_buf
3. heap_caps_malloc(320*240*2, MALLOC_CAP_SPIRAM) → rgb565_buf
4. esp_jpeg_decode(&cfg, &out_info)
5. 解码成功 → 创建 viewer_obj，lv_img_set_src() 显示
6. 解码失败 → 显示错误提示标签
7. free(jpeg_buf)，rgb565_buf 在关闭查看器时 free
8. vTaskDelete(NULL)
```

### 6.2 UI 构成

```
viewer_obj（全屏 lv_obj，黑色背景）
  ├── lv_img（320×240，pos 0,0）← 直接显示解码后的 RGB565
  └── ◀ 返回按钮（左上角，透明叠加）
        回调：free(rgb565_buf) → lv_obj_del(viewer_obj)
```

### 6.3 内存管理

- `jpeg_buf`（PSRAM）：读文件后临时使用，解码后立即 `free`
- `rgb565_buf`（PSRAM）：持有直到关闭查看器，关闭时在返回按钮回调中 `free`
- `lv_img_dsc_t` 中的 `.data` 指向 `rgb565_buf`，对象存活期间不能 free

---

## 七、新增全局变量

```c
static lv_obj_t  *album_obj   = NULL;   // 相册浏览层
static lv_obj_t  *viewer_obj  = NULL;   // 照片查看层
static uint8_t   *viewer_rgb_buf = NULL; // 查看器持有的解码缓冲区
static lv_img_dsc_t viewer_img_dsc;     // 查看器图像描述符
```

---

## 八、不改动的部分

- 预览任务、快门逻辑不变
- 退出相机应用逻辑不变（退出时若相册/查看层存在，应先关闭它们，避免悬空指针）

---

## 九、执行步骤

1. 新增全局变量（`album_obj`、`viewer_obj`、`viewer_rgb_buf`、`viewer_img_dsc`）
2. 新增 `build_album_list()` —— 扫描目录并填充 lv_list
3. 新增 `btn_album_close_cb()` —— 关闭相册层回调
4. 新增 `album_file_btn_cb()` —— 点击文件启动查看任务
5. 新增 `btn_viewer_close_cb()` —— 关闭查看器并 free 缓冲区
6. 新增 `task_view_photo()` —— 独立任务：读文件 → 解码 → 创建查看层
7. 新增 `btn_album_open_cb()` —— 相册按钮回调：SD 卡检测 → 创建相册层
8. 修改 `camera_event_handler()` —— 调整快门按钮位置，添加相册按钮
9. 修改 `task_process_camera()` 退出段 —— 退出前清理 viewer/album 层

---

# 音乐播放器界面布局调整 + 歌曲进度条

## 一、背景

屏幕尺寸：320×240。当前布局从上到下为：标题栏 → 文件夹按钮 → Dropdown → 播放控件 → 音量条。
需要在保持现有功能的前提下，加入一个**歌曲进度条**（可拖动跳转），并调整整体布局使之更紧凑。

---

## 二、新布局（从上到下）

```
┌─────────────────────────────────┐ y=0
│  ◀  返回      音乐播放器        │ h=40  标题栏
├─────────────────────────────────┤ y=40
│     [ 点击选择音乐文件夹 ]       │ h=30  文件夹选择按钮
├─────────────────────────────────┤ y=72
│     ▼ song1.mp3                 │ h=30  Dropdown 歌曲列表
├─────────────────────────────────┤ y=108
│  0:00  ════════════════  3:45   │ h=20  进度条 + 时间标签
├─────────────────────────────────┤ y=138
│        ◀◀    ▶/⏸    ▶▶        │ h=50  播放控件（居中）
├─────────────────────────────────┤ y=200
│  🔈   ════════════════   🔊    │ h=20  音量条
└─────────────────────────────────┘ y=240
```

### 各元素坐标调整

| 元素 | 原坐标 | 新坐标 |
|------|--------|--------|
| 标题栏 | TOP_LEFT, 0, 0, size 320×40 | 不变 |
| 文件夹按钮 | TOP_MID, 0, 45, size 250×35 | TOP_MID, 0, **42**, size 250×**30** |
| Dropdown 列表 | TOP_MID, 0, 90, width 200 | TOP_MID, 0, **74**, width 200 |
| **进度条（新增）** | — | TOP_MID, 0, **108**, width 200, h=8 |
| **已播放时间（新增）** | — | 进度条左侧 OUT_LEFT_MID |
| **总时长（新增）** | — | 进度条右侧 OUT_RIGHT_MID |
| 播放/暂停按钮 | CENTER, 0, 40 | CENTER, 0, **50** |
| 上一首/下一首 | 相对播放按钮对齐 | 不变（跟随播放按钮移动） |
| 音量条 | BOTTOM_MID, 0, -20 | BOTTOM_MID, 0, **-15** |
| 音量图标 | 相对音量条对齐 | 不变 |

---

## 三、进度条功能设计

### 3.1 进度追踪原理

`audio_player` 组件没有暴露 seek/position API，因此需自行追踪：

- **文件总大小**：在 `play_index()` 中打开文件时，通过 `fseek(fp, 0, SEEK_END) + ftell(fp)` 获取文件字节数，存入 `current_file_size`
- **估算总时长**：对 MP3 假设 128kbps（常见比特率），`duration_ms = file_size * 8 / 128`
- **已播放时间**：在 `_audio_player_write_fn` 中累加 PCM 字节数（`pcm_bytes_written`），结合 `_audio_player_std_clock` 获取的采样率/位深/声道数换算为秒数
- **进度百分比**：`progress = elapsed_seconds / duration_seconds`

### 3.2 新增全局变量

```c
static size_t  current_file_size = 0;       // 当前播放文件的字节数
static int     current_sample_rate = 44100;  // 当前采样率
static int     current_channels = 2;         // 声道数
static int     current_bits = 16;            // 位深
static size_t  pcm_bytes_written = 0;        // 累计写入的 PCM 字节数
static bool    is_user_seeking = false;      // 用户正在拖动进度条
static lv_obj_t *progress_slider = NULL;     // 进度条
static lv_obj_t *label_time_cur = NULL;      // 当前时间标签
static lv_obj_t *label_time_total = NULL;    // 总时长标签
static lv_timer_t *progress_timer = NULL;    // 定时更新 timer
```

### 3.3 时钟回调获取音频参数

修改 `_audio_player_std_clock`：

```c
static esp_err_t _audio_player_std_clock(uint32_t rate, uint32_t bits_cfg, i2s_slot_mode_t ch)
{
    current_sample_rate = rate;
    current_bits = bits_cfg;
    current_channels = (ch == I2S_SLOT_MODE_MONO) ? 1 : 2;
    return ESP_OK;
}
```

### 3.4 write 回调累加字节数

修改 `_audio_player_write_fn`：

```c
static esp_err_t _audio_player_write_fn(void *audio_buffer, size_t len, size_t *bytes_written, uint32_t timeout_ms)
{
    esp_err_t ret = bsp_i2s_write(audio_buffer, len, bytes_written, timeout_ms);
    pcm_bytes_written += *bytes_written;
    return ret;
}
```

### 3.5 LVGL 定时器更新进度条

创建一个 LVGL timer（500ms 周期），在回调中：

1. 计算 `elapsed_s = pcm_bytes_written / (sample_rate * channels * bytes_per_sample)`
2. 计算 `duration_s = file_size * 8 / 128000`（估算）
3. 如果 `!is_user_seeking`，更新 slider 值和时间标签

### 3.6 拖动跳转（Seek）

当用户拖动进度条释放时（`LV_EVENT_VALUE_CHANGED`）：

1. 获取 slider 百分比值（0~1000）
2. 计算目标文件字节位置：`target = file_size * percent / 1000`
3. 停止当前播放（`audio_player_stop()`）
4. 重新打开文件，`fseek(fp, target, SEEK_SET)`
5. 调用 `audio_player_play(fp)`，MP3 解码器内部会自动寻找下一个同步字
6. 重置 `pcm_bytes_written` 为对应的估算值

事件处理：
- `LV_EVENT_PRESSED` → 设置 `is_user_seeking = true`，防止 timer 覆盖用户拖动
- `LV_EVENT_RELEASED` → 执行 seek 操作，然后设置 `is_user_seeking = false`

### 3.7 播放状态联动

| 事件 | 进度条行为 |
|------|-----------|
| 开始新曲 (`play_index`) | `pcm_bytes_written = 0`，slider 回到 0，更新总时长标签 |
| 播放结束自动下一首 (IDLE callback) | 同上 |
| 暂停 | timer 停止更新（检测 state） |
| 恢复 | timer 继续更新 |
| 退出播放器 | 删除 timer |

---

## 四、不改动的部分

- 文件夹选择覆盖层逻辑不变
- 音量控制逻辑不变
- AI 语音控制接口不变
- audio_player 组件内部代码不修改

---

## 五、执行步骤

1. 新增进度追踪相关全局变量
2. 修改 `_audio_player_std_clock` — 记录采样率/声道/位深
3. 修改 `_audio_player_write_fn` — 累加 PCM 字节数
4. 修改 `play_index()` — 获取文件大小，重置 pcm_bytes_written
5. 新增 `progress_timer_cb()` — 定时更新进度条和时间标签
6. 新增 `progress_slider_cb()` — 处理用户拖动跳转
7. 修改 `music_ui()` — 调整布局坐标，创建进度条 + 时间标签 + timer
8. 修改 `btn_folder_confirm_cb()` — dropdown 坐标调整
9. 修改 `btn_music_back_cb()` — 删除 timer
10. 修改 `_audio_player_callback` IDLE 分支 — 新曲开始时重置进度
