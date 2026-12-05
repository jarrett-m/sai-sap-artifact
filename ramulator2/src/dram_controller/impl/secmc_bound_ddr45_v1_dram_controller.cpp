#include <algorithm>
#include <deque>
#include <limits>
#include <random>
#include <vector>

#include "dram_controller/controller.h"
#include "memory_system/memory_system.h"

namespace Ramulator {

class SecMCBoundDDR45V1DRAMController final : public IDRAMController, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IDRAMController, SecMCBoundDDR45V1DRAMController, "SecMCBoundDDR45V1",
                                    "SecMC-Bound DDR4/DDR5 V1 controller with per-domain queues.")

private:
  enum ScratchpadIndex : int {
    EI_IDX = 0,
    ER_IDX = 1,
    WI_IDX = 2,
    WR_IDX = 3,
  };

  struct DomainState {
    Clk_t last_visible_ei = -1;
    size_t er_violations = 0;
    size_t period_reads = 0;
    Clk_t period_start_clk = 0;
    bool worst_case_mode = false;
  };

  std::deque<Request> m_pending_reads;

  ReqBuffer m_active_buffer;
  ReqBuffer m_priority_buffer;
  std::vector<ReqBuffer> m_read_buffers;
  std::vector<ReqBuffer> m_write_buffers;
  std::vector<std::deque<Request>> m_output_queues;

  std::vector<DomainState> m_domain_states;
  std::vector<uint8_t> m_is_write_mode;

  int m_bank_addr_idx = -1;
  size_t m_num_cores = 0;
  size_t m_num_domains = 0;
  std::mt19937 m_domain_rng;

  size_t m_queue_size = 64;

  float m_wr_low_watermark = 0.2f;
  float m_wr_high_watermark = 0.8f;

  Clk_t m_ei_spacing_b = 6;
  Clk_t m_er_slack_d = 160;
  Clk_t m_worst_case_turn_cycles = 43;
  bool m_use_wr_to_act_worst_case_turn = true;
  size_t m_violation_limit = 3;
  size_t m_violation_rate_numer = 4;
  size_t m_violation_rate_denom = 1000000;
  size_t m_period_requests = 1000000;
  Clk_t m_period_cycles = 0;
  bool m_enable_period_tuning = false;
  Clk_t m_period_tune_delta_d = 10;
  Clk_t m_period_tune_delta_b = 10;
  Clk_t m_min_d = 1;
  Clk_t m_min_b = 1;
  size_t m_pending_reads_max_size = 0;
  bool m_enable_violation_adaptive_db = false;
  Clk_t m_worst_delay_floor = 320;
  std::vector<Clk_t> m_violation_delays;

  size_t s_num_read_reqs = 0;
  size_t s_num_write_reqs = 0;
  size_t s_num_other_reqs = 0;
  size_t s_er_violations = 0;
  size_t s_forced_wr_returns = 0;
  size_t s_pending_reads_peak = 0;
  size_t s_pending_reads_full_stalls = 0;

public:
  void init() override {
    m_queue_size = param<int>("queue_size").desc("Per-domain read/write queue size.").default_val(64);

    m_wr_low_watermark =
        param<float>("wr_low_watermark").desc("Threshold for switching back to read mode.").default_val(0.2f);
    m_wr_high_watermark =
        param<float>("wr_high_watermark").desc("Threshold for switching to write mode.").default_val(0.8f);

    m_num_domains =
        param<int>("num_domains").desc("Number of security domains. 0 means auto = number of cores.").default_val(0);
    int domain_assign_seed = param<int>("domain_assign_seed")
                                 .desc("Seed for random domain assignment when source_id is -1.")
                                 .default_val(1337);
    m_domain_rng.seed(domain_assign_seed);

    m_ei_spacing_b = param<int>("b").desc("Expected-issue spacing between consecutive domains.").default_val(6);
    m_er_slack_d = param<int>("d").desc("Expected-response slack from EI to ER.").default_val(160);

    m_worst_case_turn_cycles =
        param<int>("worst_case_turn_cycles").desc("Worst-case turn length (Tturn) for WI/WR anchors.").default_val(43);
    m_use_wr_to_act_worst_case_turn = param<bool>("use_wr_to_act_worst_case_turn")
                                          .desc("Derive Tturn from WR->PRE->ACT same-bank timing (nCWL+nBL+nWR+nRP).")
                                          .default_val(true);

    m_violation_limit =
        param<int>("violation_limit").desc("Maximum ER violations per period per domain.").default_val(3);
    m_violation_rate_numer = param<int>("violation_rate_numer")
                                 .desc("Worst-case mode trigger numerator for violations-per-request rate.")
                                 .default_val(4);
    m_violation_rate_denom = param<int>("violation_rate_denom")
                                 .desc("Worst-case mode trigger denominator for violations-per-request rate.")
                                 .default_val(1000000);
    m_period_requests =
        param<int>("period_requests").desc("Per-domain period length in reads. 0 disables.").default_val(1000000);
    m_period_cycles = param<int>("period_cycles").desc("Global period length in cycles. 0 disables.").default_val(0);
    m_enable_period_tuning = param<bool>("enable_period_tuning")
                                 .desc("Dynamically tune b and d at period end using ER violations.")
                                 .default_val(false);
    m_period_tune_delta_d =
        param<int>("period_tune_delta_d").desc("Amount to adjust d per period when tuning is enabled.").default_val(10);
    m_period_tune_delta_b =
        param<int>("period_tune_delta_b").desc("Amount to adjust b per period when tuning is enabled.").default_val(10);
    m_min_d = param<int>("min_d").desc("Minimum d when period tuning decreases d.").default_val(1);
    m_min_b = param<int>("min_b").desc("Minimum b when period tuning decreases b.").default_val(1);
    m_pending_reads_max_size = param<int>("pending_reads_max_size")
                                   .desc("Max entries in pending-read queue. 0 => auto size from bounded queues.")
                                   .default_val(0);
    m_enable_violation_adaptive_db = param<bool>("enable_violation_adaptive_db")
                                         .desc("Adapt d within each period based on per-domain ER violations.")
                                         .default_val(false);

    m_worst_delay_floor =
        param<int>("worst_delay_floor").desc("Minimum extra visible delay for large violations.").default_val(320);

    std::vector<int> configured_delays = param<std::vector<int>>("violation_delays")
                                             .desc("Allowed extra delays for ER violations.")
                                             .default_val(std::vector<int>{30, 160, 320});
    m_violation_delays.clear();
    m_violation_delays.reserve(configured_delays.size());
    for (int delay : configured_delays) {
      m_violation_delays.push_back(static_cast<Clk_t>(delay));
    }
    std::sort(m_violation_delays.begin(), m_violation_delays.end());

    m_scheduler = create_child_ifce<IScheduler>();
    m_refresh = create_child_ifce<IRefreshManager>();
    m_rowpolicy = create_child_ifce<IRowPolicy>();

    if (m_config["plugins"]) {
      YAML::Node plugin_configs = m_config["plugins"];
      for (YAML::iterator it = plugin_configs.begin(); it != plugin_configs.end(); ++it) {
        m_plugins.push_back(create_child_ifce<IControllerPlugin>(*it));
      }
    }
  }

  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    m_dram = memory_system->get_ifce<IDRAM>();
    m_bank_addr_idx = m_dram->m_levels("bank");
    m_num_cores = frontend->get_num_cores();

    if (m_use_wr_to_act_worst_case_turn) {
      try {
        Clk_t wr_to_act_same_bank = m_dram->m_timing_vals("nCWL") + m_dram->m_timing_vals("nBL") +
                                    m_dram->m_timing_vals("nWR") + m_dram->m_timing_vals("nRP");
        m_worst_case_turn_cycles = wr_to_act_same_bank;
      } catch (const std::out_of_range &) {
        // Keep configured value when timing names are unavailable.
      }
    }

    if (m_num_domains == 0) {
      m_num_domains = m_num_cores;
    }

    if (m_num_domains == 0) {
      throw std::runtime_error("SecMCBoundDDR45V1 requires at least one domain");
    }

    m_read_buffers.resize(m_num_domains);
    m_write_buffers.resize(m_num_domains);
    m_output_queues.resize(m_num_domains);
    m_domain_states.resize(m_num_domains);
    m_is_write_mode.resize(m_num_domains, 0);

    for (size_t domain = 0; domain < m_num_domains; ++domain) {
      m_read_buffers[domain].max_size = m_queue_size;
      m_write_buffers[domain].max_size = m_queue_size;
      m_domain_states[domain].period_start_clk = m_clk;
    }

    m_priority_buffer.max_size = 512 * 3 + 32;

    if (m_pending_reads_max_size == 0) {
      size_t auto_cap = m_active_buffer.max_size + m_priority_buffer.max_size;
      for (size_t domain = 0; domain < m_num_domains; ++domain) {
        auto_cap += m_read_buffers[domain].max_size + m_write_buffers[domain].max_size;
      }
      m_pending_reads_max_size = auto_cap;
    }

    register_stat(s_num_read_reqs).name("num_read_reqs_{}", m_channel_id);
    register_stat(s_num_write_reqs).name("num_write_reqs_{}", m_channel_id);
    register_stat(s_num_other_reqs).name("num_other_reqs_{}", m_channel_id);
    register_stat(s_er_violations).name("er_violations_{}", m_channel_id);
    register_stat(s_forced_wr_returns).name("forced_wr_returns_{}", m_channel_id);
    register_stat(s_pending_reads_peak).name("pending_reads_peak_{}", m_channel_id);
    register_stat(s_pending_reads_full_stalls).name("pending_reads_full_stalls_{}", m_channel_id);
  }

  bool send(Request &req) override {
    req.final_command = m_dram->m_request_translations(req.type_id);

    switch (req.type_id) {
    case Request::Type::Read:
      s_num_read_reqs++;
      break;
    case Request::Type::Write:
      s_num_write_reqs++;
      break;
    default:
      s_num_other_reqs++;
      break;
    }

    int domain = req.source_id;
    if (domain == -1) {
      std::uniform_int_distribution<int> dist(0, static_cast<int>(m_num_domains - 1));
      domain = dist(m_domain_rng);
      req.source_id = domain;
    }
    if (domain < 0 || domain >= static_cast<int>(m_num_domains)) {
      req.arrive = -1;
      return false;
    }

    if (req.type_id == Request::Type::Read) {
      auto same_addr = [req](const Request &wreq) { return wreq.addr == req.addr; };
      for (const auto &write_buffer : m_write_buffers) {
        if (std::find_if(write_buffer.buffer.begin(), write_buffer.buffer.end(), same_addr) !=
            write_buffer.buffer.end()) {
          req.arrive = m_clk;
          req.depart = m_clk + 1;
          m_output_queues[domain].push_back(req);
          return true;
        }
      }
    }

    req.arrive = m_clk;

    if (req.type_id == Request::Type::Read) {
      assign_expected_times(req, domain);
      if (!m_read_buffers[domain].enqueue(req)) {
        req.arrive = -1;
        return false;
      }
    } else if (req.type_id == Request::Type::Write) {
      req.activated = req.arrive;
      if (!m_write_buffers[domain].enqueue(req)) {
        req.arrive = -1;
        return false;
      }
    } else {
      req.arrive = -1;
      return false;
    }

    return true;
  }

  bool priority_send(Request &req) override {
    req.final_command = m_dram->m_request_translations(req.type_id);
    return m_priority_buffer.enqueue(req);
  }

  void tick() override {
    m_clk++;

    reset_periods_if_needed();
    serve_dram_completions();
    serve_output_queues();

    m_refresh->tick();

    ReqBuffer::iterator req_it;
    ReqBuffer *buffer = nullptr;
    bool request_found = schedule_request(req_it, buffer);

    m_rowpolicy->update(request_found, req_it);
    for (auto plugin : m_plugins) {
      plugin->update(request_found, req_it);
    }

    if (!request_found) {
      return;
    }

    // Backpressure: keep pending-read queue bounded.
    if (req_it->type_id == Request::Type::Read && req_it->command == req_it->final_command &&
        m_pending_reads_max_size > 0 && m_pending_reads.size() >= m_pending_reads_max_size) {
      s_pending_reads_full_stalls++;
      return;
    }

    m_dram->issue_command(req_it->command, req_it->addr_vec);

    if (req_it->command == req_it->final_command) {
      if (req_it->type_id == Request::Type::Read) {
        req_it->depart = m_clk + m_dram->m_read_latency;
        m_pending_reads.push_back(*req_it);
        if (m_pending_reads.size() > s_pending_reads_peak) {
          s_pending_reads_peak = m_pending_reads.size();
        }
      }
      buffer->remove(req_it);
      return;
    }

    if (m_dram->m_command_meta(req_it->command).is_opening) {
      if (m_active_buffer.enqueue(*req_it)) {
        buffer->remove(req_it);
      }
    }
  }

private:
  static Clk_t first_slot_after(Clk_t base, Clk_t period, Clk_t threshold) {
    if (period <= 0) {
      return threshold + 1;
    }

    if (base > threshold) {
      return base;
    }

    Clk_t delta = threshold - base;
    Clk_t slots = delta / period + 1;
    return base + slots * period;
  }

  Clk_t adaptive_er_slack(const DomainState &state) const {
    if (!m_enable_violation_adaptive_db) {
      return m_er_slack_d;
    }

    const size_t m = state.er_violations;
    Clk_t extra = 0;

    if (m == 0) {
      extra = 0;
    } else if (m_violation_limit > 0 && m >= m_violation_limit) {
      // dW for large violations.
      extra = m_worst_delay_floor;
    } else {
      size_t idx = m - 1;
      if (idx < m_violation_delays.size()) {
        extra = m_violation_delays[idx];
      } else if (!m_violation_delays.empty()) {
        // If M is larger than provided buckets, use the largest configured delay.
        extra = m_violation_delays.back();
      }
    }

    return m_er_slack_d + extra;
  }

  void tune_period_init_params(size_t period_violations) {
    if (!m_enable_period_tuning) {
      return;
    }

    // Paper rule:
    // - if m == 0: dinit -= 10, binit -= 10
    // - if m >= M-1: dinit += 10, binit += 10
    // - otherwise unchanged
    if (period_violations == 0) {
      m_er_slack_d = std::max(m_min_d, m_er_slack_d - m_period_tune_delta_d);
      m_ei_spacing_b = std::max(m_min_b, m_ei_spacing_b - m_period_tune_delta_b);
      return;
    }

    if (m_violation_limit > 0 && period_violations >= (m_violation_limit - 1)) {
      m_er_slack_d += m_period_tune_delta_d;
      m_ei_spacing_b += m_period_tune_delta_b;
    }
  }

  void assign_expected_times(Request &req, int domain) {
    auto &state = m_domain_states[domain];

    Clk_t ei_period = static_cast<Clk_t>(m_num_domains) * m_ei_spacing_b;
    Clk_t ei_base = static_cast<Clk_t>(domain) * m_ei_spacing_b;
    Clk_t ei_threshold = std::max(req.arrive, state.last_visible_ei);
    Clk_t ei = first_slot_after(ei_base, ei_period, ei_threshold);

    Clk_t er = ei + adaptive_er_slack(state);

    Clk_t wi_period = static_cast<Clk_t>(m_num_domains) * m_worst_case_turn_cycles;
    Clk_t wi_base = static_cast<Clk_t>(domain) * m_worst_case_turn_cycles;
    Clk_t wi_threshold = std::max(req.arrive + m_worst_case_turn_cycles, state.last_visible_ei + wi_period);
    Clk_t wi = first_slot_after(wi_base, wi_period, wi_threshold);

    // Worst-case visible response bound:
    // WR = WI + (nCWL + nBL + nWR + nRP) * num_domains.
    // m_worst_case_turn_cycles is the per-domain write->act worst-case turn.
    Clk_t wr = wi + static_cast<Clk_t>(m_num_domains) * m_worst_case_turn_cycles;

    req.activated = ei;
    req.scratchpad[EI_IDX] = static_cast<int>(ei);
    req.scratchpad[ER_IDX] = static_cast<int>(er);
    req.scratchpad[WI_IDX] = static_cast<int>(wi);
    req.scratchpad[WR_IDX] = static_cast<int>(wr);

    state.last_visible_ei = ei;
  }

  void serve_dram_completions() {
    if (!m_pending_reads.empty() && m_pending_reads.front().depart <= m_clk) {
      Request req = m_pending_reads.front();
      m_pending_reads.pop_front();

      int domain = req.source_id;
      if (domain < 0 || domain >= static_cast<int>(m_num_domains)) {
        if (req.callback) {
          req.callback(req);
        }
        return;
      }

      auto &state = m_domain_states[domain];
      const Clk_t ei = static_cast<Clk_t>(req.scratchpad[EI_IDX]);
      state.last_visible_ei = std::max(state.last_visible_ei, ei);

      m_output_queues[domain].push_back(req);
    }
  }

  void serve_output_queues() {
    size_t best_domain = std::numeric_limits<size_t>::max();
    std::deque<Request>::iterator best_it;
    bool found = false;
    Clk_t best_due = std::numeric_limits<Clk_t>::max();

    // Find the first response whose release target has been reached.
    // Normal mode: release target is ER.
    // Worst-case mode: release target is WR.
    for (size_t domain = 0; domain < m_output_queues.size(); ++domain) {
      const auto &state = m_domain_states[domain];
      auto &queue = m_output_queues[domain];
      for (auto it = queue.begin(); it != queue.end(); ++it) {
        Clk_t er = static_cast<Clk_t>(it->scratchpad[ER_IDX]);
        Clk_t wr = static_cast<Clk_t>(it->scratchpad[WR_IDX]);
        Clk_t due = state.worst_case_mode ? wr : er;
        if (due <= m_clk) {
          if (!found || due < best_due) {
            found = true;
            best_due = due;
            best_it = it;
            best_domain = domain;
          }
          break;
        }
      }
    }

    if (found) {
      Request req = *best_it;
      m_output_queues[best_domain].erase(best_it);

      auto &state = m_domain_states[best_domain];
      const Clk_t ei = static_cast<Clk_t>(req.scratchpad[EI_IDX]);
      const Clk_t er = static_cast<Clk_t>(req.scratchpad[ER_IDX]);
      const Clk_t wr = static_cast<Clk_t>(req.scratchpad[WR_IDX]);
      const bool release_in_worst_case = state.worst_case_mode;
      const size_t observed_period_reads = state.period_reads + 1;

      if (!release_in_worst_case && m_clk > er) {
        state.er_violations++;
        s_er_violations++;
      }

      // Switch to worst-case mode once the observed violation rate exceeds
      // violation_rate_numer / violation_rate_denom for this domain/period.
      if (!state.worst_case_mode && observed_period_reads > 0 && m_violation_rate_numer > 0 &&
          m_violation_rate_denom > 0) {
        if (state.er_violations * m_violation_rate_denom > m_violation_rate_numer * observed_period_reads) {
          state.worst_case_mode = true;
        }
      }
      // Optional absolute fallback trigger.
      if (!state.worst_case_mode && m_violation_limit > 0 && state.er_violations >= m_violation_limit) {
        state.worst_case_mode = true;
      }

      if (release_in_worst_case) {
        // Defensive: candidate selection already ensures WR <= m_clk.
        if (m_clk < wr) {
          m_output_queues[best_domain].push_front(req);
          return;
        }
        s_forced_wr_returns++;
      }

      Clk_t post_er_delay = m_clk > er ? (m_clk - er) : 0;
      state.last_visible_ei = std::max(state.last_visible_ei, ei + post_er_delay);

      state.period_reads = observed_period_reads;
      if (m_period_requests > 0 && state.period_reads >= m_period_requests) {
        reset_domain_period(state);
      }

      if (req.callback) {
        req.callback(req);
      }
    }
  }

  void reset_domain_period(DomainState &state) {
    tune_period_init_params(state.er_violations);
    state.er_violations = 0;
    state.period_reads = 0;
    state.period_start_clk = m_clk;
    state.worst_case_mode = false;
  }

  void reset_periods_if_needed() {
    if (m_period_cycles == 0) {
      return;
    }

    for (auto &state : m_domain_states) {
      if (m_clk - state.period_start_clk >= m_period_cycles) {
        reset_domain_period(state);
      }
    }
  }

  void set_write_mode(size_t domain) {
    auto &write_buffer = m_write_buffers[domain];
    auto &read_buffer = m_read_buffers[domain];

    size_t write_size = write_buffer.size();
    size_t read_size = read_buffer.size();
    size_t cap = write_buffer.max_size == 0 ? 1 : write_buffer.max_size;

    if (!m_is_write_mode[domain]) {
      if ((write_size > m_wr_high_watermark * cap) || read_size == 0) {
        m_is_write_mode[domain] = 1;
      }
    } else {
      if ((write_size < m_wr_low_watermark * cap) && read_size != 0) {
        m_is_write_mode[domain] = 0;
      }
    }
  }

  static bool same_rowgroup_prefix(const AddrVec_t &a, const AddrVec_t &b, int bank_idx) {
    for (int i = 0; i < bank_idx + 1; i++) {
      if (a[i] != b[i] && a[i] != -1 && b[i] != -1) {
        return false;
      }
    }
    return true;
  }

  bool better_candidate(ReqBuffer::iterator lhs, ReqBuffer::iterator rhs) {
    bool ready_lhs = m_dram->check_ready(lhs->command, lhs->addr_vec);
    bool ready_rhs = m_dram->check_ready(rhs->command, rhs->addr_vec);

    if (ready_lhs ^ ready_rhs) {
      return ready_lhs;
    }

    if (lhs->activated != rhs->activated) {
      return lhs->activated < rhs->activated;
    }

    return lhs->arrive <= rhs->arrive;
  }

  bool schedule_request(ReqBuffer::iterator &req_it, ReqBuffer *&req_buffer) {
    bool request_found = false;

    if (req_it = m_scheduler->get_best_request(m_active_buffer); req_it != m_active_buffer.end()) {
      if (m_dram->check_ready(req_it->command, req_it->addr_vec)) {
        request_found = true;
        req_buffer = &m_active_buffer;
      }
    }

    if (!request_found) {
      if (m_priority_buffer.size() != 0) {
        req_buffer = &m_priority_buffer;
        req_it = m_priority_buffer.begin();
        req_it->command = m_dram->get_preq_command(req_it->final_command, req_it->addr_vec);

        request_found = m_dram->check_ready(req_it->command, req_it->addr_vec);
        if (!request_found && m_priority_buffer.size() != 0) {
          return false;
        }
      }
    }

    if (!request_found) {
      bool have_candidate = false;
      ReqBuffer::iterator best_it;
      ReqBuffer *best_buffer = nullptr;

      for (size_t domain = 0; domain < m_num_domains; ++domain) {
        set_write_mode(domain);
        ReqBuffer &buffer = m_is_write_mode[domain] ? m_write_buffers[domain] : m_read_buffers[domain];

        if (buffer.size() == 0) {
          continue;
        }

        auto candidate = m_scheduler->get_best_request(buffer);
        if (candidate == buffer.end()) {
          continue;
        }

        if (!have_candidate) {
          have_candidate = true;
          best_it = candidate;
          best_buffer = &buffer;
        } else if (better_candidate(candidate, best_it)) {
          best_it = candidate;
          best_buffer = &buffer;
        }
      }

      if (have_candidate) {
        req_it = best_it;
        req_buffer = best_buffer;
        request_found = m_dram->check_ready(req_it->command, req_it->addr_vec);
      }
    }

    if (request_found && m_dram->m_command_meta(req_it->command).is_closing) {
      auto &rowgroup = req_it->addr_vec;
      for (auto it = m_active_buffer.begin(); it != m_active_buffer.end(); it++) {
        if (same_rowgroup_prefix(it->addr_vec, rowgroup, m_bank_addr_idx)) {
          request_found = false;
          break;
        }
      }
    }

    return request_found;
  }
};

} // namespace Ramulator
