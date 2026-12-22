"""Decodes the game's voice files to 16 kHz WAV, to be transcribed on this PC.

    python extract_voices.py <game folder> <output folder> [language ...]

media/sound/<language>/vc*.past = "PASX" header (big endian) + raw XMA2; ffmpeg reads it once it has a RIFF
header. Also writes <output>/voices.json: file -> seconds, loudness and which other file has the same sound.
"""
import hashlib, json, re, struct, subprocess, sys, wave
from array import array
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
FFMPEG = next((ROOT / "tools" / "ffmpeg").glob("*/bin/ffmpeg.exe"))
LANGUAGES = ["english", "german", "french", "spanish", "italian", "dutch"]


def riff(past):
    """(RIFF file, seconds) of a .past file."""
    if past[:4] != b"PASX":
        raise ValueError("not a PASX file")
    fmt_size, data_size, fmt_at, _, data_at = struct.unpack(">5I", past[8:28])
    f = struct.unpack(">HHIIHHHHIIIIIIIBBH", past[fmt_at:fmt_at + fmt_size])
    if f[0] != 0x166:
        raise ValueError("not XMA2")
    fmt = struct.pack("<HHIIHHHHIIIIIIIBBH", *f)
    data = past[data_at:data_at + data_size]
    body = b"WAVEfmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(data)) + data
    return b"RIFF" + struct.pack("<I", len(body)) + body, f[12] / f[2], hashlib.sha1(data).hexdigest()


def main():
    game, out = Path(sys.argv[1]), Path(sys.argv[2])
    info_file = out / "voices.json"
    info = json.loads(info_file.read_text()) if info_file.exists() else {}
    for language in sys.argv[3:] or LANGUAGES:
        folder = out / language
        folder.mkdir(parents=True, exist_ok=True)

        def one(path):
            data, seconds, digest = riff(path.read_bytes())
            wav = folder / (path.stem + ".wav")
            p = subprocess.run([FFMPEG, "-v", "error", "-y", "-i", "pipe:0", "-t", f"{seconds:.3f}", "-ac", "1", "-ar", "16000", wav], input=data, capture_output=True)
            with wave.open(str(wav)) as w:
                pcm = array("h", w.readframes(w.getnframes()))
            return path.stem, dict(seconds=round(seconds, 3), decoded=round(len(pcm) / 16000, 3), peak=max((abs(v) for v in pcm), default=0),
                                   sha1=digest, error=p.stderr.decode(errors="replace").strip()[:200])

        files = sorted(p for p in (game / "media" / "sound" / language).glob("*.past") if re.match(r"vc[mp]\d", p.stem))
        with ThreadPoolExecutor(6) as pool:
            result = dict(pool.map(one, files))
        first = {}
        for name, v in result.items():
            v["same_as"] = first.setdefault(v.pop("sha1"), name)
            if v["same_as"] == name:
                del v["same_as"]
        info[language] = result
        own = [v for v in result.values() if "same_as" not in v and v["peak"] > 300]
        print(f"{language}: {len(result)} files, {len(own)} different with sound, {sum(v['seconds'] for v in own) / 60:.1f} min, {sum(1 for v in result.values() if v['error'])} with errors")
    info_file.write_text(json.dumps(info, indent=0))


if __name__ == "__main__":
    main()
