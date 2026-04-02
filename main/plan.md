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
