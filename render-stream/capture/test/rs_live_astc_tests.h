// Direct ASTC delivery through the mirror, the hold-back, the hint table and the hub, wired as the
// frame callback wires them, with the encoder replaced by a job list the tests finish by hand.
// Included by rs_live_test.cpp after its helpers, so both formation modes run it.
#ifndef GRC_RS_LIVE_ASTC_TESTS_H
#define GRC_RS_LIVE_ASTC_TESTS_H

namespace {

const std::string kAstcParams = "astcenc-5.3.0/4x4/ldr-linear/fastest";
const char *const kAstcOffer = "block,astc,decoded";

struct AstcRig {
  using JobPtr = grc::rs::BasisJobPtr;

  // `mode`: astc or passthrough. `can_prepare`: a job may produce a variant.
  explicit AstcRig(const std::string &mode = "astc", bool can_prepare = true) {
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
    if (table.add(std::move(source)) && held != 0) mirror.add_warm_image(copy, body());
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
    grc::rs::PayloadCopy predicted = copy_of('0', size);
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
    out.hash = std::string(63, digit) + "a";
    out.params = kAstcParams;
    out.body = std::make_shared<const grc::rs::PayloadBytes>(32, 1);
    out.opacity.hash = std::string(63, digit) + "0";
    out.opacity.payload_bytes = 18;
    out.opacity.body = std::make_shared<const grc::rs::PayloadBytes>(18, 1);
    settle(job, std::move(out));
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
      if (s.kind != Sent::Binary || s.conn != conn || first_binary(conn) == &s || hint(s)) continue;
      std::vector<std::uint8_t> plain;
      check(predictor.decode(s.bytes, &plain) == grc::rs13::Status::Ok, "every message is a transaction or a hint");
      out.push_back(std::move(plain));
    }
    return out;
  }
  std::string session(std::uint32_t conn) const { return meta_at(first_binary(conn)->bytes, 8); }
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
  static bool hint(const Sent &s) { return meta_at(s.bytes, 0).starts_with("{\"type\":\"resource_"); }
  const Sent *first_binary(std::uint32_t conn) const {
    for (const Sent &s : transport.sent) if (s.kind == Sent::Binary && s.conn == conn) return &s;
    return nullptr;
  }
};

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
  check(demand("decoded,astc", "astc").cases == 0, "decoded ahead of ASTC wants nothing");
  check(demand(kAstcOffer, "bptc").cases == 0 && demand("block,uastc,decoded", "astc").cases == 0,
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
    rig.join(2, kAstcOffer, "astc");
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

void test_astc_live() {
  test_astc_demand();
  test_astc_cold_stream();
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
