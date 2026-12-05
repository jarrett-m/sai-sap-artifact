#ifndef REPLACEMENT_PART_LRU_H
#define REPLACEMENT_PART_LRU_H

#include <vector>

#include "cache.h"
#include "modules.h"

// Way-partitioned LRU: the cache's ways are statically divided into NUM_CPUS
// equal private partitions and each core's fills may only victimize ways in
// its own partition. With 4096 sets x 28 ways this gives every VM a private
// 1MB, 4-way LLC slice — no shared cache state between VMs (the multi-copy
// traces have disjoint address spaces, so cross-partition hits cannot occur).
class part_lru : public champsim::modules::replacement
{
  long NUM_WAY;
  long ways_per_cpu;
  std::vector<uint64_t> last_used_cycles;
  uint64_t cycle = 0;

public:
  explicit part_lru(CACHE* cache);
  part_lru(CACHE* cache, long sets, long ways);

  long find_victim(uint32_t triggering_cpu, uint64_t instr_id, long set, const champsim::cache_block* current_set, champsim::address ip,
                   champsim::address full_addr, access_type type);
  void replacement_cache_fill(uint32_t triggering_cpu, long set, long way, champsim::address full_addr, champsim::address ip, champsim::address victim_addr,
                              access_type type);
  void update_replacement_state(uint32_t triggering_cpu, long set, long way, champsim::address full_addr, champsim::address ip, champsim::address victim_addr,
                                access_type type, uint8_t hit);
};

#endif
