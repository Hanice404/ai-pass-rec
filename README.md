# AI Pass REC

**实时联网录音机固件 + 自托管转写 / 提炼服务**：设备端（ESP32-C3 / AI Passport 硬件）边录边通过 Wi-Fi 把音频实时上传；服务端用 Docker 一键部署，自动落盘 WAV、调用语音转写（ASR）生成文字稿，并可一键或自动调用大模型，把内容提炼为摘要 / 待办 / 风险。

> 固件版本 **v1.0.0** · 硬件 AI Passport（ESP32-C3 + ES8311 音频 + 240×320 屏 + 三按键）· 服务端 Python 3.12 纯标准库（无第三方依赖）

![管理页 · 白色主题](docs/images/admin-light.png)

![管理页 · 黑色主题](docs/images/admin-dark.png)

**设备端界面（真机 240×320 截图）：**

| 首页（待机） | 设置页 |
| --- | --- |
| ![固件首页](docs/images/firmware-home.png) | ![固件设置页](docs/images/firmware-settings.png) |

## 功能特性

### 固件（设备端）
- **录音**：16 kHz 单声道，PCM16 / IMA-ADPCM 可选；麦克风增益 18 / 24 / 30 dB 可调
- **实时上传**：录音帧通过 WebSocket 推到 `ws://<服务器>:8765/audio`；结束等待确认，服务端落盘为 `日期_时间.wav`
- **本机交互**：待机短按 OK 开始录音；录音中短按 OK 暂停/继续，长按 OK（约 0.8 s）结束；待机长按「上」进设置，长按「下」看设备信息
- **界面**：240×320 彩屏；状态栏（在线 / 北京时间 / 电量）、音谱动画 + VU 音量柱、设置页、设备信息页、网页配置页
- **配网**：未保存 Wi-Fi 时开启热点 `AI Pass REC`（开放，`http://192.168.4.1/`）网页搜索并保存 2.4G Wi-Fi；已联网后可在 设置 → 网页配置 查看设备 IP
- **设备网页配置**：`http://<设备IP>/` 可查看/设置服务端 WebSocket 地址并测试连通（保存到 NVS，优先级高于固件编译默认值）
- **设置**：麦克风增益 / 自动熄屏（10 s / 15 s / 常亮）/ 音频格式 / 亮度（30 / 60 / 100%）/ 开始配网 / 网页配置
- **时间同步**：SNTP（北京时间 UTC+8）

### 服务端（Docker）
- **接收**：WebSocket `:8765/audio`，按会话写入 WAV（`recordings/YYYYMMDD_HHMMSS.wav`，同秒自动加 `_2`、`_3`）
- **自动转写**：录音结束自动调用 ASR（默认硅基流动 `FunAudioLLM/SenseVoiceSmall`）生成同名 `.md`（可开关）
- **一键 / 自动提炼**：把转写 `.md` 交给 OpenAI 兼容大模型，生成 `<base>.summary.md`（摘要 / 主要内容 / 待办事项 / 关键信息 / 疑问与风险）；可手动「一键提炼」，也可打开「自动提炼」在转写完成后自动完成
- **管理页面** `:8766/`：文件列表（带边框的 `录音` / `转写` / `提炼` 标签）、项目内音频播放器、编辑 md、上传 wav / md、下载 / 删除 / 重命名（标题旁铅笔图标）、一键提炼
- **⚙ 配置弹窗**：转写地址 / 模型 / KEY、大模型 API Base / 模型 / KEY、自动转写 / 自动提炼开关、测试转写 / 测试大模型；KEY 只回显掩码，保存到 `config/config.json`（权限 600），立即生效、重启保留
- **配色**：自动（跟随系统）/ 黑 / 白 三档切换
- **移动端适配**：单行图标按钮、尽量不折行、文件竖向列表

## 仓库结构

```
.
├── main/                     # 固件应用层（录音、配网、UI、设备网页配置）
├── components/bsp/           # 板级支持（音频/显示/按键/电池/引脚）
├── tools/
│   ├── recorder_server.py    # 服务端：WebSocket 接收 + 自动转写 + 自动提炼
│   ├── recorder_admin.py     # 管理页 + REST API + 配置 + 提炼
│   ├── docker-compose.recorder.yml   # 绑定挂载源码的运行方式（开发用）
│   ├── validate.sh           # 本地门禁（静态检查 / 固件构建）
│   └── gen_recorder_fonts.py # 界面字库生成
├── firmware/                 # 预编译固件 + SHA256SUMS（Release 附件同步）
├── Dockerfile                # 服务端镜像（python:3.12-alpine）
├── docker-compose.yml        # 服务端一键部署（GHCR 镜像）
├── .github/workflows/release.yml  # 打 tag 自动发布 Release + 推 GHCR 镜像
├── docs/ assets/ skills/     # 文档与资源
└── LICENSE                   # MIT（上游 FoloToy）
```

## 快速开始

### 1. 部署服务端（Docker）

```bash
# 方式 A：docker compose（推荐）
cp .env.example .env        # 可选：填默认 KEY；也可留空，启动后在管理页里配
docker compose up -d

# 方式 B：docker run
docker run -d --name ai-pass-rec --restart unless-stopped \
  -p 8765:8765 -p 8766:8766 \
  -v "$PWD/recordings:/data/recordings" -v "$PWD/config:/data/config" \
  ghcr.io/hanice404/ai-pass-rec:latest
```

- 管理页面：`http://<服务器IP>:8766/`
- 设备上传地址：`ws://<服务器IP>:8765/audio`
- 数据目录：`recordings/`（`.wav` / `.md` / `.summary.md`）、`config/config.json`（配置，权限 600）
- 镜像标签：`latest`、`1.0.0`、`1.0`

### 2. 配置转写与大模型

打开 `http://<服务器IP>:8766/` → 右上「⚙ 配置」：

- **语音转写（ASR）**：接口地址（默认硅基流动）、模型（默认 `FunAudioLLM/SenseVoiceSmall`）、KEY；**自动转写** 开关（默认开）
- **大模型（一键提炼）**：API Base（默认 `https://api.siliconflow.cn/v1`）、模型 ID（默认 `Qwen/Qwen3.5-9B`）、KEY；**自动提炼** 开关（默认关）
- 保存后立即生效，可点「测试转写 KEY」「测试大模型」验证；KEY 只回显末 4 位掩码
- 也可直接编辑 `config/config.json`，或用环境变量作为初始默认值（`SILICONFLOW_API_KEY` / `ASR_URL` / `ASR_MODEL` / `LLM_API_BASE` / `LLM_API_KEY` / `LLM_MODEL` / `AUTO_ASR` / `AUTO_SUMMARIZE`）；`config.json` 优先

> 「自动提炼」需要转写先生成 `.md`（即自动转写开启）。关闭自动转写时只保存 WAV；已有 `.md` 仍可手动「一键提炼」。

### 3. 烧录固件

从 [Releases](https://github.com/Hanice404/ai-pass-rec/releases) 下载：

- `AI-Pass-REC-full.bin` —— 合并镜像（bootloader + 分区表 + 应用），**首次烧录 / 救砖推荐**，烧到 `0x0`
- `AI-Pass-REC.bin` —— 应用镜像（保留 NVS 中的 Wi-Fi 与配置），烧到 `0x10000`

```bash
python -m esptool --chip esp32c3 -p <串口> -b 460800 write_flash 0x0 AI-Pass-REC-full.bin
```

详见 [firmware/README.md](firmware/README.md)。

### 4. 配网与连接

1. 首次开机（无 Wi-Fi）：设备开热点 **AI Pass REC**（开放，`192.168.4.1`）；手机 / 电脑连上后浏览器打开 `http://192.168.4.1/`，搜索并保存你的 2.4G Wi-Fi。
2. 联网后：设置 → **网页配置** 查看设备 IP；浏览器打开 `http://<设备IP>/`，在「服务端地址」填入 `ws://<服务器IP>:8765/audio` 并保存（写入 NVS，设备自动重启/重连）。
3. 待机短按 OK 开始录音；录音中短按 OK 暂停 / 继续，长按 OK 结束并等待上传完成。待机长按「上」= 设置，长按「下」= 设备信息。
4. 录完几秒后，管理页出现 `.md`（自动转写）；开了自动提炼还会有 `.summary.md`；也可在管理页手动「一键提炼」。

> 发布固件的编译默认服务端地址为占位 `ws://192.168.1.20:8765/audio`，请按上面第 2 步在设备网页里改成你的服务器；或修改 `main/app_config.h` 重新编译。

## 服务端 API 摘要

- WebSocket `/audio`（8765）：设备音频帧上传（二进制协议见 `tools/recorder_server.py` 顶部注释）
- 管理页 REST（8766）：
  - `GET /api/files`、`GET /api/read?name=`、`GET /api/file?name=[&dl=1]`
  - `POST /api/save`、`POST /api/upload?name=`、`POST /api/delete`、`POST /api/rename`、`POST /api/summarize`
  - `GET /api/config`、`POST /api/config`、`POST /api/config/test`

## 从源码构建

### 固件（ESP-IDF 5.5.3 / ESP32-C3 / 8 MB Flash）

```bash
cp main/app_config.example.h main/app_config.h   # 按需修改 APP_WS_URI；Wi-Fi 走设备配网
idf.py set-target esp32c3
idf.py build
idf.py -p <串口> flash
```

- 本地门禁：`./tools/validate.sh --static`（静态检查；需 bash + python）
- 改 `main/app_recorder_text.h` 后重生成字库：`python tools/gen_recorder_fonts.py`
- 硬件基线：AI Passport（ESP32-C3、8 MB Flash、ES8311、240×320 屏、三按键、CW2017 电量计）

### 服务端

```bash
python tools/recorder_server.py --host 0.0.0.0 --port 8765 --out recordings
# 或单独运行管理页：
python tools/recorder_admin.py --out recordings --port 8766
```

## 版本

- **v1.0.0**（2026-12）：首个公开版本 —— 固件 + 服务端（转写 / 提炼 / 配置 / 自动开关 / 主题）。

## 许可与致谢

- 本项目基于 **FoloToy AI Passport**（[Gitee: FoloToy/ai-passport](https://gitee.com/FoloToy/ai-passport)，MIT License）二次开发，保留上游 MIT 许可与版权声明。
- 语音转写默认使用硅基流动（SiliconFlow）OpenAI 兼容接口；大模型可使用任意 OpenAI 兼容 `/chat/completions` 服务。
- 本项目与 FoloToy 官方无隶属关系；「AI Pass REC」为本仓库固件 / 服务的名称。

## 安全与免责

- 管理页 `:8766` 默认**无登录鉴权**，请只在内网使用；如需公网访问，请放在反向代理 / 防火墙后并加认证。
- KEY 保存在服务器 `config/config.json`（权限 600），管理页只回显掩码；请勿把 `config/`、`.env` 提交到仓库。
- 录音与转写内容会发送给你配置的第三方 ASR / 大模型服务，请自行评估隐私与合规。
- 本项目按 MIT 许可「按原样」提供，不附带任何担保；使用风险自负。
