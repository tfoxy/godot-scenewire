// Engine lookups by name happen once per method and class tag, and again only after the epoch moves.
// With `bench [name_ns]` it times resolve_node against re-resolving every name, interleaved.
#include <chrono>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "abi.h"
#include "iface.h"
#include "rs_mirror.h"
#include "rs_tweens_host.h"

namespace {
using namespace grc;
int g_failed = 0, g_checks = 0;
void check(bool ok, const char *what) {
  ++g_checks;
  if (!ok) { ++g_failed; std::printf("FAIL: %s\n", what); }
}

int g_bind_lookups = 0, g_tag_lookups = 0, g_singletons = 0, g_generation = 0, g_stale = 0;
bool g_skew_missing = false;
std::map<std::string, int> g_binds;  // the address of the value is the bind, as ClassDB's node is
std::map<std::string, int> g_tags;
int g_node;

const char *text(GDExtensionConstStringNamePtr p) { return *static_cast<const char *const *>(p); }

GDExtensionInterfaceFunctionPtr proc(const char *name) {
  using F = GDExtensionInterfaceFunctionPtr;
  if (!std::strcmp(name, "string_name_new_with_latin1_chars")) {
    return reinterpret_cast<F>(+[](GDExtensionUninitializedStringNamePtr out, const char *s,
                                  GDExtensionBool) { *static_cast<const char **>(out) = s; });
  }
  if (!std::strcmp(name, "variant_get_ptr_destructor")) {
    return reinterpret_cast<F>(+[](GDExtensionVariantType) -> GDExtensionPtrDestructor {
      return +[](GDExtensionTypePtr) {};
    });
  }
  if (!std::strcmp(name, "global_get_singleton")) {
    return reinterpret_cast<F>(+[](GDExtensionConstStringNamePtr) -> GDExtensionObjectPtr {
      ++g_singletons;
      return &g_node;
    });
  }
  if (!std::strcmp(name, "classdb_get_method_bind")) {
    return reinterpret_cast<F>(+[](GDExtensionConstStringNamePtr cls, GDExtensionConstStringNamePtr m,
                                  GDExtensionInt) -> GDExtensionMethodBindPtr {
      ++g_bind_lookups;
      if (g_skew_missing && !std::strcmp(text(m), "get_skew")) return nullptr;
      int &slot = g_binds[std::string(text(cls)) + "." + text(m)];
      slot = g_generation;
      return &slot;
    });
  }
  if (!std::strcmp(name, "classdb_get_class_tag")) {
    return reinterpret_cast<F>(+[](GDExtensionConstStringNamePtr cls) -> void * {
      ++g_tag_lookups;
      return &g_tags[text(cls)];
    });
  }
  if (!std::strcmp(name, "object_cast_to")) {
    return reinterpret_cast<F>(+[](GDExtensionConstObjectPtr o, void *tag) -> GDExtensionObjectPtr {
      static int *control = &g_tags["Control"];
      return tag == control ? nullptr : const_cast<GDExtensionObjectPtr>(o);
    });
  }
  if (!std::strcmp(name, "object_get_instance_from_id")) {
    return reinterpret_cast<F>(+[](GDObjectInstanceID) -> GDExtensionObjectPtr { return &g_node; });
  }
  if (!std::strcmp(name, "object_method_bind_ptrcall")) {
    return reinterpret_cast<F>(+[](GDExtensionMethodBindPtr bind, GDExtensionObjectPtr,
                                  const GDExtensionConstTypePtr *, GDExtensionTypePtr out) {
      static int *item = &g_binds["CanvasItem.get_canvas_item"];
      static int *top = &g_binds["CanvasItem.is_set_as_top_level"];
      static int *ticks = &g_binds["Time.get_ticks_usec"];
      if (*static_cast<const int *>(bind) != g_generation) ++g_stale;
      if (bind == item) *static_cast<std::uint64_t *>(out) = 100;
      if (bind == top) *static_cast<bool *>(out) = true;
      if (bind == ticks) *static_cast<std::int64_t *>(out) = 77;
    });
  }
  return nullptr;
}

double median(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
}
}  // namespace

int main(int argc, char **argv) {
  iface_load(proc, nullptr);
  auto &mirror = rs::mirror_instance();
  mirror.reset();
  mirror.set_root(1, 2, rs2::kIdentityXform);
  mirror.canvas_item_create(100, 1);
  mirror.set_parent(100, 2, 1);
  mirror.snapshot(1, 1);
  rs::tweens::Pose pose;
  if (argc > 1 && !std::strcmp(argv[1], "bench")) {
    std::vector<double> cached, named;
    for (int round = 0; round < 41; ++round) {
      for (bool by_name : {false, true}) {
        const auto t = std::chrono::steady_clock::now();
        for (int i = 0; i < 5000; ++i) {
          if (by_name) forget_engine_lookups();
          rs::tweens::resolve_node(42, &pose);
        }
        const double ns = std::chrono::duration<double, std::nano>(
            std::chrono::steady_clock::now() - t).count() / 5000;
        (by_name ? named : cached).push_back(ns);
      }
    }
    std::printf("resolve_node: by name %.0f ns, cached %.0f ns\n", median(named), median(cached));
    return 0;
  }

  check(rs::tweens::resolve_node(42, &pose).empty() && pose.item == 1, "node resolves");
  check(rs::tweens::ticks_usec() == 77, "time read");
  const int binds = g_bind_lookups, tags = g_tag_lookups, singles = g_singletons;
  check(binds == 9 && tags == 3 && singles == 1, "one lookup per method, class and singleton");
  for (int i = 0; i < 100; ++i) {
    rs::tweens::resolve_node(42, &pose);
    rs::tweens::ticks_usec();
  }
  check(g_bind_lookups == binds && g_tag_lookups == tags && g_singletons == singles,
        "no lookup by name afterwards");

  ++g_generation;
  forget_engine_lookups();  // what root finalization does
  g_stale = 0;
  check(rs::tweens::resolve_node(42, &pose).empty() && g_stale == 0 && g_bind_lookups > binds,
        "an advanced epoch resolves again");
  ++g_generation;
  iface_load(proc, nullptr);
  check(rs::tweens::resolve_node(42, &pose).empty() && g_stale == 0, "iface_load resolves again");

  forget_engine_lookups();
  g_skew_missing = true;
  check(rs::tweens::resolve_node(42, &pose) == "unsupported-node", "missing getter refused");
  g_skew_missing = false;
  check(rs::tweens::resolve_node(42, &pose).empty(), "a miss is not kept");
  std::printf("rs_engine_lookup_test: %d checks, %d failed\n", g_checks, g_failed);
  return g_failed != 0;
}
