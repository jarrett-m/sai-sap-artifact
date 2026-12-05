"""KEY RESULTS FIGURE (double-wide) — styled after draft Fig 7.

"Speedup vs Non-Secure Baseline": two stacked panels (DDR4 top,
DDR5 bottom). Per-benchmark bars of each secure design point normalized
to the non-secure baseline (MOP4 + FR-FCFS = 1.0), benches sorted
descending by the SAP+SAI value. Series (buildup order):

  RTA nopf + MOP4 -> RTA sandbox + MOP4 -> RTA sandbox + SAI
  -> RTA SAP + SAI

Geomeans drawn as dashed horizontal lines per series with a GM=x.xxx
callout block top-right of each panel; legend below the figure mixes
the GM line keys and the series patches. All bars sit under 1.0 — the
gap to 1.0 is the price of security; each series closes more of it.
Data: final campaign 10M+25M lines files (paper_r4 / paper_r6 /
paper_r68f faithful mop4_sandbox / paper_main faithful ship arms);
missing cells render as gaps until their redo lands.
"""
import os
PD = os.environ.get("PAPER_DATA", "/home/jarrett/flexprof2/results/paper_data")
import numpy as np
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D
from matplotlib.patches import Patch
import figstyle as st
import sapdata as sd

st.setup()
SERIES = [("mop4_nopf", st.CORAL), ("mop4_sandbox", st.SAND),
          ("v6_sbox8", st.SAGE), ("v6_sap8", st.NAVY)]
BASE = "nonsecure_mop4"

# Final campaign (10M+25M, isolated platform, FAITHFUL sandbox):
# r4 = nonsecure baseline; r6 = mop4_nopf (mop4_sandbox superseded);
# r68f = faithful mop4_sandbox; main = sap8 + faithful sbox8.
import re as _re
_FIN = _re.compile(r"Simulation finished CPU \d+ instructions: \d+ cycles:"
                   r" \d+ cumulative IPC: ([\d.]+)")
_P = PD
_acc = {}
for _f in ["paper_r4b_lines.txt", "paper_r6_lines.txt",
           "paper_r68f_lines.txt", "paper_main_lines.txt"]:
    for _line in open(f"{_P}/{_f}"):
        _m = _re.match(r"(\w+?)__([\w]+)\|", _line)
        _v = _FIN.search(_line)
        if _m and _v:
            _k = (_m.group(1), _m.group(2))
            # later files override earlier (r68f mop4_sandbox replaces r6's)
            _acc.setdefault((_f, _k), []).append(float(_v.group(1)))
ipc = {}
for (_f, _k), _vals in _acc.items():
    if len(_vals) >= 7:
        ipc[_k] = sum(_vals) / len(_vals)

fig, axes = plt.subplots(1, 2, figsize=(st.DBL_W, 1.85), sharey=True)
fig.suptitle("Speedup vs Non-Secure Baseline", fontsize=8, y=1.0)
handles = []
for ax, gen in zip(axes, ["DDR4", "DDR5"]):
    ax.set_title(gen, fontsize=6.5, color=st.INK2, pad=2)
    base_c = sd.gen_cfg(BASE, gen)
    benches = [b for b in sd.BENCHES if (b, base_c) in ipc]
    if not benches:
        ax.text(0.5, 0.5, "waiting on non-secure baseline cell",
                ha="center", va="center", color=st.MUTED,
                transform=ax.transAxes, fontsize=6)
        continue
    sap_c = sd.gen_cfg("v6_sap8", gen)
    benches.sort(key=lambda b: -(ipc.get((b, sap_c), 0) / ipc[(b, base_c)]))
    x = np.arange(len(benches))
    w = 0.2
    callouts = []
    # GM over the COMMON bench set only (a series missing a bench — e.g. a
    # pending mcf redo cell — must not shift its geomean vs the others).
    common = [b for b in benches
              if all((b, sd.gen_cfg(cfg, gen)) in ipc for cfg, _ in SERIES)]
    for i, (cfg, color) in enumerate(SERIES):
        c = sd.gen_cfg(cfg, gen)
        vals = [ipc[(b, c)] / ipc[(b, base_c)] if (b, c) in ipc else np.nan
                for b in benches]
        ok = [v for v in vals if not np.isnan(v)]
        if not ok:
            print(f"[skip] {gen} {cfg}: no data yet")
            continue
        gm = sd.geomean([ipc[(b, c)] / ipc[(b, base_c)] for b in common])
        ax.bar(x + (i - 1.5) * w, vals, w, color=color, zorder=3)
        st.gm_line(ax, gm, color)
        callouts.append(f"{sd.LABELS[cfg]} GM={gm:.3f}x")
        if gen == "DDR4":
            handles += [Patch(color=color, label=sd.LABELS[cfg]),
                        Line2D([], [], color=color, ls="--", lw=0.8,
                               label=f"{sd.LABELS[cfg]} geomean")]
    st.gm_callout(ax, callouts)
    ax.set_xticks(x, benches, rotation=90)
    ax.tick_params(axis="x", labelsize=5.6)
    _lo = min(ipc[(b, sd.gen_cfg(cfg, gen))] / ipc[(b, base_c)]
              for cfg, _ in SERIES for b in benches
              if (b, sd.gen_cfg(cfg, gen)) in ipc)
    ax.set_ylim(max(0.0, _lo - 0.05), 1.05)
    st.box_grid(ax)
for _ax in axes:
    _ax.set_ylabel("Speedup vs Baseline")
if handles:
    fig.legend(handles=handles, ncols=4, loc="lower center",
               bbox_to_anchor=(0.5, -0.12), fontsize=5.5)
fig.tight_layout()
st.save(fig, "fig_key_buildup")
