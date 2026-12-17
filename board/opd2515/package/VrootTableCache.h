// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Bounded LRU cache of verified-root hash table pages for OPD2515.
// Adapted from UniXNU/ShengUfs (VerifiedTableCache.h) and UniXNU-iceland (VrootTableCache.h).
#include <stdint.h>
#include <stddef.h>
#include <string.h>

struct VrootTable {
  const uint8_t *pageHashes;   // SHA-256 of each 4 KiB table page (read-only wired)
  uint32_t *where;             // cache entry + 1 holding each table page, 0 if absent
  uint64_t tableBytes;         // block_count * 32
  uint64_t pages;              // ceil(tableBytes / 4096)
  uint64_t tableOffset;        // byte offset of the .vroot object inside the root container
};

enum : uint32_t { kVrootEmpty = 0, kVrootFilling = 1, kVrootValid = 2 };

struct VrootCacheEntry {
  const VrootTable *table;
  uint64_t page;
  uint64_t used;
  uint32_t state;
};

struct VrootCacheStats {
  uint64_t hits;
  uint64_t misses;
  uint64_t reads;
  uint64_t evictions;
  uint64_t waits;
  uint64_t failures;
};

struct VrootTableCache {
  uint8_t *pages;              // count * 4096 bytes
  VrootCacheEntry *entries;
  uint32_t count;
  uint64_t clock;
  VrootCacheStats stats;
};

static inline bool vrootSame(const uint8_t *a, const uint8_t *b, size_t n)
{
  uint8_t diff = 0;
  for (size_t i = 0; i < n; ++i) diff |= a[i] ^ b[i];
  return diff == 0;
}

template <class Ops>
static bool vrootTableEntry(VrootTableCache &cache, Ops &ops, const VrootTable &table, uint64_t block, uint8_t hash[32])
{
  if (!cache.count || block >= table.tableBytes / 32) return false;
  const uint64_t page = block / 128, at = (block % 128) * 32;
  if (page >= table.pages) return false;
  ops.lock();
  for (;;) {
    const uint32_t held = table.where[page];
    if (held) {
      VrootCacheEntry &entry = cache.entries[held - 1];
      if (entry.state == kVrootValid) {
        entry.used = ++cache.clock;
        memcpy(hash, cache.pages + uint64_t(held - 1) * 4096 + at, 32);
        ++cache.stats.hits;
        ops.unlock();
        return true;
      }
      ++cache.stats.waits;
      ops.sleep(&entry);
      continue;
    }
    uint32_t victim = UINT32_MAX;
    uint64_t oldest = UINT64_MAX;
    for (uint32_t i = 0; i < cache.count; ++i) {
      const VrootCacheEntry &entry = cache.entries[i];
      if (entry.state != kVrootFilling && entry.used < oldest) {
        oldest = entry.used;
        victim = i;
        if (!oldest) break;
      }
    }
    if (victim == UINT32_MAX) {
      ++cache.stats.waits;
      ops.sleep(&cache);
      continue;
    }
    VrootCacheEntry &entry = cache.entries[victim];
    if (entry.state == kVrootValid) {
      entry.table->where[entry.page] = 0;
      ++cache.stats.evictions;
    }
    entry.table = &table;
    entry.page = page;
    entry.used = 0;
    entry.state = kVrootFilling;
    table.where[page] = victim + 1;
    ++cache.stats.misses;
    ops.unlock();

    uint8_t *data = cache.pages + uint64_t(victim) * 4096;
    const uint64_t left = table.tableBytes - page * 4096;
    const size_t bytes = left < 4096 ? static_cast<size_t>(left) : 4096;
    uint8_t digest[32];
    const bool read = ops.readPage(table, page, data);
    const bool ok = read && ops.sha256(data, bytes, digest) && vrootSame(digest, table.pageHashes + page * 32, 32);

    ops.lock();
    if (read) ++cache.stats.reads;
    if (ok) {
      entry.state = kVrootValid;
      entry.used = ++cache.clock;
      memcpy(hash, data + at, 32);
    } else {
      table.where[page] = 0;
      entry.table = nullptr;
      entry.used = 0;
      entry.state = kVrootEmpty;
      ++cache.stats.failures;
    }
    ops.wakeup(&entry);
    ops.wakeup(&cache);
    ops.unlock();
    return ok;
  }
}

template <class Ops>
static void vrootTableDrop(VrootTableCache &cache, Ops &ops, const VrootTable &table)
{
  ops.lock();
  for (uint32_t i = 0; i < cache.count; ++i) {
    VrootCacheEntry &entry = cache.entries[i];
    while (entry.table == &table && entry.state == kVrootFilling) ops.sleep(&entry);
    if (entry.table == &table) {
      table.where[entry.page] = 0;
      entry.table = nullptr;
      entry.used = 0;
      entry.state = kVrootEmpty;
    }
  }
  ops.wakeup(&cache);
  ops.unlock();
}

#ifdef VERIFIED_ROOT_H
template <class Ops>
static int vrootVerifyBlock(VrootTableCache &cache, Ops &ops, const VrootTable &table, const struct vr_view &view,
                            uint64_t index, const void *data, size_t length, const struct vr_crypto *crypto)
{
  uint8_t entry[32];
  if (view.hashes || index >= view.block_count) return VR_BLOCK;
  if (!vrootTableEntry(cache, ops, table, index, entry)) return VR_HASH_TABLE;
  struct vr_view one = view;
  one.hashes = entry;
  one.image_bytes = view.image_bytes - index * VR_BLOCK_BYTES;
  one.block_count = 1;
  return vr_verify_block(&one, 0, data, length, crypto);
}
#endif
