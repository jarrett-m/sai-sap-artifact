#!/usr/bin/env python3
"""SAI + SAP artifact (HPCA 2027): build, run, and plot the paper's key results.

Run it with no arguments for a guided overview, or see README.md.

    ./artifact.py check            is this machine ready?
    ./artifact.py build            build Ramulator2 + ChampSim
    ./artifact.py traces           verify (or download) the 21 workload traces
    ./artifact.py run --quick      ~10-minute functional test
    ./artifact.py run              the full reproduction of Figs. 6-9 (resumable)
    ./artifact.py status           progress of a run (also works from another terminal)
    ./artifact.py plot             draw Figs. 6-9 + Table IV, next to the paper's
    ./artifact.py all              everything above, in order

The script itself needs only the Python 3 standard library. The figures need matplotlib and
numpy, which the script installs into its own virtual environment (.venv/).
"""

import argparse
import base64
import datetime
import hashlib
import html
import json
import math
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import urllib.request
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parent
RAMULATOR = ROOT / "ramulator2"
CHAMPSIM = ROOT / "ChampSim"
BINARY = CHAMPSIM / "bin" / "champsim_berti_pythia"
CHAMPSIM_CONFIG = "champsim_config_berti_pythia.json"  # 7 cores, Berti (L1D) + Pythia (L2)
CONFIG_DIR = CHAMPSIM / "configs"                       # Ramulator2 memory-system configs
PLOTS = ROOT / "plots"
VENV = ROOT / ".venv"                                   # the script's own Python environment for the figures
PLOT_PACKAGES = ["matplotlib>=3.6", "numpy"]            # what the figure scripts need (installed into VENV)
PAPER = ROOT / "paper_results"
RESULTS = ROOT / "results"
LOGS = ROOT / "logs"
DEFAULT_TRACES = ROOT / "traces"

# Where `./artifact.py traces` downloads missing traces from: <TRACE_URL>/<file name>.
# All 21 traces are attached to the GitHub release `traces-v1` of the artifact repository.
# The SPEC CPU 2017 traces are the public DPC-3 traces and fall back to the DPC-3 server.
TRACE_URL = "https://github.com/jarrett-m/sai-sap-artifact/releases/download/traces-v1"
DPC3_URL = "https://dpc3.compas.cs.stonybrook.edu/champsim-traces/speccpu"

# --------------------------------------------------------------------------
# What is simulated
# --------------------------------------------------------------------------

# program -> (trace file, size in bytes, sha256). Each run simulates 7 copies
# of the program, one per core / security domain.
TRACES = {
    "bt": ("bt.C.champsimtrace.xz", 35553452, "7d701e9e62a4b7524309b8f13aaf3738ff2d5fa7114b69f789d2257d33b81e95"),
    "bwaves": ("603.bwaves_s-3699B.champsimtrace.xz", 34878376, "107f5d325cb4f02a144657883176767fbe3153911e37e955201fff1fc6474594"),
    "cactuBSSN": ("607.cactuBSSN_s-2421B.champsimtrace.xz", 257158316, "ae2cf28160028687bd3bdecf9135aeace9553b506d731230176087e1cee26559"),
    "cam4": ("627.cam4_s-490B.champsimtrace.xz", 394299620, "b5672afdc387d2440af55c93959f1164b23a184c3f96e7fbf2b8ec129678f60b"),
    "cg": ("cg.C.champsimtrace.xz", 5393588, "9792e8d7ea1c29f59b2993e6e6ea51fba9f28b5d2beac40ab20cc933f293887c"),
    "dc": ("dc.B.champsimtrace.xz", 4751804, "bf2c2cfa5ddc675446fd3af617c501d65fb3276119189f3dd64e7e577a2f3091"),
    "deepsjeng": ("631.deepsjeng_s-928B.champsimtrace.xz", 266293532, "a4bf5970bf96d95e35007af9772989c4eaffb9312146f0bc6a13919270400e56"),
    "ep": ("ep.C.champsimtrace.xz", 8638292, "0c0c5f604aacca33ec99141169e056afbc1ddda086ec0b124ed1cd6ca4907a39"),
    "fotonik3d": ("649.fotonik3d_s-1176B.champsimtrace.xz", 328712224, "65ad632ed3c99fdaa71888df47719a86dd019f3ccc123c810239cf5764e6732f"),
    "ft": ("ft.C.champsimtrace.xz", 32078880, "adfbc10b2ebf33c31915453d6f352f31a5619934f1e90e06ee4447248ecffffa"),
    "gcc": ("602.gcc_s-734B.champsimtrace.xz", 368694692, "a32be73c53946748a1393cca4999f374c5d9d3737a414437d81bb20ed6311bd5"),
    "is": ("is.C.champsimtrace.xz", 2070888, "c955387a29eb0a790bcdb94315651bda13e9e129864497bae1734241a514b120"),
    "lbm": ("619.lbm_s-2677B.champsimtrace.xz", 795860496, "45b25c8b671394e3158288d98dd5d280b848a964531d9a7ac4074de4153f3662"),
    "lu": ("lu.C.champsimtrace.xz", 13098100, "c3f47d49ae9bea3d240d20f262ed53f1a10bc2aaf548f4c3e97739660e0aea11"),
    "mg": ("mg.C.champsimtrace.xz", 33151628, "f5090010fd8c46efbff2864d77804bd103fda6e4b805f76d8a063a1f38a1f7d8"),
    "omnetpp": ("620.omnetpp_s-874B.champsimtrace.xz", 802283392, "4034c81a92536f75121a6c5321d5448e0b2b82a8ffb367ae4d1a60bbc5d430a0"),
    "perl": ("600.perlbench_s-570B.champsimtrace.xz", 153792992, "3de2b7a6bca0ab84023cced2176c6101adaf71279c67dfccc048a18d1f7d955e"),
    "roms": ("654.roms_s-1070B.champsimtrace.xz", 457005616, "a234cde79920a628ed0c74669c93eacd8e68459c88404fd6b0acb1b7aa0d7989"),
    "sp": ("sp.C.champsimtrace.xz", 43733472, "5990f9ce74a469f24fb6b1c4221f4d980be0515de3130fbed443a98beb561b74"),
    "ua": ("ua.C.champsimtrace.xz", 17885132, "0b323213be67653c2b0045ce752c46015f5d5cb1d0a8bb523f768a7806af25b0"),
    "xalanc": ("623.xalancbmk_s-700B.champsimtrace.xz", 160985836, "84a437aa68592584522fea1effc5a931e818d110a3d7a181979ea20b7caed4e7"),
}
PROGRAMS = list(TRACES)

# The six designs of Figs. 6-9, on each DRAM generation. The key is the name
# the paper's data and figure scripts use; the YAML is the exact
# Ramulator2 configuration the paper's results came from.
CONFIGS = [
    # (key, DRAM, short label, YAML in ChampSim/configs)
    ("nonsecure_mop4_ddr4", "DDR4", "Non-secure", "ramulator2_nonsecure_mop4_ddr4.yaml"),
    ("mop4_nopf_ddr4", "DDR4", "RQA + MOP4CLXOR", "ramulator2_rta_mop4_nopf_ddr4.yaml"),
    ("mop4_sandbox_ddr4", "DDR4", "Prior secure (RQA+MOP4CLXOR+Sandbox)", "ramulator2_rta_mop4_sandbox_ddr4.yaml"),
    ("v6_nopf_ddr4", "DDR4", "RQA + SAI", "ramulator2_rta_v6_nopf_ddr4.yaml"),
    ("v6_sbox8_ddr4", "DDR4", "RQA + SAI + Sandbox", "ramulator2_rta_v6_sbox8_ddr4.yaml"),
    ("v6_sap8_ddr4", "DDR4", "RQA + SAI + SAP (this paper)", "ramulator2_rta_v6_sap8_imm_ddr4.yaml"),
    ("nonsecure_mop4", "DDR5", "Non-secure", "ramulator2_nonsecure_mop4.yaml"),
    ("mop4_nopf", "DDR5", "RQA + MOP4CLXOR", "ramulator2_rta_mop4_nopf_s3.yaml"),
    ("mop4_sandbox", "DDR5", "Prior secure (RQA+MOP4CLXOR+Sandbox)", "ramulator2_rta_mop4_sandbox_s3.yaml"),
    ("v6_nopf", "DDR5", "RQA + SAI", "ramulator2_rta_v6_nopf_s3.yaml"),
    ("v6_sbox8", "DDR5", "RQA + SAI + Sandbox", "ramulator2_rta_v6_sbox8_s3.yaml"),
    ("v6_sap8", "DDR5", "RQA + SAI + SAP (this paper)", "ramulator2_rta_v6_sap8_imm_s3.yaml"),
]
CONFIG = {c[0]: c for c in CONFIGS}

# Which figure needs which configs (DDR5 key names; DDR4 adds "_ddr4").
FIGURES = [
    ("fig6", "fig_mapper_nopf", "Fig. 6: SAI vs. MOP4CLXOR (RQA, no memory-side prefetcher)", ["v6_nopf", "mop4_nopf"]),
    ("fig7", "fig_isolation", "Fig. 7: SAP vs. Sandbox (both with SAI)", ["v6_sap8", "v6_sbox8"]),
    ("fig8", "fig_sota", "Fig. 8: SAP + SAI vs. the prior secure design (Sandbox + MOP4CLXOR)",
     ["v6_sap8", "mop4_sandbox"]),
    ("fig9", "fig_key_buildup", "Fig. 9: RQA designs relative to the non-secure baseline",
     ["nonsecure_mop4", "mop4_nopf", "mop4_sandbox", "v6_sbox8", "v6_sap8"]),
]
# The paper's data files, as the figure scripts expect them.
DATA_FILES = {
    "paper_main": ["v6_sap8", "v6_sbox8"],
    "paper_r68f": ["mop4_sandbox"],
    "paper_r6": ["mop4_nopf"],
    "paper_r3": ["v6_nopf"],
    "paper_r4b": ["nonsecure_mop4"],
}

# Run lengths. "full" is the paper's methodology; "quick" is a short functional
# test of the whole flow (build, run, plot).
TIERS = {
    "full": dict(warmup=10_000_000, sim=25_000_000, programs=PROGRAMS,
                 what="the paper's Figs. 6-9 (21 programs x 12 configurations, 10M warmup + 25M instructions)"),
    "quick": dict(warmup=1_000_000, sim=2_000_000, programs=["bwaves", "cg", "ft"],
                  what="quick functional test (3 programs x 12 configurations, 1M warmup + 2M instructions)"),
}
CORES = 7
# The simulated platform of the paper (no code changes; see README):
#   CHAMPSIM_VMEM_BLOCK=7     each domain gets its own contiguous block of physical memory
#   CHAMPSIM_LIVELOCK_IPC     lowers ChampSim's "no progress" alarm for slow secure runs
SIM_ENV = {"CHAMPSIM_VMEM_BLOCK": "7", "CHAMPSIM_LIVELOCK_IPC": "0.001"}
GB_PER_RUN = 2.0  # memory budget per simulation when choosing the default parallelism

FINISH = re.compile(r"Simulation finished CPU (\d+) instructions: (\d+) cycles: (\d+) cumulative IPC: ([\d.]+)")

# --------------------------------------------------------------------------
# Output helpers
# --------------------------------------------------------------------------

TTY = sys.stdout.isatty()
UNICODE = (sys.stdout.encoding or "").lower().replace("-", "") in ("utf8", "utf_8")


def color(text, code):
    return f"\033[{code}m{text}\033[0m" if TTY else text


def green(t): return color(t, "32")
def red(t): return color(t, "31")
def yellow(t): return color(t, "33")
def bold(t): return color(t, "1")
def dim(t): return color(t, "2")


OK = green("✓" if UNICODE else "OK")
BAD = red("✗" if UNICODE else "X")
WARN = yellow("!")


def header(title):
    line = "─" * 72 if UNICODE else "-" * 72
    print(f"\n{bold(title)}\n{dim(line)}")


class ArtifactError(Exception):
    """An error with an explanation for the reviewer and a way to fix it."""

    def __init__(self, problem, fix=None, log=None):
        super().__init__(problem)
        self.problem, self.fix, self.log = problem, fix, log


def show_error(err):
    print(f"\n{red(bold('ERROR:'))} {err.problem}")
    if err.log and Path(err.log).exists():
        tail = Path(err.log).read_text(errors="replace").splitlines()[-25:]
        print(dim(f"--- last lines of {rel(err.log)} ---"))
        for l in tail:
            print(dim("  " + l))
        print(dim("---"))
    if err.fix:
        print(f"{bold('How to fix:')} {err.fix}")


def rel(p):
    try:
        return str(Path(p).resolve().relative_to(Path.cwd()))
    except ValueError:
        return str(p)


def fmt_time(seconds):
    seconds = max(0, int(seconds))
    if seconds < 60:
        return f"{seconds}s"
    if seconds < 3600:
        return f"{seconds // 60}m{seconds % 60:02d}s"
    if seconds < 86400:
        return f"{seconds // 3600}h{(seconds % 3600) // 60:02d}m"
    return f"{seconds // 86400}d{(seconds % 86400) // 3600:02d}h"


def mem_available_gb():
    try:
        for line in open("/proc/meminfo"):
            if line.startswith("MemAvailable:"):
                return int(line.split()[1]) / 1024 / 1024
    except OSError:
        pass
    return None


def default_jobs():
    cpus = os.cpu_count() or 1
    mem = mem_available_gb()
    by_mem = int(mem // GB_PER_RUN) if mem else cpus
    return max(1, min(cpus, by_mem))


def run_logged(cmd, log, cwd, env=None):
    """Run a command, appending all output to `log`; return the exit code."""
    with open(log, "a") as f:
        f.write(f"\n$ {' '.join(map(str, cmd))}   (in {cwd})\n")
        f.flush()
        return subprocess.call(list(map(str, cmd)), cwd=cwd, stdout=f, stderr=subprocess.STDOUT, env=env)


# --------------------------------------------------------------------------
# check
# --------------------------------------------------------------------------

APT = ("sudo apt-get install -y build-essential cmake git curl python3-venv "
       "libfmt-dev libcli11-dev nlohmann-json3-dev liblzma-dev libbz2-dev zlib1g-dev")

LIB_TEST = r"""
#include <fmt/core.h>
#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>
#include <lzma.h>
#include <bzlib.h>
#include <zlib.h>
int main() { fmt::print("{}", nlohmann::json::array().size()); return 0; }
"""


def version_of(cmd, pattern=r"(\d+)\.(\d+)"):
    try:
        out = subprocess.run(cmd, capture_output=True, text=True).stdout
    except OSError:
        return None
    m = re.search(pattern, out)
    return (int(m.group(1)), int(m.group(2))) if m else None


def cmd_check(args, quiet=False):
    header("1. Checking this machine")
    problems = []

    def item(ok, what, detail="", fix=None, warn=False):
        mark = OK if ok else (WARN if warn else BAD)
        print(f"  {mark} {what:<34} {dim(detail)}")
        if not ok and not warn:
            problems.append((what, fix))

    item(sys.version_info >= (3, 8), "Python >= 3.8", sys.version.split()[0],
         "install Python 3.8 or newer")
    item(sys.platform.startswith("linux"), "Linux", sys.platform,
         "the artifact needs Linux (Ubuntu 22.04 or 24.04)", warn=not sys.platform.startswith("linux"))

    gxx = version_of(["g++", "--version"], r"(\d+)\.(\d+)\.\d+")
    item(gxx is not None and gxx >= (10, 0), "g++ >= 10 (C++20)", ".".join(map(str, gxx)) if gxx else "not found",
         "sudo apt-get install -y build-essential  (Ubuntu 22.04 or newer ships g++ 11+)")
    cm = version_of(["cmake", "--version"])
    item(cm is not None and cm >= (3, 14), "CMake >= 3.14", ".".join(map(str, cm)) if cm else "not found",
         "sudo apt-get install -y cmake")
    item(shutil.which("make") is not None, "make", shutil.which("make") or "not found",
         "sudo apt-get install -y build-essential")
    item(shutil.which("git") is not None, "git (CMake fetches 3 libraries)", shutil.which("git") or "not found",
         "sudo apt-get install -y git")

    # The C++ libraries ChampSim needs: compile and link a tiny program.
    lib_ok, lib_err = False, ""
    if gxx:
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "t.cpp"
            src.write_text(LIB_TEST)
            p = subprocess.run(["g++", "-std=c++17", str(src), "-o", str(Path(tmp) / "t"),
                                "-llzma", "-lz", "-lbz2", "-lfmt"], capture_output=True, text=True)
            lib_ok = p.returncode == 0
            lib_err = (p.stderr.strip().splitlines() or [""])[0][:90]
    item(lib_ok, "C++ libraries for ChampSim", "fmt, CLI11, nlohmann-json, lzma, bz2, zlib" if lib_ok else lib_err,
         "sudo apt-get install -y libfmt-dev libcli11-dev nlohmann-json3-dev liblzma-dev libbz2-dev zlib1g-dev")

    # The figures are drawn in the script's own virtual environment (see plot_python).
    try:
        import ensurepip  # noqa: F401  (Ubuntu ships it in python3-venv)
        import venv  # noqa: F401
        item(True, "Python venv (for the plots)", plot_libs(VENV / "bin" / "python") or "`build` will create .venv/")
    except ImportError:
        item(False, "Python venv (for the plots)", "not installed", "sudo apt-get install -y python3-venv")

    cpus = os.cpu_count() or 1
    mem = mem_available_gb()
    free = shutil.disk_usage(ROOT).free / 1e9
    item(True, "CPU cores", str(cpus))
    item(mem is None or mem >= GB_PER_RUN, "free memory", f"{mem:.0f} GB available" if mem else "unknown",
         f"each simulation needs about {GB_PER_RUN:g} GB")
    item(free >= 8, "free disk space (>= 8 GB)", f"{free:.0f} GB",
         "the traces need 4.2 GB and the logs about 1 GB")
    print(f"\n  With these resources, `run` will use {bold(str(default_jobs()))} simulations in parallel "
          f"(change with -j).")

    if problems:
        print(f"\n{BAD} {len(problems)} problem(s). On Ubuntu 22.04/24.04 one command installs everything:\n"
              f"    {bold(APT)}")
        for what, fix in problems:
            print(f"  - {what}: {fix}")
        raise ArtifactError("this machine is missing required software (listed above).",
                            "install it, then run `./artifact.py check` again.")
    print(f"\n{OK} This machine can build and run the artifact.")


# --------------------------------------------------------------------------
# plotting environment
# --------------------------------------------------------------------------

def plot_libs(py):
    """'matplotlib X, numpy Y' if this Python can import both, else None."""
    try:
        p = subprocess.run([str(py), "-c", "import matplotlib, numpy; "
                            "print(f'matplotlib {matplotlib.__version__}, numpy {numpy.__version__}')"],
                           capture_output=True, text=True)
    except OSError:
        return None
    return p.stdout.strip() if p.returncode == 0 else None


def plot_python(rebuild=False):
    """Make sure the virtual environment for the figures exists, and return its Python.

    The figure scripts need matplotlib >= 3.6 and numpy. pip installs them into .venv/, so drawing the figures
    neither depends on nor changes the Python packages of the system (Ubuntu 22.04's matplotlib is too old)."""
    py = VENV / "bin" / "python"
    have = None if rebuild else plot_libs(py)
    if not have:
        LOGS.mkdir(exist_ok=True)
        log = LOGS / "plot_env.log"
        log.write_text("")
        print(f"  ... creating the plotting environment in {rel(VENV)}/ (pip downloads matplotlib and numpy)")
        if run_logged([sys.executable, "-m", "venv", "--clear", VENV], log, ROOT) != 0:
            raise ArtifactError("creating the Python virtual environment for the plots failed.",
                                "sudo apt-get install -y python3-venv   then run the same command again.", log)
        if run_logged([py, "-m", "pip", "install", "--disable-pip-version-check", "--only-binary=:all:",
                       *PLOT_PACKAGES], log, ROOT) != 0:
            raise ArtifactError("installing matplotlib and numpy into the plotting environment failed.",
                                "pip needs access to pypi.org. Check the log above, then run the same command again.",
                                log)
        have = plot_libs(py)
        if not have:
            raise ArtifactError(f"matplotlib and numpy do not import from {rel(VENV)}/.",
                                f"delete {rel(VENV)}/ and run the same command again.", log)
    print(f"  {OK} plotting environment is ready ({have} in {rel(VENV)}/)")
    return py


# --------------------------------------------------------------------------
# build
# --------------------------------------------------------------------------

def newest_mtime(paths):
    t = 0.0
    for base in paths:
        for p in Path(base).rglob("*"):
            if p.is_file():
                t = max(t, p.stat().st_mtime)
    return t


def cmd_build(args):
    header("2. Building the simulators (Ramulator2, then ChampSim)")
    LOGS.mkdir(exist_ok=True)
    jobs = str(args.jobs or os.cpu_count() or 4)
    lib = RAMULATOR / "libramulator.so"

    # --- Ramulator2: our secure memory controller, SAI and SAP live here.
    log = LOGS / "build_ramulator2.log"
    if not args.force and lib.exists() and lib.stat().st_mtime > newest_mtime([RAMULATOR / "src", RAMULATOR / "CMakeLists.txt"]):
        print(f"  {OK} Ramulator2 is up to date ({rel(lib)})")
    else:
        log.write_text("")
        print(f"  ... configuring Ramulator2 (CMake downloads yaml-cpp, spdlog, argparse from GitHub)")
        if run_logged(["cmake", "-S", RAMULATOR, "-B", RAMULATOR / "build", "-DCMAKE_BUILD_TYPE=Release"],
                      log, ROOT) != 0:
            raise ArtifactError("configuring Ramulator2 with CMake failed.",
                                "if the log shows a download error, this machine needs access to github.com "
                                "Otherwise run `./artifact.py check`.", log)
        print(f"  ... compiling Ramulator2 ({jobs} parallel jobs, about 2-10 minutes)")
        if run_logged(["cmake", "--build", RAMULATOR / "build", "--target", "ramulator", "-j", jobs], log, ROOT) != 0 \
                or not lib.exists():
            raise ArtifactError("compiling Ramulator2 failed.",
                                "check the compiler messages above; g++ 10 or newer is required (`./artifact.py check`).",
                                log)
        print(f"  {OK} built {rel(lib)}")

    # --- ChampSim: the core/cache model, linked against libramulator.so.
    log = LOGS / "build_champsim.log"
    log.write_text("")
    print(f"  ... configuring ChampSim ({CHAMPSIM_CONFIG})")
    if run_logged([sys.executable, "config.sh", CHAMPSIM_CONFIG], log, CHAMPSIM) != 0:
        raise ArtifactError("configuring ChampSim failed.", "see the log above.", log)
    print(f"  ... compiling ChampSim (about 2-10 minutes)")
    # (ChampSim's Makefile may print "catch.hpp: No such file" while scanning its
    #  unit tests; that is harmless, the tests are not built.)
    if run_logged(["make", "-j", jobs, "bin/champsim_berti_pythia"], log, CHAMPSIM) != 0 or not BINARY.exists():
        raise ArtifactError("compiling ChampSim failed.",
                            "usually a missing library: run `./artifact.py check` and install what it lists.", log)
    p = subprocess.run([str(BINARY), "--help"], capture_output=True, text=True, cwd=ROOT)
    if p.returncode != 0 or "libramulator" in p.stderr:
        raise ArtifactError(f"the ChampSim binary does not start: {(p.stderr or p.stdout).strip()[:300]}",
                            "rebuild with `./artifact.py build --force`.")
    print(f"  {OK} built {rel(BINARY)}")

    # --- The Python environment that `plot` draws the figures with (matplotlib, numpy).
    plot_python(rebuild=args.force)
    print(f"\n{OK} Build complete. Logs: {rel(LOGS)}/")


# --------------------------------------------------------------------------
# traces
# --------------------------------------------------------------------------

def trace_dir(args):
    return Path(getattr(args, "traces", None) or os.environ.get("ARTIFACT_TRACES") or DEFAULT_TRACES).resolve()


def sha256(path, progress=None):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 22), b""):
            h.update(chunk)
    return h.hexdigest()


def download(url, dest):
    tmp = dest.with_suffix(dest.suffix + ".part")
    with urllib.request.urlopen(url, timeout=60) as r, open(tmp, "wb") as f:
        total = int(r.headers.get("Content-Length") or 0)
        got = 0
        while True:
            chunk = r.read(1 << 20)
            if not chunk:
                break
            f.write(chunk)
            got += len(chunk)
            if TTY and total:
                print(f"\r      {100 * got / total:5.1f}% of {total / 1e6:.0f} MB", end="", flush=True)
    if TTY:
        print("\r" + " " * 40 + "\r", end="")
    tmp.rename(dest)


def cmd_traces(args, need=None):
    """Verify every needed trace (size + SHA-256); download missing ones if a source is known."""
    header("3. Checking the workload traces")
    tdir = trace_dir(args)
    tdir.mkdir(parents=True, exist_ok=True)
    stamp_file = tdir / ".verified.json"
    try:
        stamps = json.loads(stamp_file.read_text())
    except (OSError, ValueError):
        stamps = {}
    need = need or PROGRAMS
    missing, bad = [], []
    print(f"  folder: {tdir}")
    for prog in need:
        name, size, digest = TRACES[prog]
        path = tdir / name
        if not path.exists():
            urls = ([f"{TRACE_URL.rstrip('/')}/{name}"] if TRACE_URL else []) + \
                   ([f"{DPC3_URL}/{name}"] if not prog_is_nas(prog) else [])
            if args.no_download or not urls:
                missing.append(name)
                continue
            for url in urls:
                print(f"  ... downloading {name}")
                try:
                    download(url, path)
                    break
                except Exception as e:  # network errors of every kind
                    print(f"      {WARN} {url}: {e}")
            if not path.exists():
                missing.append(name)
                continue
        st = path.stat()
        key = f"{name}:{st.st_size}:{int(st.st_mtime)}"
        if stamps.get(name) == key:
            print(f"  {OK} {prog:<10} {dim(name)}")
            continue
        if st.st_size != size or sha256(path) != digest:
            bad.append(name)
            print(f"  {BAD} {prog:<10} {name}: wrong size or checksum")
            continue
        stamps[name] = key
        print(f"  {OK} {prog:<10} {dim(name)}  (checksum verified)")
    try:
        stamp_file.write_text(json.dumps(stamps, indent=1))
    except OSError:
        pass
    if missing or bad:
        lines = "\n".join(f"      {n}" for n in missing + bad)
        raise ArtifactError(
            f"{len(missing)} trace(s) missing and {len(bad)} corrupt in {tdir}:\n{lines}",
            f"run `./artifact.py traces` again: it downloads missing traces from {TRACE_URL}. Corrupt files: "
            f"delete them first. Without internet access, copy the files into {tdir}/ (or pass --traces DIR).")
    print(f"\n{OK} All {len(need)} traces are present and verified.")


NAS = {"bt", "cg", "dc", "ep", "ft", "is", "lu", "mg", "sp", "ua"}  # NAS Parallel Benchmarks (our Pin traces)


def prog_is_nas(prog):
    return prog in NAS


def traces_ready(tdir, programs):
    return all((tdir / TRACES[p][0]).exists() and (tdir / TRACES[p][0]).stat().st_size == TRACES[p][1]
               for p in programs)


# --------------------------------------------------------------------------
# run
# --------------------------------------------------------------------------

class Job:
    def __init__(self, prog, key, tier, outdir):
        self.prog, self.key, self.tier = prog, key, tier
        self.name = f"{prog}__{key}"
        self.log = outdir / f"{self.name}.log"
        self.partial = outdir / f"{self.name}.log.partial"
        self.failed = outdir / f"{self.name}.failed"
        t = TIERS[tier]
        ref = REF_TIMES.get(f"{prog}__{key}", 1800)
        self.ref = ref * (t["warmup"] + t["sim"]) / 35e6 + 20  # seconds on the paper's cluster
        self.proc = None
        self.start = None
        self.state = "pending"  # pending | running | done | failed

    @property
    def label(self):
        _, dram, short, _ = CONFIG[self.key]
        return f"{self.prog} · {dram} · {short}"


def load_ref_times():
    try:
        return json.loads((PAPER / "run_times.json").read_text())
    except (OSError, ValueError):
        return {}


REF_TIMES = load_ref_times()


def complete_log(path):
    """True iff a log holds all 7 per-core finish lines."""
    try:
        return len(FINISH.findall(Path(path).read_text(errors="replace"))) >= CORES
    except OSError:
        return False


def tier_dir(tier):
    return RESULTS / tier


def select_programs(args, tier):
    progs = TIERS[tier]["programs"]
    if args.programs:
        wanted = [p.strip() for p in ",".join(args.programs).split(",") if p.strip()]
        unknown = [p for p in wanted if p not in TRACES]
        if unknown:
            raise ArtifactError(f"unknown program(s): {', '.join(unknown)}",
                                f"choose from: {', '.join(PROGRAMS)}")
        progs = wanted
    return progs


def select_configs(args):
    keys = [c[0] for c in CONFIGS]
    if args.figures:
        want = set()
        for f in args.figures:
            fig = next((x for x in FIGURES if x[0] == f.lower()), None)
            if not fig:
                raise ArtifactError(f"unknown figure {f}", "choose from: fig6 fig7 fig8 fig9")
            for k in fig[3]:
                want |= {k, k + "_ddr4"}
        keys = [k for k in keys if k in want]
    if args.dram:
        keys = [k for k in keys if CONFIG[k][1].lower() == args.dram.lower()]
    return keys


def lock_owner(lock):
    try:
        pid = int(lock.read_text().split()[0])
        os.kill(pid, 0)
        return pid
    except (OSError, ValueError, IndexError):
        return None


class Dashboard:
    """Live progress view (redrawn in place on a terminal, plain lines otherwise)."""

    def __init__(self, jobs, tier, workers, outdir):
        self.jobs, self.tier, self.workers, self.outdir = jobs, tier, workers, outdir
        self.t0 = time.time()
        self.done_time = 0.0   # actual seconds of jobs finished in this session
        self.done_ref = 0.0    # their reference seconds
        self.last_draw = 0.0
        self.last_summary = time.time()
        self.first = True

    def calibration(self):
        return self.done_time / self.done_ref if self.done_ref > 0 else None

    def eta(self):
        c = self.calibration() or 1.0
        pending = [j.ref * c for j in self.jobs if j.state == "pending"]
        running = [max(j.ref * c - (time.time() - j.start), 0) for j in self.jobs if j.state == "running"]
        work = sum(pending) + sum(running)
        if not pending and not running:
            return 0
        return max(work / self.workers, max(pending + running))

    def lines(self):
        n = len(self.jobs)
        count = defaultdict(int)
        for j in self.jobs:
            count[j.state] += 1
        done = count["done"]
        width = 40
        filled = int(width * done / n) if n else width
        run_w = int(width * count["running"] / n) if n else 0
        full, part, empty = ("█", "▒", "░") if UNICODE else ("#", "+", ".")
        bar = green(full * filled) + yellow(part * min(run_w, width - filled)) + dim(empty * (width - filled - min(run_w, width - filled)))
        cal = self.calibration()
        eta = "finished" if done == n else (f"~{fmt_time(self.eta())} left" + ("" if cal else " (rough until the first run finishes)"))
        t = TIERS[self.tier]
        out = [bold(f"SAI + SAP artifact: {self.tier} run") + dim(f"   {t['warmup'] / 1e6:g}M warmup + {t['sim'] / 1e6:g}M instructions, 7 cores"),
               "",
               f"  {bar}  {bold(str(done))}/{n} done · {count['running']} running · "
               + (red(f"{count['failed']} failed") if count["failed"] else "0 failed")
               + f" · {eta} · elapsed {fmt_time(time.time() - self.t0)}",
               ""]
        progs = sorted({j.prog for j in self.jobs}, key=PROGRAMS.index)
        by = {(j.prog, j.key): j for j in self.jobs}
        sym = {"done": green(full), "running": yellow(part), "failed": red("x"), "pending": dim("·")}
        out.append(f"  {'':<38}{'DDR4':<{len(progs) + 3}}DDR5")
        rows = []
        for key, dram, short, _ in CONFIGS:
            if dram == "DDR4":
                rows.append((short, key, key[: -len("_ddr4")]))
        for short, k4, k5 in rows:
            cells = []
            for k in (k4, k5):
                if any((p, k) in by for p in progs):
                    cells.append("".join(sym[by[(p, k)].state] if (p, k) in by else " " for p in progs))
                else:
                    cells.append(" " * len(progs))
            out.append(f"  {short:<38}{cells[0]}   {cells[1]}")
        out.append(dim(f"  {'':<38}{full} done  {part} running  · waiting  x failed"))
        names, line = [], "  one column per program, left to right:"
        for p in progs:
            if len(line) + len(p) > 100:
                names.append(line)
                line = "   "
            line += " " + p
        out += [dim(l) for l in names + [line]]
        out.append("")
        running = [j for j in self.jobs if j.state == "running"]
        c = cal or 1.0
        if running:
            out.append(f"  Running ({len(running)} of {self.workers} workers):")
            for j in sorted(running, key=lambda j: j.start)[:14]:
                el = time.time() - j.start
                frac = min(el / (j.ref * c), 0.99)
                mini = int(frac * 10)
                out.append(f"    {j.label:<56} {fmt_time(el):>7}  {green(full * mini)}{dim(empty * (10 - mini))}")
            if len(running) > 14:
                out.append(dim(f"    ... and {len(running) - 14} more"))
        failed = [j for j in self.jobs if j.state == "failed"]
        for j in failed[:5]:
            out.append(red(f"  failed: {j.label}  -> {rel(j.failed)}"))
        out.append("")
        out.append(dim(f"  Logs: {rel(self.outdir)}/   Ctrl-C stops; run the same command again to resume."))
        return out

    def draw(self, force=False):
        now = time.time()
        if not force and now - self.last_draw < 1.0:
            return
        self.last_draw = now
        lines = self.lines()
        plain = "\n".join(re.sub(r"\033\[[0-9;]*m", "", l) for l in lines) + "\n"
        try:
            (self.outdir.parent / "progress.txt").write_text(plain)
        except OSError:
            pass
        if TTY:
            buf = "\033[H\033[2J" if self.first else "\033[H"
            buf += "".join(l + "\033[K\n" for l in lines) + "\033[J"
            sys.stdout.write(buf)
            sys.stdout.flush()
            self.first = False
        elif force or now - self.last_summary > 600:
            self.last_summary = now
            print(lines[2].strip(), flush=True)

    def event(self, text):
        if not TTY:
            print(f"[{datetime.datetime.now():%H:%M:%S}] {text}", flush=True)


def start_job(job, tdir):
    _, _, _, yaml = CONFIG[job.key]
    t = TIERS[job.tier]
    trace = tdir / TRACES[job.prog][0]
    cmd = [str(BINARY), "--hide-heartbeat", "-w", str(t["warmup"]), "-i", str(t["sim"])] + [str(trace)] * CORES
    env = {"PATH": "/usr/bin:/bin", "RAMULATOR2_YAML": str(CONFIG_DIR / yaml), **SIM_ENV}
    f = open(job.partial, "w")
    f.write(f"[artifact] program={job.prog} config={job.key} yaml={yaml} "
            + " ".join(f"{k}={v}" for k, v in SIM_ENV.items()) + "\n")
    f.write(f"[artifact] {' '.join(cmd)}\n")
    f.flush()
    job.proc = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT, cwd=ROOT, env=env, start_new_session=True)
    job.fh = f
    job.start = time.time()
    job.state = "running"


def finish_job(job, dash):
    job.fh.close()
    rc = job.proc.returncode
    elapsed = time.time() - job.start
    if rc == 0 and complete_log(job.partial):
        job.partial.rename(job.log)
        job.state = "done"
        dash.done_time += elapsed
        dash.done_ref += job.ref
        dash.event(f"done    {job.label}  ({fmt_time(elapsed)})")
    else:
        text = job.partial.read_text(errors="replace").splitlines() if job.partial.exists() else []
        reason = next((l for l in reversed(text) if re.search(r"error|violation|terminate|what\(\)|Assertion", l, re.I)),
                      f"exit code {rc}")
        job.failed.write_text(f"exit code {rc} after {fmt_time(elapsed)}\nreason: {reason}\n\n"
                              + "\n".join(text[-40:]) + "\n")
        if job.partial.exists():
            job.partial.rename(job.failed.with_suffix(".failed.log"))
        job.state = "failed"
        dash.event(f"FAILED  {job.label}: {reason}")


def cmd_run(args):
    tier = "quick" if args.quick else "full"
    outdir = tier_dir(tier) / "logs"
    outdir.mkdir(parents=True, exist_ok=True)
    if not BINARY.exists() or not (RAMULATOR / "libramulator.so").exists():
        raise ArtifactError("the simulators are not built yet.", "run `./artifact.py build` first.")
    programs = select_programs(args, tier)
    keys = select_configs(args)
    tdir = trace_dir(args)
    if not traces_ready(tdir, programs):
        raise ArtifactError(f"some traces are missing from {tdir}.",
                            "run `./artifact.py traces` to see which ones (and --traces DIR if they live elsewhere).")

    if args.detach:
        log = tier_dir(tier) / "run.log"
        argv = [a for a in sys.argv[1:] if a != "--detach"]
        with open(log, "a") as f:
            p = subprocess.Popen([sys.executable, str(Path(__file__).resolve())] + argv, stdout=f,
                                 stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, start_new_session=True, cwd=Path.cwd())
        print(f"{OK} Started in the background (pid {p.pid}); you can log out safely.\n"
              f"   Watch it:  {bold('./artifact.py status --watch' + (' --quick' if args.quick else ''))}\n"
              f"   Its output: {rel(log)}")
        return

    lock = tier_dir(tier) / "run.lock"
    owner = lock_owner(lock) if lock.exists() else None
    if owner and owner != os.getpid():
        raise ArtifactError(f"a {tier} run is already in progress (pid {owner}).",
                            f"watch it with `./artifact.py status --watch{' --quick' if args.quick else ''}`, "
                            f"or stop it with `kill {owner}`.")
    lock.write_text(f"{os.getpid()}\n")

    jobs = [Job(p, k, tier, outdir) for k in keys for p in programs]
    for j in jobs:
        if j.partial.exists():
            j.partial.unlink()  # interrupted last time: start over
        if complete_log(j.log):
            j.state = "done"
        elif j.failed.exists():
            j.failed.unlink()   # failed last time: try again
    todo = sorted([j for j in jobs if j.state == "pending"], key=lambda j: -j.ref)  # longest first
    workers = max(1, args.jobs or default_jobs())
    already = sum(j.state == "done" for j in jobs)

    if not TTY:
        print(f"{tier} run: {len(jobs)} simulations ({already} already done), {workers} in parallel.", flush=True)
    dash = Dashboard(jobs, tier, workers, outdir)
    stopping = {"flag": False}

    def on_signal(signum, frame):
        stopping["flag"] = True

    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):  # Ctrl-C, kill, lost SSH session
        signal.signal(sig, on_signal)

    try:
        queue = list(todo)
        while (queue or any(j.state == "running" for j in jobs)) and not stopping["flag"]:
            while queue and sum(j.state == "running" for j in jobs) < workers:
                start_job(queue.pop(0), tdir)
            for j in jobs:
                if j.state == "running" and j.proc.poll() is not None:
                    finish_job(j, dash)
            dash.draw()
            time.sleep(0.5)
    finally:
        running = [j for j in jobs if j.state == "running"]
        for j in running:
            try:
                os.killpg(j.proc.pid, signal.SIGTERM)
            except OSError:
                pass
        for j in running:
            try:
                j.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                os.killpg(j.proc.pid, signal.SIGKILL)
            j.fh.close()
            j.partial.unlink(missing_ok=True)
            j.state = "pending"
        dash.draw(force=True)
        lock.unlink(missing_ok=True)

    done = sum(j.state == "done" for j in jobs)
    failed = [j for j in jobs if j.state == "failed"]
    q = " --quick" if args.quick else ""
    if stopping["flag"]:
        again = "./artifact.py " + " ".join(a for a in sys.argv[1:] if a != "--detach")
        print(f"\n{WARN} Stopped. {done}/{len(jobs)} simulations are finished and saved.\n"
              f"   Resume with the same command: {bold(again)}")
        sys.exit(130)
    if failed:
        print(f"\n{BAD} {len(failed)} simulation(s) failed:")
        for j in failed:
            print(f"   {j.label}: {rel(j.failed)}")
        raise ArtifactError("some simulations failed (details in the files listed above).",
                            "re-running `./artifact.py run" + q + "` retries them. If they fail again, "
                            "please send us the .failed files.")
    print(f"\n{OK} All {len(jobs)} simulations finished. Next: {bold('./artifact.py plot' + q)}")


# --------------------------------------------------------------------------
# status
# --------------------------------------------------------------------------

def cmd_status(args):
    tier = "quick" if args.quick else "full"
    lock = tier_dir(tier) / "run.lock"
    progress = tier_dir(tier) / "progress.txt"
    while True:
        owner = lock_owner(lock) if lock.exists() else None
        if TTY and args.watch:
            sys.stdout.write("\033[H\033[2J")
        if owner and progress.exists():
            print(progress.read_text(), end="")
            print(green(f"\n  A {tier} run is in progress (pid {owner})."))
        else:
            summarize(tier)
            if args.watch:
                print(dim("\n  No run in progress."))
            break
        if not args.watch:
            break
        try:
            time.sleep(3)
        except KeyboardInterrupt:
            print()
            break


def summarize(tier):
    outdir = tier_dir(tier) / "logs"
    programs = TIERS[tier]["programs"]
    total = done = failed = 0
    print(bold(f"{tier} run: what has finished") + dim(f"   ({rel(outdir)})"))
    for key, dram, short, _ in CONFIGS:
        d = sum(complete_log(outdir / f"{p}__{key}.log") for p in programs)
        f = sum((outdir / f"{p}__{key}.failed").exists() for p in programs)
        total, done, failed = total + len(programs), done + d, failed + f
        mark = OK if d == len(programs) else (BAD if f else " ")
        print(f"  {mark} {dram} {short:<38} {d:>3}/{len(programs)}" + (red(f"  ({f} failed)") if f else ""))
    print(f"\n  {done}/{total} simulations finished" + (red(f", {failed} failed") if failed else "") + ".")


# --------------------------------------------------------------------------
# plot + compare
# --------------------------------------------------------------------------

def read_runs(tier):
    """{(program, key): {cpu: (cycles, ipc, line)}} from the finished logs of a run."""
    runs = {}
    for log in sorted((tier_dir(tier) / "logs").glob("*.log")):
        prog, key = log.name[: -len(".log")].split("__", 1)
        if key not in CONFIG:
            continue
        per = {}
        for line in log.read_text(errors="replace").splitlines():
            m = FINISH.search(line)
            if m:
                per[int(m.group(1))] = (int(m.group(3)), float(m.group(4)), line[m.start():].strip())
        if len(per) >= CORES:
            runs[(prog, key)] = per
    return runs


def read_paper(path):
    runs = defaultdict(dict)
    for f in ([path] if path.is_file() else sorted(path.glob("paper_*_lines.txt"))):
        for line in open(f):
            name, text = line.rstrip("\n").split("|", 1)
            prog, key = name.split("__", 1)
            m = FINISH.search(text)
            if m:
                runs[(prog, key)][int(m.group(1))] = (int(m.group(3)), float(m.group(4)), text)
    return {k: v for k, v in runs.items() if len(v) >= CORES}


def write_figure_data(runs, dest):
    """Write runs in the format the paper's figure scripts read."""
    dest.mkdir(parents=True, exist_ok=True)
    for fname, keys in DATA_FILES.items():
        want = set(keys) | {k + "_ddr4" for k in keys}
        with open(dest / f"{fname}_lines.txt", "w") as f:
            for (prog, key), per in sorted(runs.items()):
                if key in want:
                    for cpu in sorted(per):
                        f.write(f"{prog}__{key}|{per[cpu][2]}\n")


def draw_figures(python, data_dir, out_dir, log):
    out_dir.mkdir(parents=True, exist_ok=True)
    env = {**os.environ, "PAPER_DATA": str(data_dir), "PAPER_OUT": str(out_dir), "MPLBACKEND": "Agg",
           "PYTHONHASHSEED": "0"}
    for _, script, title, _ in FIGURES:
        if run_logged([python, f"{script}.py"], log, PLOTS, env) != 0:
            raise ArtifactError(f"drawing {title} failed.", "see the Python error in the log above.", log)


def mean_ipc(per):
    return sum(v[1] for v in per.values()) / len(per)


def geomean(xs):
    xs = list(xs)
    return math.exp(sum(math.log(x) for x in xs) / len(xs)) if xs else float("nan")


def headline_numbers(runs, programs):
    """The numbers the paper quotes for Figs. 6-9, per DRAM generation, over `programs`."""
    rows = []
    for gen, sfx in (("DDR4", "_ddr4"), ("DDR5", "")):
        def ratio(num, den):
            vals = [mean_ipc(runs[(p, num + sfx)]) / mean_ipc(runs[(p, den + sfx)]) for p in programs
                    if (p, num + sfx) in runs and (p, den + sfx) in runs]
            return geomean(vals) if vals else float("nan"), len(vals)
        rows += [
            ("Fig. 6", gen, "SAI over MOP4CLXOR (no prefetcher)", *ratio("v6_nopf", "mop4_nopf")),
            ("Fig. 7", gen, "SAP over Sandbox (SAI)", *ratio("v6_sap8", "v6_sbox8")),
            ("Fig. 8", gen, "SAP + SAI over prior secure", *ratio("v6_sap8", "mop4_sandbox")),
            ("Fig. 9", gen, "RQA + MOP4CLXOR / non-secure", *ratio("mop4_nopf", "nonsecure_mop4")),
            ("Fig. 9", gen, "Prior secure / non-secure", *ratio("mop4_sandbox", "nonsecure_mop4")),
            ("Fig. 9", gen, "RQA + SAI + Sandbox / non-secure", *ratio("v6_sbox8", "nonsecure_mop4")),
            ("Fig. 9", gen, "RQA + SAI + SAP / non-secure", *ratio("v6_sap8", "nonsecure_mop4")),
        ]
    return rows


def table4(runs, programs):
    """Table IV: mean IPC over the 7 cores, per program, + geometric mean."""
    out = []
    for gen, sfx in (("DDR4", "_ddr4"), ("DDR5", "")):
        for label, key in (("Non-secure", "nonsecure_mop4"), ("Prior secure", "mop4_sandbox"), ("SAP+SAI", "v6_sap8")):
            vals = [mean_ipc(runs[(p, key + sfx)]) if (p, key + sfx) in runs else None for p in programs]
            have = [v for v in vals if v]
            out.append((gen, label, vals, geomean(have) if len(have) == len(vals) else None))
    return out


def png_b64(path):
    return base64.b64encode(Path(path).read_bytes()).decode() if Path(path).exists() else ""


def cmd_plot(args):
    tier = "quick" if args.quick else "full"
    header(f"Drawing Figs. 6-9 and Table IV from the {tier} run")
    LOGS.mkdir(exist_ok=True)
    log = LOGS / "plot.log"
    log.write_text("")
    runs = read_runs(tier)
    if not runs:
        raise ArtifactError(f"no finished simulations in {rel(tier_dir(tier) / 'logs')}.",
                            f"run `./artifact.py run{' --quick' if args.quick else ''}` first.")
    python = plot_python()
    out = tier_dir(tier)
    write_figure_data(runs, out / "figure_data")
    draw_figures(python, out / "figure_data", out / "figures", log)
    if tier == "full":
        draw_figures(python, PAPER, RESULTS / "paper_figures", log)
    print(f"  {OK} figures: {rel(out / 'figures')}/" + ("" if tier == "quick" else
          f"   (the paper's own: {rel(RESULTS / 'paper_figures')}/)"))

    # --- the numbers the paper quotes for these figures: this run next to the paper
    programs = sorted({p for p, _ in runs}, key=PROGRAMS.index)
    mine = headline_numbers(runs, programs)
    paper_runs = read_paper(PAPER)
    theirs = headline_numbers(paper_runs, programs)
    paper_all = headline_numbers(paper_runs, PROGRAMS)
    print(f"\n  {'':<8}{'':<6}{'geometric mean over programs':<40}{'yours':>8}{'paper':>8}")
    for (fig, gen, what, v, n), (_, _, _, pv, _), (_, _, _, pa, _) in zip(mine, theirs, paper_all):
        if n:
            print(f"  {fig:<8}{gen:<6}{what:<40}{v:>8.3f}{pv:>8.3f}" + ("" if n == 21 else dim(f"   over {n} programs")))
    if tier == "quick":
        print(dim("\n  (Quick runs are about 12x shorter than the paper's, so their speedups differ from the paper's by design.\n"
                  "   The quick test shows that everything builds, runs and plots.)"))

    report = out / "report.html"
    write_report(report, tier, runs, programs, mine, theirs, paper_all)
    print(f"\n{OK} Report: {bold(rel(report))}" + ("" if tier == "quick" else "  (your figures next to the paper's)"))


def write_report(path, tier, runs, programs, mine, theirs, paper_all):
    t = TIERS[tier]
    figs = ""
    for fid, script, title, _ in FIGURES:
        mine_png = png_b64(tier_dir(tier) / "figures" / f"{script}.png")
        paper_png = png_b64(RESULTS / "paper_figures" / f"{script}.png") if tier == "full" else ""
        figs += f"<section><h2>{html.escape(title)}</h2><div class='pair'>"
        figs += f"<figure><img src='data:image/png;base64,{mine_png}'><figcaption>Your run</figcaption></figure>"
        if paper_png:
            figs += f"<figure><img src='data:image/png;base64,{paper_png}'><figcaption>Paper</figcaption></figure>"
        rows = "".join(
            f"<tr><td>{g}</td><td>{html.escape(w)}</td><td class='n'>{v:.3f}</td><td class='n'>{pv:.3f}</td>"
            f"<td class='n'>{pa:.3f}</td><td class='n'>{n}/21</td></tr>"
            for (f, g, w, v, n), (_, _, _, pv, _), (_, _, _, pa, _) in zip(mine, theirs, paper_all)
            if f == title.split(":")[0] and n)
        figs += (f"</div><table><tr><th>DRAM</th><th>Geometric mean</th><th>Yours</th><th>Paper, same programs</th>"
                 f"<th>Paper, all 21</th><th>Programs</th></tr>{rows}</table></section>")
    # Table IV: this run, and (for the full run) the paper's rows under it.
    p4 = {(g, l): (vals, gm) for g, l, vals, gm in table4(read_paper(PAPER), programs)} if tier == "full" else {}

    def t4_row(g, label, who, vals, gm):
        cells = "".join(f"<td class='n'>{'' if v is None else f'{v:.2f}'}</td>" for v in vals)
        return (f"<tr><td>{g}</td><td>{label}</td><td>{who}</td>{cells}"
                f"<td class='n'>{'' if gm is None else f'{gm:.2f}'}</td></tr>")

    trows = ""
    for g, label, vals, gm in table4(runs, programs):
        trows += t4_row(g, label, "Your run", vals, gm)
        if (g, label) in p4:
            trows += t4_row(g, label, "Paper", *p4[(g, label)])
    note = ("" if tier == "full" else
            "<p class='note'>This is the quick functional test: runs are about 12&times; shorter than the paper's, so the "
            "speedups differ from the paper's by design.</p>")
    path.write_text(f"""<!doctype html><html><head><meta charset="utf-8"><title>SAI + SAP artifact report</title>
<meta name="viewport" content="width=device-width,initial-scale=1"><style>
body{{font:15px/1.5 system-ui,sans-serif;max-width:1180px;margin:2em auto;padding:0 16px;color:#1d2433;background:#fff}}
h1{{font-size:1.6em;margin-bottom:.2em}} h2{{font-size:1.15em;margin-top:2em}} .sub{{color:#5b6475}}
.pair{{display:grid;grid-template-columns:repeat(auto-fit,minmax(380px,1fr));gap:12px}}
figure{{margin:0;border:1px solid #e3e6ec;border-radius:8px;padding:8px}} img{{width:100%}}
figcaption{{text-align:center;color:#5b6475;font-size:.9em}}
table{{border-collapse:collapse;margin-top:10px;font-size:.88em}} td,th{{border-bottom:1px solid #e3e6ec;padding:4px 8px;text-align:left}}
td.n{{text-align:right;font-variant-numeric:tabular-nums}}
.note{{background:#f4f6fa;padding:8px 12px;border-radius:6px}} .scroll{{overflow-x:auto}}
</style></head><body>
<h1>SAI + SAP: reproduced results</h1>
<p class="sub">{html.escape(tier)} run &middot; {len(runs)} simulations &middot; {t['warmup'] / 1e6:g}M warmup + {t['sim'] / 1e6:g}M
instructions per core &middot; generated {datetime.datetime.now():%Y-%m-%d %H:%M}</p>
{note}{figs}
<section><h2>Table IV: raw IPC (mean over seven cores)</h2>
<div class="scroll"><table><tr><th></th><th></th><th></th>{''.join(f'<th>{p}</th>' for p in programs)}<th>GM</th></tr>
{trows}</table></div></section></body></html>
""")


# --------------------------------------------------------------------------
# overview + all
# --------------------------------------------------------------------------

def cmd_overview(args):
    print(bold("SAI + SAP artifact (HPCA 2027)") + "  ·  reproduces the paper's key results (Figs. 6-9, Table IV)\n")
    built = BINARY.exists() and (RAMULATOR / "libramulator.so").exists()
    tdir = trace_dir(args)
    have = sum((tdir / TRACES[p][0]).exists() for p in PROGRAMS)
    quick_done = len(read_runs("quick"))
    full_done = len(read_runs("full"))
    n_quick = len(TIERS["quick"]["programs"]) * len(CONFIGS)
    n_full = len(PROGRAMS) * len(CONFIGS)
    steps = [
        ("./artifact.py check", "check this machine (compilers, libraries, memory)", None),
        ("./artifact.py build", "build Ramulator2 + ChampSim (~5 min)", built),
        ("./artifact.py traces", f"verify the 21 traces in {rel(tdir)}/  [{have}/21 present]", have == 21),
        ("./artifact.py run --quick", f"functional test, ~10 min  [{quick_done}/{n_quick} done]", quick_done == n_quick),
        ("./artifact.py plot --quick", "draw the quick test's figures -> results/quick/report.html", None),
        ("./artifact.py run --detach", f"full reproduction, ~430 CPU-hours  [{full_done}/{n_full} done]", full_done == n_full),
        ("./artifact.py plot", "Figs. 6-9 + Table IV next to the paper's -> results/full/report.html", None),
    ]
    nxt = None
    for i, (cmd, what, ok) in enumerate(steps, 1):
        mark = OK if ok else ("  " if ok is None else dim("·"))
        if ok is False and nxt is None:
            nxt = cmd
        print(f"  {mark} {i}. {bold(f'{cmd:<30}')} {what}")
    print(f"\n  Next step: {bold(nxt or './artifact.py plot')}")
    print(dim("  Every command explains what it does and how to fix problems. Details: README.md"))


def cmd_all(args):
    cmd_check(args)
    cmd_build(args)
    cmd_traces(args)
    args.quick = True
    cmd_run(args)
    cmd_plot(args)
    args.quick = False
    cmd_run(args)
    cmd_plot(args)


def main():
    p = argparse.ArgumentParser(prog="artifact.py", description=__doc__.split("\n\n")[0],
                                formatter_class=argparse.RawDescriptionHelpFormatter,
                                epilog="Run `./artifact.py` with no arguments for a guided overview.")
    sub = p.add_subparsers(dest="cmd")

    def common(sp):
        sp.add_argument("--traces", metavar="DIR", help=f"folder with the traces (default: {rel(DEFAULT_TRACES)}/)")
        return sp

    common(sub.add_parser("check", help="check that this machine can build and run the artifact"))
    b = common(sub.add_parser("build", help="build Ramulator2 and ChampSim"))
    b.add_argument("--force", action="store_true", help="rebuild even if up to date")
    b.add_argument("-j", "--jobs", type=int, help="parallel compile jobs")
    t = common(sub.add_parser("traces", help="verify (and download, if possible) the 21 traces"))
    t.add_argument("--no-download", action="store_true", help="only verify, never download")
    for name, hlp in (("run", "run the simulations (resumable)"), ("all", "check, build, traces, quick test, full run, plot")):
        r = common(sub.add_parser(name, help=hlp))
        r.add_argument("--quick", action="store_true", help="the ~10-minute functional test instead of the full runs")
        r.add_argument("-j", "--jobs", type=int, help="simulations in parallel (default: from cores and memory)")
        r.add_argument("--programs", nargs="+", help="only these programs (e.g. --programs mg lbm)")
        r.add_argument("--figures", nargs="+", help="only the configs these figures need (e.g. --figures fig7)")
        r.add_argument("--dram", choices=["DDR4", "DDR5", "ddr4", "ddr5"], help="only one DRAM generation")
        r.add_argument("--detach", action="store_true", help="keep running after you log out; watch with `status`")
        r.add_argument("--force", action="store_true", help=argparse.SUPPRESS)
        r.add_argument("--no-download", action="store_true", help=argparse.SUPPRESS)
    s = common(sub.add_parser("status", help="show the progress of a run"))
    s.add_argument("--quick", action="store_true")
    s.add_argument("--watch", action="store_true", help="refresh every few seconds")
    pl = common(sub.add_parser("plot", help="draw Figs. 6-9 + Table IV, next to the paper's"))
    pl.add_argument("--quick", action="store_true", help="plot the quick test instead of the full runs")
    args = p.parse_args()

    commands = {"check": cmd_check, "build": cmd_build, "traces": cmd_traces, "run": cmd_run,
                "status": cmd_status, "plot": cmd_plot, "all": cmd_all}
    try:
        if args.cmd is None:
            cmd_overview(args)
        else:
            commands[args.cmd](args)
    except ArtifactError as e:
        show_error(e)
        sys.exit(1)
    except KeyboardInterrupt:
        print("\nInterrupted.")
        sys.exit(130)


if __name__ == "__main__":
    main()
