#include "dram/dram.h"
#include "dram/lambdas.h"
#include "dram_controller/controller.h"
#include "dram_controller/plugin.h"
#include "dram_controller/refresh.h"
#include "dram_controller/rowpolicy.h"
#include "dram_controller/scheduler.h"
#include "memory_system/memory_system.h"

#include <algorithm>
#include <deque>
#include <map>
#include <vector>

#include "dram_controller/impl/scheduler/rta_ddr3_scheduler.h"
namespace Ramulator {

// =============================================================================
// 1. RtaDdr3Scheduler Declaration & Definition
// =============================================================================


// =============================================================================
// 2. RtaDdr3Controller Definition
// =============================================================================

class RtaDdr3Controller final : public IDRAMController, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IDRAMController, RtaDdr3Controller, "RTA_DDR3", "RTA DDR3 Controller.")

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

  const Clk_t CYCLES_PER_TURN = 14; // Reduced turn cycles since we only issue 2 requests
  const Clk_t CYCLES_PER_GAP = 0;

  float m_wr_low_watermark = 0.2f;
  float m_wr_high_watermark = 0.8f;
  std::vector<uint8_t> m_is_write_mode;
  size_t m_num_cores = 0;

  RtaDdr3Scheduler *m_scheduler = nullptr;
  IScheduler *m_base_scheduler = nullptr;
  IRefreshManager *m_refresh = nullptr;
  std::vector<IControllerPlugin *> m_plugins;

  size_t s_num_read_reqs = 0;
  size_t s_num_write_reqs = 0;
  size_t s_read_latency = 0;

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
    m_rowpolicy = create_child_ifce<IRowPolicy>();
    m_base_scheduler = create_child_ifce<IScheduler>();
    m_scheduler = dynamic_cast<RtaDdr3Scheduler *>(m_base_scheduler);

    if (!m_scheduler) {
      throw std::runtime_error("RTA_DDR3 controller requires 'RTA_DDR3_Scheduler'!");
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
    m_tRCD = m_dram->m_timing_vals("nRCD");
    register_stat(s_num_read_reqs).name("num_read_reqs_{}", m_channel_id);
    register_stat(s_num_write_reqs).name("num_write_reqs_{}", m_channel_id);
    register_stat(s_read_latency).name("read_latency_{}", m_channel_id);
  };

  bool send(Request &req) override {
    if (req.source_id < 0 || req.source_id >= (int)m_num_cores) {
      req.source_id = req.addr % (int)m_num_cores;
    }
    int core_id = req.source_id;
    req.final_command = m_dram->m_request_translations(req.type_id);

    switch (req.type_id) {
    case Request::Type::Read: {
      s_num_read_reqs++;
      break;
    }
    case Request::Type::Write: {
      s_num_write_reqs++;
      break;
    }
    }

    // Forward existing write requests to incoming read requests
    if (req.type_id == Request::Type::Read) {
      auto compare_addr = [req](const Request &wreq) { return wreq.addr == req.addr; };
      if (std::find_if(m_write_buffer.at(core_id).begin(), m_write_buffer.at(core_id).end(), compare_addr) !=
          m_write_buffer.at(core_id).end()) {
        // The request will depart at the next cycle
        req.depart = m_clk + 1;
        pending.push_back(req);
        return true;
      }
    }
    if (m_write_buffer.at(core_id).size() >= m_write_buffer.at(core_id).max_size) {
      req.arrive = -1;
      return false;
    }
    bool is_success = false;
    req.arrive = m_clk;
    if (req.type_id == Request::Type::Read) {
      is_success = m_read_buffer.at(core_id).enqueue(req);
    } else if (req.type_id == Request::Type::Write) {
      is_success = m_write_buffer.at(core_id).enqueue(req);
      ;
    } else {
      throw std::runtime_error("Invalid request type!");
    }
    if (!is_success) {
      // We could not enqueue the request
      req.arrive = -1;
      return false;
    }

    return true;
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
    Clk_t total_period = CYCLES_PER_TURN + CYCLES_PER_GAP;

    if (rel_time >= total_period) {
      m_turn_start_clk = m_clk;
      m_current_core = (m_current_core + 1) % m_num_cores;
      m_batch_created_this_turn = false;
      m_rank_turn = (m_rank_turn + 1) % 4;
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
      // Per-command trace print. MUST stay false for real runs — at true it
      // writes one line per issued command (500-700MB logs at 5M+5M).
      bool debug_mode = false;
      if (debug_mode && request_found) {
        Clk_t rel_time = m_clk - m_turn_start_clk;

        // --- 1. Determine Slot Type (Logic you provided) ---
        std::string slot_type = "UNKNOWN";
        bool is_write_req = (req_it->type_id == Request::Type::Write);
        bool is_reserved_time = false;

        if (is_write_req) {
          if (rel_time == 6 || rel_time == 13)
            is_reserved_time = true;
        } else {
          if (rel_time == 0 || rel_time == 7)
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
        // int bg = req_it->addr_vec[2];
        int ba = req_it->addr_vec[2];
        int ro = req_it->addr_vec[3];
        int co = req_it->addr_vec[4];
        auto cmd = req_it->command;
        if (req_it->command == req_it->final_command) {
          auto cmd = req_it->real_final_command;
        }
        // --- 3. Detailed Print ---
        std::cout << std::dec << "[Cycle " << m_clk << "] " << "[Rel " << rel_time << "] " << "[Core "
                  << req_it->source_id << "] " << "CMD: " << cmd << " " // Command Name (e.g., WR, RD, ACT)
                  << "| Addr: " << "Ra:" << ra
                  << " "
                  // << "BG:" << bg << " "
                  << "Ba:" << ba << " " << "Row:" << ro << " " << "Col:" << std::hex << co << std::dec
                  << " " // Col in Hex often easier
                  << "| Type: " << slot_type << std::endl;
      }

      int r = req_it->addr_vec[1];
      int bg = req_it->addr_vec[2];
      int b = req_it->addr_vec[2];
      int row = req_it->addr_vec[3];

      if (req_it->command == req_it->final_command) {
        m_dram->issue_command(req_it->real_final_command, req_it->addr_vec);
      } else {
        m_dram->issue_command(req_it->command, req_it->addr_vec);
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

      bool served_real = false;
      if (target_buf->size() > 0) {
        for (auto &req : *target_buf)
          req.command = m_dram->get_preq_command(req.final_command, req.addr_vec);

        auto batch_iters = m_scheduler->find_best_batch(*target_buf, m_rank_turn);
        m_scheduler->optimize_batch_closing(batch_iters);
        for (auto it : batch_iters) {
          if (!it->is_dummy)
            served_real = true;
          m_planned_batch.push_back(*it);
        }
      }
      // bs0 stat: a turn that serviced no real request (empty buffer or
      // nothing eligible for this rank) — mirrors RTA_DDR4/RTA_DDR5.
      if (!served_real)
        m_scheduler->record_empty_turn();
      m_batch_created_this_turn = true;
    }

    // =========================================================
    // 3. EXECUTION PATH A: The "Slot" (ACT or Virtual ACT)
    // =========================================================
    int slot_index = -1;
    bool is_write_batch = (!m_planned_batch.empty() && m_planned_batch[0].type_id == Request::Type::Write);

    if (is_write_batch) {
      if (rel_time == 6)
        slot_index = 0;
      else if (rel_time == 13)
        slot_index = 1;
    } else {
      if (rel_time == 0)
        slot_index = 0;
      else if (rel_time == 7)
        slot_index = 1;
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
              if (slot_index == 1) {
                m_planned_batch.clear();
              }
              return true;
            } else {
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
          find_in_source_buffers(target_req, source_it);
          throw std::runtime_error("An error occurred: not in source buffer.");
        }
      } else {
        if (slot_index == 1) {
          m_planned_batch.clear();
        }
      }
    }

    if (slot_index == 1) {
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
        if (m_clk != it->earliest_cas_time) {
          assert(false);
        }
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
    if (pending.size()) {
      auto &req = pending[0];
      if (req.depart <= m_clk) {
        if (req.depart - req.arrive > 1)
          s_read_latency += req.depart - req.arrive;
        if (req.callback)
          req.callback(req);
        pending.pop_front();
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
