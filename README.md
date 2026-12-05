# SAI + SAP: artifact

This artifact reproduces the key results of our HPCA 2027 paper:

| | What it shows | Expected (DDR4 / DDR5) |
|---|---|---|
| **Fig. 6** | SAI address mapping vs. MOP4CLXOR, secure RQA controller, no memory-side prefetcher | 1.041x / 1.080x |
| **Fig. 7** | SAP vs. the Sandbox prefetcher, both with SAI | 1.035x / 1.083x |
| **Fig. 8** | SAP + SAI vs. the prior secure design (Sandbox + MOP4CLXOR) | 1.103x / 1.172x |
| **Fig. 9** | every design relative to the non-secure baseline | SAP + SAI: 0.631x / 0.539x |
| **Table IV** | raw IPC of every program | |

(Expected values are geometric means over the 21 programs.)

Everything is driven by one script, `artifact.py`. Running it with no arguments shows where you are and what to do next.
Every step checks its inputs and, if something is wrong, says what happened and how to fix it. A run can be
stopped at any time (Ctrl-C, logout, reboot); running the same command again continues where it stopped.

The simulator code in `ramulator2/` and `ChampSim/` is the code that produced the paper's results. At the end, the
script draws your figures next to the paper's.

---

## Requirements

* **Ubuntu Linux on x86-64.** Tested on Ubuntu 24.04, and the simulators have also been built on Ubuntu 22.04.
* **Software,** installed with one command:
  ```
  sudo apt-get install -y build-essential cmake git curl python3-venv \
      libfmt-dev libcli11-dev nlohmann-json3-dev liblzma-dev libbz2-dev zlib1g-dev
  ```
* **Internet access during the build:** CMake downloads three small libraries (yaml-cpp, spdlog, argparse) from GitHub, and pip downloads matplotlib and numpy from PyPI. They go into the artifact's own Python environment (`.venv/`), which draws the figures; the system's Python packages are not used or changed.
* **Disk and memory:** 8 GB of disk (4.2 GB of traces), and about 2 GB of memory per simulation running in parallel.
* **Time:**

  | | Simulations | Time |
  |---|---|---|
  | Quick test | 36 short ones | about 10 minutes on 8 cores |
  | Full reproduction | 252 | about 430 CPU-hours |

  For the full reproduction, a 32-core server takes about a day. The longest single simulation (lbm) takes several hours, so more cores stop helping beyond about 64.
## Full run; one command

Install dependencies above!

```git clone https://github.com/jarrett-m/sai-sap-artifact.git sai-sap && cd sai-sap```

run `./artifact.py all` to do all of below, in order, in the foreground. This will first run a test suite to make sure everything is a-okay! Then the full run will start.

## Step by step
```bash
git clone https://github.com/jarrett-m/sai-sap-artifact.git sai-sap && cd sai-sap

./artifact.py check            # 1. Is this machine ready? (lists anything missing, with the install command)
./artifact.py build            # 2. Builds Ramulator2 and ChampSim (about 2-5 minutes)
./artifact.py traces           # 3. Downloads the 21 traces (4.2 GB) and verifies each by size and SHA-256
./artifact.py run --quick      # 4. Functional test, about 10 minutes
./artifact.py plot --quick     #    draws the quick test's figures: results/quick/report.html
./artifact.py run --detach     # 5. Full reproduction in the background (safe to log out)
./artifact.py status --watch   #    progress and time left, from any terminal
./artifact.py plot             # 6. Figs. 6-9 + Table IV, next to the paper's: results/full/report.html
```



### What you will see

* `run` shows a live view of the simulations. Each configuration is one row with one column per program (█ done, ▒ running, · waiting), followed by the running simulations and an estimate of the time left. The same view is kept in `results/<quick|full>/progress.txt`.
* `plot` writes the figures to `results/full/figures/` (the paper's own, drawn from our data, go to `results/paper_figures/`) and prints the numbers the paper quotes for them:
  ```
                geometric mean over programs                yours   paper
  Fig. 6  DDR4  SAI over MOP4CLXOR (no prefetcher)          1.041   1.041
  ...
  ```
  It also writes `results/full/report.html`, a single page with your figures and the paper's side by side, the numbers above, and Table IV.

### Shorter partial reproductions

`run` and `plot` work on whatever subset has finished. A figure is drawn from the programs that are done, and the comparison uses the paper's values for the same programs. To run less:

```bash
./artifact.py run --figures fig7          # only the configurations Fig. 7 needs (SAP and Sandbox)
./artifact.py run --dram DDR5             # only DDR5
./artifact.py run --programs mg roms sp   # only some programs
./artifact.py run -j 16                   # choose the number of parallel simulations
```

## Traces

The 21 programs are 11 from SPEC CPU 2017 and 10 from the NAS Parallel Benchmarks. Each simulation runs seven
copies of one program, one per core (security domain), for 10M warmup and 25M measured instructions per core.

* **Download:** `./artifact.py traces` downloads all 21 traces (4.2 GB) into `traces/` from the release
  [`traces-v1`](https://github.com/jarrett-m/sai-sap-artifact/releases/tag/traces-v1) of this repository. If you download them
  yourself, put the files, unrenamed, into `traces/`, or pass `--traces DIR` to every command.
* **SPEC traces:** these are the public DPC-3 traces. If the download from GitHub fails, `./artifact.py traces` tries the DPC-3 server.
* **NAS traces:** we generated these with the ChampSim Pin tracer (`ChampSim/tracer/pin`, driven by `tools/make_nas_traces.sh`), from NPB 3.3 serial, class C (dc: class B).
* **Checks:** `./artifact.py traces` verifies every file against the SHA-256 checksums in `artifact.py`.

## If something goes wrong

| Symptom | What to do |
|---|---|
| `check` lists missing software | run the `apt-get` line it prints, then `check` again |
| `build` fails while configuring Ramulator2 | the machine needs access to github.com; the log is `logs/build_ramulator2.log` |
| `build` fails compiling ChampSim | almost always a missing library: `./artifact.py check`. Log: `logs/build_champsim.log` |
| `build` or `plot` fails creating the plotting environment | it needs the `python3-venv` package and access to pypi.org; the log is `logs/plot_env.log`. Deleting `.venv/` and running the command again starts over |
| `traces` reports a missing or corrupt file | delete the corrupt file and run `traces` again; it downloads whatever is missing |
| A simulation fails | its output is in `results/<tier>/logs/<program>__<config>.failed`; `run` retries failed simulations the next time it is started |
| The machine runs out of memory | lower the parallelism with `-j` (each simulation needs up to about 2 GB) |
| The run was interrupted | run the same command again; finished simulations are kept |
## What is where

```
artifact.py          the one script: check, build, traces, run, status, plot
ramulator2/          Ramulator2 with our secure memory controller, SAI, SAP and Sandbox
ChampSim/            ChampSim (cores and caches), connected to Ramulator2
  configs/           the 12 memory-system configurations of Figs. 6-9
plots/               the scripts that drew the paper's figures (run by `artifact.py plot`)
paper_results/       the paper's data for Figs. 6-9 (used to draw the paper's figures next to yours)
tools/               the script used to trace the NAS benchmarks with Pin
```

### Mapping the paper to the code

The code uses some internal names that predate the paper:

| Paper | Code / config name |
|---|---|
| RQA secure memory controller | `RTA_DDR4` (`rta_ddr4_controller.cpp`). DDR5 with three requests per turn is `RTA_DDR5_S3` (`rta_ddr5_s3_controller.cpp`, configs `*_s3.yaml`); batch selection is in `scheduler/rta_ddr{4,5}_scheduler.h` |
| SAI | `SAI` mapper in `ramulator2/src/addr_mapper/impl/linear_mappers.cpp`; `v6` in config names |
| MOP4CLXOR (baseline mapping) | `MOP4CLXOR` in the same file; `mop4` in config names |
| SAP | `ramulator2/src/dram_controller/impl/prefetcher/sap_prefetcher.{h,cpp}`, with shared parts in `rta_prefetcher.{h,cpp}`; `sap8` = SAP with the 8-entry prefetch buffer |
| Sandbox | `sandbox_prefetcher.{h,cpp}`; `sbox8` in config names |
| No memory-side prefetcher | `nopf` in config names |

* **SAP's release policy:** the paper's SAP releases each prediction in the first turn that can deliver it, set in the configs by `sap_issue_policy: immediate` (the `imm` in their names). `sap_prefetcher.*` also still contains the learned release time of an earlier version of SAP. It is the code's default, but no configuration here uses it.
* **Platform settings:** the paper's platform gives each security domain its own block of physical memory and partitions the shared LLC. `artifact.py` sets this with the environment variables `CHAMPSIM_VMEM_BLOCK=7` and `CHAMPSIM_LIVELOCK_IPC=0.001`, exactly as for the paper's runs. Each log's first line records them.
* **Code not used here:** the code also contains controllers used elsewhere in the paper (DDR3, the motivation figures) or not at all (a four-request DDR5 controller, `RTA_DDR5`).

## Licenses

ChampSim is distributed under the Apache 2.0 license (`ChampSim/LICENSE`), and Ramulator2 under the MIT license (`ramulator2/LICENSE`).
