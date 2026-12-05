"""Shared data layer for paper figures.

Parses results/paper_data/<cell>_lines.txt (produced by fetch_lines.sh)
into {(bench, config): mean IPC over 7 CPUs}. Numbers come from the strict
`Simulation finished CPU` lines; a job counts only when all 7 CPUs report.

Naming: SAP = Secure-Memory Aware Prefetching (our prefetcher);
SAI = Secure-Memory Aware Interleaving (our v6 address mapping).
MOP4 = the old baseline mapping. Config-key -> paper label in LABELS.
"""
import math
import re
from collections import defaultdict
from pathlib import Path

import os
DATA = Path(os.environ.get("PAPER_DATA", Path(__file__).resolve().parents[2] / "results" / "paper_data"))
FIN = re.compile(r"([\w]+)__([\w]+)\|Simulation finished CPU \d+ "
                 r"instructions: \d+ cycles: \d+ cumulative IPC: ([\d.]+)")

BENCHES = ["bt", "bwaves", "cactuBSSN", "cam4", "cg", "dc", "deepsjeng",
           "ep", "fotonik3d", "ft", "gcc", "is", "lbm", "lu", "mcf", "mg",
           "namd", "omnetpp", "perl", "roms", "sp", "ua", "xalanc"]
MIXES = ["mix2", "mix4", "mix8", "mix9", "mix10", "mix11", "mix12", "mix13"]

LABELS = {
    "nonsecure_mop4": "Non-secure (MOP4)",
    "mop4_nopf":      "RQA nopf + MOP4",
    "mop4_sandbox":   "RQA sandbox + MOP4",
    "v6_nopf":        "RQA nopf + SAI",
    "v6_sbox8":       "RQA sandbox + SAI",
    "v6_sap8":        "RQA SAP + SAI",
}

def load(cell):
    """-> {(bench, config): mean_ipc} for jobs with all 7 finish lines."""
    p = DATA / f"{cell}_lines.txt"
    if not p.exists():
        return {}
    acc = defaultdict(list)
    for line in open(p):
        m = FIN.search(line)
        if m:
            acc[(m.group(1), m.group(2))].append(float(m.group(3)))
    return {k: sum(v) / len(v) for k, v in acc.items() if len(v) >= 7}

def load_all(*cells):
    ipc = {}
    for c in cells:
        ipc.update(load(c))
    return ipc

def geomean(vals):
    vals = list(vals)
    return math.exp(sum(math.log(v) for v in vals) / len(vals)) if vals else float("nan")

def ratios(ipc, num_cfg, den_cfg, benches=BENCHES):
    """[(bench, num/den)] for benches present on both sides."""
    return [(b, ipc[(b, num_cfg)] / ipc[(b, den_cfg)])
            for b in benches if (b, num_cfg) in ipc and (b, den_cfg) in ipc]

def gen_cfg(cfg, gen):
    """DDR5 keys are bare; DDR4 adds _ddr4."""
    return cfg if gen == "DDR5" else f"{cfg}_ddr4"

FIN_CPU = re.compile(r"([\w]+)__([\w]+)\|Simulation finished CPU (\d+) "
                     r"instructions: \d+ cycles: \d+ cumulative IPC: ([\d.]+)")

def load_percpu(cell):
    """-> {(name, config): {cpu: ipc}} keeping per-CPU values (for mixes:
    CPU i runs MIXES[name][i])."""
    p = DATA / f"{cell}_lines.txt"
    out = defaultdict(dict)
    if not p.exists():
        return out
    for line in open(p):
        m = FIN_CPU.search(line)
        if m:
            out[(m.group(1), m.group(2))][int(m.group(3))] = float(m.group(4))
    return {k: v for k, v in out.items() if len(v) >= 7}

# mix compositions (CPU i runs member i) — keep in sync with
# scripts/champsim/run_champsim_4bar.py MIXES
MIX_MEMBERS = {
    "mix1":  ["omnetpp", "cam4", "cactuBSSN", "mcf", "lu", "gcc", "is"],
    "mix2":  ["cam4", "ft", "cg", "lu", "sp", "xalanc", "perl"],
    "mix3":  ["cactuBSSN", "xalanc", "omnetpp", "bwaves", "ua", "cg", "mcf"],
    "mix4":  ["lu", "gcc", "ep", "omnetpp", "xalanc", "roms", "fotonik3d"],
    "mix5":  ["perl", "fotonik3d", "mcf", "cg", "cam4", "namd", "cactuBSSN"],
    "mix6":  ["cactuBSSN", "bwaves", "lbm", "dc", "ua", "fotonik3d", "mcf"],
    "mix7":  ["omnetpp", "mg", "cg", "perl", "ep", "bt", "mcf"],
    "mix8":  ["lu", "perl", "dc", "sp", "gcc", "omnetpp", "xalanc"],
    "mix9":  ["mg", "is", "cam4", "perl", "lbm", "dc", "bwaves"],
    "mix10": ["is", "cactuBSSN", "lu", "ft", "deepsjeng", "lbm", "cg"],
    "mix11": ["bwaves", "ua", "gcc", "omnetpp", "bt", "lbm", "dc"],
    "mix12": ["cactuBSSN", "bt", "roms", "deepsjeng", "fotonik3d", "ft", "is"],
    "mix13": ["ua", "bwaves", "cactuBSSN", "mg", "sp", "ep", "cam4"],
}
