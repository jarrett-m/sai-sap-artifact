"""SAI vs MOP4 AT NO PREFETCHER (single column).

Per-benchmark speedup of the SAI mapping over MOP4 on the secure RQA
controller with no memory-side prefetcher (v6_nopf / mop4_nopf,
10M+25M, mean-of-7). Two bars per benchmark (DDR4, DDR5), sorted by
DDR5; dotted lines = geomeans. Companion to fig_isolation, same style.
Data: results/paper_data/paper_r3_lines.txt (SAI no-PF) +
paper_r6_lines.txt (MOP4 no-PF).
"""
import os
PD = os.environ.get("PAPER_DATA", "/home/jarrett/flexprof2/results/paper_data")
import re
import glob
import numpy as np
import matplotlib.pyplot as plt
from collections import defaultdict
import figstyle as st
import sapdata as sd

FIN = re.compile(r"([\w]+)__([\w]+)\|Simulation finished CPU (\d+) instructions:"
                 r" \d+ cycles: \d+ cumulative IPC: ([\d.]+)")

st.setup()
raw = defaultdict(dict)
for f in ("paper_r3", "paper_r6"):
    for line in open(f"{PD}/{f}_lines.txt"):
        m = FIN.search(line)
        if m:
            raw[(m.group(1), m.group(2))][int(m.group(3))] = float(m.group(4))
ipc = {k: sum(v.values()) / 7 for k, v in raw.items() if len(v) >= 7}
d4, d5 = {}, {}
for (b, c) in ipc:
    if c == "v6_nopf" and (b, "mop4_nopf") in ipc:
        d5[b] = ipc[(b, "v6_nopf")] / ipc[(b, "mop4_nopf")]
    if c == "v6_nopf_ddr4" and (b, "mop4_nopf_ddr4") in ipc:
        d4[b] = ipc[(b, "v6_nopf_ddr4")] / ipc[(b, "mop4_nopf_ddr4")]
benches = sorted(set(d4) | set(d5), key=lambda b: -d5.get(b, 0))
gm4, gm5 = sd.geomean(d4.values()), sd.geomean(d5.values())

fig, ax = plt.subplots(figsize=(st.COL_W, 2.2))
ax.set_title("SAI Speedup over MOP4CLXOR (No Prefetcher)\n"
             f"DDR4 GM={gm4:.3f}x | DDR5 GM={gm5:.3f}x", fontsize=8)
x = np.arange(len(benches))
w = 0.38
for off, d, color, label, gm in [(-w / 2, d4, st.SAGE, "DDR4", gm4),
                                 (w / 2, d5, st.STEEL, "DDR5", gm5)]:
    ax.bar(x + off, [d.get(b, np.nan) for b in benches], w, color=color,
           zorder=3, label=label)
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
st.save(fig, "fig_mapper_nopf")
