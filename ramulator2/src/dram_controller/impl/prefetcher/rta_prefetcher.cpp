#include "rta_prefetcher.h"
#include "sandbox_prefetcher.h"
#include "sap_prefetcher.h"

#include <algorithm>
#include <cstdint>
#include <iterator>

namespace Ramulator {

RtaPrefetcher::RtaPrefetcher(const RtaPrefetchContext& ctx, bool cache_unified)
    : m_ctx(ctx), m_cache_unified(cache_unified) {
  m_channel_id = ctx.channel_id;
  m_num_cores = ctx.num_cores;
  m_num_ranks = ctx.num_ranks;
  m_prefetch_line_size = ctx.prefetch_line_size;
  m_prefetch_multi_step = ctx.prefetch_multi_step;
  m_prefetch_degree = ctx.prefetch_degree;
  m_prefetch_cache_size = ctx.prefetch_cache_size;
  m_pf_col_stride_cli = ctx.pf_col_stride_cli;
  m_pf_num_levels = ctx.pf_num_levels;
  m_pf_row_idx = ctx.pf_row_idx;
  m_pf_tx_offset = ctx.pf_tx_offset;
  m_pf_num_channels = ctx.pf_num_channels;
  m_pf_addr_bits = ctx.pf_addr_bits;
  m_pf_addr_layout = ctx.pf_addr_layout;
  m_prefetch_enable = ctx.prefetch_enable;
  m_same_bg_adjacency_forbidden = ctx.same_bg_adjacency_forbidden;

  // PF cache organization (mirrors the old controller setup()):
  // SANDBOX -> one unified deque per core; other kinds -> per-(core, rank).
  if (m_cache_unified) {
    m_prefetch_cache_size_per_rank = m_prefetch_cache_size;
    m_prefetch_cache.resize(m_num_cores);
    for (auto& per_core_cache : m_prefetch_cache)
      per_core_cache.resize(1);
  } else {
    m_prefetch_cache_size_per_rank = std::max(1, m_prefetch_cache_size / m_num_ranks);
    m_prefetch_cache.resize(m_num_cores);
    for (auto& per_core_cache : m_prefetch_cache)
      per_core_cache.resize(m_num_ranks);
  }
}

int RtaPrefetcher::rank_from_addr_vec(const AddrVec_t& addr_vec) const {
  constexpr int rank_level = 1;
  if ((int)addr_vec.size() <= rank_level)
    return 0;
  int rank = addr_vec[rank_level];
  if (rank < 0)
    return 0;
  return rank % m_num_ranks;
}

std::deque<Addr_t>& RtaPrefetcher::prefetch_cache_for_req(int core_id, const Request& req) {
  // SANDBOX uses a single unified per-VM deque at [core][0] (Shafiee §5);
  // other kinds keep the per-(core, rank) split.
  if (m_cache_unified)
    return m_prefetch_cache[core_id][0];
  return m_prefetch_cache[core_id][rank_from_addr_vec(req.addr_vec)];
}

// Replicate the active AddrMapper's apply() for a synthesized prefetch so the
// prefetch is scheduled at the rank/bg/bank/row/col that actually matches its
// physical address. Dispatches on the configured layout — this MUST match the
// top-level AddrMapper.
void RtaPrefetcher::apply_robaracoch_to_pf(Request& pf) const {
  if (m_pf_num_levels <= 0)
    return;
  pf.addr_vec.assign(m_pf_num_levels, -1);
  Addr_t a = static_cast<Addr_t>(pf.addr) >> m_pf_tx_offset;
  auto take = [&a](int bits) {
    Addr_t v = a & ((static_cast<Addr_t>(1) << bits) - 1);
    a >>= bits;
    return static_cast<int>(v);
  };
  int last = m_pf_num_levels - 1;
  switch (m_pf_addr_layout) {
  case PrefetchAddrLayout::RoBaRaCoCh:
    // LSB -> MSB: channel | column | rank | bg | bank | row
    pf.addr_vec[0] = take(m_pf_addr_bits[0]);
    pf.addr_vec[last] = take(m_pf_addr_bits[last]);
    for (int i = 1; i <= m_pf_row_idx; ++i)
      pf.addr_vec[i] = take(m_pf_addr_bits[i]);
    break;
  case PrefetchAddrLayout::RoBaBgCoRaCh:
    // LSB -> MSB: channel | rank | column | bg | bank | row
    pf.addr_vec[0] = take(m_pf_addr_bits[0]);                      // channel
    pf.addr_vec[1] = take(m_pf_addr_bits[1]);                      // rank
    pf.addr_vec[last] = take(m_pf_addr_bits[last]);                // column
    for (int i = 2; i <= m_pf_row_idx; ++i)                        // bg, bank, row
      pf.addr_vec[i] = take(m_pf_addr_bits[i]);
    break;
  case PrefetchAddrLayout::FP2v6_RankXorRow: {
    // Same bit positions as RoBaBgCoRaCh (ch | rank | col | bg | bank | row
    // LSB->MSB), but rank_eff = rank_raw XOR (row & rank_mask). Mirror the
    // exact slicing + XOR from linear_mappers.cpp::FP2v6_RankXorRow::apply.
    pf.addr_vec[0] = take(m_pf_addr_bits[0]);                                  // channel
    int rank_raw = take(m_pf_addr_bits[1]);                                     // rank_raw
    pf.addr_vec[last] = take(m_pf_addr_bits[last]);                             // column
    for (int i = 2; i <= m_pf_row_idx; ++i)                                     // bg, bank, row
      pf.addr_vec[i] = take(m_pf_addr_bits[i]);
    int row_val = pf.addr_vec[m_pf_row_idx];
    pf.addr_vec[1] = rank_raw ^ (row_val & ((1 << m_pf_addr_bits[1]) - 1));     // rank_eff
    break;
  }
  case PrefetchAddrLayout::FP2v6b_BankLow: {
    // SAI (bank-low, 2026-07-21): ch | rank_raw | bg | bank | col | row
    // LSB->MSB, rank_eff = rank_raw XOR (row & rank_mask). Mirror
    // linear_mappers.cpp::SAI::apply. Generic middle loop so DDR3 (no bg
    // level) slices correctly too.
    pf.addr_vec[0] = take(m_pf_addr_bits[0]);                                  // channel
    int rank_raw = take(m_pf_addr_bits[1]);                                     // rank_raw
    for (int i = 2; i < m_pf_row_idx; ++i)                                      // bg, bank
      pf.addr_vec[i] = take(m_pf_addr_bits[i]);
    pf.addr_vec[last] = take(m_pf_addr_bits[last]);                             // column
    int row_val = static_cast<int>(a);                                          // row (remaining)
    pf.addr_vec[m_pf_row_idx] = row_val;
    pf.addr_vec[1] = rank_raw ^ (row_val & ((1 << m_pf_addr_bits[1]) - 1));     // rank_eff
    break;
  }
  case PrefetchAddrLayout::FP2v7_RankXorBg: {
    // Layout: ch | rank_raw | col | bg | bank | row, with
    //   rank_eff = rank_raw XOR (bg & rank_mask)
    pf.addr_vec[0] = take(m_pf_addr_bits[0]);                                  // channel
    int rank_raw = take(m_pf_addr_bits[1]);
    pf.addr_vec[last] = take(m_pf_addr_bits[last]);                             // column
    int bg_val = take(m_pf_addr_bits[2]);
    pf.addr_vec[2] = bg_val;
    pf.addr_vec[3] = take(m_pf_addr_bits[3]);                                   // bank
    pf.addr_vec[m_pf_row_idx] = (int)a;                                         // row
    pf.addr_vec[1] = rank_raw ^ (bg_val & ((1 << m_pf_addr_bits[1]) - 1));      // rank_eff
    break;
  }
  case PrefetchAddrLayout::FP2v8_RankBgXorRow: {
    // Layout: ch | rank_raw | col | bg_raw | bank | row, with
    //   rank_eff = rank_raw XOR (row              & rank_mask)
    //   bg_eff   = bg_raw   XOR ((row >> rank_bits) & bg_mask)
    pf.addr_vec[0] = take(m_pf_addr_bits[0]);                                  // channel
    int rank_raw = take(m_pf_addr_bits[1]);
    pf.addr_vec[last] = take(m_pf_addr_bits[last]);                             // column
    int bg_raw = take(m_pf_addr_bits[2]);
    pf.addr_vec[3] = take(m_pf_addr_bits[3]);                                   // bank
    int row_val = (int)a;
    pf.addr_vec[m_pf_row_idx] = row_val;
    pf.addr_vec[1] = rank_raw ^ (row_val & ((1 << m_pf_addr_bits[1]) - 1));     // rank_eff
    pf.addr_vec[2] = bg_raw ^
                     ((row_val >> m_pf_addr_bits[1]) & ((1 << m_pf_addr_bits[2]) - 1)); // bg_eff
    break;
  }
  case PrefetchAddrLayout::MOP4CLXOR:
    // LSB -> MSB: col[0:2] | ch | rank | bg | bank | col[2:] | row
    // then XOR each of (ch, rank, bg, bank) with successive col-bit
    // slices, matching linear_mappers.cpp::MOP4CLXOR::apply().
    pf.addr_vec[last] = take(2);                                   // col[0:2]
    for (int lvl = 0; lvl < m_pf_row_idx; ++lvl)                   // ch, rank, bg, bank
      pf.addr_vec[lvl] = take(m_pf_addr_bits[lvl]);
    pf.addr_vec[last] += take(m_pf_addr_bits[last] - 2) << 2;      // col[2:]
    pf.addr_vec[m_pf_row_idx] = static_cast<int>(a);               // row (remaining)
    {
      int row_xor_index = 0;
      for (int lvl = 0; lvl < last; ++lvl) {
        if (m_pf_addr_bits[lvl] > 0) {
          int mask = (pf.addr_vec[last] >> row_xor_index) &
                     ((1 << m_pf_addr_bits[lvl]) - 1);
          pf.addr_vec[lvl] = pf.addr_vec[lvl] ^ mask;
          row_xor_index += m_pf_addr_bits[lvl];
        }
      }
    }
    break;
  }
}

// Inverse of apply_robaracoch_to_pf (currently unused by both kinds; retained
// from the DDR4 controller for completeness). Returns -1 for unsupported layouts.
Addr_t RtaPrefetcher::pf_pack_addr_for_layout(int ch, int rank_eff, int col,
                                              int bg, int bank, int row) const {
  if (m_pf_num_levels <= 0) return (Addr_t)-1;
  int col_idx = m_pf_num_levels - 1;
  auto bits = [&](int i) { return m_pf_addr_bits[i]; };
  auto mask = [](int b) { return (1 << b) - 1; };
  Addr_t a = 0;
  switch (m_pf_addr_layout) {
  case PrefetchAddrLayout::RoBaRaCoCh: {
    a = (Addr_t)((int64_t)row & 0xFFFFFFFFLL);
    a = (a << bits(3)) | (Addr_t)(bank & mask(bits(3)));
    a = (a << bits(2)) | (Addr_t)(bg & mask(bits(2)));
    a = (a << bits(1)) | (Addr_t)(rank_eff & mask(bits(1)));
    a = (a << bits(col_idx)) | (Addr_t)(col & mask(bits(col_idx)));
    a = (a << bits(0)) | (Addr_t)(ch & mask(bits(0)));
    a <<= m_pf_tx_offset;
    return a;
  }
  case PrefetchAddrLayout::RoBaBgCoRaCh: {
    a = (Addr_t)((int64_t)row & 0xFFFFFFFFLL);
    a = (a << bits(3)) | (Addr_t)(bank & mask(bits(3)));
    a = (a << bits(2)) | (Addr_t)(bg & mask(bits(2)));
    a = (a << bits(col_idx)) | (Addr_t)(col & mask(bits(col_idx)));
    a = (a << bits(1)) | (Addr_t)(rank_eff & mask(bits(1)));
    a = (a << bits(0)) | (Addr_t)(ch & mask(bits(0)));
    a <<= m_pf_tx_offset;
    return a;
  }
  case PrefetchAddrLayout::FP2v7_RankXorBg: {
    int rank_bits = bits(1);
    int rank_raw = (rank_eff & mask(rank_bits)) ^ (bg & mask(rank_bits));
    a = (Addr_t)((int64_t)row & 0xFFFFFFFFLL);
    a = (a << bits(3)) | (Addr_t)(bank & mask(bits(3)));
    a = (a << bits(2)) | (Addr_t)(bg & mask(bits(2)));
    a = (a << bits(col_idx)) | (Addr_t)(col & mask(bits(col_idx)));
    a = (a << rank_bits) | (Addr_t)rank_raw;
    a = (a << bits(0)) | (Addr_t)(ch & mask(bits(0)));
    a <<= m_pf_tx_offset;
    return a;
  }
  case PrefetchAddrLayout::FP2v8_RankBgXorRow: {
    int rank_bits = bits(1);
    int bg_bits = bits(2);
    int rank_raw = (rank_eff & mask(rank_bits)) ^ (row & mask(rank_bits));
    int bg_raw = (bg & mask(bg_bits)) ^ ((row >> rank_bits) & mask(bg_bits));
    a = (Addr_t)((int64_t)row & 0xFFFFFFFFLL);
    a = (a << bits(3)) | (Addr_t)(bank & mask(bits(3)));
    a = (a << bg_bits) | (Addr_t)bg_raw;
    a = (a << bits(col_idx)) | (Addr_t)(col & mask(bits(col_idx)));
    a = (a << rank_bits) | (Addr_t)rank_raw;
    a = (a << bits(0)) | (Addr_t)(ch & mask(bits(0)));
    a <<= m_pf_tx_offset;
    return a;
  }
  case PrefetchAddrLayout::FP2v6_RankXorRow: {
    int rank_bits = bits(1);
    int rank_raw = (rank_eff & mask(rank_bits)) ^ (row & mask(rank_bits));
    a = (Addr_t)((int64_t)row & 0xFFFFFFFFLL);
    a = (a << bits(3)) | (Addr_t)(bank & mask(bits(3)));
    a = (a << bits(2)) | (Addr_t)(bg & mask(bits(2)));
    a = (a << bits(col_idx)) | (Addr_t)(col & mask(bits(col_idx)));
    a = (a << rank_bits) | (Addr_t)rank_raw;
    a = (a << bits(0)) | (Addr_t)(ch & mask(bits(0)));
    a <<= m_pf_tx_offset;
    return a;
  }
  case PrefetchAddrLayout::FP2v6b_BankLow: {
    // SAI (bank-low): row | col | bank | bg | rank_raw | ch, MSB->LSB.
    int rank_bits = bits(1);
    int rank_raw = (rank_eff & mask(rank_bits)) ^ (row & mask(rank_bits));
    a = (Addr_t)((int64_t)row & 0xFFFFFFFFLL);
    a = (a << bits(col_idx)) | (Addr_t)(col & mask(bits(col_idx)));
    a = (a << bits(3)) | (Addr_t)(bank & mask(bits(3)));
    a = (a << bits(2)) | (Addr_t)(bg & mask(bits(2)));
    a = (a << rank_bits) | (Addr_t)rank_raw;
    a = (a << bits(0)) | (Addr_t)(ch & mask(bits(0)));
    a <<= m_pf_tx_offset;
    return a;
  }
  case PrefetchAddrLayout::MOP4CLXOR:
  default:
    return (Addr_t)-1;
  }
}

// Build a single prefetch candidate from a trigger at the given channel-aware
// line offset; append to `out` if admissible (matches trigger's
// (rank, bg, bank, row), not a duplicate of any in-flight or cached request).
bool RtaPrefetcher::build_pf_candidate(const ReqBuffer::iterator& trigger, int active_cpu,
                                       int offset_lines, ReqBuffer* active_buffer,
                                       std::vector<PfCandidate>& out) {
  constexpr int rank_level = 1;
  constexpr int bg_level = 2;
  constexpr int bank_level = 3;
  constexpr int row_level = 4;
  constexpr int col_level = 5;
  if ((int)trigger->addr_vec.size() <= col_level)
    return false;
  Addr_t trig_key = prefetch_key(trigger->addr);
  int64_t delta = (int64_t)offset_lines * (int64_t)m_pf_col_stride_cli;
  if ((int64_t)trig_key + delta < 0) return false;  // would wrap negative
  Addr_t pred_key = (Addr_t)((int64_t)trig_key + delta);

  Request pf = *trigger;
  pf.source_id = active_cpu;
  pf.addr = prefetch_addr_from_key(pred_key);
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

  // Channel check: with XOR mappers a small line stride can flip the effective
  // channel even when (rank, bg, bank, row) match. A cross-channel prefetch
  // must NOT be enqueued on this controller.
  constexpr int channel_level = 0;
  if ((int)pf.addr_vec.size() > channel_level && (int)trigger->addr_vec.size() > channel_level &&
      pf.addr_vec[channel_level] != trigger->addr_vec[channel_level])
    return false;
  // Rank must always match (the candidate is injected into the trigger's
  // owning (VM, rank) turn) and row must match (a wrapped successor crossed
  // into another region). Under bank-low SAI a +1 col-stride-unit successor
  // legitimately lands on a different bg/bank, so the bg/bank equality is
  // enforced only for layouts whose successor stays in the trigger's bank.
  if (pf.addr_vec[rank_level] != trigger->addr_vec[rank_level] ||
      pf.addr_vec[row_level] != trigger->addr_vec[row_level])
    return false;
  if (m_pf_addr_layout != PrefetchAddrLayout::FP2v6b_BankLow &&
      (pf.addr_vec[bg_level] != trigger->addr_vec[bg_level] ||
       pf.addr_vec[bank_level] != trigger->addr_vec[bank_level]))
    return false;

  for (auto bit = active_buffer->begin(); bit != active_buffer->end(); ++bit) {
    if (prefetch_key(bit->addr) == pred_key && bit->type_id == pf.type_id)
      return false;
  }
  auto& cache = prefetch_cache_for_req(active_cpu, pf);
  if (std::find(cache.begin(), cache.end(), pred_key) != cache.end())
    return false;

  out.push_back({pred_key, pf, trigger, offset_lines});
  return true;
}

bool RtaPrefetcher::on_demand_hit(int core, const Request& req) {
  if (!m_prefetch_enable)
    return false;
  auto& cache = prefetch_cache_for_req(core, req);
  Addr_t req_key = prefetch_key(req.addr);
  auto pf_it = std::find(cache.begin(), cache.end(), req_key);
  if (pf_it == cache.end())
    return false;
  s_prefetch_hits++;
  if (m_pf_hit_lines.insert(req_key).second) s_pf_distinct_hits++;
  {
    auto it = m_pf_issue_count.find(req_key);
    if (it != m_pf_issue_count.end() && it->second > 1) s_pf_hits_refetched++;
  }
  cache.erase(pf_it);
  return true;
}

void RtaPrefetcher::on_prefetch_completed(int core, const Request& req) {
  auto& cache = prefetch_cache_for_req(core, req);
  while (cache.size() >= (size_t)m_prefetch_cache_size_per_rank) {
    cache.pop_front();
    s_prefetch_evictions++;
  }
  cache.push_back(prefetch_key(req.addr));
}

// Greedy slot fill with same-BG adjacency forbidden (nCCDL > nBL). Candidate
// collection is kind-specific (collect_candidates).
void RtaPrefetcher::inject_into_batch(std::vector<ReqBuffer::iterator>& batch_iters,
                                      ReqBuffer* active_buffer, int active_cpu) {
  if (!m_prefetch_enable) return;
  if (!active_buffer) return;
  if (active_cpu < 0 || active_cpu >= (int)m_num_cores) return;
  if (is_write_mode(active_cpu)) return;

  std::vector<PfCandidate> candidates;
  collect_candidates(batch_iters, active_buffer, active_cpu, candidates);

  if (candidates.empty()) return;

  std::vector<bool> used(candidates.size(), false);
  int injected = 0;
  const int budget = pf_turn_budget(batch_iters);  // = number of dummy slots
  for (size_t i = 0; i < batch_iters.size(); ++i) {
    if (!batch_iters[i]->is_dummy) continue;
    if (injected >= budget) break;
    if (m_prefetch_degree > 0 && injected >= m_prefetch_degree) break;

    for (size_t c = 0; c < candidates.size(); ++c) {
      if (used[c]) continue;
      // RTA batch rule: <= 2 reads per bank-group, no same-bank/different-row
      // conflict, the ACT must be issuable now, and same-BG ACTs to DIFFERENT
      // banks not adjacent (same-bank/same-row row hits may be adjacent). The
      // adjacency check is bank-aware (pf_bg_adjacency_ok) so sandbox/bg_bank
      // obey the identical legality rule SAP enforces via stage_bg_adjacency_ok.
      if (!pf_bg_count_ok(candidates[c].pf, batch_iters)) continue;
      if (!pf_bank_row_ok(candidates[c].pf, batch_iters)) continue;
      if (!pf_act_ready(candidates[c].pf)) continue;
      if (m_same_bg_adjacency_forbidden &&
          !pf_bg_adjacency_ok(candidates[c].pf, batch_iters, i)) continue;
      if (!active_buffer->enqueue(candidates[c].pf)) break;
      batch_iters[i] = std::prev(active_buffer->end());
      s_prefetch_issued++;
      note_pf_issue(prefetch_key(candidates[c].pf.addr));
      injected++;
      used[c] = true;
      break;
    }
  }
}

std::unique_ptr<RtaPrefetcher> make_rta_prefetcher(const std::string& kind,
                                                   const RtaPrefetchContext& ctx) {
  if (kind == "sandbox")  // prior-art SOTA baseline (Pugsley/Shafiee)
    return std::make_unique<SandboxPrefetcher>(ctx);
  // Production: SAP, the Secure-Aware Prefetcher (schedule-timed just-in-time
  // issue). "jit" and "rta" are legacy aliases so older configs keep resolving
  // to the production kind.
  return std::make_unique<SapPrefetcher>(ctx);
}

} // namespace Ramulator
