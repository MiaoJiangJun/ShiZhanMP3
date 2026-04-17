/**
 * @file novel_ctrl.h
 * @brief 小说阅读器控制层：文件管理、预读缓冲填充、页历史栈翻页。
 *        View 层通过此头文件调用，本层不含任何 LVGL 代码。
 *
 * ## 页面渲染工作流
 * ```
 *  novel_ctrl_open(path)
 *    └─► 打开文件 → UTF-8 BOM 检测 → s_content_start = BOM后偏移
 *
 *  [进入 View 层分页循环]
 *
 *  novel_ctrl_fill_buf(buf, size)    (可重复调用，不修改状态)
 *    └─► 从 s_cur_offset 预读最多 4096 字节
 *       │    + UTF-8 尾部截断（不切中多字节字符）
 *       └─► 返回字节数 n
 *
 *  [View 层 LVGL 动态测量：本页实际用了多少字节?]
 *    └─ bytes_used
 *
 *  novel_ctrl_advance_page(bytes_used)
 *    └─► 压栈 s_cur_offset → s_cur_offset += bytes_used
 *
 *  novel_ctrl_back_page()
 *    └─► 弹栈 s_cur_offset
 * ```
 *
 * ## 页历史栈设计
 * 每次 advance_page 都将当前偏移压入 s_page_stack[512]。
 * 栈满后丢弃最旧记录，维持最近 512 页的回退能力。
 * jump_to_page 清空栈，此后无法后退。
 */
#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

/**
 * 单次预读缓冲大小（字节）。View 层每次调用 novel_ctrl_fill_buf() 最多获取此量，
 * 再配合 LVGL 动态测量确定一页实际消耗多少字节。4 KB 对 210px 阅读区约覆盖 10+ 页文本余量。
 */
#define NOVEL_READ_BUF_BYTES  4096

/** 页偏移量历史栈容量（支持最多连续前进 512 页后仍可逐页后退）。*/
#define NOVEL_PAGE_STACK_SIZE 512

/**
 * 估算每页字节数（仅用于总页数估算，不影响实际分页精度）。
 * 以 font_alipuhui20、行距 4px、阅读区 300×195px 估算约 8 行 × 45 字节 ≈ 360 字节，
 * 取保守值 600 以兼容大字号/英文混排场景。
 */
#define NOVEL_EST_PAGE_BYTES  600

/**
 * @brief 打开指定 .txt 文件，定位到文件正文起始位置。
 *
 * @param[in] filepath  文件绝对路径（如 "/sdcard/三体.txt"）
 * @return ESP_OK=成功；ESP_FAIL=文件打开失败
 */
esp_err_t novel_ctrl_open(const char *filepath);

/**
 * @brief 关闭已打开的文件，重置所有内部状态。幂等调用安全。
 */
void novel_ctrl_close(void);

/**
 * @brief 从当前页起始偏移预读最多 buf_len-1 字节到 buf，UTF-8 末尾对齐并追加 '\0'。
 *        此函数不修改任何状态（可重复调用），适合 View 层反复测量使用。
 *
 * @param[out] buf      调用方提供的缓冲区，容量须 >= NOVEL_READ_BUF_BYTES + 8
 * @param[in]  buf_len  缓冲区字节容量
 * @return 实际读取字节数（不含 '\0'）；0 表示已到文件末尾
 */
int32_t novel_ctrl_fill_buf(char *buf, int32_t buf_len);

/**
 * @brief 确认当前页实际消耗了 bytes_used 字节，推进到下一页起始位置。
 *        同时将旧起始偏移压入历史栈（供 novel_ctrl_back_page() 使用）。
 *
 * @param[in] bytes_used  本页实际消耗字节数（由 View 层动态测量所得）
 */
void novel_ctrl_advance_page(int32_t bytes_used);

/**
 * @brief 从历史栈弹出上一页的起始偏移，后退一页。
 * @return true=成功后退；false=已在首页（历史栈为空，未操作）
 */
bool novel_ctrl_back_page(void);

/**
 * @brief 跳转到估算页索引（0 起始）。超出范围时钳位到首/末页。
 *        同时清空页历史栈，之后无法再后退。
 *
 * @param[in] page_idx  目标页索引
 */
void novel_ctrl_jump_to_page(int32_t page_idx);

/**
 * @brief 查询当前是否处于首页（历史栈为空，无法再后退）。
 */
bool novel_ctrl_is_first_page(void);

/**
 * @brief 查询当前内部偏移是否已到达文件末尾（fill_buf 将返回 0）。
 */
bool novel_ctrl_is_eof(void);

/**
 * @brief 获取当前页索引（= 历史栈深度，即已前进的页数，0-based）。
 */
int32_t novel_ctrl_get_cur_page(void);

/**
 * @brief 获取估算总页数（= ceil((file_size - bom) / NOVEL_EST_PAGE_BYTES)）。
 */
int32_t novel_ctrl_get_total_pages(void);

/**
 * @brief 获取已打开文件的文件名（不含路径）。未打开时返回 ""。
 */
const char *novel_ctrl_get_filename(void);

/**
 * @brief 查询已打开文件是否为合法 UTF-8 编码（扫描文件头 512 字节判断）。
 * @return true=UTF-8 合法；false=疑似 GBK 或其他非 UTF-8 编码
 */
bool novel_ctrl_is_utf8(void);
