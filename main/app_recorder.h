// main/app_recorder.h —— 实时联网录音机的 LVGL 界面 API。
//
// 界面参考用户提供的 240x320 录音机设计稿,已按本仓库的 LVGL 9.5.0 与 BSP 重写:
// 30 px 圆角遮罩由显示层统一完成(页面不再重复遮罩),按键只有 UP/OK/DOWN 三枚
// (基线的三键 ADC 电阻梯),没有可被 MCU 读取的"独立电源键"。
//
// 线程约束:除特别说明外,本头文件的 ui_recorder_* 函数都只能在 LVGL 任务中调用,
// 或在持有 bsp_lvgl_lock() 的上下文调用(它们会直接操作 lv_obj_t)。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// 应用状态(仅界面内部流转;对外通过回调通知业务层)。
typedef enum {
    UI_STATE_STANDBY = 0,
    UI_STATE_RECORDING,
    UI_STATE_PAUSED,
    UI_STATE_SETTINGS,
    UI_STATE_INFO,
    UI_STATE_WEBCFG,     // 网页配置: 显示设备 IP 与网页地址说明
    UI_STATE_FINISHING,
} ui_state_t;

// 三枚实体键:上 / 确定 / 下。
typedef enum {
    UI_KEY_UP = 0,
    UI_KEY_CONFIRM,
    UI_KEY_DOWN,
} ui_key_t;

// 界面需要的按键事件粒度。BSP 的 iot_button 事件(PRESS/CLICK/LONG/RELEASE)由
// app_recorder.c 的适配层转换:按下→PRESSED,抬起→RELEASED,按住期间每 50 ms
// 发一次 LONG_TICK(带已按住毫秒数,三枚键都发)。界面自己用 LONG_PRESS_MS(800 ms)
// 判定长按:OK=结束录音/返回,待机时长按"上"=设置、长按"下"=设备信息。
typedef enum {
    UI_KEY_EVT_PRESSED = 0,  // 按下瞬间
    UI_KEY_EVT_RELEASED,     // 松开瞬间(短按在这里触发)
    UI_KEY_EVT_LONG_TICK,    // 按住过程(UP/CONFIRM/DOWN 都发),每 50 ms 一次
} ui_key_evt_t;

typedef enum {
    AUDIO_FMT_PCM = 0,       // 16 kHz / 16 bit / 单声道(32 KB/s)
    AUDIO_FMT_ADPCM,         // 16 kHz / 4 bit / 单声道约 8 KB/s
} ui_audio_fmt_t;

typedef enum {
    NET_STATUS_OK = 0,
    NET_STATUS_CONGESTED,    // 帧队列水位 >= 80%
    NET_STATUS_DISCONNECTED, // WebSocket 断连/重连中
} ui_net_status_t;

// 业务层回调。全部在 LVGL 任务上下文中被调用(按键处理/定时器),必须非阻塞:
// 只做标志置位或投递,不要在这里做 I2S、Wi-Fi、磁盘 I/O。
typedef struct {
    void (*on_start_record)(ui_audio_fmt_t fmt, uint8_t gain_db);
    void (*on_pause_record)(void);
    void (*on_resume_record)(void);
    void (*on_finish_record)(void);
    void (*on_gain_changed)(uint8_t gain_db);
    void (*on_backlight_set)(uint8_t percent);   // 背光亮度 0..100(0=熄屏); 设置页可调 30/60/100
    void (*on_enter_provision)(void);            // 设置→“开始配网”:进入 Wi-Fi 配网
    // 取当前设备 STA IP(如 "192.168.1.100"); 未连 Wi-Fi 返回 false。供“网页配置”页显示。
    bool (*on_get_sta_ip)(char *buf, size_t len);
} ui_callbacks_t;

// 创建界面并启动内部 1 Hz 定时器。必须在 LVGL 初始化完成后、LVGL 任务外调用
// (内部会获取/释放 bsp_lvgl_lock)。callbacks 可以为 NULL(仅显示用)。
void ui_recorder_init(const ui_callbacks_t *callbacks);

// 注入一次按键事件(适配层把 BSP 事件转换后调用)。
// key/evt 含义见上;hold_ms 只在 LONG_TICK 时有意义,是该键已按住的毫秒数。
void ui_recorder_on_key_event(ui_key_t key, ui_key_evt_t evt, uint32_t hold_ms);

// 更新 16 根电平柱。levels[i] 范围 0..100。仅在 RECORDING 且屏幕点亮时生效;
// 界面内部做 γ 提亮 + “立即上升/缓慢回落”包络, 建议每 30 ms(约 33 FPS) 调用一次。
void ui_recorder_update_vu(const uint8_t levels[16]);

// 更新电量。pct < 0 表示读取失败:电量图标降到最低并置灰(不显示百分比数字)。
void ui_recorder_set_battery(int pct);

// 更新网络状态与环形缓冲水位(0..100)。断连时顶部显示"离线",拥塞显示"繁忙"。
void ui_recorder_update_telemetry(ui_net_status_t net_status, uint8_t buffer_pct);

// 配网热点是否开启。为 true 时待机页状态胶囊显示"配网中"(优先于在线/离线)。
void ui_recorder_set_provisioning(bool on);

// 封包上传进度(0..100)。仅在 FINISHING 状态生效;到 100 时界面回到 STANDBY,
// 并把本次时长记为"上次"。
void ui_recorder_set_finishing_progress(uint8_t pct);
