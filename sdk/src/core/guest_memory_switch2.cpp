// Switch 2 back end of guest_memory_switch.h: a flat block, no aliases, no fault handling.
// Protections are only recorded: a real read-only page would end the program on write.
#if defined(__SWITCH__)
#include "guest_memory_switch.h"
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <mutex>
#include <vector>

namespace {
constexpr size_t kPage = 0x1000;
constexpr size_t kBlock = 0xC0000000ull;  // 3 GiB
struct View { uint8_t* base; size_t offset, length; };
std::mutex g_mutex;
uint8_t* g_base;
size_t g_size, g_committed;
std::vector<View> g_views;
std::vector<uint8_t> g_used, g_access;  // one byte per page of the block

// Mapping offset to block offset: physical memory (4 GiB up) lives at 0xA0000000.
size_t Flat(size_t off) { return off >= 0x100000000ull ? off - 0x100000000ull + 0xA0000000ull : off; }

bool Offset(uint64_t addr, size_t* out) {
  for (const View& v : g_views) {
    const uint64_t lo = reinterpret_cast<uint64_t>(v.base);
    if (addr >= lo && addr < lo + v.length) { *out = v.offset + (addr - lo); return true; }
  }
  return false;
}
bool Pages(size_t offset, size_t length, size_t* first, size_t* end) {
  const size_t f = Flat(offset);
  if (!g_base || !length || f + length > kBlock) return false;
  *first = f / kPage;
  *end = (f + length + kPage - 1) / kPage;
  return true;
}
}  // namespace

extern "C" {
uint8_t* RexGmInit(size_t size) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_base) return g_base;
  g_base = static_cast<uint8_t*>(memalign(kPage, kBlock));  // above 64 KiB alignment it fails
  if (!g_base) return nullptr;
  g_size = size;  // logical window size; only the first 3 GiB have storage
  g_used.assign(kBlock / kPage, 0);
  g_access.assign(kBlock / kPage, REX_GM_NONE);
  return g_base;
}
void RexGmShutdown(void) {
  std::lock_guard<std::mutex> lock(g_mutex);
  free(g_base);
  g_base = nullptr;
  g_size = g_committed = 0;
  g_views.clear();
}
uint8_t* RexGmBase(void) { return g_base; }
size_t RexGmSize(void) { return g_size; }
bool RexGmWindowToOffset(uint64_t address, size_t* out) {
  std::lock_guard<std::mutex> lock(g_mutex);
  size_t off;
  if (!Offset(address, &off)) return false;
  if (out) *out = off;
  return true;
}
bool RexGmAddView(uint8_t* base, size_t offset, size_t length) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_views.push_back({base, offset, length});
  return true;
}
bool RexGmCommit(size_t offset, size_t length, RexGmAccess access) {
  std::lock_guard<std::mutex> lock(g_mutex);
  size_t p, end;
  if (!Pages(offset, length, &p, &end)) return false;
  for (; p < end; ++p) {
    if (!g_used[p]) {
      memset(g_base + p * kPage, 0, kPage);
      g_used[p] = 1;
      g_committed += kPage;
    }
    g_access[p] = access;
  }
  return true;
}
bool RexGmDecommit(size_t offset, size_t length) {
  std::lock_guard<std::mutex> lock(g_mutex);
  size_t p, end;
  if (!Pages(offset, length, &p, &end)) return false;
  for (; p < end; ++p) {
    if (g_used[p]) g_committed -= kPage;
    g_used[p] = 0;
    g_access[p] = REX_GM_NONE;
  }
  return true;
}
bool RexGmFaultIn(uint64_t) { return false; }
bool RexGmProtect(uint8_t* address, size_t length, RexGmAccess access, RexGmAccess* old) {
  std::lock_guard<std::mutex> lock(g_mutex);
  size_t off, p, end;
  if (!Offset(reinterpret_cast<uint64_t>(address), &off) || !Pages(off, length, &p, &end))
    return false;
  if (old) *old = static_cast<RexGmAccess>(g_access[p]);
  for (; p < end; ++p) g_access[p] = access;
  return true;
}
bool RexGmQueryProtect(uint8_t* address, size_t* length, RexGmAccess* out) {
  std::lock_guard<std::mutex> lock(g_mutex);
  size_t off, p, end;
  if (!Offset(reinterpret_cast<uint64_t>(address), &off) || !Pages(off, 1, &p, &end)) return false;
  const uint8_t a = g_access[p];
  size_t n = p;
  while (n < g_access.size() && g_access[n] == a) ++n;
  *length = (n - p) * kPage;
  *out = static_cast<RexGmAccess>(a);
  return true;
}
void* RexGmShadowFor(uint64_t address) {
  std::lock_guard<std::mutex> lock(g_mutex);
  size_t off;
  return Offset(address, &off) && Flat(off) < kBlock ? g_base + Flat(off) : nullptr;
}
size_t RexGmCommittedBytes(void) { return g_committed; }
size_t RexGmChunkCount(void) { return g_base ? 1 : 0; }
size_t RexGmMappedBytes(void) { return g_base ? kBlock : 0; }
int RexGmProtectionMode(void) { return 0; }
uint32_t RexGmLastResult(void) { return g_base ? 0 : REX_GM_ERR_NOMEM; }
}  // extern "C"
#endif
