# 手持设备固件 — 重构架构设计文档

> 本文档描述项目当前代码现状、存在的耦合问题，以及计划采用的前后端分离重构方案。
> 所有重构须严格遵循 [CODING_STANDARD.md](./CODING_STANDARD.md)。

---

## 一、项目简介

基于 **ESP32-S3** 的手持多媒体设备固件，搭载 LVGL 图形界面，当前支持以下功能模块：

| 图标 | 模块 | 主要功能 |
|------|------|----------|
| 1 | 姿态仪 | 加速度/陀螺仪数据可视化 |
| 2 | 音乐播放器 | SD 卡 MP3 播放，进度控制，音量调节 |
| 3 | SD 卡浏览 | 文件夹/文件列表浏览 |
| 4 | 摄像头 | 实时预览、拍照（JPEG）、录制（AVI/MJPEG+PCM） |
| 5 | WiFi 设置 | AP 扫描、密码输入、连接、SNTP 时间同步 |
| 6 | 蓝牙设置 | BLE HID 音量控制器 |

---

## 二、现有代码结构与问题分析

### 2.1 当前文件布局

```
main/
├── main.c              # 系统入口：硬件初始化 + 任务创建
├── esp32_s3_szp.c/.h   # BSP 驱动（I2C/SPI/LCD/Camera/Audio/SD）
├── app_ui.h            # 顶层 UI 函数声明
├── app_ui_common.h     # 各 UI 模块共用头文件（含跨模块全局变量）
├── ui_boot.c           # 开机动画
├── ui_main_page.c      # 主界面（应用图标网格）
├── ui_music.c          # 音乐播放器
├── ui_camera.c         # 摄像头（最复杂，约 2000+ 行）
├── ui_wifi.c           # WiFi 设置
├── ui_sdcard.c         # SD 卡浏览
├── ui_bluetooth.c      # 蓝牙设置
└── ui_attitude.c       # 姿态仪
```

### 2.2 核心耦合问题

#### 问题 1：业务逻辑与 UI 界面混写（以 `ui_camera.c` 为典型）

`ui_camera.c` 单文件同时承担：
- **驱动调用**：`bsp_codec_set_fs()`、`bsp_i2s_write()`、`pa_en()`、`bsp_sdcard_mount()`
- **媒体服务**：AVI 文件格式读写（`avi_write_header`、`avi_finalize`）、JPEG 编解码
- **状态机**：录制状态机（`REC_IDLE / REC_RECORDING / REC_FINALIZING`）、播放状态机
- **RTOS 任务**：`task_audio_record`、`task_record_write`、`task_video_decode` 在 UI 文件里定义
- **UI 构建**：LVGL 控件创建、布局、按钮事件回调

同一函数 `do_capture()` 内既有 `lvgl_port_lock/unlock` UI 操作，又有 `fopen/fwrite` 文件系统操作，属于典型的违规混用。

#### 问题 2：隐式全局状态耦合（`app_ui_common.h`）

```c
// 所有 UI 文件直接读写以下全局变量，任何模块可随意修改全局 UI 状态
extern lv_obj_t *main_obj;
extern lv_obj_t *icon_in_obj;  // 当前激活的应用容器
extern int icon_flag;           // 标记当前进入哪个应用（0=主界面）
```

任何一个 `ui_xxx.c` 均可随意修改 `icon_in_obj` 和 `icon_flag`，这是模块间最危险的隐式耦合。

#### 问题 3：`main.c` 违规写法

```c
// ❌ 在 .c 文件中内联 extern 声明，应通过头文件引入
extern esp_err_t qmi8658_device_init(void);
```

#### 问题 4：命名规范违反（对照 CODING_STANDARD.md §1.3）

| 现有写法 | 违规点 | 应改为 |
|----------|--------|--------|
| `displayMemoryUsage()` | 驼峰命名，非 snake_case | `display_memory_usage()` |
| `lv_gui_start()` | 污染 LVGL 命名空间前缀 `lv_` | `view_boot_show()` |
| `lv_main_page()` | 同上，非 `模块_动词_宾语` 格式 | `view_main_show()` |
| `int photo_counter` | 使用了禁止的裸 `int` 类型 | `int32_t photo_counter` |
| `int mp3_file_count` | 同上 | `int32_t mp3_file_count` |
| `int icon_flag` | 同上 | `int32_t icon_flag` |

#### 问题 5：文件头注释缺失

所有 `ui_xxx.c` 文件均未包含规范要求的 Doxygen 文件头注释（`@file`、`@brief`、`@author`、`@date`）。

---

## 三、重构目标

1. **前后端分离**：LVGL 界面代码（View 层）与业务逻辑（Controller 层）、媒体服务（Service 层）彻底解耦。
2. **单向依赖**：上层可以调用下层，下层严禁反向调用上层（特别是 Service 层不得包含任何 LVGL 代码）。
3. **层间通信规范化**：View 通过 `ctrl` API 发起操作；`ctrl` 完成异步任务后，通过 `lv_async_call()` 或 FreeRTOS 消息队列通知 View 刷新。
4. **命名与格式全面合规**：重构过程中同步修正所有命名、类型、注释规范违规项。

---

## 四、目标架构设计

### 4.1 分层模型

```
┌─────────────────────────────────────────────────────────┐
│                   APP Layer                             │
│   main.c  —  系统初始化、FreeRTOS 任务启动、事件组      │
└─────────────────────┬───────────────────────────────────┘
                      │ 调用 view_xxx_show()
┌─────────────────────▼───────────────────────────────────┐
│                  View Layer  (view/)                    │
│  view_boot.c   view_main.c   view_camera.c              │
│  view_music.c  view_wifi.c   view_bt.c                  │
│  view_sdcard.c  view_attitude.c                         │
│                                                         │
│  职责：LVGL 控件创建/销毁/刷新 + 用户事件派发           │
│  禁止：直接调用 BSP 驱动 / 直接操作文件系统             │
└─────────────────────┬───────────────────────────────────┘
                      │ 调用 ctrl_xxx_yyy()
                      │ 通过 lv_async_call / 回调接收结果
┌─────────────────────▼───────────────────────────────────┐
│               Controller Layer  (ctrl/)                 │
│  camera_ctrl.c   music_ctrl.c   wifi_ctrl.c             │
│  bt_ctrl.c       attitude_ctrl.c                        │
│                                                         │
│  职责：状态机、RTOS 任务管理、业务流程控制               │
│  禁止：直接操作 LVGL 控件（通过回调函数通知 View）       │
└─────────────────────┬───────────────────────────────────┘
                      │ 调用 service_xxx_yyy()
┌─────────────────────▼───────────────────────────────────┐
│                Service Layer  (service/)                │
│  avi_service.c   audio_service.c   sdcard_service.c     │
│  jpeg_service.c                                         │
│                                                         │
│  职责：媒体文件格式处理、SD 卡目录管理、音频路由         │
│  禁止：包含任何 LVGL 代码 / 直接创建 RTOS 任务           │
└─────────────────────┬───────────────────────────────────┘
                      │ 调用 bsp_xxx_yyy()
┌─────────────────────▼───────────────────────────────────┐
│                  BSP Layer  (bsp/)                      │
│  esp32_s3_szp.c / esp32_s3_szp.h                       │
│                                                         │
│  职责：硬件驱动封装（LCD/Camera/I2S/I2C/SPI/SD）        │
└─────────────────────────────────────────────────────────┘
```

### 4.2 目标目录结构

```
main/
├── main.c                        # 系统入口（精简，仅做初始化和任务启动）
├── CMakeLists.txt
│
├── bsp/                          # Layer 1: 板级支持包
│   ├── esp32_s3_szp.c
│   └── esp32_s3_szp.h
│
├── service/                      # Layer 2: 服务层（从 ui_camera.c 等文件剥离）
│   ├── avi_service.c/.h          # AVI 文件头写入、帧追加、idx1 索引、finalize
│   ├── audio_service.c/.h        # I2S 音频采集/回放封装（录制与播放共用接口）
│   ├── sdcard_service.c/.h       # SD 卡挂载、目录创建、文件计数器初始化
│   └── jpeg_service.c/.h         # JPEG 解码（esp_jpeg 封装，供相册/查看器调用）
│
├── ctrl/                         # Layer 3: 控制器层（状态机与业务逻辑）
│   ├── camera_ctrl.c/.h          # 录制状态机、拍照流程、视频播放控制、RTOS 任务
│   ├── music_ctrl.c/.h           # MP3 文件列表管理、audio_player 控制、进度追踪
│   ├── wifi_ctrl.c/.h            # WiFi 扫描、连接、SNTP 时间同步
│   ├── bt_ctrl.c/.h              # BLE HID 设备启动/停止
│   └── attitude_ctrl.c/.h        # QMI8658 数据读取任务
│
└── view/                         # Layer 4: 视图层（纯 LVGL UI 代码）
    ├── view_common.h             # 共享常量：字体、颜色、屏幕尺寸、主题色
    ├── view_boot.c/.h            # 开机动画（替代 ui_boot.c + lv_gui_start）
    ├── view_main.c/.h            # 主界面图标网格（替代 ui_main_page.c + lv_main_page）
    ├── view_camera.c/.h          # 摄像头 UI：取景框、快门、录制按钮、相册入口
    ├── view_music.c/.h           # 音乐播放器 UI：列表、进度条、音量
    ├── view_wifi.c/.h            # WiFi 设置 UI：扫描列表、密码输入、连接状态
    ├── view_bt.c/.h              # 蓝牙设置 UI：功能菜单
    ├── view_sdcard.c/.h          # SD 卡文件浏览 UI
    └── view_attitude.c/.h        # 姿态仪动画 UI
```

### 4.3 层间通信机制

#### View → Controller（用户操作触发）

View 的 LVGL 事件回调直接调用 `ctrl` 提供的操作函数（**同步发起，异步执行**）：

```c
// view_camera.c 中的快门按钮事件回调
static void btn_shutter_cb(lv_event_t *e)
{
    camera_ctrl_capture_request();   // 仅发出请求，不等待结果
}
```

#### Controller → View（异步结果回通）

`ctrl` 层的 RTOS 任务完成操作后，通过 `lv_async_call()` 将 UI 刷新切换回 LVGL 任务上下文：

```c
// camera_ctrl.c 中拍照完成后通知 View 刷新状态标签
typedef struct {
    bool  success;
    char  filename[32];
} capture_result_t;

static void _on_capture_done_lvgl(void *param)
{
    capture_result_t *res = (capture_result_t *)param;
    view_camera_on_capture_done(res->success, res->filename);  // View 层 API
    free(res);
}

// 在 RTOS 任务中调用（非 LVGL 上下文）：
lv_async_call(_on_capture_done_lvgl, res);
```

#### 全局 UI 状态去耦

废弃 `app_ui_common.h` 中的 `icon_in_obj` / `icon_flag` 裸全局变量，改由 `view_main.c` 内部管理当前激活界面的生命周期：

```c
// view_main.c（内部，不对外暴露裸对象）
static lv_obj_t *s_active_app_obj = NULL;  // 前缀 s_ 表示文件级静态变量

// 对外提供受控操作函数
void view_main_open_app(lv_obj_t **out_container);
void view_main_close_app(void);
```

---

## 五、重构任务拆解（按模块优先级）

### Phase 1 — 基础设施（无功能变化，纯重组）

| 任务 | 涉及文件 | 说明 |
|------|----------|------|
| 1.1 建立目录结构 | `bsp/`, `service/`, `ctrl/`, `view/` | 创建目录，更新 `CMakeLists.txt` |
| 1.2 迁移 BSP 文件 | `esp32_s3_szp.c/.h` → `bsp/` | 无代码改动，仅移动路径 |
| 1.3 提取 `sdcard_service` | `ui_camera.c` → `service/sdcard_service.c` | 迁移 `init_photo_counter`, `init_video_counter`, SD 挂载逻辑 |
| 1.4 提取 `avi_service` | `ui_camera.c` → `service/avi_service.c` | 迁移 `avi_write_header`, `avi_finalize`, `write_u32le` 等 |
| 1.5 提取 `audio_service` | `ui_camera.c` → `service/audio_service.c` | 封装 `bsp_codec_set_fs`, `bsp_i2s_write`, `pa_en` |
| 1.6 修正 `main.c` 规范 | `main.c` | 删除内联 extern，修正函数命名 |

### Phase 2 — 摄像头模块前后端分离（优先级最高，代码量最大）

| 任务 | 说明 |
|------|------|
| 2.1 提取 `camera_ctrl` | 将录制状态机、`task_audio_record`、`task_record_write`、`task_video_decode` 迁入 `ctrl/camera_ctrl.c` |
| 2.2 提取 `view_camera` | 将所有 LVGL 控件创建和事件回调迁入 `view/view_camera.c`，与 ctrl 通过回调函数解耦 |
| 2.3 定义 ctrl/view 接口 | 在 `camera_ctrl.h` 中定义操作 API；定义 `camera_event_cb_t` 回调类型供 View 注册 |

### Phase 3 — 音乐播放器模块分离

| 任务 | 说明 |
|------|------|
| 3.1 提取 `music_ctrl` | MP3 文件列表扫描、audio_player 控制、进度追踪逻辑迁入 `ctrl/music_ctrl.c` |
| 3.2 提取 `view_music` | 播放器 UI 和文件夹选择 UI 迁入 `view/view_music.c` |

### Phase 4 — WiFi / 蓝牙 / 姿态 / SD 卡模块分离

参照 Phase 2/3 模式，逐一拆分各 `ui_xxx.c`。

### Phase 5 — 规范性扫描与修正（全局）

- 全项目 `int` → `int32_t`（循环变量除外）
- 补全所有文件的 Doxygen 文件头注释
- 统一函数命名格式为 `模块名_动词_宾语`
- 确保所有 RTOS 任务内 `while(1)` 含阻塞调用

---

## 六、规范合规性检查清单（已识别违规项）

以下为当前代码中已识别的规范违规项，重构时须同步修正：

### 命名问题

| 文件 | 违规代码 | 规范要求 | 对应规范 |
|------|----------|----------|----------|
| `main.c` | `displayMemoryUsage()` | `display_memory_usage()` | §1.3 snake_case |
| `app_ui.h` | `lv_gui_start()` | `view_boot_show()` | §1.3 模块_动词_宾语 |
| `app_ui.h` | `lv_main_page()` | `view_main_show()` | §1.3 + 禁止污染 `lv_` 前缀 |
| `ui_camera.c` | `static volatile rec_state_t rec_state` | 提取到 `camera_ctrl.c` 保持 `s_` 前缀静态变量 | §1.2 |
| `ui_camera.c` | `int video_counter` | `int32_t video_counter` | §3.1 禁止裸 `int` |
| `ui_music.c` | `int mp3_file_count` | `int32_t mp3_file_count` | §3.1 |
| `app_ui_common.h` | `extern int icon_flag` | `int32_t` | §3.1 |

### 内存与并发问题

| 文件 | 违规描述 | 修正方案 |
|------|----------|----------|
| `ui_camera.c` | `do_capture()` 中混用 `lvgl_port_lock` 与 `fwrite`，持锁期间执行耗时文件 I/O | 文件操作移至 RTOS 任务，完成后 `lv_async_call` 回通 View |
| `ui_music.c` | `free(mp3_file_list[i])` 在 LVGL 事件回调上下文中可能干扰 audio_player 任务 | 通过消息队列通知 music_ctrl 异步清理 |

### 注释问题

| 文件 | 问题 |
|------|------|
| 所有 `ui_xxx.c` | 缺少 Doxygen `@file` / `@brief` / `@author` / `@date` 文件头注释 |
| `main.c` | `displayMemoryUsage()` 缺少函数 Doxygen 注释 |

---

## 七、编译与烧录

```bash
# 配置目标芯片
idf.py set-target esp32s3

# 编译
idf.py build

# 烧录（全量）
idf.py -p COMx flash

# 监控串口
idf.py -p COMx monitor
```

分区表见 [partitions.csv](./partitions.csv)，包含 app、storage（SPIFFS）、sdcard 分区。
