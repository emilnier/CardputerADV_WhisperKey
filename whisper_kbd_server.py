#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
=======================================================================
 whisper_kbd_server.py  —  Cardputer-ADV 无线耳语听写键盘 · Windows 服务端
=======================================================================
 职责:
   1) TCP 45454 接收 Cardputer-ADV 推来的 16 kHz/16 bit 无损 PCM
   2) 针对"轻声耳语"做频域增强 (高通 + 谱减 + 存在感 EQ + 归一化)
   3) faster-whisper 转写, 低置信度自动二次复核, 幻听黑名单拦截
   4) 用 Win32 SendInput 以 Unicode 键盘事件注入到当前光标处 (中文直出)
   5) UDP 45455 应答设备发现, 设备无需配置 IP

 安装:  install.bat      运行:  run.bat
 关键参数:
   --model large-v3          追求精度; 显存<6G 用 medium; 纯CPU用 small/medium
   --compute-type float16    CPU 用 int8 / int8_float16
   --language zh             写死语言比 auto 更准 (设备端也可切换)
   --ensemble                双预处理复核, 精度再上一档, 延迟翻倍
   --inject sendinput|clipboard|none
=======================================================================
"""

import argparse
import asyncio
import ctypes
import json
import os
import re
import socket
import struct
import sys
import threading
import time
from ctypes import wintypes

import numpy as np

# --------------------------------------------------------------------------
#  下载兼容：中断重下 / 国内镜像时，禁用 HF Xet，避免 cas-server 401
#  可被环境变量覆盖；run.bat 也会设置 HF_ENDPOINT / HF_HUB_DISABLE_XET
# --------------------------------------------------------------------------
os.environ.setdefault("HF_HUB_DISABLE_XET", "1")
os.environ.setdefault("HF_HUB_ENABLE_HF_TRANSFER", "0")
if not os.environ.get("HF_ENDPOINT") and not os.environ.get("HUGGINGFACE_HUB_ENDPOINT"):
    # 未配置时默认走国内镜像；海外用户可在 run.bat 改掉
    os.environ.setdefault("HF_ENDPOINT", "https://hf-mirror.com")

# --------------------------------------------------------------------------
# 协议帧
# --------------------------------------------------------------------------
F_HELLO, F_START, F_AUDIO, F_STOP, F_PING, F_CANCEL, F_KEY = 0x01, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15
R_TEXT, R_STAT, R_PONG, R_PART = 0x81, 0x82, 0x83, 0x84
SR = 16000


def frame(t: int, payload: bytes = b"") -> bytes:
    return b"CP" + bytes([t]) + len(payload).to_bytes(2, "little") + payload


def utf8_clip(text: str, limit: int) -> bytes:
    """Limit a device frame without splitting a multibyte character."""
    raw = text.encode("utf-8")
    if len(raw) <= limit:
        return raw
    return raw[:limit].decode("utf-8", errors="ignore").encode("utf-8")


# ==========================================================================
#  Windows 文本注入 (SendInput / 剪贴板)
# ==========================================================================
IS_WIN = sys.platform.startswith("win")
if IS_WIN:
    user32 = ctypes.WinDLL("user32", use_last_error=True)
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    ULONG_PTR = wintypes.WPARAM

    class KEYBDINPUT(ctypes.Structure):
        _fields_ = [("wVk", wintypes.WORD), ("wScan", wintypes.WORD),
                    ("dwFlags", wintypes.DWORD), ("time", wintypes.DWORD),
                    ("dwExtraInfo", ULONG_PTR)]

    class MOUSEINPUT(ctypes.Structure):
        _fields_ = [("dx", wintypes.LONG), ("dy", wintypes.LONG),
                    ("mouseData", wintypes.DWORD), ("dwFlags", wintypes.DWORD),
                    ("time", wintypes.DWORD), ("dwExtraInfo", ULONG_PTR)]

    class HARDWAREINPUT(ctypes.Structure):
        _fields_ = [("uMsg", wintypes.DWORD), ("wParamL", wintypes.WORD),
                    ("wParamH", wintypes.WORD)]

    class _IU(ctypes.Union):
        _fields_ = [("ki", KEYBDINPUT), ("mi", MOUSEINPUT), ("hi", HARDWAREINPUT)]

    class INPUT(ctypes.Structure):
        _anonymous_ = ("u",)
        _fields_ = [("type", wintypes.DWORD), ("u", _IU)]

    user32.SendInput.argtypes = (wintypes.UINT, ctypes.POINTER(INPUT), ctypes.c_int)
    user32.SendInput.restype = wintypes.UINT

    INPUT_KEYBOARD = 1
    KEYEVENTF_KEYUP = 0x0002
    KEYEVENTF_UNICODE = 0x0004
    VK_RETURN, VK_BACK, VK_CONTROL, VK_V, VK_TAB, VK_ESCAPE = 0x0D, 0x08, 0x11, 0x56, 0x09, 0x1B

    def _send(inputs):
        n = len(inputs)
        arr = (INPUT * n)(*inputs)
        user32.SendInput(n, arr, ctypes.sizeof(INPUT))

    def _uni(cu: int, up: bool) -> INPUT:
        i = INPUT(type=INPUT_KEYBOARD)
        i.ki = KEYBDINPUT(0, cu, KEYEVENTF_UNICODE | (KEYEVENTF_KEYUP if up else 0), 0, 0)
        return i

    def _vk(code: int, up: bool) -> INPUT:
        i = INPUT(type=INPUT_KEYBOARD)
        i.ki = KEYBDINPUT(code, 0, (KEYEVENTF_KEYUP if up else 0), 0, 0)
        return i

    def type_unicode(text: str, batch: int = 40, gap: float = 0.004):
        """逐 UTF-16 码元注入; \n 走 VK_RETURN, 兼容性最好"""
        buf = []
        for ch in text:
            if ch == "\n":
                if buf:
                    _send(buf); buf = []; time.sleep(gap)
                _send([_vk(VK_RETURN, False), _vk(VK_RETURN, True)])
                time.sleep(gap)
                continue
            b = ch.encode("utf-16-le")          # 代理对会自然拆成两个码元
            for k in range(0, len(b), 2):
                cu = b[k] | (b[k + 1] << 8)
                buf.append(_uni(cu, False))
                buf.append(_uni(cu, True))
            if len(buf) >= batch * 2:
                _send(buf); buf = []; time.sleep(gap)
        if buf:
            _send(buf)

    def press_vk(code: int, ctrl: bool = False, times: int = 1):
        for _ in range(times):
            seq = []
            if ctrl: seq.append(_vk(VK_CONTROL, False))
            seq += [_vk(code, False), _vk(code, True)]
            if ctrl: seq.append(_vk(VK_CONTROL, True))
            _send(seq)
            time.sleep(0.002)

    # ---- 剪贴板通道 (个别程序不吃 Unicode 键盘事件时使用) ----
    CF_UNICODETEXT, GMEM_MOVEABLE = 13, 0x0002

    def _clip_get():
        try:
            if not user32.OpenClipboard(None): return None
            h = user32.GetClipboardData(CF_UNICODETEXT)
            if not h: return None
            p = kernel32.GlobalLock(h)
            s = ctypes.wstring_at(p) if p else None
            kernel32.GlobalUnlock(h)
            return s
        finally:
            user32.CloseClipboard()

    def _clip_set(text: str):
        buf = ctypes.create_unicode_buffer(text)
        size = ctypes.sizeof(buf)
        h = kernel32.GlobalAlloc(GMEM_MOVEABLE, size)
        p = kernel32.GlobalLock(h)
        ctypes.memmove(p, buf, size)
        kernel32.GlobalUnlock(h)
        if user32.OpenClipboard(None):
            user32.EmptyClipboard()
            user32.SetClipboardData(CF_UNICODETEXT, h)
            user32.CloseClipboard()

    def type_clipboard(text: str):
        old = _clip_get()
        _clip_set(text)
        time.sleep(0.03)
        press_vk(VK_V, ctrl=True)
        time.sleep(0.12)
        if old is not None:
            _clip_set(old)
else:  # 非 Windows: 仅打印, 便于在 Linux/Mac 上调试
    def type_unicode(text, **kw): print("[TYPE]", text)
    def type_clipboard(text): print("[PASTE]", text)
    def press_vk(code, ctrl=False, times=1): print("[KEY]", code, ctrl, times)
    VK_RETURN = VK_BACK = 0


# ==========================================================================
#  纯 numpy 的耳语增强 DSP
# ==========================================================================
NFFT, HOP = 512, 128
_WIN = np.hanning(NFFT + 1)[:NFFT].astype(np.float32)


def _stft(x):
    pad = NFFT
    xp = np.pad(x, (pad, pad + NFFT)).astype(np.float32)
    idx = np.arange(0, len(xp) - NFFT, HOP)
    frames = np.lib.stride_tricks.sliding_window_view(xp, NFFT)[idx] * _WIN
    return np.fft.rfft(frames, axis=1), idx, len(xp), pad


def _istft(S, idx, total, pad, n):
    fr = np.fft.irfft(S, axis=1).astype(np.float32)
    out = np.zeros(total, np.float32)
    wsq = np.zeros(total, np.float32)
    w2 = _WIN * _WIN
    for k, i in enumerate(idx):
        out[i:i + NFFT] += fr[k] * _WIN
        wsq[i:i + NFFT] += w2
    out /= np.maximum(wsq, 1e-8)
    return out[pad:pad + n]


def _eq_curve(sr, presence_db, hp_hz=70.0):
    f = np.fft.rfftfreq(NFFT, 1.0 / sr)
    g = np.ones_like(f, dtype=np.float32)
    # 高通: hp_hz 以下砍掉, 到 1.6*hp_hz 平滑恢复
    g *= np.clip((f - hp_hz) / (0.6 * hp_hz), 0.0, 1.0) ** 1.5
    # 低频轻微下压 (手持震动/空调)
    g *= np.where(f < 300, 0.72 + 0.28 * (f / 300.0), 1.0)
    # 存在感峰: 耳语信息集中在 1.5~4.5 kHz
    g *= 10 ** ((presence_db * np.exp(-0.5 * ((np.log2(np.maximum(f, 20) / 2600.0)) / 0.85) ** 2)) / 20.0)
    # 7 kHz 以上抬一点齿音, 有助于 s/sh/f 区分
    g *= np.where(f > 6500, 1.0 + 0.25 * np.clip((f - 6500) / 1500.0, 0, 1), 1.0)
    return g.astype(np.float32)


def enhance(x, sr, noise_sec=0.25, denoise=1.5, floor=0.12, presence_db=5.0, do_denoise=True):
    """频域一次搞定: 高通 + 谱减 + 存在感 EQ"""
    if len(x) < NFFT * 2:
        return x
    S, idx, total, pad = _stft(x)
    mag, phase = np.abs(S), np.angle(S)
    if do_denoise:
        nf = max(4, int(noise_sec * sr / HOP))
        prof = np.median(mag[:nf], axis=0) if mag.shape[0] > nf else np.zeros(mag.shape[1])
        mag = np.maximum(mag - denoise * prof, floor * mag)
    mag = mag * _eq_curve(sr, presence_db)
    return _istft(mag * np.exp(1j * phase), idx, total, pad, len(x))


def compress_norm(x, sr, target_dbfs=-20.0, thresh_db=-34.0, ratio=2.2, peak_ceil=0.89):
    """帧级软压缩 (把耳语抬起来) + RMS 归一化 + 峰值限幅"""
    if len(x) < 512:
        return x
    hop = int(sr * 0.010)
    n = len(x) // hop
    if n < 3:
        return x
    fr = x[:n * hop].reshape(n, hop)
    rms = np.sqrt((fr.astype(np.float64) ** 2).mean(axis=1)) + 1e-9
    db = 20 * np.log10(rms)
    over = np.maximum(db - thresh_db, 0.0)
    gain_db = -over * (1 - 1 / ratio)
    # 平滑增益, 避免抽气声
    k = 5
    gain_db = np.convolve(gain_db, np.ones(k) / k, mode="same")
    g = np.interp(np.arange(len(x)), np.arange(n) * hop + hop / 2, 10 ** (gain_db / 20.0),
                  left=10 ** (gain_db[0] / 20.0), right=10 ** (gain_db[-1] / 20.0))
    y = x * g.astype(np.float32)
    cur = np.sqrt(np.mean(y.astype(np.float64) ** 2)) + 1e-9
    y = y * (10 ** (target_dbfs / 20.0) / cur)
    pk = float(np.max(np.abs(y))) + 1e-9
    if pk > peak_ceil:
        y *= peak_ceil / pk
    return y.astype(np.float32)


def dbfs(x):
    if len(x) == 0: return -99.0
    return 20 * float(np.log10(np.sqrt(np.mean(x.astype(np.float64) ** 2)) + 1e-9))


# ==========================================================================
#  后处理: 词典 / 幻听拦截 / 语音命令
# ==========================================================================
HALLUC = [
    "谢谢观看", "请不吝点赞", "订阅", "字幕由", "字幕志愿者", "感谢观看", "明镜与点点栏目",
    "thanks for watching", "thank you for watching", "subscribe", "please subscribe",
    "ご視聴ありがとうございました", "音楽", "[music]", "(music)", "♪",
]


class Post:
    def __init__(self, path):
        self.path = path
        self.mtime = 0
        self.rules, self.hotwords, self.cmds, self.prompt = [], "", {}, ""
        self.load()

    def load(self):
        try:
            m = os.path.getmtime(self.path)
        except OSError:
            return
        if m == self.mtime:
            return
        self.mtime = m
        try:
            d = json.load(open(self.path, "r", encoding="utf-8"))
        except Exception as e:
            print("[dict] 解析失败:", e); return
        self.rules = [(re.compile(k), v) for k, v in d.get("replace", {}).items()]
        self.hotwords = " ".join(d.get("hotwords", []))
        self.cmds = d.get("commands", {})
        self.prompt = d.get("initial_prompt", "")
        print(f"[dict] 已加载 {len(self.rules)} 条替换 / {len(d.get('hotwords', []))} 个热词")

    def apply(self, text):
        self.load()
        t = text.strip()
        for k, v in self.cmds.items():
            if t == k:
                return None, v          # 纯命令
        for rx, v in self.rules:
            t = rx.sub(v, t)
        return t, None


def is_halluc(text, dur, nsp, nsp_max):
    t = text.strip().lower().strip("。.,，!！?？ ")
    if not t:
        return True
    if nsp > nsp_max and dur < 2.5:
        return True
    for h in HALLUC:
        if h.lower() in t and len(t) <= len(h) + 6:
            return True
    if len(set(t)) <= 2 and len(t) > 6:      # "啊啊啊啊啊"
        return True
    return False


# ==========================================================================
#  ASR
# ==========================================================================
class ASR:
    def __init__(self, a):
        from faster_whisper import WhisperModel
        print(f"[asr] 载入 {a.model} ({a.device}/{a.compute_type}) …")
        t0 = time.time()
        self.m = WhisperModel(a.model, device=a.device, compute_type=a.compute_type,
                              cpu_threads=a.cpu_threads, download_root=a.model_dir or None)
        self.a = a
        self.lock = threading.Lock()
        print(f"[asr] 就绪, 耗时 {time.time()-t0:.1f}s")
        self._warm()

    def _warm(self):
        try:
            self.m.transcribe(np.zeros(SR, np.float32), language="zh", beam_size=1)
            print("[asr] 预热完成")
        except Exception:
            pass

    def _run(self, audio, lang, prompt, hotwords, whisper_mode):
        a = self.a
        kw = dict(
            beam_size=a.beam_size,
            best_of=a.beam_size,
            patience=1.2,
            temperature=[0.0, 0.2, 0.4, 0.6, 0.8, 1.0],
            length_penalty=1.0,
            condition_on_previous_text=False,       # 防止错误滚雪球
            initial_prompt=prompt or None,
            # 耳语很轻, 阈值必须放宽, 否则整段被判成静音丢掉
            no_speech_threshold=0.90 if whisper_mode else 0.70,
            log_prob_threshold=-1.35 if whisper_mode else -1.0,
            compression_ratio_threshold=2.4,
            vad_filter=True,
            vad_parameters=dict(threshold=0.20 if whisper_mode else 0.42,
                                min_speech_duration_ms=120,
                                min_silence_duration_ms=400,
                                speech_pad_ms=320),
            word_timestamps=False,
            without_timestamps=True,
        )
        if lang and lang != "auto":
            kw["language"] = lang
        if hotwords:
            try:
                kw["hotwords"] = hotwords
            except Exception:
                pass
        segs, info = self.m.transcribe(audio, **kw)
        segs = list(segs)
        text = "".join(s.text for s in segs).strip()
        lp = float(np.mean([s.avg_logprob for s in segs])) if segs else -9.9
        nsp = float(np.mean([s.no_speech_prob for s in segs])) if segs else 1.0
        return text, lp, nsp, getattr(info, "language", lang)

    def transcribe(self, pcm_i16, lang, whisper_mode, post: Post):
        """返回 (text, info_str)"""
        a = self.a
        x = pcm_i16.astype(np.float32) / 32768.0
        raw_peak, raw_rms = 20 * np.log10(np.max(np.abs(x)) + 1e-9), dbfs(x)
        dur = len(x) / SR
        prompt = post.prompt or a.prompt

        with self.lock:
            t0 = time.time()
            # --- 通道 A: 温和链路 (高通 + 归一化), 保真度最高 ---
            xa = compress_norm(enhance(x, SR, presence_db=2.0, do_denoise=False), SR,
                               target_dbfs=a.target_dbfs)
            ta, la, na, lg = self._run(xa, lang, prompt, post.hotwords, whisper_mode)
            best = (ta, la, na, "A")

            need2 = a.ensemble or la < a.rescue_logprob or is_halluc(ta, dur, na, a.halluc_nsp)
            if need2:
                # --- 通道 B: 降噪 + 存在感 EQ + 更强压缩, 专治极轻耳语/底噪大 ---
                xb = compress_norm(enhance(x, SR, denoise=a.denoise, presence_db=a.presence_db,
                                           do_denoise=True), SR,
                                   target_dbfs=a.target_dbfs, thresh_db=-38.0, ratio=2.8)
                tb, lb, nb, _ = self._run(xb, lang, prompt, post.hotwords, whisper_mode)
                if (not is_halluc(tb, dur, nb, a.halluc_nsp)) and (lb > la or is_halluc(ta, dur, na, a.halluc_nsp)):
                    best = (tb, lb, nb, "B")
            ms = int((time.time() - t0) * 1000)

        text, lp, nsp, ch = best
        if is_halluc(text, dur, nsp, a.halluc_nsp):
            return "", f"{dur:.1f}s 丢弃(幻听/静音) nsp={nsp:.2f} peak={raw_peak:.0f}dB"
        return text, f"{ms}ms ch{ch} lp={lp:.2f} nsp={nsp:.2f} in={raw_rms:.0f}/{raw_peak:.0f}dBFS {dur:.1f}s"


# ==========================================================================
#  文本注入
# ==========================================================================
class Injector:
    def __init__(self, a):
        self.mode = a.inject
        self.last_len = 0
        self.last_char = ""

    def text(self, s, lang):
        if not s:
            return
        if self.mode == "none":
            print("[dry]", s); return
        out = s
        # 英文/数字之间自动补空格; 中日文不补
        if self.last_char and re.match(r"[A-Za-z0-9]", self.last_char) and re.match(r"[A-Za-z0-9]", out[0]):
            out = " " + out
        if self.mode == "clipboard":
            type_clipboard(out)
        else:
            type_unicode(out)
        self.last_len = len(out)
        self.last_char = out[-1]

    def key(self, name):
        if self.mode == "none":
            print("[dry key]", name); return
        if name == "ENTER":
            press_vk(VK_RETURN); self.last_char = "\n"; self.last_len = 1
        elif name == "BACKSPACE":
            press_vk(VK_BACK); self.last_len = max(0, self.last_len - 1)
        elif name == "UNDO_LAST":
            if self.last_len:
                press_vk(VK_BACK, times=self.last_len)
                self.last_len = 0; self.last_char = ""


# ==========================================================================
#  UDP 发现
# ==========================================================================
def discovery_thread(port, stop):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.settimeout(0.5)
    try:
        s.bind(("", 45455))
    except OSError as e:
        print("[disc] 端口 45455 占用:", e); return
    print("[disc] UDP 发现服务已启动 (45455)")
    while not stop.is_set():
        try:
            data, addr = s.recvfrom(64)
        except socket.timeout:
            continue
        except OSError:
            break
        if data.startswith(b"CPADV?"):
            s.sendto(b"CPADV!" + str(port).encode(), addr)


# ==========================================================================
#  TCP 服务
# ==========================================================================
class Session:
    def __init__(self):
        self.buf = bytearray()
        self.rec = None
        self.lang = None
        self.wm = True
        self.t0 = 0


async def recognition_heartbeat(writer, interval=10.0):
    try:
        while True:
            await asyncio.sleep(interval)
            writer.write(frame(R_STAT, "仍在识别，请稍候".encode("utf-8")))
            await writer.drain()
    except (asyncio.CancelledError, ConnectionError):
        return


async def handle(reader, writer, asr, inj, post, args, loop):
    peer = writer.get_extra_info("peername")
    print(f"[net] 设备接入 {peer}")
    s = Session()
    try:
        while True:
            data = await reader.read(8192)
            if not data:
                break
            s.buf += data
            while len(s.buf) >= 5:
                if s.buf[0] != 0x43 or s.buf[1] != 0x50:      # 'C','P'
                    s.buf.pop(0); continue
                ln = s.buf[3] | (s.buf[4] << 8)
                if len(s.buf) < 5 + ln:
                    break
                t = s.buf[2]
                payload = bytes(s.buf[5:5 + ln])
                del s.buf[:5 + ln]

                if t == F_AUDIO:
                    if s.rec is not None:
                        s.rec.extend(payload)
                elif t == F_START:
                    p = dict(kv.split("=", 1) for kv in payload.decode(errors="ignore").split(";") if "=" in kv)
                    s.lang = p.get("lang", args.language)
                    s.wm = p.get("wm", "1") == "1"
                    s.rec = bytearray()
                    s.t0 = time.time()
                elif t == F_CANCEL:
                    s.rec = None
                elif t == F_STOP:
                    if s.rec and len(s.rec) >= SR * 2 * args.min_ms // 1000:
                        pcm = np.frombuffer(bytes(s.rec), dtype="<i2")
                        s.rec = None
                        lang = None if (s.lang in (None, "auto")) else s.lang
                        writer.write(frame(R_STAT, "识别中，请稍候".encode("utf-8")))
                        await writer.drain()
                        heartbeat = asyncio.create_task(recognition_heartbeat(writer))
                        try:
                            text, info = await loop.run_in_executor(
                                None, asr.transcribe, pcm, lang, s.wm, post)
                        finally:
                            heartbeat.cancel()
                            await heartbeat
                        out, cmd = post.apply(text) if text else (None, None)
                        if cmd:
                            if cmd in ("ENTER", "BACKSPACE", "UNDO_LAST"):
                                inj.key(cmd)
                            else:
                                inj.text(time.strftime("%Y-%m-%d") if cmd == "TODAY" else cmd, lang)
                            shown = f"[命令] {cmd}"
                        elif out:
                            await loop.run_in_executor(None, inj.text, out, lang)
                            shown = out
                        else:
                            shown = ""
                        print(f"  ▸ {info}\n  ▸ {shown or '(空)'}")
                        writer.write(frame(R_TEXT, utf8_clip(shown or "(未识别)", 900)))
                        writer.write(frame(R_STAT, utf8_clip(info, 200)))
                        await writer.drain()
                    else:
                        s.rec = None
                        writer.write(frame(R_TEXT, "(未识别)".encode("utf-8")))
                        writer.write(frame(R_STAT, "太短, 已忽略".encode("utf-8")))
                        await writer.drain()
                elif t == F_KEY:
                    name = payload.decode(errors="ignore")
                    await loop.run_in_executor(None, inj.key, name)
                    writer.write(frame(R_STAT, f"按键 {name}".encode("utf-8")))
                    await writer.drain()
                elif t == F_PING:
                    writer.write(frame(R_PONG)); await writer.drain()
                elif t == F_HELLO:
                    print("[net] HELLO:", payload.decode(errors="ignore"))
                    writer.write(frame(R_STAT, "服务端已就绪".encode("utf-8")))
                    await writer.drain()
    except (ConnectionResetError, asyncio.IncompleteReadError):
        pass
    finally:
        print(f"[net] 设备断开 {peer}")
        try:
            writer.close()
        except Exception:
            pass


async def main_async(args):
    post = Post(args.dict)
    asr = ASR(args)
    inj = Injector(args)
    loop = asyncio.get_running_loop()
    stop = threading.Event()
    threading.Thread(target=discovery_thread, args=(args.port, stop), daemon=True).start()

    srv = await asyncio.start_server(
        lambda r, w: handle(r, w, asr, inj, post, args, loop), "0.0.0.0", args.port)
    ip = socket.gethostbyname(socket.gethostname())
    print(f"[net] 监听 {ip}:{args.port} — 设备会自动发现, 也可在设备上手填此 IP")
    print("[net] 若设备连不上: Windows 防火墙 -> 允许 python.exe 的专用网络入站")
    async with srv:
        await srv.serve_forever()


def parse():
    p = argparse.ArgumentParser(description="Cardputer-ADV 耳语听写键盘服务端")
    p.add_argument("--model", default="large-v3", help="large-v3 / medium / small / 本地 ct2 目录")
    p.add_argument("--model-dir", default="", help="模型缓存目录")
    p.add_argument("--device", default="auto", choices=["auto", "cuda", "cpu"])
    p.add_argument("--compute-type", default="float16", help="GPU: float16 / CPU: int8")
    p.add_argument("--cpu-threads", type=int, default=os.cpu_count() or 4)
    p.add_argument("--language", default="zh", help="zh / en / ja / auto")
    p.add_argument("--beam-size", type=int, default=5)
    p.add_argument("--port", type=int, default=45454)
    p.add_argument("--dict", default="dict.json")
    p.add_argument("--inject", default="sendinput", choices=["sendinput", "clipboard", "none"])
    p.add_argument("--min-ms", type=int, default=280, help="短于此长度直接丢弃")
    p.add_argument("--target-dbfs", type=float, default=-20.0, help="归一化目标电平")
    p.add_argument("--presence-db", type=float, default=5.0, help="2.6kHz 存在感提升")
    p.add_argument("--denoise", type=float, default=1.5, help="谱减过减因子, 0=关")
    p.add_argument("--rescue-logprob", type=float, default=-0.90, help="低于此值触发二次复核")
    p.add_argument("--halluc-nsp", type=float, default=0.70, help="no_speech 概率高于此值判为幻听")
    p.add_argument("--ensemble", action="store_true", help="总是双通道复核 (最高精度)")
    p.add_argument("--prompt", default="以下是普通话的句子，请输出简体中文，含必要的标点。",
                   help="initial_prompt, 可被 dict.json 覆盖")
    a = p.parse_args()
    if a.device == "auto":
        a.device = "cpu"
        try:
            import ctranslate2                      # 随 faster-whisper 一起装, 无需 torch
            if ctranslate2.get_cuda_device_count() > 0:
                a.device = "cuda"
        except Exception:
            try:
                import torch  # noqa
                a.device = "cuda" if torch.cuda.is_available() else "cpu"
            except Exception:
                pass
    if a.device == "cpu" and a.compute_type == "float16":
        a.compute_type = "int8"
    return a


if __name__ == "__main__":
    args = parse()
    print("=" * 68)
    print(" Cardputer-ADV 无线耳语听写键盘 · 服务端")
    print(f" 模型 {args.model} | {args.device}/{args.compute_type} | 语言 {args.language}"
          f" | 注入 {args.inject}{' | ensemble' if args.ensemble else ''}")
    print("=" * 68)
    try:
        asyncio.run(main_async(args))
    except KeyboardInterrupt:
        print("\n已退出")
