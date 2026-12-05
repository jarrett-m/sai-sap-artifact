#include "sandbox_prefetcher.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace Ramulator {

SandboxPrefetcher::SandboxPrefetcher(const RtaPrefetchContext& ctx)
    : RtaPrefetcher(ctx, /*cache_unified=*/true) {
  m_recent.assign(m_num_cores, std::vector<std::deque<Request>>(m_num_ranks));
  // Per-core, initial offsets {-8..-1, +1..+8} (Pugsley §4.3).
  m_sandbox.assign(m_num_cores, SandboxState{});
  for (auto& st : m_sandbox) {
    for (int i = 0; i < 8; ++i) {
      st.offsets[i] = (int8_t)(-8 + i);
      st.offsets[i + 8] = (int8_t)(i + 1);
    }
    for (int i = 0; i < SANDBOX_NUM_CANDIDATES; ++i)
      st.last_round_seen[sandbox_offset_to_idx(st.offsets[i])] = 0;
  }
}

// Map signed offset O ∈ {-16..-1, +1..+16} to index 0..31.
int SandboxPrefetcher::sandbox_offset_to_idx(int o) {
  if (o < 0) return o + SANDBOX_MAX_OFFSET;       // -16 → 0,  -1 → 15
  return SANDBOX_MAX_OFFSET - 1 + o;              //  +1 → 16, +16 → 31
}
int SandboxPrefetcher::sandbox_idx_to_offset(int idx) {
  if (idx < SANDBOX_MAX_OFFSET) return idx - SANDBOX_MAX_OFFSET;   // 0..15  → -16..-1
  return idx - (SANDBOX_MAX_OFFSET - 1);                            // 16..31 → +1..+16
}

// 2048-bit Bloom over key space. Two independent hashes, 11 bits each.
int SandboxPrefetcher::sandbox_h1(Addr_t key) {
  return (int)((key * 2654435761ULL) & 0x7FFULL);                   // [0, 2048)
}
int SandboxPrefetcher::sandbox_h2(Addr_t key) {
  return (int)((key * 11400714819323198485ULL) & 0x7FFULL);
}
void SandboxPrefetcher::sandbox_bloom_set(uint64_t bloom[SANDBOX_BLOOM_WORDS], Addr_t key) {
  int h1 = sandbox_h1(key);
  int h2 = sandbox_h2(key);
  bloom[h1 >> 6] |= (1ULL << (h1 & 63));
  bloom[h2 >> 6] |= (1ULL << (h2 & 63));
}
bool SandboxPrefetcher::sandbox_bloom_test(const uint64_t bloom[SANDBOX_BLOOM_WORDS], Addr_t key) {
  int h1 = sandbox_h1(key);
  int h2 = sandbox_h2(key);
  return (bloom[h1 >> 6] & (1ULL << (h1 & 63))) &&
         (bloom[h2 >> 6] & (1ULL << (h2 & 63)));
}

// After a full round (16 candidates × 256 demands), drop the 4 lowest-scoring
// and replace with offsets from the inactive pool (LRU by last_round_seen).
void SandboxPrefetcher::sandbox_round_end(SandboxState& st) {
  s_sandbox_rounds_completed++;
  st.round_counter++;

  for (int i = 0; i < SANDBOX_NUM_CANDIDATES; ++i) {
    int oidx = sandbox_offset_to_idx(st.offsets[i]);
    st.last_round_seen[oidx] = st.round_counter;
  }

  int drop_idx[SANDBOX_CYCLE_OUT];
  int drop_count = 0;
  while (drop_count < SANDBOX_CYCLE_OUT) {
    int worst = -1;
    uint32_t worst_score = UINT32_MAX;
    for (int i = 0; i < SANDBOX_NUM_CANDIDATES; ++i) {
      if (!st.completed[i]) continue;
      bool already = false;
      for (int j = 0; j < drop_count; ++j)
        if (drop_idx[j] == i) { already = true; break; }
      if (already) continue;
      if (st.scores[i] < worst_score) {
        worst_score = st.scores[i];
        worst = i;
      }
    }
    if (worst < 0) break;
    drop_idx[drop_count++] = worst;
  }
  if (drop_count == 0) return;

  bool currently_active[SANDBOX_TOTAL_OFFSETS] = {false};
  for (int i = 0; i < SANDBOX_NUM_CANDIDATES; ++i) {
    bool will_drop = false;
    for (int j = 0; j < drop_count; ++j)
      if (drop_idx[j] == i) { will_drop = true; break; }
    if (will_drop) continue;
    currently_active[sandbox_offset_to_idx(st.offsets[i])] = true;
  }

  for (int j = 0; j < drop_count; ++j) {
    int pick_idx = -1;
    uint16_t pick_seen = UINT16_MAX;
    for (int o = 0; o < SANDBOX_TOTAL_OFFSETS; ++o) {
      if (currently_active[o]) continue;
      if (st.last_round_seen[o] < pick_seen) {
        pick_seen = st.last_round_seen[o];
        pick_idx = o;
      }
    }
    if (pick_idx < 0) break;
    currently_active[pick_idx] = true;
    int slot = drop_idx[j];
    st.offsets[slot] = (int8_t)sandbox_idx_to_offset(pick_idx);
    st.scores[slot] = 0;
    st.completed[slot] = false;
    s_sandbox_cycle_outs++;
  }
}

void SandboxPrefetcher::observe_demand(int core, const Request& req) {
  if (core < 0 || core >= (int)m_sandbox.size())
    return;
  // Remember recent demands per (core, rank) so idle-turn manufacturing has a
  // base address to offset from. Pure bookkeeping — does not affect the Bloom /
  // offset evaluation or partial-batch fill below (so non-idle behavior, and the
  // flag-off path, are unchanged).
  if (core < (int)m_recent.size()) {
    int rk = rank_from_addr_vec(req.addr_vec);
    if (rk >= 0 && rk < (int)m_recent[core].size()) {
      auto& rq = m_recent[core][rk];
      rq.push_back(req);
      while ((int)rq.size() > SANDBOX_RECENT_CAP) rq.pop_front();
    }
  }
  auto& st = m_sandbox[core];

  int8_t O_units = st.offsets[st.eval_idx];           // signed col_stride units
  int64_t O_lines = (int64_t)O_units * (int64_t)m_pf_col_stride_cli;
  Addr_t key = prefetch_key(req.addr);

  // (1) Stream-detection multiplier: probe K, K-O, K-2O, K-3O.
  int multiplier = 0;
  if (sandbox_bloom_test(st.bloom, key)) multiplier++;
  if (O_units != 0) {
    Addr_t kmo1 = (Addr_t)((int64_t)key - O_lines);
    Addr_t kmo2 = (Addr_t)((int64_t)key - 2 * O_lines);
    Addr_t kmo3 = (Addr_t)((int64_t)key - 3 * O_lines);
    if (sandbox_bloom_test(st.bloom, kmo1)) multiplier++;
    if (sandbox_bloom_test(st.bloom, kmo2)) multiplier++;
    if (sandbox_bloom_test(st.bloom, kmo3)) multiplier++;
  }
  if (st.eval_score + multiplier <= 1024)
    st.eval_score += (uint16_t)multiplier;

  // (2) Shadow-prefetch (K + O) into sandbox.
  Addr_t pred = (Addr_t)((int64_t)key + O_lines);
  sandbox_bloom_set(st.bloom, pred);

  // (3) End of evaluation period?
  st.eval_count++;
  if ((int)st.eval_count >= SANDBOX_EVAL_PERIOD) {
    st.scores[st.eval_idx] = st.eval_score;
    st.completed[st.eval_idx] = true;
    for (int w = 0; w < SANDBOX_BLOOM_WORDS; ++w) st.bloom[w] = 0;
    st.eval_score = 0;
    st.eval_count = 0;
    st.eval_idx = (uint8_t)((st.eval_idx + 1) % SANDBOX_NUM_CANDIDATES);
    st.round_done++;
    if ((int)st.round_done >= SANDBOX_NUM_CANDIDATES) {
      sandbox_round_end(st);
      st.round_done = 0;
    }
  }
}

// SANDBOX per Shafiee §5: for each real demand (trigger), emit candidates per
// enabled offset (score ≥ cutoff), ordered by |offset| ascending (Pugsley §4.4),
// with §4.5 score-tier prefetch-ahead: score ≥512 also emits base+2O, ≥768 also
// base+3O (Table 1 cutoffs), capped at 8 emissions per trigger (the paper's
// max degree; its bandwidth-estimated budget has no input under a fixed
// schedule, so the cap stands in). Faithful-by-default per user decision
// 2026-07-17; CHAMPSIM_SBOX_NO_DEGREE=1 restores the pre-audit single-line
// variant for diagnostics only.
void SandboxPrefetcher::collect_candidates(std::vector<ReqBuffer::iterator>& batch_iters,
                                           ReqBuffer* active_buffer, int active_cpu,
                                           std::vector<PfCandidate>& out) {
  if (active_cpu >= (int)m_sandbox.size())
    return;
  auto& st = m_sandbox[active_cpu];

  int order[SANDBOX_NUM_CANDIDATES];
  for (int i = 0; i < SANDBOX_NUM_CANDIDATES; ++i) order[i] = i;
  std::sort(order, order + SANDBOX_NUM_CANDIDATES,
            [&](int a, int b) {
              return std::abs((int)st.offsets[a]) <
                     std::abs((int)st.offsets[b]);
            });

  static const bool no_degree =
      std::getenv("CHAMPSIM_SBOX_NO_DEGREE") != nullptr;

  for (auto& it : batch_iters) {
    if (it->is_dummy) continue;
    if (it->scratchpad[0] == 1) continue;
    int emitted = 0;
    for (int oi = 0; oi < SANDBOX_NUM_CANDIDATES; ++oi) {
      int i = order[oi];
      if (i == st.eval_idx) continue;
      if (!st.completed[i]) continue;
      if (st.scores[i] < SANDBOX_CUTOFF_1) continue;
      int O = (int)st.offsets[i];
      if (emitted >= 8) break;
      build_pf_candidate(it, active_cpu, O, active_buffer, out);
      emitted++;
      if (!no_degree) {
        if (st.scores[i] >= 2 * SANDBOX_CUTOFF_1 && emitted < 8) {
          build_pf_candidate(it, active_cpu, 2 * O, active_buffer, out);
          emitted++;
        }
        if (st.scores[i] >= 3 * SANDBOX_CUTOFF_1 && emitted < 8) {
          build_pf_candidate(it, active_cpu, 3 * O, active_buffer, out);
          emitted++;
        }
      }
    }
  }
}

// Synthesize a same-(rank,bg,bank,row) prefetch at `base + offset_units` columns.
// Mirrors RtaPrefetcher::build_pf_candidate's address synthesis + validity checks,
// but takes a remembered demand Request (not a live batch iterator) as the base.
bool SandboxPrefetcher::synth_offset_pf(const Request& base, int offset_units,
                                        Request& out_pf) {
  constexpr int channel_level = 0, rank_level = 1, bg_level = 2, bank_level = 3,
                row_level = 4, col_level = 5;
  if ((int)base.addr_vec.size() <= col_level) return false;
  Addr_t base_key = prefetch_key(base.addr);
  int64_t delta = (int64_t)offset_units * (int64_t)m_pf_col_stride_cli;
  if ((int64_t)base_key + delta < 0) return false;
  Addr_t pred_key = (Addr_t)((int64_t)base_key + delta);

  Request pf = base;
  pf.addr = prefetch_addr_from_key(pred_key);
  pf.type_id = Request::Type::Read;
  pf.scratchpad[0] = 1;
  pf.callback = {};
  pf.arrive = clk();
  pf.is_stat_updated = false;
  pf.is_dummy = false;
  pf.command = -1;
  pf.real_final_command = -1;
  pf.depart = -1;
  pf.activated = 0;
  pf.earliest_cas_time = 0;
  pf.batch_pick_time = -1;
  pf.final_command = dram()->m_request_translations(Request::Type::Read);
  apply_robaracoch_to_pf(pf);
  if ((int)pf.addr_vec.size() <= col_level) return false;
  if (pf.addr_vec[channel_level] != base.addr_vec[channel_level]) return false;
  if (pf.addr_vec[rank_level]   != base.addr_vec[rank_level])   return false;
  if (pf.addr_vec[row_level]    != base.addr_vec[row_level])    return false;
  // Bank-low SAI: an offset in col-stride units legitimately steps bg/bank,
  // so the bg/bank equality applies only to layouts where it is an invariant
  // (mirrors RtaPrefetcher::build_pf_candidate).
  if (m_pf_addr_layout != PrefetchAddrLayout::FP2v6b_BankLow) {
    if (pf.addr_vec[bg_level]   != base.addr_vec[bg_level])   return false;
    if (pf.addr_vec[bank_level] != base.addr_vec[bank_level]) return false;
  }
  out_pf = pf;
  return true;
}

std::vector<ReqBuffer::iterator> SandboxPrefetcher::manufacture_batch(int core, bool /*wmode*/) {
  std::vector<ReqBuffer::iterator> batch;
  // Idle-turn fill: an idle turn is just a batch of dummy slots, filled the same
  // way as a partial batch — here with sandbox's validated offsets applied to the
  // remembered recent demands of this (core, rank). One PF per bank-group keeps
  // it RTA-legal (distinct bank, <=2/BG). Unconditional (no toggle).
  if (core < 0 || core >= (int)m_sandbox.size()) return batch;
  int rank = rank_turn();
  if (core >= (int)m_recent.size() || rank < 0 || rank >= (int)m_recent[core].size())
    return batch;
  auto& recents = m_recent[core][rank];
  if (recents.empty()) return batch;
  // Fill dummy slots with candidates legal against THIS batch (<=2/BG); sandbox
  // additionally keeps one PF per bank-group below.
  const int budget = pf_turn_budget(batch);
  if (budget <= 0) return batch;
  auto& st = m_sandbox[core];
  auto& buf = read_buffer(core);
  constexpr int bg_level = 2;

  // Validated offsets, smallest-magnitude first (same ordering as collect_candidates).
  int order[SANDBOX_NUM_CANDIDATES];
  for (int i = 0; i < SANDBOX_NUM_CANDIDATES; ++i) order[i] = i;
  std::sort(order, order + SANDBOX_NUM_CANDIDATES, [&](int a, int b) {
    return std::abs((int)st.offsets[a]) < std::abs((int)st.offsets[b]);
  });

  std::vector<bool> bg_used;  // one prefetch per bank-group => bank-safe batch
  for (int oi = 0; oi < SANDBOX_NUM_CANDIDATES && (int)batch.size() < budget; ++oi) {
    int i = order[oi];
    if (i == st.eval_idx || !st.completed[i] || st.scores[i] < SANDBOX_CUTOFF_1)
      continue;
    int O = (int)st.offsets[i];
    for (auto rit = recents.rbegin(); rit != recents.rend() && (int)batch.size() < budget; ++rit) {
      Request pf{-1, -1};
      if (!synth_offset_pf(*rit, O, pf)) continue;
      int bg = pf.addr_vec[bg_level];
      if (bg < 0) continue;
      if (bg >= (int)bg_used.size()) bg_used.resize(bg + 1, false);
      if (bg_used[bg]) continue;  // keep one BG per slot (distinct bank => safe)
      // SAME RTA batch legality every other PF path obeys: a manufactured PF must
      // be drainable IN-TURN, so never inject one whose ACT isn't ready or that
      // conflicts with the batch (<=2/BG, no same-bank/diff-row, no same-BG
      // adjacency). Skipping pf_act_ready here let a not-ready ACT linger in the
      // shared CAS buffer and drain into a later core's turn (cross-turn spill).
      if (!pf_bg_count_ok(pf, batch)) continue;
      if (!pf_bank_row_ok(pf, batch)) continue;
      if (!pf_bg_adjacency_ok(pf, batch, batch.size())) continue;
      if (!pf_act_ready(pf)) continue;
      Addr_t pk = prefetch_key(pf.addr);
      auto& cache = prefetch_cache_for_req(core, pf);
      if (std::find(cache.begin(), cache.end(), pk) != cache.end()) continue;
      bool inbuf = false;
      for (auto& e : buf)
        if (prefetch_key(e.addr) == pk) { inbuf = true; break; }
      if (inbuf) continue;
      if (!buf.enqueue(pf)) return batch;
      batch.push_back(std::prev(buf.end()));
      bg_used[bg] = true;
      s_prefetch_issued++;
      note_pf_issue(pk);
      s_sandbox_prefetches_issued++;  // manufactured (idle-turn) issues only
    }
  }
  return batch;
}

} // namespace Ramulator
