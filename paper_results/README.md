# The paper's data for Figs. 6-9 and Table IV

These are the per-core results of the 252 simulations behind the paper's figures, in the format the figure scripts in
`../plots/` read. Each line is `<program>__<config>|<ChampSim's final line for one core>`, seven lines (cores) per
simulation.

| File | Configurations (DDR5 name; the DDR4 one adds `_ddr4`) |
|---|---|
| `paper_main_lines.txt` | `v6_sap8` (RQA + SAI + SAP), `v6_sbox8` (RQA + SAI + Sandbox) |
| `paper_r68f_lines.txt` | `mop4_sandbox` (prior secure design: RQA + MOP4CLXOR + Sandbox) |
| `paper_r6_lines.txt` | `mop4_nopf` (RQA + MOP4CLXOR) |
| `paper_r3_lines.txt` | `v6_nopf` (RQA + SAI) |
| `paper_r4b_lines.txt` | `nonsecure_mop4` (non-secure baseline) |

The values are from x86-64 machines. Other architectures can give slightly different results for a few programs.

* `run_times.json`: how long each simulation took on our cluster, used only for the time estimates in `./artifact.py run`.

`./artifact.py plot` draws the paper's figures from these files (into `results/paper_figures/`) and puts them next to
yours in the report.
