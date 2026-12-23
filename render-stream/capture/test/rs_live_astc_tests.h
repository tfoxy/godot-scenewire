// Direct ASTC delivery through the mirror, the hold-back, the hint table and the hub, wired as the
// frame callback wires them, with the encoder replaced by a job list the tests finish by hand.
// Included by rs_live_test.cpp after its helpers, so both formation modes run it.
#ifndef GRC_RS_LIVE_ASTC_TESTS_H
#define GRC_RS_LIVE_ASTC_TESTS_H

namespace {

const std::string kAstcParams = "astcenc-5.3.0/4x4/ldr-linear/fastest";
const char *const kAstcOffer = "block,astc,decoded";
const std::string kReducedParams = kAstcParams + "/max4096";
// A viewer that uploads textures up to 4096, and one up to 8192.
const char *const kSmallOffer = "block,astc,astcmax4096,decoded";
const char *const kLargeOffer = "block,astc,astcmax8192,decoded";
using grc::rs::GeneratedKind;

struct AstcRig {
  using JobPtr = grc::rs::BasisJobPtr;

  // `mode`: astc or passthrough. `can_prepare`: a job may produce a variant.
  explicit AstcRig(const std::string &mode = "astc", bool can_prepare = true,
                   std::uint64_t inline_max = 0) {
    using namespace grc::rs;
    DeliveryPolicy policy;
    policy.mode = mode;
    texture_delivery_set_policy(policy);
    const bool astc = mode == "astc";
    BasisConfig config;
    config.codec = GeneratedCodec::Astc;
    config.min_px = 64;
    config.encode_workers = 1;
    texture_delivery_set_basis(astc, config);
    mirror.set_root(100, 200, kIdentityXform);
    mirror.set_hint_watch(true);
    mirror.set_inline_max(inline_max);
    if (inline_max != 0) {
      tmpl.resources.delivery = Delivery::Mixed;
      tmpl.resources.inline_max_bytes = inline_max;
    }
    tmpl.resources.texture_delivery = declare_texture_delivery(policy);
    hub = std::make_unique<Hub>(&transport, LiveConfig{}, tmpl);
    if (astc) {
      mirror.set_basis_submit([this](const JobPtr &job) {
        if (!pool_running || jobs.size() >= pool_limit) return false;
        jobs.push_back(job);
        return true;
      }, true, can_prepare, [this] { return pool_running; });
      hub->set_basis_demand_observer([this](BasisDemand demand) { mirror.update_live_basis_demand(demand); });
    }
  }
  ~AstcRig() {
    grc::rs::texture_delivery_set_basis(false, grc::rs::BasisConfig());
    grc::rs::texture_delivery_set_policy(grc::rs::DeliveryPolicy());
  }

  // An RGBA8 image whose content is `digit`. A block format adds the source's own block body.
  static grc::rs::PayloadCopy copy_of(char digit, int size = 16, const char *block = nullptr) {
    grc::rs::PayloadCopy copy;
    copy.status = "ok";
    copy.format = 5;
    copy.width = copy.height = size;
    copy.payload_bytes = 32;
    copy.hash = std::string(64, digit);
    if (block != nullptr) {
      copy.block_hash = std::string(63, digit) + "b";
      copy.block_format = block;
      copy.block_payload_bytes = 16;
      copy.block_bytes = std::make_shared<const grc::rs::PayloadBytes>(16, 0);
    }
    return copy;
  }
  // One over the 4096 limit and under the 8192 one.
  static grc::rs::PayloadCopy wide(char digit, const char *block = nullptr, int width = 5380, int height = 1320) {
    auto copy = copy_of(digit, 16, block);
    copy.width = width;
    copy.height = height;
    return copy;
  }
  static grc::rs::PayloadPtr body() { return std::make_shared<const grc::rs::PayloadBytes>(32, 0); }
  void draw(std::uint64_t rid) {
    mirror.canvas_item_create(300 + rid, 1);
    mirror.set_parent(300 + rid, 200, 1);
    mirror.add_texture_rect(300 + rid, {0, 0, 16, 16}, rid, false, {1, 1, 1, 1}, false, 1);
  }
  void add(std::uint64_t rid, const grc::rs::PayloadCopy &copy) {
    mirror.texture_2d_create(rid, copy, body(), 1);
    draw(rid);
  }
  // An image the warm pass prepared, hinted before the scene names it.
  void warm(std::uint64_t rid, const grc::rs::PayloadCopy &copy) {
    std::vector<std::pair<std::string, grc::rs::PayloadPtr>> bodies;
    const auto entry = grc::rs::Mirror::ok_image_entry(copy, &bodies);
    grc::rs::hints::Source source;
    source.rid = rid;
    source.origin = source.hint.cause = grc::rs2::HintCause::Warm;
    source.hint.hash = entry.hash;
    source.hint.format = entry.format;
    source.hint.width = entry.width;
    source.hint.height = entry.height;
    source.hint.payload_bytes = entry.payload_bytes;
    source.hint.variants = entry.variants;
    source.body = body();
    source.variant_bodies = std::move(bodies);
    source.hold = mirror.hint_hold(copy);
    const auto held = source.hold;
    if (table.add(std::move(source)) && held) mirror.add_warm_image(copy, body());
  }
  void unwarm(char digit) {
    check(table.remove(std::string(64, digit)), "the hint leaves");
    mirror.forget_warm_image(std::string(64, digit));
  }
  // The scene names it: the capture adopts the prepared copy.
  void adopt(std::uint64_t rid, const grc::rs::PayloadCopy &copy) {
    mirror.texture_adopt(rid, copy, body(), grc::rs2::AdoptedContent::Current, 1);
    draw(rid);
  }
  // The decode stays on a worker until the caller finishes it.
  std::shared_ptr<grc::rs::TextureJob> add_async(std::uint64_t rid, int size = 16) {
    return add_async(rid, copy_of('0', size));
  }
  std::shared_ptr<grc::rs::TextureJob> add_async(std::uint64_t rid, grc::rs::PayloadCopy predicted) {
    predicted.hash.clear();
    auto job = std::make_shared<grc::rs::TextureJob>(predicted);
    mirror.texture_2d_create(rid, predicted, nullptr, 1, job);
    draw(rid);
    return job;
  }
  static void finish_copy(const std::shared_ptr<grc::rs::TextureJob> &job, const grc::rs::PayloadCopy &copy) {
    job->finish(copy, body());
  }

  void join(std::uint32_t id, const char *encodings, const char *gpu, const char *kind = "gsw-canvas") {
    hub->on_event(opened_with(id, kSubprotocolV24), 1);
    hub->on_event(text(id, basis_hello(encodings, gpu, kind)), 1);
    check(hub->open_connections() != 0, "the viewer's hello is accepted");
  }
  void leave(std::uint32_t id) { hub->on_event(closed(id, 1000), 1); }

  // One frame callback, in the order of the capture's own. Acknowledges what it sent.
  void frame() {
    namespace hints = grc::rs::hints;
    ++n;
    if (mirror_serviced) mirror.service_basis(true, false);
    std::vector<grc::rs::Mirror::HintSource> sources;
    mirror.poll_hint_sources(&sources);
    for (auto &s : sources) {
      hints::Source source;
      source.rid = s.rid;
      source.hint.hash = s.entry.hash;
      source.hint.format = s.entry.format;
      source.hint.width = s.entry.width;
      source.hint.height = s.entry.height;
      source.hint.payload_bytes = s.entry.payload_bytes;
      source.hint.variants = s.entry.variants;
      source.body = s.body;
      source.variant_bodies = s.variant_bodies;
      source.hold = s.hold;
      source.version = s.entry.version;
      table.add(std::move(source));
    }
    for (const hints::Entry *entry : table.live()) {
      grc::rs::Mirror::HintSource now;
      if (mirror.hint_moved(entry->rid, entry->hint.hash, entry->version, entry->hold, &now)) {
        table.refresh(entry->hint.hash, now.entry.version, now.hold, now.entry.variants, now.variant_bodies);
      }
    }
    table.set_in_state([this](const std::string &hash) { return !hint_everything && in_state.count(hash) != 0; });
    table.walk();
    hub->set_hints(&table, hints::Sabotage::None);
    grc::rs::HeldSnapshot offered, ready;
    offered.snapshot = mirror.snapshot(n, n);
    offered.frame = n;
    offered.epoch = mirror.epoch();
    bool publish = false;
    std::string error;
    check(hold.offer(std::move(offered), n, false, &ready, &publish, &error), "the hold-back accepts a frame " + error);
    std::shared_ptr<const Captured> shared;
    if (publish) {
      shared = std::make_shared<const Captured>(std::move(ready.snapshot));
      in_state = shared->payloads;
      last = shared;
    }
    hub->on_frame_shared(n, n * 16000000, shared, mirror.epoch(), 1000);
    hub->sync();
    for (const auto &s : hub->summaries()) {
      if (s.sent != acked[s.connection]) {
        acked[s.connection] = s.sent;
        hub->on_event(text(s.connection, ack(s.stream_id, s.sent, "submitted")), n);
      }
    }
  }
  void frames(int count) { while (count-- > 0) frame(); }

  void finish(const JobPtr &job, char digit) {
    grc::rs::BasisJob::Outcome out;
    out.ok = true;
    const bool reduced = job->kind() == GeneratedKind::Reduced;
    out.hash = std::string(63, digit) + (reduced ? "c" : "a");
    out.params = reduced ? kReducedParams : kAstcParams;
    out.body = std::make_shared<const grc::rs::PayloadBytes>(32, 1);
    out.opacity.hash = std::string(63, digit) + (reduced ? "1" : "0");
    out.opacity.payload_bytes = 18;
    out.opacity.body = std::make_shared<const grc::rs::PayloadBytes>(18, 1);
    settle(job, std::move(out));
  }
  void fail(const JobPtr &job, bool miss = false) {
    grc::rs::BasisJob::Outcome out;
    out.lookup_miss = miss;
    if (!miss) out.error = "encoder";
    settle(job, std::move(out));
  }
  // The jobs made so far for one variant, finished ones included.
  std::vector<JobPtr> jobs_of(GeneratedKind kind) const {
    std::vector<JobPtr> out;
    for (const auto &job : jobs) if (job->kind() == kind) out.push_back(job);
    return out;
  }
  void settle(const JobPtr &job, grc::rs::BasisJob::Outcome out) {
    check(job->try_start(), "the encoder starts the job");
    job->finish(std::move(out));
  }

  // The uncoded transactions and the hints one viewer was sent.
  std::vector<std::vector<std::uint8_t>> transactions(std::uint32_t conn) const {
    std::vector<std::vector<std::uint8_t>> out;
    grc::rs13::Predictor predictor;
    for (const Sent &s : transport.sent) {
      if (s.kind != Sent::Binary || s.conn != conn || first_binary(conn) == &s || hint(s) ||
          resource(s)) continue;
      std::vector<std::uint8_t> plain;
      check(predictor.decode(s.bytes, &plain) == grc::rs13::Status::Ok, "decode the transaction");
      out.push_back(std::move(plain));
    }
    return out;
  }
  std::string session(std::uint32_t conn) const { return meta_at(first_binary(conn)->bytes, 8); }
  std::vector<std::vector<std::uint8_t>> resources(std::uint32_t conn) const {
    std::vector<std::vector<std::uint8_t>> out;
    for (const Sent &s : transport.sent) {
      if (s.kind == Sent::Binary && s.conn == conn && first_binary(conn) != &s && resource(s)) {
        out.push_back(s.bytes);
      }
    }
    return out;
  }
  std::vector<std::string> hints_of(std::uint32_t conn) const {
    std::vector<std::string> out;
    for (const Sent &s : transport.sent) {
      if (s.kind == Sent::Binary && s.conn == conn && first_binary(conn) != &s && hint(s)) {
        out.push_back(meta_at(s.bytes, 0));
      }
    }
    return out;
  }
  bool hinted(std::uint32_t conn, char digit) const {
    for (const auto &h : hints_of(conn)) if (has(h, "\"resource_hint\",\"hash\":\"" + std::string(64, digit))) return true;
    return false;
  }
  // The texture's row in each transaction that carries one.
  std::vector<std::string> rows(std::uint32_t conn, std::uint32_t id) const {
    std::vector<std::string> out;
    const auto start = [id](const char *origin) {
      return "{\"id\":" + std::to_string(id) + ",\"origin\":\"" + origin + "\",\"adopted_content\":";
    };
    const std::string stop = "\"canvas\":null}";
    for (const auto &tx : transactions(conn)) {
      const auto meta = meta_at(tx, 0);
      const auto a = std::min(meta.find(start("created")), meta.find(start("adopted")));
      if (a == std::string::npos) continue;
      const auto b = meta.find(stop, a);
      out.push_back(b == std::string::npos ? meta.substr(a) : meta.substr(a, b - a + stop.size()));
    }
    return out;
  }
  std::string row(std::uint32_t conn, std::uint32_t id) const {
    const auto all = rows(conn, id);
    return all.empty() ? std::string() : all.back();
  }
  const TextureEntry *entry(std::uint32_t id) const { return last ? last->state.textures.find(id) : nullptr; }
  bool pending(std::uint32_t id) const { return entry(id) != nullptr && entry(id)->pending_astc; }

  grc::rs::Mirror mirror;
  FakeTransport transport;
  Session tmpl = make_template();
  std::unique_ptr<Hub> hub;
  grc::rs::HoldBack hold;
  grc::rs::hints::Table table;
  grc::rs::PayloadMap in_state;
  std::shared_ptr<const Captured> last;
  std::vector<JobPtr> jobs;
  std::map<std::uint32_t, std::uint64_t> acked;
  bool pool_running = true;
  std::size_t pool_limit = 1000;
  bool mirror_serviced = true;
  bool hint_everything = false;  // hint a texture although the state names it
  std::uint64_t n = 0;

 private:
  static bool resource(const Sent &s) { return meta_at(s.bytes, 0).starts_with("{\"type\":\"resource\""); }
  static bool hint(const Sent &s) { return meta_at(s.bytes, 0).starts_with("{\"type\":\"resource_"); }
  const Sent *first_binary(std::uint32_t conn) const {
    for (const Sent &s : transport.sent) if (s.kind == Sent::Binary && s.conn == conn) return &s;
    return nullptr;
  }
};

// The id of the entry whose decoded hash is `digit`'s, or 0.
std::uint32_t wide_id(const AstcRig &rig, char digit) {
  for (const auto &entry : rig.last->state.textures) if (entry.hash == std::string(64, digit)) return entry.id;
  return 0;
}

const std::string kPending = "\"variants\":[],\"pending\":\"astc\"";

bool astc_row(const std::string &row, char digit) {
  return has(row, "{\"encoding\":\"astc\",\"hash\":\"" + std::string(63, digit) + "a\",\"payload_bytes\":32," +
                      "\"format\":\"ASTC_4x4\",\"params\":\"" + kAstcParams + "\",\"opacity\":{\"hash\":\"" +
                      std::string(63, digit) + "0\",\"payload_bytes\":18}}]") && !has(row, "pending");
}

void test_astc_demand() {
  using grc::rs::BasisDemand;
  const auto demand = [](const char *encodings, const char *gpu, const char *kind = "gsw-canvas") {
    return BasisDemand::from_hello(encodings, gpu, kind, "astc");
  };
  auto plain = AstcRig::copy_of('a');
  auto bc = AstcRig::copy_of('a', 16, "BPTC_RGBA");
  auto odd = AstcRig::copy_of('a', 15, "BPTC_RGBA");
  auto native = AstcRig::copy_of('a', 15, "ASTC_4x4");
  const auto both = demand(kAstcOffer, "s3tc,bptc,astc");
  check(both.wants(plain) && !both.wants(bc) && both.wants(odd) && !both.wants(native),
        "a viewer with BC and ASTC wants an encode only where it cannot upload the block");
  check(!demand(kAstcOffer, "bptc,astc", "native").wants(odd), "a native viewer uploads an unaligned block");
  check(demand(kAstcOffer, "bptc,astc", "web-export").wants(odd), "ASTC needs no BC retarget in a web export");
  check(demand("astc,block,decoded", "bptc,astc").wants(bc), "ASTC ahead of the block wins");
  check(demand("block,astc,uastc,decoded", "astc").wants(plain), "a later UASTC offer changes nothing");
  check(!demand("decoded,astc", "astc").any(), "decoded ahead of ASTC wants nothing");
  check(!demand(kAstcOffer, "bptc").any() && !demand("block,uastc,decoded", "astc").any(),
        "ASTC needs both lists");
  check(BasisDemand::from_hello("block,astc,uastc,decoded", "astc", "gsw-canvas").wants(plain),
        "a basis-uastc host skips the ASTC token");
}

void test_astc_cold_stream() {
  AstcRig rig;
  rig.join(1, kAstcOffer, "astc");
  rig.add(1, AstcRig::copy_of('1'));
  rig.add(2, AstcRig::copy_of('2', 4));
  rig.frame();
  check(has(rig.session(1), "\"texture_delivery\":{\"mode\":\"astc\",\"encoder\":\"astcenc-5.3.0\"}"),
        "the granted session declares the mode and the encoder");
  check(rig.jobs.size() == 1 && rig.rows(1, 1).size() == 1 && has(rig.row(1, 1), kPending),
        "the first full marks the eligible image pending");
  check(has(rig.row(1, 2), "\"variants\":[],\"canvas\""), "an image under the floor is never pending");
  rig.frames(3);
  check(rig.rows(1, 1).size() == 1, "an unfinished encode sends nothing and holds nothing");
  rig.finish(rig.jobs[0], '1');
  rig.frame();
  check(rig.rows(1, 1).size() == 2 && astc_row(rig.row(1, 1), '1') && has(rig.row(1, 1), "\"version\":1,"),
        "the variant arrives at the same version and clears pending");
  const auto stats = rig.mirror.live_basis_stats();
  check(stats.pending_published == 1 && stats.pending_settled == 1 && stats.pending_fallback == 0,
        "the settled image is counted once");
  rig.join(2, kAstcOffer, "astc");
  rig.frame();
  check(rig.rows(2, 1).size() == 1 && astc_row(rig.row(2, 1), '1') && rig.jobs.size() == 1,
        "a late joiner's first full has the finished variant");
}

void test_astc_inline_proofs() {
  AstcRig rig("astc", true, 18);
  grc::rs::PassthroughView view;
  std::shared_ptr<const Captured> previous;
  const auto frame = [&] {
    rig.frame();
    auto current = view.project(rig.last);
    const grc::rs2::InlinePolicy policy{18};
    const auto got = grc::rs::plan_v11_records(previous.get(), *current, policy);
    const auto want = grc::rs2::records_before(previous ? &previous->state : nullptr, current->state, policy);
    bool same = got.records.size() == want.size() &&
                got.inline_count == grc::rs2::inline_names(current->state, policy).size();
    for (std::size_t i = 0; same && i < want.size(); ++i) {
      same = got.records[i].hash == want[i].hash && got.records[i].payload_bytes == want[i].payload_bytes;
    }
    check(current->names_valid && (!previous || got.indexed) && same,
          "the indexed view without ASTC agrees with records_before on frame " + std::to_string(rig.n));
    previous = std::move(current);
  };
  rig.join(1, kAstcOffer, "astc");
  rig.join(2, kAstcOffer, "astc");
  rig.join(3, "block,decoded", "bptc");
  rig.add(1, AstcRig::copy_of('1'));
  rig.add(2, AstcRig::copy_of('2'));
  frame();
  const auto pending = rig.last;
  check(rig.jobs.size() == 2 && rig.resources(1).empty(), "no proof while the encodes are pending");
  for (const auto &job : rig.jobs) rig.finish(job, '1');  // identical generated bytes and proof
  frame();
  const std::string hash = std::string(63, '1') + "0";
  const auto proof = encode_resource({hash, std::vector<std::uint8_t>(18, 1)});
  const auto plan = grc::rs::plan_v11_records(pending.get(), *rig.last, {18});
  check(plan.indexed && plan.inline_count == 1 && plan.records.size() == 1 &&
            plan.records.front().hash == hash && rig.last->payloads.count(hash),
        "the indexed settlement carries one published proof for both textures");
  for (auto conn : {1u, 2u}) {
    const auto records = rig.resources(conn);
    check(records.size() == 1 && records.front() == proof && rig.rows(conn, 1).size() == 2 &&
              astc_row(rig.row(conn, 1), '1') && has(rig.row(conn, 1), "\"version\":1,"),
          "each viewer gets the same proof at equal-version settlement");
  }
  check(rig.resources(3).empty() && !has(rig.row(3, 1), hash) &&
            rig.hub->summaries().at(2).carried_size == 0,
        "an ungranted viewer neither names, carries nor counts the ASTC proof");
  rig.join(4, kAstcOffer, "astc");
  frame();
  const auto late = rig.resources(4);
  check(late.size() == 1 && late.front() == proof && astc_row(rig.row(4, 2), '1') &&
            rig.resources(1).size() == 1, "only the late joiner needs the proof again");
  check(sum_of(rig.hub->summaries(), &ConnectionSummary::shared_sends) > 0,
        "viewers in lockstep still share encodes");

  // The same proof becomes visible to the legacy viewer through a block variant. The
  // stripped entries must not count as shared owners when planning this transaction.
  auto block = AstcRig::copy_of('3', 16, "BPTC_RGBA");
  block.opacity_hash = hash;
  block.opacity_payload_bytes = 18;
  block.opacity_bytes = rig.last->payloads.find(hash)->second;
  rig.add(3, block);
  frame();
  check(rig.resources(3) == late && has(rig.row(3, 3), hash) && rig.resources(1).size() == 1,
        "only the viewer seeing the proof for the first time carries it with the block");
  for (auto conn : {1u, 2u, 4u}) rig.leave(conn);
  frame();
  rig.mirror.clear(303, rig.n);
  rig.mirror.free_rid(3, rig.n);
  frame();
  check(rig.last->names.count(hash) && previous != rig.last && previous->state.textures.find(3) == nullptr,
        "the source retains the ASTC proof after its viewers leave");
  frame();
  for (auto rid : {1u, 2u}) {
    rig.mirror.clear(300 + rid, rig.n);
    rig.mirror.free_rid(rid, rig.n);
    frame();
  }
  check(!rig.last->names.count(hash) && previous == rig.last, "dropping the last variant restores the source view");
}

// Every way an encode ends without a variant clears the key, once and for that content.
void test_astc_fallbacks() {
  const auto cleared = [](AstcRig &rig, const std::string &why) {
    rig.frame();
    const auto rows = rig.rows(1, 1);
    check(rows.size() == 2 && has(rows[0], kPending) && has(rows[1], "\"variants\":[],\"canvas\"") &&
              has(rows[1], "\"version\":1,"),
          why + " drops pending at the same version");
    const auto jobs = rig.jobs.size();
    rig.join(2, kAstcOffer, "astc");
    rig.frames(3);
    check(rig.rows(1, 1).size() == 2 && !has(rig.row(2, 1), "pending") && rig.jobs.size() == jobs,
          why + " is final for the content, also for a later viewer");
    check(rig.mirror.live_basis_stats().pending_fallback == 1, why + " counts as a fallback");
  };
  {
    AstcRig rig;
    rig.join(1, kAstcOffer, "astc");
    rig.add(1, AstcRig::copy_of('1'));
    rig.frame();
    grc::rs::BasisJob::Outcome failed;
    failed.error = "encoder";
    rig.settle(rig.jobs[0], failed);
    cleared(rig, "a failed encode");
  }
  {
    AstcRig rig;
    rig.join(1, kAstcOffer, "astc");
    rig.add(1, AstcRig::copy_of('1'));
    rig.frame();
    grc::rs::BasisJob::Outcome miss;
    miss.lookup_miss = true;
    rig.settle(rig.jobs[0], miss);
    cleared(rig, "a lookup miss");
  }
  {
    AstcRig rig;
    rig.pool_limit = 0;
    rig.join(1, kAstcOffer, "astc");
    rig.add(1, AstcRig::copy_of('1'));
    rig.frames(3);
    check(rig.jobs.empty() && rig.pending(1), "a full pool keeps the image queued and pending");
    rig.pool_running = false;
    cleared(rig, "a stopped pool");
  }
  {
    AstcRig rig("astc", false);
    rig.join(1, kAstcOffer, "astc");
    rig.add(1, AstcRig::copy_of('1'));
    const auto async = rig.add_async(2);
    AstcRig::finish_copy(async, AstcRig::copy_of('2'));
    rig.frames(2);
    check(!has(rig.row(1, 1), "pending") && !has(rig.row(1, 2), "pending") && !rig.row(1, 1).empty() &&
              rig.mirror.live_basis_stats().pending_published == 0,
          "a lookup without a cache never promises a variant");
  }
  {
    AstcRig rig;
    rig.join(1, kAstcOffer, "astc");
    rig.add(1, AstcRig::copy_of('1'));
    rig.frame();
    rig.mirror.set_basis_submit(nullptr);
    rig.frame();
    check(has(rig.rows(1, 1).front(), kPending) && !has(rig.row(1, 1), "pending") && rig.jobs[0]->done(),
          "the encoder's end clears what it leaves behind");
  }
}

void test_astc_demand_gone() {
  AstcRig rig;
  rig.pool_limit = 2;
  rig.join(1, kAstcOffer, "astc");
  // Granted, but it reads the decoded body first: it sees every key and wants nothing.
  rig.join(2, "decoded,astc", "astc");
  for (std::uint64_t rid = 1; rid <= 4; ++rid) rig.add(rid, AstcRig::copy_of(static_cast<char>('0' + rid)));
  rig.frame();
  check(rig.jobs.size() == 2 && rig.pending(1) && rig.pending(2) && rig.pending(3) && rig.pending(4),
        "running, queued and deferred images are all pending");
  check(rig.jobs[0]->try_start(), "one encode is running");
  rig.leave(1);
  rig.frame();
  check(rig.pending(1) && !rig.pending(2) && !rig.pending(3) && !rig.pending(4),
        "the last interested viewer's departure clears everything but the running encode");
  check(has(rig.row(2, 1), kPending) && !has(rig.row(2, 2), "pending") && !has(rig.row(2, 3), "pending") &&
            !has(rig.row(2, 4), "pending"),
        "the remaining viewer sees those keys go");
  grc::rs::BasisJob::Outcome failed;
  failed.error = "encoder";
  rig.jobs[0]->finish(failed);
  rig.frame();
  check(!rig.pending(1) && !has(rig.row(2, 1), "pending"), "the running encode clears its own key when it ends");
  rig.jobs.clear();
  rig.join(3, kAstcOffer, "astc");
  rig.frame();
  check(rig.jobs.size() == 2 && has(rig.row(3, 2), kPending) && has(rig.row(3, 3), kPending) &&
            has(rig.row(3, 4), kPending) && !has(rig.row(3, 1), "pending"),
        "a rejoin finds the abandoned work pending again in its first full");
}

void test_astc_mutations() {
  AstcRig rig;
  rig.join(1, kAstcOffer, "astc");
  for (std::uint64_t rid = 1; rid <= 7; ++rid) rig.add(rid, AstcRig::copy_of(static_cast<char>('0' + rid)));
  rig.frame();
  check(rig.jobs.size() >= 2 && rig.mirror.live_basis_stats().pending_published == 7, "seven images are pending");
  // 1: updated. 2: replaced by a new image. 3: replaced by a declined one. 4: freed. 5: freed while an item
  // names it. 6: its logical size changes. 7: replaced by nothing the capture knows.
  rig.mirror.texture_2d_update(1, AstcRig::copy_of('a'), AstcRig::body(), 0, 2);
  rig.mirror.texture_2d_create(21, AstcRig::copy_of('b'), AstcRig::body(), 2);
  rig.mirror.texture_replace(2, 21, 2);
  rig.mirror.texture_2d_create(31, AstcRig::copy_of('c', 4), AstcRig::body(), 2);
  rig.mirror.texture_replace(3, 31, 2);
  rig.mirror.clear(304, 2);
  rig.mirror.free_rid(4, 2);
  rig.mirror.free_rid(5, 2);
  rig.mirror.texture_set_size_override(6, 8, 8, 2);
  rig.mirror.texture_replace(7, 99, 2);
  rig.frame();
  check(has(rig.row(1, 1), "\"version\":2,") && !has(rig.row(1, 1), "pending"),
        "an update clears pending with its new version");
  check(has(rig.row(1, 2), "\"version\":2,\"hash\":\"" + std::string(64, 'b')) && has(rig.row(1, 2), kPending),
        "a replacement with an eligible image is pending for the new content");
  check(has(rig.row(1, 3), "\"version\":2,") && !has(rig.row(1, 3), "pending"),
        "a replacement with a declined image clears pending");
  check(rig.entry(4) == nullptr, "a freed image leaves with its key");
  check(has(rig.row(1, 5), "\"status\":\"freed\"") && !has(rig.row(1, 5), "pending"),
        "a tombstone has no pending key");
  check(has(rig.row(1, 6), "\"version\":2,") && has(rig.row(1, 6), "\"pending\":\"astc\",\"size_override\":[8,8]"),
        "a logical resize keeps the image pending at its new version");
  check(has(rig.row(1, 7), "\"status\":\"unsupported\"") && !has(rig.row(1, 7), "pending"),
        "a replacement by an unknown texture clears pending");
  // Finish everything, stale jobs included: nothing may stay pending.
  for (int round = 0; round < 8; ++round) {
    for (const auto &job : rig.jobs) {
      if (!job->done()) rig.finish(job, job->source_hash()[0]);
    }
    rig.frame();
  }
  bool any = false;
  for (const auto &entry : rig.last->state.textures) any = any || entry.pending_astc;
  const auto stats = rig.mirror.live_basis_stats();
  check(!any && astc_row(rig.row(1, 2), 'b') && astc_row(rig.row(1, 6).substr(0, rig.row(1, 6).find(",\"size_override\"")) , '6'),
        "both images still eligible settle");
  check(stats.pending_published == stats.pending_settled + stats.pending_fallback,
        "every published key is accounted for");
}

// The first transaction naming an image carries pending although its decode is on a worker.
void test_astc_worker_delay() {
  AstcRig rig;
  rig.join(1, kAstcOffer, "bptc,astc");
  const auto plain = rig.add_async(1);
  const auto block = rig.add_async(2);
  rig.frames(2);
  check(rig.transactions(1).empty() && rig.jobs.empty(), "nothing is published while the copies are on a worker");
  // Between the callback's service pass and its snapshot.
  rig.mirror.service_basis(true, false);
  rig.mirror_serviced = false;
  AstcRig::finish_copy(plain, AstcRig::copy_of('1'));
  AstcRig::finish_copy(block, AstcRig::copy_of('2', 16, "BPTC_RGBA"));
  rig.frame();
  check(rig.rows(1, 1).size() == 1 && has(rig.rows(1, 1)[0], kPending), "a copy settled after the service pass is pending");
  check(has(rig.rows(1, 2)[0], "\"encoding\":\"block\"") && !has(rig.rows(1, 2)[0], "pending"),
        "a block the viewer uploads is not pending");
  rig.mirror_serviced = true;
  rig.frame();
  check(rig.jobs.size() == 1 && rig.jobs[0]->source_hash() == std::string(64, '1') && rig.rows(1, 1).size() == 1 &&
            rig.rows(1, 2).size() == 1,
        "only the plain image is encoded, and its key did not flicker");
  rig.finish(rig.jobs[0], '1');
  rig.frame();
  check(astc_row(rig.row(1, 1), '1'), "the delayed image settles");

  // A held snapshot taken with the job unfinished is resolved after it: the resolve path adds the key.
  const auto late = rig.add_async(3);
  rig.mirror_serviced = false;
  rig.frame();
  const auto blocker = rig.add_async(4);
  AstcRig::finish_copy(late, AstcRig::copy_of('3'));
  rig.frame();
  check(rig.entry(4) == nullptr && rig.rows(1, 3).size() == 1 && has(rig.rows(1, 3)[0], kPending),
        "a snapshot resolved from the hold-back marks the image pending");
  AstcRig::finish_copy(blocker, AstcRig::copy_of('4'));
  rig.mirror_serviced = true;
  rig.frame();
  check(rig.rows(1, 3).size() == 1 && has(rig.rows(1, 4)[0], kPending), "the next snapshot agrees with it");
}

// A copy that finishes while the snapshot is being built, after its first look at the image.
void test_astc_copy_inside_snapshot() {
  AstcRig rig;
  rig.join(1, kAstcOffer, "astc");
  const auto late = rig.add_async(1);
  // The snapshot's first pass settles image 2 and drops the last reference to its job, which is when the
  // copy of image 1, already looked at, finishes.
  grc::rs::PayloadCopy predicted = AstcRig::copy_of('0');
  predicted.hash.clear();
  bool ran = false;
  std::shared_ptr<grc::rs::TextureJob> trigger(new grc::rs::TextureJob(predicted), [&](grc::rs::TextureJob *job) {
    delete job;
    AstcRig::finish_copy(late, AstcRig::copy_of('1'));
    ran = true;
  });
  rig.mirror.texture_2d_create(2, predicted, nullptr, 1, trigger);
  rig.draw(2);
  AstcRig::finish_copy(trigger, AstcRig::copy_of('2'));
  trigger.reset();
  rig.mirror_serviced = false;
  rig.frame();
  check(ran && rig.rows(1, 1).size() == 1 && has(rig.rows(1, 1)[0], kPending),
        "an image whose copy finishes inside the snapshot is pending in its first entry");
}

// A held snapshot can publish a key this callback's table never had. It still goes as a mutation.
void test_astc_held_demand_gone() {
  AstcRig rig;
  rig.join(1, kAstcOffer, "astc");
  rig.join(2, "decoded,astc", "astc");
  const auto job = rig.add_async(1);
  rig.mirror_serviced = false;
  rig.frame();
  const auto blocker = rig.add_async(2);
  AstcRig::finish_copy(job, AstcRig::copy_of('1'));
  rig.leave(1);
  const auto epoch = rig.mirror.epoch();
  rig.frame();
  check(has(rig.row(2, 1), kPending), "the held snapshot publishes the key");
  rig.mirror_serviced = true;
  AstcRig::finish_copy(blocker, AstcRig::copy_of('2'));
  rig.frame();
  const auto stats = rig.mirror.live_basis_stats();
  check(!has(rig.row(2, 1), "pending") && rig.mirror.epoch() != epoch, "its fallback is a mutation");
  check(stats.pending_published == stats.pending_settled + stats.pending_fallback && stats.pending_fallback != 0,
        "every key is counted once on each side");
}

// GRC_TEXTURE_PENDING=publish: the version that brings the hash also brings the key.
void test_astc_publish_pending() {
  AstcRig rig;
  rig.mirror.set_publish_pending(true);
  rig.join(1, kAstcOffer, "astc");
  const auto job = rig.add_async(1);
  rig.frame();
  check(has(rig.row(1, 1), "\"reason\":\"delivery-pending\"") && !has(rig.row(1, 1), "\"pending\":\"astc\""),
        "an image without a hash has no pending key");
  AstcRig::finish_copy(job, AstcRig::copy_of('1'));
  rig.frame();
  check(rig.rows(1, 1).size() == 2 && has(rig.row(1, 1), "\"version\":2,") && has(rig.row(1, 1), kPending),
        "its first usable version is pending");
}

// A snapshot held since before the viewer's hello cannot say what the viewer must not fetch.
void test_astc_held_snapshot() {
  AstcRig rig;
  rig.join(1, "decoded", "none");
  rig.add(1, AstcRig::copy_of('1'));
  rig.frame();
  check(rig.rows(1, 1).size() == 1 && rig.jobs.empty(), "an ungranted viewer starts no encode");
  const auto old = rig.add_async(2);
  rig.frame();
  rig.join(2, kAstcOffer, "astc");
  const auto fresh = rig.add_async(3);
  AstcRig::finish_copy(old, AstcRig::copy_of('2'));
  rig.frame();
  check(rig.rows(1, 2).size() == 1 && rig.transactions(2).empty(),
        "the older snapshot goes to the ungranted viewer alone");
  AstcRig::finish_copy(fresh, AstcRig::copy_of('3'));
  rig.frame();
  check(has(rig.rows(2, 1)[0], kPending) && has(rig.rows(2, 2)[0], kPending) && has(rig.rows(2, 3)[0], kPending),
        "the granted viewer's first full marks every eligible image");
}

void test_astc_block_viewer() {
  AstcRig rig;
  rig.join(1, kAstcOffer, "bptc,astc");
  rig.add(1, AstcRig::copy_of('1', 16, "BPTC_RGBA"));
  rig.frames(2);
  check(rig.jobs.empty() && !has(rig.row(1, 1), "pending"), "a viewer that uploads the block causes no encode");
  rig.join(2, kAstcOffer, "astc");
  rig.frame();
  check(rig.jobs.size() == 1 && has(rig.row(2, 1), "\"encoding\":\"block\"") && has(rig.row(2, 1), "}],\"pending\":\"astc\""),
        "a viewer without BC gets the block listed beside the pending key");
  rig.finish(rig.jobs[0], '1');
  rig.frame();
  check(has(rig.row(2, 1), "\"encoding\":\"block\"") && astc_row(rig.row(2, 1), '1'), "the variant joins the block");
}

// An ungranted viewer gets the bytes a passthrough host sends, whatever else the ASTC host does.
void test_astc_passthrough_bytes() {
  const auto run = [](const std::string &mode, const char *encodings, const char *gpu) {
    AstcRig rig(mode);
    const bool astc = mode == "astc";
    rig.hint_everything = true;
    rig.join(1, encodings, gpu);
    rig.add(1, AstcRig::copy_of('1'));
    rig.add(2, AstcRig::copy_of('2', 16, "DXT5"));
    rig.add(3, AstcRig::copy_of('3', 4));
    rig.frame();
    // Occupies connection 2 on both hosts. Granted on the ASTC one.
    rig.join(2, kSmallOffer, "astc");
    rig.join(3, encodings, gpu);
    rig.frames(2);
    const auto finish = [&](char digit) {
      for (const auto &job : rig.jobs) if (!job->done() && job->source_hash()[0] == digit) rig.finish(job, digit);
    };
    finish('1');
    rig.frame();
    const auto async = rig.add_async(4);
    rig.frame();
    AstcRig::finish_copy(async, AstcRig::copy_of('4', 16, "DXT5"));
    rig.frames(2);
    rig.mirror.texture_2d_update(1, AstcRig::copy_of('5'), AstcRig::body(), 0, 7);
    rig.frame();
    rig.mirror.texture_2d_create(41, AstcRig::copy_of('6'), AstcRig::body(), 8);
    rig.mirror.texture_replace(2, 41, 8);
    rig.frames(2);
    finish('6');
    rig.mirror.free_rid(4, 10);
    rig.add(8, AstcRig::wide('8'));
    rig.add(9, AstcRig::wide('9'));
    rig.frames(2);
    check(!astc || (rig.entry(wide_id(rig, '8')) != nullptr && rig.entry(wide_id(rig, '8'))->pending_astc4096),
          "the oversized image is pending beside the ungranted viewers");
    finish('8');
    rig.frames(2);
    rig.leave(2);
    rig.frames(2);
    check(!astc || (rig.mirror.live_basis_stats().pending_settled >= 2 && rig.mirror.live_basis_stats().pending_fallback != 0),
          "the ASTC host settled and dropped keys beside the ungranted viewers");
    // The wire bytes, the session's random stream id aside.
    std::map<std::uint32_t, std::vector<std::vector<std::uint8_t>>> out;
    for (const Sent &s : rig.transport.sent) {
      if (s.kind == Sent::Binary && s.conn != 2) out[s.conn].push_back(s.bytes);
    }
    for (const auto &s : rig.hub->summaries()) {
      if (s.connection == 2) continue;
      auto &session = out[s.connection].front();
      const auto at = std::search(session.begin(), session.end(), s.stream_id.begin(), s.stream_id.end());
      check(at != session.end(), "the session names its stream");
      std::fill(at, at + static_cast<std::ptrdiff_t>(s.stream_id.size()), '0');
      check(has(rig.session(s.connection), "\"texture_delivery\":{\"mode\":\"passthrough\",\"encoder\":null}"),
            "an ungranted session declares passthrough");
      check(!rig.hints_of(s.connection).empty(), "the ungranted viewer is hinted");
    }
    return out;
  };
  for (const auto &viewer : {std::pair{"block,uastc,decoded", "s3tc,bptc"}, std::pair{"block,decoded", "astc"},
                             std::pair{"block,astc,decoded", "bptc"}, std::pair{"decoded", "none"}}) {
    const auto astc = run("astc", viewer.first, viewer.second);
    const auto plain = run("passthrough", viewer.first, viewer.second);
    check(plain.at(1).size() > 14 && plain.at(3).size() > 10 && astc == plain,
          std::string("an ungranted viewer's bytes equal a passthrough host's: ") + viewer.first + " " + viewer.second);
  }
}

void test_astc_hints() {
  // The mirror's images are not in the state, so only a hint can tell a viewer about them.
  AstcRig rig;
  rig.hint_everything = true;
  rig.pool_limit = 1;
  rig.join(1, "decoded", "none");
  rig.add(1, AstcRig::copy_of('1'));
  rig.add(2, AstcRig::copy_of('2', 4));
  rig.add(3, AstcRig::copy_of('3', 16, "BPTC_RGBA"));
  rig.frame();
  check(rig.hinted(1, '1') && rig.hinted(1, '2') && rig.hinted(1, '3'),
        "without ASTC demand every image is hinted at once");
  rig.join(2, kAstcOffer, "astc");
  rig.join(3, kAstcOffer, "bptc,astc");
  rig.frames(2);
  check(!rig.hinted(2, '1') && rig.hinted(2, '2') && !rig.hinted(2, '3'),
        "a cold ASTC join is not hinted what it would fetch decoded");
  check(!rig.hinted(3, '1') && rig.hinted(3, '3'), "a hint is held only from a viewer that wants the encode");
  rig.finish(rig.jobs[0], '1');
  rig.frame();
  const auto hints = rig.hints_of(2);
  check(rig.hinted(2, '1') && has(hints.back(), "{\"encoding\":\"astc\",\"hash\":\"" + std::string(63, '1') + "a\""),
        "the settled image is hinted with its variant");
  check(rig.hints_of(1).size() == 3, "a refreshed hint is not repeated to a viewer that has it");
  rig.join(4, "decoded", "none");
  rig.join(5, "decoded,astc", "astc");
  rig.frame();
  check(rig.hinted(4, '1') && !has(rig.hints_of(4).front(), "astc"), "an ungranted viewer's hint names no ASTC");
  check(has(rig.hints_of(5).front(), "\"encoding\":\"astc\""), "the pre-demand hint was refreshed");
  rig.pool_limit = 2;
  rig.frame();
  grc::rs::BasisJob::Outcome failed;
  failed.error = "encoder";
  rig.settle(rig.jobs[1], failed);
  rig.frame();
  check(rig.hinted(2, '3') && !has(rig.hints_of(2).back(), "astc"), "an image that gets no variant is hinted without one");
}

// The hint table is keyed by content: a new image with the same pixels can be eligible again.
void test_astc_hint_same_content() {
  AstcRig rig;
  rig.hint_everything = true;
  rig.add(1, AstcRig::copy_of('1'));
  rig.frame();
  rig.mirror.texture_2d_update(1, AstcRig::copy_of('1'), AstcRig::body(), 0, 2);
  rig.frame();
  rig.mirror.texture_2d_create(9, AstcRig::copy_of('1'), AstcRig::body(), 2);
  rig.mirror.texture_replace(1, 9, 2);
  rig.frame();
  rig.join(1, kAstcOffer, "astc");
  rig.frames(2);
  check(rig.jobs.size() == 1 && !rig.hinted(1, '1'), "the replacement's hint waits for its variant");
  rig.finish(rig.jobs[0], '1');
  rig.frame();
  check(rig.hinted(1, '1') && has(rig.hints_of(1).back(), "\"encoding\":\"astc\""), "and then names it");

  // The same, with a replacement whose copy finishes after the callback's service pass.
  AstcRig late;
  late.hint_everything = true;
  late.add(1, AstcRig::copy_of('1'));
  late.frame();
  late.mirror.texture_2d_update(1, AstcRig::copy_of('1'), AstcRig::body(), 0, 2);
  late.frame();
  grc::rs::PayloadCopy predicted = AstcRig::copy_of('0');
  predicted.hash.clear();
  const auto job = std::make_shared<grc::rs::TextureJob>(predicted);
  late.mirror.texture_2d_create(9, predicted, nullptr, 2, job);
  late.mirror.texture_replace(1, 9, 2);
  late.join(1, kAstcOffer, "astc");
  late.mirror.service_basis(true, false);
  late.mirror_serviced = false;
  AstcRig::finish_copy(job, AstcRig::copy_of('1'));
  late.frame();
  check(!late.hinted(1, '1'), "a copy that finished after the service pass holds the hint too");
}

// A warm image has no texture entry until the scene names it. Its variant must not wait for that.
void test_astc_warm_hints() {
  const auto variant = [](char digit) { return "{\"encoding\":\"astc\",\"hash\":\"" + std::string(63, digit) + "a\""; };
  const auto outcome = [](bool miss) {
    grc::rs::BasisJob::Outcome out;
    out.lookup_miss = miss;
    if (!miss) out.error = "encoder";
    return out;
  };
  {
    AstcRig rig;
    auto keyed = AstcRig::copy_of('1');
    keyed.source_key = "key";
    rig.warm(50, keyed);
    rig.warm(51, AstcRig::copy_of('2', 4));
    rig.warm(52, AstcRig::copy_of('3', 16, "BPTC_RGBA"));
    rig.join(1, "decoded", "none");
    rig.frames(2);
    check(rig.jobs.empty() && rig.hints_of(1).size() == 3, "without demand no warm image is encoded, and all are hinted");
    rig.join(2, kAstcOffer, "bptc,astc");
    rig.frame();
    check(rig.jobs.size() == 1 && rig.jobs[0]->cache_source() == "key" && !rig.hinted(2, '1') && rig.hinted(2, '2') &&
              rig.hinted(2, '3'),
          "an ASTC viewer starts the encode of the one warm image it wants, under its source key");
    rig.finish(rig.jobs[0], '1');
    rig.frame();
    check(rig.hinted(2, '1') && has(rig.hints_of(2).back(), variant('1')) && has(rig.hints_of(2).back(), "\"opacity\""),
          "the warm image is hinted with its variant and proof before any scene names it");
    check(rig.last->state.textures.begin() == rig.last->state.textures.end() &&
              rig.mirror.live_basis_stats().pending_published == 0,
          "it is no texture of the stream and never pending");
    // Adoption after the job, with no cache.
    rig.adopt(50, keyed);
    rig.frames(2);
    check(rig.jobs.size() == 1 && rig.rows(2, 1).size() == 1 &&
              has(rig.row(2, 1), variant('1')) && !has(rig.row(2, 1), "pending"),
          "the adopted texture's first entry has the finished variant without a second encode");
    check(rig.hints_of(2).size() == 3, "adoption repeats no hint");
  }
  for (const bool miss : {false, true}) {
    AstcRig rig;
    rig.warm(50, AstcRig::copy_of('1'));
    rig.join(1, kAstcOffer, "astc");
    rig.frame();
    rig.settle(rig.jobs.at(0), outcome(miss));
    rig.frame();
    check(rig.hinted(1, '1') && !has(rig.hints_of(1).back(), "astc"), "a miss or a failure sends the hint without a variant");
    rig.adopt(50, AstcRig::copy_of('1'));
    rig.frames(2);
    check(rig.jobs.size() == 1 && has(rig.row(1, 1), "\"variants\":[],\"canvas\""),
          "that is final for the adopted texture too");
  }
  {
    // Demand gone and back, queued and running.
    AstcRig rig;
    rig.warm(50, AstcRig::copy_of('1'));
    rig.warm(51, AstcRig::copy_of('2'));
    rig.join(1, kAstcOffer, "astc");
    rig.frame();
    check(rig.jobs.size() == 2 && rig.jobs[0]->try_start(), "one of two warm encodes is running");
    const auto running = rig.jobs[0];
    rig.leave(1);
    check(!running->done() && rig.jobs[1]->done(), "a dropped demand abandons the queued job alone");
    rig.frames(2);
    check(rig.jobs.size() == 2, "nothing starts without demand");
    rig.join(2, kAstcOffer, "astc");
    rig.frame();
    check(rig.jobs.size() == 3 && rig.jobs[2]->source_hash() == std::string(64, '2'), "the abandoned job starts again");
    grc::rs::BasisJob::Outcome out;
    out.ok = true;
    out.hash = std::string(63, '1') + "a";
    out.params = kAstcParams;
    out.body = AstcRig::body();
    running->finish(std::move(out));
    rig.finish(rig.jobs[2], '2');
    rig.frame();
    check(rig.hinted(2, '1') && rig.hinted(2, '2'), "both are hinted to the returning viewer");
  }
  for (const bool forget : {false, true}) {
    // Adoption while the job runs. The hint can leave before the job ends.
    AstcRig rig;
    rig.warm(50, AstcRig::copy_of('1'));
    rig.join(1, kAstcOffer, "astc");
    rig.frame();
    rig.adopt(50, AstcRig::copy_of('1'));
    rig.frames(2);
    check(rig.jobs.size() == 1 && has(rig.row(1, 1), kPending), "an image adopted during its encode waits for that encode");
    if (forget) rig.unwarm('1');
    rig.finish(rig.jobs[0], '1');
    rig.frames(2);
    check(rig.jobs.size() == 1 && astc_row(rig.row(1, 1), '1'), "one encode serves the hint and the texture");
  }
  for (const bool ok : {true, false}) {
    // Two scene textures and a warm image share one content.
    AstcRig rig;
    rig.warm(50, AstcRig::copy_of('1'));
    rig.add(1, AstcRig::copy_of('1'));
    rig.add(2, AstcRig::copy_of('1'));
    rig.hint_everything = true;
    rig.join(1, kAstcOffer, "astc");
    rig.frames(2);
    check(rig.jobs.size() == 1 && rig.pending(1) && rig.pending(2), "one encode runs for all three");
    if (!ok) {
      rig.settle(rig.jobs[0], outcome(false));
      rig.frames(2);
      check(rig.jobs.size() == 2 && !rig.pending(1) && rig.pending(2) && !rig.hinted(1, '1'),
            "a scene texture's failure does not settle the hint while another encode can come");
    }
    rig.finish(rig.jobs.back(), '1');
    rig.frames(2);
    check(rig.jobs.size() == (ok ? 1 : 2) && astc_row(rig.row(1, 2), '1') && rig.hinted(1, '1') &&
              has(rig.hints_of(1).back(), variant('1')),
          "its outcome serves the textures and the hint");
  }
  for (const bool ok : {true, false}) {
    // The scene names the warm image itself, and that texture's encode fails beside another one's.
    AstcRig rig;
    rig.hint_everything = true;
    rig.warm(50, AstcRig::copy_of('1'));
    rig.adopt(50, AstcRig::copy_of('1'));
    rig.add(2, AstcRig::copy_of('1'));
    rig.join(1, kAstcOffer, "astc");
    rig.frames(2);
    check(rig.jobs.size() == 1, "one encode runs for the adopted texture and its twin");
    rig.settle(rig.jobs[0], outcome(false));
    rig.frames(2);
    check(rig.jobs.size() == 2 && !rig.hinted(1, '1'), "the adopted texture's failure keeps the hint held");
    if (ok) {
      rig.finish(rig.jobs[1], '1');
      rig.frames(2);
      check(rig.hinted(1, '1') && has(rig.hints_of(1).back(), variant('1')), "the twin's variant is hinted");
    } else {
      rig.settle(rig.jobs[1], outcome(false));
      rig.frames(2);
      check(rig.jobs.size() == 3 && !rig.hinted(1, '1'), "the warm image gets the last encode");
      rig.settle(rig.jobs[2], outcome(false));
      rig.frames(2);
      check(rig.jobs.size() == 3 && rig.hinted(1, '1') && !has(rig.hints_of(1).back(), "astc"),
            "its failure releases the hint");
    }
  }
  {
    AstcRig rig;
    rig.hint_everything = true;
    rig.warm(50, AstcRig::copy_of('1'));
    rig.adopt(50, AstcRig::copy_of('1'));
    rig.join(1, kAstcOffer, "astc");
    rig.frame();
    rig.settle(rig.jobs.at(0), outcome(false));
    rig.pool_running = false;
    rig.pool_limit = 0;
    rig.frames(3);
    check(rig.hinted(1, '1'), "a pool that stops after the failure releases the hint");
  }
  {
    // A hint that comes back before its unhint went out. The viewer still holds the first record.
    AstcRig rig;
    rig.warm(50, AstcRig::copy_of('1'));
    rig.join(1, kAstcOffer, "astc");
    rig.frame();
    rig.finish(rig.jobs[0], '1');
    rig.frame();
    rig.unwarm('1');
    rig.warm(51, AstcRig::copy_of('1'));
    rig.table.walk();
    std::map<std::string, grc::rs::PayloadPtr> pins;
    grc::rs::hints::pinned(rig.table, {}, &pins);
    check(pins.count(std::string(63, '1') + "a") != 0 && pins.count(std::string(63, '1') + "0") != 0,
          "the variant and the proof that record named stay servable");
    for (std::uint64_t rid = 60; rid < 70; ++rid) {
      rig.unwarm('1');
      rig.warm(rid, AstcRig::copy_of('1', 16, "BPTC_RGBA"));
    }
    for (const auto *entry : rig.table.live())
      check(entry->earlier_bodies.size() == 2, "each of them is kept once, however often the hint returns");
  }
  {
    // Removal.
    AstcRig rig;
    rig.warm(50, AstcRig::copy_of('1'));
    rig.join(1, kAstcOffer, "astc");
    rig.frame();
    rig.unwarm('1');
    check(rig.jobs[0]->done(), "a removed hint abandons its queued job");
    rig.frames(2);
    check(rig.jobs.size() == 1 && rig.hints_of(1).empty(), "and is neither encoded nor hinted");
    rig.warm(51, AstcRig::copy_of('2'));
    rig.frame();
    rig.mirror.set_hint_watch(false);
    check(rig.jobs.size() == 2 && rig.jobs[1]->done(), "the end of the watch drops what is queued");
  }
  {
    // Scene textures first, within the one job limit.
    AstcRig rig;
    rig.warm(50, AstcRig::copy_of('1'));
    for (std::uint64_t rid = 2; rid <= 4; ++rid) rig.add(rid, AstcRig::copy_of(static_cast<char>('0' + rid)));
    rig.join(1, kAstcOffer, "astc");
    rig.frames(2);
    check(rig.jobs.size() == 2 && rig.jobs[0]->source_hash()[0] == '2' && rig.jobs[1]->source_hash()[0] == '3',
          "the scene's textures take the slots");
    rig.finish(rig.jobs[0], '2');
    rig.frame();
    check(rig.jobs.size() == 3 && rig.jobs[2]->source_hash()[0] == '4', "every one of them goes before the warm image");
    rig.finish(rig.jobs[1], '3');
    rig.frame();
    check(rig.jobs.size() == 4 && rig.jobs[3]->source_hash()[0] == '1', "then the warm image");
  }
  {
    AstcRig rig;
    rig.pool_limit = 0;
    rig.warm(50, AstcRig::copy_of('1'));
    rig.join(1, kAstcOffer, "astc");
    rig.frames(2);
    check(!rig.hinted(1, '1'), "a full pool holds the hint");
    rig.pool_running = false;
    rig.frame();
    check(rig.hinted(1, '1'), "a stopped pool releases it");
    AstcRig lookup("astc", false);
    lookup.warm(50, AstcRig::copy_of('1'));
    lookup.join(1, kAstcOffer, "astc");
    lookup.frame();
    check(lookup.hinted(1, '1') && lookup.jobs.empty(), "a host that can make no variant hints at once");
  }
}

// --- astc4096: textures over a viewer's size limit -------------------------------------------------

std::string listed(char digit, GeneratedKind kind) {
  const bool reduced = kind == GeneratedKind::Reduced;
  return std::string("{\"encoding\":\"") + (reduced ? "astc4096" : "astc") + "\",\"hash\":\"" + std::string(63, digit) +
         (reduced ? "c" : "a") + "\",\"payload_bytes\":32,\"format\":\"ASTC_4x4\",\"params\":\"" +
         (reduced ? kReducedParams : kAstcParams) + "\",\"opacity\":{\"hash\":\"" + std::string(63, digit) +
         (reduced ? "1" : "0") + "\",\"payload_bytes\":18}}";
}
std::string name_of(GeneratedKind kind) { return kind == GeneratedKind::Reduced ? "astc4096" : "astc"; }
// The `variants` and `pending` part of a row, as the codec writes them.
std::string part(const std::vector<std::string> &variants, const std::string &pending) {
  std::string out = "\"variants\":[";
  for (const auto &variant : variants) out += (out.back() == '[' ? "" : ",") + variant;
  return out + "]" + (pending.empty() ? "" : ",\"pending\":\"" + pending + "\"") + ",\"canvas\"";
}
GeneratedKind other_of(GeneratedKind kind) {
  return kind == GeneratedKind::Full ? GeneratedKind::Reduced : GeneratedKind::Full;
}
bool balanced(const AstcRig &rig) {
  const auto stats = rig.mirror.live_basis_stats();
  return stats.pending_published == stats.pending_settled + stats.pending_fallback;
}

void test_astc_limit_demand() {
  using grc::rs::BasisDemand;
  const auto demand = [](const std::string &encodings, const char *gpu = "astc", const char *generated = "astc") {
    return BasisDemand::from_hello(encodings, gpu, "gsw-canvas", generated);
  };
  const auto wants = [](const BasisDemand &d, const grc::rs::PayloadCopy &copy) {
    return std::pair{d.wants(copy, GeneratedKind::Full), d.wants(copy, GeneratedKind::Reduced)};
  };
  const std::pair none{false, false}, full{true, false}, reduced{false, true}, both{true, true};
  for (const int limit : {2048, 4096, 8192, 16384}) {
    const auto d = demand("block,astc,astcmax" + std::to_string(limit) + ",decoded");
    for (const int side : {4096, 4097, 5380, 9000}) {
      const auto want = side <= limit ? full : limit >= 4096 ? reduced : none;
      const std::string what = "limit " + std::to_string(limit) + ", side " + std::to_string(side);
      check(wants(d, AstcRig::wide('1', nullptr, side, 16)) == want && wants(d, AstcRig::wide('1', nullptr, 16, side)) == want, what);
      // An original block the viewer can upload is used within the limit, and is over it too. This
      // viewer uploads no BC block of an unaligned size.
      for (const char *block : {"BPTC_RGBA", "ASTC_4x4"}) {
        const auto gpu = demand("block,astc,astcmax" + std::to_string(limit) + ",decoded", "bptc,astc");
        const bool uploads = side <= limit && (side % 4 == 0 || block[0] == 'A');
        check(wants(gpu, AstcRig::wide('1', block, side, 16)) == (uploads ? none : want), what + " with " + block);
      }
    }
  }
  const auto wide = AstcRig::wide('1'), huge = AstcRig::wide('1', nullptr, 9000, 9000);
  check(wants(demand(kAstcOffer), huge) == full, "no token is no limit");
  for (const char *bad : {"astcmax", "astcmax0", "astcmax04096", "astcmax4096x", "astcmax1234567890", "astcmaxmax4096", "xastcmax4096"}) {
    check(demand(std::string("block,astc,") + bad + ",decoded") == demand(kAstcOffer), std::string(bad) + " is ignored");
    check(demand(std::string("block,astc,") + bad + ",astcmax4096,astcmax8192,decoded") == demand(kSmallOffer),
          std::string("the first well-formed limit wins after ") + bad);
  }
  check(wants(demand("astc,astcmax999999999"), huge) == full, "nine digits are a limit");
  check(!demand("astcmax4096,decoded").any() && !demand("decoded,astc,astcmax4096").any(), "a limit asks for nothing itself");
  check(demand("block,uastc,astcmax4096,decoded", "bptc", "uastc") == demand("block,uastc,decoded", "bptc", "uastc"),
        "a UASTC host reads no ASTC limit");
  auto united = demand(kSmallOffer);
  united.unite(demand(kLargeOffer));
  check(wants(united, wide) == both && wants(united, huge) == reduced && wants(united, AstcRig::copy_of('1')) == full,
        "two viewers want what either does");
  check(united.covers(demand(kSmallOffer)) && united.covers(demand(kLargeOffer)) && !united.covers(demand(kAstcOffer)) &&
            !demand(kSmallOffer).covers(demand(kLargeOffer)) && !demand(kLargeOffer).covers(demand(kSmallOffer)) &&
            demand(kSmallOffer).covers({}) && BasisDemand::all().covers(united),
        "coverage");
}

// Nobody gets an encode no viewer asked for, and each viewer's variant is made once.
void test_astc_limit_streams() {
  for (const auto kind : {GeneratedKind::Reduced, GeneratedKind::Full}) {
    AstcRig rig;
    const char *const offer = kind == GeneratedKind::Reduced ? kSmallOffer : kLargeOffer;
    rig.join(1, offer, "astc");
    rig.add(1, AstcRig::wide('1'));
    rig.add(2, AstcRig::copy_of('2', 4096));
    rig.frame();
    check(rig.jobs.size() == 2 && rig.jobs_of(kind).size() == (kind == GeneratedKind::Full ? 2 : 1) &&
              rig.jobs[0]->source_hash()[0] == '1' && rig.jobs[0]->kind() == kind && rig.jobs[1]->kind() == GeneratedKind::Full,
          "a viewer causes only " + name_of(kind) + " of an oversized image");
    check(has(rig.row(1, 1), part({}, name_of(kind))) && has(rig.row(1, 2), kPending), "and only that name is pending");
    rig.finish(rig.jobs[0], '1');
    rig.frame();
    check(has(rig.row(1, 1), part({listed('1', kind)}, "")) && has(rig.row(1, 1), "\"version\":1,") &&
              has(rig.row(1, 1), "\"width\":5380,\"height\":1320"),
          "the variant arrives at the same version, and the entry keeps its size");
    const auto jobs = rig.jobs.size();
    rig.join(2, offer, "astc");
    rig.frames(2);
    check(has(rig.rows(2, 1).front(), part({listed('1', kind)}, "")) && rig.jobs.size() == jobs,
          "a late viewer of the same kind finds it, without another encode");
    // A later viewer of the other kind adds the other one, once.
    const auto other = other_of(kind);
    rig.join(3, kind == GeneratedKind::Reduced ? kLargeOffer : kSmallOffer, "astc");
    rig.frame();
    check(has(rig.row(3, 1), part({listed('1', kind)}, name_of(other))) && has(rig.row(1, 1), part({listed('1', kind)}, name_of(other))),
          "the other variant is pending beside the finished one");
    check(rig.jobs.size() == jobs + 1 && rig.jobs.back()->kind() == other, "and encoded alone");
    rig.finish(rig.jobs.back(), '1');
    rig.frame();
    const auto complete = part({listed('1', GeneratedKind::Full), listed('1', GeneratedKind::Reduced)}, "");
    check(has(rig.row(1, 1), complete) && has(rig.row(3, 1), complete) && rig.jobs.size() == jobs + 1, "both are listed in wire order");
    rig.finish(rig.jobs[1], '2');
    rig.frame();
    check(balanced(rig) && rig.last->payloads.count(std::string(63, '1') + "c") == 1 &&
              rig.last->payloads.count(std::string(63, '1') + "1") == 1,
          "the reduced body and its proof are served");
  }
  {
    AstcRig rig;
    rig.join(1, kSmallOffer, "astc");
    rig.join(2, kLargeOffer, "astc");
    rig.add(1, AstcRig::wide('1'));
    rig.frames(3);
    check(rig.jobs.size() == 2 && rig.jobs_of(GeneratedKind::Full).size() == 1 && rig.jobs_of(GeneratedKind::Reduced).size() == 1 &&
              rig.rows(1, 1).size() == 1 && has(rig.row(1, 1), part({}, "astc,astc4096")) && has(rig.row(2, 1), part({}, "astc,astc4096")),
          "two kinds of viewer cause one encode of each");
  }
  {
    // A limit under 4096 leaves the viewer the decoded image. A block it could upload is over the limit too.
    AstcRig rig;
    rig.join(1, "block,astc,astcmax2048,decoded", "astc");
    rig.add(1, AstcRig::wide('1'));
    rig.add(2, AstcRig::copy_of('2'));
    rig.frames(2);
    check(rig.jobs.size() == 1 && rig.jobs[0]->source_hash()[0] == '2' && has(rig.row(1, 1), part({}, "")), "a limit under 4096");
    rig.join(2, kLargeOffer, "bptc,astc");
    rig.add(3, AstcRig::wide('3', "BPTC_RGBA"));
    rig.frames(2);
    check(rig.jobs_of(GeneratedKind::Reduced).empty() && !rig.pending(wide_id(rig, '3')), "a block within the limit needs no encode");
    rig.finish(rig.jobs[0], '2');
    rig.join(3, kSmallOffer, "bptc,astc");
    rig.frames(2);
    const auto three = wide_id(rig, '3');
    check(has(rig.row(3, three), "\"encoding\":\"block\"") && has(rig.row(3, three), "}],\"pending\":\"astc4096\""), "a block over the limit does");
    for (int round = 0; round < 4; ++round) {
      for (const auto &job : rig.jobs) if (!job->done()) rig.finish(job, job->source_hash()[0]);
      rig.frame();
    }
    check(has(rig.row(3, three), "},{\"encoding\":\"astc4096\"") && rig.jobs_of(GeneratedKind::Full).size() == 2 &&
              rig.jobs_of(GeneratedKind::Reduced).size() == 2 && balanced(rig),
          "and the block's image is never encoded in full");
  }
}

// Each way out of `pending`, for each variant, while the other one goes its own way.
void test_astc_limit_exits() {
  for (const auto kind : {GeneratedKind::Full, GeneratedKind::Reduced}) {
    const auto other = other_of(kind);
    const std::string name = name_of(kind);
    // Connection 1 wants `kind`, connection 2 the other one. Connection 3 watches.
    const auto offer = [](GeneratedKind k) { return k == GeneratedKind::Reduced ? kSmallOffer : kLargeOffer; };
    const auto start = [&](AstcRig &rig) {
      rig.join(1, offer(kind), "astc");
      rig.join(2, offer(other), "astc");
      rig.join(3, "decoded,astc", "astc");
      rig.add(1, AstcRig::wide('1'));
      rig.frame();
      check(rig.jobs_of(kind).size() == 1 && rig.jobs_of(other).size() == 1 && has(rig.row(3, 1), part({}, "astc,astc4096")),
            "both variants are pending");
    };
    for (const bool miss : {false, true}) {
      for (const bool first : {true, false}) {
        AstcRig rig;
        start(rig);
        if (!first) {
          rig.finish(rig.jobs_of(other)[0], '1');
          rig.frame();
          check(has(rig.row(3, 1), part({listed('1', other)}, name)), "the other variant's success leaves " + name + " pending");
        }
        rig.fail(rig.jobs_of(kind)[0], miss);
        rig.frame();
        if (first) {
          check(has(rig.row(3, 1), part({}, name_of(other))), "a failed " + name + " leaves the other one pending");
          rig.finish(rig.jobs_of(other)[0], '1');
          rig.frame();
        }
        check(has(rig.row(3, 1), part({listed('1', other)}, "")) && has(rig.row(3, 1), "\"version\":1,"),
              "a failed " + name + " does not take the other variant with it");
        rig.join(4, offer(kind), "astc");
        rig.frames(3);
        const auto stats = rig.mirror.live_basis_stats();
        check(rig.jobs.size() == 2 && has(rig.row(4, 1), part({listed('1', other)}, "")) && stats.pending_settled == 1 &&
                  stats.pending_fallback == 1 && balanced(rig),
              "that is final for " + name + " alone");
      }
    }
    {
      // The pool stops with one job running and the other variant still queued.
      AstcRig rig;
      rig.pool_limit = 1;
      rig.join(1, offer(other), "astc");
      rig.join(2, "decoded,astc", "astc");
      rig.add(1, AstcRig::wide('1'));
      rig.frame();
      rig.join(3, offer(kind), "astc");
      rig.frames(2);
      check(rig.jobs.size() == 1 && has(rig.row(2, 1), part({}, "astc,astc4096")), "a refused " + name + " job stays queued and pending");
      rig.pool_running = false;
      rig.frame();
      check(has(rig.row(2, 1), part({}, name_of(other))), "a stopped pool drops " + name + " alone");
      rig.finish(rig.jobs[0], '1');
      rig.frame();
      check(has(rig.row(2, 1), part({listed('1', other)}, "")) && balanced(rig), "and the running encode still attaches");
    }
    {
      // The last viewer that wants it leaves.
      AstcRig rig;
      start(rig);
      rig.leave(1);
      rig.frame();
      check(rig.jobs_of(kind)[0]->done() && !rig.jobs_of(other)[0]->done() && has(rig.row(3, 1), part({}, name_of(other))),
            "a dropped demand abandons " + name + " alone");
      rig.finish(rig.jobs_of(other)[0], '1');
      rig.frame();
      rig.join(4, offer(kind), "astc");
      rig.frame();
      check(rig.jobs_of(kind).size() == 2 && rig.jobs_of(other).size() == 1 && has(rig.row(4, 1), part({listed('1', other)}, name)),
            "a returning viewer finds it pending again");
      // Running this time.
      check(rig.jobs_of(kind)[1]->try_start(), "the encode runs");
      rig.leave(4);
      rig.frame();
      check(has(rig.row(3, 1), part({listed('1', other)}, name)), "a running encode keeps its name");
      grc::rs::BasisJob::Outcome out;
      out.ok = true;
      out.hash = std::string(63, '1') + "f";
      out.params = kAstcParams;
      out.body = AstcRig::body();
      rig.jobs_of(kind)[1]->finish(std::move(out));
      rig.frame();
      check(!has(rig.row(3, 1), "pending") && has(rig.row(3, 1), std::string(63, '1') + "f") && balanced(rig), "and is attached");
    }
    {
      // Mutations, with the other variant already finished.
      AstcRig rig;
      rig.pool_limit = 100;
      start(rig);
      rig.finish(rig.jobs_of(other)[0], '1');
      rig.frame();
      const auto queued = rig.jobs_of(kind)[0];
      rig.mirror.texture_2d_create(21, AstcRig::wide('b'), AstcRig::body(), 2);
      rig.mirror.texture_replace(1, 21, 2);
      rig.frame();
      check(queued->done() && has(rig.row(3, 1), "\"version\":2,\"hash\":\"" + std::string(64, 'b')) &&
                has(rig.row(3, 1), part({}, "astc,astc4096")),
            "a replacement drops the old variants and is pending for its own");
      rig.mirror.texture_set_size_override(1, 800, 200, 3);
      rig.frame();
      check(has(rig.row(3, 1), "\"version\":3,") && has(rig.row(3, 1), "\"variants\":[],\"pending\":\"astc,astc4096\",\"size_override\""),
            "a logical resize keeps both");
      rig.finish(rig.jobs_of(kind).back(), 'b');
      rig.frame();
      rig.mirror.texture_2d_update(1, AstcRig::wide('d'), AstcRig::body(), 0, 4);
      rig.frame();
      check(has(rig.row(3, 1), "\"version\":4,") && has(rig.row(3, 1), "\"variants\":[]") && !has(rig.row(3, 1), "pending"),
            "an update drops both, for good");
      rig.add(5, AstcRig::wide('5'));
      rig.frame();
      const auto five = wide_id(rig, '5');
      check(has(rig.row(3, five), part({}, "astc,astc4096")), "another image");
      rig.mirror.free_rid(5, 5);
      rig.frame();
      check(has(rig.row(3, five), "\"status\":\"freed\"") && !has(rig.row(3, five), "pending") && balanced(rig), "a freed image keeps no name");
      for (const auto &job : rig.jobs) check(job->done(), "no job outlives its content");
    }
    {
      AstcRig rig;
      start(rig);
      rig.finish(rig.jobs_of(other)[0], '1');
      rig.frame();
      rig.mirror.set_basis_submit(nullptr);
      rig.frame();
      check(has(rig.row(3, 1), part({listed('1', other)}, "")) && balanced(rig), "the encoder's end clears " + name + " and keeps the other");
    }
  }
}

// Decodes on a worker, and snapshots held for them.
void test_astc_limit_held() {
  {
    AstcRig rig;
    rig.join(1, kSmallOffer, "astc");
    const auto late = rig.add_async(1, AstcRig::wide('0'));
    rig.mirror_serviced = false;
    rig.frame();
    const auto blocker = rig.add_async(2);
    AstcRig::finish_copy(late, AstcRig::wide('1'));
    rig.frame();
    check(rig.rows(1, 1).size() == 1 && has(rig.row(1, 1), part({}, "astc4096")), "a resolved snapshot names only what its demand wants");
    AstcRig::finish_copy(blocker, AstcRig::copy_of('2'));
    rig.mirror_serviced = true;
    rig.frame();
    check(rig.rows(1, 1).size() == 1 && rig.jobs_of(GeneratedKind::Reduced).size() == 1, "the next snapshot agrees with it");
  }
  {
    // The viewer whose demand the held snapshot carries leaves before the table ever names it.
    AstcRig rig;
    rig.join(1, kSmallOffer, "astc");
    rig.join(2, "decoded,astc", "astc");
    const auto job = rig.add_async(1, AstcRig::wide('0'));
    rig.mirror_serviced = false;
    rig.frame();
    const auto blocker = rig.add_async(2);
    AstcRig::finish_copy(job, AstcRig::wide('1'));
    rig.leave(1);
    rig.frame();
    check(has(rig.row(2, 1), part({}, "astc4096")), "the held snapshot publishes the name");
    rig.mirror_serviced = true;
    AstcRig::finish_copy(blocker, AstcRig::copy_of('2'));
    rig.frame();
    check(has(rig.row(2, 1), part({}, "")) && balanced(rig), "and the next one takes it back");
  }
  for (const bool small_first : {true, false}) {
    // A snapshot that knows one viewer's demand says nothing about the other's.
    AstcRig rig;
    rig.join(1, small_first ? kSmallOffer : kLargeOffer, "astc");
    rig.add(1, AstcRig::wide('1'));
    rig.frame();
    const auto old = rig.add_async(2);
    rig.frame();
    rig.join(2, small_first ? kLargeOffer : kSmallOffer, "astc");
    const auto fresh = rig.add_async(3);
    AstcRig::finish_copy(old, AstcRig::copy_of('2'));
    rig.frame();
    check(rig.rows(1, 2).size() == 1 && rig.transactions(2).empty(), "a snapshot older than a viewer's demand is not sent to it");
    AstcRig::finish_copy(fresh, AstcRig::copy_of('3'));
    rig.frame();
    check(has(rig.rows(2, 1)[0], part({}, "astc,astc4096")), "its first full names both variants");
  }
}

// A hint waits for the variant its viewer would use, and no other.
void test_astc_limit_hints() {
  for (const bool ok : {true, false}) {
    for (const auto kind : {GeneratedKind::Reduced, GeneratedKind::Full}) {
      AstcRig rig;
      rig.hint_everything = true;
      rig.join(1, "decoded", "none");
      rig.join(2, kSmallOffer, "astc");
      rig.join(3, kLargeOffer, "astc");
      rig.join(4, "block,astc,astcmax2048,decoded", "astc");
      rig.add(1, AstcRig::wide('1'));
      rig.frames(2);
      check(rig.hinted(1, '1') && rig.hinted(4, '1') && !rig.hinted(2, '1') && !rig.hinted(3, '1'),
            "only a viewer that would use a coming variant waits");
      const std::uint32_t served = kind == GeneratedKind::Reduced ? 2 : 3, waits = kind == GeneratedKind::Reduced ? 3 : 2;
      if (ok) rig.finish(rig.jobs_of(kind)[0], '1');
      else rig.fail(rig.jobs_of(kind)[0]);
      rig.frames(2);
      check(rig.hinted(served, '1') && !rig.hinted(waits, '1') && has(rig.hints_of(served).back(), listed('1', kind)) == ok,
            name_of(kind) + " releases the hint of the viewer that waits for it alone");
      rig.finish(rig.jobs_of(other_of(kind))[0], '1');
      rig.frames(2);
      check(rig.hinted(waits, '1') && has(rig.hints_of(waits).back(), listed('1', other_of(kind))) &&
                has(rig.hints_of(waits).back(), listed('1', kind)) == ok,
            "the other viewer gets it with every variant there is");
      check(rig.hints_of(served).size() == 1 && rig.hints_of(1).size() == 1 && !has(rig.hints_of(1).back(), "astc"),
            "no hint is repeated, and an ungranted viewer's names no ASTC");
    }
  }
  {
    // With an original block: within the limit the viewer uses it, over the limit it waits.
    AstcRig rig;
    rig.hint_everything = true;
    rig.add(1, AstcRig::wide('1', "BPTC_RGBA"));
    rig.join(1, kLargeOffer, "bptc,astc");
    rig.join(2, kSmallOffer, "bptc,astc");
    rig.frames(2);
    check(rig.hinted(1, '1') && !rig.hinted(2, '1') && rig.jobs.size() == 1 && rig.jobs[0]->kind() == GeneratedKind::Reduced,
          "a block over the limit does not release the hint");
  }
}

void test_astc_limit_warm() {
  for (const auto kind : {GeneratedKind::Reduced, GeneratedKind::Full}) {
    const char *const offer = kind == GeneratedKind::Reduced ? kSmallOffer : kLargeOffer;
    const char *const other_offer = kind == GeneratedKind::Reduced ? kLargeOffer : kSmallOffer;
    const auto other = other_of(kind);
    for (const bool ok : {true, false}) {
      AstcRig rig;
      rig.warm(50, AstcRig::wide('1'));
      rig.join(1, offer, "astc");
      rig.frames(2);
      check(rig.jobs.size() == 1 && rig.jobs[0]->kind() == kind && !rig.hinted(1, '1'), "a warm image is encoded for the viewer there is");
      if (ok) rig.finish(rig.jobs[0], '1');
      else rig.fail(rig.jobs[0]);
      rig.frame();
      check(rig.hinted(1, '1') && has(rig.hints_of(1).back(), listed('1', kind)) == ok, "its outcome releases the hint");
      // The scene names it: the outcome is adopted, and the other variant is still to be made.
      rig.adopt(50, AstcRig::wide('1'));
      rig.frame();
      const auto made = ok ? std::vector<std::string>{listed('1', kind)} : std::vector<std::string>{};
      check(rig.jobs.size() == 1 && rig.rows(1, 1).size() == 1 && has(rig.row(1, 1), part(made, "")), "the adopted texture takes that outcome");
      rig.join(2, other_offer, "astc");
      rig.frames(2);
      check(rig.jobs.size() == 2 && rig.jobs[1]->kind() == other && has(rig.row(2, 1), part(made, name_of(other))), "the other variant is encoded once");
      rig.finish(rig.jobs[1], '1');
      rig.frames(2);
      check(rig.jobs.size() == 2 && has(rig.row(2, 1), listed('1', other)) && !has(rig.row(2, 1), "pending") && balanced(rig), "and attached");
    }
    {
      // The adopted texture's own encode fails and its twin's works. The other variant settles later.
      AstcRig rig;
      rig.hint_everything = true;
      rig.warm(50, AstcRig::wide('1'));
      rig.adopt(50, AstcRig::wide('1'));
      rig.add(2, AstcRig::wide('1'));
      rig.join(1, offer, "astc");
      rig.join(2, other_offer, "astc");
      rig.frames(2);
      check(rig.jobs.size() == 2, "one encode of each variant");
      rig.fail(rig.jobs_of(kind)[0]);
      rig.frames(2);
      check(rig.jobs_of(kind).size() == 2 && !rig.hinted(1, '1'), "the twin tries again");
      rig.finish(rig.jobs_of(kind).back(), '1');
      rig.frames(2);
      check(rig.hinted(1, '1') && has(rig.hints_of(1).back(), listed('1', kind)), "the twin's variant is hinted");
      rig.finish(rig.jobs_of(other)[0], '1');
      rig.frames(2);
      rig.join(3, offer, "astc");
      rig.frames(2);
      check(rig.hinted(3, '1') && has(rig.hints_of(3).back(), listed('1', kind)) && has(rig.hints_of(3).back(), listed('1', other)),
            "and stays in the hint when the other variant arrives");
    }
    {
      // Adopted while both of its encodes run.
      AstcRig rig;
      rig.warm(50, AstcRig::wide('1'));
      rig.join(1, offer, "astc");
      rig.join(2, other_offer, "astc");
      rig.frame();
      check(rig.jobs.size() == 2, "both variants of a warm image");
      rig.adopt(50, AstcRig::wide('1'));
      rig.frame();
      rig.fail(rig.jobs_of(kind)[0]);
      rig.finish(rig.jobs_of(other)[0], '1');
      rig.frames(2);
      check(rig.jobs.size() == 2 && has(rig.row(1, 1), part({listed('1', other)}, "")) && balanced(rig),
            "each outcome reaches the adopted texture on its own");
    }
    {
      AstcRig rig;
      rig.warm(50, AstcRig::wide('1'));
      rig.join(1, offer, "astc");
      rig.join(2, other_offer, "astc");
      rig.frame();
      rig.leave(1);
      check(rig.jobs_of(kind)[0]->done() && !rig.jobs_of(other)[0]->done(), "a dropped demand abandons its own warm job");
      rig.unwarm('1');
      check(rig.jobs_of(other)[0]->done(), "a removed hint abandons the rest");
      rig.frames(2);
      check(rig.jobs.size() == 2 && rig.hints_of(2).empty(), "and nothing comes back");
    }
  }
}

void test_astc_live() {
  test_astc_limit_demand();
  test_astc_limit_streams();
  test_astc_limit_exits();
  test_astc_limit_held();
  test_astc_limit_hints();
  test_astc_limit_warm();
  test_astc_demand();
  test_astc_cold_stream();
  test_astc_inline_proofs();
  test_astc_fallbacks();
  test_astc_demand_gone();
  test_astc_mutations();
  test_astc_worker_delay();
  test_astc_copy_inside_snapshot();
  test_astc_held_demand_gone();
  test_astc_publish_pending();
  test_astc_held_snapshot();
  test_astc_block_viewer();
  test_astc_passthrough_bytes();
  test_astc_hints();
  test_astc_hint_same_content();
  test_astc_warm_hints();
}

}  // namespace

#endif  // GRC_RS_LIVE_ASTC_TESTS_H
