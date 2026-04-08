# Bug 排查报告：视频播放功能音频卡顿 & 电脑无法打开视频

**项目**：ESP32-S3 手持设备摄像头应用（`main/ui_camera.c`）
**功能背景**：为相册添加 AVI 视频播放功能，支持 MJPEG 视频帧解码 + PCM 音频输出，并为录制侧新增 idx1 索引块以支持 O(1) Seek。
**关联 commit**：feat(camera): 添加相册视频播放功能（idx1+双缓冲）

---

## 一、问题描述

功能实现后，发现两个问题：

1. **视频帧撕裂**（上半屏是新帧、下半屏是旧帧）——已在 feat 阶段修复（双缓冲），本报告不重复展开。
2. **音频严重卡顿**：播放有声音但卡顿明显，像磁带被拉断，每 ~167ms 就有一次明显间隙。
3. **电脑完全无法打开新录制的 AVI 文件**：VLC / Windows Media Player 直接报错，而用旧代码（无 idx1）录制的文件可以正常打开。

---

## 二、排查过程

### 2.1 音频卡顿——加 Debug 日志定位

在 `task_video_audio`（音频输出任务）中加入以下统计日志：

- **peak 水位**：记录 StreamBuffer 每个统计周期内的最高字节数（相对于 64KB 容量的百分比）
- **empty_cnt**：音频任务调用 `xStreamBufferReceive` 超时返回 0 的次数（代表 DMA 饥饿时间）
- **total_got / total_written**：累计从 StreamBuffer 读取字节数 / 实际写入 I2S 的字节数

**第一轮日志（改动前，旧 32KB StreamBuffer）**：

```
[AUD-STAT] hungry! empty_cnt=1 cur_avail=0
[AUD-STAT] hungry! empty_cnt=51 cur_avail=0
...
[AUD-STAT] loop=100 peak=1024/65536(1%) empty_cnt=260 got=61952B written=61952B
[AUD-STAT] done: peak=2048/65536(3%) empty_cnt=969 total_got=210944B total_written=210944B
```

数据分析：
- 视频约 13 秒（79 帧 × 167ms），理论音频量 = 13s × 32000B/s = **416000 B**
- 实际 got = **210944 B**，覆盖率仅 **51%**——一半时间 DMA 欠载
- `empty_cnt=969`，每次超时 20ms，即约 **19 秒**在空等，超过视频时长本身

**初步判断**：StreamBuffer 不是太小，而是根本没有数据写进来（缓冲不满），DMA 长期饥饿。

### 2.2 定位到解码循环结构性问题

审查解码主循环（`task_video_decode`）流程：

```
读 00dc → JPEG 解码 → LVGL 显示 → vTaskDelay(167ms)   ← 睡眠！
读 01wb → 发送到 StreamBuffer
读 01wb → 发送到 StreamBuffer
读 00dc → ...
```

**真正根因找到**：解码任务在显示完每帧视频后，立即 `vTaskDelay(167ms)` 进入睡眠，**这 167ms 内不读文件、不推送音频**。音频数据作为 `01wb` 块跟在 `00dc` 后面，只有等睡眠结束进入下一次 `fread` 才会被发现并推送。

因此，每帧视频间隔内，StreamBuffer 只有寥寥几 KB 数据被爆发式推入，音频任务在 ~5ms 内读完后，剩余 ~162ms 只能空等，造成周期性 DMA 饥饿。

**增大 StreamBuffer 到 64KB（内部 SRAM）**：
第二轮测试整个 StreamBuffer 为 NULL（`xStreamBufferCreate(64*1024, 1)` 申请内部 SRAM 失败），全程无声。改用 `xStreamBufferCreateWithCaps(..., MALLOC_CAP_SPIRAM)` 从 PSRAM 申请后恢复有声，但空等问题依然存在。

### 2.3 修复方案——帧后贪婪读取音频

将解码循环改为：**视频帧解码显示完成后，先贪婪读取后续所有 `01wb` 块推入 StreamBuffer，再等待剩余帧时间**。

```c
// 记录帧截止时刻
TickType_t frame_deadline = xTaskGetTickCount() + pdMS_TO_TICKS(delay_ms);

// 贪婪读取紧跟在本视频帧后的所有音频块
while (vid_state == VID_PLAYING) {
    char nxt_id[4]; uint32_t nxt_sz;
    if (fread(nxt_id,1,4,fp) != 4 || fread(&nxt_sz,4,1,fp) != 1) break;
    if (memcmp(nxt_id, "01wb", 4) == 0) {
        // 读取音频数据推入 StreamBuffer
        ...
    } else {
        fseek(fp, -8, SEEK_CUR);  // 非音频，退回由主循环处理
        break;
    }
}
// 等待剩余帧时间
TickType_t now = xTaskGetTickCount();
if (now < frame_deadline) vTaskDelay(frame_deadline - now);
```

修复后日志显示数据覆盖率从 51% 提升到 **~95%+**，peak 水位稳定在 3%~42%，卡顿大幅减少。

### 2.4 残余间隙——静音填充

即便贪婪读取后，仍有少量 `empty_cnt`（JPEG 解码耗时抖动导致）。在音频任务 `got==0` 时写入 256B 静音（8ms @8000Hz）：

```c
} else {
    // StreamBuffer 为空：写静音，防止 DMA 欠载爆音
    memset(chunk, 0, 256);
    bsp_i2s_write(chunk, 256, &_w, pdMS_TO_TICKS(50));
}
```

短暂静音（<10ms）人耳几乎感知不到，但彻底消除了爆音噼啪声。

---

### 2.5 电脑无法打开——idx1 偏移量错误

审查录制侧 idx1 条目写入代码：

```c
// 录制时记录视频帧偏移
long vc_pos = ftell(avi_fp);  // chunk "00dc" FOURCC 的文件偏移
...
e->dwOffset = (uint32_t)((unsigned long)vc_pos - AVI_MOVI_OFFSET);  // ← 问题！
```

对照 **AVI 规范（Microsoft RIFF File Format Specification）**：

> `idx1` 中的 `dwOffset` = chunk 起始位置相对于 **`movi` FOURCC** 的字节偏移

`movi` FOURCC 在文件中的位置 = `AVI_MOVI_OFFSET + 8 = 312 + 8 = 320`

而代码中使用的是 `vc_pos - AVI_MOVI_OFFSET = vc_pos - 312`，**比标准多 8 字节**。

**后果**：PC 播放器按标准解析：

```
player_pos = (AVI_MOVI_OFFSET + 8) + dwOffset
           = 320 + (vc_pos - 312) = vc_pos + 8
```

定位到了 chunk DATA 起始处，跳过了 4 字节 `"00dc"` + 4 字节 size 头部，解析器在该位置读到 JPEG 数据，校验失败，直接拒绝打开文件。

无 idx1 的旧文件正常打开，因为播放器跳过索引做顺序扫描。

同样，播放侧解析 idx1 建查找表：

```c
vid_frame_offsets[vi++] = (uint32_t)AVI_MOVI_OFFSET + ent.dwOffset;  // 也偏 8 字节
```

ESP32 本机播放时，录制侧和播放侧"偏差方向相同"，偶然抵消，所以 ESP32 上能播但 Seek 定位不准。

---

## 三、关键修改

### 3.1 idx1 偏移修正（录制侧，两处）

```c
// main/ui_camera.c：task_record_write，视频帧 idx1
// 修复前
e->dwOffset = (uint32_t)((unsigned long)vc_pos - AVI_MOVI_OFFSET);
// 修复后
e->dwOffset = (uint32_t)((unsigned long)vc_pos - (AVI_MOVI_OFFSET + 8));

// 音频块 idx1 同理
// 修复前
e->dwOffset = (uint32_t)((unsigned long)ac_pos - AVI_MOVI_OFFSET);
// 修复后
e->dwOffset = (uint32_t)((unsigned long)ac_pos - (AVI_MOVI_OFFSET + 8));
```

### 3.2 idx1 偏移修正（播放侧）

```c
// main/ui_camera.c：task_video_decode，idx1 建查找表
// 修复前
vid_frame_offsets[vi++] = (uint32_t)AVI_MOVI_OFFSET + ent.dwOffset;
// 修复后
vid_frame_offsets[vi++] = (uint32_t)(AVI_MOVI_OFFSET + 8) + ent.dwOffset;
```

### 3.3 音频输出：静音填充防止 DMA 欠载

```c
// main/ui_camera.c：task_video_audio，StreamBuffer 为空时
} else {
    dbg_empty_cnt++;
    memset(chunk, 0, 256);   // 256B = 8ms 静音 @8000Hz 2ch 16bit
    bsp_i2s_write(chunk, 256, &_w, pdMS_TO_TICKS(50));
    if (dbg_empty_cnt % 50 == 1) {
        ESP_LOGW(TAG, "[AUD-STAT] hungry! ...");
    }
}
```

### 3.4 解码循环：帧后贪婪读取音频块

```c
// main/ui_camera.c：task_video_decode，视频帧处理完毕后
TickType_t frame_deadline = xTaskGetTickCount() + pdMS_TO_TICKS(delay_ms);
while (vid_state == VID_PLAYING) {
    // 读 01wb 块并推入 StreamBuffer，遇到非音频 chunk 则退回
    ...
}
if (now < frame_deadline) vTaskDelay(frame_deadline - now);
```

---

## 四、经验总结

| # | 教训 | 适用场景 |
|---|------|----------|
| 1 | AVI idx1 偏移基准是 `movi` FOURCC（+8），不是 LIST 头（+0）。务必对照规范文档 | 任何涉及 RIFF/AVI 格式的文件写入 |
| 2 | I2S DMA 是流式设备，任何断流都会产生爆音。即便数据源间歇，输出侧也要保持连续（静音填充） | 所有音频流式输出场景 |
| 3 | AVI 解码循环中 `vTaskDelay` 阻塞期间不应停止文件读取。应先推送数据再等待，而不是先等待再推送 | 帧率控制 + 音视频交错同步 |
| 4 | StreamBuffer 不应从内部 SRAM 申请大块（>32KB）。ESP32-S3 内部 SRAM 较碎片化，应改用 `MALLOC_CAP_SPIRAM` | 任何大于 16KB 的 RTOS 通信缓冲区 |

> 相对于 `movi` FOURCC 起始位置的字节偏移
