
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
