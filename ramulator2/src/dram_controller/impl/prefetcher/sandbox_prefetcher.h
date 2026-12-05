// SandboxPrefetcher — canonical Pugsley HPCA'14 sandbox prefetcher integrated
// per Shafiee MICRO'15 §5 (fill dummy slots with high-confidence offsets). The
// SOTA baseline the bg_bank ("ours") prefetcher is measured against.
#pragma once

#include "rta_prefetcher.h"

namespace Ramulator {

class SandboxPrefetcher : public RtaPrefetcher {
public:
  explicit SandboxPrefetcher(const RtaPrefetchContext& ctx);

  // Per-demand Bloom-filter stream scoring + candidate-offset rotation.
  void observe_demand(int core, const Request& req) override;

protected:
  void collect_candidates(std::vector<ReqBuffer::iterator>& batch_iters,
                          ReqBuffer* active_buffer, int active_cpu,
                          std::vector<PfCandidate>& out) override;
  // Idle-turn manufacturing — the faithful Shafiee §5 behavior: on a turn with no
  // pending demand, build an all-PF batch (up to 4 high-confidence offsets) by
  // applying sandbox's validated offsets to recently-seen demands of this
  // (core, rank). A prefetch issued off an earlier demand is thus serviced on a
  // later/idle turn (the paper's "few-entry prefetch queue"), matching SAP's
  // idle-turn access so the comparison differs only in the predictor.
  std::vector<ReqBuffer::iterator> manufacture_batch(int core, bool wmode) override;

private:
  // Synthesize a same-(rank,bg,bank,row) prefetch at `base + offset_units` columns.
  bool synth_offset_pf(const Request& base, int offset_units, Request& out_pf);

  static int sandbox_offset_to_idx(int o);
  static int sandbox_idx_to_offset(int idx);
  static int sandbox_h1(Addr_t key);
  static int sandbox_h2(Addr_t key);
  static void sandbox_bloom_set(uint64_t bloom[SANDBOX_BLOOM_WORDS], Addr_t key);
  static bool sandbox_bloom_test(const uint64_t bloom[SANDBOX_BLOOM_WORDS], Addr_t key);
  void sandbox_round_end(SandboxState& st);

  // Per-core sandbox state (offsets under evaluation + shared Bloom).
  std::vector<SandboxState> m_sandbox;

  // Per-(core, rank) ring of recent demand requests, used as offset bases when
  // manufacturing on an idle turn (where the read buffer is empty).
  static constexpr int SANDBOX_RECENT_CAP = 8;
  std::vector<std::vector<std::deque<Request>>> m_recent;  // [core][rank]
};

} // namespace Ramulator
