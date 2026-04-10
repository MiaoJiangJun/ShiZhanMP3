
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

