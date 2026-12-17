---
name: tutorial-video
description: >-
  Make a narrated, 3Blue1Brown-style explainer video (or a multi-part series) with Manim:
  a story driven by one problem, every symbol named in plain words, every number measured
  or sourced and tagged, voice timed line by line, every frame checked. Use when the user
  asks for a tutorial video, an animated explainer, a lecture or walkthrough video of a
  codebase, paper, model or method, or to add a section, fix a note or re-voice a line in
  one made this way.
---

# Tutorial video

A video here is a narration (`narration.txt`), its measured voice (`voiceover.mp3`,
`timestamps.json`) and a Manim script (`script.py`) whose animations are timed from that
voice. `video.py` (next to this file) does every mechanical step and checks it; the craft
is in the story, the facts and looking at every frame.

`SKILL_DIR` below is this file's folder. Run the tool as
`uv run --script "$SKILL_DIR/video.py" <command>` from the project folder; uv builds its
pinned environment (Manim, edge-tts) on first use. It also needs ffmpeg and LaTeX
(MiKTeX or TeX Live), which it finds on PATH or in their default Windows folders and
names when missing. On a new machine, copy `example/` somewhere and run voice, render
and assemble in it first: a 25 s video.

Projects go in their own folder outside any repository, by default
`~/Videos/tutorials/<topic-slug>/` (one subfolder per part for a series). Read the
sources where they are; never write into them.

## Before writing a line

1. **Fact base.** Collect what the video may state: the code, the docs, papers. Every
   number on screen or spoken is measured, computed from the code, or quoted, and goes in
   `sources.md` with where it came from (file:line, or URL with the verbatim quote). If a
   number the story needs does not exist, measure it (and say the conditions on screen)
   or leave it out. Never estimate. Check every paper claim against the paper itself.
2. **Audience.** Who watches, and what field they think in. Analogies come from that
   field (for a mechanical engineer: stiffness matrices, assembly, solvers, adjoints),
   and each one says where it stops being true.
3. **The problem.** One problem the whole video, or the whole series, serves. Everything
   shown is there because the problem needs it.
4. **Colours by role**, defined once at the top of `script.py` (or in a module shared by
   the parts), the same in every scene: one colour per kind of object, not one for
   everything. Red means bad; green or blue means good.

## Writing the narration

`narration.txt` is `subtitles:` then one `- ` line per sentence group; each line becomes
one voice clip and one subtitle. The default voice speaks 2.6 to 2.7 words per second
(measured over six parts of 450 to 780 s, 34 to 47 lines each).

- **Tell a story, never restart.** Open by recalling the problem (and, in a later part,
  what earlier parts built). Then one need at a time: the need, then the piece that meets
  it, tied back to the problem. Close by saying what is done and naming what comes next.
- **Plain terms.** Name every symbol and every piece of jargon, then say it in plain
  words, aloud and on a `card` the first time it matters. Sizes go by name and symbol
  (vocabulary size V), with the value once, beside real-world examples; say what a bigger
  or smaller value buys and costs, including memory (count times bytes per number).
- **Say how sure each statement is**, on screen with `tag(kind, text)`: `exact` (follows
  from definitions or the code), `measured` (with its conditions), `analogy`,
  `illustration` (made-up data drawn to show a shape), `reasoned` (argued, not measured).
- **For the voice**: numbers in words; `{shown|spoken}` for anything a voice may misread
  (`{GPT-3|G P T three}`, `{RoPE|rope}`); "IDs", never "ids" (the tool refuses it).

Then `video.py voice`. Unchanged lines come from `.tts-cache/`, so re-voicing after an
edit is cheap. The voice is Microsoft Edge's online neural voice (`en-US-AndrewNeural`,
-10% rate, -6 Hz pitch; no account): **the narration text is sent to Microsoft**. If the
material is confidential, ask the user before voicing it.

## Writing the script

```python
from tutorial import *          # frame, seg, tag, card, mat; video.py puts it on the path

PROB = BLUE_C                   # colours by role

class Scene1_Problem(Scene):    # SceneK_Name: K orders them, Name becomes the chapter title
    def construct(self):
        eq = MathTex(r"\mathbf{A}\mathbf{x}=\mathbf{b}", font_size=72, color=PROB)
        seg(self, 0, [(Write(eq), 1.5)], end=[(FadeOut(eq), 0.6)])
```

- One `seg(self, i, steps, end=...)` per narration line, every line once, in order, `i` a
  literal. `steps` are `(animation or list, run_time)` played as the line starts; `end`
  lands as it finishes. Never type a duration: `seg` reads `timestamps.json` and holds
  until the voice ends.
- `MathTex` for maths, `Tex` for prose. `mat(rows, cols, colour, label)` draws a matrix
  to scale; keep one `unit` per video. See `example/script.py`.
- Text at `font_size` 20 or more; keep inside x ±7.5, y ±4.2 (the frame is 16 by 9).

## Build and check

| Step | Command | Checks, failing loudly |
|---|---|---|
| voice | `video.py voice` | narration format, misread words, markup |
| render | `video.py render [Scene ...]` | every line used once in order; voice matches the narration; no line's animations longer than its voice (`OVERRUN line i`) |
| look | `video.py frames [--lines 3,5-7] [--mid]` | writes `frames/line-NN.png`, 1 s before each line ends (`--mid`: also mid-line) |
| assemble | `video.py assemble` | picture and voice lengths agree within one frame per scene + 0.05 s; writes `video.mp4` with subtitles and a chapter per scene |
| series | `video.py series order.txt -o series.mp4` | joins parts (one path per line), keeping every part's chapters |

**Look at every frame** with the Read tool after every render that changed it: overlaps,
text off the frame, unreadable sizes, empty space, a label far from what it names, a
colour breaking its role. Fix, re-render only the changed scenes, look again. The tool
checks timing; only looking checks the picture. Nothing checks how the voice pronounces
a word: say which names are unheard when reporting.

Report: the path, the length, the story in five to ten lines (need, then piece), every
number with its source, every analogy and where it stops, and anything left out because
it could not be confirmed.

## Notes from the user

Feedback comes as timestamps or line numbers. Grab that frame (`video.py frames --lines
N`) and look before changing anything. Then: edit the narration and re-voice if words
change, update the script, render the affected scenes, assemble, look again. A note that
corrects the approach (too much jargon, a wrong colour) applies to every part: record it
in the series brief so no part regresses.

## A series

Make part 1 yourself and iterate it with the user until approved. Then hand parts 2..N
to subagents, in parallel, each with a brief written to a file beside the parts:

- the series' problem and the story so far; part 1's `narration.txt` and `script.py` as
  the model to match (voice, pace, tags, colours, density);
- the fact base for the part, and the rule: every number from it, with file:line;
- every correction the user made to part 1, as a numbered list;
- the commands above, the folder the agent may write in, and "do not edit shared
  modules or other parts; propose changes in the report";
- the report it returns (as above).

Review each part yourself before showing it: check every number against its source,
read its frames, and run `assemble` again. Then `series`.
