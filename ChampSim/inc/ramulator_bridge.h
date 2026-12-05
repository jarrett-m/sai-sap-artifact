/*
 * Header-only bridge from ChampSim's MEMORY_CONTROLLER to Ramulator2.
 *
 * Build:   add  -DUSE_RAMULATOR2  +  -I/path/to/ramulator2/src
 *               -lramulator       (+rpath)  to ChampSim's flags
 * Run:     export RAMULATOR2_YAML=/path/to/config.yaml
 *          The YAML's Frontend.impl must be "GEM5" (Ramulator2's generic
 *          external-driver frontend — no gem5 dependency).
 */
#ifndef CHAMPSIM_RAMULATOR_BRIDGE_H
#define CHAMPSIM_RAMULATOR_BRIDGE_H

#ifdef USE_RAMULATOR2

#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>

#include <yaml-cpp/yaml.h>

#include "base/base.h"
#include "base/config.h"
#include "base/factory.h"
#include "base/request.h"
#include "frontend/frontend.h"
#include "memory_system/memory_system.h"

#include "channel.h"

class RamBridge
{
public:
  Ramulator::IFrontEnd* frontend = nullptr;
  Ramulator::IMemorySystem* memsys = nullptr;
  uint64_t tick_count = 0;
  // Clock divider. ChampSim's MEMORY_CONTROLLER operable ticks at 1600MHz
  // (625ps mc_period, from the compile-time data_rate 3200). Ramulator's DRAM
  // controller must tick at ITS OWN clock (DDR4-2400: 1200MHz; DDR5-3200:
  // 1600MHz). The YAML's Frontend/MemorySystem clock_ratio pair expresses
  // that as a fraction of MC ticks: Ramulator advances mem_ratio times per
  // fe_ratio bridge calls (DDR4 yamls: 4/3 -> 1200MHz; DDR5: 4/4 -> 1:1).
  int fe_ratio = 1;
  int mem_ratio = 1;
  int tick_acc = 0;

  RamBridge()
  {
    const char* yaml = std::getenv("RAMULATOR2_YAML");
    if (yaml == nullptr || *yaml == '\0') {
      throw std::runtime_error("RAMULATOR2_YAML env var must point at a Ramulator2 YAML file");
    }
    YAML::Node config = Ramulator::Config::parse_config_file(std::string{yaml}, {});

    frontend = Ramulator::Factory::create_frontend(config);
    memsys = Ramulator::Factory::create_memory_system(config);
    if (frontend == nullptr || memsys == nullptr) {
      throw std::runtime_error("Ramulator2: failed to construct frontend/memory_system from YAML");
    }
    frontend->connect_memory_system(memsys);
    memsys->connect_frontend(frontend);
    if (config["Frontend"] && config["Frontend"]["clock_ratio"])
      fe_ratio = config["Frontend"]["clock_ratio"].as<int>();
    if (config["MemorySystem"] && config["MemorySystem"]["clock_ratio"])
      mem_ratio = config["MemorySystem"]["clock_ratio"].as<int>();
    if (fe_ratio < 1 || mem_ratio < 1 || mem_ratio > fe_ratio) {
      throw std::runtime_error("RamBridge: need 1 <= MemorySystem.clock_ratio <= Frontend.clock_ratio");
    }
    std::cerr << "[RamBridge] Ramulator2 initialised from " << yaml
              << " (DRAM ticks " << mem_ratio << "/" << fe_ratio << " of the 1600MHz MC clock)\n";
  }

  // Forward a ChampSim L2/LLC request to Ramulator2. On completion the
  // callback pushes a response back onto the upstream channel's `returned`
  // deque (same hand-off as the in-tree DRAM model).
  bool send(const champsim::channel::request_type& pkt, champsim::channel* ul, bool is_write)
  {
    const int type_id = is_write ? Ramulator::Request::Type::Write : Ramulator::Request::Type::Read;
    const Ramulator::Addr_t addr = static_cast<Ramulator::Addr_t>(pkt.address.to<uint64_t>());
    const int source_id = static_cast<int>(pkt.cpu);

    // Reads need a response delivered to the upstream channel; writes do not
    // (ul is nullptr for writes — see MEMORY_CONTROLLER::add_wq).
    auto cb = [pkt, ul](Ramulator::Request& /*r*/) {
      if (ul != nullptr) {
        ul->returned.emplace_back(pkt);
      }
    };

    return frontend->receive_external_requests(type_id, addr, source_id, cb);
  }

  // Dump Ramulator's registered stats (controller + prefetcher counters) at
  // teardown — without this the closed loop is blind to PF issue/hit volumes.
  ~RamBridge()
  {
    if (frontend != nullptr)
      frontend->finalize();
    if (memsys != nullptr)
      memsys->finalize();
  }

  // Called every ChampSim memory-controller tick. Rational divider: advance
  // Ramulator mem_ratio times per fe_ratio calls, evenly interleaved.
  void tick()
  {
    tick_acc += mem_ratio;
    if (tick_acc >= fe_ratio) {
      tick_acc -= fe_ratio;
      frontend->tick();
      memsys->tick();
    }
    ++tick_count;
  }
};

#endif // USE_RAMULATOR2
#endif // CHAMPSIM_RAMULATOR_BRIDGE_H
