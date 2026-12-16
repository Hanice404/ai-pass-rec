# AI Pass REC Firmware v1.0.0

[Chinese version](README.zh_CN.md)

| File | Description | Flash offset |
| --- | --- | --- |
| `AI-Pass-REC-full.bin` | Merged image (bootloader + partition table + app); **recommended for first flash / recovery** | `0x0` |
| `AI-Pass-REC.bin` | App image (keeps Wi-Fi and web config in NVS) | `0x10000` |
| `SHA256SUMS` | Checksums | — |

- Chip: ESP32-C3; Flash: 8 MB; console / flashing port: USB-Serial-JTAG (a COM port on Windows)
- Flash with esptool:

```bash
python -m esptool --chip esp32c3 -p <PORT> -b 460800 write_flash 0x0 AI-Pass-REC-full.bin
# App-only update (keeps provisioning / settings / NVS):
python -m esptool --chip esp32c3 -p <PORT> -b 460800 write_flash 0x10000 AI-Pass-REC.bin
```

- Verify: `sha256sum -c SHA256SUMS`
- **Default server address**: the released firmware is compiled with the placeholder
  `ws://192.168.1.20:8765/audio`. Change it to your own server:
  1. Recommended: once the device is online, open `http://<device-ip>/` (Settings → Web Config
     shows the IP), fill in `ws://<server-ip>:8765/audio` and save (stored in NVS, overrides the
     compiled default).
  2. Rebuild: edit `APP_WS_URI` in `main/app_config.h`, then `idf.py build`.
- First use: when no Wi-Fi is stored the device opens the hotspot `AI Pass REC` (open,
  `192.168.4.1`); browse `http://192.168.4.1/` to provision 2.4 GHz Wi-Fi.
- The firmware embeds no Wi-Fi password and no API key; recordings go only to the server you configure.
- Version v1.0.0 (see `main/app_recorder_text.h`).

## Screenshots (real device, 240x320)

| Home (standby) | Settings |
| --- | --- |
| ![Home](../docs/images/firmware-home.png) | ![Settings](../docs/images/firmware-settings.png) |

## SHA256

```
a87bb654bbf6ce012780c25fe8db64f176ac64ed60b6ce7b62e9f7a9f35d6b6e  AI-Pass-REC-full.bin
5fe1bd040253b7227be22a5f6d1999a2680e4c68bc49aad34914c661feb514a7  AI-Pass-REC.bin
```

(The same values are in `SHA256SUMS`.)
