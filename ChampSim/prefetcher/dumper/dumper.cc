#include "dumper.h"

#include <cstdlib>
#include <string>

#include "cache.h"

uint32_t dumper::prefetcher_cache_operate(champsim::address addr, champsim::address ip, uint8_t cache_hit, bool useful_prefetch, access_type type,
                                          uint32_t metadata_in)
{
  if (!tried) {
    tried = true;
    if (const char* dir = std::getenv("CHAMPSIM_DUMP_DIR")) {
      std::string path = std::string(dir) + "/" + intern_->NAME + ".csv";
      out = std::fopen(path.c_str(), "w");
      if (out)
        std::fputs("line,type,hit\n", out);
    }
  }
  if (out)
    std::fprintf(out, "%llu,%d,%d\n", static_cast<unsigned long long>(addr.to<uint64_t>() >> 6), static_cast<int>(type), cache_hit ? 1 : 0);
  return metadata_in;
}

uint32_t dumper::prefetcher_cache_fill(champsim::address addr, long set, long way, uint8_t prefetch, champsim::address evicted_addr, uint32_t metadata_in)
{
  return metadata_in;
}
