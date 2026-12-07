#!/usr/bin/env python3
"""Generate the offline voice bank for the reminder apps.

Why a separate flash partition instead of `const` arrays in the app:
  the factory app partition is 4 MB and the current image already uses
  ~4.12 MB of it. A voice bank of a few hundred KB would not fit, and
  `tools/verify_firmware.py` pins the protected layout (cardid / storage /
  recovery), so the app cannot grow. The bank therefore lives in its own
  read-only `voice` partition at 0x620000 (inside the 896 KB tail that is
  still free before the permanent Recovery region).

Pipeline, per clip:
  edge-tts (zh-CN) -> mp3 -> miniaudio decode to 16 kHz mono s16
  -> trim silence -> peak-normalize -> 45 ms tail pad
  -> IMA ADPCM, 1600-sample blocks, bit-for-bit compatible with
     main/apps/voice/adpcm.c (predictor reset from the first sample of
     each block, adaptive index carried across blocks, low nibble first).

Outputs (both committed):
  assets/voice_bank.bin                     payload read by the firmware
  main/offline_voice/voice_clips.h          clip enum, order == bank order

Usage:
  python tools/gen_voice_clips.py            # regenerate everything
  python tools/gen_voice_clips.py --inspect  # print the committed bank
"""

from __future__ import annotations

import argparse
import asyncio
import struct
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BANK_PATH = REPO / "assets" / "voice_bank.bin"
CLIPS_HEADER = REPO / "main" / "offline_voice" / "voice_clips.h"

SAMPLE_RATE = 16000
BLOCK_SAMPLES = 1600  # 100 ms; must match ADPCM_BLOCK_SAMPLES in adpcm.h
BANK_MAGIC = b"PVB1"
BANK_VERSION = 1

# Voice: warm female Mandarin. Numbers are spoken standalone and then
# concatenated, so a neutral news-reader delivery reads best in sequence.
VOICE = "zh-CN-XiaoxiaoNeural"
RATE = "+0%"

# Debug-friendly clip names -> text. ORDER IS THE WIRE FORMAT: the generated
# enum and the bank must stay in lockstep, so append new clips at the end and
# never reorder.
CLIPS: list[tuple[str, str]] = [
    # --- time sentence assembles from these pieces ---
    ("NOW", "现在是"),
    ("D0", "零"),
    ("D1", "一"),
    ("D2", "二"),
    ("D3", "三"),
    ("D4", "四"),
    ("D5", "五"),
    ("D6", "六"),
    ("D7", "七"),
    ("D8", "八"),
    ("D9", "九"),
    ("TEN", "十"),
    ("TWENTY", "二十"),
    ("THIRTY", "三十"),
    ("FORTY", "四十"),
    ("FIFTY", "五十"),
    ("SIXTY", "六十"),
    ("DIAN", "点"),
    ("FEN", "分"),
    ("MIAO", "秒"),
    ("ZHENG", "整"),
    # --- school alarm tails ---
    ("URGENT", "时间不多了哦"),
    ("HURRY", "赶紧出门了"),
    ("FINAL", "如果还没出门的话，你可能要完蛋了哦"),
    # --- meal reminder pieces ---
    ("EAT", "已经开吃"),
    ("START", "已经开始"),
    ("MIN_TAIL", "分钟了哦"),
    ("HOUR_TAIL", "小时了哦"),
    ("GO", "该出发了"),
]

# IMA ADPCM tables, identical to k_step / k_index_delta in adpcm.c.
STEP = [
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230,
    253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
    1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
    3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442,
    11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794,
    32767,
]
INDEX_DELTA = [-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8]
INDEX_MAX = 88


def clamp16(value: int) -> int:
    return 32767 if value > 32767 else (-32768 if value < -32768 else value)


def encode_sample(predictor: int, index: int, sample: int) -> tuple[int, int, int]:
    """One 4-bit code. Returns (code, new_predictor, new_index)."""
    step = STEP[index]
    diff = sample - predictor
    code = 0
    if diff < 0:
        code = 8
        diff = -diff
    tmp = step
    if diff >= tmp:
        code |= 4
        diff -= tmp
    tmp >>= 1
    if diff >= tmp:
        code |= 2
        diff -= tmp
    tmp >>= 1
    if diff >= tmp:
        code |= 1
    diffq = step >> 3
    if code & 4:
        diffq += step
    if code & 2:
        diffq += step >> 1
    if code & 1:
        diffq += step >> 2
    predictor = clamp16(predictor + (-diffq if code & 8 else diffq))
    index = max(0, min(INDEX_MAX, index + INDEX_DELTA[code]))
    return code, predictor, index


def encode_clip(pcm: list[int]) -> bytes:
    """IMA ADPCM, 1600-sample blocks, matching adpcm_encode_block()."""
    out = bytearray()
    index = 0
    for start in range(0, len(pcm), BLOCK_SAMPLES):
        block = pcm[start : start + BLOCK_SAMPLES]
        predictor = block[0]
        out += struct.pack("<hBB", predictor, index, 0)
        codes: list[int] = []
        for sample in block[1:]:
            code, predictor, index = encode_sample(predictor, index, sample)
            codes.append(code)
        data = bytearray(len(block) // 2)
        for i, code in enumerate(codes):
            if i % 2 == 0:
                data[i // 2] = code & 0x0F
            else:
                data[i // 2] |= (code << 4) & 0xF0
        out += data
    return bytes(out)


def trim_and_normalize(pcm: list[int], pad_ms: int) -> list[int]:
    """Drop leading/trailing silence, then peak-normalize to -1.4 dBFS."""
    threshold = 220  # ~ -43 dBFS: below this is room tone from the TTS mp3
    head = 0
    while head < len(pcm) and abs(pcm[head]) < threshold:
        head += 1
    tail = len(pcm)
    while tail > head and abs(pcm[tail - 1]) < threshold:
        tail -= 1
    if tail <= head:
        return []
    keep = pcm[head:tail]
    # 8 ms fade-in / fade-out: TTS clips start and end on a hard gate, and a
    # step edge would click on every concatenation boundary.
    fade = SAMPLE_RATE * 8 // 1000
    fade = min(fade, len(keep) // 2)
    for i in range(fade):
        keep[i] = keep[i] * i // fade
        keep[-1 - i] = keep[-1 - i] * i // fade
    peak = max(abs(v) for v in keep)
    if peak:
        scale = 27000 / peak
        keep = [clamp16(int(v * scale)) for v in keep]
    return keep + [0] * (SAMPLE_RATE * pad_ms // 1000)


async def synthesize(text: str, out_path: Path) -> None:
    import edge_tts

    communicate = edge_tts.Communicate(text, VOICE, rate=RATE)
    audio = bytearray()
    async for chunk in communicate.stream():
        if chunk["type"] == "audio":
            audio += chunk["data"]
    if not audio:
        raise RuntimeError(f"edge-tts returned no audio for {text!r}")
    out_path.write_bytes(bytes(audio))


def decode_to_mono16k(path: Path) -> list[int]:
    import miniaudio

    decoded = miniaudio.decode_file(
        str(path),
        output_format=miniaudio.SampleFormat.SIGNED16,
        nchannels=1,
        sample_rate=SAMPLE_RATE,
    )
    return list(decoded.samples)


def build(pad_ms: int) -> None:
    import miniaudio  # noqa: F401  (fail fast before the async loop)
    import edge_tts  # noqa: F401

    payload = bytearray()
    entries: list[tuple[int, int]] = []
    report: list[tuple[str, str, int, float]] = []

    with tempfile.TemporaryDirectory() as tmp:
        for name, text in CLIPS:
            mp3 = Path(tmp) / f"{name}.mp3"
            asyncio.run(synthesize(text, mp3))
            pcm = trim_and_normalize(decode_to_mono16k(mp3), pad_ms)
            if not pcm:
                raise RuntimeError(f"clip {name} is silent after trimming")
            encoded = encode_clip(pcm)
            entries.append((len(payload), len(pcm)))
            payload += encoded
            report.append((name, text, len(pcm), len(encoded) / SAMPLE_RATE))

    header_bytes = 12 + 8 * len(CLIPS)
    data_offset = (header_bytes + 3) & ~3
    bank = bytearray(data_offset)
    bank[0:4] = BANK_MAGIC
    bank[4] = BANK_VERSION
    bank[5] = len(CLIPS)
    struct.pack_into("<HI", bank, 6, 0, data_offset)  # flags(6), data_offset(8)
    for i, (offset, samples) in enumerate(entries):
        struct.pack_into("<II", bank, 12 + i * 8, offset, samples)
    bank += payload

    BANK_PATH.parent.mkdir(parents=True, exist_ok=True)
    BANK_PATH.write_bytes(bytes(bank))

    lines = [
        "// main/offline_voice/voice_clips.h —— GENERATED by tools/gen_voice_clips.py.",
        "//",
        "// Do not edit by hand: the enum order is the wire format of",
        "// assets/voice_bank.bin (clip index -> offset/samples). Append new clips",
        "// at the END of CLIPS in the generator, then regenerate both files.",
        "#pragma once",
        "",
        "typedef enum {",
    ]
    for name, _ in CLIPS:
        lines.append(f"    VOICE_CLIP_{name},")
    lines += [
        "    VOICE_CLIP_COUNT",
        "} voice_clip_t;",
        "",
    ]
    CLIPS_HEADER.parent.mkdir(parents=True, exist_ok=True)
    CLIPS_HEADER.write_text("\n".join(lines), encoding="utf-8")

    seconds = sum(item[3] for item in report)
    print(f"clips: {len(CLIPS)}   speech: {seconds:.2f} s   bank: {len(bank)} bytes")
    for name, text, samples, secs in report:
        print(f"  {name:<9} {samples / SAMPLE_RATE:5.2f} s  {text}")
    print(f"wrote {BANK_PATH.relative_to(REPO)}")
    print(f"wrote {CLIPS_HEADER.relative_to(REPO)}")


def inspect() -> None:
    if not BANK_PATH.is_file():
        raise SystemExit(f"no bank at {BANK_PATH}")
    raw = BANK_PATH.read_bytes()
    if raw[:4] != BANK_MAGIC:
        raise SystemExit("bad magic")
    version, count = raw[4], raw[5]
    data_offset = struct.unpack_from("<I", raw, 12)[0]
    print(f"bank {len(raw)} bytes, version {version}, {count} clips, data at {data_offset}")
    total = 0
    for i in range(count):
        offset, samples = struct.unpack_from("<II", raw, 12 + i * 8)
        total += samples
        print(f"  [{i:2d}] {samples / SAMPLE_RATE:5.2f} s  offset {offset}")
    print(f"speech total {total / SAMPLE_RATE:.2f} s")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--inspect", action="store_true", help="describe the committed bank")
    parser.add_argument("--pad-ms", type=int, default=45, help="trailing silence per clip (ms)")
    args = parser.parse_args()
    if args.inspect:
        inspect()
    else:
        build(args.pad_ms)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
