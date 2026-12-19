"""Example for the tutorial-video skill: three narration lines, one scene each.
Run from this folder: voice, render, frames, assemble (see SKILL.md)."""
from tutorial import *  # noqa: F403

MATC = BLUE_C   # colour by role: the matrix and its factors
VECC = "#E0B84C"  # the vectors


class Scene1_Problem(Scene):
    def construct(self):
        eq = MathTex(r"\mathbf{A}", r"\mathbf{x}", "=", r"\mathbf{b}", font_size=72)
        eq[0].set_color(MATC), eq[1].set_color(VECC), eq[3].set_color(VECC)
        seg(self, 0, [(Write(eq), 1.5)], end=[(FadeOut(eq), 0.6)])


class Scene2_Sizes(Scene):
    def construct(self):
        A = mat(600, 600, MATC, r"$\mathbf{A}$: $n \times n$")
        x = VGroup(Rectangle(height=3.0, width=0.2, stroke_color=VECC, fill_color=VECC, fill_opacity=0.35))
        x.add(MathTex(r"\mathbf{x}", font_size=28).next_to(x[0], DOWN, buff=0.1))  # a column: not to scale
        VGroup(A, x).arrange(RIGHT, buff=0.6)
        row = Rectangle(height=0.25, width=3.0, stroke_color=WHITE, stroke_width=3).move_to(A[0].get_top() + DOWN * 0.6)
        col = Rectangle(height=3.0, width=0.25, stroke_color=WHITE, stroke_width=3).move_to(A[0].get_left() + RIGHT * 0.6)
        n = card("n", "number of unknowns").to_edge(UP, buff=0.6)
        seg(self, 1, [([FadeIn(A), FadeIn(x)], 1.0), (FadeIn(n), 0.6), (Create(row), 0.8), (ReplacementTransform(row, col), 1.0)],
            end=[(FadeOut(VGroup(A, x, n, col)), 0.6)])


class Scene3_Factor(Scene):
    def construct(self):
        eq = MathTex(r"\mathbf{A}", "=", r"\mathbf{L}", r"\mathbf{U}", font_size=60).to_edge(UP, buff=0.8)
        eq[0].set_color(MATC), eq[2].set_color(MATC), eq[3].set_color(MATC)
        s = 2.4
        L = Polygon([0, 0, 0], [0, s, 0], [s, 0, 0], stroke_color=MATC, fill_color=MATC, fill_opacity=0.35)
        Uu = Polygon([0, s, 0], [s, s, 0], [s, 0, 0], stroke_color=MATC, fill_color=MATC, fill_opacity=0.35)
        tri = VGroup(L, Uu).arrange(RIGHT, buff=0.5).shift(DOWN * 0.6)
        ex = tag("exact", "when every leading square block of A is invertible").next_to(tri, DOWN, buff=0.5)
        seg(self, 2, [(Write(eq), 1.2), ([FadeIn(L), FadeIn(Uu)], 1.0), (FadeIn(ex), 0.6)], end=[(FadeOut(VGroup(eq, tri, ex)), 0.6)])
