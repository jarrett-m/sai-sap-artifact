"""Shared paper-figure style, matched to MICRO_2026_FS2.pdf conventions:

- terracotta palette: coral / navy / sage / sand (+ steel for 5th)
- figure title ON TOP (plain text), subtitle line for GM callouts
- per-benchmark bars sorted DESCENDING; bench labels rotated
- geomeans drawn as dashed horizontal lines + "GM=x.xxx x" text,
  not as a GMEAN bar group
- units are speedup ratios (x), baseline = 1.0 (or explicit)
- boxed axes, light dotted grid, legend below (double) or boxed inside
Column width ~3.35in, double width ~7.05in.
"""
from pathlib import Path
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

COL_W, DBL_W = 3.35, 7.05
import os
OUT = Path(os.environ.get("PAPER_OUT", Path(__file__).parent / "out"))

# terracotta family (order matters; never cycle past it)
CORAL, NAVY, SAGE, SAND, STEEL = ("#e07a5f", "#3d405b", "#81b29a",
                                  "#f2cc8f", "#5f84a2")
INK, INK2, MUTED, GRID = "#1a1a1a", "#444444", "#777777", "#cccccc"

def setup():
    plt.rcParams.update({
        "font.size": 7, "axes.titlesize": 8, "axes.labelsize": 7,
        "xtick.labelsize": 6, "ytick.labelsize": 6.5, "legend.fontsize": 6,
        "font.family": "sans-serif", "axes.linewidth": 0.6,
        "axes.edgecolor": INK2,
        "grid.color": GRID, "grid.linewidth": 0.4, "grid.linestyle": ":",
        "legend.frameon": True, "legend.edgecolor": GRID,
        "legend.framealpha": 1.0,
        "pdf.fonttype": 42, "ps.fonttype": 42,
    })

def save(fig, name):
    OUT.mkdir(exist_ok=True)
    fig.savefig(OUT / f"{name}.pdf", bbox_inches="tight")
    fig.savefig(OUT / f"{name}.png", bbox_inches="tight", dpi=200)
    print(f"wrote out/{name}.pdf (+.png)")

def box_grid(ax):
    """Boxed axes + light dotted y-grid (the draft's look)."""
    ax.grid(axis="y", zorder=0)
    ax.set_axisbelow(True)

def gm_line(ax, y, color, style="--", lw=0.8):
    ax.axhline(y, color=color, linestyle=style, linewidth=lw, zorder=2)

def gm_callout(ax, lines, loc="upper right"):
    """Stacked 'NAME GM=x.xxxx' text block inside the panel."""
    x, ha = (0.99, "right") if "right" in loc else (0.01, "left")
    y = 0.97
    for text in lines:
        ax.text(x, y, text, transform=ax.transAxes, ha=ha, va="top",
                fontsize=5.8, color=INK)
        y -= 0.085
