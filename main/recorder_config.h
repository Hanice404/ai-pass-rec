// main/recorder_config.h —— 本机配置入口(服务器地址等)。
//
// 真正的本机配置放在 main/app_config.h(已加入 .gitignore,不要提交),按
// main/app_config.example.h 复制后填写。app_config.h 不存在时使用空默认值,
// 固件照常编译、界面可用(便于 CI 与纯 UI 调试)。
//
// Wi-Fi 凭据不再来自这里: 固件通过配网热点 "AI Pass REC"(开放,192.168.4.1)
// 的网页搜索 SSID 并保存到 NVS(见 wifi_prov.c)。APP_WIFI_SSID/APP_WIFI_PASSWORD
// 仅为兼容旧配置保留,固件不再读取。
#pragma once

#if defined(__has_include)
#if __has_include("app_config.h")
#include "app_config.h"
#endif
#endif

#ifndef APP_WIFI_SSID
#define APP_WIFI_SSID ""
#endif
#ifndef APP_WIFI_PASSWORD
#define APP_WIFI_PASSWORD ""
#endif
#ifndef APP_WS_URI
#define APP_WS_URI ""          // 例:ws://192.168.1.20:8765/audio
#endif
