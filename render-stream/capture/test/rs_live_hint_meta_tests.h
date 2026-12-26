// Textures with equal decoded bytes share a hash and may differ in what a resource_hint states. A
// live /24 connection must never have a hint in force that disagrees with a texture its state holds
// (render-stream.md "Resource hint and unhint records"; both decoders refuse it, `hint-meta`).
// Included by rs_live_test.cpp after its helpers, so both formation modes run it.
#ifndef GRC_RS_LIVE_HINT_META_TESTS_H
#define GRC_RS_LIVE_HINT_META_TESTS_H

namespace {

// What a hint or an image texture states besides its hash.
struct MetaShape {
  const char *source = nullptr;  // source_format; null: none
  int width = 4;
  int height = 4;
  std::vector<TextureVariant> variants{};
};

std::string meta_hash(int n) {
  char out[65];
  std::snprintf(out, sizeof out, "%064x", n);
  return out;
}

TextureVariant meta_variant(VariantEncoding encoding, char digit, const char *params = nullptr) {
  TextureVariant v;
  v.encoding = encoding;
  v.hash = std::string(64, digit);
  v.payload_bytes = 16;
  if (encoding == VariantEncoding::Block) {
    v.has_format = true;
    v.format = "DXT5";
  } else {
    v.has_format = true;
    v.format = "ASTC_4x4";
  }
  if (params != nullptr) {
    v.has_params = true;
    v.params = params;
  }
  return v;
}

// The golden state 1 plus the test's own textures (ids from 1000). Copies share unchanged entries,
// as the mirror's snapshots do.
struct MetaState {
  Captured captured = with_payloads(1);

  MetaState &put(int n, const MetaShape &shape = MetaShape(), int id = 0) {
    TextureEntry e;
    e.id = static_cast<std::uint32_t>(1000 + (id != 0 ? id : n));
    e.has_hash = e.has_format = true;
    e.hash = meta_hash(n);
    e.format = "RGBA8";
    e.has_source_format = shape.source != nullptr;
    if (shape.source != nullptr) e.source_format = shape.source;
    e.width = shape.width;
    e.height = shape.height;
    e.payload_bytes = 64;
    e.variants = shape.variants;
    captured.state.textures.set(e);
    captured.payloads[e.hash] =
        std::make_shared<grc::rs::PayloadBytes>(std::vector<std::uint8_t>(64, 1));
    for (const TextureVariant &v : shape.variants) {
      captured.payloads[v.hash] =
          std::make_shared<grc::rs::PayloadBytes>(std::vector<std::uint8_t>(16, 2));
    }
    return *this;
  }
  MetaState &drop(int n) {
    captured.state.textures.erase(static_cast<std::uint32_t>(1000 + n));
    return *this;
  }
};

struct HintMetaRig {
  FakeTransport transport;
  std::unique_ptr<Hub> hub;
  grc::rs::hints::Table table;
  std::vector<std::uint32_t> conns;  // in open order, as the hub's summaries
  std::map<std::uint32_t, std::uint64_t> transactions;
  std::uint64_t frame = 0;
  std::size_t read = 0;

  explicit HintMetaRig(const char *delivery_mode = nullptr) {
    Session tmpl = make_template(Delivery::OutOfBand);
    observe_multimesh_features(&tmpl.features);
    if (delivery_mode != nullptr) tmpl.resources.texture_delivery = {delivery_mode, false, ""};
    hub = std::make_unique<Hub>(&transport, LiveConfig(), tmpl);
    hub->set_hints(&table, grc::rs::hints::Sabotage::None);
  }

  void connect(std::uint32_t conn, const std::string &hello = synthetic_block_hello()) {
    conns.push_back(conn);
    hub->on_event(opened(conn), conn);
    hub->on_event(text(conn, hello), conn);
  }

  static grc::rs::hints::Source source(int n, const MetaShape &shape) {
    grc::rs::hints::Source s;
    s.rid = static_cast<std::uint64_t>(n);
    s.hint.hash = meta_hash(n);
    s.hint.format = "RGBA8";
    s.hint.has_source_format = shape.source != nullptr;
    if (shape.source != nullptr) s.hint.source_format = shape.source;
    s.hint.width = shape.width;
    s.hint.height = shape.height;
    s.hint.payload_bytes = 64;
    s.hint.variants = shape.variants;
    s.body = std::make_shared<grc::rs::PayloadBytes>(std::vector<std::uint8_t>(64, 1));
    for (const TextureVariant &v : shape.variants) {
      s.variant_bodies.emplace_back(
          v.hash, std::make_shared<grc::rs::PayloadBytes>(std::vector<std::uint8_t>(16, 2)));
    }
    return s;
  }
  // Entries of the table stay outside its captured state: the frame callback's `in_state` follows
  // the last publication, which need not be what a viewer holds.
  void hint(int from, const MetaShape &shape = MetaShape(), int to = 0) {
    for (int n = from; n <= std::max(from, to); ++n) table.add(source(n, shape));
    table.walk();
  }
  void unhint(int from, int to = 0) {
    for (int n = from; n <= std::max(from, to); ++n) table.remove(meta_hash(n));
    table.walk();
  }

  // One frame callback with `state`. Returns, per connection in `conns` order, what it was sent:
  // S session, T a transaction, h<n> a hint, u<n> an unhint. A connection in `ack` credits its
  // transaction.
  std::vector<std::string> step(const MetaState &state, std::set<std::uint32_t> ack_from) {
    auto snapshot = std::make_shared<Captured>(state.captured);
    snapshot->state.version = ProtocolVersion::V24;
    snapshot->state.frame = ++frame;
    hub->on_frame_shared(frame, frame * 16000000ULL, snapshot, frame, 0);
    hub->sync();
    std::map<std::uint32_t, std::string> out;
    std::set<std::uint32_t> sent_transaction;
    for (; read < transport.sent.size(); ++read) {
      const ::Sent &message = transport.sent[read];
      if (message.kind != ::Sent::Binary) continue;
      const std::string bytes(message.bytes.begin(), message.bytes.end());
      std::string token = "T";
      const bool unhint_record = has(bytes, "\"type\":\"resource_unhint\"");
      if (bytes.rfind("GRSO", 0) == 0) {
        token = "S";
      } else if (unhint_record || has(bytes, "\"type\":\"resource_hint\"")) {
        const std::size_t at = bytes.find("\"hash\":\"") + 8;
        token = (unhint_record ? "u" : "h") +
                std::to_string(std::stoul(bytes.substr(at, 64).substr(48), nullptr, 16));
      } else {
        sent_transaction.insert(message.conn);
      }
      std::string &line = out[message.conn];
      line += (line.empty() ? "" : " ") + token;
    }
    std::vector<std::string> lines;
    for (std::size_t i = 0; i < conns.size(); ++i) {
      const std::uint32_t conn = conns[i];
      if (sent_transaction.count(conn) != 0) ++transactions[conn];
      if (ack_from.count(conn) != 0 && transactions[conn] != 0) {
        hub->on_event(text(conn, ack(hub->summaries().at(i).stream_id, transactions[conn],
                                     "submitted")),
                      frame);
      }
      lines.push_back(out[conn]);
    }
    return lines;
  }
  std::string step(const MetaState &state) {
    return step(state, std::set<std::uint32_t>(conns.begin(), conns.end())).at(0);
  }
  void finish() { hub->finish(EndReason::Shutdown, frame + 1, (frame + 1) * 16000000ULL); }
};

// `prefix`<from> ... `prefix`<to>, space separated.
std::string tokens(char prefix, int from, int to) {
  std::string out;
  for (int n = from; n <= to; ++n) {
    out += (out.empty() ? "" : " ") + std::string(1, prefix) + std::to_string(n);
  }
  return out;
}

void expect_stream(const std::string &got, const std::string &want, const std::string &what) {
  check(got == want, what + ": sent '" + got + "', want '" + want + "'");
}

// A hint from one texture, and a transaction naming another of the same hash that states something
// else: the unhint goes ahead of that transaction, and the hash is not hinted there again.
void test_hint_meta_conflict() {
  struct Case {
    const char *name;
    MetaShape hinted;
    MetaShape other;
  };
  const Case cases[] = {
      {"compressed first", {"DXT5"}, {nullptr}},
      {"plain first", {nullptr}, {"DXT5"}},
      {"another size", {nullptr, 4, 4}, {nullptr, 8, 2}},
      {"another block variant",
       {nullptr, 4, 4, {meta_variant(VariantEncoding::Block, 'b')}},
       {nullptr, 4, 4, {meta_variant(VariantEncoding::Block, 'c')}}},
  };
  for (const Case &c : cases) {
    for (const bool first_stays : {true, false}) {
      const std::string name = std::string("hint meta, ") + c.name +
                               (first_stays ? "" : ", the hinted texture freed");
      HintMetaRig rig;
      rig.hint(1, c.hinted);
      rig.connect(1);
      MetaState state;
      expect_stream(rig.step(state), "S T h1", name);
      if (first_stays) {
        state.put(1, c.hinted, 1);
        expect_stream(rig.step(state), "T", name + ": the agreeing texture");
        state.put(1, c.other, 2);
      } else {
        state.put(1, c.other, 2);
      }
      expect_stream(rig.step(state), "u1 T", name + ": the disagreeing texture");
      check(rig.hub->unhints_sent() == 1, name + ": the unhint is counted");
      const auto events = rig.hub->take_hint_events();
      check(events.size() == 2 && !events[0].unhint && events[1].unhint &&
                events[1].hash == meta_hash(1) && events[1].frame == rig.frame,
            name + ": the evidence lists the hint, then the unhint");
      expect_stream(rig.step(state), "T", name + ": not hinted again");
      expect_stream(rig.step(MetaState()), "T", name + ": nor once no texture names it");
      // The entry leaves; a later one of the hash is a new candidate.
      rig.unhint(1);
      expect_stream(rig.step(MetaState()), "T", name + ": nothing left to unhint");
      rig.hint(1, c.other);
      expect_stream(rig.step(MetaState()), "T h1", name + ": a new entry is hinted");
      rig.finish();
    }
  }
}

// Mandatory unhints ignore the per-callback cap and count towards it.
void test_hint_meta_many() {
  namespace hints = grc::rs::hints;
  HintMetaRig rig;
  rig.hint(1, {"DXT5"}, 70);
  rig.connect(1);
  MetaState state;
  expect_stream(rig.step(state), "S T " + tokens('h', 1, 64), "hint meta: a full allowance");
  expect_stream(rig.step(state), "T " + tokens('h', 65, 70), "hint meta: the rest");
  rig.hint(71, {}, 80);
  for (int n = 1; n <= 70; ++n) state.put(n);
  expect_stream(rig.step(state), tokens('u', 1, 70) + " T",
                "hint meta: 70 unhints ahead of the transaction, none put off");
  expect_stream(rig.step(state), "T " + tokens('h', 71, 80), "hint meta: the hints waited");
  rig.finish();

  // Fewer mandatory unhints leave the rest of the allowance to the ordinary records.
  HintMetaRig capped;
  capped.hint(1, {"DXT5"}, 20);
  capped.connect(1);
  MetaState scene;
  capped.step(scene);
  capped.unhint(11, 20);
  capped.hint(101, {}, 170);
  for (int n = 1; n <= 10; ++n) scene.put(n);
  expect_stream(capped.step(scene),
                tokens('u', 1, 10) + " T " + tokens('u', 11, 20) + " " + tokens('h', 101, 144),
                "hint meta: the ordinary cap counts the mandatory unhints");
  expect_stream(capped.step(scene), "T " + tokens('h', 145, 170), "hint meta: the next callback");
  capped.finish();
}

// A hint is compared with what its viewer holds, which a viewer without credit has not moved: a
// later patch would not restate the unchanged texture, so the hint must not go out.
void test_hint_meta_viewer_behind() {
  HintMetaRig rig;
  rig.connect(1);
  rig.connect(2);
  MetaState with;
  with.put(1);
  const MetaState without = [&with] {
    MetaState s = with;
    s.drop(1);
    return s;
  }();
  auto sent = rig.step(with, {1, 2});
  check(sent == std::vector<std::string>{"S T", "S T"}, "hint meta: both viewers hold the texture");
  sent = rig.step(with, {1});
  check(sent == std::vector<std::string>{"T", "T"}, "hint meta: the second stops crediting");
  sent = rig.step(without, {1});
  check(sent == std::vector<std::string>{"T", ""}, "hint meta: it misses the removal");
  rig.hint(1, {"DXT5"});
  sent = rig.step(without, {1});
  expect_stream(sent[0], "T h1", "hint meta: the viewer that saw the removal");
  expect_stream(sent[1], "", "hint meta: the viewer that still holds the texture");
  rig.step(without, {1, 2});  // the second credits its old transaction
  sent = rig.step(with, {1, 2});
  expect_stream(sent[0], "u1 T", "hint meta: the texture returns to the first viewer");
  expect_stream(sent[1], "T", "hint meta: the second viewer's stream states nothing new");
  rig.finish();
}

// Each viewer has its own hints: one that joins beside the disagreeing texture gets none of it.
void test_hint_meta_late_join() {
  HintMetaRig rig;
  rig.hint(1, {"DXT5"});
  rig.connect(1);
  MetaState with;
  with.put(1);
  expect_stream(rig.step(MetaState()), "S T h1", "hint meta: the first viewer");
  expect_stream(rig.step(with), "u1 T", "hint meta: its conflict");
  rig.connect(2);
  auto sent = rig.step(with, {1, 2});
  expect_stream(sent[1], "S T", "hint meta: a viewer joining beside the texture");
  sent = rig.step(with, {1, 2});
  expect_stream(sent[1], "T", "hint meta: and it stays unhinted there");
  rig.connect(3);
  sent = rig.step(MetaState(), {1, 2, 3});
  expect_stream(sent[2], "S T h1", "hint meta: a viewer joining without it");
  sent = rig.step(with, {1, 2, 3});
  expect_stream(sent[2], "u1 T", "hint meta: then its conflict");
  expect_stream(sent[0], "T", "hint meta: nothing more for the first viewer");
  rig.finish();
}

// The comparison is with the hint as each viewer got it: with or without the ASTC variants.
void test_hint_meta_astc_view() {
  HintMetaRig rig("astc");
  const MetaShape first{nullptr, 4, 4, {meta_variant(VariantEncoding::Astc, 'a', "one")}};
  const MetaShape other{nullptr, 4, 4, {meta_variant(VariantEncoding::Astc, 'd', "two")}};
  rig.hint(1, first);
  auto astc = hello24();
  astc.replace(astc.find("\"decoded\"") + 1, 7, "block,astc,decoded");
  astc.replace(astc.find("\"rgba8\"") + 1, 5, "astc");
  rig.connect(1, astc);
  rig.connect(2);
  auto sent = rig.step(MetaState(), {1, 2});
  check(sent == std::vector<std::string>{"S T h1", "S T h1"}, "hint meta: both viewers are hinted");
  MetaState state;
  state.put(1, other);
  sent = rig.step(state, {1, 2});
  expect_stream(sent[0], "u1 T", "hint meta: the ASTC viewer was hinted the other ASTC body");
  expect_stream(sent[1], "T", "hint meta: the viewer without ASTC was told neither");
  rig.finish();
}

// A refresh changes the entry and sends nothing: what counts is the record the viewer got.
void test_hint_meta_refresh() {
  HintMetaRig rig;
  const MetaShape first{nullptr, 4, 4, {meta_variant(VariantEncoding::Block, 'b')}};
  const MetaShape later{nullptr, 4, 4, {meta_variant(VariantEncoding::Block, 'c')}};
  rig.hint(1, first);
  rig.connect(1);
  expect_stream(rig.step(MetaState()), "S T h1", "hint meta: hinted before the refresh");
  auto refreshed = HintMetaRig::source(1, later);
  rig.table.refresh(meta_hash(1), 2, {}, refreshed.hint.variants,
                    std::move(refreshed.variant_bodies));
  MetaState state;
  state.put(1, first, 1);
  expect_stream(rig.step(state), "T", "hint meta: a texture agreeing with the record sent");
  state.put(1, later, 2);
  expect_stream(rig.step(state), "u1 T", "hint meta: a texture agreeing with the entry only");
  rig.finish();
}

// A withdrawn hash is held back for its entry only. An entry that replaces it is a new candidate,
// also when the cap ended the walk that would have seen the first one gone.
void test_hint_meta_replaced_entry() {
  HintMetaRig rig;
  rig.hint(1, {"DXT5"}, 66);
  rig.connect(1);
  MetaState with;
  with.put(66);
  rig.step(MetaState());
  expect_stream(rig.step(MetaState()), "T h65 h66", "hint meta: all hinted");
  expect_stream(rig.step(with), "u66 T", "hint meta: the last one withdrawn");
  const MetaShape later{"DXT5", 4, 4, {meta_variant(VariantEncoding::Block, 'b')}};
  auto refreshed = HintMetaRig::source(66, later);
  rig.table.refresh(meta_hash(66), 2, {}, refreshed.hint.variants,
                    std::move(refreshed.variant_bodies));
  expect_stream(rig.step(MetaState()), "T", "hint meta: a refresh is the same entry");
  rig.unhint(1, 66);
  expect_stream(rig.step(MetaState()), "T " + tokens('u', 1, 64),
                "hint meta: the cap ends the walk");
  rig.hint(66);
  expect_stream(rig.step(MetaState()), "T u65 h66", "hint meta: the replacing entry is hinted");
  rig.finish();
}

// A stream with hints and no two textures of one hash that disagree keeps its bytes: the digest of
// every message of a fixed run, pinned from the hub before it judged hints at all. Only the random
// stream ids are left out. Re-pin it only with a deliberate change to what these messages say.
void test_hint_meta_bytes_unchanged() {
  HintMetaRig rig;
  rig.hint(1, {"DXT5"});
  rig.hint(2, {}, 70);
  rig.connect(1);
  MetaState state;
  rig.step(state);
  rig.step(state);
  state.put(1, {"DXT5"});
  rig.step(state);
  rig.unhint(2, 5);
  state.put(10);  // hinted already, and agreeing
  rig.step(state);
  rig.hint(71, {}, 75);
  rig.connect(2);  // joins beside both textures
  rig.step(state, {1, 2});
  state.drop(10);
  rig.step(state, {1, 2});
  rig.finish();
  std::string all;
  for (const ::Sent &message : rig.transport.sent) {
    std::string bytes(message.bytes.begin(), message.bytes.end());
    if (const auto at = bytes.find("\"stream_id\":\""); at != std::string::npos) {
      bytes.replace(at + 13, 32, 32, '0');
    }
    if (bytes.find("\"type\":\"end\"") != std::string::npos) {
      // The measured times also move the record's length prefix.
      bytes.erase(0, bytes.find('{'));
      for (const char *key :
           {"\"encode_ns_total\":", "\"snapshot_ns_total\":", "\"diff_ns_total\":"}) {
        const auto at = bytes.find(key);
        check(at != std::string::npos, std::string("the end record has ") + key);
        if (at == std::string::npos) continue;
        const auto from = at + std::strlen(key);
        bytes.erase(from, bytes.find_first_not_of("0123456789", from) - from);
      }
    }
    all += std::to_string(message.conn) + ":" + std::to_string(message.kind) + ":" +
           std::to_string(bytes.size()) + ":" + bytes;
  }
  const std::string digest =
      grc::sha256_hex(reinterpret_cast<const std::uint8_t *>(all.data()), all.size());
  check(digest == "11a45964f81b1501520f10a623e7c777aed99e2d24d21fa153754ae15dd26cb6", "the pinned hint run's messages: " + digest);
}

void test_hint_meta() {
  test_hint_meta_conflict();
  test_hint_meta_many();
  test_hint_meta_viewer_behind();
  test_hint_meta_late_join();
  test_hint_meta_astc_view();
  test_hint_meta_refresh();
  test_hint_meta_replaced_entry();
  test_hint_meta_bytes_unchanged();
}

}  // namespace

#endif  // GRC_RS_LIVE_HINT_META_TESTS_H
