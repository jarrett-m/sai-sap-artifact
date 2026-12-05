// RtaDdr3Scheduler — RTA batch scheduler for DDR3. Extracted from rqaddr3_dram_controller.cpp
// (own translation unit lives in the controller that #includes this header).
#pragma once
#include "dram/dram.h"
#include "dram/lambdas.h"
#include "dram_controller/controller.h"
#include "dram_controller/scheduler.h"
#include "base/exception.h"
#include <algorithm>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace Ramulator {

class RtaDdr3Scheduler : public IScheduler, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IScheduler, RtaDdr3Scheduler, "RTA_DDR3_Scheduler", "Batch-aware Scheduler.")

private:
  IDRAM *m_dram = nullptr;
  int m_cmd_rd = -1;
  int m_cmd_wr = -1;
  int m_cmd_rda = -1;
  int m_cmd_wra = -1;
  Request m_dummy_req{-1, -1};
  ReqBuffer m_dummy_buffer;

  // --- STATISTICS MEMBERS ---
  // Batch Size Distribution
  size_t s_batch_size_0 = 0;  // empty turn — set externally (no real reqs in the batch)
  size_t s_batch_size_1 = 0;
  size_t s_batch_size_2 = 0;
  size_t s_batch_size_3 = 0;
  size_t s_batch_size_4 = 0;

  // Bin (Priority) Usage Stats
  size_t s_bin_p1_4req_4bg = 0;       // P1: 4 Reqs, 4 BGs
  size_t s_bin_p2_4req_2bg_hits = 0;  // P2: 4 Reqs, 2 BGs (2 Row Hits)
  size_t s_bin_p3_4req_3bg_mixed = 0; // P3: 4 Reqs, 3 BGs (1 Hit + 2 Singles)
  size_t s_bin_p3_5_4req_inter = 0;   // P3.5: 4 Reqs, General Interleave
  size_t s_bin_p4_3req_3bg = 0;       // P4: 3 Reqs, 3 BGs
  size_t s_bin_p5_3req_2bg_mixed = 0; // P5: 3 Reqs, 2 BGs (1 Hit + 1 Single)
  size_t s_bin_p6_2req_2bg = 0;       // P6: 2 Reqs, 2 BGs
  size_t s_bin_p7_2req_1bg_hit = 0;   // P7: 2 Reqs, 1 BG (Row Hit)
  size_t s_bin_p8_fallback = 0;       // P8: 1 Req Fallback

public:
  void init() override {
    m_dummy_req.is_dummy = true;
    m_dummy_buffer.enqueue(m_dummy_req);

    // --- REGISTER STATISTICS ---
    register_stat(s_batch_size_0).name("batch_size_0_count");
    register_stat(s_batch_size_1).name("batch_size_1_count");
    register_stat(s_batch_size_2).name("batch_size_2_count");
    register_stat(s_batch_size_3).name("batch_size_3_count");
    register_stat(s_batch_size_4).name("batch_size_4_count");

    register_stat(s_bin_p1_4req_4bg).name("bin_p1_4req_4bg");
    register_stat(s_bin_p2_4req_2bg_hits).name("bin_p2_4req_2bg_hits");
    register_stat(s_bin_p3_4req_3bg_mixed).name("bin_p3_4req_3bg_mixed");
    register_stat(s_bin_p3_5_4req_inter).name("bin_p3_5_4req_inter");
    register_stat(s_bin_p4_3req_3bg).name("bin_p4_3req_3bg");
    register_stat(s_bin_p5_3req_2bg_mixed).name("bin_p5_3req_2bg_mixed");
    register_stat(s_bin_p6_2req_2bg).name("bin_p6_2req_2bg");
    register_stat(s_bin_p7_2req_1bg_hit).name("bin_p7_2req_1bg_hit");
    register_stat(s_bin_p8_fallback).name("bin_p8_fallback");
  }

  // Empty turn: the rotation landed on a (core, rank) with no real request —
  // every slot is a dummy. Called by the controller (mirrors RTA_DDR4).
  void record_empty_turn() { s_batch_size_0++; }

  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    auto *parent = cast_parent<IDRAMController>();
    if (!parent)
      throw std::runtime_error("RtaDdr3Scheduler must have a parent IDRAMController");
    m_dram = parent->m_dram;
    m_cmd_rd = m_dram->m_commands("RD");
    m_cmd_wr = m_dram->m_commands("WR");
    m_cmd_rda = m_dram->m_commands("RDA");
    m_cmd_wra = m_dram->m_commands("WRA");
  };

  ReqBuffer::iterator compare(ReqBuffer::iterator req1, ReqBuffer::iterator req2) override {
    bool ready1 = m_dram->check_ready(req1->command, req1->addr_vec);
    bool ready2 = m_dram->check_ready(req2->command, req2->addr_vec);

    if (ready1 ^ ready2)
      return ready1 ? req1 : req2;
    return (req1->activated <= req2->activated) ? req1 : req2;
  }

  ReqBuffer::iterator get_best_request(ReqBuffer &buffer) override {
    if (buffer.size() == 0)
      return buffer.end();

    for (auto &req : buffer) {
      req.command = m_dram->get_preq_command(req.final_command, req.addr_vec);
    }

    auto candidate = buffer.begin();
    for (auto next = std::next(buffer.begin(), 1); next != buffer.end(); next++) {
      candidate = compare(candidate, next);
    }
    return candidate;
  }

  std::vector<ReqBuffer::iterator> find_best_batch(ReqBuffer &buffer, int rank_turn) {
    auto dummy_it = m_dummy_buffer.begin();

    auto record_batch_stats = [&](const std::vector<ReqBuffer::iterator> &batch) {
      int real_reqs = 0;
      for (const auto &it : batch) {
        if (!it->is_dummy)
          real_reqs++;
      }
      if (real_reqs == 1)
        s_batch_size_1++;
      else if (real_reqs == 2)
        s_batch_size_2++;
    };

    // -----------------------------------------------------------------------
    // 1. Binning: bins[rank][cmd_type][bank] = list of iterators
    // -----------------------------------------------------------------------
    std::map<int, std::map<int, std::map<int, std::vector<ReqBuffer::iterator>>>> bins;
    ReqBuffer::iterator best_single_candidate = buffer.end();

    // Adjusted levels for DDR3 (No BankGroup)
    // Confirm these match your specific mapping: typically [Channel(0), Rank(1), Bank(2), Row(3), Col(4)]
    const int bank_level = 2;

    for (auto it = buffer.begin(); it != buffer.end(); ++it) {
      int rank = it->addr_vec[1];
      if (rank % 4 != rank_turn)
        continue;

      int bank = it->addr_vec[bank_level];
      int cmd_type = (int)it->final_command;
      bins[rank][cmd_type][bank].push_back(it);

      if (best_single_candidate == buffer.end() || it->arrive < best_single_candidate->arrive) {
        best_single_candidate = it;
      }
    }

    // -----------------------------------------------------------------------
    // 2. Iterate through valid ranks / command types
    // -----------------------------------------------------------------------
    for (auto &[rank, cmd_map] : bins) {
      if (rank % 4 != rank_turn)
        continue;

      std::vector<int> commands_to_check;
      if (cmd_map.count(m_cmd_rd))
        commands_to_check.push_back(m_cmd_rd);
      if (cmd_map.count(m_cmd_wr))
        commands_to_check.push_back(m_cmd_wr);

      for (int cmd : commands_to_check) {
        auto &bank_map = cmd_map[cmd];

        std::vector<int> bank_ids;
        for (auto &[bank_id, _] : bank_map) {
          bank_ids.push_back(bank_id);
        }

        // ----------------------------------------------------------------
        // PRIORITY 1: 2 reqs, 2 DIFFERENT Banks  →  [A, B]
        // ----------------------------------------------------------------
        if (bank_ids.size() >= 2) {
          std::vector<ReqBuffer::iterator> batch = {bank_map[bank_ids[0]][0], bank_map[bank_ids[1]][0]};
          optimize_batch_closing(batch);
          record_batch_stats(batch);
          return batch;
        }
      }
    }

    // ----------------------------------------------------------------
    // PRIORITY 2: Fallback — single best request
    // ----------------------------------------------------------------
    if (best_single_candidate != buffer.end()) {
      std::vector<ReqBuffer::iterator> batch = {best_single_candidate};
      optimize_batch_closing(batch);
      record_batch_stats(batch);
      return batch;
    }

    return {};
  }

  /// JARRETT2
  void optimize_batch_closing(std::vector<ReqBuffer::iterator> &batch) {
    // 1. Define Levels (Check your config for exact indices!)
    for (size_t i = 0; i < batch.size(); ++i) {
      if (batch[i]->is_dummy)
        continue;
      auto &current_req = *batch[i];
      // Default: Assume we should close (RDA/WRA) unless we find a reason to
      // stay open
      bool keep_open = false;
      if (current_req.final_command == m_cmd_rd) {
        current_req.real_final_command = m_cmd_rda;
      } else if (current_req.final_command == m_cmd_wr) {
        current_req.real_final_command = m_cmd_wra;
      }
    }
  }
};

} // namespace Ramulator
