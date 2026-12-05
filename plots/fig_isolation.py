"""ISOLATION HEAD-TO-HEAD (single column).

"SAP Speedup over Sandbox under Complete Isolation": per-benchmark
speedup of SAP over sandbox at matched PF-cache 8, on the side-channel-
free platform (fix/mix-isolation: private pages, LLC TDM, hard MSHR
quota, per-VM staging, accepted-only training, full completion drain).
Two bars per benchmark (DDR4 sage, DDR5 steel), sorted descending by
DDR5; dotted lines = geomeans. Companion to fig_headtohead (stock
platform): the margin survives complete isolation intact, with
zero losing benchmarks on either generation.
Data: final campaign paper_r1 (SAP) + paper_r1f (FAITHFUL sandbox,
HPCA'14 prefetch-ahead included), 10M+25M, isolated platform, 23 benches.
"""
import os
PD = os.environ.get("PAPER_DATA", "/home/jarrett/flexprof2/results/paper_data")
import re
import glob
import numpy as np
import matplotlib.pyplot as plt
import figstyle as st
import sapdata as sd

LINES = PD + "/paper_main_lines.txt"
FIN = re.compile(r"([\w]+)__([\w]+)\|Simulation finished CPU (\d+) instructions:"
                 r" \d+ cycles: \d+ cumulative IPC: ([\d.]+)")

st.setup()
from collections import defaultdict
raw = defaultdict(dict)
for line in open(LINES):
    m = FIN.search(line)
    if m:
        raw[(m.group(1), m.group(2))][int(m.group(3))] = float(m.group(4))
ipc = {k: sum(v.values()) / 7 for k, v in raw.items() if len(v) >= 7}
d4, d5 = {}, {}
for b in {b for b, _ in ipc} & set(sd.BENCHES):   # singles only, no mixes
    if (b, "v6_sap8_ddr4") in ipc and (b, "v6_sbox8_ddr4") in ipc:
        d4[b] = ipc[(b, "v6_sap8_ddr4")] / ipc[(b, "v6_sbox8_ddr4")]
    if (b, "v6_sap8") in ipc and (b, "v6_sbox8") in ipc:
        d5[b] = ipc[(b, "v6_sap8")] / ipc[(b, "v6_sbox8")]
benches = sorted(set(d4) | set(d5), key=lambda b: -d5.get(b, 0))
gm4, gm5 = sd.geomean(d4.values()), sd.geomean(d5.values())

fig, ax = plt.subplots(figsize=(st.COL_W, 2.2))   # single column
ax.set_title("SAP Speedup over Sandbox (SAI Mapping)\n"
             f"DDR4 GM={gm4:.3f}x | DDR5 GM={gm5:.3f}x", fontsize=8)
x = np.arange(len(benches))
w = 0.38
for off, d, color, label, gm in [(-w / 2, d4, st.SAGE, "DDR4", gm4),
                                 (w / 2, d5, st.STEEL, "DDR5", gm5)]:
    vals = [d.get(b, np.nan) for b in benches]
    ax.bar(x + off, vals, w, color=color, zorder=3, label=label)
    st.gm_line(ax, gm, color, style=":")
ax.set_xticks(x, benches, rotation=90)
ax.tick_params(axis="x", labelsize=6.4)
ax.tick_params(axis="y", labelsize=7)
ax.set_ylabel("Speedup", fontsize=7.5)
lo = min(min(d4.values()), min(d5.values()))
ax.set_ylim(lo - 0.05, None)
ax.legend(loc="upper right", fontsize=6.5)
st.box_grid(ax)
fig.tight_layout()
st.save(fig, "fig_isolation")
