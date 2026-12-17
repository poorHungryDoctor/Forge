# /// script
# requires-python = "==3.12.*"
# dependencies = ["manim==0.22.1", "edge-tts==7.4.2"]
# ///
"""Build a narrated Manim tutorial: voice the narration, render the scenes, check frames,
assemble the video, join parts into a series.

Run from the project folder (narration.txt, script.py) with
`uv run --script <this file> <command>`; uv builds the pinned environment on first use.
ffmpeg, ffprobe and LaTeX are found on PATH, then in their default Windows install
folders (winget's FFmpeg, MiKTeX per user or per machine). SKILL.md beside this file
gives the method; each command's --help gives its options.
"""
import argparse
import ast
import asyncio
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
MARK = re.compile(r"\{([^{}|]*)\|([^{}|]*)\}")
# Words a neural voice reads wrongly, with the fix. "ids" is read as one word, "idz"
# (checked on Kokoro's phonemes and heard on Edge's voices, 2026-12-16).
MISREAD = {r"\bids\b": "write 'IDs'"}


class VideoError(Exception):
    """A named, expected failure: printed as 'error: ...' with exit code 1."""


def say(msg):
    print(msg, file=sys.stderr, flush=True)


# ---------------------------------------------------------------- tools on this machine

def tool(name):
    """Path of ffmpeg, ffprobe or latex: PATH first, then default Windows install folders."""
    found = shutil.which(name)
    if found:
        return found
    places = []
    if os.name == "nt":
        local, progs = Path(os.environ.get("LOCALAPPDATA", "")), Path(os.environ.get("ProgramFiles", r"C:\Program Files"))
        if name in ("ffmpeg", "ffprobe"):
            places = sorted((local / "Microsoft/WinGet/Packages").glob("*FFmpeg*/*/bin"), reverse=True)
        elif name == "latex":
            places = [local / "Programs/MiKTeX/miktex/bin/x64", progs / "MiKTeX/miktex/bin/x64"]
    elif sys.platform == "darwin" and name == "latex":
        places = [Path("/Library/TeX/texbin")]
    for d in places:
        exe = d / (name + (".exe" if os.name == "nt" else ""))
        if exe.is_file():
            return str(exe)
    where = "PATH" + "".join(f", {p}" for p in places)
    raise VideoError(f"{name} not found (looked in {where}); install it or put it on PATH")


def run(args, **kw):
    r = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace", **kw)
    if r.returncode:
        raise VideoError(f"{Path(args[0]).name} failed ({r.returncode}): {r.stderr.strip()[-2000:]}")
    return r.stdout


def duration(path, stream=None):
    """Length in seconds of a media file, or of its first video ('v') or audio ('a') stream."""
    sel = ["-select_streams", f"{stream}:0", "-show_entries", "stream=duration"] if stream else ["-show_entries", "format=duration"]
    out = run([tool("ffprobe"), "-v", "error", *sel, "-of", "default=noprint_wrappers=1:nokey=1", str(path)]).split()
    if not out or out[0] == "N/A":
        raise VideoError(f"{path}: ffprobe gives no duration")
    return float(out[0])


# ---------------------------------------------------------------- narration and voice

def parseNarration(text):
    """Lines under 'subtitles:' that start with '- ', as (shown, spoken) pairs.
    {shown|spoken} gives the subtitle one spelling and the voice another."""
    m = re.search(r"^subtitles:\s*\n(.*)", text, re.MULTILINE | re.DOTALL)
    if not m:
        raise VideoError("narration has no 'subtitles:' line")
    items = [re.sub(r"^\s*-\s*", "", s).strip() for s in m.group(1).splitlines() if re.match(r"^\s*-", s)]
    if not items:
        raise VideoError("narration has no '- ' lines under 'subtitles:'")
    for pattern, fix in MISREAD.items():
        bad = [i for i, s in enumerate(items) if re.search(pattern, s)]
        if bad:
            raise VideoError(f"lines {bad}: {fix} (a voice misreads {pattern!r})")
    pairs = [(MARK.sub(r"\1", s), MARK.sub(r"\2", s)) for s in items]
    left = [i for i, (a, b) in enumerate(pairs) if re.search(r"[{}|]", a + b)]
    if left:
        raise VideoError(f"lines {left}: unbalanced {{shown|spoken}} markup")
    return pairs


def timestamps(lines, durations):
    """The timestamps.json document: each line's text (as shown) and measured start, end, length."""
    t, subs = 0.0, []
    for i, ((shown, _), d) in enumerate(zip(lines, durations)):
        subs.append({"index": i, "text": shown, "start_s": round(t, 3), "end_s": round(t + d, 3), "duration_s": round(d, 3)})
        t += d
    return {"total_duration_s": round(t, 3), "subtitles": subs}


def readVoice(folder="."):
    """timestamps.json's lines, refusing them if narration.txt has changed since they were voiced."""
    ts = Path(folder, "timestamps.json")
    if not ts.is_file():
        raise VideoError("no timestamps.json: run the voice command first")
    subs = json.loads(ts.read_text(encoding="utf-8"))["subtitles"]
    shown = [s for s, _ in parseNarration(Path(folder, "narration.txt").read_text(encoding="utf-8"))]
    if shown != [s["text"] for s in subs]:
        raise VideoError("narration.txt has changed since the last voice run: run the voice command")
    return subs


async def fetch(text, voice, rate, pitch, out):
    """Save one line's audio; rename only a complete, non-empty file, because a dropped
    connection otherwise leaves an empty mp3 that the cache would serve forever."""
    import edge_tts
    part = out.with_suffix(".part")
    await edge_tts.Communicate(text, voice, rate=rate, pitch=pitch).save(str(part))
    if part.stat().st_size == 0:
        part.unlink()
        raise edge_tts.exceptions.NoAudioReceived("empty audio")
    part.replace(out)


def cmdVoice(a):
    import edge_tts
    lines = parseNarration(Path(a.narration).read_text(encoding="utf-8"))
    cache = Path(".tts-cache")
    cache.mkdir(exist_ok=True)
    clips = []
    for i, (_, spoken) in enumerate(lines):
        clip = cache / (hashlib.sha256(json.dumps([spoken, a.voice, a.rate, a.pitch]).encode()).hexdigest() + ".mp3")
        for attempt in range(5):  # the free service drops connections now and then (close code 1006)
            if clip.exists():
                break
            try:
                asyncio.run(fetch(spoken, a.voice, a.rate, a.pitch, clip))
                say(f"  line {i}: voiced")
            except edge_tts.exceptions.EdgeTTSException as e:
                clip.unlink(missing_ok=True)
                say(f"  line {i}: attempt {attempt + 1} failed ({type(e).__name__}), retrying")
                time.sleep(3 * (attempt + 1))
        if not clip.exists():
            raise VideoError(f"line {i}: no audio after 5 attempts")
        clips.append(clip)
    durs = [duration(c) for c in clips]
    # Decode, trim each clip to its measured length and encode once, so MP3 padding does
    # not accumulate at the joins and the timestamps stay true.
    inputs = [x for c in clips for x in ("-i", str(c))]
    f = [f"[{i}:a]apad,atrim=duration={d:.9f},asetpts=PTS-STARTPTS[a{i}]" for i, d in enumerate(durs)]
    f.append("".join(f"[a{i}]" for i in range(len(clips))) + f"concat=n={len(clips)}:v=0:a=1[out]")
    run([tool("ffmpeg"), "-y", "-v", "error", *inputs, "-filter_complex", ";".join(f), "-map", "[out]",
         "-codec:a", "libmp3lame", "-q:a", "2", "voiceover.mp3"])
    doc = timestamps(lines, durs)
    Path("timestamps.json").write_text(json.dumps(doc, indent=2), encoding="utf-8")
    say(f"{len(lines)} lines, {doc['total_duration_s']:.1f} s of voice -> voiceover.mp3, timestamps.json")


# ---------------------------------------------------------------- script checks and render

def segLines(source):
    """The line numbers of the seg(self, i, ...) calls in script.py, in source order."""
    calls = [n for n in ast.walk(ast.parse(source)) if isinstance(n, ast.Call)
             and isinstance(n.func, ast.Name) and n.func.id == "seg"]
    out = []
    for c in sorted(calls, key=lambda n: (n.lineno, n.col_offset)):
        if len(c.args) < 2 or not (isinstance(c.args[1], ast.Constant) and type(c.args[1].value) is int):
            raise VideoError(f"script.py:{c.lineno}: seg's second argument must be a literal line number")
        out.append(c.args[1].value)
    return out


def checkSegs(used, n):
    """Every narration line 0..n-1 is used exactly once, in order."""
    if used == list(range(n)):
        return
    missing = sorted(set(range(n)) - set(used))
    extra = sorted({i for i in used if i >= n or used.count(i) > 1})
    order = [b for a, b in zip(used, used[1:]) if b < a]
    raise VideoError(f"script.py uses narration lines {used[:3]}...: missing {missing}, "
                     f"repeated or past the end {extra}, out of order at {order} (lines 0..{n - 1} expected)")


def sceneNames(source):
    """Scene classes of script.py in source order."""
    return [n.name for n in ast.parse(source).body if isinstance(n, ast.ClassDef)
            and any(getattr(b, "id", getattr(b, "attr", "")).endswith("Scene") for b in n.bases)]


def toolEnv():
    env = dict(os.environ, PYTHONIOENCODING="utf-8")
    env["PYTHONPATH"] = os.pathsep.join([str(HERE)] + ([env["PYTHONPATH"]] if env.get("PYTHONPATH") else []))
    dirs = {str(Path(tool(t)).parent) for t in ("latex", "ffmpeg")}
    env["PATH"] = os.pathsep.join([*dirs, env.get("PATH", "")])
    return env


def cmdRender(a):
    src = Path(a.script).read_text(encoding="utf-8")
    checkSegs(segLines(src), len(readVoice()))
    scenes = a.scenes or sceneNames(src)
    unknown = set(scenes) - set(sceneNames(src))
    if unknown:
        raise VideoError(f"no such scene in {a.script}: {sorted(unknown)}")
    say(f"rendering {len(scenes)} scenes: {' '.join(scenes)}")
    # Manim's log goes to a buffer: one line per finished scene is the progress, and the
    # whole log is shown only when Manim fails. COLUMNS stops its logger wrapping lines.
    p = subprocess.Popen([sys.executable, "-m", "manim", "render", "--disable_caching", "--progress_bar", "none",
                          a.script, *scenes], env=dict(toolEnv(), COLUMNS="200"), stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace")
    over, log, t0 = [], [], time.monotonic()
    for ln in p.stdout:
        log.append(ln)
        if ln.startswith("OVERRUN"):
            over.append(ln.strip())
            say(ln.rstrip())
        elif m := re.search(r"Rendered (\w+)", ln):
            say(f"  {m.group(1)} rendered ({time.monotonic() - t0:.0f} s)")
    if p.wait():
        sys.stderr.write("".join(log[-80:]))
        raise VideoError(f"manim failed ({p.returncode}); its log ends above")
    if over:
        raise VideoError("animations outrun their voice; shorten them:\n  " + "\n  ".join(over))


# ---------------------------------------------------------------- frames, assembly, series

def pickLines(spec, n):
    """'0,3-5' -> [0, 3, 4, 5]; empty -> every line."""
    if not spec:
        return list(range(n))
    out = []
    for part in spec.split(","):
        lo, _, hi = part.partition("-")
        out.extend(range(int(lo), int(hi or lo) + 1))
    bad = [i for i in out if not 0 <= i < n]
    if bad:
        raise VideoError(f"lines {bad} are not in the narration (0..{n - 1})")
    return out


def cmdFrames(a):
    subs = readVoice()
    out = Path("frames")
    out.mkdir(exist_ok=True)
    for old in out.glob("line-*.png"):
        old.unlink()
    w = len(str(len(subs) - 1))
    for i in pickLines(a.lines, len(subs)):
        s = subs[i]
        times = {"": max(s["start_s"], s["end_s"] - a.before)}
        if a.mid:
            times["-mid"] = (s["start_s"] + s["end_s"]) / 2
        for suffix, t in times.items():
            png = out / f"line-{i:0{w}d}{suffix}.png"
            run([tool("ffmpeg"), "-y", "-v", "error", "-ss", f"{t:.3f}", "-i", a.video, "-frames:v", "1", str(png)])
            print(png)


def srt(subs):
    """timestamps.json lines as SubRip subtitles."""
    def clock(t):
        ms = round(t * 1000)
        return f"{ms // 3600000:02d}:{ms // 60000 % 60:02d}:{ms // 1000 % 60:02d},{ms % 1000:03d}"
    return "".join(f"{s['index'] + 1}\n{clock(s['start_s'])} --> {clock(s['end_s'])}\n{s['text']}\n\n" for s in subs)


def chapters(titled):
    """(title, seconds) pairs, back to back, as an ffmpeg metadata file."""
    out, t = [";FFMETADATA1"], 0
    for title, d in titled:
        end = t + round(d * 1000)
        clean = re.sub(r"([=;#\\\n])", r"\\\1", title)
        out += ["[CHAPTER]", "TIMEBASE=1/1000", f"START={t}", f"END={end}", f"title={clean}"]
        t = end
    return "\n".join(out) + "\n"


def chapterTitle(scene):
    """Scene3_Adjoint_Method -> 'Adjoint Method'."""
    return re.sub(r"^Scene\d*_?", "", scene).replace("_", " ") or scene


def concatList(paths):
    return "".join("file '" + str(Path(p).resolve()).replace("\\", "/").replace("'", r"'\''") + "'\n" for p in paths)


def sceneVideo(stem, scene):
    hits = sorted(Path("media/videos", stem).glob(f"*/{scene}.mp4"), key=lambda p: p.stat().st_mtime)
    if not hits:
        raise VideoError(f"no rendered video for {scene}: render it")
    return hits[-1]


def fps(path):
    num, _, den = run([tool("ffprobe"), "-v", "error", "-select_streams", "v:0", "-show_entries", "stream=r_frame_rate",
                       "-of", "default=noprint_wrappers=1:nokey=1", str(path)]).strip().partition("/")
    return float(num) / float(den or 1)


def cmdAssemble(a):
    src = Path(a.script).read_text(encoding="utf-8")
    subs = readVoice()
    checkSegs(segLines(src), len(subs))
    scenes = sceneNames(src)
    vids = [sceneVideo(Path(a.script).stem, s) for s in scenes]
    stale = [s for s, v in zip(scenes, vids) if v.stat().st_mtime < Path(a.script).stat().st_mtime]
    if stale:
        say(f"note: rendered before the last edit of {a.script}: {' '.join(stale)}")
    with tempfile.TemporaryDirectory() as tmp:
        lst, meta = Path(tmp, "scenes.txt"), Path(tmp, "chapters.txt")
        lst.write_text(concatList(vids), encoding="utf-8")
        run([tool("ffmpeg"), "-y", "-v", "error", "-f", "concat", "-safe", "0", "-i", str(lst), "-c", "copy", "silent.mp4"])
        meta.write_text(chapters([(chapterTitle(s), duration(v)) for s, v in zip(scenes, vids)]), encoding="utf-8")
        Path("subtitles.srt").write_text(srt(subs), encoding="utf-8")
        run([tool("ffmpeg"), "-y", "-v", "error", "-i", "silent.mp4", "-i", "voiceover.mp3", "-i", "subtitles.srt",
             "-i", str(meta), "-map", "0:v", "-map", "1:a", "-map", "2:s", "-map_metadata", "3", "-map_chapters", "3",
             "-c:v", "copy", "-c:a", "aac", "-b:a", "160k", "-c:s", "mov_text", "-movflags", "+faststart", "video.mp4"])
    pic, voice = duration("silent.mp4"), duration("voiceover.mp3")
    # Each scene's video ends on a whole frame, so picture and voice may differ by up to
    # one frame per scene; 0.05 s more covers the audio encoders' padding.
    limit = len(scenes) / fps("silent.mp4") + 0.05
    say(f"picture {pic:.2f} s, voice {voice:.2f} s, gap {abs(pic - voice):.2f} s (limit {limit:.2f} s), {len(scenes)} chapters")
    if abs(pic - voice) > limit:
        raise VideoError("picture and voice disagree: a scene was rendered from an older timestamps.json, or a seg is missing")
    print(Path("video.mp4").resolve())


def readChapters(path):
    data = json.loads(run([tool("ffprobe"), "-v", "error", "-show_chapters", "-of", "json", str(path)]))["chapters"]
    return [(c.get("tags", {}).get("title", ""), float(c["end_time"]) - float(c["start_time"])) for c in data]


def cmdSeries(a):
    order = Path(a.order)
    parts = [order.parent / p.strip() for p in order.read_text(encoding="utf-8").splitlines() if p.strip() and not p.startswith("#")]
    missing = [str(p) for p in parts if not p.is_file()]
    if missing:
        raise VideoError(f"no such video: {missing}")
    titled, limit = [], 0.05
    for p in parts:
        ch, total, name = readChapters(p), duration(p), p.resolve().parent.name
        # ffmpeg starts the next part where this one's longest stream ends (measured: the
        # voice, 0.09 s after the picture), so the last chapter runs to there.
        ch = ch[:-1] + [(ch[-1][0], total - sum(d for _, d in ch[:-1]))] if ch else [("", total)]
        titled += [(f"{name}: {t}" if t else name, d) for t, d in ch]
        limit += len(ch) / fps(p) + 0.05
    with tempfile.TemporaryDirectory() as tmp:
        lst, meta = Path(tmp, "parts.txt"), Path(tmp, "chapters.txt")
        lst.write_text(concatList(parts), encoding="utf-8")
        meta.write_text(chapters(titled), encoding="utf-8")
        run([tool("ffmpeg"), "-y", "-v", "error", "-f", "concat", "-safe", "0", "-i", str(lst), "-i", str(meta),
             "-map", "0", "-map_metadata", "1", "-map_chapters", "1", "-c", "copy", "-movflags", "+faststart", a.output])
    pic, voice = duration(a.output, "v"), duration(a.output, "a")
    say(f"{len(parts)} parts, picture {pic:.2f} s, voice {voice:.2f} s, gap {abs(pic - voice):.2f} s (limit {limit:.2f} s)")
    if abs(pic - voice) > limit:
        raise VideoError("picture and voice disagree in the joined video")
    print(Path(a.output).resolve())


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], epilog=__doc__.split("\n\n")[1],
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    v = sub.add_parser("voice", help="voice narration.txt with a Microsoft Edge neural voice (online, no account)")
    v.add_argument("--narration", default="narration.txt", help="spoken lines, one per '- ' entry under 'subtitles:'")
    v.add_argument("--voice", default="en-US-AndrewNeural", help="Edge voice name (edge-tts --list-voices)")
    v.add_argument("--rate", default="-10%", help="speaking rate change, e.g. -10%%")
    v.add_argument("--pitch", default="-6Hz", help="pitch change, e.g. -6Hz")
    r = sub.add_parser("render", help="check script.py against timestamps.json, then render with Manim")
    r.add_argument("scenes", nargs="*", help="scene classes to render (default: all, in file order)")
    r.add_argument("--script", default="script.py")
    f = sub.add_parser("frames", help="write frames/line-NN.png, a frame shortly before each line ends")
    f.add_argument("--lines", default="", help="which lines, e.g. 0,3-5 (default: all)")
    f.add_argument("--before", type=float, default=1.0, help="seconds before the line's end (default 1)")
    f.add_argument("--mid", action="store_true", help="also a frame at the middle of each line (line-NN-mid.png)")
    f.add_argument("--video", default="video.mp4")
    s = sub.add_parser("assemble", help="scenes, voice, subtitles and chapters into video.mp4; check their lengths agree")
    s.add_argument("--script", default="script.py")
    j = sub.add_parser("series", help="join parts into one video with every part's chapters")
    j.add_argument("order", help="text file: one video.mp4 path per line, in order, relative to the file")
    j.add_argument("-o", "--output", default="series.mp4")
    a = ap.parse_args(argv)
    try:
        {"voice": cmdVoice, "render": cmdRender, "frames": cmdFrames, "assemble": cmdAssemble, "series": cmdSeries}[a.cmd](a)
    except VideoError as e:
        say(f"error: {e}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
