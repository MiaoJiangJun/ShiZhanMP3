
# 音乐播放器界面重设计计划（view_music 双屏 + FFT 频谱图）

> 本文档描述 `view_music.c` 的重构设计：将单一界面拆分为"文件库界面"与"播放器界面"两个页面，并在播放器界面中加入基于 ESP-DSP `dsps_fft2r_fc32` 实现的实时频谱图。
> 所有实现须符合 CODING_STANDARD.md 编码规范与 README.md 中的前后端分离架构。

---

## 零、核心约束

| 约束 | 值 | 说明 |
|------|-----|------|
| 屏幕分辨率 | 320 × 240 px | 两个界面均占满全屏 |
| LVGL 容器 | `icon_in_obj`（全局，320×240） | 与其他 view 模块一致 |
| 字体 | `font_alipuhui20` (20px)，`lv_font_montserrat_14/20/24` | 保持与现有 UI 风格一致 |
| DSP 库 | `espressif__esp-dsp`（已在 managed_components 中） | 提供 `dsps_fft2r_fc32` |
| FFT 大小 | 256 点 | 平衡处理速度与频率分辨率（ESP32-S3 约 1ms 内完成） |
| PCM 采样 | 16-bit, 44100 Hz / 48000 Hz, 双声道 | music_ctrl 提供 PCM 钩子 |
| 主题色 | 橙色 `#f87c30` | 与现有界面保持统一 |

---

## 一、整体架构

```
view/view_music.c
    ├── s_show_library()        ← 文件库界面（选目录、选歌、调音量）
    └── s_show_player()         ← 播放器界面（进度、切歌、播放/暂停、FFT频谱图）
              │
              调用
              ▼
ctrl/music_ctrl.c（扩展 PCM 钩子接口）
    ├── music_ctrl_set_pcm_hook()  ← 新增：注册 PCM 原始数据回调
    └── ...（现有 API 不变）
              │
              调用
              ▼
espressif__esp-dsp（dsps_fft2r_fc32）← FFT 计算（仅在 view 层调用）
```

**核心原则**：
- FFT 计算在 LVGL 定时器回调中执行（LVGL 任务上下文），无需单独创建任务
- PCM 钩子由 audio_player 的内部写回调调用，写入双缓冲区，**不在 LVGL 任务中执行**
- `view_music.c` 中**禁止**出现任何 `fopen/fread`；`music_ctrl.c` 中**禁止**出现任何 LVGL API

---

## 二、界面一：文件库界面（320×240）

### 2.1 布局图

```
+----------------------------------+  y=0
| [←]       音乐播放器             |  40px  标题栏（橙色 #f87c30）
+----------------------------------+  y=40
|                                  |
|  [📁 点击选择音乐文件夹          ]|  y=52   按钮 w=280, h=36（灰底 #f0f0f0）
|                                  |  y=88  （8px 间距）
|  ┌──────────────────────────────▼|  y=96  下拉选曲列表 w=280, h=36
|  |  歌曲名称 Dropdown            | |        font_alipuhui20
|  └────────────────────────────── |  y=132
|                                  |  y=132 （16px 间距）
|  🔉 ──────────────────── 🔊      |  y=148  音量滑动条 w=220
|        音量: 70                   |  y=168  音量数值标签
|                                  |
|  ╔══════════════════════════════╗|  y=188
|  ║      ▶ 进入播放器            ║|  y=188  进入按钮 w=280, h=44
|  ╚══════════════════════════════╝|  y=232
+----------------------------------+  y=240
```

### 2.2 交互说明

| 控件 | 操作 | 效果 |
|------|------|------|
| `[←]` 返回按钮 | 点击 | `music_ctrl_deinit()` → 退出应用（同现有逻辑） |
| 文件夹选择按钮 | 点击 | 弹出文件夹浏览覆盖层（复用现有 `s_open_folder_select()` 逻辑） |
| 歌曲下拉列表 | 选择变化 | 更新当前索引（不自动播放，保持现有逻辑） |
| 音量滑动条 | 拖动 | 实时调用 `music_ctrl_set_volume()` |
| `▶ 进入播放器` 按钮 | 点击 | 销毁文件库界面对象，调用 `s_show_player()` 创建播放器界面 |

### 2.3 LVGL 对象树

```c
icon_in_obj (320×240)
  └── s_lib_cont           /* lv_obj, 320×240, 文件库容器 */
        ├── title_bar      /* lv_obj, 320×40, #f87c30 */
        │     ├── btn_back
        │     └── lbl_title "音乐播放器"
        ├── btn_folder     /* lv_btn, 280×36, 文件夹选择 */
        │     └── s_label_folder_select
        ├── s_music_list   /* lv_dropdown, 280×36 */
        ├── s_volume_slider /* lv_slider, 220×10 */
        ├── lbl_vol_min    /* LV_SYMBOL_VOLUME_MID */
        ├── lbl_vol_max    /* LV_SYMBOL_VOLUME_MAX */
        ├── lbl_vol_val    /* "70" 动态更新 */
        └── btn_enter_player /* lv_btn, 280×44, #f87c30 → s_show_player() */
```

---

## 三、界面二：播放器界面（320×240）

### 3.1 布局图

```
+----------------------------------+  y=0
| [←库]   歌曲名称.mp3             |  40px  标题栏（橙色 #f87c30）
+----------------------------------+  y=40
|  ▌▌▌▎▎▌▌▌▎▎▌▌▌▎▎▌▌▌▎▎▌▌▌▎▎▌▌▌▎   |  y=40
|  ▌▌▌▌▌▌▌▌▌▌▌▌▌▌▌▌▌▌▌▌▌▌▌▌▌▌▌▌▌▌  |  100px  FFT 频谱图区域
|  ██████████████████████████████  |  y=140
+----------------------------------+  y=140
|                                  |  y=148
|  0:00 ──────────────────── 3:45  |  24px  进度条 + 时间标签
|                                  |  y=172
+----------------------------------+  y=172
|  [|◀]     [▶‖]     [▶|]          |  56px  控制按钮区
|                                  |
+----------------------------------+  y=228
|                                  |  y=228  （12px 底部留白）
+----------------------------------+  y=240
```

### 3.2 FFT 频谱图详细设计

#### 频谱图尺寸

| 参数 | 值 |
|------|----|
| 区域大小 | 300 × 90 px（左右各留 10px padding） |
| 频带数量 | 20 条 |
| 每条宽度 | 12 px |
| 条间间距 | 3 px |
| 总占用宽度 | 20 × (12+3) - 3 = 297 px ≈ 300 px |
| 频谱图 Y 起始 | y=45（标题栏下 5px） |
| 实现方式 | `lv_canvas`（静态像素绘制）或 20 个 `lv_bar`（简单实现，推荐） |

#### FFT 计算流程

```
PCM 双缓冲区（s_pcm_buf[2][FFT_SIZE]，int16_t）
        │
        │ PCM 钩子（ISR级/audio任务写入，原子切换缓冲区索引）
        ▼
s_fft_timer_cb（每 100ms，LVGL 任务）
  1. 取出非活跃缓冲区的 FFT_SIZE(256) 个 int16_t 样本（双声道取左声道或混合）
  2. 转换为 float，乘 Hanning 窗（s_hann_table[256]，静态预计算）
  3. dsps_fft2r_fc32(s_fft_buf, FFT_SIZE) → 原位 FFT
  4. 计算幅度：mag[i] = sqrtf(re*re + im*im)，取前 FFT_SIZE/2=128 个频箱
  5. 对数压缩：db[i] = 20*log10f(mag[i] / FFT_SIZE + 1e-6f)，钳位到 [-60, 0] dB
  6. 线性映射：height = (db[i] + 60) / 60.0f * BAR_MAX_HEIGHT
  7. 平滑：显示值 = max(prev * 0.75f, height)（快升慢降视觉效果）
  8. 将 128 个频箱分组合并成 20 个频带（低频多箱合并，高频少合并 → 对数分组）
  9. 更新 20 个 lv_bar 高度
```

#### FFT 频带分组（对数间隔）

128 个频箱（0~22050 Hz），按对数分组映射到 20 个显示频带：

| 频带 | 频率范围（近似） | 合并频箱数 |
|------|----------------|----------|
| 1-3  | 86~516 Hz      | 各 3 箱  |
| 4-8  | 516~2.6kHz    | 各 5 箱  |
| 9-14 | 2.6~8.6kHz    | 各 8 箱  |
| 15-20| 8.6~22kHz     | 各 10 箱 |

（具体分组边界在代码中通过 `s_band_starts[21]` 静态数组定义）

#### 颜色方案（根据高度动态着色）

| 高度比例 | 颜色 |
|---------|------|
| 0% ~ 50% | `#4caf50`（绿色） |
| 50% ~ 75% | `#ffeb3b`（黄色） |
| 75% ~ 100% | `#f44336`（红色） |

（使用 `lv_bar` + 自定义 indicator 样式，或以 `lv_canvas` 像素绘制实现渐变）

### 3.3 LVGL 对象树

```c
icon_in_obj (320×240)
  └── s_player_cont          /* lv_obj, 320×240, 播放器容器 */
        ├── title_bar        /* lv_obj, 320×40, #f87c30 */
        │     ├── btn_back_to_lib  /* [←库] → s_show_library() */
        │     └── s_lbl_track_name /* 当前歌曲名（长文本循环滚动） */
        ├── s_spectrum_cont  /* lv_obj, 320×100, y=40, 频谱图容器（黑底） */
        │     └── s_bars[20] /* 20 个 lv_bar，竖向，底部对齐 */
        ├── s_progress_slider /* lv_slider, 200×8, y=156 */
        ├── s_label_time_cur  /* "0:00" */
        ├── s_label_time_total/* "0:00" */
        ├── s_btn_play_pause  /* lv_btn, 50×50, 圆形, y=178 */
        │     └── s_label_play_pause
        ├── btn_prev          /* lv_btn, 50×50, y=178 */
        └── btn_next          /* lv_btn, 50×50, y=178 */
```

### 3.4 交互说明

| 控件 | 操作 | 效果 |
|------|------|------|
| `[←库]` 返回按钮 | 点击 | 停止 FFT 定时器、停止进度定时器 → `s_show_library()` |
| 歌曲标题标签 | 长文本 | `LV_LABEL_LONG_SCROLL_CIRCULAR` 循环滚动 |
| FFT 频谱图 | 自动 | 每 100ms 刷新一次（`s_fft_timer`） |
| 进度条 | 拖动 | 按下时 `s_user_seeking=true`，释放时 `music_ctrl_seek()`|
| 播放/暂停按钮 | 点击 | 复用现有 `s_btn_play_pause_cb` 逻辑 |
| 上一首/下一首 | 点击 | 复用现有 `s_btn_prev_next_cb` 逻辑，同时更新标题标签 |

---

## 四、music_ctrl 扩展（新增 PCM 钩子）

### 4.1 新增 API（`ctrl/music_ctrl.h`）

```c
/**
 * @brief PCM 原始数据钩子函数类型。
 *        在 audio_player 内部写 I2S 时调用，运行于 audio 任务上下文（非 LVGL 任务）。
 *        实现必须极短（不可阻塞），仅执行 memcpy 到双缓冲区。
 * @param[in] samples     PCM 样本数组（int16_t 交错声道，左/右/左/右...）
 * @param[in] num_samples 样本总数（= 帧数 × 声道数）
 */
typedef void (*music_pcm_hook_t)(const int16_t *samples, int32_t num_samples);

/**
 * @brief 注册 PCM 数据钩子。传 NULL 取消注册。
 *        仅允许注册一个钩子，重复注册会覆盖前者。
 */
void music_ctrl_set_pcm_hook(music_pcm_hook_t hook);
```

### 4.2 双缓冲区设计（`view_music.c` 内）

```c
#define FFT_SIZE  256
#define FFT_BANDS 20

/* 双缓冲（PCM 钩子写入，FFT 定时器读取） */
static int16_t  s_pcm_buf[2][FFT_SIZE];
static volatile uint8_t s_pcm_write_idx = 0;   /* 当前写缓冲区索引 */
static volatile int32_t s_pcm_filled    = 0;    /* 当前写缓冲区已填充样本数 */

/* FFT 工作缓冲区（float，复数交错 re[0],im[0],re[1],im[1],...） */
static float    s_fft_buf[FFT_SIZE * 2];
static float    s_hann_table[FFT_SIZE];  /* 静态预计算 Hanning 窗 */
static float    s_band_mag[FFT_BANDS];   /* 平滑后的频带幅度（0.0~1.0） */

/* 频带分组边界（频箱索引，含右端点，共 21 个值对应 20 个频带） */
static const uint8_t s_band_starts[FFT_BANDS + 1] = {
    0, 2, 4, 6, 9, 12, 16, 21, 27, 34,
    43, 53, 64, 76, 89, 96, 102, 108, 114, 120, 128
};
```

### 4.3 PCM 钩子实现（`view_music.c`）

```c
/* 运行于 audio 任务，必须极短 */
static void s_pcm_hook(const int16_t *samples, int32_t num_samples)
{
    int32_t i = 0;
    while (i < num_samples && s_pcm_filled < FFT_SIZE) {
        /* 双声道：只取左声道（偶数下标），写入当前写缓冲 */
        s_pcm_buf[s_pcm_write_idx][s_pcm_filled++] = samples[i];
        i += 2; /* 跳过右声道 */
    }
    if (s_pcm_filled >= FFT_SIZE) {
        /* 切换缓冲区（原子写，ESP32 单核操作可视为原子） */
        s_pcm_write_idx ^= 1;
        s_pcm_filled = 0;
    }
}
```

### 4.4 FFT 定时器回调（`view_music.c`，每 100ms，LVGL 任务）

```c
static void s_fft_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (audio_player_get_state() != AUDIO_PLAYER_STATE_PLAYING) return;

    /* 读取非活跃缓冲区 */
    uint8_t read_idx = s_pcm_write_idx ^ 1;
    for (int32_t i = 0; i < FFT_SIZE; i++) {
        float sample = (float)s_pcm_buf[read_idx][i] / 32768.0f;
        s_fft_buf[2 * i]     = sample * s_hann_table[i]; /* 实部 × 汉宁窗 */
        s_fft_buf[2 * i + 1] = 0.0f;                     /* 虚部 = 0 */
    }

    dsps_fft2r_fc32(s_fft_buf, FFT_SIZE); /* 原位 FFT */
    dsps_bit_rev2r_fc32(s_fft_buf, FFT_SIZE); /* 位反转 */

    /* 计算频带幅度并平滑 */
    for (int32_t b = 0; b < FFT_BANDS; b++) {
        float peak = 0.0f;
        for (int32_t k = s_band_starts[b]; k < s_band_starts[b + 1]; k++) {
            float re  = s_fft_buf[2 * k];
            float im  = s_fft_buf[2 * k + 1];
            float mag = sqrtf(re * re + im * im) / (FFT_SIZE / 2);
            if (mag > peak) peak = mag;
        }
        float db   = 20.0f * log10f(peak + 1e-6f); /* -60 ~ 0 dB */
        float norm = (db + 60.0f) / 60.0f;          /* 归一化 0~1 */
        if (norm < 0.0f) norm = 0.0f;
        if (norm > 1.0f) norm = 1.0f;
        /* 快升慢降平滑 */
        if (norm > s_band_mag[b]) {
            s_band_mag[b] = norm;
        } else {
            s_band_mag[b] = s_band_mag[b] * 0.75f + norm * 0.25f;
        }
        /* 更新 bar 高度 */
        int32_t bar_h = (int32_t)(s_band_mag[b] * BAR_MAX_HEIGHT);
        lv_bar_set_value(s_bars[b], bar_h, LV_ANIM_OFF);
    }
}
```

---

## 五、界面切换逻辑

```
view_music_show()
      │
      ├── bsp_sdcard_mount()
      ├── music_ctrl_init(s_on_music_evt)
      ├── s_fft_init()          ← 初始化 Hanning 窗、调用 dsps_fft2r_init_fc32()
      └── s_show_library()      ← 创建文件库界面

s_show_library()
      │ 创建 s_lib_cont 及其子控件
      │ 注册音量/文件夹/选歌回调
      │ music_ctrl_set_pcm_hook(NULL)   ← 关闭 FFT 钩子
      └── 等待用户点击"进入播放器"

[点击"进入播放器"] → s_btn_enter_player_cb()
      │ lv_obj_del(s_lib_cont)
      └── s_show_player()

s_show_player()
      │ 创建 s_player_cont 及其子控件
      │ music_ctrl_set_pcm_hook(s_pcm_hook)  ← 注册 PCM 钩子
      │ s_progress_timer = lv_timer_create(s_progress_timer_cb, 500, NULL)
      └── s_fft_timer = lv_timer_create(s_fft_timer_cb, 100, NULL)

[点击播放器"←库"] → s_btn_back_to_lib_cb()
      │ lv_timer_del(s_progress_timer)
      │ lv_timer_del(s_fft_timer)
      │ music_ctrl_set_pcm_hook(NULL)  ← 关闭 PCM 钩子
      │ lv_obj_del(s_player_cont)
      └── s_show_library()

[点击库界面"←"] → s_btn_back_cb()
      │ lv_timer_del（若存在）
      │ music_ctrl_set_pcm_hook(NULL)
      │ dsps_fft2r_deinit_fc32()
      │ music_ctrl_deinit()
      └── lv_obj_del(icon_in_obj)
```

---

## 六、静态内存占用估算

| 变量 | 大小 | 位置 |
|------|------|------|
| `s_pcm_buf[2][256]` | 1024 B | 静态（内部 RAM） |
| `s_fft_buf[512]` (float) | 2048 B | 静态（内部 RAM） |
| `s_hann_table[256]` (float) | 1024 B | 静态（内部 RAM，预计算一次） |
| `s_band_mag[20]` (float) | 80 B | 静态（内部 RAM） |
| ESP-DSP FFT 系数表（256点） | 1024 B | `dsps_fft2r_init_fc32` 内部分配（PSRAM 可选） |
| **合计** | **~5.2 KB** | |

---

## 七、文件变更摘要

### 修改文件

| 文件 | 修改内容 |
|------|---------|
| `main/ctrl/music_ctrl.h` | 新增 `music_pcm_hook_t` 类型定义及 `music_ctrl_set_pcm_hook()` 声明 |
| `main/ctrl/music_ctrl.c` | 实现 `music_ctrl_set_pcm_hook()`；在 audio_player 写回调中调用钩子 |
| `main/view/view_music.c` | **完全重写**：拆分为 `s_show_library()` + `s_show_player()`，加入 FFT 相关代码 |

### 无需修改文件

| 文件 | 理由 |
|------|------|
| `main/view/view_music.h` | 对外接口 `view_music_show()` 签名不变 |
| `main/app_ui_common.h` | 调用方式不变 |
| `main/CMakeLists.txt` | ESP-DSP 已在 managed_components 中，无需手动添加 |

---

## 八、实施顺序

```
Step 1  music_ctrl.h：新增 music_pcm_hook_t 类型 + music_ctrl_set_pcm_hook() 声明
Step 2  music_ctrl.c：实现 PCM 钩子注册逻辑，在 audio_player 写回调中触发
Step 3  view_music.c：实现 s_fft_init()（Hanning 窗预计算 + dsps_fft2r_init_fc32）
Step 4  view_music.c：实现 s_show_library()（文件夹选择 + 下拉选歌 + 音量滑动条 + 进入按钮）
Step 5  view_music.c：实现 s_show_player()（标题栏 + 频谱图容器 + 20个bar + 进度条 + 控制按钮）
Step 6  view_music.c：实现 s_pcm_hook() 双缓冲写入，s_fft_timer_cb() FFT 计算与 bar 更新
Step 7  view_music.c：实现界面切换回调（s_btn_enter_player_cb / s_btn_back_to_lib_cb）
Step 8  整体联调：验证 FFT 频谱响应、界面切换流畅度、内存占用
```

---

## 九、注意事项

1. **PCM 钩子线程安全**：钩子在 audio 任务中调用，双缓冲区切换依赖单字节原子写（`s_pcm_write_idx ^= 1`），ESP32-S3 Xtensa 单指令写入可视为原子，无需互斥锁。
2. **FFT 未初始化保护**：`s_fft_timer_cb` 开头检查 `dsps_fft2r_initialized == 1`，避免未初始化时崩溃。
3. **`lv_bar` 竖向设置**：使用 `lv_obj_set_style_transform_angle` 或直接设置 `height > width` + `lv_bar` 方向为 `LV_BAR_MODE_NORMAL`，`lv_bar_set_range(bar, 0, BAR_MAX_HEIGHT)`，根据当前 LVGL 版本选择合适的竖向 bar 实现方式（lv_bar 在 lvgl8 默认横向，竖向需设置尺寸为高>宽，但仍是水平进度条方向——考虑改用 `lv_obj` + `lv_obj_set_height` 动态调整代替 `lv_bar`）。
4. **频谱图底部对齐**：使用父容器 `s_spectrum_cont` 的坐标系，每个频谱 bar 固定 x 坐标，y 坐标 = 容器高度 - bar_height（底部对齐视觉效果）。建议用 `lv_obj` 而非 `lv_bar` 实现，直接设置高度和 y 坐标，更灵活。
5. **dsps_bit_rev2r_fc32**：FFT 执行后需调用位反转，确认 ESP-DSP 版本是否独立提供此函数（部分版本在 `dsps_fft2r_fc32` 内部已处理，需查头文件确认）。
6. **音量标签实时更新**：文件库界面的音量滑动条事件回调中，同时调用 `lv_label_set_text_fmt(lbl_vol_val, "%d", vol)` 更新数值显示。
7. **文件夹覆盖层复用**：`s_open_folder_select()` 逻辑保持不变，仍在 `lv_scr_act()` 上叠加覆盖层，两个界面均可触发。

---

# 小说阅读器功能实现计划（view_novel / novel_ctrl）

> 本文档描述小说阅读器功能的完整设计：文件浏览器、静态翻页阅读器、内存策略、ctrl/view 分层接口。
> 所有实现须符合 README.md 的前后端分离架构与 CODING_STANDARD.md 代码规范。
> **架构版本**：静态翻页（page-by-page），已放弃全局滚动方案。

---

## 零、核心约束与设计前提

| 约束 | 值 | 影响 |
|------|-----|------|
| 小说文件大小 | 10 ~ 20 MB | **不可全量加载**，必须按页读取 |
| 屏幕尺寸 | 320 × 240 px | 阅读区 320 × 208 px（底栏占 32 px） |
| 字体 | `font_alipuhui20`（20px 高，行距 4px） | 中文 ~20px/字，每行约 15 字，每屏约 8-9 行 |
| 可用 PSRAM | 8 MB（共享） | 预读缓冲静态全局，目标占用 < 8 KB |
| 文本编码 | 仅支持 UTF-8 | 汉字 3 字节/字符；读取时须 UTF-8 边界对齐 |
| SD 挂载点 | `/sdcard`（复用 `SD_MOUNT_POINT`） | 与 view_sdcard 共享挂载机制 |

---

## 一、整体架构（遵循 README 四层模型）

```
view/view_novel.c   ← 仅含 LVGL UI 代码：文件浏览、阅读器界面、弹窗
        │ 调用
ctrl/novel_ctrl.c   ← 状态机、文件管理、分页逻辑、缓冲区管理
        │ 调用
(POSIX FS)          ← fopen / fread / fseek（直接操作，无额外 service 层）
```

`view_novel.c` 中**禁止**出现任何 `fopen / fread / fseek`。
`novel_ctrl.c` 中**禁止**出现任何 LVGL API。

---

## 二、内存策略（重点）

### 2.1 静态翻页（Page-by-page）设计思路

放弃滚动方案，每次翻页都通过 LVGL 动态测量确定精确的页边界，屏幕内容完全静态展示，消除 LVGL 大文本重排开销。

```
文件：  [====================================================== 15 MB .txt ======]
         ^           ^           ^           ^            ^
       page 0      page 1      page 2      page 3        ...
         |_bytes_0___|_bytes_1___|_bytes_2___|_bytes_3___|
         （每页字节数由 LVGL 动态测量决定，不固定）
```

- 不预先扫描整文件，不建立全局索引
- 每次通过 `novel_ctrl_fill_buf()` 预读 4 KB，再由 View 层用 `lv_txt_get_size()` 二分查找精确的页边界字节数
- 确定边界后调用 `novel_ctrl_advance_page(bytes_used)` 提交，将当前偏移压入历史栈并推进到下一页

### 2.2 内存缓冲区

| 缓冲区 | 大小 | 位置 | 用途 |
|--------|------|------|------|
| `s_read_buf`（view 层） | `NOVEL_READ_BUF_BYTES + 8 = 4104 B` | 静态全局（内部 RAM） | 预读缓冲，生命周期覆盖阅读器存续期 |
| `s_page_stack`（ctrl 层） | `NOVEL_PAGE_STACK_SIZE × 4 = 2048 B` | 静态全局（内部 RAM） | 页偏移历史栈（最多 512 页后退能力） |

**总占用：约 6.2 KB**，不依赖 PSRAM 动态分配。

**常量定义**（`novel_ctrl.h`）：

```c
#define NOVEL_READ_BUF_BYTES  4096   /* 预读缓冲字节数 */
#define NOVEL_PAGE_STACK_SIZE 512    /* 历史栈容量（页数）*/
#define NOVEL_EST_PAGE_BYTES  600    /* 估算每页字节数（仅用于总页数计算）*/
```

### 2.3 UTF-8 边界对齐

**读取后尾部截断**（`s_trim_utf8_tail`）：`fread` 读满后末尾可能切断汉字，从末尾向前跳过续字节直到首字节，在此截断：

```c
static int32_t s_trim_utf8_tail(char *buf, int32_t len)
{
    int32_t i = len - 1;
    while (i >= 0 && ((uint8_t)buf[i] & 0xC0) == 0x80) { i--; }
    if (i < 0) { buf[0] = '\0'; return 0; }
    /* 检查末尾首字节是否完整 */
    uint8_t lead = (uint8_t)buf[i];
    int32_t expected = 1;
    if      ((lead & 0xE0) == 0xC0) { expected = 2; }
    else if ((lead & 0xF0) == 0xE0) { expected = 3; }
    else if ((lead & 0xF8) == 0xF0) { expected = 4; }
    if ((len - i) < expected) { buf[i] = '\0'; return i; }
    buf[len] = '\0';
    return len;
}
```

**跳页后起始对齐**（`s_align_utf8_start`）：`fseek` 到估算偏移后，向前逐字节扫描，跳过续字节直到首字节，确保从完整字符起读取。

### 2.4 编码检测

打开文件时扫描前 512 字节，逐字节验证 UTF-8 多字节序列合法性。若检测到非法字节（GBK 高字节），`novel_ctrl_is_utf8()` 返回 `false`，View 层显示编码错误弹窗并拒绝打开。

**边界处理**：当多字节序列被 512 字节采样末尾截断时，视为有效（`break` 而非 `return false`），避免合法 UTF-8 文件被误判。

---

## 三、Controller 层 API 设计（`ctrl/novel_ctrl.h`）

```c
/** 预读缓冲字节数（View 层 s_read_buf 须 >= NOVEL_READ_BUF_BYTES + 8） */
#define NOVEL_READ_BUF_BYTES  4096
/** 历史栈容量（最多支持连续前进 512 页后仍可逐页后退） */
#define NOVEL_PAGE_STACK_SIZE 512
/** 估算每页字节数（仅用于总页数估算，不影响实际分页精度） */
#define NOVEL_EST_PAGE_BYTES  600

/** 打开文件并定位到正文起始位置（跳过 BOM，同时进行 UTF-8 编码检测）。 */
esp_err_t novel_ctrl_open(const char *filepath);

/** 关闭文件，重置所有内部状态。幂等调用安全。 */
void novel_ctrl_close(void);

/**
 * 从当前页起始偏移预读最多 buf_len-1 字节，UTF-8 末尾对齐后追加 '\0'。
 * 此函数不修改任何状态（可重复调用），供 View 层反复测量使用。
 * 返回实际字节数（不含 '\0'）；0 表示已到文件末尾。
 */
int32_t novel_ctrl_fill_buf(char *buf, int32_t buf_len);

/**
 * 提交当前页消耗了 bytes_used 字节：
 *  1) 将旧起始偏移压入历史栈
 *  2) s_cur_offset += bytes_used
 * bytes_used 由 View 层动态测量所得。
 */
void novel_ctrl_advance_page(int32_t bytes_used);

/** 从历史栈弹出上一页偏移，后退一页。返回 false = 已在首页，未操作。 */
bool novel_ctrl_back_page(void);

/**
 * 跳转到估算页索引（0-based）。超出范围时钳位。
 * 同时清空历史栈（之后无法后退）。
 */
void novel_ctrl_jump_to_page(int32_t page_idx);

/** 是否处于首页（历史栈为空）。 */
bool novel_ctrl_is_first_page(void);

/** 是否已到文件末尾（fill_buf 将返回 0）。 */
bool novel_ctrl_is_eof(void);

/** 当前页索引（= 历史栈深度，即已前进页数，0-based）。 */
int32_t novel_ctrl_get_cur_page(void);

/** 估算总页数（= ceil((file_size - bom) / NOVEL_EST_PAGE_BYTES)）。 */
int32_t novel_ctrl_get_total_pages(void);

/** 已打开文件的文件名（不含路径）。未打开时返回 ""。 */
const char *novel_ctrl_get_filename(void);

/** 是否为合法 UTF-8 编码（扫描文件头 512 字节判断）。 */
bool novel_ctrl_is_utf8(void);
```

### 3.1 内部状态（`novel_ctrl.c` 静态变量）

```c
static FILE    *s_fp            = NULL;
static long     s_file_size     = 0;
static long     s_cur_offset    = 0;        /* 当前页起始字节偏移 */
static long     s_content_start = 0;        /* BOM 后的正文起始偏移 */
static char     s_filename[128] = {0};
static bool     s_is_utf8       = true;

/* 页偏移历史栈 */
static long     s_page_stack[NOVEL_PAGE_STACK_SIZE];
static int32_t  s_stack_top    = 0;         /* 栈顶指针（= 当前页索引）*/
```

### 3.2 历史栈溢出处理

当已连续前进超过 `NOVEL_PAGE_STACK_SIZE` 页（512 页）时，通过 `memmove` 丢弃最旧的记录，始终保留最近 512 页的回退能力，不阻断翻页。

---

## 四、View 层 UI 设计（`view/view_novel.c`）

### 4.1 界面状态机

```
view_novel_show()
      │
      ▼
  [BROWSER]  ──── 点击 .txt 文件 ────▶  [READER]
      │                                      │
      │ 点击返回/根目录                         │ 点击退出
      ▼                                      ▼
   退出应用（lv_obj_del icon_in_obj）        BROWSER
```

### 4.2 文件浏览器界面（参考 view_sdcard.c）

```
+----------------------------------+  y=0
| [←]  选择小说 (32GB)             |  40px 标题栏（紫色 #7B68EE）
+----------------------------------+  y=40
| 📁 2024新书/                     |
| 📄 三体.txt                      |
| 📁 玄幻/                         |
| 📄 斗破苍穹.txt                   |
|  ...（仅显示目录和 .txt 文件）    |
+----------------------------------+  y=240
```

**关键设计点**：
- SD 挂载在独立低优先级任务（`s_mount_task`）中进行，完成后再构建按钮列表，避免阻塞 LVGL 任务
- 过滤规则：`d_type == DT_DIR` 或扩展名 `txt`（`strcasecmp`）
- 目录图标：`LV_SYMBOL_DIRECTORY`；txt 图标：`LV_SYMBOL_LIST`
- 点击 .txt 文件：调用 `novel_ctrl_open(full_path)`，若 `!novel_ctrl_is_utf8()` 则显示编码错误弹窗，否则切换到阅读器
- 点击 `[←]`：`depth == 0` 时卸载 SD 并退出；否则返回上级目录

### 4.3 阅读器界面

#### 正常状态（顶栏隐藏，底部导航栏始终可见）

```
+----------------------------------+  y=0
|                                  |
|  [文本阅读区 320×208]             |
|  固定大小 lv_label（CLIP），      |
|  font_alipuhui20，浅色/深色背景   |
|                                  |
|  点击左 1/4：上一页               |
|  点击右 1/4：下一页               |
|  点击中间：显示/隐藏顶栏          |
+----------------------------------+  y=208
| [←上页]   第 12/345页   [下页→]  |  32px 底部导航栏（始终可见）
+----------------------------------+  y=240
```

#### 点击中间区域后（顶栏浮现，3 秒后自动隐藏）

```
+----------------------------------+  y=0
| [←退出]  三体.txt      [👁深色]  |  40px 顶栏（半透明黑，叠加在文本区上方）
+----------------------------------+  y=40
|  文本阅读区（尺寸不变，320×208） |
|  文字被顶栏遮挡约 40px，可接受   |
+----------------------------------+  y=208
| [←上页]   第 12/345页   [下页→]  |  底部导航栏（始终可见）
+----------------------------------+  y=240
```

**注意**：顶栏以绝对定位覆盖在阅读区上方，**不改变**文本区高度，避免触发 LVGL 重排。

#### LVGL 对象结构

```c
s_reader_cont      /* lv_obj 全屏容器 320×240，clip_corner=true */
├── s_page_cont    /* lv_obj 文本阅读区，320×208（y=0），固定大小，不可滚动 */
│   └── s_text_label  /* lv_label，w=300，long_mode=LV_LABEL_LONG_CLIP，
│                        font_alipuhui20，line_space=4，注册 LV_EVENT_CLICKED */
├── s_top_bar      /* lv_obj 40px 顶栏，默认 HIDDEN，绝对位置 y=0 */
│   ├── [←退出] 按钮
│   ├── 文件名标签
│   └── [深色模式] 按钮
└── s_bot_nav      /* lv_obj 32px 底部导航栏，始终可见，y=208 */
    ├── s_btn_prev     /* [←上页] 按钮 */
    ├── s_lbl_page     /* "当前页/总页数" 标签 */
    └── s_btn_next     /* [下页→] 按钮 */
```

### 4.4 LVGL 动态测量页边界（核心算法）

阅读区文本可用高度 `S_TEXT_H = 196 px`，文本换行宽度 `S_PAGE_W = 300 px`，行距 `S_LINE_SPACE = 4`。

```c
/* View 层：二分查找当前预读缓冲中实际能填满阅读区的最大字节数 */
static int32_t s_measure_fit_bytes(char *buf, int32_t buf_len)
{
    lv_point_t sz;
    /* 先检测全部内容是否已经不超高 */
    lv_txt_get_size(&sz, buf, &font_alipuhui20, 0, S_LINE_SPACE,
                    S_PAGE_W, LV_TEXT_FLAG_NONE);
    if (sz.y <= S_TEXT_H) { return buf_len; }

    /* 二分查找最大合适字节数 */
    int32_t lo = 0, hi = buf_len, best = 0;
    while (lo <= hi) {
        int32_t mid = (lo + hi) / 2;
        /* UTF-8 向前对齐 */
        while (mid > 0 && ((uint8_t)buf[mid] & 0xC0) == 0x80) { mid--; }
        char saved = buf[mid]; buf[mid] = '\0';
        lv_txt_get_size(&sz, buf, &font_alipuhui20, 0, S_LINE_SPACE,
                        S_PAGE_W, LV_TEXT_FLAG_NONE);
        buf[mid] = saved;
        if (sz.y <= S_TEXT_H) { best = mid; lo = mid + 1; }
        else                  { hi   = mid - 1; }
    }
    return best;
}
```

**翻页流程**：
1. `novel_ctrl_fill_buf(buf, BUF_LEN)` → 预读 ≤ 4096 字节（UTF-8 末尾已对齐）
2. `s_measure_fit_bytes(buf, n)` → 得到本页实际消耗字节数 `fit`
3. `buf[fit] = '\0'`，`lv_label_set_text_static(label, buf)`
4. `novel_ctrl_advance_page(fit)` → 压栈 + 推进偏移（翻下一页时调用）
5. 翻上一页：`novel_ctrl_back_page()` → 弹栈 → 重新执行步骤 1-3

### 4.5 跳页弹窗

点击底栏页码区域（可选扩展）或由外部触发，创建半透明模态弹窗：

```
+----------------------------------------------+  居中弹出
|  跳转到页：                                   |
|             第 12 页                          |
|  [-100] [-10] [-1]  [+1]  [+10]  [+100]      |
|                                               |
|      [  确认跳转  ]          [  取消  ]        |
+----------------------------------------------+
```

- `[-100][-10][-1][+1][+10][+100]` 按钮通过 `lv_event_get_user_data` 传入增量 delta，修改 `s_jump_target` 并实时更新页码显示
- 确认：`novel_ctrl_jump_to_page(s_jump_target)` → `s_refresh_page()` → 关闭弹窗
- 取消/点击遮罩：直接关闭弹窗，不跳转
- 弹窗设置 `LV_OBJ_FLAG_CLICKABLE` + 清除 `LV_OBJ_FLAG_EVENT_BUBBLE`，防止点击事件穿透到遮罩层

### 4.6 深色模式切换

通过静态变量 `s_dark_mode`（bool）控制：

| 元素 | 亮色模式 | 深色模式 |
|------|---------|---------|
| 文本区背景 | `#FFFFF0`（暖白） | `#1A1A2E` |
| 文字颜色 | `#1A1A2E` | `#E0E0E0` |
| 深色按钮图标 | `LV_SYMBOL_EYE_CLOSE` | `LV_SYMBOL_EYE_OPEN` |

切换时对相关对象依次调用 `lv_obj_set_style_*`，无需重建界面。

---

## 五、关键回调函数清单

| 函数名 | 触发条件 | 动作 |
|--------|---------|------|
| `s_file_btn_cb` | 点击文件列表按钮 | 进入子目录 或 打开 .txt 小说 |
| `s_browser_back_cb` | 点击浏览器 [←] | 返回上级 或 卸载SD退出 |
| `s_page_click_cb` | 点击文本阅读区（`LV_EVENT_CLICKED`） | 左 1/4：上一页；右 1/4：下一页；中间：切换顶栏显示 |
| `s_bar_hide_timer_cb` | 3 秒定时器 | 隐藏顶栏 |
| `s_exit_btn_cb` | 点击顶栏 [←退出] | `novel_ctrl_close()` → 返回浏览器界面 |
| `s_dark_mode_btn_cb` | 点击 [深色模式] | 切换 `s_dark_mode`，重设样式，重置隐藏定时器 |
| `s_prev_btn_cb` | 点击底栏 [←上页] | `novel_ctrl_back_page()` → 刷新文本 |
| `s_next_btn_cb` | 点击底栏 [下页→] | `novel_ctrl_advance_page()` → 刷新文本 |
| `s_jump_delta_cb` | 点击跳页弹窗增量按钮 | 修改 `s_jump_target`，更新弹窗页码显示 |
| `s_jump_confirm_cb` | 点击 [确认跳转] | `novel_ctrl_jump_to_page(s_jump_target)` → 刷新 |
| `s_jump_cancel_cb` | 点击 [取消] 或点击遮罩 | 关闭弹窗，不跳转 |

---

## 六、文件变更摘要

### 新增文件

| 路径 | 说明 |
|------|------|
| `main/ctrl/novel_ctrl.h` | Controller 层头文件，定义 API |
| `main/ctrl/novel_ctrl.c` | Controller 层实现：文件管理、分页、UTF-8 对齐 |
| `main/view/view_novel.h` | 已存在（占位），无需改动 |
| `main/view/view_novel.c` | **完全重写**：替换当前占位实现 |

### 修改文件

| 文件 | 修改内容 |
|------|---------|
| `main/CMakeLists.txt` | `APP_SRCS` 中增加 `"ctrl/novel_ctrl.c"`（`FEATURE_NOVEL` 块） |
| `main/app_ui_common.h` | 无需改动（`view_novel_show` 声明已存在） |
| `main/app_ui_common.c` | 无需改动（`FEATURE_NOVEL_EN=0` 存根已存在） |

---

## 七、事件流示意

```
用户操作                  view_novel.c                  novel_ctrl.c          文件系统
─────────                ─────────────                 ────────────          ──────────
进入小说图标  ──────────▶ view_novel_show()
                          s_mount_task()（独立任务）
                          bsp_sdcard_mount()
                          s_list_files("/sdcard")

点击 三体.txt ──────────▶ s_file_btn_cb()
                          novel_ctrl_open(path) ────────────────────────▶ fopen(path)
                                                        编码检测(512B)
                                                        BOM 处理
                          novel_ctrl_is_utf8()==false?
                            → s_show_encoding_error()
                          否则 s_open_reader()
                          s_refresh_page():
                            novel_ctrl_fill_buf() ───────────────────────▶ fread(4096B)
                                                        UTF-8 尾截断
                            s_measure_fit_bytes()   ◀── n bytes ──────────
                            buf[fit]='\0'
                            lv_label_set_text_static()

点击右 1/4 ──────────────▶ s_page_click_cb()
（下一页）                  s_next_page_action()
                            novel_ctrl_advance_page(fit) ─────────────── 压栈+推进偏移
                            s_refresh_page()           ◀── 下一页内容 ───

点击左 1/4 ──────────────▶ s_page_click_cb()
（上一页）                  s_prev_page_action()
                            novel_ctrl_back_page() ─────────────────────── 弹栈回退偏移
                            s_refresh_page()           ◀── 上一页内容 ───

点击中间区域 ────────────▶ s_page_click_cb()
                          s_show_bars() / s_hide_bars()
                          lv_timer重置（3s自动隐藏）

[←退出] ────────────────▶ s_exit_btn_cb()
                          s_show_browser()
                          novel_ctrl_close() ───────────────────────────▶ fclose(fp)
                                                        重置所有状态
```

---

## 八、实施顺序

```
Step 1  novel_ctrl.h：定义新 API（fill_buf / advance_page / back_page / jump / is_utf8）
Step 2  novel_ctrl.c：实现页历史栈、UTF-8 对齐、编码检测（含边界截断修复）
Step 3  CMakeLists.txt：将 novel_ctrl.c 加入 FEATURE_NOVEL 条件块
Step 4  view_novel.c：文件浏览器（SD挂载任务、目录列表、.txt 过滤、编码错误弹窗）
Step 5  view_novel.c：阅读器基础版（固定大小 page_cont、s_text_label CLIP、底部导航栏）
Step 6  view_novel.c：lv_txt_get_size 动态测量（s_measure_fit_bytes 二分查找）
Step 7  view_novel.c：顶栏（浮层叠加，3s定时器自动隐藏）
Step 8  view_novel.c：跳页弹窗、深色模式
Step 9  编译验证，烧录测试，重点验证翻页边界精度与视觉流畅度
```

---

## 九、注意事项

1. **SD 卡重复挂载**：`bsp_sdcard_mount()` 须幂等（已挂载则跳过），或复用 view_sdcard 的挂载状态，避免重复挂载报错。
2. **中文字符显示**：`font_alipuhui20` 字库覆盖范围有限，生僻字可能显示为方框，属字库限制，本期不处理。
3. **GBK 编码**：当前仅支持 UTF-8。GBK 文件在编码检测后触发错误弹窗提示用户转码，本期不做转换。
4. **`lv_label_set_text_static` 使用条件**：`s_read_buf` 为静态全局变量，生命周期覆盖整个阅读器会话，可安全使用 `set_text_static`，避免 LVGL 内部复制内存。
5. **`s_measure_fit_bytes` 二分查找次数**：`log2(4096) ≈ 12` 次，每次调用 `lv_txt_get_size` 约 1-2ms，总测量耗时约 15-25ms，在翻页响应（< 100ms）内可接受。
6. **历史栈溢出**：超过 512 页时通过 `memmove` 丢弃最旧记录，仍能继续翻页，只是最旧的 1 页无法再后退。
7. **跳页后历史栈清空**：`novel_ctrl_jump_to_page()` 清空 `s_stack_top = 0`，跳转后无法后退到跳转前的位置，与用户预期一致。
8. **顶栏覆盖文本**：顶栏以绝对定位叠加，文本区顶部约 40px 内容被遮挡，翻页不受影响。若需完整显示，可在顶栏显示时将 `s_page_cont` 整体下移 40px（需重新触发 `s_refresh_page`），当前版本不做此优化。
9. **与其他模块并发**：SD 卡读取在 LVGL 事件回调中同步执行（约 5-20ms/4KB），可能引起轻微响应延迟；如需优化可后续改为异步预读任务。

---

# 人脸识别叠加框移植计划（camera_ctrl + view_camera 预览层）

> 本文档描述将 `13-human_face_detection` 案例中的人脸识别功能移植到相机 App 的设计方案。
> **核心需求**：仅在实时预览画面上绘制人脸识别框与关键点，拍照和录制的输出文件中**不包含**任何标注。
> 所有实现须符合 CODING_STANDARD.md 编码规范与 README.md 中的前后端分离架构。

---

## 零、核心约束

| 约束 | 值 | 说明 |
|------|-----|------|
| 屏幕分辨率 | 320 × 240 px | RGB565 格式 |
| AI 库 | `esp-dl`（本地 components，已含 `libhuman_face_detect.a`） | 提供 `HumanFaceDetectMSR01` / `HumanFaceDetectMNP01` |
| 绘图工具 | `draw_detection_result()`（来自 `who_ai_utils`） | 在 RGB565 帧上绘制矩形框和关键点，原地修改 |
| 目标帧率 | 预览 ≥ 10 fps，AI 检测 ≥ 5 fps | AI 任务与预览任务解耦，互不阻塞 |
| 标注隔离 | 拍照/录制使用**原始帧**（来自相机直出），预览显示**标注帧**（AI处理后复制） | 拍照/录制零污染 |
| 开关控制 | 支持运行时开启/关闭人脸识别 | View 层提供 UI 开关按钮 |
| 架构约束 | C 源文件（`camera_ctrl.c`）不可使用 C++ | AI 检测封装到独立 `.cpp` 文件 |

---

## 一、整体架构（遵循 README 四层模型）

```
view/view_camera.c
    ├── 开关按钮 [人脸识别]
    ├── 调用 camera_ctrl_face_detect_enable(bool)
    └── 预览回调收到 CAMERA_EVT_PREVIEW_FRAME → 刷新 lv_img（已含标注）

ctrl/camera_ctrl.c（扩展）
    ├── _task_process_camera：获取相机帧
    │     ├── 原始帧 → 拍照/录制（不含标注）
    │     ├── 复制帧 → face_detect_service 处理（标注绘制）
    │     └── 标注帧 → s_preview_buf → CAMERA_EVT_PREVIEW_FRAME

ctrl/face_detect_service.cpp（新增）
    ├── C 接口封装（extern "C"）
    ├── HumanFaceDetectMSR01 / HumanFaceDetectMNP01 实例
    └── draw_detection_result() 原地标注
```

**核心原则**：
- `camera_ctrl.c` 保持纯 C，通过 `extern "C"` 调用 `face_detect_service` 的 C 接口
- 原始相机帧（`frame->buf`）仅用于拍照/录制流程，AI 检测在预览缓冲区的**副本**上进行
- `face_detect_service` 中**禁止**出现任何 LVGL API

---

## 二、AI 检测帧流水线设计（关键）

### 2.1 标注隔离原理

```
esp_camera_fb_get() → frame->buf（原始 RGB565）
         │
         ├──[拍照路径]── frame2jpg(frame) → 保存 JPEG（无标注）
         │
         ├──[录制路径]── memcpy(rec_buf, frame->buf) → 写 AVI（无标注）
         │
         └──[预览路径]── memcpy(s_preview_buf, frame->buf)    ← 复制原始帧
                                  │
                                  └─[AI开启]── face_detect_run(s_preview_buf)
                                                    │ 原地绘制框（仅修改 s_preview_buf）
                                                    ▼
                                              CAMERA_EVT_PREVIEW_FRAME（含标注）
```

**关键保证**：`frame->buf`（相机原始缓冲）在整个流程中**从未被 AI 代码接触**；`s_preview_buf` 是预览专用缓冲区，原始数据由 `memcpy` 复制进来，AI 在其上绘制标注，不影响拍照/录制路径。

### 2.2 同步 vs 异步 AI 执行

由于 ESP32-S3 算力限制，`HumanFaceDetectMSR01 + MNP01` 双阶段推理约需 **100~200ms**，在预览任务（同步调用）中会导致帧率下降。

**方案：每 N 帧触发一次 AI，其余帧复用上次结果**

```c
/* 在 _task_process_camera 中，每 AI_SKIP_FRAMES 帧执行一次检测 */
#define AI_SKIP_FRAMES  3   /* 跳帧：每 3 帧检测一次，约 5~8 fps AI 帧率 */

static uint32_t s_ai_frame_counter = 0;

/* -- 预览帧刷新（步骤④）-- */
memcpy(s_preview_buf, frame->buf, FRAME_BUF_SIZE);

if (s_face_detect_enabled) {
    s_ai_frame_counter++;
    if (s_ai_frame_counter >= AI_SKIP_FRAMES) {
        s_ai_frame_counter = 0;
        face_detect_run(s_preview_buf, CAMERA_PREVIEW_W, CAMERA_PREVIEW_H);
    }
    /* 非检测帧：s_preview_buf 当前帧无标注，上一次框已不在 → 无残影 */
}
/* 刷新预览（每帧都刷） */
lvgl_port_lock(0);
s_event_cb(CAMERA_EVT_PREVIEW_FRAME, s_preview_buf);
lvgl_port_unlock();
```

> **说明**：每帧都重新 `memcpy` 原始数据到 `s_preview_buf`，因此非检测帧不会有残留的旧框；检测帧在 `memcpy` 之后立即调用 AI 并原地标注，同一帧刷新到屏幕。此方案无需双缓冲，内存占用不增加。

### 2.3 任务运行上下文

AI 推理在 `_task_process_camera`（Core 1，优先级 5）**同步调用**。每次检测约 100~200ms，因此跳帧后预览帧率约为：

- 检测帧间隔 = `AI_SKIP_FRAMES × frame_interval ≈ 3 × 33ms = 100ms`（30fps 相机）
- 整体预览帧率仍然正常（每帧都刷新 LVGL，AI 检测帧稍慢）
- 实际帧率取决于 AI 耗时，可通过调大 `AI_SKIP_FRAMES` 提升流畅度

---

## 三、face_detect_service 封装（新增文件）

### 3.1 头文件（`ctrl/face_detect_service.h`，纯 C 接口）

```c
/**
 * @file face_detect_service.h
 * @brief 人脸检测服务 C 接口（内部由 C++ 实现，对外暴露纯 C API）
 */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化人脸检测器（创建 MSR01 + MNP01 实例）。
 *        须在使用前调用一次，可反复调用（幂等）。
 */
void face_detect_init(void);

/**
 * @brief 释放人脸检测器资源。
 */
void face_detect_deinit(void);

/**
 * @brief 对 RGB565 帧执行人脸检测，并在帧上**原地**绘制矩形框和关键点。
 *
 * @param[in,out] rgb565_buf  RGB565 像素缓冲区（待检测并标注）
 * @param[in]     width       图像宽度（像素）
 * @param[in]     height      图像高度（像素）
 * @return 检测到的人脸数量（0 = 无人脸）
 */
int32_t face_detect_run(uint16_t *rgb565_buf, int32_t width, int32_t height);

#ifdef __cplusplus
}
#endif
```

### 3.2 实现文件（`ctrl/face_detect_service.cpp`）

```cpp
/**
 * @file face_detect_service.cpp
 * @brief 人脸检测服务实现（C++ 封装 esp-dl，对外暴露 C 接口）
 */
#include "face_detect_service.h"
#include "human_face_detect_msr01.hpp"
#include "human_face_detect_mnp01.hpp"
#include "dl_image.hpp"
#include "esp_log.h"
#include <list>

static const char *TAG = "face_detect";

/* 两阶段检测器（静态全局，避免反复构造析构开销） */
static HumanFaceDetectMSR01 *s_detector1 = nullptr;
static HumanFaceDetectMNP01 *s_detector2 = nullptr;
static bool                   s_inited   = false;

extern "C" void face_detect_init(void)
{
    if (s_inited) { return; }
    s_detector1 = new HumanFaceDetectMSR01(0.3F, 0.3F, 10, 0.3F);
    s_detector2 = new HumanFaceDetectMNP01(0.4F, 0.3F, 10);
    s_inited = true;
    ESP_LOGI(TAG, "face detect initialized");
}

extern "C" void face_detect_deinit(void)
{
    if (!s_inited) { return; }
    delete s_detector1; s_detector1 = nullptr;
    delete s_detector2; s_detector2 = nullptr;
    s_inited = false;
    ESP_LOGI(TAG, "face detect deinitialized");
}

extern "C" int32_t face_detect_run(uint16_t *rgb565_buf, int32_t width, int32_t height)
{
    if (!s_inited || s_detector1 == nullptr || s_detector2 == nullptr) {
        return 0;
    }
    std::list<dl::detect::result_t> &candidates =
        s_detector1->infer(rgb565_buf, {height, width, 3});
    std::list<dl::detect::result_t> &results =
        s_detector2->infer(rgb565_buf, {height, width, 3}, candidates);

    if (!results.empty()) {
        /* 原地绘制：矩形框 + 关键点，仅修改预览缓冲区 */
        for (auto &r : results) {
            dl::image::draw_hollow_rectangle(
                rgb565_buf, height, width,
                DL_MAX(r.box[0], 0), DL_MAX(r.box[1], 0),
                DL_MAX(r.box[2], 0), DL_MAX(r.box[3], 0),
                0b1110000000000111);  /* 绿色框 */
            if (r.keypoint.size() == 10) {
                dl::image::draw_point(rgb565_buf, height, width,
                    DL_MAX(r.keypoint[0], 0), DL_MAX(r.keypoint[1], 0), 4,
                    0b0000000011111000);  /* 左眼：蓝 */
                dl::image::draw_point(rgb565_buf, height, width,
                    DL_MAX(r.keypoint[6], 0), DL_MAX(r.keypoint[7], 0), 4,
                    0b0001111100000000);  /* 右眼：红 */
                dl::image::draw_point(rgb565_buf, height, width,
                    DL_MAX(r.keypoint[4], 0), DL_MAX(r.keypoint[5], 0), 4,
                    0b1110000000000111);  /* 鼻：绿 */
            }
        }
        ESP_LOGD(TAG, "detected %d face(s)", (int)results.size());
    }
    return (int32_t)results.size();
}
```

---

## 四、camera_ctrl.c 扩展（纯 C 修改）

### 4.1 新增 API 声明（`ctrl/camera_ctrl.h`）

```c
/**
 * @brief 运行时开启或关闭人脸识别叠加框。
 *
 * @param[in] enable true = 开启人脸识别（预览帧含标注），
 *                   false = 关闭（纯预览，标注消失）
 * @note 切换状态立即生效，无需停止/重启预览。
 *       关闭时不调用 face_detect_deinit()，检测器保持热备状态，再次启用无延迟。
 */
void camera_ctrl_face_detect_enable(bool enable);

/**
 * @brief 返回人脸识别当前是否已开启。
 */
bool camera_ctrl_face_detect_is_enabled(void);
```

### 4.2 camera_ctrl.c 内部变更

**新增静态变量**：
```c
static volatile bool s_face_detect_enabled = false; /**< 人脸识别开关 */
static uint32_t      s_ai_frame_counter    = 0;      /**< AI 跳帧计数器 */
```

**`camera_ctrl_init()` 中新增**：
```c
/* 初始化人脸检测服务（此时仅分配检测器对象，不执行推理） */
face_detect_init();
```

**`camera_ctrl_deinit()` / 预览任务退出时新增**（在任务退出清理段）：
```c
face_detect_deinit();
```

**`_task_process_camera` 预览帧刷新段（步骤④）修改**：

```c
/* ④ 预览帧刷新 */
if (s_preview_buf != NULL) {
    memcpy(s_preview_buf, frame->buf,
           (size_t)(CAMERA_PREVIEW_W * CAMERA_PREVIEW_H * 2));
    esp_camera_fb_return(frame);

    /* 人脸识别叠加（仅修改 s_preview_buf，不影响拍照/录制路径） */
    if (s_face_detect_enabled) {
        s_ai_frame_counter++;
        if (s_ai_frame_counter >= AI_SKIP_FRAMES) {
            s_ai_frame_counter = 0;
            face_detect_run((uint16_t *)s_preview_buf,
                            CAMERA_PREVIEW_W, CAMERA_PREVIEW_H);
        }
    }

    if (s_event_cb != NULL) {
        lvgl_port_lock(0);
        s_img_camera_dsc.data = s_preview_buf;
        s_event_cb(CAMERA_EVT_PREVIEW_FRAME, s_preview_buf);
        lvgl_port_unlock();
    }
} else {
    esp_camera_fb_return(frame);
}
```

**`camera_ctrl_face_detect_enable()` 实现**：
```c
void camera_ctrl_face_detect_enable(bool enable)
{
    s_face_detect_enabled  = enable;
    s_ai_frame_counter     = 0;  /* 重置计数器：开启后立即检测第一帧 */
    ESP_LOGI(TAG, "face detect %s", enable ? "ON" : "OFF");
}

bool camera_ctrl_face_detect_is_enabled(void)
{
    return s_face_detect_enabled;
}
```

---

## 五、view_camera.c 扩展（UI 开关按钮）

### 5.1 UI 布局变化

在预览界面右上角（或快门按钮旁）新增一个小图标按钮，用于切换人脸识别开关：

```
+----------------------------------+  y=0
|                          [脸▣]  |  右上角：人脸识别开关按钮（40×30）
|                                  |
|   320 × 240 预览画面              |
|                                  |
|  [⏺录制]          [📷快门]       |  底部控制栏（已有）
+----------------------------------+
```

按钮状态：
- 开启：高亮绿色 `#4caf50`，图标 `LV_SYMBOL_EYE_OPEN`
- 关闭：灰色 `#888888`，图标 `LV_SYMBOL_EYE_CLOSE`

### 5.2 新增控件和回调

```c
/* 新增静态控件变量 */
static lv_obj_t *s_btn_face_detect = NULL;  /**< 人脸识别开关按钮 */

/* 按钮点击回调 */
static void _btn_face_detect_cb(lv_event_t *e)
{
    (void)e;
    bool cur = camera_ctrl_face_detect_is_enabled();
    camera_ctrl_face_detect_enable(!cur);
    /* 更新按钮颜色与图标 */
    _update_face_detect_btn(!cur);
}

static void _update_face_detect_btn(bool enabled)
{
    if (s_btn_face_detect == NULL) { return; }
    lv_obj_set_style_bg_color(s_btn_face_detect,
        enabled ? lv_color_hex(0x4caf50) : lv_color_hex(0x888888), 0);
    lv_obj_t *icon = lv_obj_get_child(s_btn_face_detect, 0);
    if (icon != NULL) {
        lv_label_set_text(icon,
            enabled ? LV_SYMBOL_EYE_OPEN : LV_SYMBOL_EYE_CLOSE);
    }
}
```

### 5.3 `_btn_camback_cb` 清理追加

返回主界面时，同步清零新增控件指针：
```c
s_btn_face_detect = NULL;
```

---

## 六、CMakeLists.txt 变更

```cmake
# 摄像头（含人脸识别服务）
if(FEATURE_CAMERA)
    list(APPEND APP_SRCS
        "ctrl/camera_ctrl.c"
        "ctrl/face_detect_service.cpp"    # ← 新增
        "view/view_camera.c"
    )
    list(APPEND FEATURE_DEFS "FEATURE_CAMERA_EN=1")
else()
    list(APPEND FEATURE_DEFS "FEATURE_CAMERA_EN=0")
endif()
```

同时在 `idf_component_register` 中增加 `esp-dl` 的 include 目录或通过 `REQUIRES` 引入：

> **注意**：`esp-dl` 在 `13-human_face_detection` 中以本地 `components/` 形式存在。移植时需将 
> `13-human_face_detection/components/esp-dl/` 整体复制到主项目的 `components/` 目录，或在 
> 顶层 `CMakeLists.txt` 中通过 `set(EXTRA_COMPONENT_DIRS ...)` 引用其路径。

---

## 七、文件变更摘要

### 新增文件

| 路径 | 说明 |
|------|------|
| `main/ctrl/face_detect_service.h` | C 接口头文件（`face_detect_init/deinit/run`） |
| `main/ctrl/face_detect_service.cpp` | C++ 实现（封装 `HumanFaceDetectMSR01 + MNP01`） |
| `components/esp-dl/`（整目录） | 从 `13-human_face_detection/components/esp-dl/` 复制 |

### 修改文件

| 文件 | 修改内容 |
|------|---------|
| `main/ctrl/camera_ctrl.h` | 新增 `camera_ctrl_face_detect_enable()` 和 `camera_ctrl_face_detect_is_enabled()` 声明 |
| `main/ctrl/camera_ctrl.c` | 新增 `s_face_detect_enabled` 变量；`_task_process_camera` 预览段加入 AI 调用；新增 `AI_SKIP_FRAMES` 宏；init/deinit 加入 `face_detect_init/deinit()` |
| `main/view/view_camera.c` | 新增人脸识别开关按钮及其回调 `_btn_face_detect_cb` / `_update_face_detect_btn`；`_btn_camback_cb` 中清零 `s_btn_face_detect` |
| `main/CMakeLists.txt` | FEATURE_CAMERA 块中追加 `"ctrl/face_detect_service.cpp"` |

### 无需修改文件

| 文件 | 理由 |
|------|------|
| `main/view/view_camera.h` | 对外接口 `view_camera_show()` 签名不变 |
| `main/app_ui_common.h` | 调用方式不变 |
| 拍照/录制路径代码 | 拍照使用 `frame->buf`，录制使用 `s_rec_bufs`，均不经过 `s_preview_buf`，无需改动 |

---

## 八、实施顺序

```
Step 1  复制 esp-dl 组件：将 13-human_face_detection/components/esp-dl 整目录
        复制到主项目根目录的 components/ 下

Step 2  face_detect_service.h：定义 C 接口（init / deinit / run）

Step 3  face_detect_service.cpp：实现 C++ 封装
        - face_detect_init()：new MSR01 + MNP01
        - face_detect_run()：推理 + 原地 draw_detection_result
        - face_detect_deinit()：delete

Step 4  camera_ctrl.h：新增两个 API 声明
        camera_ctrl_face_detect_enable(bool)
        camera_ctrl_face_detect_is_enabled()

Step 5  camera_ctrl.c：
        - 顶部 include "face_detect_service.h"
        - 新增 AI_SKIP_FRAMES 宏（初始值 3）
        - 新增 s_face_detect_enabled / s_ai_frame_counter 静态变量
        - camera_ctrl_init() 末尾调用 face_detect_init()
        - _task_process_camera 步骤④预览段：memcpy 后插入 AI 调用
        - 任务退出清理段调用 face_detect_deinit()
        - 实现 camera_ctrl_face_detect_enable() / is_enabled()

Step 6  view_camera.c：
        - 声明 s_btn_face_detect 控件指针
        - 创建控件（右上角，默认关闭状态）
        - 实现 _btn_face_detect_cb 和 _update_face_detect_btn
        - _btn_camback_cb 中清零 s_btn_face_detect

Step 7  CMakeLists.txt：
        - FEATURE_CAMERA 块追加 "ctrl/face_detect_service.cpp"
        - 确认 INCLUDE_DIRS 已含 "ctrl"（已有，无需改动）

Step 8  编译验证：解决 esp-dl 头文件路径、C/C++ 混编链接问题

Step 9  烧录测试：
        - 验证预览画面显示人脸框（绿色矩形 + 关键点）
        - 拍照后确认 JPEG 文件无标注框
        - 开启录制后确认 AVI 文件回放无标注框
        - 切换开关按钮验证实时开关效果
        - 验证无 AI 跳帧时预览流畅度，按需调整 AI_SKIP_FRAMES
```

---

## 九、注意事项

1. **C/C++ 混编**：`face_detect_service.cpp` 使用 C++ 编译，`face_detect_service.h` 通过 `extern "C"` 保证链接兼容。`camera_ctrl.c` 只需 `#include "face_detect_service.h"` 即可调用，无需感知 C++ 细节。

2. **esp-dl 组件引入**：`esp-dl` 是预编译静态库（`libhuman_face_detect.a` 等），直接放入 `components/` 即可被 ESP-IDF 构建系统自动发现。若主项目顶层 `CMakeLists.txt` 已有 `set(EXTRA_COMPONENT_DIRS ...)` 或 `components/` 目录存在，则无需额外配置。

3. **`s_preview_buf` 线程安全**：预览任务（Core 1）负责写入 `s_preview_buf`，LVGL 任务（Core 0）在 `lvgl_port_lock` 保护下读取。AI 检测在预览任务中同步执行（写完后立即 AI 标注再发事件），不存在读写竞争。

4. **AI 检测耗时与 Watchdog**：单次推理约 100~200ms，预览任务在此期间阻塞，跳帧策略可缓解影响。若 Watchdog 超时，需在 sdkconfig 中适当调大 `CONFIG_ESP_TASK_WDT_TIMEOUT_S`（建议 10s），或启用任务 Watchdog 订阅。

5. **内存占用**：MSR01 + MNP01 模型权重已预编译为静态库，Flash 占用约 2-3 MB，运行时推理临时内存由 esp-dl 内部管理（通常在 PSRAM 中），不影响 IRAM。

6. **拍照期间 AI 不执行**：`_do_capture()` 内部持有 `frame`，此时整个 `_task_process_camera` 处于串行执行中（拍照结束后才继续预览循环），AI 检测天然不会与拍照冲突。

7. **录制期间 AI 照常执行**：录制帧来自 `s_rec_bufs`（由 `memcpy(s_rec_bufs[buf_idx], frame->buf, ...)` 填充），与 `s_preview_buf` 相互独立，AI 标注不会污染录制内容。

8. **关闭 AI 后残影问题**：每轮预览循环都先 `memcpy` 原始数据到 `s_preview_buf`，AI 关闭后立即显示无标注的干净帧，无残影。

9. **`AI_SKIP_FRAMES` 调优**：初始值设为 3（约 5~8 fps AI 帧率）。若体验卡顿，可调大至 5（约 3~4 fps AI 帧率）；若 S3 性能充裕，可调小至 2 提升检测频率。

---

