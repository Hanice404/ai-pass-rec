#!/usr/bin/env python3
"""AI Passport 录音管理后台(纯标准库 HTTP, 默认 8766 端口)。

功能:
  - 网页管理界面 GET / : 查看/播放/下载/上传/编辑/重命名/删除 录音文件(.wav/.md),
    以及“一键提炼”把某个转写 md 交给大模型生成 <base>.summary.md。
  - 文件 API:
      GET  /api/files              列表(按 base 分组由前端完成)
      GET  /api/read?name=x.md     读取文本(md/summary.md)
      GET  /api/file?name=x.wav    下载/播放(加 &dl=1 以附件下载)
      POST /api/save               {"name":"x.md","content":"..."} 保存 md(编辑转写/提炼稿)
      POST /api/upload?name=x.wav  请求体=文件字节, 上传 wav/md(覆盖同名)
      POST /api/delete             {"names":["a.wav","a.md"]} 删除
      POST /api/rename             {"from":"a.md","to":"b.md"} 重命名(同扩展名)
      POST /api/summarize          {"base":"20261216_224409"} 调 LLM 提炼 -> <base>.summary.md
  - 运行配置(管理页“配置”面板, 也可直接编辑 JSON):
      GET  /api/config             读取当前配置(密钥只回显掩码/是否已配置)
      POST /api/config             保存转写 KEY/模型 与 大模型 base/KEY/模型, 立即生效
      POST /api/config/test        {"target":"asr"|"llm"} 测试转写 KEY / 大模型连通性
      数据存 CONFIG_PATH(默认 /data/config/config.json, 权限 600); 环境变量
      SILICONFLOW_API_KEY / ASR_URL / ASR_MODEL / LLM_API_BASE / LLM_API_KEY /
      LLM_MODEL 是初始默认值, JSON 里的值优先。
  - 大模型(OpenAI 兼容 /chat/completions):
      base/key/model 来自运行配置; 未配置 LLM KEY 时 summarize 会报错。

可单独运行: python recorder_admin.py --out recordings --port 8766
由 recorder_server.py 在进程内以线程方式启动(见 start_admin_server)。
"""
from __future__ import annotations

import argparse
import json
import os
import re
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

ADMIN_PORT_DEFAULT = 8766
LLM_BASE_DEFAULT = "https://api.siliconflow.cn/v1"
LLM_MODEL_DEFAULT = "Qwen/Qwen3.5-9B"
LLM_TIMEOUT = 300.0
LLM_ATTEMPTS = 3          # 偶发 DNS/网络抖动时自动重试
LLM_RETRY_DELAY = 2.0
MAX_UPLOAD_BYTES = 300 * 1024 * 1024      # 上传上限 300 MB
MAX_MD_BYTES = 8 * 1024 * 1024            # 保存 md 上限 8 MB

# ---- 运行配置(网页可改, 落盘 JSON; 环境变量作默认值) ----
CONFIG_PATH_DEFAULT = "/data/config/config.json"
ASR_URL_DEFAULT = "https://api.siliconflow.cn/v1/audio/transcriptions"
ASR_MODEL_DEFAULT = "FunAudioLLM/SenseVoiceSmall"
CONFIG_KEYS = ("asr_url", "asr_model", "asr_key",
               "llm_api_base", "llm_model", "llm_api_key")
CONFIG_BOOL_KEYS = ("auto_asr", "auto_summarize")


def _mask_secret(value: str) -> str:
    """已配置的密钥只回显末 4 位, 避免在网页/日志里泄露明文。"""
    v = (value or "").strip()
    if not v:
        return ""
    if len(v) <= 4:
        return "****"
    return "****" + v[-4:]


class ServerConfig:
    """服务端运行配置: 转写(ASR) 的地址/模型/KEY + 一键提炼大模型的 base/模型/KEY。

    - 初始默认值来自环境变量(SILICONFLOW_API_KEY / ASR_URL / ASR_MODEL /
      LLM_API_BASE / LLM_API_KEY / LLM_MODEL);
    - 若 CONFIG_PATH(默认 /data/config/config.json)存在, 其中的值覆盖环境变量;
    - 管理页面保存后写回该 JSON(权限 600)并立即生效(下一次转写/提炼即用新值);
    - 开关: auto_asr(自动转写, 默认开; 关=只存 WAV 不自动生成 .md)、
      auto_summarize(自动提炼, 默认关; 开=转写完成后自动生成 .summary.md)。
    """
    def __init__(self, path: str | os.PathLike | None = None):
        self.path = Path(path or os.environ.get("CONFIG_PATH", CONFIG_PATH_DEFAULT))
        self.asr_url = (os.environ.get("ASR_URL", "").strip() or ASR_URL_DEFAULT)
        self.asr_model = (os.environ.get("ASR_MODEL", "").strip() or ASR_MODEL_DEFAULT)
        self.asr_key = os.environ.get("SILICONFLOW_API_KEY", "").strip()
        self.llm_api_base = (os.environ.get("LLM_API_BASE", "").strip() or LLM_BASE_DEFAULT)
        self.llm_model = (os.environ.get("LLM_MODEL", "").strip() or LLM_MODEL_DEFAULT)
        self.llm_api_key = os.environ.get("LLM_API_KEY", "").strip()

        def _env_flag(name: str, default: bool) -> bool:
            v = os.environ.get(name, "").strip().lower()
            if v in ("1", "true", "yes", "on"):
                return True
            if v in ("0", "false", "no", "off"):
                return False
            return default

        self.auto_asr = _env_flag("AUTO_ASR", True)
        self.auto_summarize = _env_flag("AUTO_SUMMARIZE", False)
        self.load()

    def load(self) -> None:
        try:
            data = json.loads(self.path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return
        if not isinstance(data, dict):
            return
        for key in CONFIG_KEYS:
            if key in data and isinstance(data[key], str):
                setattr(self, key, data[key].strip())
        for key in CONFIG_BOOL_KEYS:
            if key in data and isinstance(data[key], bool):
                setattr(self, key, data[key])
        if not self.asr_url:
            self.asr_url = ASR_URL_DEFAULT
        if not self.asr_model:
            self.asr_model = ASR_MODEL_DEFAULT
        if not self.llm_api_base:
            self.llm_api_base = LLM_BASE_DEFAULT
        if not self.llm_model:
            self.llm_model = LLM_MODEL_DEFAULT

    def save(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        data = {key: getattr(self, key) for key in (CONFIG_KEYS + CONFIG_BOOL_KEYS)}
        tmp = self.path.with_name(self.path.name + ".tmp")
        tmp.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        try:
            os.chmod(tmp, 0o600)
        except OSError:
            pass
        tmp.replace(self.path)
        try:
            os.chmod(self.path, 0o600)
        except OSError:
            pass

    def public(self) -> dict:
        """给网页的配置视图: 密钥只回显掩码与是否已配置。"""
        return {
            "config_path": str(self.path),
            "asr_url": self.asr_url,
            "asr_model": self.asr_model,
            "asr_key_set": bool(self.asr_key),
            "asr_key_masked": _mask_secret(self.asr_key),
            "llm_api_base": self.llm_api_base,
            "llm_model": self.llm_model,
            "llm_api_key_set": bool(self.llm_api_key),
            "llm_api_key_masked": _mask_secret(self.llm_api_key),
            "auto_asr": bool(self.auto_asr),
            "auto_summarize": bool(self.auto_summarize),
        }

    @staticmethod
    def _check_url(name: str, value: str) -> str:
        v = (value or "").strip()
        if not v or len(v) > 256 or not (v.startswith("http://") or v.startswith("https://")):
            raise ValueError(f"{name} 需以 http:// 或 https:// 开头且长度 ≤256")
        return v

    @staticmethod
    def _check_model(name: str, value: str) -> str:
        v = (value or "").strip()
        if not v or len(v) > 128:
            raise ValueError(f"{name} 不能为空且长度 ≤128")
        return v

    @staticmethod
    def _check_key(name: str, value: str) -> str:
        v = (value or "").strip()
        if len(v) > 512:
            raise ValueError(f"{name} 过长(>512)")
        return v

    def update_from_payload(self, payload: dict) -> None:
        """按网页表单更新(只改出现的字段; 传空密钥=保持不变, clear_*_key=true 才清空)。"""
        if "asr_url" in payload and isinstance(payload["asr_url"], str):
            self.asr_url = self._check_url("转写接口地址", payload["asr_url"])
        if "asr_model" in payload and isinstance(payload["asr_model"], str):
            self.asr_model = self._check_model("转写模型", payload["asr_model"])
        if payload.get("clear_asr_key") is True:
            self.asr_key = ""
        elif isinstance(payload.get("asr_key"), str) and payload["asr_key"].strip():
            self.asr_key = self._check_key("转写 KEY", payload["asr_key"])
        if "llm_api_base" in payload and isinstance(payload["llm_api_base"], str):
            self.llm_api_base = self._check_url("大模型 API Base", payload["llm_api_base"])
        if "llm_model" in payload and isinstance(payload["llm_model"], str):
            self.llm_model = self._check_model("大模型模型 ID", payload["llm_model"])
        if payload.get("clear_llm_key") is True:
            self.llm_api_key = ""
        elif isinstance(payload.get("llm_api_key"), str) and payload["llm_api_key"].strip():
            self.llm_api_key = self._check_key("大模型 KEY", payload["llm_api_key"])
        for key, label in (("auto_asr", "自动转写"), ("auto_summarize", "自动提炼")):
            if key in payload:
                if not isinstance(payload[key], bool):
                    raise ValueError(f"{label} 开关需为 true/false")
                setattr(self, key, payload[key])

_NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9_.-]{0,119}$")
_BASE_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9_.-]{0,110}$")

SUMMARY_SUFFIX = ".summary.md"


# ---------------------------------------------------------------------------
# 文件名与文件操作辅助
# ---------------------------------------------------------------------------
def safe_name(name: str) -> str | None:
    """只允许 recordings 目录内的 .wav/.md 普通文件名(无路径分隔符、无 ..)。"""
    if not isinstance(name, str) or len(name) > 128:
        return None
    if not _NAME_RE.match(name) or ".." in name:
        return None
    if not (name.endswith(".wav") or name.endswith(".md")):
        return None
    return name


def safe_base(base: str) -> str | None:
    if not isinstance(base, str) or not _BASE_RE.match(base) or ".." in base:
        return None
    return base


def kind_of(name: str) -> str:
    if name.endswith(SUMMARY_SUFFIX):
        return "summary"
    if name.endswith(".md"):
        return "md"
    if name.endswith(".wav"):
        return "wav"
    return "other"


def base_of(name: str) -> str:
    if name.endswith(SUMMARY_SUFFIX):
        return name[: -len(SUMMARY_SUFFIX)]
    if name.endswith(".md"):
        return name[:-3]
    if name.endswith(".wav"):
        return name[:-4]
    return name


def suffix_of(name: str) -> str:
    """同一 base 内的后缀: .wav / .md / .summary.md。"""
    if name.endswith(SUMMARY_SUFFIX):
        return SUMMARY_SUFFIX
    if name.endswith(".md"):
        return ".md"
    if name.endswith(".wav"):
        return ".wav"
    return ""


def list_recordings(out_dir: Path) -> list[dict]:
    files = []
    try:
        entries = sorted(out_dir.iterdir(), key=lambda p: p.name)
    except OSError:
        return files
    for p in entries:
        if not p.is_file():
            continue
        name = p.name
        if safe_name(name) is None:
            continue
        st = p.stat()
        files.append({
            "name": name,
            "size": st.st_size,
            "mtime": int(st.st_mtime),
            "kind": kind_of(name),
            "base": base_of(name),
        })
    return files


def _read_text(path: Path) -> str:
    data = path.read_bytes()
    return data.decode("utf-8", "replace")


def _write_atomic(path: Path, data: bytes) -> None:
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_bytes(data)
    tmp.replace(path)


def wav_duration_s(size: int) -> float:
    """16 kHz/16-bit/单声道 WAV(44 字节头)的时长(秒)。"""
    return max(0.0, (size - 44) / 32000.0)


# ---------------------------------------------------------------------------
# 大模型提炼
# ---------------------------------------------------------------------------
SUMMARY_SYSTEM_PROMPT = """你是一名专业的录音整理助手。用户会给你一段录音的转写文本(可能有错别字、同音字、缺少标点)。请提炼并输出一份结构化 Markdown 纪要, 使用以下二级标题(按此顺序, 没有内容也要保留标题):
## 摘要
## 主要内容
## 待办事项
## 关键信息
## 疑问与风险

要求:
- 只输出 Markdown 正文, 不要用代码块围栏, 不要输出额外解释;
- 不要编造原文没有的信息, 不确定的地方标注"(原文未明确)";
- "待办事项" 用 "- [ ] 事项 (负责人/时间; 原文未提及则写 未提及)" 形式; 没有待办就写 "无明确待办";
- 主要保留关键数字、人名、时间、结论与决定。"""


def llm_summarize(md_text: str, base: str, api_base: str, api_key: str,
                  model: str, timeout: float = LLM_TIMEOUT) -> str:
    """调用 OpenAI 兼容 /chat/completions, 返回提炼后的 Markdown 文本。"""
    url = api_base.rstrip("/") + "/chat/completions"
    payload = {
        "model": model,
        "messages": [
            {"role": "system", "content": SUMMARY_SYSTEM_PROMPT},
            {"role": "user", "content": f"录音文件: {base}\n\n以下是转写文本:\n\n{md_text}"},
        ],
        "temperature": 0.3,
        "stream": False,
    }
    req = urllib.request.Request(
        url, data=json.dumps(payload, ensure_ascii=False).encode("utf-8"), method="POST",
        headers={
            "Authorization": "Bearer " + api_key,
            "Content-Type": "application/json",
            "Accept": "application/json",
        },
    )
    raw = b""
    for attempt in range(1, LLM_ATTEMPTS + 1):
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                raw = resp.read()
            break
        except urllib.error.HTTPError as e:
            detail = ""
            try:
                detail = e.read().decode("utf-8", "replace")[:400]
            except OSError:
                pass
            if e.code in (429, 500, 502, 503, 504) and attempt < LLM_ATTEMPTS:
                time.sleep(LLM_RETRY_DELAY)
                continue
            raise RuntimeError(f"LLM HTTP {e.code}: {detail}") from None
        except (urllib.error.URLError, OSError) as e:
            reason = getattr(e, "reason", None) or e
            if attempt < LLM_ATTEMPTS:
                # 容器 DNS 偶发 EAI_AGAIN("Try again")/连接抖动: 等 2 s 重试
                time.sleep(LLM_RETRY_DELAY)
                continue
            raise RuntimeError(f"LLM 请求失败: {reason}") from None
    try:
        j = json.loads(raw.decode("utf-8", "replace"))
        content = j["choices"][0]["message"]["content"]
    except (ValueError, KeyError, IndexError, TypeError):
        raise RuntimeError(f"LLM 响应无法解析: {raw[:200]!r}") from None
    if not isinstance(content, str) or not content.strip():
        raise RuntimeError("LLM 返回空内容")
    return content.strip()


def build_summary_markdown(base: str, source_md: str, llm_text: str, model: str) -> str:
    lines = [
        f"# {base} · 提炼",
        "",
        f"> 来源：{source_md} · 模型：{model} · 生成时间：{time.strftime('%Y-%m-%d %H:%M:%S')}",
        "",
        llm_text.strip(),
        "",
    ]
    return "\n".join(lines)


def auto_summarize_md(md_path: Path, cfg) -> tuple[Path, str]:
    """提炼一份转写 md → 写 <base>.summary.md; 返回 (输出路径, 内容)。失败抛异常。

    管理页“一键提炼”和后台“自动提炼”(转写完成后)共用。
    """
    base = base_of(md_path.name)
    md_text = _read_text(md_path)
    llm_text = llm_summarize(md_text, base, cfg.llm_api_base, cfg.llm_api_key, cfg.llm_model)
    out = md_path.with_name(base + SUMMARY_SUFFIX)
    final = build_summary_markdown(base, md_path.name, llm_text, cfg.llm_model)
    _write_atomic(out, final.encode("utf-8"))
    return out, final


def llm_probe(api_base: str, api_key: str, model: str, timeout: float = 20.0) -> tuple[bool, str, int]:
    """轻量测试大模型: 发一条极短 chat 请求; 返回 (ok, detail, ms)。"""
    if not api_key:
        return False, "未配置大模型 KEY", 0
    url = api_base.rstrip("/") + "/chat/completions"
    payload = {
        "model": model,
        "messages": [{"role": "user", "content": "只回复两个字:OK"}],
        "max_tokens": 32,
        "stream": False,
    }
    req = urllib.request.Request(
        url, data=json.dumps(payload).encode("utf-8"), method="POST",
        headers={"Authorization": "Bearer " + api_key, "Content-Type": "application/json"},
    )
    t0 = time.time()
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            raw = resp.read()
        j = json.loads(raw.decode("utf-8", "replace"))
        content = j["choices"][0]["message"]["content"]
        return True, f"模型 {model} 响应正常: {str(content)[:40]!r}", int((time.time() - t0) * 1000)
    except urllib.error.HTTPError as e:
        try:
            detail = e.read().decode("utf-8", "replace")[:300]
        except OSError:
            detail = ""
        return False, f"HTTP {e.code}: {detail}", int((time.time() - t0) * 1000)
    except Exception as e:  # noqa: BLE001
        return False, f"请求失败: {e}", int((time.time() - t0) * 1000)


def asr_probe(asr_url: str, api_key: str, timeout: float = 20.0) -> tuple[bool, str, int]:
    """用转写 KEY 访问其 /models 接口校验 KEY 是否有效(不消耗音频转写额度)。"""
    if not api_key:
        return False, "未配置转写 KEY", 0
    base = asr_url.strip()
    if "/audio/" in base:
        base = base.split("/audio/", 1)[0]
    elif not base.endswith("/v1"):
        return False, "无法从转写接口地址推导 /models 校验地址(需形如 https://host/v1/audio/...) ", 0
    url = base.rstrip("/") + "/models"
    req = urllib.request.Request(url, headers={"Authorization": "Bearer " + api_key,
                                               "Accept": "application/json"})
    t0 = time.time()
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            resp.read()
        return True, f"转写 KEY 有效（{base}/models → 200）", int((time.time() - t0) * 1000)
    except urllib.error.HTTPError as e:
        try:
            detail = e.read().decode("utf-8", "replace")[:300]
        except OSError:
            detail = ""
        return False, f"KEY 校验失败 HTTP {e.code}: {detail}", int((time.time() - t0) * 1000)
    except Exception as e:  # noqa: BLE001
        return False, f"请求失败: {e}", int((time.time() - t0) * 1000)


# ---------------------------------------------------------------------------
# 管理页面(单页, 内嵌)
# ---------------------------------------------------------------------------
ADMIN_HTML = r"""<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>AI Pass REC · 录音管理</title>
<script>
(function () {
  var KEY = 'ap_theme_pref';
  var mq = window.matchMedia ? window.matchMedia('(prefers-color-scheme: light)') : null;
  function effective(pref) {
    if (pref === 'light') return 'light';
    if (pref === 'dark') return 'dark';
    return (mq && mq.matches) ? 'light' : 'dark';
  }
  function apply() {
    var pref = 'auto';
    try { pref = localStorage.getItem(KEY) || 'auto'; } catch (e) {}
    if (pref !== 'auto' && pref !== 'dark' && pref !== 'light') pref = 'auto';
    document.documentElement.setAttribute('data-theme', effective(pref));
    document.documentElement.setAttribute('data-theme-pref', pref);
    return pref;
  }
  window.__apApplyTheme = apply;
  apply();
  if (mq) {
    var onChange = function () { apply(); if (window.syncThemeSeg) window.syncThemeSeg(); };
    if (mq.addEventListener) mq.addEventListener('change', onChange);
    else if (mq.addListener) mq.addListener(onChange);
  }
})();
</script>
<style>
  :root { color-scheme: dark; --bg: #0a0c11; --panel: #12151d; --line: rgba(255,255,255,.08);
          --txt: #e8ebf1; --sub: #9aa4b2; --dim: #6f7b8a; --blue: #58a6ff; --blue-deep: #2f81f7;
          --teal: #7fd8d0; --green: #9be28f; --red: #ff8a80; }
  * { box-sizing: border-box; }
  html, body { min-height: 100%; }
  body { margin: 0; color: var(--txt); font-size: 14px; line-height: 1.5;
         font-family: "Inter", "Segoe UI", "PingFang SC", "Microsoft YaHei", system-ui, sans-serif;
         background:
           radial-gradient(1100px 520px at 12% -12%, rgba(47,129,247,.16), transparent 62%),
           radial-gradient(900px 480px at 92% -8%, rgba(127,216,208,.08), transparent 58%),
           radial-gradient(700px 420px at 50% 110%, rgba(155,226,143,.05), transparent 60%),
           var(--bg);
         background-attachment: fixed; }
  ::selection { background: rgba(47,129,247,.35); }
  ::-webkit-scrollbar { width: 10px; height: 10px; }
  ::-webkit-scrollbar-thumb { background: #2a3040; border-radius: 8px; border: 2px solid transparent; background-clip: padding-box; }
  ::-webkit-scrollbar-thumb:hover { background: #3a4358; background-clip: padding-box; }
  .ic { width: 16px; height: 16px; flex: 0 0 auto; display: block; }

  header { position: sticky; top: 0; z-index: 8; padding: 0;
           background: rgba(11,13,19,.80); backdrop-filter: blur(14px); -webkit-backdrop-filter: blur(14px);
           border-bottom: 1px solid var(--line); }
  .header-inner { max-width: 1120px; margin: 0 auto; padding: 12px 20px; width: 100%;
                  display: flex; align-items: center; gap: 10px; flex-wrap: nowrap; }
  .brand { display: inline-flex; align-items: center; gap: 9px; font-weight: 700; font-size: 16px;
           letter-spacing: .3px; margin-right: 8px; white-space: nowrap; flex: 0 0 auto; }
  .brand::before { content: ''; width: 9px; height: 9px; border-radius: 50%; background: var(--blue-deep);
                   box-shadow: 0 0 14px rgba(47,129,247,.9), 0 0 3px rgba(255,255,255,.6) inset; }
  .brand .sub { color: var(--sub); font-weight: 500; font-size: 13px; }
  .grow { flex: 1; }

  button, .btn { background: rgba(255,255,255,.045); color: var(--txt); border: 1px solid rgba(255,255,255,.11);
                 border-radius: 10px; padding: 8px 13px; cursor: pointer; font-size: 13px; font-weight: 500;
                 text-decoration: none; display: inline-flex; align-items: center; justify-content: center; gap: 6px;
                 transition: background .15s, border-color .15s, color .15s, transform .12s, box-shadow .15s;
                 white-space: nowrap; flex: 0 0 auto; }
  button:hover, .btn:hover { background: rgba(255,255,255,.095); border-color: rgba(255,255,255,.2); }
  button:active { transform: translateY(1px); }
  button:disabled { opacity: .5; cursor: default; transform: none; }
  button.primary { background: linear-gradient(135deg, #3b8bff, #1f6feb); border-color: #4a93ff; color: #fff;
                   box-shadow: 0 4px 14px rgba(47,129,247,.32); }
  button.primary:hover { background: linear-gradient(135deg, #4f98ff, #2b7bf3); border-color: #6aa9ff; }
  button.danger { color: var(--red); border-color: rgba(255,107,97,.32); background: rgba(255,107,97,.055); }
  button.danger:hover { background: rgba(255,107,97,.15); border-color: rgba(255,107,97,.5); }

  input[type=text], input[type=password], #search, textarea {
      background: rgba(255,255,255,.04); color: var(--txt); border: 1px solid rgba(255,255,255,.11);
      border-radius: 10px; padding: 8px 11px; font-size: 13px; transition: border-color .15s, box-shadow .15s; }
  input[type=text]:focus, input[type=password]:focus, #search:focus, textarea:focus {
      outline: none; border-color: rgba(88,166,255,.75); box-shadow: 0 0 0 3px rgba(47,129,247,.18); }
  input[type=checkbox] { accent-color: var(--blue-deep); }
  #search { width: 210px; flex: 0 1 auto; min-width: 90px; }

  .banner { color: var(--sub); background: rgba(255,255,255,.022);
            border-bottom: 1px solid var(--line); font-size: 12.5px; }
  .banner-inner { max-width: 1120px; margin: 0 auto; padding: 9px 20px; display: flex; align-items: center; gap: 10px; }
  .banner-text { flex: 1 1 auto; min-width: 0; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .theme-seg { display: inline-flex; align-items: center; gap: 2px; padding: 2px; border-radius: 10px; flex: 0 0 auto;
               background: rgba(255,255,255,.05); border: 1px solid var(--line); }
  .theme-seg button { width: 28px; height: 24px; padding: 0; border-radius: 8px; border: 1px solid transparent;
                      background: transparent; color: var(--sub); box-shadow: none; min-height: 0; display: inline-flex;
                      align-items: center; justify-content: center; }
  .theme-seg button .ic { width: 14px; height: 14px; }
  .theme-seg button:hover { background: rgba(255,255,255,.07); border-color: transparent; color: var(--txt); }
  .theme-seg button.active { background: rgba(47,129,247,.22); color: #cfe3ff; border-color: rgba(88,166,255,.42); }
  .banner b { color: #dfe4ec; font-weight: 600; }

  main { padding: 18px 20px 70px; display: flex; flex-direction: column; gap: 12px; max-width: 1120px; margin: 0 auto; }

  .card { position: relative; overflow: hidden; border-radius: 16px; padding: 16px 18px;
          background: linear-gradient(180deg, rgba(24,28,38,.96), rgba(15,18,25,.97));
          border: 1px solid var(--line); box-shadow: 0 10px 30px rgba(0,0,0,.35), 0 1px 0 rgba(255,255,255,.04) inset;
          transition: border-color .18s, box-shadow .18s; }
  .card::before { content: ''; position: absolute; left: 0; right: 0; top: 0; height: 2px; opacity: .6;
                  background: linear-gradient(90deg, var(--blue-deep), rgba(127,216,208,.75) 45%, transparent 85%); }
  .card:hover { border-color: rgba(88,166,255,.32); box-shadow: 0 14px 38px rgba(0,0,0,.45), 0 0 0 1px rgba(88,166,255,.08); }
  .card-head { display: flex; align-items: center; gap: 10px; margin-bottom: 10px; }
  .card h3 { flex: 1 1 auto; min-width: 0; margin: 0; font-size: 16px; font-weight: 650; letter-spacing: .2px;
             display: flex; align-items: center; gap: 8px; flex-wrap: nowrap; }
  .card h3 .tname { color: #f2f5fa; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; min-width: 0; }
  .card h3 .dur { flex: 0 0 auto; color: #9ec7ff; font-weight: 600; font-size: 12px; padding: 2px 9px; border-radius: 999px;
                  background: rgba(88,166,255,.12); border: 1px solid rgba(88,166,255,.22);
                  font-variant-numeric: tabular-nums; letter-spacing: .3px; }
  .iconbtn { display: inline-flex; align-items: center; justify-content: center; width: 28px; height: 28px; padding: 0;
             border-radius: 8px; border: 1px solid transparent; background: transparent; color: var(--dim);
             cursor: pointer; flex: 0 0 auto; transition: background .15s, border-color .15s, color .15s; }
  .iconbtn .ic { width: 15px; height: 15px; }
  .iconbtn:hover { color: #fff; border-color: var(--line); background: rgba(255,255,255,.07); }
  .iconbtn.danger { color: #ff9a92; }
  .iconbtn.danger:hover { color: #fff; background: rgba(255,107,97,.18); border-color: rgba(255,107,97,.45); }
  a.iconbtn { text-decoration: none; }

  .files { display: flex; flex-direction: column; gap: 6px; color: var(--sub); font-size: 12.5px; margin: 0 0 2px; }
  .frow { display: flex; align-items: center; gap: 9px; padding: 6px 8px 6px 10px; border-radius: 10px; min-width: 0;
          background: rgba(255,255,255,.028); border: 1px solid rgba(255,255,255,.05);
          transition: background .15s, border-color .15s; }
  .frow:hover { background: rgba(255,255,255,.055); border-color: rgba(255,255,255,.1); }
  .frow .nm { color: #e6e9ef; font-weight: 500; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; min-width: 0; }
  .frow .fmeta { color: var(--dim); font-size: 12px; margin-left: auto; white-space: nowrap; font-variant-numeric: tabular-nums; flex: 0 0 auto; }
  .frow .flinks { display: inline-flex; align-items: center; gap: 4px; flex: 0 0 auto; }
  .ftag { display: inline-block; font-size: 11px; line-height: 16px; padding: 0 6px; border-radius: 6px;
          border: 1px solid #3a4250; font-weight: 600; white-space: nowrap; flex: 0 0 auto; letter-spacing: .5px; }
  .ftag.wav { color: #8fb8ff; border-color: rgba(88,166,255,.4); background: rgba(47,129,247,.14); }
  .ftag.md { color: #7fd8d0; border-color: rgba(127,216,208,.38); background: rgba(127,216,208,.1); }
  .ftag.sum { color: #9be28f; border-color: rgba(155,226,143,.4); background: rgba(155,226,143,.1); }

  .card audio { width: 100%; height: 36px; margin: 12px 0 2px; display: block; accent-color: var(--blue-deep); border-radius: 10px; }

  .card-actions { display: flex; flex-wrap: nowrap; gap: 7px; flex: 0 0 auto; align-items: center; }
  .card-actions button { white-space: nowrap; padding: 8px 12px; border-radius: 10px; font-size: 13px; }
  .card-actions .ic { width: 15px; height: 15px; }

  .empty { color: var(--sub); padding: 56px 0; text-align: center; font-size: 13.5px; }

  .overlay { position: fixed; inset: 0; z-index: 20; display: flex; align-items: center; justify-content: center;
             padding: 18px; background: rgba(5,7,11,.68); backdrop-filter: blur(7px); -webkit-backdrop-filter: blur(7px); }
  .overlay.hidden { display: none; }
  .dialog { width: min(920px, 100%); height: min(84vh, 780px); display: flex; flex-direction: column; overflow: hidden;
            background: linear-gradient(180deg, #161a23, #10131a); border: 1px solid rgba(255,255,255,.1);
            border-radius: 18px; box-shadow: 0 28px 80px rgba(0,0,0,.6); }
  .dhead, .dfoot { display: flex; align-items: center; gap: 8px; padding: 12px 16px; background: rgba(255,255,255,.03); }
  .dhead { border-bottom: 1px solid var(--line); }
  .dfoot { border-top: 1px solid var(--line); }
  #edTitle { font-weight: 600; flex: 1; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  #edText { flex: 1; width: 100%; background: #0b0e14; color: var(--txt); border: 0; outline: none; resize: none;
            padding: 16px; font: 13.5px/1.7 ui-monospace, SFMono-Regular, Consolas, "Microsoft YaHei", monospace;
            white-space: pre-wrap; }
  .muted { color: var(--sub); font-size: 12.5px; }

  #toast { position: fixed; left: 50%; bottom: 28px; transform: translateX(-50%); background: rgba(28,33,44,.96);
           border: 1px solid rgba(255,255,255,.14); border-radius: 12px; padding: 10px 16px; color: var(--txt);
           opacity: 0; transition: opacity .2s, transform .2s; pointer-events: none; z-index: 40; max-width: 86vw;
           box-shadow: 0 12px 36px rgba(0,0,0,.5); backdrop-filter: blur(8px); }
  #toast.on { opacity: 1; }

  .hidden { display: none !important; }
  .badge { font-size: 11.5px; padding: 1px 6px; border-radius: 6px; background: #1c2433; color: #8fb8ff; border: 1px solid #27354f; }
  .badge.wav { background: #1c2433; color: #8fb8ff; border-color: #27354f; }
  .badge.md { background: #16262a; color: #7fd8d0; border-color: #25383c; }
  .badge.sum { background: #1e2a20; color: #9be28f; border-color: #2c3f2c; }

  .cfg-dialog { width: min(700px, 100%); height: auto; max-height: 88vh; }
  .cfg-body { padding: 14px 16px 16px; overflow: auto; }
  .cfg-section { border: 1px solid var(--line); border-left: 3px solid var(--blue-deep); border-radius: 12px;
                 padding: 12px 14px 14px; background: rgba(255,255,255,.028); }
  .cfg-section + .cfg-section { margin-top: 12px; }
  .cfg-sec-title { font-size: 14px; font-weight: 700; color: var(--blue); margin-bottom: 9px; display: flex;
                   align-items: center; gap: 6px; flex-wrap: wrap; }
  .cfg-sec-title .muted { font-weight: 400; font-size: 11.5px; color: var(--dim); }
  .cfg-grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(210px, 1fr)); gap: 10px 14px; }
  .cfg-grid label { display: block; font-size: 12.5px; color: var(--sub); margin-bottom: 5px; }
  .cfg-grid label .muted { color: var(--dim); font-size: 11.5px; }
  .cfg-grid input[type=text], .cfg-grid input[type=password] { width: 100%; }
  .cfg-actions { display: flex; flex-wrap: wrap; gap: 9px; align-items: center; margin-top: 12px; }
  .cfg-actions label { display: flex; align-items: center; gap: 5px; color: var(--sub); font-size: 12.5px; cursor: pointer; }
  .cfg-switch { display: inline-flex; align-items: center; gap: 9px; margin-top: 11px; padding: 8px 10px; border-radius: 10px;
                background: rgba(255,255,255,.025); border: 1px solid rgba(255,255,255,.07); cursor: pointer;
                user-select: none; max-width: 100%; }
  .cfg-switch input { position: absolute; opacity: 0; width: 0; height: 0; }
  .cfg-switch .track { position: relative; width: 38px; height: 22px; border-radius: 999px; background: rgba(255,255,255,.14);
                       border: 1px solid rgba(255,255,255,.18); transition: background .15s, border-color .15s; flex: 0 0 auto; }
  .cfg-switch .track::after { content: ''; position: absolute; top: 2px; left: 2px; width: 16px; height: 16px; border-radius: 50%;
                              background: #c9cfda; transition: transform .15s, background .15s; }
  .cfg-switch input:checked + .track { background: rgba(47,129,247,.65); border-color: rgba(88,166,255,.8); }
  .cfg-switch input:checked + .track::after { transform: translateX(16px); background: #fff; }
  .cfg-switch .sw-txt { font-size: 13px; font-weight: 600; color: #e6e9ef; }
  .cfg-switch .sw-desc { font-size: 12px; color: var(--dim); }
  .cfg-res { margin-top: 10px; font-size: 12.5px; min-height: 18px; color: var(--sub); word-break: break-all; }
  .cfg-note { color: var(--sub); font-size: 12px; margin-top: 10px; line-height: 1.7; border-top: 1px solid var(--line); padding-top: 9px; }

  /* ---------- 移动版(≤640px): 不折行, 按钮用纯 SVG 图标 ---------- */
  @media (max-width: 640px) {
    header { padding: 0; }
    .header-inner { padding: 10px 12px; gap: 6px; }
    .brand { font-size: 14px; gap: 6px; margin-right: 2px; }
    .brand .sub { display: none; }
    #search { flex: 1 1 60px; width: auto; min-width: 0; padding: 7px 9px; font-size: 12.5px; }
    header button { width: 34px; height: 34px; padding: 0; border-radius: 9px; }
    header button .lbl { display: none; }
    .banner { font-size: 11.5px; }
    .banner-inner { padding: 8px 12px; gap: 6px; }
    .theme-seg button { width: 26px; height: 23px; }
    main { padding: 12px 12px 60px; gap: 10px; }
    .card { padding: 12px 12px 14px; }
    .card-head { flex-wrap: wrap; gap: 6px; margin-bottom: 8px; }
    .card h3 { flex: 1 1 100%; font-size: 15px; gap: 6px; }
    .card-actions { flex: 1 0 100%; justify-content: flex-end; gap: 6px; }
    .card-actions button { width: 36px; height: 36px; padding: 0; border-radius: 10px; }
    .card-actions button .lbl { display: none; }
    .card-actions .ic { width: 17px; height: 17px; }
    .frow { flex-wrap: nowrap; gap: 7px; padding: 6px 6px 6px 8px; }
    .frow .nm { flex: 1 1 auto; }
    .frow .fmeta { display: none; }
    .card audio { height: 34px; margin-top: 8px; }
    .dialog { width: 100%; height: 88vh; border-radius: 14px; }
    .cfg-dialog { height: auto; }
    .cfg-grid { grid-template-columns: 1fr; }
  }

  /* ---------- 配色: 白(浅色) ---------- */
  html[data-theme="light"] { color-scheme: light; --bg: #f4f6fa; --panel: #ffffff;
      --line: rgba(15,23,42,.09); --txt: #0f172a; --sub: #5b6573; --dim: #7c8798;
      --blue: #1d4ed8; --blue-deep: #2563eb; --teal: #0f766e; --green: #15803d; --red: #dc2626; }
  html[data-theme="light"] body {
      background:
        radial-gradient(1200px 540px at 15% -14%, rgba(59,130,246,.09), transparent 62%),
        radial-gradient(900px 460px at 92% -10%, rgba(45,212,191,.07), transparent 58%),
        var(--bg); }
  html[data-theme="light"] ::-webkit-scrollbar-thumb { background: #cdd5e0; background-clip: padding-box; }
  html[data-theme="light"] ::-webkit-scrollbar-thumb:hover { background: #b3bdcc; background-clip: padding-box; }
  html[data-theme="light"] header { background: rgba(255,255,255,.86); border-bottom-color: rgba(15,23,42,.08); }
  html[data-theme="light"] button, html[data-theme="light"] .btn { background: #ffffff; border-color: #dbe2ec; color: #1e293b;
      box-shadow: 0 1px 2px rgba(15,23,42,.04); }
  html[data-theme="light"] button:hover, html[data-theme="light"] .btn:hover { background: #f3f6fb; border-color: #c3ccd9; }
  html[data-theme="light"] button.primary { background: linear-gradient(135deg, #3b82f6, #2563eb); border-color: #2563eb;
      color: #fff; box-shadow: 0 4px 12px rgba(37,99,235,.26); }
  html[data-theme="light"] button.primary:hover { background: linear-gradient(135deg, #4f8ef7, #1d4ed8); }
  html[data-theme="light"] button.danger { color: #dc2626; border-color: #f2c9c6; background: #ffffff;
      box-shadow: 0 1px 2px rgba(15,23,42,.04); }
  html[data-theme="light"] button.danger:hover { background: #fef2f2; border-color: #f0b4ae; }
  html[data-theme="light"] input[type=text], html[data-theme="light"] input[type=password],
  html[data-theme="light"] #search, html[data-theme="light"] textarea { background: #ffffff; border-color: #d8dfe9; color: #0f172a; }
  html[data-theme="light"] input::placeholder { color: #9aa5b4; }
  html[data-theme="light"] .banner { background: #f8f9fc; border-bottom-color: rgba(15,23,42,.07); }
  html[data-theme="light"] .banner b { color: #1e293b; }
  html[data-theme="light"] .theme-seg { background: #eef1f6; border-color: rgba(15,23,42,.08); }
  html[data-theme="light"] .theme-seg button { background: transparent; border-color: transparent; box-shadow: none; color: #6b7686; }
  html[data-theme="light"] .theme-seg button:hover { background: #e4e9f1; border-color: transparent; color: #1e293b; }
  html[data-theme="light"] .theme-seg button.active { background: #2563eb; border-color: #2563eb; color: #ffffff;
      box-shadow: 0 2px 6px rgba(37,99,235,.3); }
  html[data-theme="light"] .card { background: #ffffff; border-color: rgba(15,23,42,.08);
      box-shadow: 0 6px 20px rgba(15,23,42,.06), 0 1px 0 #fff inset; }
  html[data-theme="light"] .card::before { opacity: .5; }
  html[data-theme="light"] .card:hover { border-color: rgba(37,99,235,.28); box-shadow: 0 10px 26px rgba(15,23,42,.10); }
  html[data-theme="light"] .card h3 .tname { color: #0f172a; }
  html[data-theme="light"] .card h3 .dur { color: #1d4ed8; background: #eef4ff; border-color: #cddcfb; }
  html[data-theme="light"] .iconbtn { color: #7c8798; }
  html[data-theme="light"] .iconbtn:hover { color: #0f172a; background: #f1f4f9; border-color: #dbe2ec; }
  html[data-theme="light"] .iconbtn.danger { color: #c2413a; }
  html[data-theme="light"] .iconbtn.danger:hover { color: #b91c1c; background: #fef2f2; border-color: #f2c9c6; }
  html[data-theme="light"] .frow { background: #f8fafc; border-color: #e8edf4; }
  html[data-theme="light"] .frow:hover { background: #f1f5fb; border-color: #dbe3ee; }
  html[data-theme="light"] .frow .nm { color: #1e293b; }
  html[data-theme="light"] .ftag.wav { color: #1d4ed8; border-color: #c7d9ff; background: #eef4ff; }
  html[data-theme="light"] .ftag.md { color: #0f766e; border-color: #b9e5e0; background: #e9f8f6; }
  html[data-theme="light"] .ftag.sum { color: #15803d; border-color: #c0e6c9; background: #edf9ef; }
  html[data-theme="light"] .card audio { accent-color: #2563eb; }
  html[data-theme="light"] .overlay { background: rgba(15,23,42,.32); }
  html[data-theme="light"] .dialog { background: #ffffff; border-color: rgba(15,23,42,.10);
      box-shadow: 0 24px 64px rgba(15,23,42,.22); }
  html[data-theme="light"] .dhead, html[data-theme="light"] .dfoot { background: #f8fafc; }
  html[data-theme="light"] #edText { background: #fbfcfe; color: #0f172a; }
  html[data-theme="light"] #toast { background: #1f2937; border-color: #334155; color: #f8fafc;
      box-shadow: 0 12px 32px rgba(15,23,42,.22); }
  html[data-theme="light"] .cfg-section { background: #f8fafc; border-color: #e6ebf2; border-left-color: #2563eb; }
  html[data-theme="light"] .cfg-sec-title { color: #1d4ed8; }
  html[data-theme="light"] .cfg-switch { background: #ffffff; border-color: #e3e8f0; }
  html[data-theme="light"] .cfg-switch .track { background: #cbd5e1; border-color: #b9c3d1; }
  html[data-theme="light"] .cfg-switch .track::after { background: #ffffff; box-shadow: 0 1px 2px rgba(15,23,42,.2); }
  html[data-theme="light"] .cfg-switch input:checked + .track { background: #2563eb; border-color: #2563eb; }
  html[data-theme="light"] .cfg-switch .sw-txt { color: #1e293b; }
  html[data-theme="light"] .cfg-note { border-top-color: #e6ebf2; }
</style>
</head>
<body>
<header>
  <div class="header-inner">
    <div class="brand">AI Pass REC<span class="sub"> · 录音管理</span></div>
    <input id="search" type="text" placeholder="搜索文件名…" oninput="render()">
    <div class="grow"></div>
    <button title="配置" aria-label="配置" onclick="openCfg()"><svg class="ic" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M4 21v-7M4 10V3M12 21v-9M12 8V3M20 21v-5M20 12V3"/><path d="M1 14h6M9 8h6M17 16h6"/></svg><span class="lbl">配置</span></button>
    <button title="刷新" aria-label="刷新" onclick="reload()"><svg class="ic" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M21 12a9 9 0 1 1-2.64-6.36"/><path d="M21 3v6h-6"/></svg><span class="lbl">刷新</span></button>
    <button class="primary" title="上传 wav / md" aria-label="上传 wav / md" onclick="pickUpload()"><svg class="ic" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M12 16V4"/><path d="M7 9l5-5 5 5"/><path d="M4 20h16"/></svg><span class="lbl">上传 wav / md</span></button>
    <input id="fileInput" type="file" accept=".wav,.md" multiple hidden onchange="onUpload(this.files)">
  </div>
</header>
<div class="banner"><div class="banner-inner">
  <span class="banner-text" id="bannerText">加载中…</span>
  <div class="theme-seg" role="group" aria-label="配色切换">
    <button type="button" data-theme-set="auto" onclick="setThemePref('auto')" title="自动（跟随系统）" aria-label="自动（跟随系统）"><svg class="ic" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><circle cx="12" cy="12" r="9"/><path d="M12 3a9 9 0 0 0 0 18z" fill="currentColor" stroke="none"/></svg></button>
    <button type="button" data-theme-set="dark" onclick="setThemePref('dark')" title="黑色（深色）" aria-label="黑色（深色）"><svg class="ic" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M21 12.8A9 9 0 1 1 11.2 3a7 7 0 0 0 9.8 9.8z"/></svg></button>
    <button type="button" data-theme-set="light" onclick="setThemePref('light')" title="白色（浅色）" aria-label="白色（浅色）"><svg class="ic" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><circle cx="12" cy="12" r="4"/><path d="M12 2v2M12 20v2M4.9 4.9l1.4 1.4M17.7 17.7l1.4 1.4M2 12h2M20 12h2M4.9 19.1l1.4-1.4M17.7 6.3l1.4-1.4"/></svg></button>
  </div>
</div></div>
<main id="list"><div class="empty">加载中…</div></main>

<div class="overlay hidden" id="modal">
  <div class="dialog">
    <div class="dhead"><span id="edTitle"></span><button onclick="closeEditor()">关闭</button></div>
    <textarea id="edText" spellcheck="false"></textarea>
    <div class="dfoot"><span class="muted" id="edHint"></span><span class="grow"></span><button class="primary" id="edSave" onclick="saveEditor()">保存</button></div>
  </div>
</div>
<div class="overlay hidden" id="cfgModal">
  <div class="dialog cfg-dialog">
    <div class="dhead"><span>⚙ 服务端配置</span><span class="muted" id="cfgPath"></span><span class="grow"></span><button onclick="closeCfg()">关闭</button></div>
    <div class="cfg-body">
      <div class="cfg-section">
        <div class="cfg-sec-title">语音转写（ASR）<span class="muted">识别文字 → 同名 .md</span></div>
        <div class="cfg-grid">
          <div><label>转写接口地址（ASR）</label><input id="cfgAsrUrl" type="text" spellcheck="false" autocapitalize="off"></div>
          <div><label>转写模型</label><input id="cfgAsrModel" type="text" spellcheck="false" autocapitalize="off"></div>
          <div><label>转写 KEY <span class="muted" id="cfgAsrKeyState"></span></label><input id="cfgAsrKey" type="password" autocomplete="new-password" placeholder="留空保持不变"></div>
        </div>
        <label class="cfg-switch"><input type="checkbox" id="cfgAutoAsr"><span class="track"></span><span><span class="sw-txt">自动转写</span> <span class="sw-desc">录音结束后自动生成同名 .md（关闭后只保存 WAV）</span></span></label>
        <div class="cfg-actions">
          <button onclick="testCfg('asr')">测试转写 KEY</button>
          <label><input type="checkbox" id="cfgClearAsr"> 清除转写 KEY</label>
        </div>
      </div>
      <div class="cfg-section">
        <div class="cfg-sec-title">大模型（一键提炼）<span class="muted">转写 → .summary.md（摘要/待办等）</span></div>
        <div class="cfg-grid">
          <div><label>大模型 API Base</label><input id="cfgLlmBase" type="text" spellcheck="false" autocapitalize="off"></div>
          <div><label>大模型模型 ID</label><input id="cfgLlmModel" type="text" spellcheck="false" autocapitalize="off"></div>
          <div><label>大模型 KEY <span class="muted" id="cfgLlmKeyState"></span></label><input id="cfgLlmKey" type="password" autocomplete="new-password" placeholder="留空保持不变"></div>
        </div>
        <label class="cfg-switch"><input type="checkbox" id="cfgAutoSum"><span class="track"></span><span><span class="sw-txt">自动提炼</span> <span class="sw-desc">转写完成后自动生成 .summary.md（关闭则手动“一键提炼”）</span></span></label>
        <div class="cfg-actions">
          <button onclick="testCfg('llm')">测试大模型</button>
          <label><input type="checkbox" id="cfgClearLlm"> 清除大模型 KEY</label>
        </div>
      </div>
      <div class="cfg-res" id="cfgRes"></div>
      <div class="cfg-actions">
        <button class="primary" onclick="saveCfgAll()">保存配置</button>
        <button onclick="closeCfg()">关闭</button>
      </div>
      <div class="cfg-note">配置保存在服务端 config/config.json（权限 600，不进仓库）；保存后下一次转写/提炼立即使用新值，容器重启后仍保留。KEY 只回显掩码；留空 = 不修改，勾选“清除”才会清空。</div>
    </div>
  </div>
</div>
<div id="toast"></div>

<script>
let FILES = [];
let LLM = { configured: false, model: "", base: "" };
let currentEdit = "";

function $(id) { return document.getElementById(id); }
function esc(s) { return String(s).replace(/[&<>"']/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c])); }
const SVG_OPEN = '<svg class="ic" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">';
const PENCIL_SVG = SVG_OPEN + '<path d="M12 20h9"/><path d="M16.5 3.5a2.121 2.121 0 0 1 3 3L7 19l-4 1 1-4Z"/></svg>';
const ICON_DOC = SVG_OPEN + '<path d="M14 2H6a2 2 0 0 0-2 2v16a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V8z"/><path d="M14 2v6h6"/><path d="M8 13h8M8 17h5"/></svg>';
const ICON_SPARKLE = SVG_OPEN + '<path d="M12 3l1.9 5.1L19 10l-5.1 1.9L12 17l-1.9-5.1L5 10l5.1-1.9z"/><path d="M19 15l.7 2.3L22 18l-2.3.7L19 21l-.7-2.3L16 18l2.3-.7z"/></svg>';
const ICON_EYE = SVG_OPEN + '<path d="M1 12s4-7 11-7 11 7 11 7-4 7-11 7S1 12 1 12z"/><circle cx="12" cy="12" r="3"/></svg>';
const ICON_TRASH = SVG_OPEN + '<path d="M3 6h18"/><path d="M8 6V4a1 1 0 0 1 1-1h6a1 1 0 0 1 1 1v2"/><path d="M19 6l-1 14a2 2 0 0 1-2 2H8a2 2 0 0 1-2-2L5 6"/><path d="M10 11v6M14 11v6"/></svg>';
const ICON_DOWNLOAD = SVG_OPEN + '<path d="M12 3v12"/><path d="M7 10l5 5 5-5"/><path d="M4 21h16"/></svg>';
function setBtnLabel(btn, text) { const l = btn ? btn.querySelector('.lbl') : null; if (l) l.textContent = text; else if (btn) btn.textContent = text; }
function toast(msg, ms = 2600) { const t = $('toast'); t.textContent = msg; t.classList.add('on'); clearTimeout(toast._t); toast._t = setTimeout(() => t.classList.remove('on'), ms); }
function fmtSize(n) { if (n >= 1048576) return (n / 1048576).toFixed(1) + ' MB'; if (n >= 1024) return (n / 1024).toFixed(1) + ' KB'; return n + ' B'; }
function fmtTime(ts) { const d = new Date(ts * 1000); const p = x => String(x).padStart(2, '0'); return d.getFullYear() + '-' + p(d.getMonth() + 1) + '-' + p(d.getDate()) + ' ' + p(d.getHours()) + ':' + p(d.getMinutes()); }
function fmtDur(s) { const m = Math.floor(s / 60), ss = Math.floor(s % 60); return m + ':' + String(ss).padStart(2, '0'); }
function enc(n) { return encodeURIComponent(n); }
function apiUrl(path, params) { return path + '?' + Object.entries(params).map(([k, v]) => enc(k) + '=' + enc(v)).join('&'); }

async function reload() {
  try {
    const r = await fetch('/api/files', { cache: 'no-store' });
    const j = await r.json();
    if (!j.ok) throw new Error(j.error || '加载失败');
    FILES = j.files || [];
    LLM = j.llm || LLM;
    $('bannerText').innerHTML = '共 <b>' + groups().length + '</b> 组录音记录 · 一键提炼模型：<b>' + esc(LLM.model || '-') + '</b> · ' +
      (LLM.configured ? '已配置' : '<span style="color:#ff8a80">未配置 LLM_API_KEY，无法提炼</span>') +
      ' · 管理端口 <b>8766</b>';
    render();
  } catch (e) { $('bannerText').textContent = '加载失败: ' + e.message; }
}

function groups() {
  const m = new Map();
  for (const f of FILES) {
    if (!m.has(f.base)) m.set(f.base, { base: f.base, wav: null, md: null, summary: null, all: [] });
    const g = m.get(f.base);
    g.all.push(f);
    if (f.kind === 'wav') g.wav = f;
    else if (f.kind === 'md') g.md = f;
    else if (f.kind === 'summary') g.summary = f;
  }
  return [...m.values()].sort((a, b) => b.base.localeCompare(a.base));
}

function render() {
  const q = ($('search').value || '').trim().toLowerCase();
  const gs = groups().filter(g => !q || g.base.toLowerCase().includes(q) || g.all.some(f => f.name.toLowerCase().includes(q)));
  if (!gs.length) { $('list').innerHTML = '<div class="empty">没有文件</div>'; return; }
  const out = [];
  for (const g of gs) {
    const filesHtml = g.all.map(f => {
      const dl = '/api/file?name=' + enc(f.name) + '&dl=1';
      const tagCls = f.kind === 'wav' ? 'wav' : (f.kind === 'summary' ? 'sum' : 'md');
      const tagText = f.kind === 'wav' ? '录音' : (f.kind === 'summary' ? '提炼' : '转写');
      const kname = f.kind === 'wav' ? '录音（WAV）' : (f.kind === 'summary' ? '提炼（总结 md）' : '转写（ASR md）');
      return '<div class="frow"><span class="ftag ' + tagCls + '" title="' + kname + '">' + tagText + '</span>' +
        '<span class="nm">' + esc(f.name) + '</span>' +
        '<span class="fmeta">' + fmtSize(f.size) + ' · ' + fmtTime(f.mtime) + '</span>' +
        '<span class="flinks">' +
        '<a class="iconbtn" title="下载" aria-label="下载" href="' + dl + '">' + ICON_DOWNLOAD + '</a>' +
        '<button class="iconbtn danger" title="删除文件" aria-label="删除文件" onclick="delFile(\'' + esc(f.name) + '\')">' + ICON_TRASH + '</button>' +
        '</span></div>';
    }).join('');
    const dur = g.wav ? fmtDur(Math.max(0, (g.wav.size - 44) / 32000)) : '';
    let actions = '';
    if (g.md) actions += '<button title="查看 / 编辑转写" aria-label="查看 / 编辑转写" onclick="edit(\'' + esc(g.md.name) + '\')">' + ICON_DOC + '<span class="lbl">查看 / 编辑转写</span></button>';
    if (g.md) actions += '<button class="primary" title="一键提炼" aria-label="一键提炼" onclick="summarize(\'' + esc(g.base) + '\', this)">' + ICON_SPARKLE + '<span class="lbl">一键提炼</span></button>';
    if (g.summary) actions += '<button title="查看提炼" aria-label="查看提炼" onclick="edit(\'' + esc(g.summary.name) + '\')">' + ICON_EYE + '<span class="lbl">查看提炼</span></button>';
    actions += '<button class="danger" title="删除整组" aria-label="删除整组" onclick="delGroup(\'' + esc(g.base) + '\')">' + ICON_TRASH + '<span class="lbl">删除整组</span></button>';
    const playerHtml = g.wav
      ? '<audio id="au-' + esc(g.base) + '" controls preload="none" src="/api/file?name=' + enc(g.wav.name) + '"></audio>'
      : '';
    out.push('<div class="card"><div class="card-head"><h3><span class="tname">' + esc(g.base) + '</span>' + (dur ? ' <span class="dur">' + dur + '</span>' : '') +
      ' <button class="iconbtn" title="重命名" aria-label="重命名" onclick="renameBase(\'' + esc(g.base) + '\')">' + PENCIL_SVG + '</button>' +
      '</h3><div class="card-actions">' + actions + '</div></div>' +
      '<div class="files">' + filesHtml + '</div>' + playerHtml + '</div>');
  }
  $('list').innerHTML = out.join('');
}

async function edit(name) {
  try {
    const r = await fetch('/api/read?name=' + enc(name), { cache: 'no-store' });
    const j = await r.json();
    if (!j.ok) throw new Error(j.error || '读取失败');
    currentEdit = name;
    $('edTitle').textContent = name;
    $('edText').value = j.content || '';
    $('edHint').textContent = 'UTF-8 · ' + (j.content || '').length + ' 字符 · 可直接编辑后保存';
    $('modal').classList.remove('hidden');
    $('edText').focus();
  } catch (e) { toast('打开失败: ' + e.message); }
}
function closeEditor() { $('modal').classList.add('hidden'); currentEdit = ''; }

async function saveEditor() {
  if (!currentEdit) return;
  const btn = $('edSave'); btn.disabled = true;
  try {
    const r = await fetch('/api/save', { method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ name: currentEdit, content: $('edText').value }) });
    const j = await r.json();
    if (!j.ok) throw new Error(j.error || '保存失败');
    toast('已保存 ' + currentEdit);
    await reload();
  } catch (e) { toast('保存失败: ' + e.message, 4000); }
  finally { btn.disabled = false; }
}

async function summarize(base, btn) {
  if (!LLM.configured) { alert('未配置 LLM_API_KEY，无法提炼'); return; }
  if (btn) { btn.disabled = true; setBtnLabel(btn, '提炼中…'); }
  try {
    const r = await fetch('/api/summarize', { method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ base: base }) });
    const j = await r.json();
    if (!j.ok) throw new Error(j.error || '提炼失败');
    toast('提炼完成: ' + j.file, 4000);
    await reload();
    await edit(j.file);
  } catch (e) { toast('提炼失败: ' + e.message, 6000); alert('提炼失败: ' + e.message); }
  finally { if (btn) { btn.disabled = false; setBtnLabel(btn, '一键提炼'); } }
}

function pickUpload() { $('fileInput').click(); }
async function onUpload(files) {
  if (!files || !files.length) return;
  let ok = 0;
  for (const f of files) {
    if (!/\.(wav|md)$/i.test(f.name)) { toast('只支持 .wav / .md: ' + f.name); continue; }
    if (FILES.some(x => x.name === f.name) && !confirm('已存在 ' + f.name + '，覆盖？')) continue;
    try {
      const r = await fetch('/api/upload?name=' + enc(f.name), { method: 'POST', body: f });
      const j = await r.json();
      if (!j.ok) throw new Error(j.error || '上传失败');
      ok++;
    } catch (e) { toast('上传失败 ' + f.name + ': ' + e.message, 5000); }
  }
  $('fileInput').value = '';
  if (ok) toast('已上传 ' + ok + ' 个文件');
  reload();
}

async function delFile(name) {
  if (!confirm('确认删除文件 ' + name + '?')) return;
  await doDelete([name]);
}
async function delGroup(base) {
  const g = groups().find(x => x.base === base);
  if (!g) return;
  if (!confirm('确认删除 ' + base + ' 的全部 ' + g.all.length + ' 个文件?')) return;
  await doDelete(g.all.map(f => f.name));
}
async function doDelete(names) {
  try {
    const r = await fetch('/api/delete', { method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ names: names }) });
    const j = await r.json();
    if (!j.ok) throw new Error(j.error || '删除失败');
    toast('已删除 ' + (j.deleted || []).length + ' 个文件');
    reload();
  } catch (e) { toast('删除失败: ' + e.message, 4000); }
}

async function renameBase(base) {
  const g = groups().find(x => x.base === base);
  if (!g) return;
  let nb = prompt('新名称(不含扩展名):', base);
  if (!nb) return;
  nb = nb.trim();
  if (!/^[A-Za-z0-9][A-Za-z0-9_.-]*$/.test(nb)) { alert('名称只允许字母/数字/下划线/点/连字符'); return; }
  if (nb === base) return;
  let err = '';
  for (const f of g.all) {
    const to = nb + f.name.slice(base.length);
    try {
      const r = await fetch('/api/rename', { method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ from: f.name, to: to }) });
      const j = await r.json();
      if (!j.ok) { err = j.error || '重命名失败'; break; }
    } catch (e) { err = e.message; break; }
  }
  if (err) alert('重命名失败: ' + err);
  reload();
}

// ---------- 服务端配置(弹窗: 同一页展示 语音转写 + 大模型 两块) ----------
function cfgMsg(t, cls) { var e = $('cfgRes'); e.textContent = t; e.style.color = cls === 'ok' ? '#9be28f' : cls === 'bad' ? '#ff8a80' : '#9aa4b2'; }
function fillCfg(c) {
  $('cfgAsrUrl').value = c.asr_url || '';
  $('cfgAsrModel').value = c.asr_model || '';
  $('cfgLlmBase').value = c.llm_api_base || '';
  $('cfgLlmModel').value = c.llm_model || '';
  $('cfgAsrKeyState').textContent = c.asr_key_set ? ('已配置 ' + c.asr_key_masked) : '未配置';
  $('cfgLlmKeyState').textContent = c.llm_api_key_set ? ('已配置 ' + c.llm_api_key_masked) : '未配置';
  $('cfgAsrKey').value = ''; $('cfgLlmKey').value = '';
  $('cfgClearAsr').checked = false; $('cfgClearLlm').checked = false;
  $('cfgAutoAsr').checked = !!c.auto_asr;
  $('cfgAutoSum').checked = !!c.auto_summarize;
  $('cfgPath').textContent = c.config_path ? ('· ' + c.config_path) : '';
}
async function loadCfg(show) {
  try {
    var r = await fetch('/api/config', { cache: 'no-store' });
    var j = await r.json();
    if (!j.ok) throw new Error(j.error || '读取失败');
    fillCfg(j.config);
    if (show) cfgMsg('', '');
  } catch (e) { cfgMsg('读取配置失败：' + e.message, 'bad'); }
}
async function openCfg() {
  $('cfgModal').classList.remove('hidden');
  cfgMsg('', '');
  await loadCfg(true);
}
function closeCfg() { $('cfgModal').classList.add('hidden'); }
async function saveCfgAll() {
  var payload = {
    asr_url: $('cfgAsrUrl').value.trim(),
    asr_model: $('cfgAsrModel').value.trim(),
    clear_asr_key: $('cfgClearAsr').checked,
    llm_api_base: $('cfgLlmBase').value.trim(),
    llm_model: $('cfgLlmModel').value.trim(),
    clear_llm_key: $('cfgClearLlm').checked,
    auto_asr: $('cfgAutoAsr').checked,
    auto_summarize: $('cfgAutoSum').checked
  };
  if ($('cfgAsrKey').value.trim()) payload.asr_key = $('cfgAsrKey').value.trim();
  if ($('cfgLlmKey').value.trim()) payload.llm_api_key = $('cfgLlmKey').value.trim();
  cfgMsg('正在保存配置…', '');
  try {
    var r = await fetch('/api/config', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(payload) });
    var j = await r.json();
    if (!j.ok) throw new Error(j.error || '保存失败');
    fillCfg(j.config);
    cfgMsg(j.message || '已保存', 'ok');
    toast('配置已保存');
    reload();
  } catch (e) { cfgMsg('保存失败：' + e.message, 'bad'); }
}
async function testCfg(target) {
  cfgMsg(target === 'asr' ? '正在测试转写 KEY…' : '正在测试大模型…', '');
  try {
    var r = await fetch('/api/config/test', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ target: target }) });
    var j = await r.json();
    if (!j.ok) throw new Error(j.error || '测试失败');
    cfgMsg((j.passed ? '✓ ' : '✗ ') + j.detail + (j.ms ? '（' + j.ms + ' ms）' : ''), j.passed ? 'ok' : 'bad');
  } catch (e) { cfgMsg('测试失败：' + e.message, 'bad'); }
}

// ---------- 配色切换: 自动 / 黑 / 白 (localStorage 记住选择) ----------
function currentThemePref() { try { return localStorage.getItem('ap_theme_pref') || 'auto'; } catch (e) { return 'auto'; } }
function syncThemeSeg() {
  var p = currentThemePref();
  document.querySelectorAll('.theme-seg button').forEach(function (b) {
    b.classList.toggle('active', b.getAttribute('data-theme-set') === p);
  });
}
function setThemePref(t) {
  if (t !== 'auto' && t !== 'dark' && t !== 'light') t = 'auto';
  try { localStorage.setItem('ap_theme_pref', t); } catch (e) {}
  if (window.__apApplyTheme) window.__apApplyTheme();
  syncThemeSeg();
  toast('配色：' + (t === 'auto' ? '自动（跟随系统）' : (t === 'dark' ? '黑色' : '白色')));
}
syncThemeSeg();

reload();
</script>
</body>
</html>
"""


# ---------------------------------------------------------------------------
# HTTP 服务
# ---------------------------------------------------------------------------
class AdminHTTPServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, addr, out_dir: Path, cfg: ServerConfig):
        super().__init__(addr, AdminHandler)
        self.out_dir = out_dir
        self.cfg = cfg


class AdminHandler(BaseHTTPRequestHandler):
    server_version = "AIPassAdmin/1.0"

    # 静默默认访问日志, 只打印 POST 等管理动作(减少刷屏)
    def log_message(self, fmt, *args):
        pass

    # ---- 基础响应 ----
    def _json(self, obj: dict, status: int = 200) -> None:
        data = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            self.wfile.write(data)
        except OSError:
            pass

    def _err(self, msg: str, status: int = 400) -> None:
        self._json({"ok": False, "error": msg}, status)

    def _body(self) -> bytes:
        try:
            n = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            n = 0
        if n <= 0:
            return b""
        return self.rfile.read(n)

    def _json_body(self) -> dict:
        raw = self._body()
        try:
            j = json.loads(raw.decode("utf-8", "replace")) if raw else {}
        except ValueError:
            raise ValueError("请求体不是 JSON")
        if not isinstance(j, dict):
            raise ValueError("请求体需为 JSON 对象")
        return j

    def _path(self, p: Path) -> Path:
        # p 的 name 已通过 safe_name; 这里再确认落在 out_dir 内
        out_dir = Path(self.server.out_dir).resolve()
        full = (out_dir / p).resolve()
        if full.parent != out_dir:
            raise ValueError("非法路径")
        return full

    # ---- GET ----
    def do_GET(self):
        u = urlparse(self.path)
        path = u.path
        q = parse_qs(u.query)
        out_dir = Path(self.server.out_dir)
        try:
            if path == "/":
                data = ADMIN_HTML.encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(data)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(data)
                return
            if path == "/favicon.ico":
                self.send_response(204)
                self.end_headers()
                return
            if path == "/api/config":
                self._json({"ok": True, "config": self.server.cfg.public()})
                return
            if path == "/api/files":
                self._json({
                    "ok": True,
                    "files": list_recordings(out_dir),
                    "llm": {"configured": bool(self.server.cfg.llm_api_key),
                            "model": self.server.cfg.llm_model,
                            "base": self.server.cfg.llm_api_base},
                })
                return
            if path == "/api/read":
                name = safe_name((q.get("name") or [""])[0])
                if not name or not name.endswith(".md"):
                    self._err("只能读取 .md 文件")
                    return
                p = self._path(Path(name))
                if not p.is_file():
                    self._err("文件不存在", 404)
                    return
                self._json({"ok": True, "name": name, "kind": kind_of(name),
                            "content": _read_text(p)})
                return
            if path == "/api/file":
                name = safe_name((q.get("name") or [""])[0])
                if not name:
                    self._err("非法文件名")
                    return
                p = self._path(Path(name))
                if not p.is_file():
                    self._err("文件不存在", 404)
                    return
                data = p.read_bytes()
                ctype = "audio/wav" if name.endswith(".wav") else "text/markdown; charset=utf-8"
                self.send_response(200)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(data)))
                self.send_header("Cache-Control", "no-store")
                self.send_header("Accept-Ranges", "none")
                if (q.get("dl") or [""])[0] == "1":
                    self.send_header("Content-Disposition",
                                     'attachment; filename="' + name + '"')
                self.end_headers()
                try:
                    self.wfile.write(data)
                except OSError:
                    pass
                return
            self._err("not found", 404)
        except Exception as e:  # noqa: BLE001
            self._err(f"内部错误: {e}", 500)

    # ---- POST ----
    def do_POST(self):
        u = urlparse(self.path)
        path = u.path
        q = parse_qs(u.query)
        out_dir = Path(self.server.out_dir)
        try:
            if path == "/api/config":
                j = self._json_body()
                cfg = self.server.cfg
                try:
                    cfg.update_from_payload(j)
                except ValueError as e:
                    self._err(str(e), 400)
                    return
                try:
                    cfg.save()
                except OSError as e:
                    self._err(f"保存配置失败: {e}", 500)
                    return
                print(f"[admin] config updated: asr_model={cfg.asr_model} asr_key={'set' if cfg.asr_key else 'unset'} "
                      f"llm_api_base={cfg.llm_api_base} llm_model={cfg.llm_model} "
                      f"llm_key={'set' if cfg.llm_api_key else 'unset'} -> {cfg.path}", flush=True)
                self._json({"ok": True, "config": cfg.public(),
                            "message": "配置已保存并立即生效"})
                return
            if path == "/api/config/test":
                j = self._json_body()
                target = str(j.get("target", "")).strip().lower()
                cfg = self.server.cfg
                if target == "llm":
                    ok, detail, ms = llm_probe(cfg.llm_api_base, cfg.llm_api_key, cfg.llm_model)
                elif target == "asr":
                    ok, detail, ms = asr_probe(cfg.asr_url, cfg.asr_key)
                else:
                    self._err("target 需为 'llm' 或 'asr'", 400)
                    return
                print(f"[admin] config test {target}: ok={ok} ms={ms} {detail}", flush=True)
                self._json({"ok": True, "target": target, "passed": bool(ok),
                            "detail": detail, "ms": ms})
                return
            if path == "/api/save":
                j = self._json_body()
                name = safe_name(str(j.get("name", "")))
                if not name or not name.endswith(".md"):
                    self._err("只能保存 .md 文件")
                    return
                content = j.get("content", "")
                if not isinstance(content, str):
                    self._err("content 需为字符串")
                    return
                data = content.encode("utf-8")
                if len(data) > MAX_MD_BYTES:
                    self._err("内容过大(>8MB)")
                    return
                p = self._path(Path(name))
                _write_atomic(p, data)
                print(f"[admin] save {name} ({len(data)} B)", flush=True)
                self._json({"ok": True, "name": name, "size": len(data)})
                return
            if path == "/api/upload":
                name = safe_name((q.get("name") or [""])[0])
                if not name:
                    self._err("非法文件名(只支持 .wav/.md, 字母数字_.-)")
                    return
                try:
                    n = int(self.headers.get("Content-Length", "0"))
                except ValueError:
                    n = 0
                if n <= 0:
                    self._err("空请求体")
                    return
                if n > MAX_UPLOAD_BYTES:
                    self._err("文件过大(>300MB)", 413)
                    return
                data = self.rfile.read(n)
                if name.endswith(".wav") and not data.startswith(b"RIFF"):
                    self._err("不是合法的 WAV 文件(缺 RIFF 头)")
                    return
                p = self._path(Path(name))
                _write_atomic(p, data)
                print(f"[admin] upload {name} ({len(data)} B)", flush=True)
                self._json({"ok": True, "name": name, "size": len(data)})
                return
            if path == "/api/delete":
                j = self._json_body()
                names = j.get("names")
                if names is None and "name" in j:
                    names = [j.get("name")]
                if not isinstance(names, list) or not names:
                    self._err("names 需为非空数组")
                    return
                deleted = []
                for raw in names:
                    name = safe_name(raw)
                    if not name:
                        self._err(f"非法文件名: {raw!r}")
                        return
                    p = self._path(Path(name))
                    try:
                        p.unlink()
                        deleted.append(name)
                    except FileNotFoundError:
                        pass
                print(f"[admin] delete {deleted}", flush=True)
                self._json({"ok": True, "deleted": deleted})
                return
            if path == "/api/rename":
                j = self._json_body()
                src = safe_name(str(j.get("from", "")))
                dst = safe_name(str(j.get("to", "")))
                if not src or not dst:
                    self._err("非法文件名")
                    return
                if suffix_of(src) != suffix_of(dst):
                    self._err("扩展名需一致")
                    return
                sp = self._path(Path(src))
                dp = self._path(Path(dst))
                if not sp.is_file():
                    self._err("源文件不存在", 404)
                    return
                if dp.exists():
                    self._err("目标文件已存在")
                    return
                sp.rename(dp)
                print(f"[admin] rename {src} -> {dst}", flush=True)
                self._json({"ok": True, "from": src, "to": dst})
                return
            if path == "/api/summarize":
                j = self._json_body()
                name = str(j.get("name", ""))
                base = str(j.get("base", ""))
                if not base and name:
                    name = safe_name(name) or ""
                    base = base_of(name) if name else ""
                base = safe_base(base) or ""
                if not base:
                    self._err("缺少 base")
                    return
                md_name = base + ".md"
                md_path = self._path(Path(md_name))
                if not md_path.is_file():
                    self._err(f"缺少转写文件 {md_name}, 无法提炼", 404)
                    return
                if not self.server.cfg.llm_api_key:
                    self._err("未配置大模型 KEY（请在管理页“配置”里填写）", 503)
                    return
                cfg = self.server.cfg
                md_text = _read_text(md_path)
                t0 = time.time()
                print(f"[admin] summarize {base} ({len(md_text)} 字) 用 {cfg.llm_model} ...",
                      flush=True)
                out_path, final = auto_summarize_md(md_path, cfg)
                out_name = out_path.name
                print(f"[admin] summarize {base} 完成 -> {out_name} "
                      f"({len(final)} 字, {time.time() - t0:.1f}s)", flush=True)
                self._json({"ok": True, "file": out_name, "content": final})
                return
            self._err("not found", 404)
        except ValueError as e:
            self._err(str(e), 400)
        except RuntimeError as e:
            self._err(str(e), 502)
        except Exception as e:  # noqa: BLE001
            self._err(f"内部错误: {e}", 500)


def start_admin_server(out_dir: Path, port: int, cfg: ServerConfig) -> AdminHTTPServer:
    """在后台线程启动管理 HTTP 服务(供 recorder_server.py 调用)。"""
    out_dir.mkdir(parents=True, exist_ok=True)
    httpd = AdminHTTPServer(("0.0.0.0", port), out_dir, cfg)
    import threading

    t = threading.Thread(target=httpd.serve_forever, name="admin-http", daemon=True)
    t.start()
    print(f"[admin] 管理页面已启动: http://0.0.0.0:{port}/  out={out_dir}  "
          f"llm={'已配置(' + cfg.llm_model + ')' if cfg.llm_api_key else '未配置大模型 KEY'}  "
          f"asr={'已配置(' + cfg.asr_model + ')' if cfg.asr_key else '未配置转写 KEY'}  "
          f"config={cfg.path}", flush=True)
    return httpd


def main() -> int:
    ap = argparse.ArgumentParser(description="AI Passport 录音管理后台")
    ap.add_argument("--out", default="recordings")
    ap.add_argument("--port", type=int, default=ADMIN_PORT_DEFAULT)
    ap.add_argument("--config", default=os.environ.get("CONFIG_PATH", CONFIG_PATH_DEFAULT),
                    help=f"配置文件路径(默认 {CONFIG_PATH_DEFAULT}; 环境变量 CONFIG_PATH)")
    ap.add_argument("--llm-api-base", default=None, help="覆盖配置里的 LLM API Base(仅本次运行)")
    ap.add_argument("--llm-api-key", default=None, help="覆盖配置里的 LLM KEY(仅本次运行)")
    ap.add_argument("--llm-model", default=None, help="覆盖配置里的 LLM 模型 ID(仅本次运行)")
    args = ap.parse_args()
    out_dir = Path(args.out)
    out_dir.mkdir(parents=True, exist_ok=True)
    cfg = ServerConfig(args.config)
    if args.llm_api_base:
        cfg.llm_api_base = args.llm_api_base
    if args.llm_api_key:
        cfg.llm_api_key = args.llm_api_key
    if args.llm_model:
        cfg.llm_model = args.llm_model
    httpd = AdminHTTPServer(("0.0.0.0", args.port), out_dir, cfg)
    print(f"[admin] 管理页面: http://0.0.0.0:{args.port}/  out={out_dir}  config={cfg.path}  "
          f"llm={'已配置(' + cfg.llm_model + ')' if cfg.llm_api_key else '未配置大模型 KEY'}  "
          f"asr={'已配置(' + cfg.asr_model + ')' if cfg.asr_key else '未配置转写 KEY'}",
          flush=True)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
