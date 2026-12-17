"""Exercise the tutorial-video skill's checks without Manim, a voice service or ffmpeg."""

import importlib.util
import math
import sys
import types
from pathlib import Path

import pytest

SKILL = Path(__file__).parents[1] / "skills/tutorial-video"


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


video = load("tutorialVideo", SKILL / "video.py")


def test_narration_splits_shown_from_spoken():
    pairs = video.parseNarration("subtitles:\n- {GPT-3|G P T three} has many weights.\n- Second line.\n")
    assert pairs == [("GPT-3 has many weights.", "G P T three has many weights."), ("Second line.", "Second line.")]


@pytest.mark.parametrize("text, message", [
    ("no block\n- a line\n", "no 'subtitles:' line"),
    ("subtitles:\n", "no '- ' lines"),
    ("subtitles:\n- the token ids\n", "write 'IDs'"),
    ("subtitles:\n- {GPT-3|G P T three\n", "unbalanced"),
])
def test_narration_refuses_what_the_voice_would_get_wrong(text, message):
    with pytest.raises(video.VideoError, match=message):
        video.parseNarration(text)


def test_timestamps_run_back_to_back():
    doc = video.timestamps([("a", "a"), ("b", "b")], [1.25, 2.5])
    assert [(s["start_s"], s["end_s"]) for s in doc["subtitles"]] == [(0.0, 1.25), (1.25, 3.75)]
    assert doc["total_duration_s"] == 3.75


def test_voice_is_refused_once_the_narration_changes(tmp_path):
    (tmp_path / "narration.txt").write_text("subtitles:\n- One.\n- Two.\n", encoding="utf-8")
    (tmp_path / "timestamps.json").write_text(
        '{"subtitles": [{"text": "One."}, {"text": "Two."}]}', encoding="utf-8")
    assert len(video.readVoice(tmp_path)) == 2
    (tmp_path / "narration.txt").write_text("subtitles:\n- One.\n- Two, edited.\n", encoding="utf-8")
    with pytest.raises(video.VideoError, match="changed since"):
        video.readVoice(tmp_path)


SCRIPT = """
class Scene1_A(Scene):
    def construct(self):
        seg(self, 0, [])
        seg(self, {second}, [])

class Helper:
    pass

class Scene2_B(MovingCameraScene):
    def construct(self):
        seg(self, {third}, [])
"""


def test_script_must_use_every_line_once_in_order():
    good = SCRIPT.format(second=1, third=2)
    video.checkSegs(video.segLines(good), 3)
    assert video.sceneNames(good) == ["Scene1_A", "Scene2_B"]
    for second, third, n in [(2, 1, 3), (1, 1, 3), (1, 2, 4), (1, 3, 3)]:
        with pytest.raises(video.VideoError, match="expected"):
            video.checkSegs(video.segLines(SCRIPT.format(second=second, third=third)), n)
    with pytest.raises(video.VideoError, match="literal line number"):
        video.segLines(SCRIPT.format(second="i", third=2))


def test_lines_spec():
    assert video.pickLines("0,3-5", 6) == [0, 3, 4, 5]
    assert video.pickLines("", 3) == [0, 1, 2]
    with pytest.raises(video.VideoError):
        video.pickLines("2-6", 6)


def test_subtitles_and_chapters():
    subs = [{"index": 0, "text": "One.", "start_s": 0.0, "end_s": 3661.5}]
    assert video.srt(subs) == "1\n00:00:00,000 --> 01:01:01,500\nOne.\n\n"
    meta = video.chapters([("Problem", 2.5), ("a=b; c", 1.0)])
    assert "START=0\nEND=2500\ntitle=Problem" in meta and "START=2500\nEND=3500\ntitle=a\\=b\\; c" in meta
    assert video.chapterTitle("Scene3_Adjoint_Method") == "Adjoint Method"


class FakeScene:
    """A scene clock that, like Manim's, advances by whole frames at 30 fps."""

    def __init__(self):
        self.time, self.subs, self.log = 0.0, [], []

    def add_subcaption(self, text, duration):
        self.subs.append((self.time, text, duration))

    def play(self, *anims, run_time):
        self.log.append(("play", self.time, anims))
        self.time += math.ceil(run_time * 30 - 1e-9) / 30

    def wait(self, t):
        self.time += math.ceil(t * 30 - 1e-9) / 30


@pytest.fixture
def kit(tmp_path, monkeypatch):
    """tutorial.py with a stand-in for manim, and two voiced lines of 3.01 s and 2.0 s: the first ends mid-frame."""
    fake = types.ModuleType("manim")
    fake.config = types.SimpleNamespace()
    for colour in ("GREEN_C", "BLUE_B", "TEAL_B", "GREY_B"):
        setattr(fake, colour, colour)
    monkeypatch.setitem(sys.modules, "manim", fake)
    monkeypatch.chdir(tmp_path)
    (tmp_path / "timestamps.json").write_text(
        '{"subtitles": [{"text": "One.", "duration_s": 3.01}, {"text": "Two.", "duration_s": 2.0}]}')
    return load("tutorialKit", SKILL / "tutorial.py")


def test_seg_keeps_each_line_on_its_voice(kit, capsys):
    scene = FakeScene()
    kit.seg(scene, 0, [("a", 1.01)], end=[("fade", 0.5)])  # 1.01 s ends mid-frame: rounds up
    assert scene.log[-1][1] == pytest.approx(2.51, abs=1 / 30)  # the fade ends with the sentence
    kit.seg(scene, 1, [("b", 0.51)])
    assert scene.seg_t == pytest.approx(5.01, abs=1e-9)  # the voice's clock, not the rounded frames'
    assert abs(scene.time - 5.01) <= 1 / 30
    assert [s[1] for s in scene.subs] == ["One.", "Two."]
    assert capsys.readouterr().err == ""


def test_seg_reports_animations_longer_than_the_voice(kit, capsys):
    kit.seg(FakeScene(), 1, [("b", 2.5)])
    assert "OVERRUN line 1: 0.50 s" in capsys.readouterr().err
