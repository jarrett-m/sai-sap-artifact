// RtaDdr4Scheduler — RTA batch scheduler for DDR4. Extracted from fp2_dram_controller.cpp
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

class RtaDdr4Scheduler : public IScheduler, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IScheduler, RtaDdr4Scheduler, "RTA_DDR4_Scheduler", "Batch-aware Scheduler.")

private:
  IDRAM *m_dram = nullptr;
  int m_cmd_rd = -1;
  int m_cmd_wr = -1;
  int m_cmd_rda = -1;
  int m_cmd_wra = -1;
  int m_num_ranks = 1;
  Request m_dummy_req{-1, -1};
  ReqBuffer m_dummy_buffer;

  // --- STATISTICS MEMBERS ---
  // Batch Size Distribution
  size_t s_batch_size_0 = 0;  // empty turn — set externally (no real reqs in the batch)
  size_t s_batch_size_1 = 0;
  size_t s_batch_size_2 = 0;
  size_t s_batch_size_3 = 0;
  size_t s_batch_size_4 = 0;

  // Stall taxonomy: every turn fires exactly one of these counters.
  // (a) buffer for (current core) is COMPLETELY empty       -> s_stall_no_demand
  // (b) buffer non-empty but no req matches the rank turn   -> s_stall_wrong_rank
  // (c) some reqs match rank but batch is partial (1/2/3)   -> s_stall_partial_bg
  // (d) full 4-slot batch fires                              -> s_stall_full_batch
  size_t s_stall_no_demand = 0;
  size_t s_stall_wrong_rank = 0;
  size_t s_stall_partial_bg = 0;
  size_t s_stall_full_batch = 0;

  // When buffer is non-empty at a turn, how many of those reqs were on the
  // current rank turn? Sum across all such turns + number of such turns lets
  // us compute the per-turn average "demand on the served rank".
  size_t s_rank_demand_sum = 0;
  size_t s_rank_demand_turns = 0;
  // Also: total demand in core's buffer at turn-creation time, summed.
  size_t s_buf_size_sum_at_turn = 0;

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
    register_stat(s_stall_no_demand).name("stall_no_demand_count");
    register_stat(s_stall_wrong_rank).name("stall_wrong_rank_count");
    register_stat(s_stall_partial_bg).name("stall_partial_bg_count");
    register_stat(s_stall_full_batch).name("stall_full_batch_count");
    register_stat(s_rank_demand_sum).name("rank_demand_sum");
    register_stat(s_rank_demand_turns).name("rank_demand_turns");
    register_stat(s_buf_size_sum_at_turn).name("buf_size_sum_at_turn");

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

  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    auto *parent = cast_parent<IDRAMController>();
    if (!parent)
      throw std::runtime_error("RtaDdr4Scheduler must have a parent IDRAMController");
    m_dram = parent->m_dram;
    m_cmd_rd = m_dram->m_commands("RD");
    m_cmd_wr = m_dram->m_commands("WR");
    m_cmd_rda = m_dram->m_commands("RDA");
    m_cmd_wra = m_dram->m_commands("WRA");
    m_num_ranks = std::max(1, m_dram->get_level_size("rank"));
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

  // Custom method (NOT an override)
  // Increment the empty-turn stat from the controller when the core's
  // request buffer is empty so find_best_batch is never called.
  void record_empty_turn() {
    s_batch_size_0++;
    s_stall_no_demand++;
  }

  // Called from schedule_request when the buffer is non-empty so we can
  // record per-turn stats about how much demand was actually on the served
  // rank.
  void record_turn_with_buffer(size_t buf_size, int demands_on_rank, int batch_size) {
    s_buf_size_sum_at_turn += buf_size;
    s_rank_demand_sum += demands_on_rank;
    s_rank_demand_turns++;
    if (batch_size == 0)
      s_stall_wrong_rank++;
    else if (batch_size < 4)
      s_stall_partial_bg++;
    else
      s_stall_full_batch++;
  }

  std::vector<ReqBuffer::iterator> find_best_batch(ReqBuffer &buffer, int rank_turn) {
    auto dummy_it = m_dummy_buffer.begin();

    // --- Helper Lambda to Record Stats ---
    auto record_batch_stats = [&](const std::vector<ReqBuffer::iterator> &batch) {
      int real_reqs = 0;
      for (const auto &it : batch) {
        if (!it->is_dummy)
          real_reqs++;
      }

      switch (real_reqs) {
      case 0:
        s_batch_size_0++;
        break;
      case 1:
        s_batch_size_1++;
        break;
      case 2:
        s_batch_size_2++;
        break;
      case 3:
        s_batch_size_3++;
        break;
      case 4:
        s_batch_size_4++;
        break;
      default:
        break;
      }
    };

    // -----------------------------------------------------------------------
    // 1. Binning
    //    bins[rank][cmd_type][bg] = list of iterators
    // -----------------------------------------------------------------------
    std::map<int, std::map<int, std::map<int, std::vector<ReqBuffer::iterator>>>> bins;

    ReqBuffer::iterator best_single_candidate = buffer.end();

    const int bg_level = 2;
    const int bank_level = 3;
    const int row_level = 4;

    for (auto it = buffer.begin(); it != buffer.end(); ++it) {
      int rank = it->addr_vec[1];
      if (rank % m_num_ranks != rank_turn)
        continue;

      int bg = it->addr_vec[bg_level];
      int cmd_type = (int)it->final_command;
      bins[rank][cmd_type][bg].push_back(it);

      if (best_single_candidate == buffer.end() || it->arrive < best_single_candidate->arrive) {
        best_single_candidate = it;
      }
    }

    // -----------------------------------------------------------------------
    // Helper: find a row-hit pair (same bank + same row) within a list.
    // Falls back to a different-bank pair within the same BG.
    // Returns {buffer.end(), buffer.end()} if nothing found.
    // -----------------------------------------------------------------------
    auto find_row_hit_pair =
        [&](const std::vector<ReqBuffer::iterator> &list) -> std::pair<ReqBuffer::iterator, ReqBuffer::iterator> {
      if (list.size() < 2)
        return {buffer.end(), buffer.end()};

      // Primary: same bank, same row (true row hit)
      for (size_t i = 0; i < list.size(); i++)
        for (size_t j = i + 1; j < list.size(); j++) {
          auto r1 = list[i], r2 = list[j];
          if (r1->addr_vec[bank_level] == r2->addr_vec[bank_level] &&
              r1->addr_vec[row_level] == r2->addr_vec[row_level])
            return {r1, r2};
        }

      // Secondary: different banks (same BG, avoids bank conflict)
      for (size_t i = 0; i < list.size(); i++)
        for (size_t j = i + 1; j < list.size(); j++) {
          auto r1 = list[i], r2 = list[j];
          if (r1->addr_vec[bank_level] != r2->addr_vec[bank_level])
            return {r1, r2};
        }

      return {buffer.end(), buffer.end()};
    };

    // -----------------------------------------------------------------------
    // Helper: given a bg_map, return the first request in bg `id`, or
    // buffer.end() if that BG doesn't exist / is empty.
    // -----------------------------------------------------------------------
    auto head_of = [&](const std::map<int, std::vector<ReqBuffer::iterator>> &bg_map, int id) -> ReqBuffer::iterator {
      auto it = bg_map.find(id);
      if (it == bg_map.end() || it->second.empty())
        return buffer.end();
      return it->second[0];
    };

    // -----------------------------------------------------------------------
    // 2. Iterate through valid ranks / command types
    // -----------------------------------------------------------------------
    for (auto &[rank, cmd_map] : bins) {
      if (rank % m_num_ranks != rank_turn) // redundant safety check
        continue;

      std::vector<int> commands_to_check;
      if (cmd_map.count(m_cmd_rd))
        commands_to_check.push_back(m_cmd_rd);
      if (cmd_map.count(m_cmd_wr))
        commands_to_check.push_back(m_cmd_wr);

      for (int cmd : commands_to_check) {
        auto &bg_map = cmd_map[cmd];

        // Collect available BG ids for convenience
        std::vector<int> bg_ids;
        for (auto &[bg_id, _] : bg_map)
          bg_ids.push_back(bg_id);

        // ----------------------------------------------------------------
        // PRIORITY 1: 4 reqs, 4 BGs  →  [A, B, C, D]
        // ----------------------------------------------------------------
        if (bg_ids.size() >= 4) {
          std::vector<ReqBuffer::iterator> batch;
          for (int i = 0; i < 4; i++)
            batch.push_back(bg_map[bg_ids[i]][0]);
          optimize_batch_closing(batch);
          record_batch_stats(batch);
          return batch;
        }

        // ----------------------------------------------------------------
        // PRIORITY 2: 4 reqs, 2 BGs, 2 row-hit pairs  →  [A, B, A, B]
        // ----------------------------------------------------------------
        {
          std::vector<int> bgs_with_hits;
          std::map<int, std::pair<ReqBuffer::iterator, ReqBuffer::iterator>> hit_pairs;
          for (auto &[bg_id, req_list] : bg_map) {
            auto pair = find_row_hit_pair(req_list);
            if (pair.first != buffer.end()) {
              bgs_with_hits.push_back(bg_id);
              hit_pairs[bg_id] = pair;
            }
          }
          if (bgs_with_hits.size() >= 2) {
            int bg_a = bgs_with_hits[0], bg_b = bgs_with_hits[1];
            std::vector<ReqBuffer::iterator> batch = {hit_pairs[bg_a].first, hit_pairs[bg_b].first,
                                                      hit_pairs[bg_a].second, hit_pairs[bg_b].second};
            optimize_batch_closing(batch);
            record_batch_stats(batch);
            return batch;
          }
        }

        // ----------------------------------------------------------------
        // PRIORITY 3: 4 reqs, 3 BGs, hit pair at slots (0,2)  →  [A, B, A, C]
        // (original P3 — major hit in slots 0 & 2, two different minors)
        // ----------------------------------------------------------------
        for (auto &[bg_major, list_major] : bg_map) {
          auto major_pair = find_row_hit_pair(list_major);
          if (major_pair.first == buffer.end())
            continue;

          std::vector<int> minors;
          for (auto &[bg_minor, _] : bg_map)
            if (bg_minor != bg_major)
              minors.push_back(bg_minor);

          if (minors.size() >= 2) {
            // [A, B, A, C]
            std::vector<ReqBuffer::iterator> batch = {major_pair.first, bg_map[minors[0]][0], major_pair.second,
                                                      bg_map[minors[1]][0]};
            optimize_batch_closing(batch);
            record_batch_stats(batch);
            return batch;
          }
        }

        // ----------------------------------------------------------------
        // PRIORITY 4 (NEW): 4 reqs, 3 BGs, hit pair at slots (0,3)  →  [A, B, C, A]
        // Major BG reused at slot 0 and slot 3; two different minors fill 1 & 2.
        // ----------------------------------------------------------------
        for (auto &[bg_major, list_major] : bg_map) {
          auto major_pair = find_row_hit_pair(list_major);
          if (major_pair.first == buffer.end())
            continue;

          std::vector<int> minors;
          for (auto &[bg_minor, _] : bg_map)
            if (bg_minor != bg_major)
              minors.push_back(bg_minor);

          if (minors.size() >= 2) {
            // [A, B, C, A]  — major at slot 0 & 3, minors fill 1 & 2
            std::vector<ReqBuffer::iterator> batch = {major_pair.first, bg_map[minors[0]][0], bg_map[minors[1]][0],
                                                      major_pair.second};
            optimize_batch_closing(batch);
            record_batch_stats(batch);
            return batch;
          }
        }

        // ----------------------------------------------------------------
        // PRIORITY 5 (NEW): 4 reqs, 3 BGs, hit pair at slots (1,3)  →  [A, B, C, B]
        // Minor BG reused at slot 1 and slot 3; two other BGs fill 0 & 2.
        // ----------------------------------------------------------------
        for (auto &[bg_hit, list_hit] : bg_map) {
          auto hit_pair = find_row_hit_pair(list_hit);
          if (hit_pair.first == buffer.end())
            continue;

          std::vector<int> others;
          for (auto &[bg_other, _] : bg_map)
            if (bg_other != bg_hit)
              others.push_back(bg_other);

          if (others.size() >= 2) {
            // [A, B, C, B]  — hit BG at slots 1 & 3, others fill 0 & 2
            std::vector<ReqBuffer::iterator> batch = {bg_map[others[0]][0], hit_pair.first, bg_map[others[1]][0],
                                                      hit_pair.second};
            optimize_batch_closing(batch);
            record_batch_stats(batch);
            return batch;
          }
        }

        // ----------------------------------------------------------------
        // PRIORITY 6: 3 reqs, 3 BGs  →  [A, B, C, _]
        // ----------------------------------------------------------------
        if (bg_ids.size() >= 3) {
          std::vector<ReqBuffer::iterator> batch;
          for (int i = 0; i < 3; i++)
            batch.push_back(bg_map[bg_ids[i]][0]);
          batch.push_back(dummy_it);
          optimize_batch_closing(batch);
          record_batch_stats(batch);
          return batch;
        }

        // ----------------------------------------------------------------
        // PRIORITY 7: 3 reqs, 2 BGs, hit at slots (0,2)  →  [A, B, A, _]
        // (original P5)
        // ----------------------------------------------------------------
        for (auto &[bg_major, list_major] : bg_map) {
          auto major_pair = find_row_hit_pair(list_major);
          if (major_pair.first == buffer.end())
            continue;

          for (auto &[bg_minor, list_minor] : bg_map) {
            if (bg_minor == bg_major)
              continue;
            // [A, B, A, _]
            std::vector<ReqBuffer::iterator> batch = {major_pair.first, list_minor[0], major_pair.second, dummy_it};
            optimize_batch_closing(batch);
            record_batch_stats(batch);
            return batch;
          }
        }

        // ----------------------------------------------------------------
        // PRIORITY 8 (NEW): 3 reqs, 2 BGs, hit at slots (0,3)  →  [A, B, _, A]
        // ----------------------------------------------------------------
        for (auto &[bg_major, list_major] : bg_map) {
          auto major_pair = find_row_hit_pair(list_major);
          if (major_pair.first == buffer.end())
            continue;

          for (auto &[bg_minor, list_minor] : bg_map) {
            if (bg_minor == bg_major)
              continue;
            // [A, B, _, A]
            std::vector<ReqBuffer::iterator> batch = {major_pair.first, list_minor[0], dummy_it, major_pair.second};
            optimize_batch_closing(batch);
            record_batch_stats(batch);
            return batch;
          }
        }

        // ----------------------------------------------------------------
        // PRIORITY 9 (NEW): 3 reqs, 2 BGs, hit at slots (1,3)  →  [A, B, _, B]
        // ----------------------------------------------------------------
        for (auto &[bg_hit, list_hit] : bg_map) {
          auto hit_pair = find_row_hit_pair(list_hit);
          if (hit_pair.first == buffer.end())
            continue;

          for (auto &[bg_other, list_other] : bg_map) {
            if (bg_other == bg_hit)
              continue;
            // [A, B, _, B]
            std::vector<ReqBuffer::iterator> batch = {list_other[0], hit_pair.first, dummy_it, hit_pair.second};
            optimize_batch_closing(batch);
            record_batch_stats(batch);
            return batch;
          }
        }

        // ----------------------------------------------------------------
        // PRIORITY 10: 2 reqs, 2 BGs  →  [A, B, _, _]
        // (original P6)
        // ----------------------------------------------------------------
        if (bg_ids.size() >= 2) {
          std::vector<ReqBuffer::iterator> batch = {bg_map[bg_ids[0]][0], bg_map[bg_ids[1]][0], dummy_it, dummy_it};
          optimize_batch_closing(batch);
          record_batch_stats(batch);
          return batch;
        }

        // ----------------------------------------------------------------
        // PRIORITY 11: 2 reqs, 1 BG, hit at slots (0,2)  →  [A, _, A, _]
        // (original P7)
        // ----------------------------------------------------------------
        for (auto &[bg_id, req_list] : bg_map) {
          auto pair = find_row_hit_pair(req_list);
          if (pair.first == buffer.end())
            continue;

          std::vector<ReqBuffer::iterator> batch = {pair.first, dummy_it, pair.second, dummy_it};
          optimize_batch_closing(batch);
          record_batch_stats(batch);
          return batch;
        }

        // ----------------------------------------------------------------
        // PRIORITY 12 (NEW): 2 reqs, 1 BG, hit at slots (0,3)  →  [A, _, _, A]
        // ----------------------------------------------------------------
        for (auto &[bg_id, req_list] : bg_map) {
          auto pair = find_row_hit_pair(req_list);
          if (pair.first == buffer.end())
            continue;

          std::vector<ReqBuffer::iterator> batch = {pair.first, dummy_it, dummy_it, pair.second};
          optimize_batch_closing(batch);
          record_batch_stats(batch);
          return batch;
        }

        // ----------------------------------------------------------------
        // PRIORITY 13 (NEW): 2 reqs, 1 BG, hit at slots (1,3)  →  [_, A, _, A]
        // ----------------------------------------------------------------
        for (auto &[bg_id, req_list] : bg_map) {
          auto pair = find_row_hit_pair(req_list);
          if (pair.first == buffer.end())
            continue;

          std::vector<ReqBuffer::iterator> batch = {dummy_it, pair.first, dummy_it, pair.second};
          optimize_batch_closing(batch);
          record_batch_stats(batch);
          return batch;
        }
      }
    }

    // ----------------------------------------------------------------
    // PRIORITY 14: Fallback — single best request (FCFS among valid ranks)
    // (original P8). Pad to 4 slots so prefetch can fill the trailing dummies.
    // ----------------------------------------------------------------
    if (best_single_candidate != buffer.end()) {
      std::vector<ReqBuffer::iterator> batch = {best_single_candidate, dummy_it, dummy_it, dummy_it};
      optimize_batch_closing(batch);
      record_batch_stats(batch);
      return batch;
    }

    // Empty turn — buffer had no reqs on the current rank turn.
    s_batch_size_0++;
    return {};
  }

  void optimize_batch_closing(std::vector<ReqBuffer::iterator> &batch) {
    // 1. Define Levels (Check your config for exact indices!)
    // Typically: [Channel, Rank, BankGroup, Bank, Row, Column]
    int rank_level = 1;
    int bg_level = 2;
    int bank_level = 3;
    int row_level = 4;

    for (size_t i = 0; i < batch.size(); ++i) {
      if (batch[i]->is_dummy)
        continue;
      auto &current_req = *batch[i];

      // Default: Assume we should close (RDA/WRA) unless we find a reason to
      // stay open
      bool keep_open = false;

      // Look Ahead
      for (size_t j = i + 1; j < batch.size(); ++j) {
        if (batch[j]->is_dummy)
          continue;
        auto &future_req = *batch[j];

        // We only care if the future request hits the EXACT SAME Physical Bank
        // (Must match Rank, BankGroup, AND Bank)
        bool same_rank = (future_req.addr_vec[rank_level] == current_req.addr_vec[rank_level]);
        bool same_bg = (future_req.addr_vec[bg_level] == current_req.addr_vec[bg_level]);
        bool same_bank = (future_req.addr_vec[bank_level] == current_req.addr_vec[bank_level]);

        if (same_rank && same_bg && same_bank) {
          // We found the next request for this specific bank.

          // // Check: Is it the same Row?
          if (future_req.addr_vec[row_level] == current_req.addr_vec[row_level]) {
            keep_open = true; // ROW HIT! Keep it open.
          } else {
            keep_open = false; // ROW CONFLICT! Must close to allow next ACT.
          }

          // We found our answer for this bank, stop looking ahead.
          break;
        }
      }

      // If we didn't find a Hit (keep_open is false), force Auto-Precharge
      if (!keep_open) {
        if (current_req.final_command == m_cmd_rd) {
          current_req.real_final_command = m_cmd_rda;
        } else if (current_req.final_command == m_cmd_wr) {
          current_req.real_final_command = m_cmd_wra;
        }
      } else {
        if (current_req.final_command == m_cmd_rd) {
          current_req.real_final_command = m_cmd_rd;
        } else if (current_req.final_command == m_cmd_wr) {
          current_req.real_final_command = m_cmd_wr;
        }
      }
    }
  }
};

} // namespace Ramulator
