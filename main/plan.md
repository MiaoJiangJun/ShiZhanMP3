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
