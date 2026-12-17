"""Scene kit for a narrated Manim tutorial, imported by a project's script.py as
`from tutorial import *` (video.py render puts this folder on the import path).

It fixes the frame, keeps each narration line's animations on that line's measured
voice (seg), and draws the confidence tags and name cards every video uses. Colours by
role belong to the project: define them once at the top of its script.py, or in a
shared module beside the parts of a series.
"""
import json
import sys

from manim import *  # noqa: F403

# 1280x720 at 30 fps: legible small text in frame checks, and renders fast enough to
# re-render a scene per note. The frame is 16x9 scene units.
config.pixel_width, config.pixel_height, config.frame_rate = 1280, 720, 30
config.frame_width, config.frame_height = 16, 9
config.background_color = "#14161b"

# How a statement should be read. Green and blue are claims that were checked; teal and
# grey say "do not read this as a fact".
TAGS = {
    "exact": GREEN_C,         # follows from definitions or the code: no measurement involved
    "measured": BLUE_B,       # a measured number; its conditions go beside it
    "analogy": TEAL_B,        # a comparison; the narration says where it stops being true
    "illustration": GREY_B,   # made-up data drawn to show a shape
    "reasoned": GREY_B,       # argued, not measured
}

_lines = []


def line(i):
    """Narration line i as timestamps.json (written by video.py voice) gives it: text, duration_s."""
    if not _lines:
        _lines.extend(json.load(open("timestamps.json", encoding="utf-8"))["subtitles"])
    return _lines[i]


def seg(scene, i, steps=(), end=()):
    """Narration line i: its subtitle, the animations in steps, a hold, then the animations
    in end, so a fade lands as the sentence ends.

    scene: the Scene being constructed.
    i: the line's index in narration.txt, counted from 0; every line is used once, in order.
    steps, end: lists of (animation or list of animations, run_time in seconds).

    The hold is computed from the scene clock, not from the run times, so frame rounding
    never accumulates into drift between picture and voice. Animations longer than the
    line print OVERRUN on stderr, which video.py render turns into a failure.
    """
    text, dur = line(i)["text"], line(i)["duration_s"]
    start = getattr(scene, "seg_t", None)
    if start is None:
        start = scene.time
    scene.add_subcaption(text, duration=dur)
    for anims, rt in steps:
        scene.play(*(anims if isinstance(anims, (list, tuple)) else [anims]), run_time=rt)
    hold = start + dur - sum(rt for _, rt in end) - scene.time
    if hold < -0.05:  # more than one frame and a half at 30 fps: visible against the voice
        print(f"OVERRUN line {i}: {-hold:.2f} s", file=sys.stderr)
    if hold > 1e-3:
        scene.wait(hold)
    for anims, rt in end:
        scene.play(*(anims if isinstance(anims, (list, tuple)) else [anims]), run_time=rt)
    scene.seg_t = start + dur


def tag(kind, text=None):
    """A small label saying how to read a statement. kind: a key of TAGS; text: what it
    applies to, shown after the kind (tag("measured", "laptop GPU, seed 26"))."""
    return Tex(f"{kind}: {text}" if text else kind, font_size=24, color=BLACK).add_background_rectangle(color=TAGS[kind], opacity=1, buff=0.07)


def card(symbol, name):
    """A symbol and its plain name, shown when the narration first uses it.
    symbol: LaTeX maths, e.g. r"V"; name: plain words, e.g. "vocabulary size"."""
    s = MathTex(symbol, font_size=34, color=BLACK).add_background_rectangle(color=WHITE, opacity=0.9, buff=0.08)
    return VGroup(s, Tex(name, font_size=26)).arrange(RIGHT, buff=0.2)


def mat(rows, cols, color, label=None, unit=1 / 200, fs=24, op=0.35):
    """A matrix drawn to scale, rows down and columns across, optionally labelled underneath.
    unit: scene units per row or column; keep one value per video so sizes compare."""
    r = Rectangle(height=rows * unit, width=cols * unit, stroke_color=color, stroke_width=2,
                  fill_color=color, fill_opacity=op)
    return VGroup(r, Tex(label, font_size=fs).next_to(r, DOWN, buff=0.1)) if label else r
