// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): 1 MiB kmem-backed page pool for volatile NativeRamBlock.
// Prevents sparse RAM Data disks from exhausting XNU's ~1.8 GiB zone_map
// (kalloc.type.var6.4096) with individual IOMallocZero(4096) calls once macOS
// reaches the desktop and APFS / shader caches write hundreds of megabytes.
// Adapted from UniXNU-iceland w2-zleak (RamPagePool).
#pragma once

#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern "C" volatile uint64_t native_ram_block_volatile_pages = 0;
extern "C" volatile uint64_t native_ram_block_volatile_refused = 0;

struct Opd2515RamPagePool {
  static constexpr uint64_t kRunPages = 256;
  static constexpr uint64_t kRunBytes = kRunPages * 4096;

  uint8_t **runs = nullptr;
  uint64_t runCap = 0;
  uint64_t runCount = 0;
  uint64_t used = kRunPages;
  uint64_t capPages = 0;
  uint64_t added = 0;
  bool said = false;

  bool ensure(uint64_t diskPages) {
    if (runs) return true;
    uint32_t mb = 0;
    PE_parse_boot_argn("ramblock_volatile_mb", &mb, sizeof(mb));
    capPages = static_cast<uint64_t>(mb) * 256;
    runCap = (diskPages + kRunPages - 1) / kRunPages + 1;
    runs = static_cast<uint8_t **>(IOMallocZero(runCap * sizeof(uint8_t *)));
    return runs != nullptr;
  }

  uint8_t *page(bool counted) {
    if (!runs) return nullptr;
    if (counted && capPages && added >= capPages) {
      __atomic_fetch_add(&native_ram_block_volatile_refused, 1, __ATOMIC_RELAXED);
      if (!said) {
        said = true;
        IOLog("NativeRamBlock: volatile disk reached cap of %llu MiB (ramblock_volatile_mb)\n",
              static_cast<unsigned long long>(capPages / 256));
      }
      return nullptr;
    }
    if (used == kRunPages) {
      if (runCount == runCap) return nullptr;
      uint8_t *run = static_cast<uint8_t *>(IOMallocZeroData(kRunBytes));
      if (!run) return nullptr;
      runs[runCount++] = run;
      used = 0;
    }
    if (counted) {
      ++added;
      native_ram_block_volatile_pages = added;
    }
    return runs[runCount - 1] + 4096 * used++;
  }

  void release() {
    for (uint64_t i = 0; i < runCount; ++i) {
      IOFreeData(runs[i], kRunBytes);
    }
    if (runs) {
      IOFree(runs, runCap * sizeof(uint8_t *));
    }
    runs = nullptr;
    runCap = 0;
    runCount = 0;
    used = kRunPages;
    added = 0;
  }
};
