// main/app_config.example.h —— 复制为 main/app_config.h 后填写真实值。
// app_config.h 含服务器地址等本机配置,已在 .gitignore 中忽略,不要提交。
#pragma once

// Wi-Fi 配网: 设备未保存 Wi-Fi 时会开启开放热点 "AI Pass REC"(默认 IP 192.168.4.1),
// 用手机/电脑连上热点后浏览器打开 http://192.168.4.1/ 搜索 SSID 并保存密码
// (保存到设备 NVS,保存后重启连接)。已联网后如需换网络: 待机页长按"上"约 0.8 s 进入
// 设置 → 选"开始配网"按 OK,热点会重新出现。因此下面的 APP_WIFI_SSID / APP_WIFI_PASSWORD
// 已不再被固件使用,仅为兼容旧配置保留(不要在这里写 Wi-Fi 密码)。
#define APP_WIFI_SSID     ""
#define APP_WIFI_PASSWORD ""

// WebSocket 服务器地址(实时上传: 录音帧实时推到该服务器):
//   python tools/recorder_server.py --host 0.0.0.0 --port 8765
// 设备与服务器在同一局域网内时,把 192.168.1.20 换成服务器电脑的局域网 IP。
// 注意: 连上 Wi-Fi 后,设备会开一个网页配置页 http://<设备IP>/ (设置→"网页配置"可看
// 设备 IP 与网址), 在网页里保存的服务端地址存 NVS, 优先级高于这里的 APP_WS_URI;
// 网页里留空保存 = 清除覆盖、恢复这里的默认值。
#define APP_WS_URI        "ws://192.168.1.20:8765/audio"
