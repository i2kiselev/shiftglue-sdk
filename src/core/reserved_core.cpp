/**
 * @file        core/reserved_core.cpp
 * @brief       Chooses one physical core for a single thread and the CPU sets left to the rest
 *              of the process.
 *
 * @copyright   Copyright (c) 2026 i2kiselev
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/reserved_core.h>

#include <algorithm>
#include <charconv>
#include <map>
#include <utility>

namespace rex::thread {

namespace {

constexpr size_t kMinCores = 4;

using CoreKey = std::pair<uint16_t, uint8_t>;

struct CacheGroup {
  uint64_t l3_bytes = 0;
  size_t cores = 0;
};

// The first CPU of a sysfs list such as "0-3,8-11", or -1.
int FirstCpu(const std::string& list) {
  int cpu = -1;
  std::from_chars(list.data(), list.data() + list.size(), cpu);
  return cpu;
}

// A cache size as sysfs prints it: "32768K" or "96M", kB without a unit. 0 when unreadable.
uint64_t CacheBytes(const std::string& size) {
  uint64_t value = 0;
  const char* end = size.data() + size.size();
  const auto parsed = std::from_chars(size.data(), end, value);
  if (parsed.ec != std::errc()) {
    return 0;
  }
  const char unit = parsed.ptr == end ? 'K' : *parsed.ptr;
  const int shift = unit == 'K' ? 10 : unit == 'M' ? 20 : unit == 'G' ? 30 : -1;
  return shift < 0 ? 0 : value << shift;
}

}  // namespace

CoreChoice ChooseReservedCore(const std::vector<CpuSetEntry>& sets, uint16_t process_group,
                              uint64_t allowed_mask) {
  CoreChoice choice;

  std::vector<CpuSetEntry> allowed;
  for (const auto& set : sets) {
    if (set.group == process_group && set.logical < 64 && (allowed_mask >> set.logical) & 1) {
      allowed.push_back(set);
    }
  }
  if (allowed.empty()) {
    choice.skip_reason = "no CPU sets available to the process";
    return choice;
  }

  std::map<CoreKey, std::vector<const CpuSetEntry*>> cores;
  for (const auto& set : allowed) cores[{set.group, set.core}].push_back(&set);
  if (cores.size() < kMinCores) {
    choice.skip_reason = std::to_string(cores.size()) + " physical cores, need 4";
    return choice;
  }

  uint8_t fastest = 0;
  for (const auto& set : allowed) fastest = std::max(fastest, set.efficiency);
  std::vector<CoreKey> candidates;
  for (const auto& [key, members] : cores) {
    if (members.front()->efficiency == fastest) candidates.push_back(key);
  }
  if (candidates.size() < kMinCores) {
    choice.skip_reason =
        std::to_string(candidates.size()) + " cores in the fastest class, need 4";
    return choice;
  }

  std::map<uint8_t, CacheGroup> caches;
  for (const auto& key : candidates) {
    for (const auto* set : cores[key]) {
      auto& cache = caches[set->cache];
      cache.l3_bytes = std::max(cache.l3_bytes, set->l3_bytes);
    }
    ++caches[cores[key].front()->cache].cores;
  }
  auto best_cache = caches.begin();
  for (auto it = caches.begin(); it != caches.end(); ++it) {
    if (it->second.l3_bytes > best_cache->second.l3_bytes ||
        (it->second.l3_bytes == best_cache->second.l3_bytes &&
         it->second.cores > best_cache->second.cores)) {
      best_cache = it;
    }
  }

  CoreKey chosen{};
  bool found = false;
  for (const auto& key : candidates) {
    if (cores[key].front()->cache == best_cache->first && (!found || key > chosen)) {
      chosen = key;
      found = true;
    }
  }

  const auto& members = cores[chosen];
  const auto* own = *std::min_element(members.begin(), members.end(),
                                      [](const auto* a, const auto* b) {
                                        return a->logical < b->logical;
                                      });
  for (const auto& set : allowed) {
    if (CoreKey{set.group, set.core} != chosen) choice.others.push_back(set.id);
  }
  choice.reserved = true;
  choice.own = own->id;
  choice.core = own->core;
  choice.cache = own->cache;
  choice.efficiency = own->efficiency;
  choice.l3_bytes = best_cache->second.l3_bytes;
  return choice;
}

std::vector<CpuSetEntry> SysfsCpuSets(const std::vector<SysfsCpu>& cpus) {
  // The top of each efficiency class, fastest first: the largest frequency opens the first,
  // and one more than 15 % below the top of the last opens the next. Intel's E cores boost
  // a fifth or more under their P cores; the two dies of an X3D differ by under a tenth.
  std::vector<uint32_t> frequencies;
  for (const auto& cpu : cpus) frequencies.push_back(cpu.max_freq_khz);
  std::sort(frequencies.begin(), frequencies.end(),
            [](uint32_t a, uint32_t b) { return a > b; });
  frequencies.erase(std::unique(frequencies.begin(), frequencies.end()), frequencies.end());
  std::vector<uint64_t> class_tops;
  for (uint32_t frequency : frequencies) {
    if (!frequency) break;
    if (class_tops.empty() || uint64_t(frequency) * 100 < class_tops.back() * 85) {
      class_tops.push_back(frequency);
    }
  }

  std::vector<std::string> caches;
  std::vector<CpuSetEntry> sets;
  for (const auto& cpu : cpus) {
    const int core = FirstCpu(cpu.thread_siblings);
    size_t cache = std::find(caches.begin(), caches.end(), cpu.cache_shared) - caches.begin();
    if (cache == caches.size()) {
      caches.push_back(cpu.cache_shared);
    }
    size_t class_index = 0;
    while (class_index + 1 < class_tops.size() &&
           uint64_t(cpu.max_freq_khz) * 100 < class_tops[class_index] * 85) {
      ++class_index;
    }
    // No class at all (every frequency unknown): one class, numbered 0.
    const uint8_t efficiency =
        class_tops.empty() ? 0 : uint8_t(class_tops.size() - 1 - class_index);
    sets.push_back({cpu.logical,
                    0,
                    cpu.logical,
                    core < 0 ? cpu.logical : uint8_t(core),
                    uint8_t(cache),
                    efficiency,
                    CacheBytes(cpu.cache_size)});
  }
  return sets;
}

}  // namespace rex::thread
