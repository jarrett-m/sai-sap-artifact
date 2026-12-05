#include "part_lru.h"

#include <algorithm>
#include <cassert>

#include "champsim.h"

part_lru::part_lru(CACHE* cache) : part_lru(cache, cache->NUM_SET, cache->NUM_WAY) {}

part_lru::part_lru(CACHE* cache, long sets, long ways)
    : replacement(cache), NUM_WAY(ways), ways_per_cpu(ways / static_cast<long>(NUM_CPUS)),
      last_used_cycles(static_cast<std::size_t>(sets * ways), 0)
{
  assert(NUM_WAY % static_cast<long>(NUM_CPUS) == 0 && "LLC ways must divide evenly across cores");
}

long part_lru::find_victim(uint32_t triggering_cpu, uint64_t instr_id, long set, const champsim::cache_block* current_set, champsim::address ip,
                           champsim::address full_addr, access_type type)
{
  // Victim search is confined to the triggering core's private ways.
  long lo = static_cast<long>(triggering_cpu) * ways_per_cpu;
  auto begin = std::next(std::begin(last_used_cycles), set * NUM_WAY + lo);
  auto end = std::next(begin, ways_per_cpu);

  auto victim = std::min_element(begin, end);
  assert(begin <= victim);
  assert(victim < end);
  return lo + std::distance(begin, victim);
}

void part_lru::replacement_cache_fill(uint32_t triggering_cpu, long set, long way, champsim::address full_addr, champsim::address ip,
                                      champsim::address victim_addr, access_type type)
{
  last_used_cycles.at((std::size_t)(set * NUM_WAY + way)) = cycle++;
}

void part_lru::update_replacement_state(uint32_t triggering_cpu, long set, long way, champsim::address full_addr, champsim::address ip,
                                        champsim::address victim_addr, access_type type, uint8_t hit)
{
  if (hit && access_type{type} != access_type::WRITE) // Skip this for writeback hits
    last_used_cycles.at((std::size_t)(set * NUM_WAY + way)) = cycle++;
}
