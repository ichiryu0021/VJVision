#!/usr/bin/env python3
"""Generate deterministic, original synthetic audio for the macOS smoke tests.

These are NOT music: they are short bursts of multi-tone/noise material with
enough distinct spectral peaks for the VJVision STFT/peak/hash indexer.  No
third-party audio is needed, and the same bytes are generated on every run.
"""
import array
import math
import os
import random
import struct
import sys
import wave
import zlib


def make_track(seed: int, seconds: float, rate: int = 44100) -> array.array:
    """Dense, deterministic spectral material for the fingerprint regressions.

    A sparse tonal sequence produced too few hashes for the ChargeBar engine
    (560 hashes / ~16 aligned votes in a 6 s window).  Full-band deterministic
    noise yields many reproducible STFT peaks and therefore a meaningful
    index/query alignment test (measured: >3000 hashes per 20 s track), while
    remaining entirely synthetic and reproducible.
    """
    rng = random.Random(seed)
    n = int(seconds * rate)
    # A slow deterministic envelope keeps the peak AGC exercised; the white
    # component is what gives the STFT its many time/frequency maxima.
    phase = rng.random() * math.tau
    out = array.array("h")
    for i in range(n):
        t = i / rate
        env = 0.82 + 0.18 * math.sin(math.tau * 0.37 * t + phase)
        v = (rng.random() * 2.0 - 1.0) * 0.45 * env
        out.append(int(max(-1.0, min(1.0, v)) * 32767.0))
    return out


def write_wav(path: str, samples: array.array, rate: int = 44100) -> None:
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(samples.tobytes())


def make_cover_png(width: int = 320, height: int = 320) -> bytes:
    """Original generated cover art (pure stdlib PNG) for the tag/extraction test."""
    rows = bytearray()
    for y in range(height):
        row = bytearray([0])  # PNG filter type None
        for x in range(width):
            # Dark terminal field.
            r, g, b = 9, 12, 18
            # Three faint archive rings.
            dx, dy = x - width / 2, y - height / 2
            dist = math.hypot(dx, dy)
            if 0.75 * height < dist < 0.78 * height:
                r, g, b = 28, 35, 46
            # Orange spectrum bars along the lower third.
            if y > height * 0.63:
                bar = x // 13
                if bar % 2 == 0:
                    top = height * (0.64 + 0.025 * (bar % 5))
                    if y > top:
                        r, g, b = 245, 86, 36
                elif y > height * 0.82:
                    r, g, b = 93, 44, 30
            # White/orange title slash motif in the upper third.
            if 24 < y < 40 and x > 24 and x < width - 24:
                r, g, b = 236, 229, 211
            if 46 < y < 54 and x > 24 and x < width * 0.56:
                r, g, b = 247, 88, 42
            row.extend((r, g, b))
        rows.extend(row)

    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    return (b"\x89PNG\r\n\x1a\n" +
            chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(bytes(rows), 9)) +
            chunk(b"IEND", b""))


def id3_text_frame(frame_id: bytes, text: str) -> bytes:
    # ID3v2.3, encoding 1 = UTF-16 with little-endian BOM.
    body = b"\x01\xff\xfe" + text.encode("utf-16-le")
    return frame_id + struct.pack(">I", len(body)) + b"\x00\x00" + body


def id3_cover_frame(png: bytes) -> bytes:
    body = b"\x01" + b"image/png\x00" + b"\x03" + b"\x00\x00" + png
    return b"APIC" + struct.pack(">I", len(body)) + b"\x00\x00" + body


def append_id3_tag(path: str, title: str, artist: str, album: str, cover: bytes) -> None:
    """Append an ID3v2.3 tag after the WAV data. The shared tags.cpp reader
    scans RIFF files for the ID3 signature; readWav() ignores trailing bytes
    because it respects the 'data' chunk size. The tagged track exercises the
    real title/artist/coverPath pipeline in the visual overlay."""
    frames = (id3_text_frame(b"TIT2", title) + id3_text_frame(b"TPE1", artist) +
              id3_text_frame(b"TALB", album) + id3_cover_frame(cover))
    n = len(frames)
    syncsafe = bytes(((n >> 21) & 0x7F, (n >> 14) & 0x7F, (n >> 7) & 0x7F, n & 0x7F))
    with open(path, "ab") as f:
        f.write(b"ID3\x03\x00\x00" + syncsafe + frames)


def main() -> int:
    out_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "fixtures")
    a = make_track(0x51A7, 20.0)
    b = make_track(0xBEEF, 18.0)
    write_wav(os.path.join(out_dir, "01_signal_anchor.wav"), a)
    write_wav(os.path.join(out_dir, "02_quiet_orb.wav"), b)
    # Hop-aligned excerpt of track A (150 * HOP_SIZE = 307200 samples): the
    # C++ C ABI smoke test hashes this query and expects an aligned match
    # against the indexed database.  12 s fits comfortably inside the 20 s track.
    q = a[150 * 2048: 150 * 2048 + 12 * 44100]
    write_wav(os.path.join(out_dir, "query_anchor_12s.wav"), q)
    # A tagged copy (same PCM) exercises the visual overlay's title / artist /
    # cover pipeline. The plain fixtures stay untagged so the standalone engine
    # smoke can still verify its filename-stem fallback.
    plain = os.path.join(out_dir, "01_signal_anchor.wav")
    tagged = os.path.join(out_dir, "01_signal_anchor_tagged.wav")
    with open(plain, "rb") as src, open(tagged, "wb") as dst:
        dst.write(src.read())
    append_id3_tag(tagged, "Test Track Alpha", "Test Artist", "Test Album 01",
                   make_cover_png())
    print("wrote", out_dir)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
