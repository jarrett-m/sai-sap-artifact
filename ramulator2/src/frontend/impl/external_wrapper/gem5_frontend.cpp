#include <filesystem>
#include <fstream>
#include <iostream>

#include "base/exception.h"
#include "frontend/frontend.h"

namespace Ramulator {

class GEM5 : public IFrontEnd, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IFrontEnd, GEM5, "GEM5",
                                    "Generic external-driver frontend (gem5, ChampSim, etc.)")

private:
  int m_num_cores = 1;

public:
  void init() override {
    // External-driver mode: the host simulator (gem5/ChampSim/etc.) calls
    // receive_external_requests with a source_id per CPU. Downstream
    // components (controller, prefetcher) read get_num_cores() to size
    // per-core state, so this MUST match the host's CPU count.
    m_num_cores = param<int>("num_cores").default_val(1);
  };
  void tick() override {};

  int get_num_cores() override { return m_num_cores; }

  bool receive_external_requests(int req_type_id, Addr_t addr, int source_id,
                                 std::function<void(Request &)> callback) override {
    // Only the low 16 bits are the core id; upper bits are reserved (older
    // ChampSim bridges set bit 16 as a since-removed requester-PF flag).
    Request req(addr, req_type_id, source_id & 0xFFFF, callback);
    return m_memory_system->send(req);
  }

private:
  bool is_finished() override { return true; };
};

} // namespace Ramulator