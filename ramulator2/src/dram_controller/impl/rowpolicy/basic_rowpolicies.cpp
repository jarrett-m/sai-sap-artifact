#include <vector>

#include "base/base.h"
#include "dram_controller/controller.h"
#include "dram_controller/rowpolicy.h"
#include "dram_controller/scheduler.h"

namespace Ramulator {

class OpenRowPolicy : public IRowPolicy, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IRowPolicy, OpenRowPolicy, "OpenRowPolicy", "Open Row Policy.")
private:
public:
  void init() override {};

  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {};

  void update(bool request_found, ReqBuffer::iterator &req_it) override {
    // OpenRowPolicy does not need to take any actions
  };
};

class ClosedRowPolicy : public IRowPolicy, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IRowPolicy, ClosedRowPolicy, "ClosedRowPolicy", "Close Row Policy.")
private:
  IDRAM *m_dram;

  int m_PRE_req_id = -1;

  int m_cap = -1;

  int m_rank_level = -1;
  int m_bankgroup_level = -1;
  int m_bank_level = -1;
  int m_row_level = -1;
  int m_num_ranks = -1;
  int m_num_bankgroups = -1;
  int m_num_banks = -1;

  int s_num_close_reqs = 0;

  std::vector<uint64_t> m_col_accesses;

public:
  void init() override {};

  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    m_ctrl = cast_parent<IDRAMController>();
    m_dram = m_ctrl->m_dram;

    m_cap = param<int>("cap").default_val(10000000); // TODO

    m_rank_level = m_dram->m_levels("rank");
    m_bankgroup_level = m_dram->m_levels("bankgroup");
    m_bank_level = m_dram->m_levels("bank");
    m_row_level = m_dram->m_levels("row");

    m_PRE_req_id = m_dram->m_requests("close-row");

    m_num_ranks = m_dram->get_level_size("rank");
    m_num_bankgroups = m_dram->get_level_size("bankgroup");
    m_num_banks = m_dram->get_level_size("bank");

    m_col_accesses.resize(m_num_banks * m_num_bankgroups * m_num_ranks, 0);

    register_stat(s_num_close_reqs).name("num_close_reqs");
  };

  void update(bool request_found, ReqBuffer::iterator &req_it) override {

    if (!request_found)
      return;

    if (m_dram->m_command_meta(req_it->command).is_closing ||
        m_dram->m_command_meta(req_it->command).is_refreshing) // PRE or REF
    {

      if (req_it->addr_vec[m_bankgroup_level] == -1 && req_it->addr_vec[m_bank_level] == -1) { // all bank closes
        for (int b = 0; b < m_num_banks; b++) {
          for (int bg = 0; bg < m_num_bankgroups; bg++) {
            int rank_id = req_it->addr_vec[m_rank_level];
            int flat_bank_id = b + bg * m_num_banks + rank_id * m_num_banks * m_num_bankgroups;
            m_col_accesses[flat_bank_id] = 0;
          }
        }
      } else if (req_it->addr_vec[m_bankgroup_level] == -1) { // same bank closes
        for (int bg = 0; bg < m_num_bankgroups; bg++) {
          int bank_id = req_it->addr_vec[m_bank_level];
          int rank_id = req_it->addr_vec[m_rank_level];
          int flat_bank_id = bank_id + bg * m_num_banks + rank_id * m_num_banks * m_num_bankgroups;
          m_col_accesses[flat_bank_id] = 0;
        }
      } else { // single bank closes  (PRE, VRR, RDA, WRA)
        int flat_bank_id = req_it->addr_vec[m_bank_level] + req_it->addr_vec[m_bankgroup_level] * m_num_banks +
                           req_it->addr_vec[m_rank_level] * m_num_banks * m_num_bankgroups;

        m_col_accesses[flat_bank_id] = 0;
      }
    } else if (m_dram->m_command_meta(req_it->command).is_accessing) // RD or WR
    {
      int flat_bank_id = req_it->addr_vec[m_bank_level] + req_it->addr_vec[m_bankgroup_level] * m_num_banks +
                         req_it->addr_vec[m_rank_level] * m_num_banks * m_num_bankgroups;

      m_col_accesses[flat_bank_id]++;

      if (m_col_accesses[flat_bank_id] >= m_cap) {
        Request req(req_it->addr_vec, m_PRE_req_id);
        m_ctrl->priority_send(req);
        m_col_accesses[flat_bank_id] = 0;
        s_num_close_reqs++;
      }
    }
  };
};
class SimpleClosedRowPolicy : public IRowPolicy, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IRowPolicy, SimpleClosedRowPolicy, "SimpleClosedRowPolicy",
                                    "Simple Close Row Policy.")
private:
  IDRAM *m_dram;
  int m_PRE_req_id = -1;
  int s_num_close_reqs = 0;

public:
  void init() override {};

  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    m_ctrl = cast_parent<IDRAMController>();
    m_dram = m_ctrl->m_dram;

    // Get the request ID for "close-row" (PRE)
    m_PRE_req_id = m_dram->m_requests("close-row");

    // Register stats
    register_stat(s_num_close_reqs).name("num_close_reqs");
  };

  void update(bool request_found, ReqBuffer::iterator &req_it) override {

    // If no request was issued this cycle, do nothing
    if (!request_found)
      return;

    const auto &meta = m_dram->m_command_meta(req_it->command);

    // 1. Check if the command was an Access (Read or Write)
    if (meta.is_accessing) {

      // 2. Check if the command is NOT already closing the row
      //    (i.e., if it is RD or WR, we close it. If it is RDA/WRA, we leave it alone)
      if (!meta.is_closing) {

        // Create a PRE request for the same address vector
        Request req(req_it->addr_vec, m_PRE_req_id);

        // Send it to the controller's priority buffer immediately
        m_ctrl->priority_send(req);

        s_num_close_reqs++;
      }
    }
  };
};
} // namespace Ramulator
