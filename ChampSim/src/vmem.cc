/*
 *    Copyright 2023 The ChampSim Contributors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "vmem.h"

#include <cassert>
#include <cstdlib>
#include <fmt/core.h>

#include "champsim.h"
#include "dram_controller.h"
#include "util/bits.h"

using namespace champsim::data::data_literals;

VirtualMemory::VirtualMemory(champsim::data::bytes page_table_page_size, std::size_t page_table_levels, champsim::chrono::clock::duration minor_penalty,
                             MEMORY_CONTROLLER& dram_, std::optional<uint64_t> randomization_seed_)
    : randomization_seed(randomization_seed_), dram(dram_), minor_fault_penalty(minor_penalty), pt_levels(page_table_levels),
      pte_page_size(page_table_page_size),
      next_pte_page(
          champsim::dynamic_extent{champsim::data::bits{LOG2_PAGE_SIZE}, champsim::data::bits{champsim::lg2(champsim::data::bytes{pte_page_size}.count())}}, 0)
{
  assert(pte_page_size > 1_kiB);
  assert(champsim::is_power_of_2(pte_page_size.count()));

  // Per-VM frame striping (see vmem.h). Default ON with modulus 7.
  // Default OFF. CHAMPSIM_VMEM_STRIPE=N -> interleaved stripes (frame f
  // belongs to VM f%N: private but adjacency-free; sensitivity arm only).
  // CHAMPSIM_VMEM_BLOCK=N -> contiguous per-VM blocks (frame f belongs to
  // VM f/(n_frames/N): private AND intra-VM adjacency preserved — the
  // hypervisor-style carve-out). BLOCK wins if both are set.
  if (const char* s = std::getenv("CHAMPSIM_VMEM_BLOCK")) {
    stripe_n = static_cast<std::size_t>(std::atoll(s));
    block_mode = stripe_n > 0;
  } else if (const char* s = std::getenv("CHAMPSIM_VMEM_STRIPE")) {
    stripe_n = static_cast<std::size_t>(std::atoll(s));
  } else {
    stripe_n = 0;
  }
  if (stripe_n > 0) {
    fmt::print("[VMEM] static per-VM {} ON (N={})\n",
               block_mode ? "contiguous blocks" : "frame striping", stripe_n);
  }

  champsim::page_number last_vpage{
      champsim::lowest_address_for_size(champsim::data::bytes{PAGE_SIZE + champsim::ipow(pte_page_size.count(), static_cast<unsigned>(pt_levels))})};
  champsim::data::bits required_bits{LOG2_PAGE_SIZE + champsim::lg2(last_vpage.to<uint64_t>())};
  if (required_bits > champsim::address::bits) {
    fmt::print("[VMEM] WARNING: virtual memory configuration would require {} bits of addressing.\n", required_bits); // LCOV_EXCL_LINE
  }
  if (required_bits > champsim::data::bits{champsim::lg2(dram.size().count())}) {
    fmt::print("[VMEM] WARNING: physical memory size is smaller than virtual memory size.\n"); // LCOV_EXCL_LINE
  }
  populate_pages();
  shuffle_pages();
}

VirtualMemory::VirtualMemory(champsim::data::bytes page_table_page_size, std::size_t page_table_levels, champsim::chrono::clock::duration minor_penalty,
                             MEMORY_CONTROLLER& dram_)
    : VirtualMemory(page_table_page_size, page_table_levels, minor_penalty, dram_, {})
{
}

void VirtualMemory::populate_pages()
{
  assert(dram.size() > 1_MiB);
  auto n_frames = ((dram.size() - 1_MiB) / PAGE_SIZE).count();
  assert(n_frames != 0);
  champsim::page_number base_address =
      champsim::page_number{champsim::lowest_address_for_size(std::max<champsim::data::mebibytes>(champsim::data::bytes{PAGE_SIZE}, 1_MiB))};
  if (stripe_n > 0) {
    striped_free.assign(stripe_n, {});
    auto chunk = static_cast<uint64_t>(n_frames) / stripe_n;
    for (long long i = 0; i < n_frames; i++) {
      std::size_t owner = block_mode
          ? std::min<std::size_t>(static_cast<std::size_t>(static_cast<uint64_t>(i) / chunk), stripe_n - 1)
          : base_address.to<uint64_t>() % stripe_n;
      striped_free[owner].push_back(base_address);
      base_address++;
    }
  } else {
    ppage_free_list.resize(static_cast<std::size_t>(n_frames));
    for (auto it = ppage_free_list.begin(); it != ppage_free_list.end(); it++) {
      *it = base_address;
      base_address++;
    }
  }
}

void VirtualMemory::shuffle_pages()
{
  if (randomization_seed.has_value()) {
    std::mt19937_64 gen{randomization_seed.value()};
    if (stripe_n > 0) {
      for (auto& lst : striped_free)
        std::shuffle(lst.begin(), lst.end(), gen);
    } else {
      std::shuffle(ppage_free_list.begin(), ppage_free_list.end(), gen);
    }
  }
}

champsim::dynamic_extent VirtualMemory::extent(std::size_t level) const
{
  const champsim::data::bits lower{LOG2_PAGE_SIZE + champsim::lg2(pte_page_size.count()) * (level - 1)};
  const auto size = static_cast<std::size_t>(champsim::lg2(pte_page_size.count()));
  return champsim::dynamic_extent{lower, size};
}

champsim::data::bits VirtualMemory::shamt(std::size_t level) const { return extent(level).lower; }

uint64_t VirtualMemory::get_offset(champsim::address vaddr, std::size_t level) const { return champsim::address_slice{extent(level), vaddr}.to<uint64_t>(); }

uint64_t VirtualMemory::get_offset(champsim::page_number vaddr, std::size_t level) const { return get_offset(champsim::address{vaddr}, level); }

champsim::page_number VirtualMemory::ppage_front(uint32_t cpu_num) const
{
  if (stripe_n > 0) {
    const auto& lst = striped_free[cpu_num % stripe_n];
    assert(!lst.empty());
    return lst.front();
  }
  assert(available_ppages() > 0);
  return ppage_free_list.front();
}

void VirtualMemory::ppage_pop(uint32_t cpu_num)
{
  if (stripe_n > 0) {
    auto& lst = striped_free[cpu_num % stripe_n];
    lst.pop_front();
    if (lst.empty()) {
      fmt::print("[VMEM] WARNING: VM {} out of physical frames, recycling its stripe\n", cpu_num % stripe_n);
      champsim::page_number base_address =
          champsim::page_number{champsim::lowest_address_for_size(std::max<champsim::data::mebibytes>(champsim::data::bytes{PAGE_SIZE}, 1_MiB))};
      auto n_frames = ((dram.size() - 1_MiB) / PAGE_SIZE).count();
      auto chunk = static_cast<uint64_t>(n_frames) / stripe_n;
      for (long long i = 0; i < n_frames; i++) {
        std::size_t owner = block_mode
            ? std::min<std::size_t>(static_cast<std::size_t>(static_cast<uint64_t>(i) / chunk), stripe_n - 1)
            : base_address.to<uint64_t>() % stripe_n;
        if (owner == cpu_num % stripe_n)
          lst.push_back(base_address);
        base_address++;
      }
    }
    return;
  }
  ppage_free_list.pop_front();
  if (available_ppages() == 0) {
    fmt::print("[VMEM] WARNING: Out of physical memory, freeing ppages\n");
    populate_pages();
    shuffle_pages();
  }
}

std::size_t VirtualMemory::available_ppages() const
{
  if (stripe_n > 0) {
    std::size_t total = 0;
    for (const auto& lst : striped_free)
      total += lst.size();
    return total;
  }
  return (ppage_free_list.size());
}

std::pair<champsim::page_number, champsim::chrono::clock::duration> VirtualMemory::va_to_pa(uint32_t cpu_num, champsim::page_number vaddr)
{
  auto [ppage, fault] = vpage_to_ppage_map.try_emplace({cpu_num, champsim::page_number{vaddr}}, ppage_front(cpu_num));

  // this vpage doesn't yet have a ppage mapping
  if (fault) {
    ppage_pop(cpu_num);
  }

  auto penalty = fault ? minor_fault_penalty : champsim::chrono::clock::duration::zero();

  if constexpr (champsim::debug_print) {
    fmt::print("[VMEM] {} paddr: {} vpage: {} fault: {}\n", __func__, ppage->second, champsim::page_number{vaddr}, fault);
  }

  return std::pair{ppage->second, penalty};
}

std::pair<champsim::address, champsim::chrono::clock::duration> VirtualMemory::get_pte_pa(uint32_t cpu_num, champsim::page_number vaddr, std::size_t level)
{
  // PTE staging pages are per-VM in EVERY allocator mode: page-table entries
  // of different VMs must never share a physical page (or a cache line inside
  // one). The legacy ChampSim code packed all cores' PTEs into one shared
  // staging page (starting in frame 0), which created genuinely shared cache
  // lines between otherwise disjoint address spaces — a cross-VM eviction /
  // hit path straight through the way-partitioned LLC. Each VM's first
  // staging page now comes from its own pool (stripe/block mode) or from the
  // shared free list (legacy mode), but is exclusively owned either way.
  // Env CHAMPSIM_LEGACY_PTE_STAGING=1 restores the shared staging page for
  // ablation only (bisecting layout shifts under the global allocator).
  static const bool legacy_pte_staging = std::getenv("CHAMPSIM_LEGACY_PTE_STAGING") != nullptr;
  if (!legacy_pte_staging && active_pte_page_cpu.find(cpu_num) == active_pte_page_cpu.end()) {
    active_pte_page_cpu.emplace(cpu_num, ppage_front(cpu_num));
    ppage_pop(cpu_num);
  }
  champsim::page_number& active_ref = legacy_pte_staging ? active_pte_page : active_pte_page_cpu.at(cpu_num);
  champsim::address_slice<champsim::dynamic_extent>& next_ref =
      legacy_pte_staging ? next_pte_page : next_pte_page_cpu.try_emplace(cpu_num, next_pte_page).first->second;

  champsim::dynamic_extent pte_table_entry_extent{champsim::address::bits, shamt(level + 1)};
  auto [ppage, fault] =
      page_table.try_emplace({cpu_num, level, champsim::address_slice{pte_table_entry_extent, vaddr}}, champsim::splice(active_ref, next_ref));

  // this PTE doesn't yet have a mapping
  if (fault) {
    next_ref++;
    if (champsim::page_offset{next_ref} == champsim::page_offset{0}) {
      active_ref = ppage_front(cpu_num);
      ppage_pop(cpu_num);
    }
  }

  auto offset = get_offset(vaddr, level);
  champsim::address paddr{
      champsim::splice(ppage->second, champsim::address_slice{champsim::dynamic_extent{champsim::data::bits{champsim::lg2(pte_entry::byte_multiple)},
                                                                                       static_cast<std::size_t>(champsim::lg2(pte_page_size.count()))},
                                                              offset})};
  if constexpr (champsim::debug_print) {
    fmt::print("[VMEM] {} paddr: {} vaddr: {} pt_page_offset: {} translation_level: {} fault: {}\n", __func__, paddr, vaddr, offset, level, fault);
  }

  auto penalty = minor_fault_penalty;
  if (!fault) {
    penalty = champsim::chrono::clock::duration::zero();
  }

  return {paddr, penalty};
}
