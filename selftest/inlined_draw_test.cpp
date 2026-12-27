// InlinedDrawTest ([Tests] InlinedDrawTest = true, docs/internals.md "The graphics wing (draws)"): draws that
// 2.51 inlined into their callers, one vertex shader per kind of call. Each must be reported with its kind and counts:
//   484d842a, the mip generator's full-screen triangle - DrawInstanced(3, 1);
//   1e7506a4, a single mesh (DrawSingle) - DrawIndexedInstanced;
//   71c43067, terrain auto-spawn meshes - ExecuteIndirect; also redrawn by a wireframe companion, kRequests times;
//   71202c1d, the distant lights - ExecuteIndirect.
// PASS once all four were reported and the companion drew exactly as often as asked. A shader the scene does not draw
// leaves it waiting: stand outdoors with ground vegetation near and the city in view. On screen: a flash of wireframe
// vegetation.

#include <atomic>
#include <cstddef>
#include <cstdio>

#include "hash_literal.hpp"
#include "selftest.hpp"

namespace selftest::inlined_draw_test {
namespace {

constexpr uint32_t kInterval = 3000, kRequests = 600;

struct Case {
  const char* name;
  const char* vs;
  uint32_t kind;
  std::atomic<uint64_t> ok{0}, bad{0};
};
Case g_cases[] = {
    {"mips 484d842a", "484d842a684e9580db56feafb5d79e72", RG_DRAW_INSTANCED},
    {"single mesh 1e7506a4", "1e7506a4882fef7db1a112f2f54b1ccd", RG_DRAW_INDEXED},
    {"auto-spawn 71c43067", "71c43067a2e428eec5f83a946daf4128", RG_DRAW_INDEXED_INDIRECT},
    {"distant lights 71202c1d", "71202c1d4f37a1ef706da79f5ac1a264", RG_DRAW_INDEXED_INDIRECT},
};
const rg_host* g_host = nullptr;
rg_handle g_comp = 0;
std::atomic<uint32_t> g_asked{0}, g_accepted{0};
std::atomic<bool> g_done{false};

void report() {
  bool seen = true, bad = false;
  char line[600];
  int at = std::snprintf(line, sizeof line, "inlined draw test:");
  for (const Case& c : g_cases) {
    const uint64_t ok = c.ok.load(), wrong = c.bad.load();
    seen = seen && ok;
    bad = bad || wrong;
    at += std::snprintf(line + at, sizeof line - at, " %s %llu (wrong %llu),", c.name,
                        static_cast<unsigned long long>(ok), static_cast<unsigned long long>(wrong));
  }
  rg_patch_stats st{};
  g_host->draw_companion_stats(g_comp, &st);
  const uint32_t accepted = g_accepted.load();
  const bool asked = g_asked.load() >= kRequests;
  if (asked) bad = bad || accepted != kRequests || st.swaps != accepted;
  const bool done = seen && asked;
  std::snprintf(line + at, sizeof line - at, " companion draws %llu of %u requested -> %s",
                static_cast<unsigned long long>(st.swaps), accepted, bad ? "FAIL" : done ? "PASS" : "waiting");
  if (bad || done) g_done.store(true);
  g_host->log(bad ? RG_LOG_ERROR : RG_LOG_INFO, line);
}

void on_draw(void* user, const rg_draw_info* d) {
  Case& c = *static_cast<Case*>(user);
  const bool counts = c.kind == RG_DRAW_INSTANCED ? d->count == 3 && d->instances == 1
                      : c.kind == RG_DRAW_INDEXED ? d->count != 0 && d->count % 3 == 0 && d->instances == 1
                                                  : d->count == 0;
  const bool ok = d->kind == c.kind && !(d->flags & RG_DRAW_SYSTEM) && counts;
  const uint64_t n = (ok ? c.ok : c.bad).fetch_add(1) + 1;
  if (&c == &g_cases[2] && g_asked.load() < kRequests && g_asked.fetch_add(1) < kRequests &&
      g_host->draw_companion_request(g_comp))
    g_accepted.fetch_add(1);
  if (&c == &g_cases[0] && n % kInterval == 0 && !g_done.load()) report();
}

}  // namespace

void register_with(const rg_host* host, bool on) {
  if (!on) return;
  g_host = host;
  if (host->struct_size < offsetof(rg_host, pass_after_draw) + sizeof(void*)) {
    host->log(RG_LOG_ERROR, "inlined draw test: the host is older than the draw wing - not run");
    return;
  }
  bool ok = true;
  for (Case& c : g_cases)
    ok = host->draw_subscribe(c.name, RG_STAGE_VS, hash_literal::hash_from_hex(c.vs).data(), &on_draw, &c) > 0 && ok;
  rg_pso_state wire{};
  wire.struct_size = sizeof wire;
  wire.set = RG_PSO_FILL;
  wire.fill_mode = 2;  // D3D12_FILL_MODE_WIREFRAME
  g_comp = host->draw_companion_register("selftest: auto-spawn VS 71c43067, wireframe", RG_STAGE_VS,
                                         hash_literal::hash_from_hex(g_cases[2].vs).data(), {nullptr, 0}, &wire);
  ok = ok && g_comp > 0;
  host->log(ok ? RG_LOG_INFO : RG_LOG_ERROR,
            ok ? "inlined draw test: registered" : "inlined draw test: registration FAILED");
}

}  // namespace selftest::inlined_draw_test
