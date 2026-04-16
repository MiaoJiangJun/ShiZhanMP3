
# 画图应用实现计划（view_draw）v2

> 本文档描述在主界面（第 1 页）新增"画图"应用的设计方案。
> **核心需求**：白色画布 + 手写绘制 + HSV 取色器 + 笔刷/橡皮统一粗细设置 + 几何图形（矩形/圆形）+ 保存到 SD 卡（BMP格式）+ 清空画布。
> 所有实现须符合 CODING_STANDARD.md 编码规范与 README.md 中的前后端分离架构。
>
> **v2 更新**：① 拆分为两个 Tile 页面缓解布局拥挤；② 颜色选择改用 `lv_colorwheel` HSV 取色器；③ 笔刷大小同步设置橡皮大小。
>
> **v3 更新**：新增启动选择页（新建画布 / 打开画布），支持将已保存画作加载到画布继续编辑。

---

## 十一、启动选择页（v3 新增）

### 11.1 需求描述

用户点击主界面"画图"图标后，**不再直接进入空白画布**，而是先显示一个启动选择页，提供两个操作入口：

| 按钮 | 功能 |
|------|------|
| **新建画布** | 以空白白色画布进入绘图界面（原有逻辑） |
| **打开画布** | 进入画册目录（只读列表），点选文件后将 BMP 解码到 `s_canvas_buf`，以该图像内容进入绘图界面 |

### 11.2 页面布局

```
y=0   +------------------------------------------+
      | [←返回]  画图                             |  顶栏 30px
y=30  +------------------------------------------+
      |                                           |
      |           ✏  新 建 画 布                  |  按钮 1（全宽 × 50px，y=80）
      |                                           |  浅蓝 #1565C0，圆角 12px
      |                                           |
      |           📂  打 开 画 布                  |  按钮 2（全宽 × 50px，y=150）
      |                                           |  深绿 #2E7D32，圆角 12px
      |                                           |
      |   (提示：选择后可在画布上续写或修改)         |  提示文字，y=220，灰色
y=240 +------------------------------------------+
```

### 11.3 页面导航状态机（完整）

```
                  ┌──────────────────────────────┐
                  │          [启动选择页]           │  ← 应用入口（s_page_launch）
                  │   [新建画布]   [打开画布]        │
                  └─────┬───────────┬─────────────┘
                        │           │
                   点击新建     点击打开
                        │           │
                        ▼           ▼
               [画布页（空白）] [画册页（打开模式）]
                        ▲           │
                        │      点击选择文件
                        │           │ 解码 BMP → s_canvas_buf
                        └───────────┘ 进入画布页（含图像）
                        │
               [工具页] ←→ [画布页] ←→ [画册页（查看模式）]
                                │
                             [查看器页]
```

**返回键逻辑（新增 launch 节点）**：

| 当前页 | 按返回后 |
|--------|---------|
| 启动选择页 | 退出整个应用（`_destroy_app`） |
| 画布页 | 退出整个应用 |
| 工具页 | 返回画布页 |
| 画册页（打开模式 `s_gallery_open_mode=true`） | 返回启动选择页 |
| 画册页（查看模式） | 返回画布页 |
| 查看器页 | 返回画册页 |

### 11.4 关键状态变量新增

```c
static lv_obj_t *s_page_launch    = NULL;  /**< 启动选择页容器 */
static bool      s_launch_visible  = false; /**< 当前是否在启动选择页 */
static bool      s_gallery_open_mode = false; /**< 画册是否处于"打开并编辑"模式（true）或"查看"模式（false）*/
```

### 11.5 "打开画布"流程细节

1. 用户在启动选择页点击"打开画布"
2. 切换到 `s_page_gallery`，设置 `s_gallery_open_mode = true`，隐藏顶栏功能按钮
3. 用户点击某个文件 → 触发 `_gallery_item_cb`
4. **此时行为由 `s_gallery_open_mode` 分支**：
   - `false`（查看模式）：原逻辑，解码到 `s_snapshot_buf`，进入查看器页
   - `true`（打开编辑模式）：解码到 `s_canvas_buf`，调用 `lv_canvas_set_buffer` 刷新画布，跳转到画布页

```c
/* _gallery_item_cb 分支逻辑 */
if (s_gallery_open_mode) {
    _load_bmp_to_canvas(idx);   /* 解码到 s_canvas_buf，进入画布页 */
} else {
    _load_and_show_bmp(idx);    /* 解码到 s_snapshot_buf，进入查看器页 */
}
```

### 11.6 新增函数 `_load_bmp_to_canvas(int idx)`

```
功能：读取 s_gallery_names[idx] 对应的 BMP 文件，
      将 BGR24 逐行解码为 RGB565，直接写入 s_canvas_buf。
流程：
  1. fopen + fseek(54) 跳过文件头
  2. for y = CANVAS_H-1 downto 0（BMP 行从下到上）：
       fread(row_buf, 1, CANVAS_W*3, fp)
       BGR24 → RGB565 → s_canvas_buf[y * CANVAS_W + x]
  3. fclose
  4. lv_canvas_set_buffer(s_canvas, s_canvas_buf, CANVAS_W, CANVAS_H, LV_IMG_CF_TRUE_COLOR)
  5. lv_obj_invalidate(s_canvas)
  6. 切换到画布页，s_gallery_open_mode = false
```

> 与 `_load_and_show_bmp` 的区别：目标缓冲区不同（`s_canvas_buf` vs `s_snapshot_buf`），
> 切换目标页不同（画布页 vs 查看器页）。

### 11.7 对现有代码的影响

| 位置 | 变更 |
|------|------|
| `_destroy_app()` | 新增 `s_page_launch = NULL; s_launch_visible = false; s_gallery_open_mode = false;` |
| `_btn_back_cb()` | 新增 `s_launch_visible` 分支（最高优先级）；画册页回退时判断 `s_gallery_open_mode` |
| `_gallery_item_cb()` | 按 `s_gallery_open_mode` 分支调用不同函数 |
| `view_draw_show()` | 首先显示 `s_page_launch`（而非 `s_page_canvas`） |
| 前向声明 | 新增 `_switch_to_launch()`、`_load_bmp_to_canvas(int idx)` |

### 11.8 实施步骤（v3 增量）

```
Step v3-1  新增静态变量：s_page_launch / s_launch_visible / s_gallery_open_mode

Step v3-2  新增前向声明：_switch_to_launch / _load_bmp_to_canvas

Step v3-3  _destroy_app()：追加 3 个新变量清零

Step v3-4  _build_page_launch()：构建启动选择页（两按钮 + 提示文字）

Step v3-5  _load_bmp_to_canvas()：参照 _load_and_show_bmp 实现，
           目标写入 s_canvas_buf，完成后 _switch_to_canvas()，
           s_gallery_open_mode = false

Step v3-6  _switch_to_launch()：隐藏其他页，显示 launch 页，
           隐藏顶栏功能按钮

Step v3-7  _gallery_item_cb()：加入 s_gallery_open_mode 分支判断

Step v3-8  _btn_back_cb()：
           最顶层加 s_launch_visible 判断 → _destroy_app()；
           画册回退时判断 s_gallery_open_mode → _switch_to_launch() 或 _switch_to_canvas()

Step v3-9  view_draw_show()：
           追加 s_page_launch 容器创建及 _build_page_launch() 调用；
           初始显示改为 s_page_launch（s_page_canvas 默认隐藏）

Step v3-10 编译验证 & 功能测试：
           - 进入画图 → 看到启动选择页
           - 新建画布 → 空白画布
           - 打开画布 → 画册 → 选择文件 → 画布含图像
           - 在已加载图像的画布上继续绘制并保存，验证内容正确
```

---

## 零、核心约束

| 约束 | 值 | 说明 |
|------|-----|------|
| 屏幕分辨率 | 320 × 240 px | RGB565 格式 |
| LVGL 画布 | `lv_canvas`（已随项目编译） | 支持像素级写入及几何图形绘制 |
| LVGL 取色器 | `lv_colorwheel`（已随项目编译，`LV_USE_COLORWHEEL=1`） | HSV 色环，长按中心切换色相/饱和度/亮度模式 |
| 保存格式 | BMP（BGR24，54字节文件头） | 无需编码库，POSIX 文件 I/O 即可，`espressif__esp_jpeg` 只含解码器 |
| SD 卡路径 | `/sdcard/picture/drawing_NNN.bmp` | 复用 `SDCARD_PICTURE_DIR` 目录 |
| 画布大小 | 320 × 170 px | 屏幕减去顶部栏(30px)与底部工具栏(40px) |
| 画布缓冲 | PSRAM 分配（≈ 106 KB） | `heap_caps_malloc(MALLOC_CAP_SPIRAM)` |
| 笔/橡皮粗细 | 共用同一个 `s_pen_size`（线条像素宽度） | 统一设置，橡皮模式下颜色固定为白色 |
| 架构约束 | 纯视图层（无独立 ctrl），所有逻辑直接在 `view_draw.c` 中完成 | 画图无后台任务、无硬件驱动 |

---

## 一、双页面结构（应用内 TileView）

画图应用内部使用一个 **水平 TileView（2 个 Tile）** 分担控件密度：

| Tile | 名称 | 职责 |
|------|------|------|
| Tile 0 | **画布页** | 白色画布 + 绘制模式选择（笔/橡皮/矩形/圆） + 清空 + 保存 |
| Tile 1 | **工具设置页** | HSV 取色器 + 快捷颜色 + 笔刷/橡皮粗细 + 当前色预览 |

- 页面指示点（2 个 6×6 圆点）位于 Tile 0 顶栏右侧，滑动后高亮切换。
- 两页共用同一个顶栏（保留 `[←返回]` 按钮）。

---

## 二、Tile 0 —— 画布页（320 × 240 px）

```
y=0   +------------------------------------------+
      | [←返回]  画图          ● ●               |  顶栏 30px（● ● = 页指示点）
y=30  +------------------------------------------+
      |                                          |
      |           白色画布（lv_canvas）           |  画布区域（320 × 170 px）
      |                                          |
y=200 +------------------------------------------+
      | [✏笔] [橡皮] [▭矩形] [○圆] [清空] [保存] |  底部工具栏 40px（6 个等宽按钮）
y=240 +------------------------------------------+
```

### 底部工具栏按钮（各 ~53 px 宽 × 40 px 高）

| 按钮 | 图标/文字 | 激活高亮色 | 说明 |
|------|---------|----------|------|
| 笔 | `LV_SYMBOL_EDIT` `"笔"` | `#4CAF50` 亮绿 | 默认激活 |
| 橡皮 | `"橡皮"` | `#FF5722` 橙红 | 颜色强制白，粗细同 s_pen_size |
| 矩形 | `"▭"` | `#2196F3` 蓝 | 按下记起点，松开画空心矩形 |
| 圆形 | `"○"` | `#9C27B0` 紫 | 按下记起点，松开画空心圆 |
| 清空 | `"清空"` | `#FF9800` 橙 | 确认后填白整个画布 |
| 保存 | `"保存"` | `#607D8B` 蓝灰 | 保存 BMP 到 SD 卡 |

> 当前激活模式按钮保持高亮背景，其余为暗灰色 `#555555`。

---

## 三、Tile 1 —— 工具设置页（320 × 240 px）

```
y=0   +------------------------------------------+
      | [←返回]  工具设置      ● ●               |  顶栏 30px
y=30  +---------- 左侧 (0~155) --- 右侧 (160~319) +
      | lv_colorwheel         | 当前颜色预览       |
      | 150 × 150 px          | 50 × 50 px (圆角) |  y=35~140
      | (色相/饱和度/亮度)     | 在色环下标注:      |
      |                       | "长按中心切换模式"  |
y=145 +                       +-------------------+
      |                       | 粗细（笔&橡皮同步）|  y=145
      |                       | [1px][4px][8px]   |  y=160，三按钮各44px
      |                       | [13px][20px]      |  y=195，两按钮各44px(+pad)
y=190 +---------- 分割线 ------+-------------------+
y=192 | 快捷颜色（10 色 × 29px ≈ 290px，居中显示）  |  y=192~216
y=216 +------------------------------------------+
      | [← 确认并返回画布（全宽按钮）]             |  y=216，高 24px
y=240 +------------------------------------------+
```

### 快捷颜色（10 个固定色）

| 索引 | 颜色 | 16进制 |
|------|------|--------|
| 0 | 黑 | `#000000` |
| 1 | 白 | `#FFFFFF` |
| 2 | 红 | `#F44336` |
| 3 | 橙 | `#FF9800` |
| 4 | 黄 | `#FFEB3B` |
| 5 | 绿 | `#4CAF50` |
| 6 | 青 | `#00BCD4` |
| 7 | 蓝 | `#2196F3` |
| 8 | 紫 | `#9C27B0` |
| 9 | 棕 | `#795548` |

点击快捷色 → 立即同步到 `lv_colorwheel`（调用 `lv_colorwheel_set_rgb`）+ 更新 `s_pen_color` + 更新预览块。

### HSV 取色器交互说明

`lv_colorwheel` 是 LVGL 内置圆环取色器：
- **短按圆环拖动** → 调节当前分量（默认为色相 HUE）
- **长按圆环中心** → 循环切换模式：色相 → 饱和度 → 亮度
- 调用 `lv_colorwheel_get_rgb(s_colorwheel)` 即可拿到当前 RGB 颜色

取色器的 `LV_EVENT_VALUE_CHANGED` 事件触发时，同步更新：
1. `s_pen_color = lv_colorwheel_get_rgb(s_colorwheel)`
2. 颜色预览块背景色

---

## 四、绘制模式状态机

```c
typedef enum {
    DRAW_MODE_PEN    = 0,  /* 手写笔，按住拖动连线 */
    DRAW_MODE_ERASER,      /* 橡皮，颜色强制白色，粗细同 s_pen_size */
    DRAW_MODE_RECT,        /* 矩形，按下记起点，松手画空心矩形 */
    DRAW_MODE_CIRCLE,      /* 圆形，按下记起点，松手画空心圆 */
} s_draw_mode_t;
```

```
触摸事件映射（注册在 s_canvas 对象上）：
  LV_EVENT_PRESSED   → 记录 s_shape_start = cur_pt
                       重置 s_prev_point = {-1, -1}
  LV_EVENT_PRESSING  → PEN/ERASER：若 s_prev_point != {-1,-1} 则 _draw_stroke()
                                     更新 s_prev_point = cur_pt
                       RECT/CIRCLE：跳过（松手后一次性绘制）
  LV_EVENT_RELEASED  → RECT：_draw_rect(s_shape_start, cur_pt)
                       CIRCLE：_draw_circle(s_shape_start, cur_pt)
                       PEN/ERASER：s_prev_point = {-1, -1}（清位）
```

### 笔画连线（`_draw_stroke`）

```c
static void _draw_stroke(lv_point_t from, lv_point_t to)
{
    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.color       = (s_draw_mode == DRAW_MODE_ERASER)
                      ? lv_color_white() : s_pen_color;
    dsc.width       = s_pen_size;   /* 笔和橡皮共用同一粗细 */
    dsc.round_start = 1;
    dsc.round_end   = 1;
    lv_point_t pts[2] = {from, to};
    lv_canvas_draw_line(s_canvas, pts, 2, &dsc);
}
```

### 空心矩形（`_draw_rect`）

```c
static void _draw_rect(lv_point_t a, lv_point_t b)
{
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_opa      = LV_OPA_TRANSP;
    dsc.border_color = s_pen_color;
    dsc.border_width = s_pen_size;
    int16_t x = LV_MIN(a.x, b.x), y = LV_MIN(a.y, b.y);
    int16_t w = LV_MAX(1, (int16_t)LV_ABS(b.x - a.x));
    int16_t h = LV_MAX(1, (int16_t)LV_ABS(b.y - a.y));
    lv_canvas_draw_rect(s_canvas, x, y, w, h, &dsc);
}
```

### 空心圆（`_draw_circle`，以两点矩形外接圆为参数）

```c
static void _draw_circle(lv_point_t a, lv_point_t b)
{
    lv_draw_arc_dsc_t dsc;
    lv_draw_arc_dsc_init(&dsc);
    dsc.color = s_pen_color;
    dsc.width = s_pen_size;
    lv_coord_t cx  = (a.x + b.x) / 2;
    lv_coord_t cy  = (a.y + b.y) / 2;
    lv_coord_t r   = LV_MAX(1, LV_MAX(LV_ABS(b.x - a.x), LV_ABS(b.y - a.y)) / 2);
    lv_canvas_draw_arc(s_canvas, cx, cy, (uint16_t)r, 0, 360, &dsc);
}
```

---

## 五、保存 BMP（标准 24 位 BMP）

### BMP 文件格式

```
+---14字节---+---40字节 BITMAPINFOHEADER---+----像素数据（BGR24）----+
| 文件头      | DIB 头                      | 行从下到上（底行先写） |
```

画布：320 × 170 px，每行 960 字节（4 字节对齐），文件总大小 = 54 + 320 × 170 × 3 = **163,254 字节 ≈ 159 KB**。

### 保存流程

```
1. sdcard_service_ensure_mounted()
   ↓ 失败 → _show_popup("保存失败：未检测到内存卡")
2. sdcard_service_ensure_picture_dir()
3. 扫描 drawing_NNN.bmp 取最大编号 N，文件名 = drawing_{N+1:03d}.bmp
4. fopen("/sdcard/picture/drawing_NNN.bmp", "wb")
5. 写入 54 字节 BMP 文件头 + DIB 头
6. for y = CANVAS_H-1 downto 0:
       将第 y 行 RGB565 → BGR24 → fwrite(row_buf, 1, 960, fp)
7. fclose(fp)
8. _show_popup("已保存为 drawing_NNN.bmp ✓")
```

### RGB565 → BGR24 转换

```c
uint16_t px  = s_canvas_buf[y * CANVAS_W + x];
uint8_t  r   = ((px >> 11) & 0x1F) << 3;
uint8_t  g   = ((px >>  5) & 0x3F) << 2;
uint8_t  b   = ( px        & 0x1F) << 3;
row[x*3+0]   = b;   /* BMP = BGR */
row[x*3+1]   = g;
row[x*3+2]   = r;
```

---

## 六、状态提示弹窗

```
+------------------------+  220 × 100 px，居中
| 保存结果               |
| drawing_003.bmp ✓      |
|        [确定]           |
+------------------------+
```

点击确定后 `lv_obj_del(popup)` 关闭弹窗。弹窗挂载在 `s_root_obj` 下，退出应用时随根容器一起销毁。

---

## 七、文件变更摘要

### 新增文件

| 路径 | 说明 |
|------|------|
| `main/view/view_draw.c` | 画图应用全部实现 |
| `main/view/view_draw.h` | 对外暴露 `view_draw_show(lv_event_t *e)` |

### 修改文件

| 文件 | 修改内容 |
|------|---------|
| `main/view/view_main.c` | 第 1 页追加图标（画图，`#4169E1`），绑定 `view_draw_show` |
| `main/app_ui_common.h` | 添加 `view_draw_show` 声明 |
| `main/CMakeLists.txt` | `FEATURE_DRAW` 开关块追加 `"view/view_draw.c"` |

### 无需修改文件

| 文件 | 理由 |
|------|------|
| `ctrl/` 下所有文件 | 画图无后台任务 |
| `service/sdcard_service.c` | 直接复用 |
| `main/app_ui.h` | `ai_open_icon8` 可选追加 |

---

## 八、静态变量清单（view_draw.c 内部）

```c
/* ---- 根容器 & 画布 ---- */
static lv_obj_t     *s_root_obj     = NULL;  /**< 应用根容器（整个应用生命周期）*/
static lv_obj_t     *s_tileview     = NULL;  /**< 应用内双页 TileView */
static lv_obj_t     *s_tile[2]      = {NULL, NULL};
static lv_obj_t     *s_dot[2]       = {NULL, NULL};  /**< 页指示点 */
static lv_obj_t     *s_canvas       = NULL;  /**< lv_canvas 对象 */
static uint16_t     *s_canvas_buf   = NULL;  /**< RGB565 画布缓冲（PSRAM）*/

/* ---- 工具状态 ---- */
static lv_color_t    s_pen_color;            /**< 当前画笔颜色（默认黑色）*/
static int32_t       s_pen_size     = 4;     /**< 当前线条宽度（笔&橡皮同步，单位 px）*/
static s_draw_mode_t s_draw_mode    = DRAW_MODE_PEN;

/* ---- 连线辅助 ---- */
static lv_point_t    s_prev_point;           /**< 上一触摸点（{-1,-1}=无效）*/
static lv_point_t    s_shape_start;          /**< 矩形/圆形按下起点 */

/* ---- Tile 0 工具栏按钮（激活态高亮用）---- */
static lv_obj_t     *s_mode_btns[4]  = {NULL};  /**< 笔/橡皮/矩形/圆 按钮 */

/* ---- Tile 1 取色器控件 ---- */
static lv_obj_t     *s_colorwheel   = NULL;  /**< lv_colorwheel 对象 */
static lv_obj_t     *s_color_preview = NULL; /**< 当前色预览色块 */
static lv_obj_t     *s_size_btns[5] = {NULL};/**< 粗细按钮（1/4/8/13/20 px）*/
static int32_t       s_active_size_idx = 1;  /**< 默认选中索引 1（4px）*/
```

---

## 九、实施顺序

```
Step 1  view_draw.h：声明 view_draw_show(lv_event_t *e)

Step 2  view_draw.c：骨架 + 常量
        - CANVAS_W=320, CANVAS_H=170
        - PSRAM 分配 s_canvas_buf
        - lv_canvas 创建 + 填充白色背景

Step 3  顶栏（共享）：[←返回] 标题 + 页指示点

Step 4  Tile 0 画布页：
        - lv_canvas 位于 y=30, h=170
        - 注册 LV_EVENT_PRESSED / PRESSING / RELEASED 触摸事件
        - 底部工具栏（6 按钮）+ 激活高亮逻辑

Step 5  Tile 1 工具设置页：
        - lv_colorwheel（150×150，左侧）
        - 当前色预览块（右侧）
        - 粗细按钮（5档）
        - 快捷颜色（10 色）
        - [确认返回画布] 按钮（导航回 Tile 0）

Step 6  颜色同步逻辑：
        - 色环 LV_EVENT_VALUE_CHANGED → 更新 s_pen_color + 预览块
        - 快捷色点击 → lv_colorwheel_set_rgb + 更新 s_pen_color

Step 7  粗细同步逻辑：
        - 粗细按钮点击 → 更新 s_pen_size + 按钮高亮（笔和橡皮同步生效）

Step 8  _save_bmp()：
        - SD 卡挂载检测 → 生成文件名 → BMP 头 → 逐行转换 → fclose → 弹窗

Step 9  app_ui_common.h：追加 view_draw_show 声明

Step 10 view_main.c：第 1 页追加图标（画图，#4169E1）

Step 11 CMakeLists.txt：FEATURE_DRAW 开关块

Step 12 编译验证 & 功能测试：
        - Tile 0↔1 滑动正常
        - 色环选色 + 快捷色同步
        - 5 档粗细在笔和橡皮两种模式均生效
        - 矩形/圆形绘制
        - 清空
        - 有卡保存成功，BMP 可在 PC 打开
        - 无卡弹窗提示
```

---

## 十、注意事项

1. **TileView 嵌套**：应用内 TileView 挂在 `s_root_obj` 下（不是 `lv_scr_act()`），与主界面 TileView 不冲突。注意设置 `lv_obj_set_scroll_dir` 仅允许水平滑动。

2. **画布触摸坐标偏移**：触摸事件中通过 `lv_indev_get_point()` 获取的坐标是相对屏幕的绝对坐标，需减去画布在屏幕上的偏移量（`y -= 30`，`x` 不变），转换为画布内坐标后再做边界裁剪（`0 <= x < CANVAS_W, 0 <= y < CANVAS_H`）。

3. **PSRAM 释放**：退出应用时（返回按钮回调），`lv_obj_del(s_root_obj)` 销毁所有 LVGL 控件，之后立即 `heap_caps_free(s_canvas_buf)` 并置 NULL。

4. **BMP 行序**：标准 BMP 从下到上存储，循环方向为 `for(y = CANVAS_H-1; y >= 0; y--)`。

5. **笔和橡皮共用 `s_pen_size`**：切换模式不改变粗细，两者均使用当前粗细设置，橡皮仅颜色固定为白色。在工具设置页的粗细按钮标注"笔/橡皮粗细"消除歧义。

6. **`lv_colorwheel` 最小可用尺寸**：建议不低于 100×100 px，150×150 在 320px 宽屏幕的左半侧显示效果良好。

7. **文件命名不冲突**：独立扫描 `drawing_*.bmp` 前缀，与 `picture_NNN.jpg` 计数器无关。

8. **`s_prev_point` 初始化**：进入应用时及每次 `LV_EVENT_PRESSED` 时均将 `s_prev_point = {-1, -1}`，确保不出现跨越触摸的跳跃连线。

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

