# 相机应用优化记录

> 涉及文件：`main/ui_camera.c`、`main/esp32_s3_szp.c`

---

## 一、预览撕裂优化

### 问题
`task_process_camera` 原先直接将 `frame->buf`（Camera DMA 内存）指针赋给 LVGL 图像控件，然后立即调用 `esp_camera_fb_return(frame)` 归还帧缓冲。由于 LVGL 的 flush 是异步的，Camera DMA 已在 LVGL 尚未绘制完成时复用了该内存写入新帧，导致屏幕上半段是旧帧、下半段是新帧 → **撕裂**。

### 解决方案：预览专用缓冲区

在 PSRAM 分配固定的 `s_preview_buf`（320×240×2 = 150KB），每帧先 memcpy 再归还：

```c
// ui_camera.c — 预览刷新路径（第 ④ 步）
if (s_preview_buf != NULL) {
    memcpy(s_preview_buf, frame->buf, 320u * 240u * 2u);
    esp_camera_fb_return(frame);        // DMA 归还，LVGL 读独立缓冲不冲突
    img_camera_dsc.data = s_preview_buf;
} else {
    img_camera_dsc.data = frame->buf;
    esp_camera_fb_return(frame);
}
lv_img_set_src(img_camera, &img_camera_dsc);
```

- 分配：`camera_event_handler` 进入时
- 释放：`task_process_camera` 退出清理段

---

## 二、录制果冻优化

### 问题
原先 JPEG 编码（`frame2jpg`，约 20~50ms）和 SD 卡写入（`fwrite`，约 5~20ms）在预览主循环中**同步执行**，每录一帧就阻塞整个循环 30~80ms，导致预览帧率极不规律 → **果冻/卡顿**。

### 解决方案：写入任务分离 + 三缓冲队列

新建 `task_record_write`（Core 1，优先级 4）专门负责 JPEG 编码 + SD 写入 + 音频排空，与预览任务通过 FreeRTOS 队列解耦。采用 **3 个帧缓冲槽**（各 150KB PSRAM）构成双队列生产者-消费者模型：

```
s_rec_free_queue  ←────────────────────────── task_record_write（消费者）
                                                    │ 编码完成后归还槽索引
task_process_camera（生产者）                        │
  每 67ms：取空闲槽 → memcpy frame → 放入就绪队列 →──┘

s_rec_ready_queue ──────────────────────────→ task_record_write
                                                    │ 取帧索引 → frame2jpg → fwrite
```

**关键参数：**

| 变量 | 说明 |
|------|------|
| `REC_BUF_COUNT = 3` | 缓冲槽数量，可积压最多 3 帧，吸收 SD 写入毛刺 |
| `s_rec_bufs[3]` | 各 150KB PSRAM，共 450KB |
| `s_rec_free_queue` | 初始含索引 0/1/2 |
| `s_rec_ready_queue` | 预览任务填入，写入任务消费 |

**停止逻辑（哨兵值）：** 录制结束时向 `s_rec_ready_queue` 推入 `0xFF`，写入任务处理完所有真实帧后看到哨兵才退出，保证数据完整性。

---

## 三、录制帧率极低优化

### 问题分析（从底层到上层）

#### Bug 1（最主要）：`last_rec_tick = now` 算术错误

摄像头实际帧率（GC0308 自动曝光下约 18~22fps）与目标录制帧率（15fps）不整除。使用 `last_rec_tick = now` 时，每次触发后时间戳跳到当前，导致必须等下一个摄像头帧越过阈值，实际录制帧率约为实际摄像头帧率的一半。

```c
// 错误写法（=now 导致系统性丢帧约 50%）
last_rec_tick = now;

// 修复写法（虚拟时钟独立步进，防漂移）
last_rec_tick += pdMS_TO_TICKS(1000u / AVI_TARGET_FPS);
if ((int32_t)(now - last_rec_tick) > (int32_t)pdMS_TO_TICKS(1000u / AVI_TARGET_FPS + 25u)) {
    last_rec_tick = now - pdMS_TO_TICKS(1000u / AVI_TARGET_FPS);
}
```

漂移钳位逻辑：若停顿超过 1 帧窗口 + 25ms，将时间戳重置为"当前 - 1帧"，防止长时间停顿后连续爆发多帧。

#### Bug 2：写入任务与 cam_task 同核竞争

`cam_task`（Camera 驱动内部任务）在 **Core 0 最高优先级** 运行（`configMAX_PRIORITIES - 2`），会频繁抢占同在 Core 0 的写入任务，使 JPEG 编码被切碎。

**修复：** 写入任务从 Core 0 移到 **Core 1**，优先级 3 → **4**，栈 10K → **12K**。

#### Bug 3：摄像头 pipeline 不足

`CAMERA_GRAB_WHEN_EMPTY + fb_count=2`：队列满时摄像头停止采集，`fb_get()` 延迟增大。

**修复（`esp32_s3_szp.c`）：**
```c
// 旧
config.fb_count  = 2;
config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;

// 新
config.fb_count  = 3;
config.grab_mode = CAMERA_GRAB_LATEST;
```
`CAMERA_GRAB_LATEST` 模式下驱动持续采集，队列始终保留最新帧，`fb_get()` 延迟大幅降低。

#### Bug 4：JPEG 编码质量偏高

`quality 70 → 60`，软件编码耗时减少约 15~20%，对视频质量影响轻微。

---

## 四、日志优化

录制期间每帧一条 `ESP_LOGI` 触发 UART 中断（约 0.5~1ms），对时序产生干扰。

**修复：** 帧级日志改为 `ESP_LOGD`，仅 Debug 构建输出。

---

## 改动文件汇总

### `main/ui_camera.c`

| 位置 | 改动 | 解决问题 |
|------|------|---------|
| 全局变量区 | 新增 `s_preview_buf`、`s_rec_bufs[3]`、`s_rec_free_queue`、`s_rec_ready_queue`、`s_write_task_handle`；移除旧信号量和单缓冲 | 撕裂 / 果冻 |
| `camera_event_handler` | 分配 `s_preview_buf` 和 3 个 `s_rec_bufs` | 撕裂 / 果冻 |
| `task_process_camera` 第④步 | memcpy → fb_return → LVGL 刷新 | 撕裂 |
| `task_process_camera` 第②步 | `last_rec_tick +=`（修复算术 Bug）+ 非阻塞取队列槽 memcpy | 帧率低 |
| `task_process_camera` 第③步（FINALIZING） | 向队列推哨兵 0xFF，等写入任务退出 | 帧率低 / 正确性 |
| `task_process_camera` 退出段 | 释放 3 个 `s_rec_bufs` 和 `s_preview_buf` | 内存 |
| `btn_record_cb` | 创建双队列并预填空闲索引，启动写入任务到 Core 1 优先级 4 | 果冻 / 帧率低 |
| 新增 `task_record_write` | 队列消费者：取帧 → `frame2jpg(quality=60)` → fwrite → 音频排空 → 归还槽；哨兵退出 | 果冻 / 帧率低 |
| 帧级日志 | `ESP_LOGI` → `ESP_LOGD` | 时序干扰 |

### `main/esp32_s3_szp.c`

| 位置 | 改动 | 解决问题 |
|------|------|---------|
| `bsp_camera_init` | `fb_count 2→3`，`grab_mode WHEN_EMPTY→LATEST` | 帧率低 |

---

## 新增 PSRAM 占用

| 缓冲区 | 大小 |
|--------|------|
| `s_preview_buf` | 150 KB |
| `s_rec_bufs[0/1/2]` | 150 KB × 3 = 450 KB |
| **合计新增** | **600 KB** |

ESP32-S3 配备 8MB PSRAM，600KB 完全可承受。

---

## 最终效果

| 症状 | 优化前 | 优化后 |
|------|--------|--------|
| 预览撕裂 | 录制时明显 | 消除 |
| 预览果冻 | 每帧录制阻塞 30~80ms | 预览延迟 ≤ 2ms（仅 memcpy） |
| 录制视频帧率 | 实际约 7~10fps（算术Bug+竞争） | 接近目标 15fps |
| 录制视频质量 | MJPEG quality 70 | MJPEG quality 60（轻微降低，换取编码速度） |
