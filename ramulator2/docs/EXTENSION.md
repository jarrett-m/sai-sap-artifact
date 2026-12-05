# SecMC-Bound DDR4/DDR5 Extension Notes

This file tracks non-core changes needed so the simulator can instantiate and run the new SecMC-Bound DDR4/DDR5 components.

## Applied in this increment

1. Build registration in [src/dram_controller/CMakeLists.txt](/home/jarrett/flexprof2/ramulator2/src/dram_controller/CMakeLists.txt)
- Added controller source:
  - `impl/secmc_bound_ddr45_v1_dram_controller.cpp`
- Added scheduler source:
  - `impl/scheduler/secmc_bound_ddr45_v1_scheduler.cpp`

2. New runnable smoke config
- Added [testing_secmc_bound_ddr45_v1_smoke.yaml](../../scripts/ramulator2/configs/testing/testing_secmc_bound_ddr45_v1_smoke.yaml)
- Purpose: instantiate `SecMCBoundDDR45V1` + `SecMCBoundDDR45V1Scheduler` without touching existing SecMC configs.

## Not required in this increment

- No interface changes in:
  - `src/dram_controller/controller.h`
  - `src/dram_controller/scheduler.h`
  - `src/base/request.h`
- No changes to memory-system wiring (`GenericDRAMSystem`) were needed.

## Potential future extension points (pending your review when needed)

1. Add richer per-request metadata fields in `Request` if we outgrow `scratchpad[4]`.
2. Add dedicated stats schema for leakage-bound reporting (per-domain `m`, `N`, period transitions).
3. Add controller/plugin hooks for refresh-aware `offset_refresh` modeling.
