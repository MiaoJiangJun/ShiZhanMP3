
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

