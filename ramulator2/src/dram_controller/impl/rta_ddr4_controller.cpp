
#include "dram/dram.h"
#include "dram/lambdas.h"
#include "dram_controller/controller.h"
#include "dram_controller/plugin.h"
#include "dram_controller/refresh.h"
#include "dram_controller/rowpolicy.h"
#include "dram_controller/scheduler.h"
#include "base/exception.h"
#include "memory_system/memory_system.h"

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "dram_controller/impl/scheduler/rta_ddr4_scheduler.h"
#include "dram_controller/impl/prefetcher/rta_prefetcher.h"
namespace Ramulator {

// =============================================================================
// 1. RtaDdr4Scheduler Declaration & Definition
// =============================================================================


// =============================================================================
// 2. RtaDdr4Controller Definition
// =============================================================================

class RtaDdr4Controller final : public IDRAMController, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IDRAMController, RtaDdr4Controller, "RTA_DDR4", "RTA DDR4 Controller.")

private:
  std::deque<Request> pending;

  // MERGED: This now holds everything waiting for Column Commands (CAS)
  ReqBuffer m_active_buffer;

  std::vector<ReqBuffer> m_read_buffer;
  std::vector<ReqBuffer> m_write_buffer;
  ReqBuffer m_priority_buffer;

  std::deque<Request> m_planned_batch;
  // REMOVED: m_non_act_queue (It is just m_active_buffer)

  std::map<int, Clk_t> m_bank_earliest_cas_time;

  // Latency between ACT and CAS (usually tRCD)
  int m_tRCD = 0;

  int m_rank_turn = 0;
  int m_current_core = 0;
  Clk_t m_turn_start_clk = 0;
  bool m_batch_created_this_turn = false;

  const Clk_t CYCLES_PER_TURN = 16;
  const Clk_t CYCLES_PER_GAP = 5;

  float m_wr_low_watermark = 0.2f;
  float m_wr_high_watermark = 0.8f;
  std::vector<uint8_t> m_is_write_mode;
  size_t m_num_cores = 0;

  RtaDdr4Scheduler *m_scheduler = nullptr;
  IScheduler *m_base_scheduler = nullptr;
  IRefreshManager *m_refresh = nullptr;
  std::vector<IControllerPlugin *> m_plugins;

  size_t s_num_read_reqs = 0;
  size_t s_num_write_reqs = 0;
  size_t s_read_latency = 0;
  // Shared CAS-buffer depth telemetry: the RTA invariant is that reads complete
  // in-turn, so the active buffer should stay ~<= MAX_REQS_PER_TURN (one turn
  // deep). A prefetcher that drives it deeper is spilling reads into later turns
  // (cross-turn service = TDM bandwidth theft). Sampled once per cycle.
  size_t s_actbuf_max = 0;
  size_t s_actbuf_sum = 0;
  size_t s_actbuf_samples = 0;
  size_t s_actbuf_over_turn = 0;   // cycles with depth > 4 (deeper than one turn)
  // Definitive cross-turn-spill check: at each turn boundary the shared CAS
  // buffer MUST be empty — a residual read is carried into the NEXT core's turn.
  size_t s_turn_flips = 0;
  size_t s_turn_carryover_events = 0;  // flips where active buffer was non-empty
  size_t s_turn_carryover_reads = 0;   // total reads carried across boundaries
  size_t s_turn_carryover_max = 0;
  size_t s_fallback_reqs = 0;   // requests with out-of-range source_id, scattered by addr%cores
  size_t s_fallback_writes = 0; // ...of which writes

  // --- Per-CPU prefetcher ---
  // Prefetcher kinds:
  //   NEXTLINE — baseline +col_stride per trigger; no missing-BG fill.
  //   BG_BANK  — novel: tracks per-(core, rank, bg, BANK) anchors with
  //              confidence + freshness + learned stride; for each missing
  //              BG slot in a partial batch picks the highest-confidence
  //              fresh bank as the anchor; per-trigger nextline candidates
  //              also emitted. Strict superset of the pruned CROSS_BG.
  //   SANDBOX  — Pugsley et al. HPCA'14 (kept as the prior-art comparison
  //              point; not part of our per-VM oracle).
  //
  // pf_chain_enable is an orthogonal modifier: when a demand HITS the PF
  // cache, emit one more +col_stride prefetch into the same (core, rank)
  // read buffer — extends a confirmed stream by one step per hit.
  //
  // Pruned 2026-05-28: CROSS_BG (subsumed by BG_BANK — per-bank state
  // strictly broader), ROW_AHEAD (timing-incompatible: predicts a different
  // row on the same bank, which physically requires PRE+ACT but the FP2
  // slot model allows only one ACT per slot; assert trips correctly).
  // Earlier prune (2026-05-23): stride_fixed, stride_learn/BOP-lite,
  // multi_offset, stride_detect, nextline_plus, turn_cycle, idle_prefetch.
  // --- Per-CPU prefetcher (sandbox + bg_bank) ---
  // State + logic live in impl/prefetcher/ (RtaPrefetcher hierarchy). The
  // controller keeps only the config/geometry it parses to build the context.
  bool m_prefetch_enable = true;
  int m_prefetch_cache_size = 16;
  int m_prefetch_degree = 0;
  int m_prefetch_multi_step = 1;
  int m_prefetch_line_size = 64;
  int m_num_ranks = 1;
  std::string m_prefetcher_kind = "bg_bank";

  int m_pf_num_levels = 0;
  int m_pf_row_idx = 0;
  int m_pf_tx_offset = 0;
  int m_pf_num_channels = 1;
  int m_pf_col_stride_cli = 1;
  PrefetchAddrLayout m_pf_addr_layout = PrefetchAddrLayout::RoBaRaCoCh;
  std::vector<int> m_pf_addr_bits;
  bool m_pf_chain_enable = false;
  bool m_dump_demand_seq = false;
  std::ofstream m_dump_demand_file;
  // Non-interference evidence (revision, reviewers B/C): when CHAMPSIM_CMD_TRACE
  // is set, log every DRAM command issued for core CHAMPSIM_CMD_TRACE_CORE.
  std::ofstream m_cmd_trace;
  int m_cmd_trace_core = -1;

  std::unique_ptr<RtaPrefetcher> m_prefetcher;

  struct BankHistory {
    long cycle;
    int cmd_id;
    int row;
    std::string description;
    int cpu;
    int bg;
    int bank;
  };

  std::map<int, BankHistory> m_debug_bank_history;

  // Helper to generate key
  int get_bank_id(int rank, int bg, int bank) { return (rank * 10000) + (bg * 100) + bank; }

public:
  void init() override {
    m_wr_low_watermark = param<float>("wr_low_watermark").default_val(0.2f);
    m_wr_high_watermark = param<float>("wr_high_watermark").default_val(0.8f);
    m_prefetch_enable = param<bool>("prefetch_enable").default_val(true);
    int pf_size = param<int>("prefetch_cache_size").default_val(16);
    m_prefetch_cache_size = pf_size > 1 ? pf_size : 1;
    int pf_degree = param<int>("prefetch_degree").default_val(0);
    m_prefetch_degree = pf_degree > 0 ? pf_degree : 0;
    int pf_multi = param<int>("prefetch_multi_step").default_val(3);
    if (pf_multi < 1) pf_multi = 1;
    if (pf_multi > 8) pf_multi = 8;
    m_prefetch_multi_step = pf_multi;
    int pf_line_size = param<int>("prefetch_line_size").default_val(64);
    m_prefetch_line_size = pf_line_size > 0 ? pf_line_size : 64;

    // Prefetcher variant: bg_bank (default, our work) or sandbox (canonical
    // Pugsley HPCA'14 + Shafiee MICRO'15 §5). The concrete prefetcher object is
    // built in setup() once geometry is known.
    m_prefetcher_kind = param<std::string>("prefetcher_kind").default_val("bg_bank");
    m_rowpolicy = create_child_ifce<IRowPolicy>();
    m_base_scheduler = create_child_ifce<IScheduler>();
    m_scheduler = dynamic_cast<RtaDdr4Scheduler *>(m_base_scheduler);

    if (!m_scheduler) {
      throw std::runtime_error("RTA_DDR4 controller requires 'RTA_DDR4_Scheduler'!");
    }

    m_refresh = create_child_ifce<IRefreshManager>();

    if (m_config["plugins"]) {
      YAML::Node plugin_configs = m_config["plugins"];
      for (YAML::iterator it = plugin_configs.begin(); it != plugin_configs.end(); ++it) {
        m_plugins.push_back(create_child_ifce<IControllerPlugin>(*it));
      }
    }
  };

  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    m_dram = memory_system->get_ifce<IDRAM>();
    m_num_cores = frontend->get_num_cores();
    m_read_buffer.resize(m_num_cores);
    m_write_buffer.resize(m_num_cores);
    m_is_write_mode.resize(m_num_cores, 0);
    m_num_ranks = m_dram->get_level_size("rank");
    if (m_num_ranks <= 0)
      m_num_ranks = 1;
    // PF cache, bg_bank anchors, and sandbox state are owned + sized by the
    // prefetcher object (built below once geometry is known).

    // Cache the per-level bit widths so prefetches can be mapped onto the
    // correct (rank, bg, bank, row, col) the same way RoBaRaCoCh would.
    const auto &org_count = m_dram->m_organization.count;
    m_pf_num_levels = (int)org_count.size();
    m_pf_addr_bits.assign(m_pf_num_levels, 0);
    for (int i = 0; i < m_pf_num_levels; ++i)
      m_pf_addr_bits[i] = calc_log2(org_count[i]);
    if (m_pf_num_levels > 0)
      m_pf_addr_bits[m_pf_num_levels - 1] -= calc_log2(m_dram->m_internal_prefetch_size);
    int tx_bytes = m_dram->m_internal_prefetch_size * m_dram->m_channel_width / 8;
    m_pf_tx_offset = calc_log2(tx_bytes);
    m_pf_row_idx = m_dram->m_levels("row");
    m_pf_num_channels = m_dram->get_level_size("channel");
    if (m_pf_num_channels <= 0)
      m_pf_num_channels = 1;
    // YAML can override the same-row column stride to match alternative
    // address mappers (e.g., RoBaCoBgRaCh interleaves rank/bg in the low
    // bits, so the per-(rank,bg,bank,row) column stride is
    // channels*ranks*bgs).
    int param_stride = param<int>("prefetch_col_stride_cli").default_val(0);
    if (param_stride > 0) {
      m_pf_col_stride_cli = param_stride;
    } else {
      m_pf_col_stride_cli = m_pf_num_channels;
    }
    m_pf_chain_enable = param<bool>("pf_chain_enable").default_val(true);
    if (const char* tp = std::getenv("CHAMPSIM_CMD_TRACE"); tp && *tp) {
      const char* tc = std::getenv("CHAMPSIM_CMD_TRACE_CORE");
      m_cmd_trace_core = (tc && *tc) ? std::atoi(tc) : 0;
      m_cmd_trace.open(std::string(tp) + "_ch" + std::to_string(m_channel_id) + ".csv");
      m_cmd_trace << "clk,cmd,rank,bg,bank,row,col,is_pf\n";
    }
    m_dump_demand_seq = param<bool>("dump_demand_seq").default_val(false);
    if (m_dump_demand_seq) {
      std::string base = param<std::string>("demand_seq_path").default_val("/tmp/demand_seq");
      std::string path = base + "_ch" + std::to_string(m_channel_id) + ".csv";
      m_dump_demand_file.open(path);
      m_dump_demand_file << "clk,core,key,rank,bg,bank,row,col\n";
    }
    // Address-mapper layout for prefetch bit slicing. Must match the
    // AddrMapper used at the top-level config or the row-match check sees
    // wrong (rank, bg, bank, row) values for the synthesized prefetch.
    std::string layout_str =
        param<std::string>("prefetch_address_layout").default_val("RoBaRaCoCh");
    if (layout_str == "RoBaBgCoRaCh")
      m_pf_addr_layout = PrefetchAddrLayout::RoBaBgCoRaCh;
    else if (layout_str == "MOP4CLXOR")
      m_pf_addr_layout = PrefetchAddrLayout::MOP4CLXOR;
    else if (layout_str == "FP2v6_RankXorRow")   // OLD SAI (pre-2026-07-21)
      m_pf_addr_layout = PrefetchAddrLayout::FP2v6_RankXorRow;
    else if (layout_str == "SAI" || layout_str == "FP2v6b_BankLow")
      m_pf_addr_layout = PrefetchAddrLayout::FP2v6b_BankLow;
    else if (layout_str == "FP2v7_RankXorBg")
      m_pf_addr_layout = PrefetchAddrLayout::FP2v7_RankXorBg;
    else if (layout_str == "FP2v8_RankBgXorRow")
      m_pf_addr_layout = PrefetchAddrLayout::FP2v8_RankBgXorRow;
    else
      m_pf_addr_layout = PrefetchAddrLayout::RoBaRaCoCh;

    m_tRCD = m_dram->m_timing_vals("nRCD");

    // Build the prefetcher context (pointers to live controller state + the
    // config/geometry parsed above) and instantiate the selected prefetcher.
    // DDR4 (nCCDL > nBL) always forbids same-BG slot adjacency and iterates
    // missing BGs linearly (no score sort).
    RtaPrefetchContext ctx;
    ctx.clk = &m_clk;
    ctx.dram = m_dram;
    ctx.rank_turn = &m_rank_turn;
    ctx.is_write_mode = &m_is_write_mode;
    ctx.read_buffer = &m_read_buffer;
    ctx.channel_id = m_channel_id;
    ctx.num_cores = (int)m_num_cores;
    ctx.num_ranks = m_num_ranks;
    ctx.turn_cycles = (int)(CYCLES_PER_TURN + CYCLES_PER_GAP);
    {
      std::string pol = param<std::string>("sap_issue_policy").default_val("learned");
      if (pol == "learned") ctx.sap_issue_policy = 0;
      else if (pol == "immediate") ctx.sap_issue_policy = 1;
      else if (pol == "fixed") ctx.sap_issue_policy = 2;
      else throw ConfigurationError("sap_issue_policy must be learned, immediate, or fixed");
      ctx.sap_fixed_delay_rot = param<float>("sap_fixed_delay_rot").default_val(2.0f);
    }
    ctx.pf_num_levels = m_pf_num_levels;
    ctx.pf_row_idx = m_pf_row_idx;
    ctx.pf_tx_offset = m_pf_tx_offset;
    ctx.pf_num_channels = m_pf_num_channels;
    ctx.pf_col_stride_cli = m_pf_col_stride_cli;
    ctx.pf_addr_bits = m_pf_addr_bits;
    ctx.pf_addr_layout = m_pf_addr_layout;
    ctx.prefetch_line_size = m_prefetch_line_size;
    ctx.prefetch_multi_step = m_prefetch_multi_step;
    ctx.prefetch_degree = m_prefetch_degree;
    ctx.prefetch_cache_size = m_prefetch_cache_size;
    ctx.prefetch_enable = m_prefetch_enable;
    ctx.pf_chain_enable = m_pf_chain_enable;
    ctx.same_bg_adjacency_forbidden = true;
    ctx.bg_bank_sort_by_score = param<bool>("bg_bank_sort_by_score").default_val(true);
    ctx.bg_bank_conf_gate = param<bool>("bg_bank_conf_gate").default_val(false);
    // SAP staging context — parity with RTA_DDR5 so the prefetcher (esp. SAP)
    // behaves identically; only the DRAM timing differs between the controllers.
    ctx.active_buffer = &m_active_buffer;
    ctx.pending = &pending;
    ctx.stage_queue_cap = param<int>("stage_queue_cap").default_val(16);
    ctx.stage_max_age = (Clk_t)param<int>("stage_max_age").default_val(2600);
    ctx.stage_eager = param<bool>("stage_eager").default_val(true);
    ctx.stage_manufacture_wmode = param<int>("stage_manufacture_wmode").default_val(1);
    ctx.stage_untrig_conf = param<int>("stage_untrig_conf").default_val(6);
    ctx.stage_replace = param<bool>("stage_replace").default_val(false);
    ctx.stage_accuracy_throttle = param<bool>("stage_accuracy_throttle").default_val(false);
    ctx.stage_stride_gate = param<bool>("stage_stride_gate").default_val(false);
    ctx.stage_stride_gate_min = param<int>("stage_stride_gate_min").default_val(2);
    ctx.stage_throttle_demand = param<bool>("stage_throttle_demand").default_val(false);
    ctx.stage_manufacture = param<bool>("stage_manufacture").default_val(true);
    m_prefetcher = make_rta_prefetcher(m_prefetcher_kind, ctx);

    register_stat(s_num_read_reqs).name("num_read_reqs_{}", m_channel_id);
    register_stat(s_num_write_reqs).name("num_write_reqs_{}", m_channel_id);
    register_stat(s_read_latency).name("read_latency_{}", m_channel_id);
    register_stat(m_prefetcher->s_prefetch_issued).name("prefetch_issued_{}", m_channel_id);
    register_stat(m_prefetcher->s_prefetch_hits).name("prefetch_hits_{}", m_channel_id);
    register_stat(m_prefetcher->s_prefetch_evictions).name("prefetch_evictions_{}", m_channel_id);
    register_stat(m_prefetcher->s_pf_reissues).name("pf_reissues_{}", m_channel_id);
    register_stat(m_prefetcher->s_pf_distinct_issued).name("pf_distinct_issued_{}", m_channel_id);
    register_stat(m_prefetcher->s_pf_distinct_hits).name("pf_distinct_hits_{}", m_channel_id);
    register_stat(m_prefetcher->s_pf_hits_refetched).name("pf_hits_refetched_{}", m_channel_id);
    register_stat(m_prefetcher->s_aud_demands).name("sap_aud_demands_{}", m_channel_id);
    register_stat(m_prefetcher->s_aud_win).name("sap_aud_win_{}", m_channel_id);
    register_stat(m_prefetcher->s_aud_inflight).name("sap_aud_inflight_{}", m_channel_id);
    register_stat(m_prefetcher->s_aud_evicted).name("sap_aud_evicted_{}", m_channel_id);
    register_stat(m_prefetcher->s_aud_unreleased).name("sap_aud_unreleased_{}", m_channel_id);
    register_stat(m_prefetcher->s_aud_unpredicted).name("sap_aud_unpredicted_{}", m_channel_id);
    register_stat(m_prefetcher->s_sapt_preds).name("sapt_preds_{}", m_channel_id);
    register_stat(m_prefetcher->s_sapt_held).name("sapt_held_{}", m_channel_id);
    register_stat(m_prefetcher->s_sapt_gap_sum).name("sapt_gap_sum_{}", m_channel_id);
    register_stat(m_prefetcher->s_sapt_issued).name("sapt_issued_{}", m_channel_id);
    register_stat(m_prefetcher->s_sapt_wait_sum).name("sapt_wait_sum_{}", m_channel_id);
    register_stat(m_prefetcher->s_sapt_pushes).name("sapt_pushes_{}", m_channel_id);
    register_stat(m_prefetcher->s_sapt_med_chg).name("sapt_med_chg_{}", m_channel_id);
    register_stat(m_prefetcher->s_sapt_med_big).name("sapt_med_big_{}", m_channel_id);
    register_stat(m_prefetcher->s_sapt_chg_iv_sum).name("sapt_chg_iv_sum_{}", m_channel_id);
    register_stat(m_prefetcher->s_sapt_chg_iv_n).name("sapt_chg_iv_n_{}", m_channel_id);
    for (int k = 0; k < RtaPrefetcher::SAPT_NB; ++k) {
      register_stat(m_prefetcher->s_sapt_gap_b[k]).name("sapt_gap_b{}_{}", k, m_channel_id);
      register_stat(m_prefetcher->s_sapt_wait_b[k]).name("sapt_wait_b{}_{}", k, m_channel_id);
    }
    register_stat(m_prefetcher->s_pf_chain_issued).name("pf_chain_issued_{}", m_channel_id);
    register_stat(m_prefetcher->s_pf_chain_skipped_dup).name("pf_chain_skipped_dup_{}", m_channel_id);
    register_stat(m_prefetcher->s_sandbox_prefetches_issued).name("sandbox_prefetches_issued_{}", m_channel_id);
    register_stat(m_prefetcher->s_sandbox_rounds_completed).name("sandbox_rounds_completed_{}", m_channel_id);
    register_stat(m_prefetcher->s_sandbox_cycle_outs).name("sandbox_cycle_outs_{}", m_channel_id);
    register_stat(m_prefetcher->s_bg_bank_issued).name("bg_bank_issued_{}", m_channel_id);
    register_stat(m_prefetcher->s_bg_bank_stale_skips).name("bg_bank_stale_skips_{}", m_channel_id);
    register_stat(s_actbuf_max).name("actbuf_max_depth_{}", m_channel_id);
    register_stat(s_actbuf_sum).name("actbuf_depth_sum_{}", m_channel_id);
    register_stat(s_actbuf_samples).name("actbuf_samples_{}", m_channel_id);
    register_stat(s_actbuf_over_turn).name("actbuf_cycles_over_turn_{}", m_channel_id);
    register_stat(s_turn_flips).name("turn_flips_{}", m_channel_id);
    register_stat(s_turn_carryover_events).name("turn_carryover_events_{}", m_channel_id);
    register_stat(s_turn_carryover_reads).name("turn_carryover_reads_{}", m_channel_id);
    register_stat(s_turn_carryover_max).name("turn_carryover_max_{}", m_channel_id);
    register_stat(s_fallback_reqs).name("fallback_source_reqs_{}", m_channel_id);
    register_stat(s_fallback_writes).name("fallback_source_writes_{}", m_channel_id);
  };

  bool send(Request &req) override {
    if (req.source_id < 0 || req.source_id >= (int)m_num_cores) {
      s_fallback_reqs++;
      if (req.type_id == Request::Type::Write) s_fallback_writes++;
      if (s_fallback_reqs <= 8)
        std::cerr << "[RTA FALLBACK] raw source_id=" << req.source_id << " type=" << req.type_id
                  << " addr=0x" << std::hex << req.addr << std::dec << "\n";
      int fallback_source = req.addr % (int)m_num_cores;
      if (fallback_source < 0)
        fallback_source += (int)m_num_cores;
      req.source_id = fallback_source;
    }
    int core_id = req.source_id;
    req.final_command = m_dram->m_request_translations(req.type_id);

    // Decide ACCEPTANCE first, side-effect free. Training (observe_demand),
    // the demand dump and the ingress counters run only for ACCEPTED
    // requests: a rejected request is retried by the host every controller
    // tick, and training on each retry floods the SAP gap estimator with
    // ~0-cycle gaps and double-counts sandbox Bloom scores. (The old order
    // trained the stalled queue head once per tick; the per-VM ingress
    // drain on the ChampSim side would make that flood 7x worse — fixed at
    // the root here.)
    if (req.type_id == Request::Type::Read) {
      auto compare_addr = [&req](const Request &wreq) { return wreq.addr == req.addr; };
      const bool pf_hit = m_prefetch_enable && m_prefetcher->would_demand_hit(core_id, req);
      const bool wr_fwd =
          std::find_if(m_write_buffer.at(core_id).begin(), m_write_buffer.at(core_id).end(), compare_addr) !=
          m_write_buffer.at(core_id).end();
      // Same admission rule as before: a read needs write-buffer headroom
      // (legacy invariant) AND read-buffer room (enqueue admits while
      // size <= max_size).
      const bool queue_room =
          m_write_buffer.at(core_id).size() < m_write_buffer.at(core_id).max_size &&
          m_read_buffer.at(core_id).size() <= m_read_buffer.at(core_id).max_size;
      if (!pf_hit && !wr_fwd && !queue_room) {
        // Env CHAMPSIM_RTA_LEGACY_TRAIN=1 restores the old train-then-reject
        // order (ablation only: quantifies the retry-training flood).
        // CHAMPSIM_ prefix so the sweep runner forwards it to the sims.
        static const bool legacy_train = std::getenv("CHAMPSIM_RTA_LEGACY_TRAIN") != nullptr;
        if (legacy_train) {
          s_num_read_reqs++;
          m_prefetcher->observe_demand(core_id, req);
        }
        req.arrive = -1;
        return false;
      }

      // Accepted from here on: count + train exactly once per demand.
      s_num_read_reqs++;
      m_prefetcher->observe_demand(core_id, req);
      if (m_dump_demand_seq && (int)req.addr_vec.size() >= 6) {
        m_dump_demand_file << m_clk << ',' << core_id << ','
                           << (req.addr / 64) << ','
                           << (req.addr_vec[1] % m_num_ranks) << ','
                           << req.addr_vec[2] << ',' << req.addr_vec[3] << ','
                           << req.addr_vec[4] << ',' << req.addr_vec[5] << '\n';
      }

      // Prefetch cache hit: serve immediately from the per-CPU private cache
      // and ERASE the entry (consume-on-hit — see SAP.md). Must follow
      // observe_demand, and MUST be called for every accepted demand read
      // (hit or miss): SAP's depth-2 verdict latch is armed in
      // observe_demand and resolved inside on_demand_hit — a PF-cache MISS
      // records the evicted-before-use (bad) verdict that drives the d2
      // consumption gate. pf_hit (the side-effect-free peek) is only for
      // the acceptance decision above.
      if (m_prefetch_enable && m_prefetcher->on_demand_hit(core_id, req)) {
        req.arrive = m_clk;
        req.depart = m_clk + 1;
        pending.push_back(req);
        return true;
      }
      // Forward existing write requests to incoming read requests
      if (wr_fwd) {
        req.depart = m_clk + 1;
        pending.push_back(req);
        return true;
      }
      if (!queue_room) {
        // PF-hit peek and consume disagreed (should not happen) and no room.
        req.arrive = -1;
        return false;
      }
      req.arrive = m_clk;
      if (!m_read_buffer.at(core_id).enqueue(req)) {
        req.arrive = -1;
        return false; // unreachable: queue_room checked above
      }
      return true;
    }

    if (req.type_id == Request::Type::Write) {
      if (m_write_buffer.at(core_id).size() >= m_write_buffer.at(core_id).max_size) {
        req.arrive = -1;
        return false;
      }
      req.arrive = m_clk;
      if (!m_write_buffer.at(core_id).enqueue(req)) {
        req.arrive = -1;
        return false;
      }
      s_num_write_reqs++;
      return true;
    }

    throw std::runtime_error("Invalid request type!");
  };

  bool priority_send(Request &req) override {
    req.final_command = m_dram->m_request_translations(req.type_id);
    return m_priority_buffer.enqueue(req);
  }

  void tick() override {
    m_clk++;
    serve_completed_reads();

    // Sample shared CAS-buffer depth (cross-turn spill telemetry).
    {
      size_t d = m_active_buffer.size();
      if (d > s_actbuf_max) s_actbuf_max = d;
      s_actbuf_sum += d;
      s_actbuf_samples++;
      if (d > 4) s_actbuf_over_turn++;
    }

    // --- TDM Turn Management ---
    Clk_t rel_time = m_clk - m_turn_start_clk;
    Clk_t total_period = CYCLES_PER_TURN + CYCLES_PER_GAP;

    if (rel_time >= total_period) {
      // Invariant: at the turn boundary the shared CAS buffer MUST be empty; any
      // residual read is carried into the NEXT core's turn (cross-turn spill).
      s_turn_flips++;
      if (m_active_buffer.size() > 0) {
        s_turn_carryover_events++;
        s_turn_carryover_reads += m_active_buffer.size();
        if (m_active_buffer.size() > s_turn_carryover_max)
          s_turn_carryover_max = m_active_buffer.size();
      }
      m_turn_start_clk = m_clk;
      m_current_core = (m_current_core + 1) % m_num_cores;
      m_batch_created_this_turn = false;
      m_rank_turn = (m_rank_turn + 1) % m_num_ranks;
      // std::cout << m_rank_turn << std::endl;
    }

    ReqBuffer::iterator req_it;
    ReqBuffer *buffer = nullptr;

    bool request_found = schedule_request(req_it, buffer);
    m_rowpolicy->update(request_found, req_it);

    for (auto plugin : m_plugins)
      plugin->update(request_found, req_it);

    if (request_found) {
      if (!req_it->is_stat_updated)
        req_it->is_stat_updated = true;
      bool debug_mode = false;
      if (debug_mode && request_found) {
        Clk_t rel_time = m_clk - m_turn_start_clk;

        // --- 1. Determine Slot Type (Logic you provided) ---
        std::string slot_type = "UNKNOWN";
        bool is_write_req = (req_it->type_id == Request::Type::Write);
        bool is_reserved_time = false;

        if (is_write_req) {
          if (rel_time == 5 || rel_time == 9 || rel_time == 13 || rel_time == 17)
            is_reserved_time = true;
        } else {
          if (rel_time == 0 || rel_time == 4 || rel_time == 8 || rel_time == 12)
            is_reserved_time = true;
        }

        auto &meta = m_dram->m_command_meta(req_it->command); // Get Command Info

        if (meta.is_opening) {
          slot_type = "ACT_SLOT (Opening)";
        } else {
          slot_type = "CAS_SLOT (Gap/Data)";
        }

        // --- 2. Extract Address Components ---
        // Verify your level indices match your config!
        // Typically: Ch(0) Ra(1) Bg(2) Ba(3) Ro(4) Co(5)
        int ra = req_it->addr_vec[1];
        int bg = req_it->addr_vec[2];
        int ba = req_it->addr_vec[3];
        int ro = req_it->addr_vec[4];
        int co = req_it->addr_vec[5];
        auto cmd = req_it->command;
        if (req_it->command == req_it->final_command) {
          auto cmd = req_it->real_final_command;
        }
        // --- 3. Detailed Print ---
        std::cout << std::dec << "[Cycle " << m_clk << "] " << "[Rel " << rel_time << "] " << "[Core "
                  << req_it->source_id << "] " << "CMD: " << cmd << " " // Command Name (e.g., WR, RD, ACT)
                  << "| Addr: " << "Ra:" << ra << " " << "BG:" << bg << " " << "Ba:" << ba << " " << "Row:" << ro << " "
                  << "Col:" << std::hex << co << std::dec << " " // Col in Hex often easier
                  << "| Type: " << slot_type << std::endl;
      }

      int r = req_it->addr_vec[1];
      int bg = req_it->addr_vec[2];
      int b = req_it->addr_vec[3];
      int row = req_it->addr_vec[4];

      if (req_it->command == req_it->final_command) {
        m_dram->issue_command(req_it->real_final_command, req_it->addr_vec);
      } else {
        m_dram->issue_command(req_it->command, req_it->addr_vec);
      }
      if (m_cmd_trace.is_open() && req_it->source_id == m_cmd_trace_core) {
        int issued = (req_it->command == req_it->final_command) ? req_it->real_final_command : req_it->command;
        m_cmd_trace << m_clk << ',' << issued << ',' << r << ',' << bg << ',' << b << ',' << row << ','
                    << (req_it->addr_vec.size() > 5 ? req_it->addr_vec[5] : -1) << ','
                    << (req_it->scratchpad[0] == 1 ? 1 : 0) << '\n';
      }

      int key = get_bank_id(r, bg, b);
      m_debug_bank_history[key] = {m_clk, req_it->command, row,
                                   "CMD issued", // You can pass the command name string here if
                                                 // available,
                                   req_it->source_id, bg, b};

      if (req_it->command == req_it->final_command) {
        // --- CAS COMPLETE (RD/WR) ---
        if (req_it->type_id == Request::Type::Read) {
          req_it->depart = m_clk + m_dram->m_read_latency;
          pending.push_back(*req_it);
        }
        buffer->remove(req_it);
      } else {
        // --- ACT COMPLETE ---
        if (m_dram->m_command_meta(req_it->command).is_opening) {
          // Move from Source Buffer (Read/Write) -> Active Buffer
          if (m_active_buffer.enqueue(*req_it)) {
            buffer->remove(req_it);
          }
        }
      }
    }
  };

private:
  bool schedule_request(ReqBuffer::iterator &req_it, ReqBuffer *&req_buffer) {

    Clk_t rel_time = m_clk - m_turn_start_clk;
    bool is_in_gap = (rel_time >= CYCLES_PER_TURN);

    // 2. Batch Creation (Once per turn)
    if (!m_batch_created_this_turn && !is_in_gap) {
      set_write_mode();
      ReqBuffer *target_buf =
          m_is_write_mode[m_current_core] ? &m_write_buffer[m_current_core] : &m_read_buffer[m_current_core];

      std::vector<ReqBuffer::iterator> batch_iters;
      if (target_buf->size() > 0) {
        for (auto &req : *target_buf)
          req.command = m_dram->get_preq_command(req.final_command, req.addr_vec);

        // Count demand on the rank we're about to serve so we can
        // distinguish "wrong rank turn" from "right rank, partial batch" in
        // the stall taxonomy.
        int demands_on_rank = 0;
        for (const auto &req : *target_buf) {
          if ((int)req.addr_vec.size() > 1 &&
              (req.addr_vec[1] % m_num_ranks) == m_rank_turn)
            demands_on_rank++;
        }

        batch_iters = m_scheduler->find_best_batch(*target_buf, m_rank_turn);
        int real_reqs = 0;
        for (const auto &it : batch_iters)
          if (!it->is_dummy)
            real_reqs++;
        // Train the prefetcher's anchors / demand templates on every real
        // demand in this batch (copy taken before slots are mutated below).
        m_prefetcher->note_batch_demands(m_current_core, batch_iters);
        m_scheduler->record_turn_with_buffer(target_buf->size(),
                                                 demands_on_rank, real_reqs);
        m_prefetcher->inject_into_batch(batch_iters, target_buf, m_current_core);
      } else {
        // Core has no pending requests this turn — record as an empty turn so
        // we can see in stats how often the TDM lands on a starving (core,
        // rank) pair vs. a full one.
        m_scheduler->record_empty_turn();
      }
      // Idle turn (empty buffer / wrong rank): SAP may manufacture an all-PF
      // batch from its staging queue (parity with RTA_DDR5). No-op (returns
      // empty) for sandbox/bg_bank, and skipped entirely when PF is disabled.
      if (m_prefetch_enable && batch_iters.empty())
        batch_iters = m_prefetcher->manufacture_batch(
            m_current_core, m_is_write_mode[m_current_core]);
      if (!batch_iters.empty()) {
        m_scheduler->optimize_batch_closing(batch_iters);
        for (auto it : batch_iters)
          m_planned_batch.push_back(*it);
      }
      m_batch_created_this_turn = true;
    }

    // =========================================================
    // 3. EXECUTION PATH A: The "Slot" (ACT or Virtual ACT)
    // =========================================================
    int slot_index = -1;
    bool is_write_batch = (!m_planned_batch.empty() && m_planned_batch[0].type_id == Request::Type::Write);

    if (is_write_batch) {
      if (rel_time == 4)
        slot_index = 0;
      else if (rel_time == 8)
        slot_index = 1;
      else if (rel_time == 12)
        slot_index = 2;
      else if (rel_time == 16)
        slot_index = 3;
    } else {
      if (rel_time == 0)
        slot_index = 0;
      else if (rel_time == 4)
        slot_index = 1;
      else if (rel_time == 8)
        slot_index = 2;
      else if (rel_time == 12)
        slot_index = 3;
    }

    bool act_issued = false;

    // Check if we are in a valid slot and have a request planned
    if (slot_index != -1 && slot_index < (int)m_planned_batch.size()) {
      Request &target_req = m_planned_batch[slot_index];
      // Skip dummies
      if (!target_req.is_dummy) {
        ReqBuffer::iterator source_it;
        ReqBuffer *source_buf = find_in_source_buffers(target_req, source_it);

        if (source_buf) {
          // --- TIMING LOGIC ---
          // Whether Real ACT or Virtual Row Hit, the CAS must wait exactly tRCD
          source_it->earliest_cas_time = m_clk + m_tRCD;
          // Prepare command info
          source_it->command = m_dram->get_preq_command(source_it->final_command, source_it->addr_vec);
          bool need_act = m_dram->m_command_meta(source_it->command).is_opening;
          bool is_ready = m_dram->check_ready(source_it->command, source_it->addr_vec);
          // CASE 1: REAL ACT (Physical Activate)
          if (need_act) {
            if (is_ready) {
              req_it = source_it;
              req_buffer = source_buf;
              if (slot_index == 3) {
                m_planned_batch.clear();
              }
              return true;
            } else {
              {
                auto &tr = *source_it;
                int rda = m_dram->m_commands("RDA"), rdc = m_dram->m_commands("RD");
                fprintf(stderr,
                    "[ACT_NOT_READY] clk=%ld core=%d rankturn=%d slot=%d | RDA=%d RD=%d "
                    "fail_final=%d fail_realfinal=%d | FAIL "
                    "pf=%d src=%d ra=%d bg=%d ba=%d row=%d\n",
                    (long)m_clk, m_current_core, m_rank_turn, slot_index,
                    rda, rdc, tr.final_command, tr.real_final_command,
                    (int)tr.scratchpad[0], tr.source_id,
                    (int)(tr.addr_vec.size()>1?tr.addr_vec[1]:-1),
                    (int)(tr.addr_vec.size()>2?tr.addr_vec[2]:-1),
                    (int)(tr.addr_vec.size()>3?tr.addr_vec[3]:-1),
                    (int)(tr.addr_vec.size()>4?tr.addr_vec[4]:-1));
                for (size_t s = 0; s < m_planned_batch.size(); ++s) {
                  auto &b = m_planned_batch[s];
                  fprintf(stderr,
                      "    batch[%zu] dummy=%d pf=%d ra=%d bg=%d ba=%d row=%d\n",
                      s, (int)b.is_dummy, (int)b.scratchpad[0],
                      (int)(b.addr_vec.size()>1?b.addr_vec[1]:-1),
                      (int)(b.addr_vec.size()>2?b.addr_vec[2]:-1),
                      (int)(b.addr_vec.size()>3?b.addr_vec[3]:-1),
                      (int)(b.addr_vec.size()>4?b.addr_vec[4]:-1));
                }
              }
              throw std::runtime_error("An error occurred: needs activate but it's not ready");
            }
          } else {
            if (m_active_buffer.enqueue(*source_it)) {
              source_buf->remove(source_it);
            } else {
              throw std::runtime_error("An error occurred: active buffer full.");
            }
          }
        } else {
          throw std::runtime_error("An error occurred: not in source buffer.");
        }
      } else {
        if (slot_index == 3) {
          m_planned_batch.clear();
        }
      }
    }

    if (slot_index == 3) {
      m_planned_batch.clear();
    }
    if (slot_index != -1) {
      return false;
    }

    // If we issued an ACT above, we already returned true.

    // =========================================================
    // 4. EXECUTION PATH B: CAS Logic (FIFO from Active Buffer)
    // =========================================================
    // Only runs if we didn't just issue an ACT.

    if (m_active_buffer.size() > 0) {
      auto it = m_active_buffer.begin(); // Oldest request is at front
      // 1. Check Virtual Timing (Has the "Virtual ACT" delay passed?)
      if (m_clk >= it->earliest_cas_time) {
        // 2. Prep Command
        it->command = m_dram->get_preq_command(it->final_command, it->addr_vec);
        if (it->command != it->final_command) {
          assert(false);
        }
        // 3. Check Physical DRAM Readiness
        if (m_dram->check_ready(it->command, it->addr_vec)) {
          req_it = it;
          req_buffer = &m_active_buffer;
          return true;
        }
        assert(false); // should not fail if earliest_cas_time is met
      }
    }

    // 1. System Priority
    if (m_priority_buffer.size() != 0) {
      req_buffer = &m_priority_buffer;
      req_it = m_priority_buffer.begin();
      req_it->command = m_dram->get_preq_command(req_it->final_command, req_it->addr_vec);
      if (m_dram->check_ready(req_it->command, req_it->addr_vec))
        return true;
    }

    return false;
  }

  ReqBuffer *find_in_source_buffers(const Request &target, ReqBuffer::iterator &out_it) {
    int core_id = target.source_id;
    if (core_id < 0 || core_id >= (int)m_num_cores)
      return nullptr;

    ReqBuffer *buf = (target.type_id == Request::Type::Write) ? &m_write_buffer[core_id] : &m_read_buffer[core_id];

    // Find by address and type (simple linear search)
    for (auto it = buf->begin(); it != buf->end(); ++it) {
      if (it->addr == target.addr && it->type_id == target.type_id) {
        out_it = it;
        return buf;
      }
    }
    return nullptr;
  }

  void serve_completed_reads() {
    // Isolation fix: dispatch EVERY request whose depart time has passed.
    // The old code served at most ONE per tick from the head of the shared
    // FIFO (and a future-depart head blocked ready entries behind it), so
    // one VM's completion flood inflated every co-runner's observed read
    // latency (measured 4.1x on gcc homogeneous vs in-mix). The data-bus
    // cost is already in req.depart; this queue is callback plumbing only.
    // Env CHAMPSIM_RTA_LEGACY_SERVE=1 restores the 1/tick shared head for
    // ablation only.
    static const bool legacy_serve = std::getenv("CHAMPSIM_RTA_LEGACY_SERVE") != nullptr;
    if (legacy_serve) {
      if (pending.size()) {
        auto &req = pending[0];
        if (req.depart <= m_clk) {
          if (req.scratchpad[0] == 1) {
            int core_id = req.source_id;
            if (core_id >= 0 && core_id < (int)m_num_cores)
              m_prefetcher->on_prefetch_completed(core_id, req);
          } else {
            if (req.depart - req.arrive > 1)
              s_read_latency += req.depart - req.arrive;
            if (req.callback)
              req.callback(req);
          }
          pending.pop_front();
        }
      }
      return;
    }
    for (auto it = pending.begin(); it != pending.end();) {
      auto &req = *it;
      if (req.depart <= m_clk) {
        if (req.scratchpad[0] == 1) {
          int core_id = req.source_id;
          if (core_id >= 0 && core_id < (int)m_num_cores)
            m_prefetcher->on_prefetch_completed(core_id, req);
        } else {
          if (req.depart - req.arrive > 1)
            s_read_latency += req.depart - req.arrive;
          if (req.callback)
            req.callback(req);
        }
        it = pending.erase(it);
      } else {
        ++it;
      }
    }
  };

  void set_write_mode() {
    if (m_current_core < 0 || m_current_core >= m_is_write_mode.size())
      return;

    auto &write_buf = m_write_buffer[m_current_core];
    auto &read_buf = m_read_buffer[m_current_core];
    size_t write_size = write_buf.size();
    size_t read_size = read_buf.size();
    uint8_t &current_mode_state = m_is_write_mode[m_current_core];

    size_t cap = (write_buf.max_size == 0) ? 1 : write_buf.max_size;

    if (current_mode_state == 0) {
      if ((write_size > m_wr_high_watermark * cap) || read_size == 0)
        current_mode_state = 1;
    } else {
      if ((write_size < m_wr_low_watermark * cap) && read_size != 0)
        current_mode_state = 0;
    }
  }

};
}; // namespace Ramulator
