// main/recorder_engine.h —— 录音采集 + WebSocket 上传引擎的业务 API。
//
// 两个后台任务:
//   capture_task: 16 kHz/16 bit/单声道采集 20 ms 块 → 组帧 → 放入有界队列;
//   net_task:     从队列取帧 → 通过 WebSocket 二进制消息发给服务器;收 FIN_ACK。
//
// 本头文件的函数可从 LVGL 任务直接调用(只需一次非阻塞入队),不做慢操作。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "recorder_core.h"

typedef struct {
    bool     ws_connected;    // WebSocket 已连接
    uint8_t  buffer_pct;      // 发送帧队列占用(0..100)
    bool     finishing;       // 已结束采集,正在排空队列/等服务器 FIN_ACK
    uint8_t  finish_pct;      // 0..100,100 表示上传流程结束(成功或超时)
    uint8_t  vu[REC_VU_BANDS];// 最近一帧 PCM 的 16 段电平(0..100)
} rec_engine_status_t;

// 初始化队列/任务/音频子系统,并连接 Wi-Fi(配网见 wifi_prov.h)与 WebSocket。
// 未配网时仍会启动(界面可用,顶栏显示离线;热点 "AI Pass REC" 提供配网页)。
esp_err_t recorder_engine_start(void);

// 开始一段录音:清空队列、发 START 帧、打开采集(16 kHz/16 bit/单声道)。
void recorder_engine_start_record(rec_fmt_t fmt, uint8_t gain_db);

// 暂停/继续:暂停时调用 bsp_audio_sleep 释放 codec 与 I2S,恢复时 re-open。
void recorder_engine_pause(void);
void recorder_engine_resume(void);

// 结束录音:停止采集、排空队列并发送 END 帧,等待服务器 FIN_ACK(有超时兜底)。
void recorder_engine_finish(void);

// 调整麦克风 PGA 增益(0..30 dB);采集任务在下一块生效。
void recorder_engine_set_gain(uint8_t gain_db);

// 读取状态快照(可从任意任务调用,内部只读 volatile 字段)。
void recorder_engine_get_status(rec_engine_status_t *out);

// 进入 Wi-Fi 配网模式(待机页长按"下"键触发): 打开热点 "AI Pass REC"(开放,
// 192.168.4.1)与配网网页;异步执行,不阻塞调用者。保存新 SSID 后设备自动重启。
void recorder_engine_enter_provision(void);

// 配网热点是否正在运行(界面据此在待机页显示"配网中")。
bool recorder_engine_is_provisioning(void);

// 当前生效的 WebSocket 服务端地址(网页配置 NVS 保存值, 否则 APP_WS_URI)。
// 返回 false 表示两者都未配置(空串)。供设备网页配置/状态显示使用。
bool recorder_engine_get_ws_uri(char *out, size_t out_size);

// 当前 STA 的 IPv4 地址字符串; 未连接 Wi-Fi 返回 false。供"网页配置"页显示。
bool recorder_engine_get_sta_ip(char *out, size_t out_size);
