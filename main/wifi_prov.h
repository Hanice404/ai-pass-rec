// main/wifi_prov.h —— Wi-Fi 配网(热点 + 网页)、STA 连接管理与设备网页配置。
//
// 行为:
//   - NVS("wifi_cfg") 中保存了 SSID/密码 → 直接用 STA 连接;
//   - 没有保存 → 开启开放热点 "AI Pass REC", 默认 IP 192.168.4.1, 网页里
//     搜索周边 SSID 并保存; 保存后自动重启, 走 STA 连接;
//   - 已保存但想换网络: 设置 → "开始配网" → 热点重新出现(STA 保留重连),
//     保存新 SSID 后重启生效。
//   - 网页服务(httpd, 80 端口)在 Wi-Fi 启动后常驻:
//       配网热点开启时 GET / 为配网页面;
//       连上 Wi-Fi 后 GET / (或 /config) 为设备网页配置页: 设置服务端地址
//       (WebSocket URI, 存 NVS "web_cfg"/"ws_uri") 并测试服务端通信状态。
//       服务端地址为空/未保存时回退到 recorder_config.h 的 APP_WS_URI。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

// 初始化 NVS/netif/Wi-Fi: 有保存的凭据就连接 STA, 否则打开配网热点与网页。
esp_err_t wifi_prov_start(void);

// 手动进入配网模式(切到 APSTA 并开启 "AI Pass REC" 热点 + 网页)。
// 可从任意任务调用: 内部用 esp_timer 异步切换, 不阻塞调用者。
void wifi_prov_request_ap_mode(void);

// 配网热点(AP)当前是否已启动、网页可访问。
bool wifi_prov_is_ap_active(void);

// ---- 网页配置(服务端地址) ----
// 读取网页保存的服务端地址(NVS "web_cfg"/"ws_uri"); 未保存/为空返回 false。
bool wifi_prov_load_ws_uri(char *out, size_t out_size);
// 保存服务端地址(空串 = 清除保存值, 恢复固件默认 APP_WS_URI)。只写 NVS, 重启后生效。
esp_err_t wifi_prov_save_ws_uri(const char *uri);

// 取当前 STA 的 IPv4 地址字符串(如 "192.168.1.100"); 未连接返回 false。
bool wifi_prov_get_sta_ip(char *out, size_t out_size);

// 注册“WebSocket 是否已连接”的查询回调(recorder_engine 启动时设置), 供网页配置显示。
void wifi_prov_set_ws_status_provider(bool (*fn)(void));
