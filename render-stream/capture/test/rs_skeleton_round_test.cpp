#include "rs_skeleton_points.h"

#include <cstdio>
#include <random>

using namespace grc::rs::skeleton;

namespace {
int failures = 0;
void check(bool ok, const char *message) {
  if (!ok) {
    ++failures;
    std::fprintf(stderr, "FAIL %s\n", message);
  }
}
const Transform identity(1, 0, 0, 1, 0, 0);
const Grids coarse{64, 16384};

Grids measure(Grids requested, double width, double centre, Transform base, Transform item,
              Transform canvas, Transform draw, bool exact = false) {
  const Box points{{centre-width/2, -width/2}, {centre+width/2, width/2}};
  Bounds bounds;
  bounds.include(points, base, item, canvas, draw);
  Grids grids;
  std::mt19937 rng(42);
  std::uniform_real_distribution<float> dist(-1, 1);
  double worst = 0;
  for (int i = 0; i < 500; ++i) {
    std::vector<float> pose{1,0,0,1,0,0,dist(rng),dist(rng),dist(rng),dist(rng),
                            10*dist(rng),10*dist(rng)};
    std::vector<float> rounded;
    grids = bounds.round_pose(requested, pose, &rounded);
    std::vector<float> repeat;
    bounds.round_pose(requested, pose, &repeat);
    check(!std::memcmp(repeat.data(), rounded.data(), 12 * sizeof(float)), "repeatable");
    if (exact) {
      check(!grids.turn && pose == rounded, "exact fallback");
      continue;
    }
    const auto bend = [&](const float *bones) {
      return canvas * item * draw * item.inverse() * base * Transform(bones) * base.inverse() * item;
    };
    const auto a = bend(pose.data() + 6);
    const auto b = bend(rounded.data() + 6);
    for (int j = 0; j < 50; ++j) {
      const Point p{centre + width/2*dist(rng), width/2*dist(rng)};
      const auto q = a.apply(p), r = b.apply(p);
      worst = std::max(worst, std::hypot(q.x - r.x, q.y - r.y));
    }
  }
  std::printf("width %.0f centre %.0f grids %d,%d worst %.8f px\n",
              width, centre, grids.position, grids.turn, worst);
  check(worst <= 0.125, "1/8 pixel error bound");
  return grids;
}

void check_float_storage(Grids requested) {
  std::mt19937 rng(1742);
  std::uniform_real_distribution<float> variation(-0.25f, 0.25f);
  for (double centre : {16790., 20000.}) {
    const Box box{{centre - 50, -50}, {centre + 50, 50}};
    for (double scale : {1., 64., 200.}) {
      Bounds bounds;
      bounds.include(box, identity, identity, Transform(scale,0,0,scale,0,0), identity);
      double worst = 0;
      int exact = 0;
      for (int i = 0; i < 500; ++i) {
        const float a = 1 + variation(rng), b = variation(rng);
        const std::vector<float> pose{1,0,0,1,0,0, a,b,variation(rng),1 + variation(rng),
                                      static_cast<float>(-a * centre), static_cast<float>(-b * centre)};
        std::vector<float> stored;
        if (!bounds.round_pose(requested, pose, &stored).turn) ++exact;
        const Transform before(pose.data() + 6), after(stored.data() + 6);
        for (double x : {box.lo.x, box.hi.x}) {
          for (double y : {box.lo.y, box.hi.y}) {
            const auto q = before.apply({x,y}), r = after.apply({x,y});
            worst = std::max(worst, scale * std::hypot(q.x - r.x, q.y - r.y));
          }
        }
      }
      std::printf("cancelling centre %.0f stretch %.0f exact %d/500 worst %.8f px\n",
                  centre, scale, exact, worst);
      check(worst <= 0.125, "stored floats preserve 1/8 pixel bound");
      if (scale == 1) check(exact == 0, "ordinary stretch still rounds");
    }
  }

  Bounds bounds;
  bounds.include({{19950,-50}, {20050,50}}, identity, identity, Transform(200,0,0,200,0,0),
                 identity);
  const std::vector<float> pose{1,0,0,1,0,0, 1,0,0,1,0.007f,0,
                                1 + 0x1p-22f,0,0,1,-20000,0};
  std::vector<float> stored;
  check(!bounds.round_pose(requested, pose, &stored).turn && stored == pose,
        "one unrepresentable offset keeps every bone exact");
}
}  // namespace

int main() {
  Grids g;
  check(parse(nullptr, &g) && g.position == 16 && g.turn == 4096, "unset uses default grids");
  check(parse("off", &g) && !g.position && !g.turn, "off uses exact poses");
  check(parse("64,16384", &g) && g.position == 64 && g.turn == 16384 &&
        parse("4096,1048576", &g), "valid grids");
  check(!parse("", &g), "empty value refused");
  for (auto text : {"1", "1,0", "-1,1", "3,2", "2,5", "8192,1", "1,2097152", "2,1,"})
    check(!parse(text, &g), "invalid grid");
  const Transform ten(10,0,0,10,0,0), singular(1,0,2,0,0,0), huge(500,0,0,500,0,0);
  for (Grids requested : {Grids{16, 4096}, coarse}) {
    std::printf("requested grids %d,%d\n", requested.position, requested.turn);
    check_float_storage(requested);
    const auto a = measure(requested, 100, 0, identity, identity, identity, identity);
    const auto b = measure(requested, 100, 16000, identity, identity, identity, identity);
    check(a.position == requested.position && a.turn == requested.turn &&
          a.position == b.position && a.turn == b.turn, "translation leaves grids unchanged");
    const auto c = measure(requested, 20000, 0, identity, identity, identity, identity);
    check(c.turn > a.turn, "large mesh");
    const auto d = measure(requested, 100, 0, ten, ten, ten, identity);
    check(d.turn > a.turn && d.position > a.position, "base and canvas stretch");
    measure(requested, 100, 0, identity, identity, huge, identity, true);
    measure(requested, 100, 0, singular, identity, identity, identity, true);
    measure(requested, 100, 0, identity, singular, identity, identity, true);
  }
  Bounds command;
  Box box{{0,0},{100,100}};
  command.include(box, identity, identity, identity, Transform(32,0,0,32,0,0));
  std::vector<float> pose{1,0,0,1,0,0,1,0,0,1,0.007f,0};
  std::vector<float> rounded;
  check(command.round_pose(coarse, pose, &rounded).position > 64 &&
        std::abs(rounded[10] - pose[10]) * 32 <= 0.125, "mesh command stretch");
  auto resting = pose;
  for (int i = 0; i < 50; ++i) {
    Bounds moved;
    moved.include(box, identity, identity, Transform(1,0,0,1,i,i), identity);
    std::vector<float> frame;
    moved.round_pose(coarse, pose, &frame);
    if (i == 0) resting = frame;
    check(!std::memcmp(frame.data(), resting.data(), frame.size()*4), "camera translation");
  }
  using namespace grc::rs;
  for (int width : {4,8}) {
    auto format = kArrayFlagUse2dVertices | kArrayFormatBones | kArrayFormatWeights;
    if (width == 8) format |= kArrayFlagUse8BoneWeights;
    std::vector<std::uint8_t> body(40 + 16 + 8 * width);
    const auto scan = [&] { return points(body.data(), body.size(), format, 2); };
    float far = 20000;
    std::memcpy(body.data()+48, &far, 4);
    check(scan().hi.x == far, "current point outside stored box");
    std::uint16_t weights[] = {65535,4,0,0};
    const auto put = [&] { std::memcpy(body.data()+56+2*width, weights, sizeof(weights)); };
    put();
    check(scan().known, "weight tolerance");
    weights[1] = 5;
    put();
    Bounds heavy;
    heavy.include(scan(), identity, identity, identity, identity);
    std::vector<float> unchanged;
    check(!heavy.round_pose(coarse, pose, &unchanged).turn && unchanged == pose, "weights exceed one");
  }
  return failures != 0;
}
