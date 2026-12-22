"""Transcribes the decoded voices on this PC, with the time of each word. No audio leaves the computer.

    python transcribe.py <wav folder> <language> <model> <output.json> [file ...]

Needs faster-whisper (and, for an NVIDIA card, nvidia-cublas-cu12 and nvidia-cudnn-cu12). Keeps what is already in
the output file, so it can be stopped and started again.
"""
import json, os, sys, time, wave
from pathlib import Path

import numpy
import nvidia
for lib in Path(list(nvidia.__path__)[0]).glob("*/bin"):
    os.environ["PATH"] = f"{lib}{os.pathsep}{os.environ['PATH']}"
    os.add_dll_directory(str(lib))
from faster_whisper import WhisperModel

CODES = dict(english="en", german="de", french="fr", spanish="es", italian="it", dutch="nl")
# Names that the model cannot guess, as the game writes them.
NAMES = ("Bakugan, Dan Kuso, Drago, Runo, Tigrerra, Marucho, Preyas, Shun, Skyress, Julie, Gorem, Alice, Masquerade, Hydranoid, Billy, Cycloid, Klaus, "
         "Sirenoid, Chan Lee, Fourtress, Julio, Tentaclear, Komba, Harpus, Shuji, Akira, Jewls, Jenny, Marduk, Vladitor, Vestroia, "
         "Pyrus, Aquos, Subterra, Haos, Darkus, Ventus, G-Power, Gate Card, Ability Card, Doom Dimension, brawl, brawlers.")


GAP, MOST = 1.2, 10 # seconds, files


def sound(path):
    with wave.open(str(path)) as w: # 16 kHz mono, as extract_voices.py writes it
        return numpy.frombuffer(w.readframes(w.getnframes()), numpy.int16).astype(numpy.float32) / 32768


def main():
    wav, language, model_name, out = Path(sys.argv[1]), sys.argv[2], sys.argv[3], Path(sys.argv[4])
    voices = json.loads((wav / "voices.json").read_text())[language]
    result = json.loads(out.read_text(encoding="utf-8")) if out.exists() else {}
    files = sys.argv[5:] or [n for n, v in voices.items() if "same_as" not in v and v["peak"] > 300]
    todo = [f for f in files if f not in result]
    device = os.environ.get("WHISPER_DEVICE", "cuda")
    model = WhisperModel(model_name, device=device, compute_type=os.environ.get("WHISPER_TYPE", "int8"), download_root=os.environ.get("WHISPER_MODELS"), cpu_threads=4)
    start = time.time()

    def run(pcm, long):
        segments, _ = model.transcribe(pcm, language=CODES[language], beam_size=5, word_timestamps=True, initial_prompt=NAMES,
                                       condition_on_previous_text=False, vad_filter=long, temperature=[0.0, 0.2, 0.4])
        return [dict(start=round(s.start, 2), end=round(s.end, 2), text=s.text.strip(), logprob=round(s.avg_logprob, 2), nospeech=round(s.no_speech_prob, 2),
                     words=[[round(float(w.start), 2), round(float(w.end), 2), w.word, round(float(w.probability), 2)] for w in s.words or []]) for s in segments]

    # The model always works on 30 seconds: short files go together, with silence between them.
    groups = []
    for name in todo:
        seconds = voices[name]["seconds"]
        if groups and len(groups[-1]) < MOST and sum(voices[n]["seconds"] + GAP for n in groups[-1]) + seconds < 28:
            groups[-1].append(name)
        else:
            groups.append([name])
    done = 0
    for i, group in enumerate(groups):
        pcm, at = [], []
        for name in group:
            at.append(sum(map(len, pcm)) / 16000)
            pcm += [sound(wav / language / f"{name}.wav"), numpy.zeros(int(GAP * 16000), numpy.float32)]
        found = {name: [] for name in group}
        for s in run(numpy.concatenate(pcm), len(group) == 1 and voices[group[0]]["seconds"] > 20):
            for w in s["words"]:
                k = max(j for j in range(len(group)) if j == 0 or (w[0] + w[1]) / 2 >= at[j] - GAP / 2)
                lines, w = found[group[k]], [round(max(w[0] - at[k], 0), 2), round(max(w[1] - at[k], 0), 2), w[2], w[3]]
                if not lines or lines[-1]["of"] is not s:
                    lines.append(dict(of=s, start=w[0], end=w[1], text="", logprob=s["logprob"], nospeech=s["nospeech"], words=[]))
                lines[-1]["words"].append(w)
                lines[-1]["end"] = w[1]
                lines[-1]["text"] = (lines[-1]["text"] + w[2]).strip() if not lines[-1]["text"] else lines[-1]["text"] + w[2]
        for name in group:
            for line in found[name]:
                del line["of"]
            if len(group) > 1 and (not found[name] or min(w[3] for line in found[name] for w in line["words"]) < 0.35): # alone, to be sure
                found[name] = run(sound(wav / language / f"{name}.wav"), False)
            result[name] = found[name]
        done += len(group)
        if i % 5 == 4 or i == len(groups) - 1:
            out.write_text(json.dumps(result, ensure_ascii=False), encoding="utf-8")
            print(f"{done}/{len(todo)} {time.time() - start:.0f} s", flush=True)


if __name__ == "__main__":
    main()
