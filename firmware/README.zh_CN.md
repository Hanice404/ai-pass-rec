# AI Pass REC 固件 v1.0.0

[English](README.md)

| 文件 | 说明 | 烧录地址 |
| --- | --- | --- |
| `AI-Pass-REC-full.bin` | 合并镜像（bootloader + 分区表 + 应用）；**首次/救砖推荐** | `0x0` |
| `AI-Pass-REC.bin` | 应用镜像（保留 NVS 中的 Wi-Fi 与网页配置） | `0x10000` |
| `SHA256SUMS` | 校验和 | — |

- 芯片：ESP32-C3；Flash：8 MB；控制台/烧录口：USB-Serial-JTAG（设备管理器里的 COM 口）
- 烧录（esptool）：

```bash
python -m esptool --chip esp32c3 -p <串口> -b 460800 write_flash 0x0 AI-Pass-REC-full.bin
# 仅更新应用（保留配网/设置/NVS）：
python -m esptool --chip esp32c3 -p <串口> -b 460800 write_flash 0x10000 AI-Pass-REC.bin
```

- 校验：`sha256sum -c SHA256SUMS`
- **默认服务端地址**：发布固件里的编译默认值为占位地址 `ws://192.168.1.20:8765/audio`，请改成你的服务器。两种改法：
  1. 推荐：设备联网后打开 `http://<设备IP>/`（设置 → 网页配置 可看 IP），在「服务端地址」填入 `ws://<服务器IP>:8765/audio` 保存（写入 NVS，优先于编译默认值）；
  2. 重新编译：修改 `main/app_config.h` 的 `APP_WS_URI` 后 `idf.py build`。
- 首次使用：设备没有保存 Wi-Fi 时开热点 `AI Pass REC`（开放，`192.168.4.1`），浏览器打开 `http://192.168.4.1/` 配网。
- 本固件不含任何 Wi-Fi 密码或 API KEY；录音内容只发送到你自己配置的服务端。
- 版本 v1.0.0（`main/app_recorder_text.h`）。

## 界面截图（真机 240×320）

| 首页（待机） | 设置页 |
| --- | --- |
| ![首页](../docs/images/firmware-home.png) | ![设置页](../docs/images/firmware-settings.png) |

## SHA256

```
a87bb654bbf6ce012780c25fe8db64f176ac64ed60b6ce7b62e9f7a9f35d6b6e  AI-Pass-REC-full.bin
5fe1bd040253b7227be22a5f6d1999a2680e4c68bc49aad34914c661feb514a7  AI-Pass-REC.bin
```

（与 `SHA256SUMS` 内容一致。）
