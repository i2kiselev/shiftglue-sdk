/**
 * @file        tests/unit/core/reserved_core_test.cpp
 * @brief       Choice of the physical core reserved for one thread, on synthetic CPU topologies.
 *
 * @copyright   Copyright (c) 2026 i2kiselev
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <rex/reserved_core.h>
#if defined(__linux__) && !defined(__ANDROID__)
#include <rex/thread.h>

#include <dirent.h>
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#endif

using Catch::Matchers::ContainsSubstring;
using rex::thread::ChooseReservedCore;
using rex::thread::CpuSetEntry;
using rex::thread::SysfsCpu;
using rex::thread::SysfsCpuSets;

namespace {

constexpr uint64_t kMB = 1024ull * 1024ull;
constexpr uint64_t kAll = ~0ull;

struct Cores {
  int count = 1;
  int smt = 1;
  int first_logical = 0;
  uint8_t efficiency = 0;
  uint8_t cache = 0;
  uint64_t l3 = 32 * kMB;
  uint16_t group = 0;
};

void Add(std::vector<CpuSetEntry>& sets, const Cores& c) {
  for (int i = 0; i < c.count * c.smt; ++i) {
    auto logical = static_cast<uint8_t>(c.first_logical + i);
    auto core = static_cast<uint8_t>(c.first_logical + (i / c.smt) * c.smt);
    sets.push_back({static_cast<uint32_t>(256 + 64 * c.group + logical), c.group, logical, core,
                    c.cache, c.efficiency, c.l3});
  }
}

std::vector<CpuSetEntry> Uniform(int count, int smt) {
  std::vector<CpuSetEntry> sets;
  Add(sets, {.count = count, .smt = smt});
  return sets;
}

bool Contains(const std::vector<uint32_t>& ids, uint32_t id) {
  return std::find(ids.begin(), ids.end(), id) != ids.end();
}

// One CPU as sysfs describes it.
SysfsCpu Cpu(int logical, std::string siblings, std::string shared = {}, std::string size = {},
             uint32_t max_freq_khz = 0) {
  SysfsCpu cpu;
  cpu.logical = static_cast<uint8_t>(logical);
  cpu.thread_siblings = std::move(siblings);
  cpu.cache_shared = std::move(shared);
  cpu.cache_size = std::move(size);
  cpu.max_freq_khz = max_freq_khz;
  return cpu;
}

// `cores` cores of `threads` hyperthreads each, on one last-level cache with `size` and
// `max_freq_khz`; CPU i of core c is first + c * pitch + i * stride (a Steam Deck: pitch 2,
// stride 1, cores 0-1, 2-3; a 16-thread Ryzen die: pitch 1, stride 16, threads 0 and 16).
void AddSysfs(std::vector<SysfsCpu>& cpus, int first, int cores, int threads, int pitch,
              int stride, const std::string& shared, const std::string& size,
              uint32_t max_freq_khz) {
  for (int core = 0; core < cores; ++core) {
    for (int i = 0; i < threads; ++i) {
      std::string siblings;
      for (int j = 0; j < threads; ++j) {
        if (j) siblings += ',';
        siblings += std::to_string(first + core * pitch + j * stride);
      }
      cpus.push_back(Cpu(first + core * pitch + i * stride, siblings, shared, size,
                         max_freq_khz));
    }
  }
}

const CpuSetEntry& SetOf(const std::vector<CpuSetEntry>& sets, uint8_t logical) {
  auto set = std::find_if(sets.begin(), sets.end(),
                          [logical](const CpuSetEntry& entry) { return entry.logical == logical; });
  REQUIRE(set != sets.end());
  return *set;
}

#if defined(__linux__) && !defined(__ANDROID__)
std::string FirstLine(const std::string& path) {
  std::ifstream file(path);
  std::string line;
  std::getline(file, line);
  return line;
}

std::string Cpus(const cpu_set_t& set) {
  std::string list;
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (CPU_ISSET(cpu, &set)) list += (list.empty() ? "" : ",") + std::to_string(cpu);
  }
  return list;
}

// The hyperthreads of `cpu`'s physical core, as sysfs lists them ("0-3,8").
cpu_set_t Siblings(int cpu) {
  cpu_set_t set;
  CPU_ZERO(&set);
  std::istringstream list(FirstLine("/sys/devices/system/cpu/cpu" + std::to_string(cpu) +
                                    "/topology/thread_siblings_list"));
  for (std::string item; std::getline(list, item, ',');) {
    const size_t dash = item.find('-');
    const int first = std::stoi(item);
    const int last = dash == std::string::npos ? first : std::stoi(item.substr(dash + 1));
    for (int sibling = first; sibling <= last; ++sibling) CPU_SET(sibling, &set);
  }
  return set;
}

// The affinity mask of every thread of this process, by thread id.
std::map<long, cpu_set_t> ThreadMasks() {
  std::map<long, cpu_set_t> masks;
  DIR* tasks = opendir("/proc/self/task");
  REQUIRE(tasks != nullptr);
  while (const dirent* entry = readdir(tasks)) {
    char* end = nullptr;
    const long tid = std::strtol(entry->d_name, &end, 10);
    cpu_set_t mask;
    if (*end == '\0' && tid > 0 && sched_getaffinity(tid, sizeof(mask), &mask) == 0) {
      masks[tid] = mask;
    }
  }
  closedir(tasks);
  return masks;
}

// `part` without the CPUs of `whole`.
cpu_set_t Without(const cpu_set_t& part, const cpu_set_t& whole) {
  cpu_set_t shared;
  CPU_AND(&shared, &part, &whole);
  cpu_set_t rest;
  CPU_XOR(&rest, &shared, &part);
  return rest;
}

// What this machine allows: its physical cores, each known to sysfs by one sibling list,
// and whether every CPU reports the same maximum frequency (or none does).
struct Machine {
  size_t cores = 0;
  bool alike = true;
};

Machine Describe(const cpu_set_t& allowed) {
  std::vector<std::string> cores, frequencies;
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (!CPU_ISSET(cpu, &allowed)) continue;
    const std::string root = "/sys/devices/system/cpu/cpu" + std::to_string(cpu);
    const std::string siblings = FirstLine(root + "/topology/thread_siblings_list");
    if (std::find(cores.begin(), cores.end(), siblings) == cores.end()) cores.push_back(siblings);
    const std::string frequency = FirstLine(root + "/cpufreq/cpuinfo_max_freq");
    if (std::find(frequencies.begin(), frequencies.end(), frequency) == frequencies.end()) {
      frequencies.push_back(frequency);
    }
  }
  return {cores.size(), frequencies.size() <= 1};
}
#endif

}  // namespace

TEST_CASE("uniform 8 cores with SMT", "[reserved_core]") {
  auto choice = ChooseReservedCore(Uniform(8, 2), 0, kAll);
  REQUIRE(choice.reserved);
  CHECK(choice.core == 14);
  CHECK(choice.own == 256 + 14);
  CHECK(choice.others.size() == 14);
  CHECK_FALSE(Contains(choice.others, 256 + 14));
  CHECK_FALSE(Contains(choice.others, 256 + 15));
}

TEST_CASE("4 cores with SMT", "[reserved_core]") {
  auto choice = ChooseReservedCore(Uniform(4, 2), 0, kAll);
  REQUIRE(choice.reserved);
  CHECK(choice.core == 6);
  CHECK(choice.others.size() == 6);
}

TEST_CASE("4 cores without SMT", "[reserved_core]") {
  auto choice = ChooseReservedCore(Uniform(4, 1), 0, kAll);
  REQUIRE(choice.reserved);
  CHECK(choice.core == 3);
  CHECK(choice.others.size() == 3);
}

TEST_CASE("3 cores", "[reserved_core]") {
  auto choice = ChooseReservedCore(Uniform(3, 2), 0, kAll);
  CHECK_FALSE(choice.reserved);
  CHECK_THAT(choice.skip_reason, ContainsSubstring("3 physical cores"));
}

TEST_CASE("Intel 8P with SMT + 16E", "[reserved_core]") {
  std::vector<CpuSetEntry> sets;
  Add(sets, {.count = 8, .smt = 2, .efficiency = 1});
  Add(sets, {.count = 16, .smt = 1, .first_logical = 16, .efficiency = 0});
  auto choice = ChooseReservedCore(sets, 0, kAll);
  REQUIRE(choice.reserved);
  CHECK(choice.efficiency == 1);
  CHECK(choice.core == 14);
  CHECK(choice.others.size() == 30);
}

TEST_CASE("Core Ultra 8P without SMT + 16E", "[reserved_core]") {
  std::vector<CpuSetEntry> sets;
  Add(sets, {.count = 8, .smt = 1, .efficiency = 1});
  Add(sets, {.count = 16, .smt = 1, .first_logical = 8, .efficiency = 0});
  auto choice = ChooseReservedCore(sets, 0, kAll);
  REQUIRE(choice.reserved);
  CHECK(choice.efficiency == 1);
  CHECK(choice.core == 7);
  CHECK(choice.others.size() == 23);
}

TEST_CASE("2P with SMT + 4E", "[reserved_core]") {
  std::vector<CpuSetEntry> sets;
  Add(sets, {.count = 2, .smt = 2, .efficiency = 1});
  Add(sets, {.count = 4, .smt = 1, .first_logical = 4, .efficiency = 0});
  auto choice = ChooseReservedCore(sets, 0, kAll);
  CHECK_FALSE(choice.reserved);
  CHECK_THAT(choice.skip_reason, ContainsSubstring("2 cores in the fastest class"));
}

TEST_CASE("X3D", "[reserved_core]") {
  std::vector<CpuSetEntry> sets;
  Add(sets, {.count = 8, .smt = 2, .cache = 0, .l3 = 96 * kMB});
  Add(sets, {.count = 8, .smt = 2, .first_logical = 16, .cache = 1, .l3 = 32 * kMB});
  auto choice = ChooseReservedCore(sets, 0, kAll);
  REQUIRE(choice.reserved);
  CHECK(choice.cache == 0);
  CHECK(choice.core == 14);
  CHECK(choice.l3_bytes == 96 * kMB);
}

TEST_CASE("two equal dies", "[reserved_core]") {
  std::vector<CpuSetEntry> sets;
  Add(sets, {.count = 8, .smt = 2, .cache = 0});
  Add(sets, {.count = 8, .smt = 2, .first_logical = 16, .cache = 1});
  auto choice = ChooseReservedCore(sets, 0, kAll);
  REQUIRE(choice.reserved);
  CHECK(choice.cache == 0);
  CHECK(choice.core == 14);
}

TEST_CASE("equal L3, more cores wins", "[reserved_core]") {
  std::vector<CpuSetEntry> sets;
  Add(sets, {.count = 4, .smt = 1, .cache = 0});
  Add(sets, {.count = 6, .smt = 1, .first_logical = 4, .cache = 1});
  auto choice = ChooseReservedCore(sets, 0, kAll);
  REQUIRE(choice.reserved);
  CHECK(choice.cache == 1);
  CHECK(choice.core == 9);
}

TEST_CASE("allowed mask", "[reserved_core]") {
  auto choice = ChooseReservedCore(Uniform(8, 2), 0, 0xFF);
  REQUIRE(choice.reserved);
  CHECK(choice.core == 6);
  CHECK(choice.others.size() == 6);
  CHECK(choice.own < 256 + 8);
  for (auto id : choice.others) CHECK(id < 256 + 8);
}

TEST_CASE("allowed mask below floor", "[reserved_core]") {
  auto choice = ChooseReservedCore(Uniform(8, 2), 0, 0x3F);
  CHECK_FALSE(choice.reserved);
  CHECK_THAT(choice.skip_reason, ContainsSubstring("3 physical cores"));
}

TEST_CASE("second group", "[reserved_core]") {
  std::vector<CpuSetEntry> sets;
  Add(sets, {.count = 4, .smt = 2, .group = 0});
  Add(sets, {.count = 4, .smt = 2, .group = 1});
  auto choice = ChooseReservedCore(sets, 0, 0xFF);
  REQUIRE(choice.reserved);
  CHECK(choice.core == 6);
  CHECK(choice.own == 256 + 6);
  CHECK(choice.others.size() == 6);
  for (auto id : choice.others) CHECK(id < 256 + 64);
}

TEST_CASE("empty list", "[reserved_core]") {
  auto choice = ChooseReservedCore({}, 0, kAll);
  CHECK_FALSE(choice.reserved);
  CHECK_FALSE(choice.skip_reason.empty());
}

TEST_CASE("sysfs: a Steam Deck's cores", "[reserved_core]") {
  std::vector<SysfsCpu> cpus;
  AddSysfs(cpus, 0, 4, 2, 2, 1, "0-7", "4096K", 0);
  auto sets = SysfsCpuSets(cpus);
  REQUIRE(sets.size() == 8);
  const uint8_t cores[] = {0, 0, 2, 2, 4, 4, 6, 6};
  for (size_t i = 0; i < sets.size(); ++i) {
    CHECK(sets[i].id == i);
    CHECK(sets[i].group == 0);
    CHECK(sets[i].logical == i);
    CHECK(sets[i].core == cores[i]);
    CHECK(sets[i].cache == 0);
    CHECK(sets[i].efficiency == 0);
    CHECK(sets[i].l3_bytes == 4 * kMB);
  }
}

TEST_CASE("sysfs: two Ryzen dies, hyperthreads 16 apart", "[reserved_core]") {
  std::vector<SysfsCpu> cpus;
  AddSysfs(cpus, 0, 8, 2, 1, 16, "0-7,16-23", "96M", 0);
  AddSysfs(cpus, 8, 8, 2, 1, 16, "8-15,24-31", "32768K", 0);
  auto sets = SysfsCpuSets(cpus);
  REQUIRE(sets.size() == 32);
  CHECK(SetOf(sets, 16).core == 0);
  CHECK(SetOf(sets, 23).core == 7);
  CHECK(SetOf(sets, 8).core == 8);
  CHECK(SetOf(sets, 31).core == 15);
  CHECK(SetOf(sets, 16).cache == 0);
  CHECK(SetOf(sets, 0).cache == 0);
  CHECK(SetOf(sets, 8).cache == 1);
  CHECK(SetOf(sets, 31).cache == 1);
  CHECK(SetOf(sets, 16).l3_bytes == 100663296);
  CHECK(SetOf(sets, 8).l3_bytes == 33554432);
}

TEST_CASE("sysfs: P and E cores by maximum frequency", "[reserved_core]") {
  std::vector<SysfsCpu> cpus;
  AddSysfs(cpus, 0, 8, 2, 2, 1, "0-31", "36M", 5200000);
  AddSysfs(cpus, 16, 16, 1, 1, 1, "0-31", "36M", 3900000);
  auto sets = SysfsCpuSets(cpus);
  REQUIRE(sets.size() == 32);
  CHECK(SetOf(sets, 0).efficiency == 1);
  CHECK(SetOf(sets, 15).efficiency == 1);
  CHECK(SetOf(sets, 16).efficiency == 0);
  CHECK(SetOf(sets, 31).efficiency == 0);
  CHECK(SetOf(sets, 1).core == 0);
  CHECK(SetOf(sets, 16).core == 16);
}

TEST_CASE("sysfs: a small boost difference stays one class", "[reserved_core]") {
  std::vector<SysfsCpu> cpus;
  AddSysfs(cpus, 0, 8, 2, 1, 16, "0-7,16-23", "96M", 5250000);
  AddSysfs(cpus, 8, 8, 2, 1, 16, "8-15,24-31", "32M", 5700000);
  auto sets = SysfsCpuSets(cpus);
  REQUIRE(sets.size() == 32);
  for (const auto& set : sets) {
    CHECK(set.efficiency == 0);
  }
}

TEST_CASE("sysfs: three classes", "[reserved_core]") {
  std::vector<SysfsCpu> cpus;
  AddSysfs(cpus, 0, 6, 2, 2, 1, "0-19", "24M", 4800000);
  AddSysfs(cpus, 12, 6, 1, 1, 1, "0-19", "24M", 3800000);
  AddSysfs(cpus, 18, 2, 1, 1, 1, "0-19", "24M", 2400000);
  auto sets = SysfsCpuSets(cpus);
  REQUIRE(sets.size() == 20);
  CHECK(SetOf(sets, 5).efficiency == 2);
  CHECK(SetOf(sets, 15).efficiency == 1);
  CHECK(SetOf(sets, 19).efficiency == 0);
}

TEST_CASE("sysfs: sibling lists as a range, a list and one CPU", "[reserved_core]") {
  const std::vector<SysfsCpu> cpus{Cpu(0, "0-3"), Cpu(1, "0-3"), Cpu(2, "0,4"), Cpu(3, "6")};
  auto sets = SysfsCpuSets(cpus);
  REQUIRE(sets.size() == 4);
  CHECK(sets[0].core == 0);
  CHECK(sets[1].core == 0);
  CHECK(sets[2].core == 0);
  CHECK(sets[3].core == 6);
}

TEST_CASE("sysfs: unknown topology and cache", "[reserved_core]") {
  const std::vector<SysfsCpu> cpus{Cpu(0, ""), Cpu(1, ""), Cpu(2, "", "", "32M")};
  auto sets = SysfsCpuSets(cpus);
  REQUIRE(sets.size() == 3);
  CHECK(sets[0].core == 0);
  CHECK(sets[1].core == 1);
  CHECK(sets[2].core == 2);
  CHECK(sets[0].cache == 0);
  CHECK(sets[2].cache == 0);
  CHECK(sets[0].l3_bytes == 0);
}

TEST_CASE("sysfs: cache size spellings", "[reserved_core]") {
  const std::vector<SysfsCpu> cpus{Cpu(0, "0", "0", "32768K"), Cpu(1, "1", "1", "32M"),
                                   Cpu(2, "2", "2", "1024"), Cpu(3, "3", "3", "big")};
  auto sets = SysfsCpuSets(cpus);
  REQUIRE(sets.size() == 4);
  CHECK(SetOf(sets, 0).l3_bytes == 33554432);
  CHECK(SetOf(sets, 1).l3_bytes == 33554432);
  CHECK(SetOf(sets, 2).l3_bytes == 1048576);
  CHECK(SetOf(sets, 3).l3_bytes == 0);
}

TEST_CASE("sysfs sets choose the core Windows does", "[reserved_core]") {
  std::vector<SysfsCpu> cpus;
  SECTION("a Steam Deck: 4 cores with SMT") {
    AddSysfs(cpus, 0, 4, 2, 2, 1, "0-7", "4096K", 0);
    auto choice = ChooseReservedCore(SysfsCpuSets(cpus), 0, kAll);
    REQUIRE(choice.reserved);
    CHECK(choice.core == 6);
    CHECK(choice.own == 6);
    CHECK(choice.l3_bytes == 4 * kMB);
    CHECK(choice.others.size() == 6);
    CHECK_FALSE(Contains(choice.others, 6));
    CHECK_FALSE(Contains(choice.others, 7));
  }
  SECTION("two dies: the larger cache") {
    AddSysfs(cpus, 0, 8, 2, 1, 16, "0-7,16-23", "96M", 0);
    AddSysfs(cpus, 8, 8, 2, 1, 16, "8-15,24-31", "32M", 0);
    auto choice = ChooseReservedCore(SysfsCpuSets(cpus), 0, kAll);
    REQUIRE(choice.reserved);
    CHECK(choice.cache == 0);
    CHECK(choice.core == 7);
    CHECK(choice.own == 7);
    CHECK(choice.l3_bytes == 96 * kMB);
  }
  SECTION("P and E cores: a P core") {
    AddSysfs(cpus, 0, 8, 2, 2, 1, "0-31", "36M", 5200000);
    AddSysfs(cpus, 16, 16, 1, 1, 1, "0-31", "36M", 3900000);
    auto choice = ChooseReservedCore(SysfsCpuSets(cpus), 0, kAll);
    REQUIRE(choice.reserved);
    CHECK(choice.efficiency == 1);
    CHECK(choice.core == 14);
    CHECK(choice.others.size() == 30);
  }
  SECTION("a process kept to three cores") {
    AddSysfs(cpus, 0, 8, 2, 2, 1, "0-15", "4096K", 0);
    auto choice = ChooseReservedCore(SysfsCpuSets(cpus), 0, 0x3f);
    CHECK_FALSE(choice.reserved);
    CHECK_THAT(choice.skip_reason, ContainsSubstring("3 physical cores"));
  }
}

#if defined(__linux__) && !defined(__ANDROID__)
TEST_CASE("Linux: the calling thread gets a core of its own", "[reserved_core][linux]") {
  const auto before = ThreadMasks();
  struct Restore {
    std::map<long, cpu_set_t> masks;
    ~Restore() {
      for (const auto& [tid, mask] : masks) {
        sched_setaffinity(static_cast<pid_t>(tid), sizeof(mask), &mask);
      }
    }
  } restore{before};

  const long self = syscall(SYS_gettid);
  const Machine machine = Describe(before.at(self));
  const bool reserved = rex::thread::ReserveCoreForCurrentThread();
  cpu_set_t own;
  REQUIRE(sched_getaffinity(0, sizeof(own), &own) == 0);
  const auto after = ThreadMasks();
  if (machine.cores < 4) {
    WARN(machine.cores << " physical cores allowed: no core to reserve");
    CHECK_FALSE(reserved);
  } else if (machine.alike) {
    REQUIRE(reserved);
  }
  if (!reserved) {
    // Nothing was placed: every thread keeps its mask.
    for (const auto& [tid, mask] : after) {
      if (before.count(tid)) CHECK(CPU_EQUAL(&mask, &before.at(tid)));
    }
    return;
  }

  // One physical core, of the CPUs the thread could already run on.
  int first = -1;
  for (int cpu = 0; cpu < CPU_SETSIZE && first < 0; ++cpu) {
    if (CPU_ISSET(cpu, &own)) first = cpu;
  }
  REQUIRE(first >= 0);
  const cpu_set_t siblings = Siblings(first);
  cpu_set_t core;
  CPU_AND(&core, &siblings, &before.at(self));
  CHECK(CPU_EQUAL(&own, &core));

  // Every other thread lost the core, unless it could then run nowhere.
  for (const auto& [tid, mask] : after) {
    if (tid == self || !before.count(tid)) continue;
    const cpu_set_t had = before.at(tid);
    cpu_set_t expected = Without(had, own);
    if (CPU_COUNT(&expected) == 0) expected = had;
    INFO("thread " << tid << " was on CPUs " << Cpus(had));
    CHECK(CPU_EQUAL(&mask, &expected));
  }
}
#endif
