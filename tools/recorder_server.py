#!/usr/bin/env python3
"""Reference WebSocket receiver for the AI Passport real-time recorder.

纯标准库实现(不依赖 websockets 包),接收设备用 ``main/recorder_core.c``
定义的二进制协议发来的 20 ms 音频帧,解码 PCM16 / IMA-ADPCM,并在 END 后写出
16 kHz 16-bit 单声道 WAV,同时回一个 FIN_ACK 让设备结束“上传中”状态。

录音文件按会话开始时刻的“日期+时间”命名(服务器本地时间, 如 20261216_205530.wav;
容器部署时设 TZ=CST-8 即北京时间), 同一秒重复则加 _2/_3 后缀。

语音转文字(ASR): 配置了转写 KEY 时(管理页“配置”面板, 或环境变量 SILICONFLOW_API_KEY 作默认),
每段 WAV 写完后会在后台线程里调用转写接口(默认硅基流动 /v1/audio/transcriptions, 模型
``FunAudioLLM/SenseVoiceSmall``), 并把识别文本写成**同名 .md 文档**(如 20261216_205530.md,
含标题/录音时间/时长/音频文件名/模型/转写时间 + 转写文本)。转写在后台进行, 不阻塞 FIN_ACK
与下一段录音; 失败只打日志(不重试覆盖已有 wav)。也可用 ``--transcribe <wav>...`` 补做转写。

管理页面(见 recorder_admin.py, 默认 8766 端口): 网页管理录音文件(增/删/改/查:
播放/下载/上传/编辑 md/重命名/删除), 以及“一键提炼”——把转写 md 交给大模型
(OpenAI 兼容 /chat/completions)生成 ``<base>.summary.md``(摘要/主要内容/待办/关键信息/
疑问与风险)。转写 KEY/模型 与大模型 base/KEY/模型可在管理页“配置”里修改: 保存在
``CONFIG_PATH``(默认 /data/config/config.json, 权限 600), 立即生效、重启保留; 环境变量
``SILICONFLOW_API_KEY``/``ASR_URL``/``ASR_MODEL``/``LLM_API_BASE``/``LLM_API_KEY``/
``LLM_MODEL`` 仅作初始默认值。

协议(与 main/recorder_core.h 逐字节一致,小端):
    off  size  field
    0    2     'A','P'
    2    1     version=1
    3    1     type: 1=START, 2=AUDIO, 3=END, 0x11=FIN_ACK
    4    1     format: 0=PCM16, 1=IMA-ADPCM
    5    1     reserved
    6    2     seq (u16)
    8    4     session_id (u32)
    12   4     timestamp_ms (u32)
    16   2     samples (u16)
    18   2     payload_len (u16)
    20   4     sample_rate (u32, START 帧=16000)
    24   N     payload
  PCM16 payload   : samples * 2 字节, 小端 int16
  IMA-ADPCM payload: 4 B 块头 [int16 起始预测][u8 步长索引][u8 保留] + samples-1 个
                     4-bit nibble(低 nibble 先)

用法:
    python tools/recorder_server.py --host 0.0.0.0 --port 8765 --out recordings
    # 带语音转文字(环境变量提供 key, 或放在 .env 里由 docker compose 注入):
    SILICONFLOW_API_KEY=sk-xxx python tools/recorder_server.py --out recordings
    # 对已有录音补做转写(写同名 .md 后退出):
    SILICONFLOW_API_KEY=sk-xxx python tools/recorder_server.py --transcribe recordings/20261216_205530.wav
设备端把 main/app_config.h 里的 APP_WS_URI 设为 ws://<这台电脑的局域网 IP>:8765/audio
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import socket
import struct
import sys
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path

MAGIC = b"AP"
VERSION = 1
HDR_FMT = "<2sBBBBHIIHHI"
HDR_LEN = struct.calcsize(HDR_FMT)   # 24
T_START, T_AUDIO, T_END, T_FIN_ACK = 1, 2, 3, 0x11
F_PCM, F_ADPCM = 0, 1
WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

# ---- 语音转文字(ASR, 硅基流动) ------------------------------------------------
# 接口/模型可用环境变量 ASR_URL / ASR_MODEL 覆盖; API key 只从 SILICONFLOW_API_KEY 读。
ASR_URL_DEFAULT = "https://api.siliconflow.cn/v1/audio/transcriptions"
ASR_MODEL_DEFAULT = "FunAudioLLM/SenseVoiceSmall"
ASR_ATTEMPTS = 2          # 失败重试次数(偶发网络错误); 每次间隔 ASR_RETRY_DELAY 秒
ASR_RETRY_DELAY = 3.0
ASR_TIMEOUT = 600.0       # 秒; 11 分钟录音实测约 30 s

# IMA-ADPCM 表(与 main/recorder_core.c 相同)
INDEX_TABLE = [-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8]
STEP_TABLE = [
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230,
    253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
    1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
    3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442,
    11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794,
    32767,
]


def adpcm_decode(payload: bytes, samples: int) -> bytes:
    """解一个 ADPCM 块为小端 int16 PCM 字节串(与 rec_adpcm_decode 对齐)。"""
    if len(payload) < 4 or samples <= 0:
        return b""
    predictor, index, _ = struct.unpack_from("<hBB", payload, 0)
    if index > 88:
        return b""
    out = [predictor]
    for k in range(samples - 1):
        byte = payload[4 + k // 2]
        code = (byte >> ((k % 2) * 4)) & 0x0F
        step = STEP_TABLE[index]
        delta = step >> 3
        if code & 4:
            delta += step
        if code & 2:
            delta += step >> 1
        if code & 1:
            delta += step >> 2
        predictor = predictor - delta if (code & 8) else predictor + delta
        predictor = max(-32768, min(32767, predictor))
        index = max(0, min(88, index + INDEX_TABLE[code]))
        out.append(predictor)
    return struct.pack(f"<{len(out)}h", *out)


def wav_bytes(pcm: bytes, rate: int = 16000) -> bytes:
    """给裸 PCM 加 44 字节 RIFF/WAVE 头(16-bit 单声道)。"""
    data_len = len(pcm)
    return struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF", 36 + data_len, b"WAVE", b"fmt ", 16, 1, 1, rate,
        rate * 2, 2, 16, b"data", data_len,
    ) + pcm


def _display_time_from_name(base: str) -> str:
    """把 20261216_205530 形式的文件名转成 2026-12-16 20:55:30(识别不了就原样返回)。"""
    try:
        return time.strftime("%Y-%m-%d %H:%M:%S", time.strptime(base[:15], "%Y%m%d_%H%M%S"))
    except ValueError:
        return base


def wav_duration_s(wav_path: Path, rate: int = 16000) -> float:
    """按 16 kHz/16-bit/单声道的 WAV(44 字节头)估算时长。"""
    return max(0.0, (wav_path.stat().st_size - 44) / (rate * 2.0))


def asr_transcribe(wav_path: Path, api_key: str, url: str = ASR_URL_DEFAULT,
                   model: str = ASR_MODEL_DEFAULT, timeout: float = ASR_TIMEOUT) -> str:
    """调用硅基流动的音频转写接口(OpenAI 兼容 multipart/form-data), 返回识别文本。

    只用标准库(urllib); 失败抛出 RuntimeError(HTTP 错误带响应片段)。
    """
    boundary = "----AIPassRecorderASR" + os.urandom(8).hex()
    head = (
        f"--{boundary}\r\n"
        f'Content-Disposition: form-data; name="model"\r\n\r\n'
        f"{model}\r\n"
        f"--{boundary}\r\n"
        f'Content-Disposition: form-data; name="file"; filename="{wav_path.name}"\r\n'
        f"Content-Type: audio/wav\r\n\r\n"
    ).encode("utf-8")
    tail = f"\r\n--{boundary}--\r\n".encode("utf-8")
    body = head + wav_path.read_bytes() + tail
    req = urllib.request.Request(
        url, data=body, method="POST",
        headers={
            "Authorization": f"Bearer {api_key}",
            "Content-Type": f"multipart/form-data; boundary={boundary}",
            "Accept": "application/json",
        },
    )
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            raw = resp.read()
    except urllib.error.HTTPError as e:
        detail = ""
        try:
            detail = e.read().decode("utf-8", "replace")[:400]
        except OSError:
            pass
        raise RuntimeError(f"HTTP {e.code}: {detail}") from None
    except urllib.error.URLError as e:
        raise RuntimeError(f"请求失败: {e.reason}") from None
    try:
        j = json.loads(raw.decode("utf-8", "replace"))
    except ValueError:
        raise RuntimeError(f"响应不是 JSON: {raw[:200]!r}") from None
    text = j.get("text") if isinstance(j, dict) else None
    if not isinstance(text, str):
        raise RuntimeError(f"响应缺少 text 字段: {str(j)[:200]}")
    return text


def write_transcript_md(wav_path: Path, text: str, model: str, dur_s: float) -> Path:
    """与 WAV 同名的 .md 文档: 标题 + 元信息 + 转写文本; 先写 .tmp 再原子改名。"""
    md_path = wav_path.with_suffix(".md")
    base = wav_path.stem
    body = text.strip() if text.strip() else "（无识别文本）"
    lines = [
        f"# {base}",
        "",
        f"- 录音时间：{_display_time_from_name(base)}",
        f"- 时长：{dur_s:.1f} 秒",
        f"- 音频文件：{wav_path.name}",
        f"- 转写模型：{model}",
        f"- 转写完成：{time.strftime('%Y-%m-%d %H:%M:%S')}",
        "",
        "## 转写文本",
        "",
        body,
        "",
    ]
    tmp = wav_path.with_suffix(".md.tmp")
    tmp.write_text("\n".join(lines), encoding="utf-8")
    tmp.replace(md_path)
    return md_path


class Session:
    """一次录音会话(按 session_id 索引,重连带同一个 id 时续写同一文件)。"""

    def __init__(self, session_id: int, fmt: int, out_dir: Path):
        self.session_id = session_id
        self.fmt = fmt
        self.started = time.time()
        # 文件名 = 本次录音开始时刻的“日期+时间”(服务器本地时间; 容器里用 TZ=CST-8 表示
        # 北京时间), 如 20261216_205530.wav; 同一秒内再次开始则加 _2/_3 后缀, 不覆盖旧文件。
        base = time.strftime("%Y%m%d_%H%M%S", time.localtime(self.started))
        base = self._unique_base(out_dir, base)
        self.pcm_path = out_dir / f"{base}.pcm"
        self.file = open(self.pcm_path, "ab")
        self.samples = 0
        self.frames = 0
        self.last_seq = None
        self.gaps = 0

    @staticmethod
    def _unique_base(out_dir: Path, base: str) -> str:
        cand = base
        n = 2
        while (out_dir / f"{cand}.pcm").exists() or (out_dir / f"{cand}.wav").exists():
            cand = f"{base}_{n}"
            n += 1
        return cand

    def append(self, payload: bytes, samples: int) -> None:
        self.file.write(payload)
        self.samples += samples
        self.frames += 1

    def finish(self) -> Path:
        self.file.close()
        pcm = self.pcm_path.read_bytes()
        wav_path = self.pcm_path.with_suffix(".wav")
        wav_path.write_bytes(wav_bytes(pcm))
        self.pcm_path.unlink(missing_ok=True)
        return wav_path


def _env_bool(name: str, default: bool) -> bool:
    v = os.environ.get(name, "").strip().lower()
    if v in ("1", "true", "yes", "on"):
        return True
    if v in ("0", "false", "no", "off"):
        return False
    return default


class _EnvCfg:
    """recorder_admin.py 不可用时的最小回退配置(只读环境变量, 不支持网页修改)。"""
    def __init__(self):
        self.asr_key = os.environ.get("SILICONFLOW_API_KEY", "").strip()
        self.asr_url = (os.environ.get("ASR_URL", "").strip() or ASR_URL_DEFAULT)
        self.asr_model = (os.environ.get("ASR_MODEL", "").strip() or ASR_MODEL_DEFAULT)
        self.llm_api_base = (os.environ.get("LLM_API_BASE", "").strip() or "https://api.siliconflow.cn/v1")
        self.llm_api_key = os.environ.get("LLM_API_KEY", "").strip()
        self.llm_model = (os.environ.get("LLM_MODEL", "").strip() or "Qwen/Qwen3.5-9B")
        self.auto_asr = _env_bool("AUTO_ASR", True)
        self.auto_summarize = _env_bool("AUTO_SUMMARIZE", False)


class Server:
    def __init__(self, host: str, port: int, out_dir: Path, cfg=None):
        self.host = host
        self.port = port
        self.out_dir = out_dir
        if cfg is None:
            try:
                from recorder_admin import ServerConfig
                cfg = ServerConfig()
            except Exception:  # 管理模块缺失时用环境变量回退
                cfg = _EnvCfg()
        self.cfg = cfg
        self.sessions: dict[int, Session] = {}
        self.lock = threading.Lock()
        out_dir.mkdir(parents=True, exist_ok=True)

    # ---------- 语音转文字(ASR, 后台线程) ----------
    def _asr_worker(self, wav: Path, dur_s: float) -> None:
        """把 WAV 转写成同名 .md; 失败只记日志(不抛异常, 不影响录音/FIN_ACK)。

        每次转写时从 self.cfg 读取 KEY/地址/模型, 所以网页改配置后下一次转写即生效。
        """
        last_err = ""
        for attempt in range(1, ASR_ATTEMPTS + 1):
            try:
                cfg = self.cfg
                print(f"[asr] 转写中 {wav.name} ({dur_s:.1f}s, 第 {attempt}/{ASR_ATTEMPTS} 次) ...",
                      flush=True)
                text = asr_transcribe(wav, cfg.asr_key, cfg.asr_url, cfg.asr_model)
                md = write_transcript_md(wav, text, cfg.asr_model, dur_s)
                print(f"[asr] 转写完成 {wav.name} -> {md.name} ({len(text.strip())} 字)", flush=True)
                self._maybe_auto_summarize(md)
                return
            except Exception as e:  # noqa: BLE001 - 后台线程必须吞掉所有异常
                last_err = str(e)
                print(f"[asr] 转写失败({attempt}/{ASR_ATTEMPTS}) {wav.name}: {last_err}", flush=True)
                if attempt < ASR_ATTEMPTS:
                    time.sleep(ASR_RETRY_DELAY)
        print(f"[asr] 放弃转写 {wav.name}: {last_err}", flush=True)

    def _maybe_auto_summarize(self, md: Path) -> None:
        """自动提炼: 配置开关 auto_summarize 打开且有大模型 KEY 时, 转写 md 后自动生成 .summary.md。"""
        cfg = self.cfg
        if not getattr(cfg, "auto_summarize", False):
            return
        if not getattr(cfg, "llm_api_key", ""):
            print(f"[sum] 自动提炼已开启但未配置大模型 KEY, 跳过 {md.name}", flush=True)
            return
        try:
            from recorder_admin import auto_summarize_md
        except Exception as e:  # noqa: BLE001
            print(f"[sum] 自动提炼不可用(缺少 recorder_admin): {e}", flush=True)
            return
        t0 = time.time()
        try:
            print(f"[sum] 自动提炼 {md.name} 用 {cfg.llm_model} ...", flush=True)
            out, _ = auto_summarize_md(md, cfg)
            print(f"[sum] 自动提炼完成 {md.name} -> {out.name} ({time.time() - t0:.1f}s)", flush=True)
        except Exception as e:  # noqa: BLE001 - 自动提炼失败不影响转写/录音
            print(f"[sum] 自动提炼失败 {md.name}: {e}", flush=True)

    def _start_asr(self, wav: Path, dur_s: float) -> None:
        if not getattr(self.cfg, "auto_asr", True):
            print(f"[asr] 自动转写已关闭(配置 auto_asr=false), 跳过 {wav.name}", flush=True)
            return
        if not self.cfg.asr_key:
            return
        threading.Thread(target=self._asr_worker, args=(wav, dur_s), daemon=True).start()

    # ---------- WebSocket ----------
    @staticmethod
    def _recv_exact(conn: socket.socket, n: int) -> bytes:
        buf = bytearray()
        while len(buf) < n:
            chunk = conn.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("connection closed")
            buf.extend(chunk)
        return bytes(buf)

    def _handshake(self, conn: socket.socket) -> bool:
        data = b""
        while b"\r\n\r\n" not in data:
            chunk = conn.recv(4096)
            if not chunk:
                return False
            data += chunk
        head = data.split(b"\r\n\r\n", 1)[0].decode("latin1")
        lines = head.split("\r\n")
        key = None
        for line in lines[1:]:
            if line.lower().startswith("sec-websocket-key:"):
                key = line.split(":", 1)[1].strip()
        if not key:
            conn.sendall(b"HTTP/1.1 400 Bad Request\r\n\r\n")
            return False
        accept = base64.b64encode(hashlib.sha1((key + WS_GUID).encode()).digest()).decode()
        conn.sendall(
            (
                "HTTP/1.1 101 Switching Protocols\r\n"
                "Upgrade: websocket\r\n"
                "Connection: Upgrade\r\n"
                f"Sec-WebSocket-Accept: {accept}\r\n\r\n"
            ).encode()
        )
        print(f"[ws] handshake ok ({lines[0]})", flush=True)
        return True

    @staticmethod
    def _send_frame(conn: socket.socket, opcode: int, payload: bytes) -> None:
        hdr = bytearray([0x80 | opcode])
        n = len(payload)
        if n < 126:
            hdr.append(n)
        elif n < 65536:
            hdr.append(126)
            hdr += struct.pack(">H", n)
        else:
            hdr.append(127)
            hdr += struct.pack(">Q", n)
        conn.sendall(bytes(hdr) + payload)

    def _recv_ws_message(self, conn: socket.socket) -> tuple[int, bytes]:
        """返回 (opcode, payload);自动拼接分片。"""
        opcode = None
        parts = bytearray()
        while True:
            hdr = self._recv_exact(conn, 2)
            fin = bool(hdr[0] & 0x80)
            op = hdr[0] & 0x0F
            masked = bool(hdr[1] & 0x80)
            length = hdr[1] & 0x7F
            if length == 126:
                length = struct.unpack(">H", self._recv_exact(conn, 2))[0]
            elif length == 127:
                length = struct.unpack(">Q", self._recv_exact(conn, 8))[0]
            mask = self._recv_exact(conn, 4) if masked else b""
            payload = self._recv_exact(conn, length)
            if masked:
                payload = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
            if op in (0x9, 0xA):          # ping / pong
                if op == 0x9:
                    self._send_frame(conn, 0xA, payload)
                continue
            if op == 0x8:                  # close
                self._send_frame(conn, 0x8, b"")
                raise ConnectionError("client close")
            if op != 0:                    # new message
                opcode = op
                parts = bytearray(payload)
            else:                          # continuation
                parts += payload
            if fin:
                return opcode or 0x2, bytes(parts)

    # ---------- recorder protocol ----------
    def _handle_message(self, conn: socket.socket, payload: bytes) -> None:
        if len(payload) < HDR_LEN:
            return
        (magic, version, ptype, fmt, _res, seq, session_id,
         ts_ms, samples, plen, rate) = struct.unpack_from(HDR_FMT, payload, 0)
        if magic != MAGIC or version != VERSION:
            print(f"[proto] bad header magic={magic!r} ver={version}", flush=True)
            return
        body = payload[HDR_LEN:HDR_LEN + plen]
        if len(body) < plen:
            print(f"[proto] truncated payload {len(body)}/{plen}", flush=True)
            return

        if ptype == T_START:
            with self.lock:
                s = self.sessions.get(session_id)
                if s is None:
                    s = Session(session_id, fmt, self.out_dir)
                    self.sessions[session_id] = s
                    print(f"[start] session={session_id:08x} fmt={'ADPCM' if fmt else 'PCM16'} "
                          f"rate={rate} -> {s.pcm_path.name}", flush=True)
                else:
                    print(f"[start] session={session_id:08x} resumed", flush=True)
            return

        if ptype == T_AUDIO:
            with self.lock:
                s = self.sessions.get(session_id)
                if s is None:
                    s = Session(session_id, fmt, self.out_dir)
                    self.sessions[session_id] = s
                    print(f"[start] session={session_id:08x} (implicit, fmt={fmt})", flush=True)
                if samples <= 0:
                    return
                if fmt == F_ADPCM:
                    pcm = adpcm_decode(body, samples)
                else:
                    pcm = body[:samples * 2]
                s.append(pcm, samples)
                if s.last_seq is not None and seq != (s.last_seq + 1) & 0xFFFF:
                    s.gaps += 1
                s.last_seq = seq
            return

        if ptype == T_END:
            with self.lock:
                s = self.sessions.pop(session_id, None)
            if s is None:
                print(f"[end] unknown session={session_id:08x}", flush=True)
            else:
                wav = s.finish()
                dur = s.samples / 16000.0
                print(f"[end] session={session_id:08x} frames={s.frames} "
                      f"samples={s.samples} dur={dur:.1f}s gaps={s.gaps} -> {wav}", flush=True)
                # 后台转写成同名 .md(不阻塞下面的 FIN_ACK; 未配置 key 时自动跳过)
                self._start_asr(wav, dur)
            # 回 FIN_ACK(24 字节二进制帧)
            ack = struct.pack(HDR_FMT, MAGIC, VERSION, T_FIN_ACK, 0, 0, 0,
                              session_id, ts_ms, 0, 0, 0)
            self._send_frame(conn, 0x2, ack)
            return

    def _client_thread(self, conn: socket.socket, addr) -> None:
        # 设备在待机时不发数据,但 esp_websocket_client 每 10 s 发一次 PING;
        # 这里给一个宽裕的读超时,避免把空闲但健康的连接误判成断开(每次误断
        # 设备要 2 s 后重连,正好落在这个窗口里的录音帧会因 480 ms 缓冲溢出而丢)。
        conn.settimeout(1800)
        try:
            if not self._handshake(conn):
                return
            while True:
                opcode, payload = self._recv_ws_message(conn)
                if opcode == 0x2:          # binary
                    self._handle_message(conn, payload)
                # 文本消息忽略
        except (ConnectionError, OSError) as e:
            print(f"[ws] {addr} disconnected: {e}", flush=True)
        finally:
            try:
                conn.close()
            except OSError:
                pass

    def serve_forever(self) -> None:
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind((self.host, self.port))
        srv.listen(4)
        print(f"[server] listening ws://{self.host}:{self.port}/audio  out={self.out_dir}",
              flush=True)
        while True:
            conn, addr = srv.accept()
            print(f"[ws] client {addr}", flush=True)
            threading.Thread(target=self._client_thread, args=(conn, addr), daemon=True).start()


def transcribe_existing(paths: list[str], api_key: str, model: str, url: str) -> int:
    """--transcribe: 对已有 WAV 补做转写(写同名 .md), 返回进程退出码。"""
    rc = 0
    for p in paths:
        wav = Path(p)
        if not wav.is_file():
            print(f"[asr] 文件不存在: {wav}", flush=True)
            rc = 1
            continue
        dur = wav_duration_s(wav)
        try:
            print(f"[asr] 转写中 {wav.name} ({dur:.1f}s) ...", flush=True)
            text = asr_transcribe(wav, api_key, url, model)
            md = write_transcript_md(wav, text, model, dur)
            print(f"[asr] 转写完成 -> {md} ({len(text.strip())} 字)", flush=True)
        except Exception as e:  # noqa: BLE001
            print(f"[asr] 转写失败 {wav.name}: {e}", flush=True)
            rc = 1
    return rc


def main() -> int:
    try:
        from recorder_admin import (ADMIN_PORT_DEFAULT, CONFIG_PATH_DEFAULT, ServerConfig,
                                    start_admin_server)
    except Exception:  # 管理模块缺失: 退化为仅环境变量, 且无管理页面
        ADMIN_PORT_DEFAULT = 8766
        CONFIG_PATH_DEFAULT = "/data/config/config.json"
        ServerConfig = None
        start_admin_server = None
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--out", default="recordings")
    ap.add_argument("--config", default=os.environ.get("CONFIG_PATH", CONFIG_PATH_DEFAULT),
                    help=f"运行配置文件路径(默认 {CONFIG_PATH_DEFAULT}; 也可用环境变量 CONFIG_PATH)")
    ap.add_argument("--admin-port", type=int, default=int(os.environ.get("ADMIN_PORT", str(ADMIN_PORT_DEFAULT))),
                    help=f"录音管理页面 HTTP 端口(默认 {ADMIN_PORT_DEFAULT}; 0=关闭)")
    ap.add_argument("--llm-api-base", default=None, help="覆盖配置里的大模型 API Base(仅本次运行)")
    ap.add_argument("--llm-api-key", default=None, help="覆盖配置里的大模型 KEY(仅本次运行)")
    ap.add_argument("--llm-model", default=None, help="覆盖配置里的大模型模型 ID(仅本次运行)")
    ap.add_argument("--transcribe", nargs="+", metavar="WAV",
                    help="只对已有 WAV 补做语音转写(写同名 .md)后退出, 不启动服务器")
    ap.add_argument("--asr-model", default=None, help="覆盖配置里的转写模型(仅本次运行)")
    ap.add_argument("--asr-url", default=None, help="覆盖配置里的转写接口地址(仅本次运行)")
    args = ap.parse_args()

    # 运行配置: config.json(网页可改) 优先, 环境变量作初始默认值。
    cfg = ServerConfig(args.config) if ServerConfig is not None else _EnvCfg()
    if args.asr_model:
        cfg.asr_model = args.asr_model
    if args.asr_url:
        cfg.asr_url = args.asr_url
    if args.llm_api_base:
        cfg.llm_api_base = args.llm_api_base
    if args.llm_api_key:
        cfg.llm_api_key = args.llm_api_key
    if args.llm_model:
        cfg.llm_model = args.llm_model

    if args.transcribe:
        if not cfg.asr_key:
            print("[asr] 未配置转写 KEY(网页配置 / SILICONFLOW_API_KEY), 无法转写", flush=True)
            return 2
        return transcribe_existing(args.transcribe, cfg.asr_key, cfg.asr_model, cfg.asr_url)
    srv = Server(args.host, args.port, Path(args.out), cfg)
    if cfg.asr_key:
        print(f"[asr] 自动转写已启用: {cfg.asr_model} ({cfg.asr_url})", flush=True)
    else:
        print("[asr] 未配置转写 KEY, 跳过语音转文字(可在管理页“配置”里填写)", flush=True)
    if args.admin_port > 0 and start_admin_server is not None:
        try:
            start_admin_server(Path(args.out), args.admin_port, cfg)
        except Exception as e:  # noqa: BLE001 - 管理页面失败不影响 WS 录音接收
            print(f"[admin] 管理页面启动失败: {e}", flush=True)
    srv.serve_forever()
    return 0


if __name__ == "__main__":
    sys.exit(main())
