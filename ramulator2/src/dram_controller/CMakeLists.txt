add_library(ramulator-controller OBJECT)

target_sources(
  ramulator-controller PRIVATE
  controller.h
  scheduler.h
  plugin.h
  refresh.h
  rowpolicy.h

  # --- Kept controllers: RTA family (DDR3/DDR4/DDR5) + SecMC + non-secure baseline ---
  impl/generic_dram_controller.cpp            # non-secure baseline (=1.0 reference)
  impl/rta_ddr3_controller.cpp                # DDR3 RTA  (impl: RTA_DDR3)
  impl/rta_ddr4_controller.cpp                # DDR4 RTA  (impl: RTA_DDR4)
  impl/rta_ddr5_controller.cpp                # DDR5 RTA  (impl: RTA_DDR5)
  impl/rta_ddr5_s3_controller.cpp             # DDR5 RTA, 3 slots/turn (impl: RTA_DDR5_S3)
  impl/secmc_bound_ddr45_v1_dram_controller.cpp

  # --- Kept schedulers ---
  impl/scheduler/generic_scheduler.cpp        # FRFCFS (non-secure baseline)
  impl/scheduler/secmc_bound_ddr45_v1_scheduler.cpp

  # --- Extracted RTA batch schedulers (compiled within their controller TU
  #     via #include; listed here for IDE/source tracking) ---
  impl/scheduler/rta_ddr3_scheduler.h         # DDR3
  impl/scheduler/rta_ddr4_scheduler.h         # DDR4
  impl/scheduler/rta_ddr5_scheduler.h         # DDR5

  # --- Prefetchers (shared by all RTA controllers): SAP (production) +
  #     sandbox (SOTA baseline). Retired kinds (bg_bank, old-SAP, sap2, sta,
  #     oracle, adapt) purged 2026-07-03 — superseded; in git history.
  impl/prefetcher/prefetcher_types.h
  impl/prefetcher/rta_prefetcher.h
  impl/prefetcher/rta_prefetcher.cpp
  impl/prefetcher/sandbox_prefetcher.h
  impl/prefetcher/sandbox_prefetcher.cpp
  impl/prefetcher/sap_prefetcher.h
  impl/prefetcher/sap_prefetcher.cpp


  impl/refresh/all_bank_refresh.cpp
  
  impl/rowpolicy/basic_rowpolicies.cpp

  impl/plugin/trace_recorder.cpp
  impl/plugin/cmd_counter.cpp
  impl/plugin/para.cpp
  impl/plugin/graphene.cpp
  impl/plugin/oracle_rh.cpp
  impl/plugin/twice.cpp
  impl/plugin/hydra.cpp
  impl/plugin/rrs.cpp
  impl/plugin/aqua.cpp
  impl/plugin/rfm_manager.cpp

  impl/plugin/blockhammer/blockhammer_throttler.h 
  impl/plugin/blockhammer/blockhammer_util.h 
  impl/plugin/blockhammer/blockhammer.cpp 
  impl/plugin/blockhammer/blockhammer.h 

  impl/plugin/device_config/device_config.cpp 
  impl/plugin/device_config/device_config.h 

  impl/plugin/bliss/bliss.cpp 
  impl/plugin/bliss/bliss.h 

  impl/plugin/prac/prac.cpp 
  impl/plugin/prac/prac.h 
)

target_link_libraries(
  ramulator
  PRIVATE
  ramulator-controller
)
