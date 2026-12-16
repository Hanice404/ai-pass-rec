// main/recorder_app.h —— 录音机 App 的装配层入口(UI + 引擎 + 按键/电量适配)。
#pragma once

#include <stdbool.h>

#include "bsp_button.h"

// 在 LVGL 与 BSP 显示初始化完成后调用:创建界面与按键队列、启动状态轮询定时器。
// 内部会使用 bsp_lvgl_lock() 包住界面创建,因此必须在非 LVGL 任务上下文调用。
// 按键回调由 main.c 注册(带唤醒键守卫),本模块只提供 recorder_app_post_key。
void recorder_app_start(void);

// 投递一次 BSP 按键事件(PRESS/RELEASE)。可在按键回调(esp_timer 任务)中调用:
// 只做一次非阻塞入队,不访问 LVGL。队列未创建或已满时返回 false。
bool recorder_app_post_key(bsp_btn_t btn, bsp_btn_ev_t ev);
