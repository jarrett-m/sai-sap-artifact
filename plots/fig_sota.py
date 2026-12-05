"""TRUE-SOTA HEAD-TO-HEAD (single column).

"SAP + SAI Speedup over the Prior Secure SOTA": per-benchmark speedup of
our full system (RTA + SAP + SAI mapping) over the strongest prior
secure design point (RTA + Sandbox on its original MOP4 mapping,
faithful HPCA'14 mechanism incl. prefetch-ahead, per Shafiee MICRO'15).
Unlike fig_isolation (which isolates the prefetcher at matched mapping),
this is the end-to-end system claim: both co-designed pieces vs prior
art as published. Two bars per benchmark (DDR4 sage, DDR5 steel),
sorted descending by DDR5; dashed lines = geomeans.
Data: paper_main_lines (v6_sap8 arms, 10M+25M) + paper_r68f_lines
(faithful mop4_sandbox arms); missing redo cells render as gaps.
"""
import os
PD = os.environ.get("PAPER_DATA", "/home/jarrett/flexprof2/results/paper_data")
import re
import numpy as np
import matplotlib.pyplot as plt
import figstyle as st
import sapdata as sd

FILES = [PD + "/paper_main_lines.txt",
         PD + "/paper_r68f_lines.txt",
         PD + "/paper_r6_lines.txt"]
FIN = re.compile(r"([\w]+)__([\w]+)\|Simulation finished CPU (\d+) instructions:"
                 r" \d+ cycles: \d+ cumulative IPC: ([\d.]+)")

st.setup()
from collections import defaultdict
raw = defaultdict(dict)
for path in FILES:
    for line in open(path):
        m = FIN.search(line)
        if m:
            raw[(m.group(1), m.group(2))][int(m.group(3))] = float(m.group(4))
ipc = {k: sum(v.values()) / len(v) for k, v in raw.items() if len(v) >= 7}

d4, d5 = {}, {}
for b in {b for b, _ in ipc}:
    if (b, "v6_sap8_ddr4") in ipc and (b, "mop4_sandbox_ddr4") in ipc:
        d4[b] = ipc[(b, "v6_sap8_ddr4")] / ipc[(b, "mop4_sandbox_ddr4")]
    if (b, "v6_sap8") in ipc and (b, "mop4_sandbox") in ipc:
        d5[b] = ipc[(b, "v6_sap8")] / ipc[(b, "mop4_sandbox")]
benches = sorted(set(d4) | set(d5), key=lambda b: -d5.get(b, 0))
gm4, gm5 = sd.geomean(list(d4.values())), sd.geomean(list(d5.values()))

fig, ax = plt.subplots(figsize=(st.COL_W, 2.2))
ax.set_title("SAP+SAI Speedup over Sandbox+MOP4CLXOR\n"
             f"DDR4 GM={gm4:.3f}x | DDR5 GM={gm5:.3f}x", fontsize=8)
x = np.arange(len(benches))
w = 0.38
for off, d, color, label, gm in [(-w / 2, d4, st.SAGE, "DDR4", gm4),
                                 (w / 2, d5, st.STEEL, "DDR5", gm5)]:
    vals = [d.get(b, np.nan) for b in benches]
    ax.bar(x + off, vals, w, color=color, zorder=3, label=label)
    st.gm_line(ax, gm, color, style=":")
ax.axhline(1.0, color=st.MUTED, lw=0.7, ls="--")
ax.set_xticks(x, benches, rotation=90)
ax.tick_params(axis="x", labelsize=6.4)
ax.tick_params(axis="y", labelsize=7)
ax.set_ylabel("Speedup", fontsize=7.5)
lo = min(min(d4.values(), default=1), min(d5.values(), default=1))
ax.set_ylim(lo - 0.05, None)
ax.legend(loc="upper right", fontsize=6.5)
st.box_grid(ax)
fig.tight_layout()
st.save(fig, "fig_sota")
