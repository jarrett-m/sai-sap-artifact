// Shared types for the RTA memory-side prefetchers (sandbox + bg_bank).
// These were previously nested in the DDR4/DDR5 controller class bodies; hoisting
// them here lets a single prefetcher class hierarchy serve every RTA controller.
#pragma once

#include "dram/dram.h"
#include "dram_controller/controller.h"
#include "dram_controller/scheduler.h"

#include <cstdint>
#include <deque>
#include <vector>

namespace Ramulator {

// Which AddrMapper layout the prefetcher must replicate when synthesizing a
// prefetch address (must match the top-level AddrMapper).
enum class PrefetchAddrLayout {
  RoBaRaCoCh,
  RoBaBgCoRaCh,
  MOP4CLXOR,
  FP2v6_RankXorRow,   // OLD SAI (col above rank), superseded 2026-07-21
  FP2v6b_BankLow,     // SAI: ch | rank | bg | bank | col | row, rank ^= row
  FP2v7_RankXorBg,
  FP2v8_RankBgXorRow
};

// SANDBOX (canonical Pugsley HPCA'14) constants.
static constexpr int SANDBOX_NUM_CANDIDATES = 16;
static constexpr int SANDBOX_EVAL_PERIOD = 256;
static constexpr int SANDBOX_BLOOM_BITS = 2048;
static constexpr int SANDBOX_BLOOM_WORDS = SANDBOX_BLOOM_BITS / 64;
static constexpr int SANDBOX_TOTAL_OFFSETS = 32;
static constexpr int SANDBOX_MAX_OFFSET = 16;
static constexpr int SANDBOX_CUTOFF_1 = 256;
static constexpr int SANDBOX_CYCLE_OUT = 4;

// Per-core SANDBOX state (offsets under evaluation + the shared Bloom).
struct SandboxState {
  int8_t offsets[SANDBOX_NUM_CANDIDATES];
  uint16_t scores[SANDBOX_NUM_CANDIDATES];
  bool completed[SANDBOX_NUM_CANDIDATES];
  uint64_t bloom[SANDBOX_BLOOM_WORDS];
  uint16_t eval_score;
  uint16_t eval_count;
  uint8_t eval_idx;
  uint8_t round_done;
  uint16_t round_counter;
  uint16_t last_round_seen[SANDBOX_TOTAL_OFFSETS];
};

// A synthesized prefetch plus the address-space metadata used during slot fill.
struct PfCandidate {
  Addr_t pred_key;
  Request pf;
  ReqBuffer::iterator trigger;
  int offset_lines;
};

// Everything the controller hands the prefetcher: pointers to live controller
// state (clk, rank turn, write-mode, read buffers, DRAM) plus config/geometry
// values that are constant after setup(). Built once in the controller's
// setup() and passed to make_rta_prefetcher().
struct RtaPrefetchContext {
  // Live controller state (read through pointers so the prefetcher always sees
  // the current value).
  const Clk_t* clk = nullptr;
  IDRAM* dram = nullptr;
  const int* rank_turn = nullptr;
  const std::vector<uint8_t>* is_write_mode = nullptr;
  std::vector<ReqBuffer>* read_buffer = nullptr;
  // Used by the rta staging dedup (the merged active buffer + completed-reads
  // queue). Null for sandbox/bg_bank, which never touch them.
  ReqBuffer* active_buffer = nullptr;
  std::deque<Request>* pending = nullptr;

  // Constant-after-setup identity + geometry.
  int channel_id = 0;
  int num_cores = 0;
  int num_ranks = 1;
  int turn_cycles = 21;  // full turn period (incl. gap): 21 DDR4, 46 DDR5.
                         // rotation = num_cores * num_ranks * turn_cycles.
  int slots_per_turn = 4;  // request slots per turn: 4, or 3 for RTA_DDR5_S3.
  // SAP issue-time ablation (revision, reviewers B/D): same predictor and
  // pending queue, only the due-time changes. 0 = learned (median of 8
  // gaps, default), 1 = immediate (due = now), 2 = fixed (due = now +
  // sap_fixed_delay_rot rotations). A fixed delay <= 1 rotation releases
  // at the first owning turn, i.e. behaves like immediate.
  int sap_issue_policy = 0;
  float sap_fixed_delay_rot = 2.0f;
  int pf_num_levels = 0;
  int pf_row_idx = 0;
  int pf_tx_offset = 0;
  int pf_num_channels = 1;
  int pf_col_stride_cli = 1;
  std::vector<int> pf_addr_bits;
  PrefetchAddrLayout pf_addr_layout = PrefetchAddrLayout::RoBaRaCoCh;

  // Config knobs.
  int prefetch_line_size = 64;
  int prefetch_multi_step = 1;
  int prefetch_degree = 0;
  int prefetch_cache_size = 16;
  bool prefetch_enable = true;
  bool pf_chain_enable = false;
  bool same_bg_adjacency_forbidden = true;
  bool bg_bank_sort_by_score = true;
  bool bg_bank_conf_gate = false;   // gate untriggered fills by consumption confidence

  // rta (SecureAwarePrefetcher) knobs.
  int stage_queue_cap = 16;
  Clk_t stage_max_age = 2600;
  bool stage_eager = true;
  int stage_manufacture_wmode = 1;
  int stage_untrig_conf = 6;
  bool stage_replace = false;
  bool stage_accuracy_throttle = false;  // FDP-style: throttle speculation when a core's recent PF accuracy is low
  bool stage_stride_gate = false;        // only prefetch a bank whose demand stride is confirmed (kills irregular-bench pollution)
  int stage_stride_gate_min = 2;         // required per-bank stride_conf when the gate is on
  bool stage_throttle_demand = false;    // make the accuracy throttle also curb demand-following depth (irregular-bench fix)
  bool stage_manufacture = true;         // fabricate all-PF idle-turn batches; off = original SAP (only fill real partial batches)
};

} // namespace Ramulator
