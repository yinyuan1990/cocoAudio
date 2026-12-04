#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
生成板子语音提示（v26 起）：文字 -> 微软神经网络语音（edge-tts）-> 8kHz 单声道 -> 固件 IMA-ADPCM（与 adpcm.cpp 逐字节一致）
-> C 头文件 sketchbook/xinsheng_device/voice_prompts.h

用法（在本目录）：
    python make_voice.py                # 用下面 PROMPTS 表重新生成全部
    python make_voice.py --voice zh-CN-YunxiNeural   # 换男声
依赖：python -m pip install edge-tts ；ffmpeg 在 PATH 里（解 mp3 + 重采样）。
要加一句提示：在 PROMPTS 里加一行 (C 名字, 文字)，跑一遍，再在固件里 voiceRequest(VOICE_xxx)。
"""
import argparse, os, subprocess, sys, tempfile, struct

PROMPTS = [
    ("WIFI", "WiFi已连接"),
    ("CELL", "4G已连接"),
    ("BT",   "蓝牙已连接"),
]
RATE = 8000                 # 对讲模式音频板采样率；音箱模式播放时固件会线性插值到 44.1k/48k
FRAME = 480                 # adpcm.h ADPCM_SAMPLES_PER_FRAME
PKT = 251                   # adpcm.h ADPCM_PACKET_BYTES
PEAK_TARGET = 26000         # 归一化峰值（留一点余量不削顶）
TRIM_THRESH = 400           # 首尾静音判定幅度
PAD_MS = 80                 # 首尾各留一点静音，功放开关不切到人声

INDEX_TABLE = [-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8]
STEP_TABLE = [
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80,
    88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
    1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767]


def clamp16(v):
    return 32767 if v > 32767 else (-32768 if v < -32768 else v)


def encode_frame(samples, carry_index):
    """与 AdpcmCodec::encodeFrame 完全一致，返回 (251 字节, 新的 carry_index)"""
    out = bytearray(PKT)
    out[0:4] = b"ADPC"
    out[4] = 1
    out[5] = FRAME & 0xFF
    out[6] = (FRAME >> 8) & 0xFF
    off = 7
    s = samples[0]
    index = carry_index
    out[off] = s & 0xFF
    out[off + 1] = (s >> 8) & 0xFF
    out[off + 2] = index & 0xFF
    out[off + 3] = 0
    step = STEP_TABLE[index]
    pos = off + 4
    buf = 0
    bits = 0
    prev = s
    for n in range(1, FRAME):
        diff = samples[n] - prev
        sign = 0
        if diff < 0:
            sign = 8
            diff = -diff
        code = 0
        vpdiff = step >> 3
        if diff >= step:
            code = 4
            diff -= step
            vpdiff += step
        half = step >> 1
        if diff >= half:
            code |= 2
            diff -= half
            vpdiff += half
        quarter = step >> 2
        if diff >= quarter:
            code |= 1
            vpdiff += quarter
        prev = clamp16(prev - vpdiff if sign else prev + vpdiff)
        index += INDEX_TABLE[code | sign]
        index = max(0, min(88, index))
        step = STEP_TABLE[index]
        buf |= (code | sign) << bits
        bits += 4
        if bits >= 8:
            out[pos] = buf & 0xFF
            pos += 1
            bits -= 8
            buf >>= 8
    if bits > 0:
        out[pos] = buf & 0xFF
    return bytes(out), index


def tts(text, voice, mp3):
    r = subprocess.run([sys.executable, "-m", "edge_tts", "--voice", voice, "--rate=-5%", "--text", text, "--write-media", mp3],
                       capture_output=True, text=True)
    if r.returncode != 0 or not os.path.exists(mp3) or os.path.getsize(mp3) < 1000:
        raise RuntimeError(f"edge-tts 失败：{r.stderr.strip()[-300:]}")


def to_pcm(mp3):
    r = subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", mp3, "-ac", "1", "-ar", str(RATE), "-f", "s16le", "-"],
                       capture_output=True)
    if r.returncode != 0:
        raise RuntimeError("ffmpeg 失败：" + r.stderr.decode("utf-8", "ignore")[-300:])
    return list(struct.unpack("<%dh" % (len(r.stdout) // 2), r.stdout))


def condition(pcm):
    # 去首尾静音
    i, j = 0, len(pcm)
    while i < j and abs(pcm[i]) < TRIM_THRESH:
        i += 1
    while j > i and abs(pcm[j - 1]) < TRIM_THRESH:
        j -= 1
    pcm = pcm[i:j]
    # 峰值归一化
    peak = max(1, max(abs(v) for v in pcm))
    g = PEAK_TARGET / peak
    pcm = [clamp16(int(v * g)) for v in pcm]
    # 首尾补静音并凑成整帧
    pad = RATE * PAD_MS // 1000
    pcm = [0] * pad + pcm + [0] * pad
    if len(pcm) % FRAME:
        pcm += [0] * (FRAME - len(pcm) % FRAME)
    return pcm


def encode(pcm):
    out = bytearray()
    idx = 0
    for f in range(0, len(pcm), FRAME):
        pkt, idx = encode_frame(pcm[f:f + FRAME], idx)
        out += pkt
    return bytes(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--voice", default="zh-CN-XiaoxiaoNeural")
    ap.add_argument("--out", default=os.path.join(os.path.dirname(__file__), "..", "..", "esp32-dev", "sketchbook", "xinsheng_device", "voice_prompts.h"))
    ap.add_argument("--keep-wav", action="store_true", help="把处理后的 8k wav 也留在本目录，方便试听")
    a = ap.parse_args()

    tmp = tempfile.mkdtemp(prefix="xsvoice")
    lines = [
        "#pragma once",
        "// 由 tools/voice/make_voice.py 生成，勿手改。语音提示片段：8kHz 单声道，固件 IMA-ADPCM（adpcm.cpp 格式，每包 251 字节 = 480 采样 = 60ms）",
        f"// 声音：{a.voice}（微软神经网络语音，edge-tts）。要改文字/换声音：改脚本里 PROMPTS 重跑。",
        "#include <stdint.h>",
        "#include <stddef.h>",
        "",
        "struct VoiceClip { const uint8_t* data; size_t len; const char* text; };",
        "",
    ]
    total = 0
    for cname, text in PROMPTS:
        mp3 = os.path.join(tmp, cname + ".mp3")
        tts(text, a.voice, mp3)
        pcm = condition(to_pcm(mp3))
        data = encode(pcm)
        total += len(data)
        dur = len(pcm) / RATE
        print(f"{cname:5s} {text:8s} {dur:4.2f} 秒  {len(data)} 字节（{len(data) // PKT} 帧）")
        if a.keep_wav:
            import wave
            with wave.open(os.path.join(os.path.dirname(__file__), cname.lower() + "_8k.wav"), "wb") as w:
                w.setnchannels(1); w.setsampwidth(2); w.setframerate(RATE)
                w.writeframes(struct.pack("<%dh" % len(pcm), *pcm))
        lines.append(f"// {text}：{dur:.2f} 秒")
        lines.append(f"static const uint8_t VOICE_{cname}_DATA[{len(data)}] PROGMEM = {{")
        for i in range(0, len(data), 24):
            lines.append("  " + ", ".join("0x%02X" % b for b in data[i:i + 24]) + ",")
        lines.append("};")
        lines.append(f'static const VoiceClip VOICE_{cname} = {{ VOICE_{cname}_DATA, sizeof(VOICE_{cname}_DATA), "{text}" }};')
        lines.append("")
    with open(a.out, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))
    print(f"共 {total} 字节 -> {os.path.abspath(a.out)}")


if __name__ == "__main__":
    main()
