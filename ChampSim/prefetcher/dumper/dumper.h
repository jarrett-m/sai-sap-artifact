#ifndef PREFETCHER_DUMPER_H
#define PREFETCHER_DUMPER_H

#include <cstdint>
#include <cstdio>

#include "champsim.h"
#include "modules.h"

// Pass-through "prefetcher" that logs every access arriving at this cache
// level to $CHAMPSIM_DUMP_DIR/<cache-name>.csv (line_addr,type,hit).
// Issues no prefetches; used for hierarchy stream-composition analysis.
class dumper : public champsim::modules::prefetcher
{
  std::FILE* out = nullptr;
  bool tried = false;

public:
  using prefetcher::prefetcher;

  uint32_t prefetcher_cache_operate(champsim::address addr, champsim::address ip, uint8_t cache_hit, bool useful_prefetch, access_type type,
                                    uint32_t metadata_in);
  uint32_t prefetcher_cache_fill(champsim::address addr, long set, long way, uint8_t prefetch, champsim::address evicted_addr, uint32_t metadata_in);
};

#endif
