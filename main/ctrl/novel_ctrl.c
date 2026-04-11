/**
 * @file novel_ctrl.c
 * @brief 小说阅读器控制器层实现：预读缓冲填充、UTF-8 边界对齐、页历史栈管理。
 *        本文件不包含任何 LVGL 代码，仅操作文件系统与内存。
 */
#include "novel_ctrl.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static const char *TAG = "novel_ctrl";

/* ---------- 内部状态 ---------- */
static FILE    *s_fp          = NULL;
static long     s_file_size   = 0;
static long     s_cur_offset  = 0;   /* 当前页的文件起始字节偏移 */
static char     s_filename[128] = {0};
static bool     s_is_utf8       = true;
static long     s_content_start = 0;   /* BOM 后的正文起始偏移 */

/* 页历史栈：记录每次 advance_page 前的 s_cur_offset，供 back_page 回退 */
static long     s_page_stack[NOVEL_PAGE_STACK_SIZE];
static int32_t  s_stack_top    = 0;

/* ---------- 编码检测 ---------- */

/**
 * @brief 扫描文件前 512 字节，判断是否为合法 UTF-8 序列。
 *        GBK 文件会在此提前返回 false。
 */
static bool s_check_utf8_valid(FILE *fp)
{
    uint8_t buf[512];
    long orig = ftell(fp);
    fseek(fp, 0L, SEEK_SET);
    size_t n = fread(buf, 1, sizeof(buf), fp);
    fseek(fp, orig, SEEK_SET);
    if (n == 0) { return true; }
    /* 跳过 UTF-8 BOM */
    size_t i = 0;
    if (n >= 3 && buf[0] == 0xEF && buf[1] == 0xBB && buf[2] == 0xBF) { i = 3; }
    while (i < n) {
        uint8_t b = buf[i];
        if (b < 0x80) { i++; continue; }
        if ((b & 0xE0) == 0xC0) {
            if (i + 1 >= n) { break; }  /* 缓冲区末尾截断，视为有效 */
            if ((buf[i + 1] & 0xC0) != 0x80) { return false; }
            i += 2;
        } else if ((b & 0xF0) == 0xE0) {
            if (i + 2 >= n) { break; }  /* 缓冲区末尾截断，视为有效 */
            if ((buf[i + 1] & 0xC0) != 0x80 || (buf[i + 2] & 0xC0) != 0x80) { return false; }
            i += 3;
        } else if ((b & 0xF8) == 0xF0) {
            if (i + 3 >= n) { break; }  /* 缓冲区末尾截断，视为有效 */
            if ((buf[i+1]&0xC0)!=0x80||(buf[i+2]&0xC0)!=0x80||(buf[i+3]&0xC0)!=0x80) { return false; }
            i += 4;
        } else {
            return false;  /* 非法首字节（GBK 高字节） */
        }
    }
    return true;
}

/* ---------- UTF-8 工具函数 ---------- */

/**
 * @brief 从 fp 当前位置向后扫描，跳过 UTF-8 续字节，直到定位到首字节。
 *        调用后 fp 位置正好位于下一个合法 UTF-8 字符起始处。
 */
static void s_align_utf8_start(FILE *fp)
{
    uint8_t b;
    /* UTF-8 续字节范围：0x80~0xBF，需要跳过 */
    while (fread(&b, 1, 1, fp) == 1) {
        if ((b & 0xC0) != 0x80) {       /* 找到首字节（ASCII 或多字节首字节）*/
            fseek(fp, -1L, SEEK_CUR);   /* 退回一字节，下次读取从此处开始 */
            return;
        }
    }
}

/**
 * @brief 从 buf 末尾向前扫描，截断最后一个不完整的 UTF-8 多字节序列。
 *
 * @param[in,out] buf  文本缓冲区
 * @param[in]     len  有效字节数
 * @return 截断后的有效字节数
 */
static int32_t s_trim_utf8_tail(char *buf, int32_t len)
{
    if (len <= 0) {
        return 0;
    }
    int32_t i = len - 1;
    /* 从末尾向前跳过续字节 */
    while (i >= 0 && ((uint8_t)buf[i] & 0xC0) == 0x80) {
        i--;
    }
    /* i 现在指向最后一个首字节，检查它是否完整 */
    if (i < 0) {
        buf[0] = '\0';
        return 0;
    }
    uint8_t lead = (uint8_t)buf[i];
    int32_t expected = 1; /* 该首字节期望的总字节数 */
    if ((lead & 0xE0) == 0xC0) {
        expected = 2;
    } else if ((lead & 0xF0) == 0xE0) {
        expected = 3;
    } else if ((lead & 0xF8) == 0xF0) {
        expected = 4;
    }
    int32_t actual_bytes = len - i; /* buf[i] 之后（含 i）实际字节数 */
    if (actual_bytes < expected) {
        /* 最后一个多字节序列不完整，截断到 i 处 */
        buf[i] = '\0';
        return i;
    }
    buf[len] = '\0';
    return len;
}

/* ---------- 公共 API ---------- */

esp_err_t novel_ctrl_open(const char *filepath)
{
    novel_ctrl_close();

    s_fp = fopen(filepath, "r");
    if (!s_fp) {
        ESP_LOGE(TAG, "fopen failed: %s", filepath);
        return ESP_FAIL;
    }

    fseek(s_fp, 0L, SEEK_END);
    s_file_size = ftell(s_fp);
    fseek(s_fp, 0L, SEEK_SET);

    s_is_utf8 = s_check_utf8_valid(s_fp);
    s_content_start = 0;
    if (s_is_utf8) {
        uint8_t bom[3] = {0};
        fseek(s_fp, 0L, SEEK_SET);
        if (fread(bom, 1, 3, s_fp) == 3 &&
            bom[0] == 0xEF && bom[1] == 0xBB && bom[2] == 0xBF) {
            s_content_start = 3;
        }
    }
    s_cur_offset = s_content_start;
    s_stack_top  = 0;

    const char *slash = strrchr(filepath, '/');
    const char *name  = slash ? (slash + 1) : filepath;
    strncpy(s_filename, name, sizeof(s_filename) - 1);
    s_filename[sizeof(s_filename) - 1] = '\0';

    ESP_LOGI(TAG, "opened '%s', size=%ld, est_pages≈%ld",
             s_filename, s_file_size, (long)novel_ctrl_get_total_pages());
    return ESP_OK;
}

void novel_ctrl_close(void)
{
    if (s_fp) { fclose(s_fp); s_fp = NULL; }
    s_file_size     = 0;
    s_cur_offset    = 0;
    s_is_utf8       = true;
    s_content_start = 0;
    s_stack_top     = 0;
    s_filename[0]   = '\0';
}

int32_t novel_ctrl_fill_buf(char *buf, int32_t buf_len)
{
    if (!s_fp || buf_len <= 1) {
        if (buf && buf_len > 0) { buf[0] = '\0'; }
        return 0;
    }
    if (s_cur_offset >= s_file_size) {
        buf[0] = '\0';
        return 0;
    }
    int32_t to_read = buf_len - 1;
    if (to_read > NOVEL_READ_BUF_BYTES) { to_read = NOVEL_READ_BUF_BYTES; }
    fseek(s_fp, s_cur_offset, SEEK_SET);
    int32_t n = (int32_t)fread(buf, 1, (size_t)to_read, s_fp);
    if (n <= 0) { buf[0] = '\0'; return 0; }
    n = s_trim_utf8_tail(buf, n);
    return n;
}

void novel_ctrl_advance_page(int32_t bytes_used)
{
    if (!s_fp || bytes_used <= 0) { return; }
    if (s_stack_top < NOVEL_PAGE_STACK_SIZE) {
        s_page_stack[s_stack_top++] = s_cur_offset;
    } else {
        /* 栈满：丢弃最旧记录，保持最近 STACK_SIZE 页的回退能力 */
        memmove(s_page_stack, s_page_stack + 1,
                (NOVEL_PAGE_STACK_SIZE - 1) * sizeof(long));
        s_page_stack[NOVEL_PAGE_STACK_SIZE - 1] = s_cur_offset;
    }
    s_cur_offset += (long)bytes_used;
    if (s_cur_offset > s_file_size) { s_cur_offset = s_file_size; }
}

bool novel_ctrl_back_page(void)
{
    if (s_stack_top <= 0) { return false; }
    s_cur_offset = s_page_stack[--s_stack_top];
    return true;
}

void novel_ctrl_jump_to_page(int32_t page_idx)
{
    if (!s_fp) { return; }
    int32_t total = novel_ctrl_get_total_pages();
    if (page_idx < 0)      { page_idx = 0; }
    if (page_idx >= total) { page_idx = total - 1; }
    long target = s_content_start + (long)page_idx * NOVEL_EST_PAGE_BYTES;
    if (target >= s_file_size) { target = s_file_size - 1; }
    fseek(s_fp, target, SEEK_SET);
    if (target > s_content_start) { s_align_utf8_start(s_fp); }
    s_cur_offset = ftell(s_fp);
    s_stack_top  = 0;
    ESP_LOGI(TAG, "jump page=%ld offset=%ld", (long)page_idx, s_cur_offset);
}

bool novel_ctrl_is_first_page(void)
{
    return (s_stack_top == 0);
}

bool novel_ctrl_is_eof(void)
{
    return (s_cur_offset >= s_file_size);
}

int32_t novel_ctrl_get_cur_page(void)
{
    return s_stack_top;
}

int32_t novel_ctrl_get_total_pages(void)
{
    long effective = s_file_size - s_content_start;
    if (effective <= 0) { return 1; }
    return (int32_t)((effective + NOVEL_EST_PAGE_BYTES - 1) / NOVEL_EST_PAGE_BYTES);
}

const char *novel_ctrl_get_filename(void)
{
    return s_filename;
}

bool novel_ctrl_is_utf8(void)
{
    return s_is_utf8;
}
