#include "rs_skeleton_shim.h"

#include <cstdio>

int main() {
  using grc::rs::SkeletonShim;
  SkeletonShim shim;
  std::string why;
  if (!shim.validate("", "x11", &why) || !shim.validate("off", "headless", &why) ||
      shim.validate("on", "headless", &why) || shim.validate("synthesize", "x11", &why) ||
      why != "skeleton-shim-not-headless" || !shim.validate("synthesize", "headless", &why))
    return 1;
  if (shim.armed() || shim.on_create(0) || shim.on_create(22) != 22) return 2;
  shim.configure(true);
  auto live = shim.on_create(0);
  if (live >> 32 != SkeletonShim::kTag || !(live & SkeletonShim::kIndexBase) ||
      shim.on_create(77) != 77 || shim.synthesized() != 1)
    return 3;
  shim.configure(false);
  if (shim.on_create(0) || shim.synthesized()) return 4;
  shim.configure(true);
  if (shim.on_create(0) <= live) return 5;
  std::puts("skeleton shim passed");
}
