#include <vector>

#include "addr_mapper/addr_mapper.h"
#include "base/base.h"
#include "dram/dram.h"
#include "memory_system/memory_system.h"

namespace Ramulator {

class LinearMapperBase : public IAddrMapper {
public:
  IDRAM *m_dram = nullptr;

  int m_num_levels = -1;        // How many levels in the hierarchy?
  std::vector<int> m_addr_bits; // How many address bits for each level in the hierarchy?
  Addr_t m_tx_offset = -1;

  int m_col_bits_idx = -1;
  int m_row_bits_idx = -1;

protected:
  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) {
    m_dram = memory_system->get_ifce<IDRAM>();

    // Populate m_addr_bits vector with the number of address bits for each
    // level in the hierachy
    const auto &count = m_dram->m_organization.count;
    m_num_levels = count.size();
    m_addr_bits.resize(m_num_levels);
    for (size_t level = 0; level < m_addr_bits.size(); level++) {
      m_addr_bits[level] = calc_log2(count[level]);
    }

    // Last (Column) address have the granularity of the prefetch size
    m_addr_bits[m_num_levels - 1] -= calc_log2(m_dram->m_internal_prefetch_size);

    int tx_bytes = m_dram->m_internal_prefetch_size * m_dram->m_channel_width / 8;
    m_tx_offset = calc_log2(tx_bytes);

    // Determine where are the row and col bits for ChRaBaRoCo and RoBaRaCoCh
    try {
      m_row_bits_idx = m_dram->m_levels("row");
    } catch (const std::out_of_range &r) {
      throw std::runtime_error(fmt::format("Organization \"row\" not found in the spec, cannot use "
                                           "linear mapping!"));
    }

    // Assume column is always the last level
    m_col_bits_idx = m_num_levels - 1;
  }
};

class ChRaBaRoCo final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, ChRaBaRoCo, "ChRaBaRoCo", "Applies a trival mapping to the address.");

public:
  void init() override {};

  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }

  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    for (int i = m_addr_bits.size() - 1; i >= 0; i--) {
      req.addr_vec[i] = slice_lower_bits(addr, m_addr_bits[i]);
    }
  }
};

class RoBaRaCoCh final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, RoBaRaCoCh, "RoBaRaCoCh",
                                    "Applies a RoBaRaCoCh mapping to the address.");

public:
  void init() override {};

  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }

  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    req.addr_vec[0] = slice_lower_bits(addr, m_addr_bits[0]);
    req.addr_vec[m_addr_bits.size() - 1] = slice_lower_bits(addr, m_addr_bits[m_addr_bits.size() - 1]);
    for (int i = 1; i <= m_row_bits_idx; i++) {
      req.addr_vec[i] = slice_lower_bits(addr, m_addr_bits[i]);
    }
  }
};

// FP2-friendly mapping (variant 1): spread RANK into the low-order ("page
// offset") bits while keeping bg/bank/row in their original high positions.
// Consecutive cache lines fan out across all 4 ranks (so every rank queue
// stays fed) but a long sequential burst still lands on the same (bg, bank,
// row), preserving row buffer locality within each rank's queue. The FP2
// batch scheduler then has work to do on every TDM turn instead of 3-of-4
// turns serving an empty queue.
//
// Bit layout LSB -> MSB: channel | rank | column | bg | bank | row
//   addr_vec indices:   0          1      last     2    3      row_bits_idx
//
// Same-row-different-column stride in cache lines: num_channels * num_ranks
//   (with the DDR4_8Gb_x4 / 2ch / 4rank config this is 2 * 4 = 8).
class RoBaBgCoRaCh final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, RoBaBgCoRaCh, "RoBaBgCoRaCh",
                                    "Row|Bank|BG|Col|Rank|Channel — rank in the low bits, "
                                    "bg/bank/row stay high (FP2 rank-parallel, row buffer kept).");

public:
  void init() override {};

  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }

  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    // channel | rank | col | bg | bank | row (LSB -> MSB)
    req.addr_vec[0] = slice_lower_bits(addr, m_addr_bits[0]);                                       // channel
    req.addr_vec[1] = slice_lower_bits(addr, m_addr_bits[1]);                                       // rank
    req.addr_vec[m_col_bits_idx] = slice_lower_bits(addr, m_addr_bits[m_col_bits_idx]);             // column
    req.addr_vec[2] = slice_lower_bits(addr, m_addr_bits[2]);                                       // bg
    req.addr_vec[3] = slice_lower_bits(addr, m_addr_bits[3]);                                       // bank
    req.addr_vec[m_row_bits_idx] = (int)addr;                                                       // row (remaining bits)
  }
};

// FP2 mapper search variant: rank AND bg in low bits.
// Bit layout LSB -> MSB: channel | rank | bg | column | bank | row
// Same-row-different-column stride in cache lines: channels * ranks * bgs
//   (with 2ch / 4rank / 4bg this is 2 * 4 * 4 = 32).
// Forces 4-BG diversity in every rank's queue at the cost of row-buffer reuse
// across rank-batches (each batch starts with closed rows in all 4 BGs).
class RoCoBaBgRaCh final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, RoCoBaBgRaCh, "RoCoBaBgRaCh",
                                    "Row|Col|Bank|BG|Rank|Channel — rank and bg both in low bits.");

public:
  void init() override {};
  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }
  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    // channel | rank | bg | col | bank | row (LSB -> MSB)
    req.addr_vec[0] = slice_lower_bits(addr, m_addr_bits[0]);                         // channel
    req.addr_vec[1] = slice_lower_bits(addr, m_addr_bits[1]);                         // rank
    req.addr_vec[2] = slice_lower_bits(addr, m_addr_bits[2]);                         // bg
    req.addr_vec[m_col_bits_idx] = slice_lower_bits(addr, m_addr_bits[m_col_bits_idx]); // column
    req.addr_vec[3] = slice_lower_bits(addr, m_addr_bits[3]);                         // bank
    req.addr_vec[m_row_bits_idx] = (int)addr;                                         // row (rest)
  }
};

// FP2 mapper search variant: rank HIGH, bg LOW.
// Bit layout LSB -> MSB: channel | bg | column | rank | bank | row
// Same-(rank, bg, bank, row) different-column stride: channels * bgs
//   (with 2ch / 4bg this is 8 cli).
// Sequential access concentrates on one rank for a long stretch (rank only
// advances every channels*bgs*cols = 1024 cli), like the OLD layout, but
// within that stretch bg diversity is forced.
class RoBaRaCoBgCh final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, RoBaRaCoBgCh, "RoBaRaCoBgCh",
                                    "Row|Bank|Rank|Col|BG|Channel — bg in low bits, rank stays high.");

public:
  void init() override {};
  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }
  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    // channel | bg | col | rank | bank | row (LSB -> MSB)
    req.addr_vec[0] = slice_lower_bits(addr, m_addr_bits[0]);                         // channel
    req.addr_vec[2] = slice_lower_bits(addr, m_addr_bits[2]);                         // bg
    req.addr_vec[m_col_bits_idx] = slice_lower_bits(addr, m_addr_bits[m_col_bits_idx]); // column
    req.addr_vec[1] = slice_lower_bits(addr, m_addr_bits[1]);                         // rank
    req.addr_vec[3] = slice_lower_bits(addr, m_addr_bits[3]);                         // bank
    req.addr_vec[m_row_bits_idx] = (int)addr;                                         // row
  }
};

// === Bespoke FP2 mapper variants ===========================================
// All variants start from the rank-in-low-bits base (RoBaBgCoRaCh) which is
// the best non-XOR layout, then add a deterministic permutation to maximize
// 4-BG diversity in each rank's queue without giving up bank/row in high bits.

// FP2v1: rank low, BG = bg_raw XOR (col & bg_mask). The first 4 consecutive
// columns of any (rank, bank, row) cycle through all 4 BGs deterministically.
// Bit layout LSB->MSB: ch | rank | col | bg_raw | bank | row (then xor bg).
class FP2v1_BgXorCol final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, FP2v1_BgXorCol, "FP2v1_BgXorCol",
                                    "FP2 bespoke: rank low, BG XOR (col & bg_mask).");
public:
  void init() override {};
  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }
  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    req.addr_vec[0] = slice_lower_bits(addr, m_addr_bits[0]);                          // ch
    req.addr_vec[1] = slice_lower_bits(addr, m_addr_bits[1]);                          // rank
    int col = slice_lower_bits(addr, m_addr_bits[m_col_bits_idx]);                     // col
    int bg_raw = slice_lower_bits(addr, m_addr_bits[2]);                               // bg_raw
    req.addr_vec[2] = bg_raw ^ (col & ((1 << m_addr_bits[2]) - 1));                    // bg
    req.addr_vec[m_col_bits_idx] = col;
    req.addr_vec[3] = slice_lower_bits(addr, m_addr_bits[3]);                          // bank
    req.addr_vec[m_row_bits_idx] = (int)addr;                                          // row
  }
};

// FP2v2: rank+bg both low, but bg = bg_raw XOR rank. Each rank sees BGs in a
// different cyclic order so the TDM rotation doesn't bunch all ranks on the
// same BG simultaneously.
// Bit layout LSB->MSB: ch | rank | bg_raw | col | bank | row (then bg^=rank).
class FP2v2_BgXorRank final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, FP2v2_BgXorRank, "FP2v2_BgXorRank",
                                    "FP2 bespoke: rank+bg low, bg XOR rank.");
public:
  void init() override {};
  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }
  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    req.addr_vec[0] = slice_lower_bits(addr, m_addr_bits[0]);                          // ch
    int rank = slice_lower_bits(addr, m_addr_bits[1]);                                  // rank
    req.addr_vec[1] = rank;
    int bg_raw = slice_lower_bits(addr, m_addr_bits[2]);                                // bg_raw
    req.addr_vec[2] = bg_raw ^ (rank & ((1 << m_addr_bits[2]) - 1));                    // bg
    req.addr_vec[m_col_bits_idx] = slice_lower_bits(addr, m_addr_bits[m_col_bits_idx]); // col
    req.addr_vec[3] = slice_lower_bits(addr, m_addr_bits[3]);                          // bank
    req.addr_vec[m_row_bits_idx] = (int)addr;                                          // row
  }
};

// FP2v3: rank = rank_raw XOR (col & rank_mask). Same address ends up on a
// different rank depending on column, so sequential cli walks rank pseudo-
// randomly. Keeps BG/bank/row in their high positions.
// Bit layout LSB->MSB: ch | rank_raw | col | bg | bank | row (then rank^=col).
class FP2v3_RankXorCol final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, FP2v3_RankXorCol, "FP2v3_RankXorCol",
                                    "FP2 bespoke: rank XOR (col & rank_mask).");
public:
  void init() override {};
  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }
  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    req.addr_vec[0] = slice_lower_bits(addr, m_addr_bits[0]);                          // ch
    int rank_raw = slice_lower_bits(addr, m_addr_bits[1]);                              // rank_raw
    int col = slice_lower_bits(addr, m_addr_bits[m_col_bits_idx]);                      // col
    req.addr_vec[1] = rank_raw ^ (col & ((1 << m_addr_bits[1]) - 1));                  // rank
    req.addr_vec[m_col_bits_idx] = col;
    req.addr_vec[2] = slice_lower_bits(addr, m_addr_bits[2]);                          // bg
    req.addr_vec[3] = slice_lower_bits(addr, m_addr_bits[3]);                          // bank
    req.addr_vec[m_row_bits_idx] = (int)addr;                                          // row
  }
};

// FP2v4: BOTH rank and bg low + bg = bg_raw XOR rank XOR (col & bg_mask).
// Maximally scattered: each (rank, bg) pair gets a unique col-modulo
// signature. The 4 cli that share a (col, bank, row) hit 4 different
// (rank, bg) combinations.
// Bit layout LSB->MSB: ch | rank | bg_raw | col | bank | row.
class FP2v4_FullScatter final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, FP2v4_FullScatter, "FP2v4_FullScatter",
                                    "FP2 bespoke: rank+bg low, bg = bg_raw XOR rank XOR (col & mask).");
public:
  void init() override {};
  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }
  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    req.addr_vec[0] = slice_lower_bits(addr, m_addr_bits[0]);
    int rank = slice_lower_bits(addr, m_addr_bits[1]);
    req.addr_vec[1] = rank;
    int bg_raw = slice_lower_bits(addr, m_addr_bits[2]);
    int col = slice_lower_bits(addr, m_addr_bits[m_col_bits_idx]);
    int bg_mask = (1 << m_addr_bits[2]) - 1;
    req.addr_vec[2] = bg_raw ^ (rank & bg_mask) ^ (col & bg_mask);
    req.addr_vec[m_col_bits_idx] = col;
    req.addr_vec[3] = slice_lower_bits(addr, m_addr_bits[3]);
    req.addr_vec[m_row_bits_idx] = (int)addr;
  }
};

// FP2v5: like MOP4CLXOR but XOR only rank, bg, bank with col (not channel).
// MOP4CLXOR XORs channel too, which can cause prefetched lines to land on
// the wrong controller. Keeping channel un-XORed makes the mapper safer for
// per-channel scheduling.
// Layout: col_low(2) | ch | rank | bg | bank | col_high | row, with
//   rank ^= col[1:3],  bg ^= col[3:5],  bank ^= col[5:7].
class FP2v5_FpXor final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, FP2v5_FpXor, "FP2v5_FpXor",
                                    "FP2 bespoke: MOP-style XOR but channel is left alone.");
public:
  void init() override {};
  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }
  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    // col[0:2] at LSB
    req.addr_vec[m_col_bits_idx] = slice_lower_bits(addr, 2);
    // ch, rank, bg, bank in the next levels
    for (int lvl = 0; lvl < m_row_bits_idx; lvl++)
      req.addr_vec[lvl] = slice_lower_bits(addr, m_addr_bits[lvl]);
    // col[2:] after that
    req.addr_vec[m_col_bits_idx] +=
        slice_lower_bits(addr, m_addr_bits[m_col_bits_idx] - 2) << 2;
    req.addr_vec[m_row_bits_idx] = (int)addr;
    // XOR rank/bg/bank with successive col-bit slices. Skip channel (lvl=0).
    int row_xor_index = m_addr_bits[0];  // skip the col bits that would XOR ch
    for (int lvl = 1; lvl < m_col_bits_idx; lvl++) {
      if (m_addr_bits[lvl] > 0) {
        int mask = (req.addr_vec[m_col_bits_idx] >> row_xor_index) &
                   ((1 << m_addr_bits[lvl]) - 1);
        req.addr_vec[lvl] = req.addr_vec[lvl] ^ mask;
        row_xor_index += m_addr_bits[lvl];
      }
    }
  }
};

// FP2v6: rank XOR row. Rank-position-aware load balancing — different rows
// get mapped to different ranks. Helps wrong-rank stalls if the access pattern
// walks through many rows on the same (rank, bg, bank) repeatedly.
// Bit layout LSB->MSB: ch | rank_raw | col | bg | bank | row, with
//   rank_eff = rank_raw XOR (row & rank_mask)
// NOTE (2026-07-21): this is the OLD SAI. The paper's SAI is now the
// bank-low layout (see SAI / FP2v6b_BankLow below). Kept under its dev name
// for the OLD_DATA provenance.
class FP2v6_RankXorRow final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, FP2v6_RankXorRow, "FP2v6_RankXorRow",
                                    "FP2 bespoke: rank XOR row (rank position depends on row).");
public:
  void init() override {};
  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }
  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    req.addr_vec[0] = slice_lower_bits(addr, m_addr_bits[0]);                          // ch
    int rank_raw = slice_lower_bits(addr, m_addr_bits[1]);                              // rank_raw
    req.addr_vec[m_col_bits_idx] = slice_lower_bits(addr, m_addr_bits[m_col_bits_idx]); // col
    req.addr_vec[2] = slice_lower_bits(addr, m_addr_bits[2]);                          // bg
    req.addr_vec[3] = slice_lower_bits(addr, m_addr_bits[3]);                          // bank
    int row = (int)addr;
    req.addr_vec[m_row_bits_idx] = row;
    req.addr_vec[1] = rank_raw ^ (row & ((1 << m_addr_bits[1]) - 1));                  // rank_eff
  }
};

// SAI — Secure-Aware Interleaving (bank-low, 2026-07-21). The paper name for
// FP2v6b_BankLow: ALL parallelism fields (ch, rank, bg, bank) in the low bits,
// column above them, rank_eff = rank_raw XOR row. Under RTA a turn's multiple
// slots on one rank can only issue in parallel when they hit different banks;
// bank-low gives a sequential stream exactly that. Keep the apply() body in
// sync with FP2v6b_BankLow below. (The previous SAI — column below bg/bank —
// is FP2v6_RankXorRow above.)
// Bit layout LSB->MSB: ch | rank_raw | bg | bank | col | row, with
//   rank_eff = rank_raw XOR (row & rank_mask). The middle loop is generic so
// DDR3 (no bank-group level) slices correctly too.
class SAI final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, SAI, "SAI",
                                    "Secure-Aware Interleaving (bank-low; alias of FP2v6b_BankLow).");
public:
  void init() override {};
  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }
  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    req.addr_vec[0] = slice_lower_bits(addr, m_addr_bits[0]);                          // ch
    int rank_raw = slice_lower_bits(addr, m_addr_bits[1]);                              // rank_raw
    for (int lvl = 2; lvl < m_row_bits_idx; lvl++)                                      // bg, bank
      req.addr_vec[lvl] = slice_lower_bits(addr, m_addr_bits[lvl]);
    req.addr_vec[m_col_bits_idx] = slice_lower_bits(addr, m_addr_bits[m_col_bits_idx]); // col
    int row = (int)addr;
    req.addr_vec[m_row_bits_idx] = row;
    req.addr_vec[1] = rank_raw ^ (row & ((1 << m_addr_bits[1]) - 1));                  // rank_eff
  }
};

// SAI without the rank XOR row (ablation: is the XOR needed?). Identical bit
// layout to SAI; rank_eff = rank_raw. A pattern whose stride pins the raw
// rank bits stays on one rank under this mapper.
class SAI_NoXor final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, SAI_NoXor, "SAI_NoXor",
                                    "SAI ablation: no rank XOR row.");
public:
  void init() override {};
  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }
  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    req.addr_vec[0] = slice_lower_bits(addr, m_addr_bits[0]);                          // ch
    req.addr_vec[1] = slice_lower_bits(addr, m_addr_bits[1]);                          // rank
    for (int lvl = 2; lvl < m_row_bits_idx; lvl++)                                      // bg, bank
      req.addr_vec[lvl] = slice_lower_bits(addr, m_addr_bits[lvl]);
    req.addr_vec[m_col_bits_idx] = slice_lower_bits(addr, m_addr_bits[m_col_bits_idx]); // col
    req.addr_vec[m_row_bits_idx] = (int)addr;                                           // row
  }
};

// FP2v6b: SAI with the column field moved ABOVE bank group and bank (full
// parallelism scatter). Identical to SAI/FP2v6 except that bg and bank sit in
// the low bits and column sits above them --- i.e., swap column with bg/bank.
// Same rank XOR row as v6. A/B control for the SAI rank-only-scatter argument.
// Bit layout LSB->MSB: ch | rank_raw | bg | bank | col | row, with
//   rank_eff = rank_raw XOR (row & rank_mask).
class FP2v6b_BankLow final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, FP2v6b_BankLow, "FP2v6b_BankLow",
                                    "SAI variant: bg/bank low, column above them (col<->bank swap).");
public:
  void init() override {};
  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }
  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    req.addr_vec[0] = slice_lower_bits(addr, m_addr_bits[0]);                          // ch
    int rank_raw = slice_lower_bits(addr, m_addr_bits[1]);                              // rank_raw
    for (int lvl = 2; lvl < m_row_bits_idx; lvl++)                                      // bg, bank (low)
      req.addr_vec[lvl] = slice_lower_bits(addr, m_addr_bits[lvl]);
    req.addr_vec[m_col_bits_idx] = slice_lower_bits(addr, m_addr_bits[m_col_bits_idx]); // col (above bank)
    int row = (int)addr;
    req.addr_vec[m_row_bits_idx] = row;
    req.addr_vec[1] = rank_raw ^ (row & ((1 << m_addr_bits[1]) - 1));                  // rank_eff
  }
};

// FP2v7: rank XOR bg. Different bg-rank combinations are spread across all
// rank slots so the TDM rotation more uniformly meets each rank's queue.
// Bit layout LSB->MSB: ch | rank_raw | col | bg | bank | row, with
//   rank_eff = rank_raw XOR (bg & rank_mask)
class FP2v7_RankXorBg final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, FP2v7_RankXorBg, "FP2v7_RankXorBg",
                                    "FP2 bespoke: rank XOR bg.");
public:
  void init() override {};
  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }
  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    req.addr_vec[0] = slice_lower_bits(addr, m_addr_bits[0]);
    int rank_raw = slice_lower_bits(addr, m_addr_bits[1]);
    req.addr_vec[m_col_bits_idx] = slice_lower_bits(addr, m_addr_bits[m_col_bits_idx]);
    int bg = slice_lower_bits(addr, m_addr_bits[2]);
    req.addr_vec[2] = bg;
    req.addr_vec[3] = slice_lower_bits(addr, m_addr_bits[3]);
    req.addr_vec[m_row_bits_idx] = (int)addr;
    req.addr_vec[1] = rank_raw ^ (bg & ((1 << m_addr_bits[1]) - 1));
  }
};

// FP2v8: rank+bg both XOR'd with row. Both rank AND bg position depend on
// row. Maximum scattering across rows — different rows visit different
// (rank, bg) combinations.
// Layout LSB->MSB: ch | rank_raw | col | bg_raw | bank | row, with
//   rank_eff = rank_raw XOR (row & rank_mask)
//   bg_eff   = bg_raw   XOR ((row >> rank_bits) & bg_mask)
class FP2v8_RankBgXorRow final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, FP2v8_RankBgXorRow, "FP2v8_RankBgXorRow",
                                    "FP2 bespoke: rank and bg both XOR row.");
public:
  void init() override {};
  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }
  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    req.addr_vec[0] = slice_lower_bits(addr, m_addr_bits[0]);
    int rank_raw = slice_lower_bits(addr, m_addr_bits[1]);
    req.addr_vec[m_col_bits_idx] = slice_lower_bits(addr, m_addr_bits[m_col_bits_idx]);
    int bg_raw = slice_lower_bits(addr, m_addr_bits[2]);
    req.addr_vec[3] = slice_lower_bits(addr, m_addr_bits[3]);
    int row = (int)addr;
    req.addr_vec[m_row_bits_idx] = row;
    req.addr_vec[1] = rank_raw ^ (row & ((1 << m_addr_bits[1]) - 1));
    req.addr_vec[2] = bg_raw ^ ((row >> m_addr_bits[1]) & ((1 << m_addr_bits[2]) - 1));
  }
};

// FP2v9: bank-group interleave within a rank. Consecutive lines walk the bank
// groups before advancing the rank — Rank0:{BG0,BG1,BG2,BG3}, Rank1:{BG0..}, ...
// so a linear stream's same-rank lines land in DISTINCT bank groups. Under the
// RTA ≤2-reads/BG batch rule this lets ONE rank turn serve (or prefetch) a full
// [A,B,C,D] batch from a single stream, vs FP2v6's same-BG column walk that caps
// a stream at ~2 slots/turn. Keeps the FP2v6 rank↔row XOR for cross-row rank
// balancing. Layout LSB->MSB: ch | bg_lo(<=2) | rank_raw | bg_hi | bank | col |
// row, with rank_eff = rank_raw XOR (row & rank_mask). bg is split so each rank
// turn sees up to 4 distinct BGs (DDR4: all 4; DDR5: 4 of 8, the high BG bit
// forming the next group).
class FP2v9_BgInterleave final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, FP2v9_BgInterleave, "FP2v9_BgInterleave",
                                    "FP2 bespoke: bank-group interleave within a rank (+ rank XOR row).");
public:
  void init() override {};
  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }
  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    int bg_bits = m_addr_bits[2];
    int bg_lo_bits = bg_bits < 2 ? bg_bits : 2;   // up to 4 distinct BGs per rank turn
    int bg_hi_bits = bg_bits - bg_lo_bits;
    req.addr_vec[0] = slice_lower_bits(addr, m_addr_bits[0]);            // channel
    int bg_lo = slice_lower_bits(addr, bg_lo_bits);                      // low bg bits (below rank)
    int rank_raw = slice_lower_bits(addr, m_addr_bits[1]);               // rank_raw
    int bg_hi = slice_lower_bits(addr, bg_hi_bits);                      // high bg bits (above rank)
    req.addr_vec[2] = bg_lo | (bg_hi << bg_lo_bits);                     // bg
    req.addr_vec[3] = slice_lower_bits(addr, m_addr_bits[3]);            // bank
    req.addr_vec[m_col_bits_idx] = slice_lower_bits(addr, m_addr_bits[m_col_bits_idx]); // col
    int row = (int)addr;                                                 // row (remaining)
    req.addr_vec[m_row_bits_idx] = row;
    req.addr_vec[1] = rank_raw ^ (row & ((1 << m_addr_bits[1]) - 1));    // rank_eff
  }
};

class MOP4CLXOR final : public LinearMapperBase, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IAddrMapper, MOP4CLXOR, "MOP4CLXOR", "Applies a MOP4CLXOR mapping to the address.");

public:
  void init() override {};

  void setup(IFrontEnd *frontend, IMemorySystem *memory_system) override {
    LinearMapperBase::setup(frontend, memory_system);
  }

  void apply(Request &req) override {
    req.addr_vec.resize(m_num_levels, -1);
    Addr_t addr = req.addr >> m_tx_offset;
    req.addr_vec[m_col_bits_idx] = slice_lower_bits(addr, 2);
    for (int lvl = 0; lvl < m_row_bits_idx; lvl++)
      req.addr_vec[lvl] = slice_lower_bits(addr, m_addr_bits[lvl]);
    req.addr_vec[m_col_bits_idx] += slice_lower_bits(addr, m_addr_bits[m_col_bits_idx] - 2) << 2;
    req.addr_vec[m_row_bits_idx] = (int)addr;

    int row_xor_index = 0;
    for (int lvl = 0; lvl < m_col_bits_idx; lvl++) {
      if (m_addr_bits[lvl] > 0) {
        int mask = (req.addr_vec[m_col_bits_idx] >> row_xor_index) & ((1 << m_addr_bits[lvl]) - 1);
        req.addr_vec[lvl] = req.addr_vec[lvl] xor mask;
        row_xor_index += m_addr_bits[lvl];
      }
    }
  }
};

} // namespace Ramulator
