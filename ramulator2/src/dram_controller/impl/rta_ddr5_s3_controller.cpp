// Copy of rta_ddr5_controller.cpp with 3 request slots per turn instead of 4.
// Revision probe for HPCA'27 reviewer D; the 4-slot controller is unchanged.

#include "dram/dram.h"
#include "dram/lambdas.h"
#include "dram_controller/controller.h"
#include "dram_controller/plugin.h"
#include "dram_controller/refresh.h"
#include "dram_controller/rowpolicy.h"
#include "dram_controller/scheduler.h"
#include "memory_system/memory_system.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "dram_controller/impl/scheduler/rta_ddr5_scheduler.h"
#include "dram_controller/impl/prefetcher/rta_prefetcher.h"
namespace Ramulator {

// =============================================================================
// 1. RtaDdr5Scheduler Declaration & Definition
// =============================================================================


// =============================================================================
// 2. RtaDdr5S3Controller Definition
// =============================================================================

class RtaDdr5S3Controller final : public IDRAMController, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IDRAMController, RtaDdr5S3Controller, "RTA_DDR5_S3", "RTA DDR5 Controller, 3 request slots per turn (revision probe).")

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

  // 3 slots per turn: 2 x 8-cycle slot gaps + the same 22-cycle rank switch
  // as the 4-slot controller (scripts/solvers/slot_count_table.py).
  const Clk_t CYCLES_PER_TURN = 38;
  static constexpr size_t SLOTS_PER_TURN = 3;
  const Clk_t CYCLES_PER_GAP = 0;

  float m_wr_low_watermark = 0.2f;
  float m_wr_high_watermark = 0.8f;
  std::vector<uint8_t> m_is_write_mode;
  size_t m_num_cores = 0;

  RtaDdr5Scheduler *m_scheduler = nullptr;
  IScheduler *m_base_scheduler = nullptr;
  IRefreshManager *m_refresh = nullptr;
  std::vector<IControllerPlugin *> m_plugins;

  size_t s_num_read_reqs = 0;
  size_t s_num_write_reqs = 0;
  size_t s_read_latency = 0;

  // --- Per-CPU prefetcher (sandbox + bg_bank) ---
  // The prefetcher state + logic live in impl/prefetcher/ (RtaPrefetcher
  // hierarchy). The controller keeps only the config/geometry it parses to
  // build the RtaPrefetchContext, plus the owning pointer.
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
  // True iff nCCDL > nBL (same-BG CAS adjacency would violate timing). DDR5_3200:
  // nCCDL=nBL=8 → false. Computed at setup() from the actual DRAM timing values.
  bool m_same_bg_adjacency_forbidden = true;
  bool m_pf_chain_enable = false;
  bool m_bg_bank_sort_by_score = true;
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
    int pf_multi = param<int>("prefetch_multi_step").default_val(2);
    if (pf_multi < 1) pf_multi = 1;
    if (pf_multi > 8) pf_multi = 8;
    m_prefetch_multi_step = pf_multi;
    int pf_line_size = param<int>("prefetch_line_size").default_val(64);
    m_prefetch_line_size = pf_line_size > 0 ? pf_line_size : 64;

    // Prefetcher variant: bg_bank (default) or sandbox (canonical Pugsley
    // HPCA'14 + Shafiee MICRO'15 §5, kept as a comparison point). The concrete
    // prefetcher object is built in setup() once geometry is known.
    m_prefetcher_kind = param<std::string>("prefetcher_kind").default_val("bg_bank");

    m_rowpolicy = create_child_ifce<IRowPolicy>();
    m_base_scheduler = create_child_ifce<IScheduler>();
    m_scheduler = dynamic_cast<RtaDdr5Scheduler *>(m_base_scheduler);

    if (!m_scheduler) {
      throw std::runtime_error("RTA_DDR5 controller requires 'RTA_DDR5_Scheduler'!");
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
    if (m_num_ranks <= 0) m_num_ranks = 1;

    // PF cache, bg_bank anchors, and sandbox state are owned + sized by the
    // prefetcher object (built below once geometry is known).

    // Per-level bit widths for synthesizing prefetch addr_vec correctly.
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
    if (m_pf_num_channels <= 0) m_pf_num_channels = 1;
    int param_stride = param<int>("prefetch_col_stride_cli").default_val(0);
    if (param_stride > 0)
      m_pf_col_stride_cli = param_stride;
    else
      m_pf_col_stride_cli = m_pf_num_channels;
    m_pf_chain_enable = param<bool>("pf_chain_enable").default_val(true);
    m_bg_bank_sort_by_score = param<bool>("bg_bank_sort_by_score").default_val(true);
    if (const char* tp = std::getenv("CHAMPSIM_CMD_TRACE"); tp && *tp) {
      const char* tc = std::getenv("CHAMPSIM_CMD_TRACE_CORE");
      m_cmd_trace_core = (tc && *tc) ? std::atoi(tc) : 0;
      m_cmd_trace.open(std::string(tp) + "_ch" + std::to_string(m_channel_id) + ".csv");
      m_cmd_trace << "clk,cmd,rank,bg,bank,row,col,is_pf\n";
    }
    m_dump_demand_seq = param<bool>("dump_demand_seq").default_val(false);
    if (m_dump_demand_seq) {
      std::string path = "/tmp/demand_seq_ddr5_ch" + std::to_string(m_channel_id) + ".csv";
      m_dump_demand_file.open(path);
      m_dump_demand_file << "clk,core,rank,bg,bank,row,col\n";
    }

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
    int nccdl = m_dram->m_timing_vals("nCCDL");
    int nbl   = m_dram->m_timing_vals("nBL");
    m_same_bg_adjacency_forbidden = (nccdl > nbl);

    // Build the prefetcher context (pointers to live controller state + the
    // config/geometry parsed above) and instantiate the selected prefetcher.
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
    ctx.slots_per_turn = (int)SLOTS_PER_TURN;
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
    ctx.same_bg_adjacency_forbidden = m_same_bg_adjacency_forbidden;
    ctx.bg_bank_sort_by_score = m_bg_bank_sort_by_score;
    ctx.bg_bank_conf_gate = param<bool>("bg_bank_conf_gate").default_val(false);
    // rta staging context: the merged active buffer + completed-reads queue
    // (dedup), and the stage_* knobs.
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
    register_stat(m_prefetcher->s_bg_bank_issued).name("bg_bank_issued_{}", m_channel_id);
    register_stat(m_prefetcher->s_bg_bank_stale_skips).name("bg_bank_stale_skips_{}", m_channel_id);
    register_stat(m_prefetcher->s_sandbox_prefetches_issued).name("sandbox_prefetches_issued_{}", m_channel_id);
    register_stat(m_prefetcher->s_sandbox_rounds_completed).name("sandbox_rounds_completed_{}", m_channel_id);
    register_stat(m_prefetcher->s_sandbox_cycle_outs).name("sandbox_cycle_outs_{}", m_channel_id);
  };

  bool send(Request &req) override {
    if (req.source_id < 0 || req.source_id >= (int)m_num_cores) {
      int fallback_source = req.addr % (int)m_num_cores;
      if (fallback_source < 0) fallback_source += (int)m_num_cores;
      req.source_id = fallback_source;
    }
    int core_id = req.source_id;
    req.final_command = m_dram->m_request_translations(req.type_id);

    // Decide ACCEPTANCE first, side-effect free (ported from the DDR4
    // controller): training and the read counter run only for ACCEPTED
    // requests. A rejected request is retried by the host every tick, and
    // training on each retry floods the SAP gap estimator with ~0-cycle,
    // co-runner-dependent samples. CHAMPSIM_RTA_LEGACY_TRAIN=1 restores the
    // old train-then-reject order (ablation only).
    if (req.type_id == Request::Type::Read) {
      const bool pf_hit = m_prefetch_enable && m_prefetcher->would_demand_hit(core_id, req);
      auto compare_addr = [req](const Request &wreq) { return wreq.addr == req.addr; };
      const bool wr_fwd =
          std::find_if(m_write_buffer.at(core_id).begin(), m_write_buffer.at(core_id).end(), compare_addr) !=
          m_write_buffer.at(core_id).end();
      const bool queue_room = m_read_buffer.at(core_id).size() <= m_read_buffer.at(core_id).max_size;
      if (!pf_hit && !wr_fwd && !queue_room) {
        static const bool legacy_train = std::getenv("CHAMPSIM_RTA_LEGACY_TRAIN") != nullptr;
        if (legacy_train) {
          s_num_read_reqs++;
          m_prefetcher->observe_demand(core_id, req);
        }
        req.arrive = -1;
        return false;
      }
      s_num_read_reqs++;
      m_prefetcher->observe_demand(core_id, req);
      if (m_dump_demand_seq && (int)req.addr_vec.size() >= 6) {
        m_dump_demand_file << m_clk << ',' << core_id << ','
                           << (req.addr_vec[1] % m_num_ranks) << ','
                           << req.addr_vec[2] << ',' << req.addr_vec[3] << ','
                           << req.addr_vec[4] << ',' << req.addr_vec[5] << '\n';
      }
      // Prefetch cache hit (consume-on-hit) — unconditional for accepted
      // reads, as before.
      if (pf_hit && m_prefetcher->on_demand_hit(core_id, req)) {
        req.arrive = m_clk;
        req.depart = m_clk + 1;
        pending.push_back(req);
        return true;
      }
      // Write-to-Read forwarding logic
      if (wr_fwd) {
        req.depart = m_clk + 1;
        pending.push_back(req);
        return true;
      }
    } else if (req.type_id == Request::Type::Write) {
      s_num_write_reqs++;
    }

    req.arrive = m_clk;
    if (req.type_id == Request::Type::Read)
      return m_read_buffer.at(core_id).enqueue(req);
    else if (req.type_id == Request::Type::Write)
      return m_write_buffer.at(core_id).enqueue(req);
    return false;
  };

  bool priority_send(Request &req) override {
    req.final_command = m_dram->m_request_translations(req.type_id);
    return m_priority_buffer.enqueue(req);
  }

  void tick() override {
    m_clk++;
    serve_completed_reads();

    // --- TDM Turn Management ---
    Clk_t rel_time = m_clk - m_turn_start_clk;
    Clk_t total_period = CYCLES_PER_TURN;

    if (rel_time >= total_period) {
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
          if (rel_time == 2 || rel_time == 10 || rel_time == 18 || rel_time == 26)
            is_reserved_time = true;
        } else {
          if (rel_time == 0 || rel_time == 8 || rel_time == 16 || rel_time == 32)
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

        batch_iters = m_scheduler->find_best_batch(*target_buf, m_rank_turn);
        // The scheduler plans 4-slot batches; keep the first 3. Dropped
        // requests stay queued for the VM's next turn on this rank.
        if (batch_iters.size() > SLOTS_PER_TURN)
          batch_iters.resize(SLOTS_PER_TURN);

        // Train the prefetcher's anchors on every real demand in this batch,
        // then fill the batch's dummy slots with prefetch candidates.
        m_prefetcher->note_batch_demands(m_current_core, batch_iters);
        m_prefetcher->inject_into_batch(batch_iters, target_buf, m_current_core);
      }

      // bs0 stat: a turn whose batch carries no real request (empty buffer or
      // nothing eligible for this rank) — every slot is a dummy. Counted
      // before manufacture so an all-PF idle-turn batch still records as an
      // empty turn (mirrors RTA_DDR4's record_empty_turn placement).
      {
        int real_reqs = 0;
        for (const auto &it : batch_iters)
          if (!it->is_dummy)
            real_reqs++;
        if (real_reqs == 0)
          m_scheduler->record_empty_turn();
      }

      // A turn that would otherwise issue nothing (empty buffer / wrong rank):
      // Idle turn: the prefetcher may manufacture an all-prefetch batch. Both SAP
      // and sandbox implement this (gated by the shared prefetch_idle_manufacture
      // flag); bg_bank returns empty, so its turn stays idle.
      if (m_prefetch_enable && batch_iters.empty())
        batch_iters = m_prefetcher->manufacture_batch(
            m_current_core, m_is_write_mode[m_current_core]);

      if (batch_iters.size() > SLOTS_PER_TURN)
        batch_iters.resize(SLOTS_PER_TURN);
      // Recomputed on the truncated batch, so no row is held open for a
      // dropped slot-3 row hit.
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
      if (rel_time == 2)
        slot_index = 0;
      else if (rel_time == 10)
        slot_index = 1;
      else if (rel_time == 18)
        slot_index = 2;
    } else {
      if (rel_time == 0)
        slot_index = 0;
      else if (rel_time == 8)
        slot_index = 1;
      else if (rel_time == 16)
        slot_index = 2;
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
              if (slot_index == (int)SLOTS_PER_TURN - 1) {
                m_planned_batch.clear();
              }
              return true;
            } else {
              m_dram->check_ready(source_it->command, source_it->addr_vec);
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
        if (slot_index == (int)SLOTS_PER_TURN - 1) {
          m_planned_batch.clear();
        }
      }
    }

    if (slot_index == (int)SLOTS_PER_TURN - 1) {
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
        m_dram->check_ready(it->command, it->addr_vec);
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
    // Isolation fix (mirrors rta_ddr4_controller): dispatch EVERY request
    // whose depart time has passed instead of at most one per tick from
    // the shared FIFO head — the 1/tick shared head let one VM's
    // completion flood inflate every co-runner's observed read latency.
    // Env CHAMPSIM_RTA_LEGACY_SERVE=1 restores the old behavior (ablation).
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

  // ---------------------------------------------------------------------------
  // Prefetcher infrastructure (ported from DDR4 FP2 controller)
  // ---------------------------------------------------------------------------

};
}; // namespace Ramulator
