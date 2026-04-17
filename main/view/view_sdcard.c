/**
 * @file view_sdcard.c
 * @brief SD 卡文件浏览器 —— 异步挂载 + 递归目录导航
 *
 * ─────────────────────────────────────────────────────────────────
 * 【功能说明】
 *   以层级导航方式浏览 SD 卡文件，支持进入子目录和返回上级目录。
 *   文件按后缀名显示不同图标：音频/视频/图片/普通文件各有区分。
 *
 * 【异步挂载设计】
 *   bsp_sdcard_mount() 调用 SDMMC 驱动初始化，耗时可能达数百毫秒，
 *   在 LVGL 主任务中直接调用会冻结 UI（屏幕无响应）。
 *   solution：创建 s_mount_task 在后台 Core 1 执行挂载，
 *   完成后 lvgl_port_lock → 更新 UI → 创建文件列表 → lvgl_port_unlock。
 *
 * 【目录导航状态机（s_path_info_t）】
 *   s_path.path_now：当前显示的目录路径（绝对路径，以 SD_MOUNT_POINT 开头）
 *   s_path.path_back：上一级目录路径（进入子目录时备份 path_now）
 *   s_path.depth：当前目录深度（0 = SD 卡根目录）
 *
 *   进入子目录：
 *     path_back = path_now → path_now += "/子目录名" → depth++
 *   返回上级：
 *     path_now = path_back → path_back 截断最后一段 → depth--
 *
 *   ⚠️ 局限性：path_back 只记录一级父目录，无法返回多级。
 *      若需支持任意层级导航，应使用路径栈（stack）。
 *
 * 【文件图标映射】
 *   .mp3/.wav    → LV_SYMBOL_AUDIO
 *   .mp4/.avi    → LV_SYMBOL_VIDEO
 *   .jpg/.jpeg/.png/.bmp/.gif → LV_SYMBOL_IMAGE
 *   其他         → LV_SYMBOL_FILE
 *   目录         → LV_SYMBOL_DIRECTORY
 *
 * ─────────────────────────────────────────────────────────────────
 */
#include "view_sdcard.h"
#include "app_ui_common.h"
#include "string.h"
#include <dirent.h>
#include <sys/stat.h>

static const char *TAG = "view_sdcard";

/* ---------- 界面内 LVGL 对象句柄 ---------- */
static lv_obj_t *s_title_bar;    /**< 标题栏（深青色，40px 高，显示 SD 容量）*/
static lv_obj_t *s_title_label;  /**< 标题文字（初始"TF卡扫描中..."，挂载后显示容量）*/
static lv_obj_t *s_file_list;    /**< 文件/目录列表（lv_list，挂载成功后创建）*/

/* ---------- 路径导航状态 ---------- */
#define S_PATH_BUF_LEN 512   /**< 路径缓冲区长度（字节），支持约 10 级深 50 字符/级 */

/**
 * @brief 导航状态结构体
 *
 * 在进入子目录和返回上级之间传递路径信息。
 * path_back 只记录上一级路径（单步回退）。
 */
typedef struct {
    uint8_t depth;                   /**< 当前目录深度（0 = SD 根目录）*/
    char    path_now[S_PATH_BUF_LEN]; /**< 当前目录绝对路径 */
    char    path_back[S_PATH_BUF_LEN];/**< 上一级目录绝对路径（返回时使用）*/
} s_path_info_t;

static s_path_info_t s_path;

/* ---------- 前向声明 ---------- */
static esp_err_t s_list_files(const char *path);

/* ---------- 文件列表项回调 ---------- */

/**
 * @brief 文件列表中某个条目被点击时的回调
 *
 * 执行步骤：
 *   1. 读取按钮文本（文件/目录名）
 *   2. 将当前 path_now 保存到 path_back（为将来返回做备份）
 *   3. 拼接点击项名称到 path_now，形成完整绝对路径
 *   4. 调用 stat() 判断是目录还是文件：
 *      - 目录（S_ISDIR）：lv_obj_clean 清空列表 → 递归调用 s_list_files → depth++
 *      - 文件：回退 path_now 为 path_back（此次点击无效），打印日志
 *         （文件点击暂不做任何处理，仅记录，以后可扩展为文件预览）
 *
 * 路径拼接实现：使用 snprintf 将 "/文件名" 追加到 path_now 末尾，
 *   cur_len 保存当前长度，避免通过重新执行 strlen 查找末尾。
 */
static void s_file_btn_cb(lv_event_t *e)
{
    lv_obj_t *btn    = lv_event_get_target(e);
    const char *name = lv_list_get_btn_text(lv_obj_get_parent(btn), btn);
    if (!name) return;

    struct stat st;
    /* 备份当前路径，以便进入子目录失败或点击文件时回退 */
    strncpy(s_path.path_back, s_path.path_now, S_PATH_BUF_LEN - 1);
    size_t cur_len = strlen(s_path.path_now);
    snprintf(s_path.path_now + cur_len, S_PATH_BUF_LEN - cur_len, "/%s", name);

    if (stat(s_path.path_now, &st) == 0 && S_ISDIR(st.st_mode)) {
        /* 是目录：清空当前列表，递归展示子目录内容 */
        lv_obj_clean(s_file_list);
        if (s_list_files(s_path.path_now) == ESP_OK) {
            s_path.depth++;
            ESP_LOGI(TAG, "enter dir depth=%d path=%s", s_path.depth, s_path.path_now);
        }
    } else {
        /* 是文件：回退 path_now，文件点击暂不处理（TODO：文件预览）*/
        strncpy(s_path.path_now, s_path.path_back, S_PATH_BUF_LEN - 1);
        char *slash = strrchr(s_path.path_back, '/');
        if (slash) *slash = '\0';
        ESP_LOGI(TAG, "file tapped: %s", name);
    }
}

/* ---------- 遍历目录并填充列表 ---------- */

/**
 * @brief 扫描指定路径下的所有条目，添加到 s_file_list
 *
 * 使用 POSIX 标准库 <dirent.h> 遍历目录：
 *   opendir→readdir（循环）→closedir
 *
 * 条目处理：
 *   ● DT_DIR  → LV_SYMBOL_DIRECTORY 图标
 *   ● DT_REG  → 根据后缀映射图标（音频/视频/图片/通用文件）
 *   ● 其他类型（DT_LNK、DT_CHR 等）→ 跳过
 *
 * lv_list_add_btn 返回的 btn 的第 0 个子控件是图标标签，
 * 通过 lv_obj_get_child(btn, 0) 可以修改其字体（放大图标以便于触摸）。
 *
 * ⚠️ 此函数在 s_mount_task（RTOS 任务）中也被调用，但实际上
 * lv_list_add_btn 不需要 LVGL 锁（在 s_mount_task 中已经 lock 了整块）。
 * 在 s_file_btn_cb 中调用时，已在 LVGL 主任务中，无需额外加锁。
 *
 * @param path  目录绝对路径
 * @return ESP_OK = 成功，ESP_FAIL = opendir 失败
 */
static esp_err_t s_list_files(const char *path)
{
    DIR *dir = opendir(path);
    if (!dir) {
        ESP_LOGE(TAG, "opendir failed: %s", path);
        return ESP_FAIL;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        lv_obj_t *btn = NULL;
        if (ent->d_type == DT_DIR) {
            lvgl_port_lock(0);
            btn = lv_list_add_btn(s_file_list, LV_SYMBOL_DIRECTORY, ent->d_name);
            lv_obj_t *icon = lv_obj_get_child(btn, 0);  /* 图标标签 */
            lv_obj_set_style_text_font(icon, &lv_font_montserrat_24, 0);  /* 放大图标 */
            lv_obj_add_event_cb(btn, s_file_btn_cb, LV_EVENT_CLICKED, NULL);
            lvgl_port_unlock();
        } else if (ent->d_type == DT_REG) {
            /* 根据扩展名选择图标 */
            const char *ext = strrchr(ent->d_name, '.');
            const char *sym = LV_SYMBOL_FILE;  /* 默认：通用文件图标 */
            if (ext) {
                ext++;  /* 跳过 '.' */
                if (strcasecmp(ext, "mp3") == 0 || strcasecmp(ext, "wav") == 0) {
                    sym = LV_SYMBOL_AUDIO;
                } else if (strcasecmp(ext, "mp4") == 0 || strcasecmp(ext, "avi") == 0) {
                    sym = LV_SYMBOL_VIDEO;
                } else if (strcasecmp(ext, "jpg") == 0 || strcasecmp(ext, "jpeg") == 0 ||
                           strcasecmp(ext, "png") == 0 || strcasecmp(ext, "bmp")  == 0 ||
                           strcasecmp(ext, "gif") == 0) {
                    sym = LV_SYMBOL_IMAGE;
                }
            }
            lvgl_port_lock(0);
            btn = lv_list_add_btn(s_file_list, sym, ent->d_name);
            lv_obj_t *icon = lv_obj_get_child(btn, 0);
            lv_obj_set_style_text_font(icon, &lv_font_montserrat_24, 0);
            lv_obj_add_event_cb(btn, s_file_btn_cb, LV_EVENT_CLICKED, NULL);
            lvgl_port_unlock();
        }
        /* DT_LNK、DT_USB 等其他类型不显示 */
    }
    closedir(dir);
    return ESP_OK;
}

/* ---------- 返回按钮 ---------- */

/**
 * @brief 标题栏"返回"按钮回调
 *
 * 行为依赖当前目录深度：
 *   depth == 0（SD 卡根目录）：
 *     → bsp_sdcard_unmount()：卸载 VFS，释放 SDMMC 驱动资源
 *     → lv_obj_del(icon_in_obj)：销毁整个 SD 卡模块界面
 *     → 重置 icon_in_obj / icon_flag
 *
 *   depth > 0（子目录中）：
 *     → lv_obj_clean(s_file_list)：清空文件列表的所有子控件
 *     → s_list_files(s_path.path_back)：重新展示上级目录内容
 *     → 将 path_now 回退为 path_back
 *     → depth--
 *     → 截断 path_back 最后一段（为再次返回做准备）
 *
 * ⚠️ path_back 只记录一级父目录，因此此函数每次只能返回一级。
 */
static void s_btn_back_cb(lv_event_t *e)
{
    (void)e;
    if (s_path.depth == 0) {
        /* 根目录：卸载 SD 卡并关闭界面 */
        bsp_sdcard_unmount();
        lv_obj_del(icon_in_obj);
        icon_in_obj = NULL;
        icon_flag   = 0;
    } else {
        /* 上级目录 */
        lv_obj_clean(s_file_list);
        if (s_list_files(s_path.path_back) == ESP_OK) {
            strncpy(s_path.path_now, s_path.path_back, S_PATH_BUF_LEN - 1);
            s_path.depth--;
            char *slash = strrchr(s_path.path_back, '/');
            if (slash) *slash = '\0';
        }
    }
}

/* ---------- 挂载任务（Core 1，优先级 5，栈 3KB）---------- */

/**
 * @brief SD 卡挂载任务（后台异步执行，避免冻结 UI）
 *
 * ⚠️ 此任务在 Core 1 执行，操作 LVGL 控件前必须 lvgl_port_lock(0)！
 *
 * 执行步骤：
 *   1. bsp_sdcard_mount()：调用 SDMMC 驱动挂载 TF 卡到 VFS（阻塞，可能耗时 500ms+）
 *      - 失败：更新标题显示"SD卡挂载不成功" → 1秒后删除界面 → vTaskDelete
 *      - 成功：继续下列步骤
 *   2. 读取 sdmmc_card->csd 计算总容量：
 *         capacity = csd.capacity（扇区数）× csd.sector_size（字节/扇区）
 *         >> 30 = 除以 1GB（2³⁰）得到 GB 数
 *   3. 更新标题：显示 "SD: XGB"
 *   4. 创建"返回"按钮（挂载前不允许返回，防止卸载未挂载的设备）
 *   5. 创建 s_file_list（lv_list）
 *   6. 初始化 s_path（depth=0，path_now = SD_MOUNT_POINT）
 *   7. 调用 s_list_files 扫描根目录
 *   8. vTaskDelete(NULL)：任务完成后自删除（一次性任务）
 *
 * sdmmc_card：extern 声明指向 BSP 层管理的全局卡句柄，
 *   包含 CSD（Card Specific Data）寄存器，内含容量信息。
 */
static void s_mount_task(void *arg)
{
    extern sdmmc_card_t *sdmmc_card;

    esp_err_t ret = bsp_sdcard_mount();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SD mount failed");
        lvgl_port_lock(0);
        lv_label_set_text(s_title_label, "SD卡挂载不成功");
        lvgl_port_unlock();
        vTaskDelay(pdMS_TO_TICKS(1000));
        lvgl_port_lock(0);
        lv_obj_del(icon_in_obj);
        lvgl_port_unlock();
        icon_in_obj = NULL;
        icon_flag   = 0;
        vTaskDelete(NULL);
        return;
    }

    /* 显示 SD 卡总容量（GB 级别）*/
    uint64_t capacity = (uint64_t)sdmmc_card->csd.capacity * sdmmc_card->csd.sector_size;
    lvgl_port_lock(0);
    lv_label_set_text_fmt(s_title_label, "SD: %lluGB", capacity >> 30);
    lvgl_port_unlock();

    /* 在标题栏追加返回按钮（挂载成功后才可退出，防止卸载未挂载设备）*/
    lvgl_port_lock(0);
    lv_obj_t *btn_back = lv_btn_create(s_title_bar);
    lv_obj_align(btn_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_size(btn_back, 60, 30);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(btn_back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, s_btn_back_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label_back = lv_label_create(btn_back);
    lv_label_set_text(label_back, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(label_back, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(label_back, lv_color_hex(0xffffff), 0);
    lv_obj_align(label_back, LV_ALIGN_CENTER, -10, 0);

    s_file_list = lv_list_create(icon_in_obj);
    lv_obj_set_size(s_file_list, 320, 200);
    lv_obj_align(s_file_list, LV_ALIGN_TOP_LEFT, 0, 40);
    lv_obj_set_style_border_width(s_file_list, 0, 0);
    lv_obj_set_style_text_font(s_file_list, &font_alipuhui20, 0);
    lv_obj_set_scrollbar_mode(s_file_list, LV_SCROLLBAR_MODE_OFF);
    lvgl_port_unlock();

    /* 初始化路径导航状态（根目录，深度 0）*/
    s_path.depth = 0;
    strncpy(s_path.path_now, SD_MOUNT_POINT, S_PATH_BUF_LEN - 1);
    s_path.path_now[S_PATH_BUF_LEN - 1]   = '\0';
    s_path.path_back[0] = '\0';
    s_list_files(s_path.path_now);

    vTaskDelete(NULL);
}

/* ---------- 公共入口 ---------- */

/**
 * @brief SD 卡文件浏览界面公共入口（由主菜单图标点击触发）
 *
 * 执行步骤：
 *   1. 重置 s_file_list 指针（防止残留悬空指针）
 *   2. 创建全屏根容器（icon_in_obj，icon_flag=3，白底，圆角 10）
 *   3. 创建标题栏（深青色 #008b8b，显示"TF卡扫描中..."）
 *   4. 启动 s_mount_task（Core 1，优先级 5，栈 3KB）进行异步挂载
 *      → 任务完成后自动更新 UI、创建文件列表
 *
 * 为何不在 view_sdcard_show 中直接挂载？
 *   bsp_sdcard_mount 调用底层 SDMMC 驱动，包含 SPI/SDMMC 初始化、
 *   FAT 文件系统挂载等操作，耗时可能超过 500ms。在 LVGL 主任务中执行
 *   会导致 lv_task_handler 长时间不被调用，屏幕无法刷新，UI 冻结。
 *   通过后台任务异步处理，UI 可以先显示"扫描中"动态效果。
 *
 * icon_flag = 3：SD 卡模块标识符（与主菜单图标索引对应）。
 */
void view_sdcard_show(lv_event_t *e)
{
    (void)e;

    s_file_list = NULL;   /* 防止 s_btn_back_cb 等函数使用上次的悬空指针 */

    static lv_style_t s_style;
    lv_style_init(&s_style);
    lv_style_set_radius(&s_style, 10);
    lv_style_set_bg_opa(&s_style, LV_OPA_COVER);
    lv_style_set_bg_color(&s_style, lv_color_hex(0xffffff));
    lv_style_set_border_width(&s_style, 0);
    lv_style_set_pad_all(&s_style, 0);
    lv_style_set_width(&s_style, 320);
    lv_style_set_height(&s_style, 240);

    icon_in_obj = lv_obj_create(lv_scr_act());
    lv_obj_add_style(icon_in_obj, &s_style, 0);
    icon_flag = 3;   /* SD 卡模块标识符 */

    /* 标题栏（深青色，挂载成功后更新文字内容）*/
    s_title_bar = lv_obj_create(icon_in_obj);
    lv_obj_set_size(s_title_bar, 320, 40);
    lv_obj_set_style_pad_all(s_title_bar, 0, 0);
    lv_obj_align(s_title_bar, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(s_title_bar, lv_color_hex(0x008b8b), 0);
    lv_obj_set_style_border_width(s_title_bar, 0, 0);

    s_title_label = lv_label_create(s_title_bar);
    lv_label_set_text(s_title_label, "TF卡扫描中...");
    lv_obj_set_style_text_color(s_title_label, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(s_title_label, &font_alipuhui20, 0);
    lv_obj_align(s_title_label, LV_ALIGN_CENTER, 0, 0);

    /* 后台挂载任务（完成后自动创建文件列表）*/
    xTaskCreatePinnedToCore(s_mount_task, "sd_mount", 3 * 1024, NULL, 5, NULL, 1);
}
