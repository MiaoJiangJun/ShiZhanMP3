/**
 * @file view_novel.h
 * @brief 小说阅读器界面入口（当前为占位实现，待后续开发）。
 */
#pragma once

#include "lvgl.h"

/** @brief 显示小说阅读器界面。作为 LVGL 事件回调时传入事件指针；
 *         由 AI 语音接口直接调用时传 NULL 即可。 */
void view_novel_show(lv_event_t *e);
