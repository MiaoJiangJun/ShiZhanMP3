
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

