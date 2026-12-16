#!/usr/bin/env bash
# Gate 8 runner: drives the gate 8 fixtures through the legs
# for the groups that have landed, then runs check-gate8.ts.
#
#   bash run-gate8.sh --extension /abs/path/render_stream_capture.gdextension \
#     --calibration /abs/path/record.json [--binary /abs/path/linux_release.x86_64] [--out DIR] \
#     [--legs g8t]
#
# --extension and --calibration are required; without them the runner refuses before doing
# anything. --binary defaults to the pinned 4.5.1 release template. --out defaults to
# artifacts/render-stream/gate8/<UTC>/ and must not already hold files. --legs selects leg groups
# (comma-separated); the default is every group whose increment has landed:
#
#   g8t (G8t, Q3: host decode of block-compressed textures, fixtures/gate8-tex): the import (the
#       pinned editor writes the synthetic sources, make_sources.gd, and VRAM-compresses them into
#       S3TC/BPTC and ETC2/ASTC variants: release templates cannot encode), the decode oracle (a
#       separate headless template process decoding every .ctex with Image.decompress), a headless
#       /8 capture under GRC_TEXTURE_DECODE=engine (both sinks and the store), the
#       GRC_TEXTURE_DECODE=off control capture (default /6, today's refusals), the perturb-decode
#       sabotage capture; then, rendered, the `reference` (the oracle's CPU-decoded payloads drawn
#       as plain textures), `reference-hw` (the .ctex sampled by the GPU or GLES3's own fallback:
#       an informative band), the native receiver on the full and the patch sink, and the receiver
#       on the sabotage capture; last the decode-cost timing group (decode-cost/oracle-timing:
#       best-of-3 Image.decompress of the 2048x2048 cost textures; decode-cost/capture: the hook's
#       own decode/copy/hash times on them), each under the exclusive quiet lock (timing_leg).
#       G8kw adds, headless: workers/capture (capture/ again under GRC_TEXTURE_WORKERS=2 with every
#       copy on a worker and each job delayed, so publication is held back) and its fault leg
#       workers/sabotage-publish-before-ready/capture; and, in the timing group,
#       decode-cost/capture-workers (the cost textures at 2 workers: the calling thread's hook_ns).
#   g8a (G8a, Q2: arm-time adoption of canvases, layers and items, fixtures/gate8-adopt; every leg
#       under g8a/): the editor import of the fixture and the receiver; headless /8 captures under
#       GRC_UNKNOWN_ITEM=skip of `born` (main scene born.tscn, armed in the loader's _enter_tree:
#       every object created armed), `born-adopt` (the same with GRC_ADOPT=arm: nothing to adopt),
#       `late` (adopt.tscn as the main scene, armed at fixture frame K=12 with GRC_ADOPT=arm) and
#       `late-strict` (late without skip: the residue's pre-existing-object), `late-thread` (late,
#       loaded from a worker thread: the stream refuses adopt-thread), and the three walk
#       sabotages (adopt-skip-state, adopt-no-redraw, adopt-skip-layers); then, rendered, the
#       unarmed `reference` and the native receiver on born, late (full and patch sinks) and each
#       sabotage capture, shooting the four checkpoints. G8r (D6, D7: pre-arm textures, meshes and
#       glyph atlases adopted lazily) extends the same group: the sources step (make_sources.gd
#       writes the two imported textures), GRC_TEXTURE_DECODE=engine on every capture,
#       `late-workers` (late at GRC_TEXTURE_WORKERS=2, every copy on a delayed worker) and the
#       three GRC_ADOPT_FAULT captures (no-resources, atlas-from-dummy, claim-current), the first
#       two also through the receiver.
#       LS1: `standby` (GRC_MODE=standby, the loader's frame-4 churn, never
#       armed: standby-hot-zero, registry-live-bound against the loader's own creates) and its two
#       sabotages, `sabotage-standby-full-table` and `sabotage-standby-drop-tracked`
#       (GRC_STANDBY_FAULT); the validation-log-cost group adds `n` (no extension) and `s`
#       (GRC_MODE=standby) for `idle-parity`.
#   g8h (G8h, Q4: the presentation size at a late arm, fixtures/gate8-size; every leg under g8h/):
#       the fixture and receiver imports; headless /8 captures under GRC_UNKNOWN_ITEM=skip of `born`
#       (armed at birth, GRC_ROOT_SIZE=presentation:640x360), `late` (armed at frame K=12 with
#       GRC_ADOPT=arm and the same policy: the 64x64 host is resized after adoption),
#       `late-observe` (late without the policy: the degenerate control) and the sabotage
#       size-before-adopt under skip and under strict; then, rendered at 640x360, the unarmed
#       `reference` the native receiver on born, late (full and patch sinks), the sabotage and the observe control.
#   g8f (G8f, D9: float texture payloads end to end, fixtures/gate8-tex's gate8_float scene; every leg
#       under g8f/): STS2's small curve, gradient and loader-thread image textures as shader inputs.
#       The import (shared with g8t), then headless /8 captures under GRC_TEXTURE_DECODE=engine with
#       every float format in GRC_RESOURCE_FORMATS (`capture`, both sinks and the store), the same
#       with every copy on a texture worker (`workers/capture`), the default-formats control
#       (`capture-default`: floats stay refused), a /6 sink asking for floats (`refused-v6`) and the
#       perturb-decode sabotage; then, rendered, the `reference` (the hdr textures as the fixture's own
#       headless Image.decompress wrote them) and the native receiver on the full sink, the patch sink and the
#       sabotage capture.
#   g8m (G8m, Q5, D11, D12: pre-arm materials and shaders, fixtures/gate8-mat; every leg under g8m/):
#       the fixture and receiver imports; headless /8 captures under GRC_UNKNOWN_ITEM=skip of `born`
#       (main scene born.tscn, armed in the loader's _enter_tree) and `late` (mat.tscn armed at
#       K=12 with GRC_ADOPT=arm: its ShaderMaterials, CanvasItemMaterials, shaders, a texture
#       parameter, a shader default texture and an instance parameter are adopted at arm or at the
#       next frame boundary), the two Q5 sabotages (adopt-raw-shader-code, adopt-skip-params) and
#       the GRC_ADOPT_FAULT=no-include-path capture (the typed shader-adopt-include); then, rendered,
#       the unarmed `reference` with gate 5.5's material oracle (RS_FIXTURE_MATERIAL_LOG) and the
#       native receiver on born, late (full and patch sinks) and the no-include-path capture.
#       LAR3: `deferred/capture` (mat.tscn,
#       the extension loaded in the loader's _enter_tree and armed at K=12 with
#       GRC_ARM_DEFER_FRAMES=11: every shader and material adopted from the registry, no getter),
#       the `sabotage-registry-off/capture` (GRC_ADOPT_FAULT=registry-off: nothing recorded, the
#       deferred arm behaves load-late; fails mat-registry-source) and
#       `sabotage-registry-skip-params/capture` (registry-skip-params: material_set_param not
#       recorded; fails param-parity), and the native `deferred/receiver` and
#       `deferred/receiver-patch` beside the late ones.
#   g8kp (G8kp, `passthrough`; fixtures/gate8-tex; every leg
#       under g8kp/): the import and oracle (shared with g8t when both run; the oracle also writes
#       each .ctex's block bytes as <name>.<family>.block.grt1), then headless /9 captures under
#       GRC_TEXTURE_DECODE=engine GRC_TEXTURE_DELIVERY=passthrough (`capture`, full and patch
#       sinks and the store), the same at GRC_TEXTURE_WORKERS=2 (`workers/capture`: the block
#       variant hashed on the worker) and `refused-basis/capture` (basis-etc1s at /9, since G8ku:
#       the typed refusal); then, rendered, `reference` and `reference-hw` (as g8t's) and the native receiver
#       on the full sink (`receiver`, default texture_encodings block,decoded with the GPU's
#       families), the patch sink (`receiver-patch`) and with s3tc,bptc,rgtc masked
#       (`receiver-masked`); last, client-replay-check.ts replays the fixture captured at /11
#       through the production client in headless Chromium (unmasked, BC masked, and the
#       ignore-format-mask sabotage, which masks just the outgoing capability offer).
#   g8kc (G8kc, : the persisted host texture cache, the prepare step
#       and the texture_set_path hook; fixtures/gate8-tex; every leg under g8kc/, all headless): the
#       import and oracle (shared), then /9 passthrough captures with GRC_TEXTURE_DECODE=engine:
#       `off/capture` (no cache directory: the control), `cold/capture` (an empty cache directory:
#       every decode is derived and stored), `warm/capture` (the same directory, a second session),
#       `warm-workers/capture` (the same at GRC_TEXTURE_WORKERS=2), `prepare/` (scripts/prepare-
#       textures.sh over the fixture's imported .ctex files into a second, empty directory) and
#       `prepared/capture` (a session on that directory), `bounded/capture` (a byte budget) and
#       `sabotage-corrupt/{capture,after/capture}` (a copy of the warm cache with a flipped byte, a
#       truncated file and a deleted file, then the session after the repair), and (G8ku)
#       `uastc-cold/capture` and `uastc-warm/capture` (fixtures/gate8-basis under basis-uastc twice
#       on one directory: the second session runs zero UASTC encodes). The cache
#       directories live under $XDG_CACHE_HOME (or ~/.cache) and are removed at exit.
#   g8l (G8g, D14: render-stream/8 live; every leg under g8l/<fixture>/): one live leg per fixture
#       (tex, float, adopt, size, mat), each a headless live host with its /8 file sink under the
#       fixture's gate 8 policy, a rendered live receiver at RS_RECEIVER_PROTOCOL=8 and the same
#       receiver replaying the host's file sink; plus `proxy` (tex through lib/reverse-proxy.ts, an
#       HTTP/1.1 reverse proxy: the WebSocket and every GET through a server in front of the
#       listener, D14).
#       Native only, headless: lan, ext (CAR6), trk (TRK2: fixtures/track-input, a RenderStreamTrack
#       receiver and the gsw-input injector under lib/track-input-client.ts, four sabotage legs),
#       inject (TRK6: GRC_LIVE_TRACK_INPUT_INJECT=reference on fixtures/track-inject and
#       track-inject-addon, the same client and checks, plus config, refusal and two sabotage legs)
#       api (fixtures/live-swap: a two-round singleton lifecycle (arm, disarm, arm again), bind
#       failure with a cancelled re-arm, a loader-thread leg across both disarms, and three faults),
#       and wss. G8L_ONLY=ext,api,trk,inject selects headless legs (a local iteration knob).
#       The api legs run in real time; they are never fast-frame eligible.
#   g8ku (G8ku, `basis-uastc`; fixtures/gate8-basis;
#       every leg under g8ku/): the fixture import; headless /9 captures under
#       GRC_TEXTURE_DECODE=engine GRC_TEXTURE_DELIVERY=basis-uastc GRC_TEXTURE_ENCODE_WAIT_FRAME=12
#       (`capture`: the lazy uastc variants publish at frame 12, full and patch sinks and the store),
#       the same at GRC_TEXTURE_WORKERS=2 (`workers/capture`) and with GRC_TEXTURE_ENCODE_FAULT=
#       perturb-ktx2 (`sabotage-perturb-ktx2/capture`); then, rendered, `reference`
#       (the procedural fixture), `reference-oracle` (every stored KTX2 through
#       Image.load_ktx_from_buffer on this GPU: oracle.json, the CPU decodes, and from step 1 the
#       uastc textures drawn from them), `reference-oracle-hw` (the same drawing the oracle's
#       transcoded blocks, sampled by the GPU), the native receiver with `keep` (`receiver`),
#       `upgrade` (`receiver-upgrade`, transcodes hashed) and on the perturbed store
#       (`sabotage-perturb-ktx2/receiver`, which must refuse), and `live/{host,receiver}` (a /9
#       basis-uastc host without the wait knob, the receiver at RS_RECEIVER_PROTOCOL=9, and a GET of
#       one KTX2 with Accept-Encoding: zstd, `live/host/ktx2-get.*`).
#   g8c (P3-CT, : images drawn only through a CanvasTexture's
#       diffuse, fixtures/gate8-ct; every leg under g8c/): the fixture and receiver imports; then,
#       in one private 640x360 gamescope, the unarmed `reference`, the /8 `capture` on that
#       RENDERED host (a headless host's dummy storage allocates no canvas texture;
# both sinks and the store; its own shots too), and the native
#       receiver on the full and patch sinks (`receiver`, `receiver-patch`). HSD (render-stream-12.md
#       "Headless defaults (HSD)"): before the gamescope, two HEADLESS /12 captures of the same
#       fixture, the streaming seat's shape: `headless/capture` with the headless defaults (the
#       canvas-texture shim arms by itself) and `headless-off/capture` with all three compensations
#       off (the pre-HSD control); in the gamescope the /12 native receiver on each (`headless/
#       receiver`, `headless/receiver-patch`, `headless-off/receiver`).
#   g8cg (CG1, render-stream-10.md: clip_children, CanvasGroup and BackBufferCopy carried on /10,
#       fixtures/gate8-cg; every leg under g8cg/): the fixture and receiver imports; headless captures
#       of the fixture armed at birth at /10 (`capture`, GRC_STREAM_VERSION=10: both sinks, the
#       store) and at /9 (`capture-v9`, the negative control: the pre-/10 wire), and the late arm
#       (`late/capture`: armed at fixture frame 12 with GRC_ADOPT=arm, /10, GRC_UNKNOWN_ITEM=skip);
#       then, in one private 640x360 gamescope, the unarmed `reference` and `reference-repeat`, the
#       native receiver on the /10 full and patch sinks (`receiver`, `receiver-patch`), on the /9
#       capture (`receiver-v9`), on the late capture (`late/receiver`), and the two receiver
#       sabotages on the /10 full sink (`sabotage-drop-canvas-group/receiver`,
#       `sabotage-full-backbuffer-copy/receiver`, RS_RECEIVER_SABOTAGE).
#   g8w11 (W11b, render-stream-11.md: the capture side of /11; every leg under g8w11/, headless
#       captures only, both sinks): imports of fixtures/gate6-scene and fixtures/gate5-mesh; at
#       GRC_STREAM_VERSION=11 and GRC_RESOURCE_INLINE_MAX_BYTES=4096, fixtures/capture-scale shrunk
#       to 600 items (`scale/capture`; sabotages cv-churn, stale-dynamic and perturb-vertex under
#       `scale/sabotage-*`), fixtures/gate6-scene animate (`scene/capture`, auto; `scene/off`,
#       GRC_MESH_DYNAMIC=off, where MS's poses recur every 90 frames;
#       `scene/sabotage-keep-carried`, off plus keep-carried) and fixtures/gate5-mesh
#       (`mesh/capture`). The checker validates every recording through the TypeScript validator
#       and rs-core-check, and judges dyn-wire, dyn-classify, carried-equals-names,
#       resend-on-return and the stable content_version (lib/gate8-w11-checks.ts). W11c adds
#       `scale/off` (/11, GRC_MESH_DYNAMIC=off), the /10 twins `scale/v10`, `scene/v10` and
#       `mesh/v10`. W11d adds the native receiver on those captures and sabotages, judged
#       by lib/gate8-w11-native-checks.ts. `coding/native` runs a native receiver live at /11
#       beside an uncoded one.
#       W13b adds /13 (render-stream-13.md "As built (W13b)"): `scale13/capture` (/13 file sinks;
#       sabotage `scale13/sabotage-perturb-vertex`), `mesh13/capture`, their /12 twins
#       `scale13/v12` and `mesh13/v12`, and the coding legs at /13 under `coding13/` (Node viewers
#       un-predicting each transaction; `live` with a /12 viewer beside them; host sabotage
#       `sabotage-predict-stale`), judged by lib/gate8-w13-checks.ts.
#   g8tag (TAG1, : item identity, `item_meta` at /13,
#       fixtures/tag-scene; every leg under g8tag/): the fixture import; then headless hosts armed
#       late with GRC_ADOPT=arm and GRC_UNKNOWN_ITEM=skip at /13 under GRC_ITEM_META (all six
#       names), each writing the fixture's oracle (RS_FIXTURE_TAG_LOG) and the capture's id log
#       (GRC_ITEM_META_LOG), with lib/coding-receiver.ts viewers: `live` (A and B ask the same
#       identity, C asks nothing, D joins late), `reconnect` (E closes after 60 transactions, F
#       connects after it: a fresh session; the listener takes at most 4 connections),
#       `resync` (drop-message: the coded viewer resyncs and its full carries a full record),
#       `refused` (GRC_ITEM_META=class: one viewer refused, one granted `class` only), `file` (no
#       viewer: both /13 file sinks carry the records, GRC_ITEM_META_FILE*), `grant-off` (the
#       grant set, nobody asks: the host resolves nothing) and the GRC_ITEM_META_SABOTAGE legs
#       `sabotage-{in-shared,before-ready,skip-full,id-off-by-one}`. Judged by
#       lib/gate8-tag-checks.ts.
#   g8id14 (ID3, render-stream-14.md, : item_meta v2, the
#       `instance_id` and `mouse_filter` columns and re-stamped rows; every leg under g8id14/): the
#       imports (tag-scene, gate6-scene); then fixtures/tag-scene hosts under RS_FIXTURE_TAG_V2 (filter
#       flips at steps 40 and 50, a recursive disable at 60), armed late as g8tag at /13 with the
#       full v2 grant and disarmed after 450 armed frames (GRC_DISARM_AFTER_FRAMES; the fixture dumps
#       again at its quit), with lib/coding-receiver.ts viewers at /14 (and /13): `live` (A, B ask v2,
#       C at /13 asks nothing, D joins after step 60), `reconnect` (E closes after 60 transactions, F
#       connects after it), `one` (A), `sweep0` and `sweep4` (GRC_ITEM_META_SWEEP), `file` (both /14
#       file sinks with the v2 fields, no viewer); the pure path at /13 on capture-scale and
#       gate6-scene (`pure/<fx>-{off,grant}/capture`: run_capture's file sinks with no grant and with
#       the v2 grant; `pure/<fx>-live-{off,grant}`: live, a /13 viewer asking nothing, one asking /13
#       fields and one asking v2 names at /13, refused); and the GRC_ITEM_META_SABOTAGE legs
#       `sabotage-{restamp-skip (SWEEP=0),raw-filter (SWEEP=4),instance-of-root,leak-connections}`
#       and `sabotage-v2-at-13` (pure/scale-live-grant's config). G8ID14_ONLY_PURE=1 runs the imports
#       and the pure legs only (the merge-base regression), G8ID14_ONLY_BURST=1 the non-timing
#       tag-burst and sabotage-mirror-cap-default pair, G8ID14_ONLY_COST=1 the `id-cost` timing
#       group only. Judged by lib/gate8-id14-checks.ts.
#   g8tag2 (TAG2, : the GSW client's extension API and
#       override table; every leg under g8tag2/): the fixture import and the client core
#       (packages/render-stream-client/scripts/build-web.sh into g8tag2/core); then per leg one headless
#       fixtures/tag-scene host at /13 (armed late with GRC_ADOPT=arm and GRC_UNKNOWN_ITEM=skip, as g8tag;
#       GRC_ITEM_META=scene,path,meta, RS_FIXTURE_TAG_START=60, the frame held until the page's hello) and scripts/client-ext-check.ts, the client package
#       with one test extension in the pinned headless Chromium: `base` and `variant-{moved,scaled,
#       hidden,tinted}` (RS_FIXTURE_TAG_VARIANT, no extension), `ext-{moved,scaled,hidden,tinted}`
#       and `identity` (the base scene, the extension making the variant's change by tag), `redraw`
#       (a 20-frame animated lift while the host sleeps 3 s at step 100: no transaction), `dispose` (three mounts, RSS after each
#       dispose) and the sabotage legs `sabotage-override-{no-inherit,fast-path-miss,no-damage}`
#       (the core's start options carry the sabotage). Judged by lib/gate8-tag2-checks.ts.
#   g8id (ID2, : the client's Godot tree-order pick; every
#       leg under g8id/): the fixture import and the client core (build-web.sh into g8id/core); then per
#       leg one headless tag-scene host as g8tag2's but with RS_FIXTURE_TAG_PICK (pick.gd: one case per
#       pick rule, the fixture's own pick on a 24x16 grid as the oracle, RS_FIXTURE_TAG_PICK_LOG) and
#       client-ext-check.ts with the `pick` extension (the fixture's filters stated, pickOrder("tree"))
#       or `pick-default` (the same filters, no pickOrder), and the sabotage legs
#       `sabotage-pick-{draw-order,no-rect,no-clip}`. Judged by lib/gate8-id-checks.ts.
#   g8mm (PM1, render-stream-11.md "As built (PM1)": multimesh on /11, the capture side only,
#       fixtures/gate8-mm; every leg under g8mm/): the fixture import and rs-core-check's build;
#       then, in one private 640x360 gamescope (a headless host never runs frame_pre_draw, so a
#       CPUParticles2D never calls multimesh_set_buffer there), every capture at --fixed-fps 60 on
#       the RENDERED host with both sinks, the store, the hook log and the fixture's frame log
#       (mm-frames.jsonl): `capture` (GRC_STREAM_VERSION=11), `capture-v10` (the negative control:
#       no multimesh on the wire), `sabotage-perturb-instance/capture` and
#       `sabotage-stale-buffer/capture` (GRC_SABOTAGE at frame 30); last the headless /11
#       `headless/capture`, whose hook log documents the headless case (script-driven multimeshes
#       set buffers, CPUParticles2D and frame_pre_draw never do). PM2 adds, in the same gamescope
#       after the captures, the unarmed `reference` and `reference-repeat` (--fixed-fps 60, shots at
#       each settle frame and the frame before), and the native receiver: `receiver` and
#       `receiver-patch` (the /11 sinks, with state dumps), `receiver-v10` (the /10 control),
#       `sabotage-undrawn-multimesh/receiver` (the pre-PM2 planner),
#       `sabotage-ignore-identity-transform/receiver` (UIT: the pre-UIT receiver) and
#       `sabotage-{perturb-instance,stale-buffer}/receiver-patch` (PM1's sabotaged patch sinks).
#       LAR2, in the same gamescope:
#       `deferred/capture` (loaded at birth, armed at frame 12: adopted from the registry),
#       `fault-no-resources/capture`, `sabotage-registry-off/capture` and
#       `sabotage-registry-mm-stride/capture` (deferred, GRC_ADOPT_FAULT), `late/capture` (load-late:
#       every multimesh refused preload-multimesh), the native `deferred/receiver` and
#       `deferred/receiver-patch`; after `headless/capture`, `headless-deferred/capture` (the dummy
#       host). G8MM_ONLY_LATE=1 runs only the references, `capture`, those and `headless/capture`.
#       The production client replays both /11 sinks and four sabotage legs. Judged by
#       lib/gate8-mm-checks.ts and lib/gate8-mm-client-checks.ts.
#   g8res (LATE-RES, fixtures/gate8-res; every leg under g8res/): rendered captures in one private
#       640x360 gamescope, judged by lib/gate8-res-checks.ts. `late/capture` (armed at frame 12: the
#       pre-arm texture and items adopted, the pre-arm emitter refused preload-particles, its
#       process material keyed through the LATE-RES re-link), `deferred/capture` (LAR5: loaded at
#       birth, armed at frame 12 by GRC_ARM_DEFER_FRAMES=11: emitter and both process materials
#       adopted from the registry, unknown_material_keyed 0), `fault-no-resources/capture` and
#       `sabotage-registry-queue-drop/capture` (LAR6: deferred, GRC_ADOPT_FAULT=registry-queue-drop:
#       the off-main queue discarded, so the loader-thread texture is never adopted).
#   g8pt (PM5, render-stream-12.md "Fixture and checks (gate 8 group g8pt)": GPU particles on /12,
#       the capture side, fixtures/gate8-pt; every leg under g8pt/): the imports (gate8-pt,
#       gate8-mm, gate8-ptc, receiver) and rs-core-check's build; then, in one private 640x360 gamescope,
#       every gate8-pt capture at --fixed-fps 60 under GRC_ADOPT=arm (the node map the
#       particle_process_material builtin is read through) with both sinks, the store, the hook log
#       and the step log, every rendered leg to frame 120 (RS_FIXTURE_QUIT_FRAME): `capture`
#       (GRC_STREAM_VERSION=12), `sabotage-perturb-seed/capture` and `sabotage-drop-restart/capture`
#       (GRC_SABOTAGE at frame 30); PM6a: the unarmed `reference` and `reference-repeat` (fixture
#       shots at each settle frame, the frame before it, and tails 95 and 110), the native
#       `receiver` and `receiver-patch` on capture's sinks (RS_RECEIVER_PROTOCOL=12, --fixed-fps 60:
#       every emitter re-issued on the receiver's RenderingServer), the receiver sabotages
#       `sabotage-undrawn-particles/receiver` (the pre-PM6 planner) and
#       `sabotage-ignore-particle-emits/receiver`, and `sabotage-drop-restart/receiver-patch`;
#       then `capture-v11` (the negative control); last, headless:
#       `headless/capture` (GRC_HEADLESS_PARTICLES=off: every emitter RID()), `headless-shim/capture`
#       (the /12 headless default, HSD: the particles shim armed) and, on fixtures/gate8-mm,
#       `headless-pump/capture` (the default pump) and its control `headless-nopump/capture`
#       (GRC_PREDRAW_PUMP=0, all three compensations off). PM7 (render-stream-12.md
#       "As built (PM7)"), in the same gamescope after the PM6a legs: `late/capture` (armed at
#       fixture frame 12, RS_FIXTURE_ARM=late; LAR5: every pre-arm emitter is refused
#       preload-particles, so it equals the fault capture), `fault-no-particles/capture`
#       (late, GRC_ADOPT_FAULT=no-particles: the pre-PM7 capture), and the native
#       `fault-no-particles/receiver` (G8PT_ONLY_LATE=1
#       runs only the late legs, LAR4's and LAR5's and the references, a development knob). LAR4, in the same gamescope:
#       `deferred/capture` (loaded at birth, armed at frame 12 by GRC_ARM_DEFER_FRAMES=11: every
#       process material adopted from the registry with its real shader), `deferred-cmbt/capture`
#       (RS_FIXTURE_LATE_SHADER=1), `sabotage-registry-drop-binding/capture` (deferred,
#       GRC_ADOPT_FAULT=registry-drop-binding), the native `deferred/receiver`,
#       `deferred/receiver-patch` and `deferred-cmbt/receiver`; `late/capture` now exercises the
#       placeholder residual (the old fault-ppm-no-shader legs are gone); after the other headless
#       legs, `headless-deferred/capture` (the dummy host, process parameters = born's). LAR5
#       (the particles row): `sabotage-registry-off/capture` (deferred, GRC_ADOPT_FAULT=registry-off:
#       every emitter refused preload-particles) and `sabotage-registry-skip-particles/capture`
#       (deferred, GRC_ADOPT_FAULT=registry-skip-particles: emitters adopted with a fresh
#       emitter's configuration, drawing nothing), and the native
#       `sabotage-registry-drop-binding/receiver` and `sabotage-registry-skip-particles/receiver`
#       (`late/receiver` is gone: late adopts nothing). LS1: `sabotage-standby-no-draw/capture`
#       (deferred, GRC_STANDBY_FAULT=no-draw) fails standby-clock, which deferred/capture passes. PFB (render-stream-12.md "As
#       built (PFB)"), after the late legs, on fixtures/gate8-ptc: `ptc/reference-gl`,
#       `ptc/reference-fwdplus` (Forward+ on Vulkan), `ptc/capture` (armed /12 on the Forward+
#       host) and its gl_compatibility receivers `ptc/receiver`,
#       `ptc/sabotage-gl-particle-colors/receiver` and (PSE) `ptc/sabotage-no-subparticle-stub/receiver`
#       (G8PT_ONLY_PTC=1 runs only those). Judged by
#       lib/gate8-pt-checks.ts, lib/gate8-pt-receiver-checks.ts, lib/gate8-pt-late-checks.ts and
#       lib/gate8-ptc-checks.ts (run-gate7.sh
#       G8_FILE_LEGS).
#   g8htr (HTR, : GRC_HEADLESS_TEXTURE_RELEASE=on, the dummy rasterizer gets a
#       1x1 L8 placeholder for every captured VRAM-tier create; every leg under g8htr/): the
#       gate8-tex and gate8-adopt imports; headless gate8-tex captures `tex-default` (unset),
#       `tex-off`, `tex-on`, `tex-workers-on`, `tex-refused-on` (GRC_TEXTURE_DECODE=off), `tex-budget-on`
#       (the budget ends the stream before step 1), `invalid` (=maybe), the /9 passthrough pair
#       `tex-passthrough-{off,on}`; gate8-adopt `adopt-{born,late,deferred}-{off,on}`; the gate8-tex
#       deferred arm (GRC_ARM_DEFER_FRAMES=5, GRC_ADOPT=arm) `tex-deferred-{off,on}` and its fault
#       leg `sabotage-ignore-predicate` (GRC_HEADLESS_TEXTURE_RELEASE_FAULT), the omit-op leg
#       `sabotage-omit-create-on` (an armed omit-op on texture_2d_create);
#       `standby-always/capture` (always mode releases .ctex copies in standby), its negative
#       test `fault-always-ignore-predicate`, `tex-always` (registry off), and
#       `tex-refused-{adopt-on,always}` (armed, decode off); the non-timing RSS pairs
#       `cost-standby/{off,always}-<r>`; rendered,
#       `rendered-on` (the switch ignored, not-headless) and the native receivers of tex-off and
#       tex-on; last the htr-cost timing group (`cost/{off,on}-<r>`, the g8t cost variant, each
#       under the exclusive quiet lock). Judged by lib/gate8-htr-checks.ts.
#   g8tdr (TDR, : GRT1 texture bodies are zstd-coded
#       where they are built and the mirror and the served set hold only the coded body; every leg
#       under g8tdr/): the gate8-tex import; headless /9 captures with the stock delivery (block
#       variants) `sync/capture` (coded on the hook thread) and `sync-off/capture`
#       (GRC_HTTP_ENCODING=off: nothing coded), the live hosts `live/host` (/11, two texture workers,
#       hook log on, lib/null-receiver.ts as the viewer; three curl GETs of the largest texture,
#       get-{zstd,identity,lan}.*) and its fault leg `sabotage-at-rest-keep-identity/host`
#       (GRC_AT_REST_FAULT=keep-identity). Judged by lib/gate8-tdr-checks.ts.
#   g8sw (LS3, swap-cycle: the capture's teardown across disarms, GRC_SWAP_CYCLE on
#       fixtures/capture-scale with an in-process viewer, GRC_HTTP_ENCODING=off, 120 textures; every
#       leg under g8sw/): short/swap (GRC_SWAP_CYCLE=240:240:3, born, GRC_ADOPT=arm), short/control
#       (the same phases, GRC_MODE=standby, never arms) and the GRC_REARM_FAULT sabotages
#       short/sabotage-{keep-served,keep-listener,keep-hub,skip-mirror-reset}; last the swap-cycle
#       timing group (cycle/control, then cycle/swap: 1800:1800:10, real time, each under the
#       exclusive quiet lock; skipped on a remote runner). Judged by lib/gate8-swap-checks.ts.
#   g8re (LS3, re-arm: live-swap-design.md Q3's rearm-equivalence and ID3's re-arm round; every leg
#       under g8re/, headless): the gate8-adopt, gate8-tex and tag-scene imports; per fixture (adopt,
#       tex) a pair of /8 captures with file sinks: `<fx>/rearm` (run B: GRC_ADOPT=arm, armed at K1,
#       GRC_SWAP_CYCLE=<armed>:<idle>:2 on a fixed GRC_LIVE_LISTEN port, lib/null-receiver.ts
#       connected in arm 1, re-armed at K2 after the fixture changed while disarmed, arm 2 to the
#       quit) and `<fx>/once` (run A: the same env armed once at K2); then `id/host`, g8id14's live
#       tag-scene V2 host under GRC_SWAP_CYCLE=300:60:2 with RS_FIXTURE_TAG_DUMP_AT, a /14 viewer
#       asking the v2 fields in each arm (`id/arm1`, `id/arm2`). Also tex-htr: a /11 passthrough
#       texture pair with HTR, standby eviction and a path-less ImageTexture restore probe;
#       tex-htr-faults: reload-off, swap, swap-skip-verify and skip-htr-restore B-only legs.
#       tex-evict: the /11 texture pair with GRC_HEADLESS_TEXTURE_RELEASE=always;
#       tex-warm: B-only workers and warm-off legs with update/free probes after the second arm.
#       float-hold: float textures filled while in standby or disarmed, plus off-main fills in
#       standby and arm 1, compared across three arms against a born capture.
#       float-recover: refused float textures change inside arm 1, plus an off-main material
#       parameter naming a pre-arm texture, compared against a born capture.
#       G8RE_ONLY selects adopt,tex,id,tex-htr,tex-evict,tex-htr-faults,tex-warm,float-hold,float-recover.
#       Judged by lib/gate8-rearm-checks.ts.
#   g8hint (render-stream-15.md: resource hints and the texture size override, fixtures/hint-scene
#       armed late at frame 10 with GRC_ADOPT=arm; every leg under g8hint/): the import (sources,
#       fixture, receiver); headless /15 file-sink captures `honest/capture` and one per
#       GRC_HINT_SABOTAGE (`sabotage-hint-{unknown-hash,early-unhint,edited-path}/capture`); `live`,
#       the fixture as a live /15 host (`live/host`, its first armed publish held for the hello),
#       the native receiver at RS_RECEIVER_PROTOCOL=15 (`live/receiver`, headless) and a curl GET of
#       every hint as the host logs it (`live/host/probe.jsonl`); `v13/capture`, the same at /13;
#       then, rendered, the unarmed `reference` and the native replay receivers `honest/receiver`
#       and `v13/receiver` (the size override's control). Judged by lib/gate8-hint-checks.ts.
#   g8vp (render-stream-16.md: non-root viewport surfaces, fixtures/viewport-scene, armed at birth or
#       late at frame 12 through the capture's API; every leg under g8vp/<leg>/capture): the fixture
#       import; headless /16 file-sink captures `born` (res://born.tscn, GRC_MODE=arm at load),
#       `late` (GRC_MODE=standby GRC_ADOPT=arm: the loader calls RenderStreamCapture.arm() at
#       frame K, as a consumer arms), `off` (born, GRC_VIEWPORTS=off), `v15` (born at /15) and the
#       three GRC_VIEWPORT_SABOTAGE captures (`sabotage-no-adjacency` on born,
#       `sabotage-no-node-route` and `sabotage-wrong-order` on late), all under
#       GRC_UNKNOWN_ITEM=skip; then `born-rendered` and `late-rendered`, the same captures on the
#       private gamescope host (render-target RIDs are real there: proxies bind by RID), with the
#       fixture's own shots; then native refusal and production client settle-step replay checks.
#       Judged by lib/gate8-vp-checks.ts.
#   g8vl (the viewport fixture served live at /16 to the production browser client):
#       `reference/capture`, the rendered /16 file-sink capture whose own Godot
#       shots are the reference; `on/` and `client-off/`, each a headless live host (`host/`,
#       res://born.tscn, GRC_STREAM_VERSION=16) and the render-stream client (`receiver/`, final
#       shot), `client-off` with `viewports: false` and a sabotage that leaves viewports enabled;
#       `late/` (a headless live host in standby, GRC_ADOPT=arm, armed
#       through RenderStreamCapture.arm() at frame K), `rendered/` and `late-rendered/` (the born and
#       late hosts on the group's private gamescope: proxies bind by render-target RID), each with
#       the same browser receiver. Judged by lib/gate8-vl-checks.ts (vp-live, vp-live-late,
#       vp-live-rendered, vp-live-late-rendered, vp-client-off).
#
# NEVER Xvfb and never a desktop window: rendered legs share ONE private
# `gamescope --backend headless` per group (scripts/lib/gamescope.sh). Headless legs strip DISPLAY
# and WAYLAND_DISPLAY. Every launch strips every inherited GRC_* and RS_* variable and passes only
# what its leg wants (env.txt records it).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXPERIMENT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$EXPERIMENT_DIR/.." && pwd)"
FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate8-tex"
RECEIVER_DIR="$EXPERIMENT_DIR/receiver"

# shellcheck source=lib/gamescope.sh
source "$SCRIPT_DIR/lib/gamescope.sh"
set -euo pipefail

EXPECTED_BINARY_SHA256="54cc228405e5be61934192e3bc5461c91dcb4a3275578b29a869557a4322e79c"

# Groups whose increment has landed, in run order (G8r, G8m add theirs).
LANDED_GROUPS=(g8t g8a g8h g8f g8m g8kp g8ku g8kc g8l g8c g8ctl g8ctsp g8cg g8w11 g8w11c g8mm g8pt g8res g8tag g8id14 g8tag2 g8id g8id2 g8rec1 g8htr g8tdr g8sw g8re g8hint g8vp g8vl g8lc g8soak)
# g8w11c exercises live coding recovery and browser upload residency.
DEFAULT_GROUPS=(g8t g8a g8h g8f g8m g8kp g8ku g8kc g8l g8c g8ctl g8ctsp g8cg g8w11 g8w11c g8mm g8pt g8res g8tag g8id14 g8tag2 g8id g8id2 g8rec1 g8htr g8tdr g8sw g8re g8hint g8vp g8vl g8lc g8soak)
KNOWN_GROUPS=(g8t g8a g8h g8f g8m g8kp g8ku g8kc g8l g8c g8ctl g8ctsp g8cg g8w11 g8w11c g8mm g8pt g8res g8tag g8id14 g8tag2 g8id g8id2 g8rec1 g8htr g8tdr g8sw g8re g8hint g8vp g8vl g8lc g8soak)

EXTENSION=""
CALIBRATION=""
BINARY="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
OUT=""
LEGS_ARG=""

# The fixture's default timeline (fixtures/gate8-tex/gate8_tex.gd): step 1 at S + N = 11.
START_FRAME=1
STEP_FRAMES=10
HEADLESS_TIMEOUT_S=180
RENDERED_TIMEOUT_S=180

usage() {
	sed -n '2,/^$/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
	case "$1" in
	--extension)
		EXTENSION="${2:-}"
		shift 2
		;;
	--calibration)
		CALIBRATION="${2:-}"
		shift 2
		;;
	--binary)
		BINARY="${2:-}"
		shift 2
		;;
	--out)
		OUT="${2:-}"
		shift 2
		;;
	--legs)
		LEGS_ARG="${2:-}"
		shift 2
		;;
	-h | --help)
		usage
		exit 0
		;;
	--)
		shift
		;;
	*)
		echo "run-gate8: unknown argument: $1" >&2
		exit 2
		;;
	esac
done

if [ -z "$EXTENSION" ] || [ ! -f "$EXTENSION" ]; then
	echo "run-gate8: extension not found -- pass --extension /abs/path/to/render_stream_capture.gdextension" >&2
	exit 1
fi
if [ -z "$CALIBRATION" ] || [ ! -f "$CALIBRATION" ]; then
	echo "run-gate8: calibration not found -- pass --calibration /abs/path/to/record.json" >&2
	exit 1
fi
EXTENSION="$(realpath "$EXTENSION")"
CALIBRATION="$(realpath "$CALIBRATION")"
if [ ! -x "$BINARY" ]; then
	echo "run-gate8: binary not found or not executable: $BINARY" >&2
	exit 1
fi
BINARY="$(realpath "$BINARY")"
if [ ! -f "$FIXTURE_DIR/project.godot" ]; then
	echo "run-gate8: $FIXTURE_DIR/project.godot is missing" >&2
	exit 1
fi

GROUPS_RUN=()
if [ -z "$LEGS_ARG" ]; then
	GROUPS_RUN=("${DEFAULT_GROUPS[@]}")
else
	IFS=',' read -r -a requested <<<"$LEGS_ARG"
	for group in "${requested[@]}"; do
		case " ${KNOWN_GROUPS[*]} " in
		*" $group "*) ;;
		*)
			echo "run-gate8: unknown leg group: $group (known: ${KNOWN_GROUPS[*]})" >&2
			exit 2
			;;
		esac
		GROUPS_RUN+=("$group")
	done
fi

G8L_SELECTED=()
if [ -n "${G8L_ONLY:-}" ]; then
	IFS=',' read -r -a G8L_SELECTED <<<"$G8L_ONLY"
	for selected in "${G8L_SELECTED[@]}"; do
		case "$selected" in
		ext | api | trk | inject) ;;
		*)
			echo "run-gate8: unknown G8L_ONLY leg: $selected (expected ext, api, trk or inject)" >&2
			exit 2
			;;
		esac
	done
fi

ACTUAL_BINARY_SHA256="$(sha256sum "$BINARY" | awk '{print $1}')"
if [ "$ACTUAL_BINARY_SHA256" != "$EXPECTED_BINARY_SHA256" ]; then
	echo "run-gate8: WARNING: $BINARY sha256 is $ACTUAL_BINARY_SHA256, expected $EXPECTED_BINARY_SHA256 (continuing: --binary may intentionally point at a different build)" >&2
fi

if [ -z "$OUT" ]; then
	OUT="$REPO_ROOT/artifacts/render-stream/gate8/$(date -u +%Y%m%dT%H%M%SZ)"
fi
if [ -d "$OUT" ] && [ -n "$(ls -A "$OUT" 2>/dev/null)" ]; then
	echo "run-gate8: $OUT already holds files; pass a fresh --out" >&2
	exit 1
fi
mkdir -p "$OUT"
OUT="$(realpath "$OUT")"
echo "run-gate8: evidence directory: $OUT (groups: ${GROUPS_RUN[*]})"
printf '{"path": "%s", "sha256": "%s"}\n' "$BINARY" "$ACTUAL_BINARY_SHA256" >"$OUT/binary.json"
{
	printf '{"groups_run": ['
	sep=""
	for group in "${GROUPS_RUN[@]}"; do
		printf '%s"%s"' "$sep" "$group"
		sep=", "
	done
	printf '], "groups_landed": ['
	sep=""
	for group in "${LANDED_GROUPS[@]}"; do
		printf '%s"%s"' "$sep" "$group"
		sep=", "
	done
	printf ']'
	if [ "${#G8L_SELECTED[@]}" -gt 0 ]; then
		printf ', "g8l_only": ['
		sep=""
		for selected in "${G8L_SELECTED[@]}"; do
			printf '%s"%s"' "$sep" "$selected"
			sep=", "
		done
		printf ']'
	fi
	printf '}\n'
} >"$OUT/legs.json"

HAVE_STRACE=0
command -v strace >/dev/null 2>&1 && HAVE_STRACE=1

cleanup() {
	if [ -n "${G8L_API_PORT_PID:-}" ]; then
		kill "$G8L_API_PORT_PID" 2>/dev/null || true
		wait "$G8L_API_PORT_PID" 2>/dev/null || true
	fi
	if [ -n "${G8KC_CACHE_ROOT:-}" ]; then
		rm -rf "$G8KC_CACHE_ROOT"
	fi
	if declare -F legs_par_cleanup >/dev/null; then
		legs_par_cleanup
	fi
	if [ -n "${CURRENT_CHILD_PID:-}" ] && kill -0 "$CURRENT_CHILD_PID" 2>/dev/null; then
		echo "run-gate8: stopping owned process $CURRENT_CHILD_PID" >&2
		kill "$CURRENT_CHILD_PID" 2>/dev/null || true
	fi
	# G8g: g8l's own reverse proxy and live host, when a leg was interrupted
	if [ -n "${PROXY_PID:-}" ] && kill -0 "$PROXY_PID" 2>/dev/null; then
		kill "$PROXY_PID" 2>/dev/null || true
	fi
	if [ -n "${LIVE_HOST_PID:-}" ] && kill -0 "$LIVE_HOST_PID" 2>/dev/null; then
		kill "$LIVE_HOST_PID" 2>/dev/null || true
	fi
	if [ -n "${GS_RUN_DIR:-}" ]; then
		gs_teardown "$GS_RUN_DIR" || true
	fi
}
trap cleanup EXIT

# render-stream/8 file sinks (GRC_STREAM_VERSION=8): every gate 8 policy needs
# them. The decode-off control capture is the default /6 and names its recording accordingly.
RECORDING_NAME=recording.rs8
PATCH_RECORDING_NAME=recording-patch.rs8
CAPTURE_WITH_PATCH=1
LEGS_LOG="run-gate8"
# shellcheck source=lib/legs.sh
source "$SCRIPT_DIR/lib/legs.sh"

# The decode policy every g8t capture but decode-off runs with.
G8T_DECODE_ENV=(GRC_STREAM_VERSION=8 GRC_TEXTURE_DECODE=engine)
# G8kw: the workers legs. Two workers take every copy
# (MIN_BYTES=0: the fixture's textures are 64x64), each job delayed so publication is held back
# for several frames whatever the machine's speed; worker-states-equal compares the result with
# capture/, frame by frame. The cost leg keeps the default threshold (its textures are 2048x2048).
G8T_WORKERS_ENV=(GRC_TEXTURE_WORKERS=2 GRC_TEXTURE_WORKER_MIN_BYTES=0 GRC_TEXTURE_WORKER_DELAY_MS=8)

# run_import_g8t: the editor writes the sources (make_sources.gd) and imports them; the receiver
# project is imported too (the release template cannot load a loose project before that).
run_import_g8t() {
	echo "run-gate8: import (sources, fixture, receiver)"
	LEG_ENV=()
	run_headless "$OUT/import/sources" none -- mise exec -- godot --headless --path "$FIXTURE_DIR" --script res://make_sources.gd
	LEG_ENV=()
	run_headless "$OUT/import/fixture" none -- mise exec -- godot --headless --path "$FIXTURE_DIR" --import
	LEG_ENV=()
	run_headless "$OUT/import/receiver" none -- mise exec -- godot --headless --path "$RECEIVER_DIR" --import
	local leg
	for leg in sources fixture receiver; do
		if [ "$(cat "$OUT/import/$leg/exit-code.txt")" != "0" ]; then
			echo "run-gate8: import ($leg) failed, see $OUT/import/$leg/stdout.log" >&2
			exit 1
		fi
	done
}

# run_oracle <dir> [timing]: oracle.gd on the release template, headless.
run_oracle() {
	local dir="$1" timing="${2:-0}"
	mkdir -p "$dir"
	LEG_ENV=(RS_ORACLE_OUT="$dir")
	if [ "$timing" = 1 ]; then
		LEG_ENV+=(RS_ORACLE_TIMING=1)
		cat /proc/loadavg >"$dir/loadavg.txt" 2>/dev/null || true
	fi
	run_headless "$dir" none -- "$BINARY" --headless --path "$FIXTURE_DIR" --script res://oracle.gd
}

# run_cost_capture <dir>: the decode-cost capture (RS_FIXTURE_VARIANT=cost), the machine's load
# recorded beside it once the exclusive hold is taken (the numbers are only as quiet as the host).
run_cost_capture() {
	local dir="$1"
	mkdir -p "$dir"
	cat /proc/loadavg >"$dir/loadavg.txt" 2>/dev/null || true
	CAPTURE_EXTRA_ENV=("${G8T_DECODE_ENV[@]}" RS_FIXTURE_VARIANT=cost
		RS_FIXTURE_TEXTURE_LOG="$dir/textures.jsonl")
	CAPTURE_WITH_PATCH=0
	run_capture "$dir" "" none
	CAPTURE_WITH_PATCH=1
}

# run_cost_capture_workers <dir>: the decode-cost capture at GRC_TEXTURE_WORKERS=2 (G8kw): the
# hook log's hook_ns is the calling thread's whole share, decode/copy/hash the worker's.
run_cost_capture_workers() {
	local dir="$1"
	mkdir -p "$dir"
	cat /proc/loadavg >"$dir/loadavg.txt" 2>/dev/null || true
	CAPTURE_EXTRA_ENV=("${G8T_DECODE_ENV[@]}" GRC_TEXTURE_WORKERS=2 RS_FIXTURE_VARIANT=cost
		RS_FIXTURE_TEXTURE_LOG="$dir/textures.jsonl")
	CAPTURE_WITH_PATCH=0
	run_capture "$dir" "" none
	CAPTURE_WITH_PATCH=1
}

# run_reference_g8t <dir> <ctex|decoded>: a rendered fixture run, shots step-<k> at the settle frames.
run_reference_g8t() {
	local dir="$1" source="$2"
	mkdir -p "$dir/shots"
	LEG_ENV=(RS_FIXTURE_SHOT_DIR="$dir/shots" RS_FIXTURE_STEP_LOG="$dir/steps.jsonl"
		RS_FIXTURE_TEXTURE_LOG="$dir/textures.jsonl" RS_FIXTURE_SOURCE="$source")
	[ "$source" = decoded ] && LEG_ENV+=(RS_FIXTURE_DECODED_DIR="$OUT/oracle")
	run_rendered "$dir" "$FIXTURE_DIR"
}

run_g8t() {
	run_import_g8t

	echo "run-gate8: oracle"
	run_oracle "$OUT/oracle"

	echo "run-gate8: capture (GRC_TEXTURE_DECODE=engine, /8)"
	CAPTURE_EXTRA_ENV=("${G8T_DECODE_ENV[@]}" RS_FIXTURE_TEXTURE_LOG="$OUT/capture/textures.jsonl")
	run_capture "$OUT/capture" "" none

	# TDE: the same /8 sink with GRC_TEXTURE_DECODE unset decodes like
	# `capture` above (tex-decode-default). Below /8 the unset variable stays off: decode-off.
	echo "run-gate8: decode-default (GRC_STREAM_VERSION=8, GRC_TEXTURE_DECODE unset: engine)"
	CAPTURE_EXTRA_ENV=(GRC_STREAM_VERSION=8 RS_FIXTURE_TEXTURE_LOG="$OUT/decode-default/capture/textures.jsonl")
	run_capture "$OUT/decode-default/capture" "" none

	echo "run-gate8: decode-off (GRC_TEXTURE_DECODE=off, set explicitly since TDE; default /6: today's refusals)"
	RECORDING_NAME=recording.rs2
	PATCH_RECORDING_NAME=recording-patch.rs2
	CAPTURE_EXTRA_ENV=(GRC_TEXTURE_DECODE=off RS_FIXTURE_TEXTURE_LOG="$OUT/decode-off/capture/textures.jsonl")
	run_capture "$OUT/decode-off/capture" "" none
	# TDE: below /8 the unset variable stays off (the default /6 sink carries no decode fields).
	echo "run-gate8: decode-default/plain-v6 (GRC_TEXTURE_DECODE unset, default /6: still refused)"
	CAPTURE_EXTRA_ENV=(RS_FIXTURE_TEXTURE_LOG="$OUT/decode-default/plain-v6/capture/textures.jsonl")
	run_capture "$OUT/decode-default/plain-v6/capture" "" none
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8

	local f1=$((START_FRAME + STEP_FRAMES))
	echo "run-gate8: sabotage-perturb-decode (capture, perturb-decode @$f1)"
	CAPTURE_EXTRA_ENV=("${G8T_DECODE_ENV[@]}" GRC_SABOTAGE=perturb-decode GRC_SABOTAGE_FRAME="$f1"
		RS_FIXTURE_TEXTURE_LOG="$OUT/sabotage-perturb-decode/capture/textures.jsonl")
	run_capture "$OUT/sabotage-perturb-decode/capture" "" none

	echo "run-gate8: workers/capture (GRC_TEXTURE_WORKERS=2, every copy on a worker, held back)"
	CAPTURE_EXTRA_ENV=("${G8T_DECODE_ENV[@]}" "${G8T_WORKERS_ENV[@]}"
		RS_FIXTURE_TEXTURE_LOG="$OUT/workers/capture/textures.jsonl")
	run_capture "$OUT/workers/capture" "" none

	echo "run-gate8: workers/sabotage-publish-before-ready (capture, the hold-back's fault knob)"
	CAPTURE_EXTRA_ENV=("${G8T_DECODE_ENV[@]}" "${G8T_WORKERS_ENV[@]}"
		GRC_TEXTURE_WORKER_FAULT=publish-before-ready
		RS_FIXTURE_TEXTURE_LOG="$OUT/workers/sabotage-publish-before-ready/capture/textures.jsonl")
	run_capture "$OUT/workers/sabotage-publish-before-ready/capture" "" none

	# G8k9: the same fixture through a /9 file sink with the delivery
	# mode declared. Mode rgba offers no variant (basis-uastc is group g8ku's since G8ku, and
	# basis-etc1s is refused, g8kp/refused-basis), so the result must be the /8 capture's, state for state,
	# with `variants: []` on every ok image and the session naming the mode.
	echo "run-gate8: delivery9/capture (GRC_STREAM_VERSION=9, GRC_TEXTURE_DELIVERY=rgba, set explicitly: no variant)"
	RECORDING_NAME=recording.rs9
	PATCH_RECORDING_NAME=recording-patch.rs9
	CAPTURE_EXTRA_ENV=(GRC_STREAM_VERSION=9 GRC_TEXTURE_DECODE=engine GRC_TEXTURE_DELIVERY=rgba
		RS_FIXTURE_TEXTURE_LOG="$OUT/delivery9/capture/textures.jsonl")
	run_capture "$OUT/delivery9/capture" "" none

	# TDP: GRC_TEXTURE_DELIVERY unset is `passthrough`, so the same /9 sink
	# declares it and offers a `block` variant for each block-compressed source. The /8 `capture` above
	# is the "nothing below /9" half of tex-delivery-default.
	# TDE (F3): GRC_TEXTURE_DECODE is unset here too, so the host decode and the block variant both
	# come from the defaults.
	echo "run-gate8: delivery9/default (GRC_STREAM_VERSION=9, GRC_TEXTURE_DELIVERY and GRC_TEXTURE_DECODE unset: engine + passthrough)"
	CAPTURE_EXTRA_ENV=(GRC_STREAM_VERSION=9
		RS_FIXTURE_TEXTURE_LOG="$OUT/delivery9/default/capture/textures.jsonl")
	run_capture "$OUT/delivery9/default/capture" "" none
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8

	echo "run-gate8: bringing up private gamescope for g8t's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8t"
	legs_par_begin

	echo "run-gate8: reference (the oracle's CPU-decoded payloads)"
	run_reference_g8t "$OUT/reference" decoded
	echo "run-gate8: reference-hw (the .ctex, GPU-sampled or GLES3's fallback; informative)"
	run_reference_g8t "$OUT/reference-hw" ctex

	echo "run-gate8: receiver"
	run_rendered_receiver "$OUT/capture" "$OUT/receiver"
	echo "run-gate8: receiver-patch"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	run_rendered_receiver "$OUT/capture" "$OUT/receiver-patch"
	echo "run-gate8: sabotage-perturb-decode (receiver)"
	run_rendered_receiver "$OUT/sabotage-perturb-decode/capture" "$OUT/sabotage-perturb-decode/receiver"

	legs_par_end
	gs_teardown "$OUT/gamescope-g8t"
	GS_RUN_DIR=""

	# decode-cost (Q3, a timing group): real time, each leg under the exclusive quiet lock.
	if ! legs_skip_group decode-cost "$OUT/decode-cost/oracle-timing" "$OUT/decode-cost/capture" \
		"$OUT/decode-cost/capture-workers"; then
		echo "run-gate8: decode-cost/oracle-timing (best-of-3 Image.decompress, 2048x2048)"
		timing_leg g8t-decode-cost-oracle run_oracle "$OUT/decode-cost/oracle-timing" 1
		echo "run-gate8: decode-cost/capture (the hook's decode, copy and hash on the cost textures)"
		timing_leg g8t-decode-cost-capture run_cost_capture "$OUT/decode-cost/capture"
		echo "run-gate8: decode-cost/capture-workers (the same at GRC_TEXTURE_WORKERS=2: hook_ns)"
		timing_leg g8t-decode-cost-workers run_cost_capture_workers "$OUT/decode-cost/capture-workers"
	fi
}

# ------------------------------------------------------------------------------------- g8a
G8A_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate8-adopt"
# The fixture's arm frame K (fixtures/gate8-adopt/loader.gd, expected.json arm_frame).
G8A_ARM_FRAME=12
# Every g8a capture: a /8 file sink (D2), the product's unknown-item policy (skip) and host decode
# (G8r: the VRAM-compressed pre-arm texture is adopted through G8t's decode), so born and late
# differ only by when they armed.
G8A_ENV=(GRC_STREAM_VERSION=8 GRC_UNKNOWN_ITEM=skip GRC_TEXTURE_DECODE=engine)
# G8r: the lazy-adoption fault knobs (GRC_ADOPT_FAULT, rs_adopt.h); the receiver runs on the two
# whose pixels differ (claim-current changes only the declaration).
G8R_FAULTS=(no-resources atlas-from-dummy claim-current)
G8R_FAULTS_RENDERED=(no-resources atlas-from-dummy)

run_import_g8a() {
	echo "run-gate8: g8a import (sources, fixture, receiver)"
	LEG_ENV=()
	run_headless "$OUT/g8a/import/sources" none -- mise exec -- godot --headless --path "$G8A_FIXTURE_DIR" --script res://make_sources.gd
	LEG_ENV=()
	run_headless "$OUT/g8a/import/fixture" none -- mise exec -- godot --headless --path "$G8A_FIXTURE_DIR" --import
	LEG_ENV=()
	run_headless "$OUT/g8a/import/receiver" none -- mise exec -- godot --headless --path "$RECEIVER_DIR" --import
	local leg
	for leg in sources fixture receiver; do
		if [ "$(cat "$OUT/g8a/import/$leg/exit-code.txt")" != "0" ]; then
			echo "run-gate8: g8a import ($leg) failed, see $OUT/g8a/import/$leg/stdout.log" >&2
			exit 1
		fi
	done
}

# run_capture_g8a <dir> <born|late|thread|deferred|standby> <env word...>: a headless capture of the
# fixture, armed at birth (main scene res://born.tscn) or late (adopt.tscn at frame K, from the main
# thread or a worker thread), or deferred (LAR0: adopt.tscn, the extension loaded at birth so the
# hooks see every create, the arm itself deferred to frame K by GRC_ARM_DEFER_FRAMES=K-1), with the
# probe log beside it. `standby` (LS1) loads as `deferred` does; the caller sets GRC_MODE=standby.
run_capture_g8a() {
	local dir="$1" arm="$2" scene=""
	shift 2
	[ "$arm" = born ] && scene="res://born.tscn"
	mkdir -p "$dir"
	CAPTURE_FIXTURE_DIR="$G8A_FIXTURE_DIR"
	CAPTURE_EXTRA_ENV=("$@" RS_FIXTURE_ARM="$arm" RS_FIXTURE_ARM_FRAME="$G8A_ARM_FRAME"
		RS_FIXTURE_PROBE_LOG="$dir/probe.jsonl")
	[ "$arm" = deferred ] && CAPTURE_EXTRA_ENV+=(GRC_ARM_DEFER_FRAMES=$((G8A_ARM_FRAME - 1)))
	run_capture "$dir" "" none "$scene"
}

# LAR0 registry-cost (a timing group, local only): fixtures/capture-scale armed at birth at W11's
# tenth scale, plus RS_SCALE_RESOURCE_CHURN mesh/shader/material triples created and freed every
# frame (the tracked creates and frees the registry records), headless. The scale report's churn_us
# times that block (the hook path) and perf.json times the frame callback; its frame_us is paced by
# the capture's low-processor sleep (~6.9 ms), so it is reported, not judged. Three configs,
# interleaved over G8A_COST_ROUNDS rounds: `off` (GRC_ADOPT=off: the pure path, nothing recorded),
# `on` (GRC_ADOPT=arm: the registry records) and `regoff` (GRC_ADOPT=arm,
# GRC_ADOPT_FAULT=registry-off: adoption on, the registry off, so on-regoff isolates the registry
# from lazy adoption's own lookups).
SCALE_MIRROR_ENV=(GRC_MIRROR_MAX_ITEMS=32768 GRC_MIRROR_MAX_COMMANDS=16384)
G8A_COST_DIR="$EXPERIMENT_DIR/fixtures/capture-scale"
G8A_COST_ROUNDS=5
G8A_COST_CONFIGS=(off on regoff)
G8A_COST_ENV=("${SCALE_MIRROR_ENV[@]}" RS_FIXTURE_ARM=born GRC_STREAM_VERSION=8 GRC_UNKNOWN_ITEM=skip
	GRC_ROOT_SIZE=presentation:1920x1080 RS_SCALE_ITEMS=600 RS_SCALE_TEXTURES=24 RS_SCALE_TEX_W=64
	RS_SCALE_TEX_H=64 RS_SCALE_DRAWN_TEXTURES=24 RS_SCALE_FLOAT_TEXTURES=16 RS_SCALE_SHADERS=8
	RS_SCALE_MATERIALS=80 RS_SCALE_WARMUP=60 RS_SCALE_RESOURCE_CHURN=16
	# LS0: material_set_param judged alone (the scale report's params block, RS_SCALE_PARAM_UPDATES'
	# default of 8 calls a frame: 64 a frame made the stream's frame callback, a metric here, 2 ms
	# and its pairs +-100 us), and the validation logs off, the default these legs measure
	# (run_capture turns them on).
	RS_SCALE_CPU_REPORT=1 GRC_VALIDATION_LOG=off)
G8A_COST_QUIT=420

# run_registry_cost_capture <dir> <off|on|regoff>: one registry-cost leg (under timing_leg).
run_registry_cost_capture() {
	local dir="$1" config="$2"
	mkdir -p "$dir"
	cat /proc/loadavg >"$dir/loadavg.txt" 2>/dev/null || true
	CAPTURE_FIXTURE_DIR="$G8A_COST_DIR"
	CAPTURE_EXTRA_ENV=("${G8A_COST_ENV[@]}" RS_SCALE_REPORT="$dir/scale-report.json")
	case "$config" in
	on) CAPTURE_EXTRA_ENV+=(GRC_ADOPT=arm) ;;
	regoff) CAPTURE_EXTRA_ENV+=(GRC_ADOPT=arm GRC_ADOPT_FAULT=registry-off) ;;
	esac
	CAPTURE_WITH_PATCH=0
	run_capture "$dir" "$G8A_COST_QUIT" none
	CAPTURE_WITH_PATCH=1
	# Only the scale report and evidence/perf.json are judged: the recording, the store and the
	# hook log (~145 MB a leg) go.
	"$REPO_ROOT/node_modules/.bin/tsx" --conditions=development "$SCRIPT_DIR/lib/gate8-scale-checks.ts" --capture "$dir"
	rm -rf "${dir:?}/$RECORDING_NAME" "${dir:?}/store" "${dir:?}/evidence/resources.jsonl"
}

# LS0 validation-log-cost (a timing group, local only): fixtures/capture-scale at STS2's redraw rate
# (~1,530 hooked calls a frame), loaded and unarmed, for 2,400 frames at --max-fps 60 (real time). The scale report's cpu_us_mean is the main
# thread's CPU a frame. Four configs, rotated over G8A_VLC_ROUNDS rounds: `a0` (GRC_MODE=validate:
# loaded, nothing patched), `b` (hooks patched, GRC_ARM_DEFER_FRAMES never reached, GRC_ADOPT=off),
# `c` (b with GRC_ADOPT=arm) and the sabotage (c with GRC_VALIDATION_LOG_SABOTAGE=ignored). LS1: b, c
# and the sabotage keep LS0's shape, the full table published and never armed, through
# GRC_STANDBY_FAULT=full-table (a deferred arm now waits on the standby table, where no hot hook and
# so no validation log runs); `n` (no extension: GRC_EXTENSION empty, which the fixture's loader
# treats as unset) and `s` (GRC_MODE=standby, the registry implied) are idle-parity's pair.
# Optional `s-off` (GRC_MODE=standby GRC_ADOPT=off, not in the default list) measures the standby
# hook bodies with the registry not recording.
G8A_VLC_ROUNDS="${G8A_VLC_ROUNDS:-5}"
read -r -a G8A_VLC_CONFIGS <<<"${G8A_VLC_CONFIGS:-a0 b c sabotage-validation-log-ignored n s}"
G8A_VLC_ENV=("${SCALE_MIRROR_ENV[@]}" RS_FIXTURE_ARM=born GRC_STREAM_VERSION=12 GRC_UNKNOWN_ITEM=skip
	GRC_ROOT_SIZE=presentation:1920x1080 RS_SCALE_REDRAWS=170 RS_SCALE_REDRAW_VARY=11
	RS_SCALE_RESOURCE_CHURN=16 RS_SCALE_CPU_REPORT=1 RS_SCALE_WARMUP=300 GRC_VALIDATION_LOG=off)
G8A_VLC_QUIT=2400

# run_validation_log_cost_capture <dir> <config>: one validation-log-cost leg (under timing_leg).
run_validation_log_cost_capture() {
	local dir="$1" config="$2"
	mkdir -p "$dir"
	cat /proc/loadavg >"$dir/loadavg.txt" 2>/dev/null || true
	CAPTURE_FIXTURE_DIR="$G8A_COST_DIR"
	CAPTURE_EXTRA_ENV=("${G8A_VLC_ENV[@]}" RS_SCALE_REPORT="$dir/scale-report.json")
	CAPTURE_EXTRA_ARGS=(--max-fps 60)
	case "$config" in
	a0) CAPTURE_EXTRA_ENV+=(GRC_MODE=validate) ;;
	b) CAPTURE_EXTRA_ENV+=(GRC_ARM_DEFER_FRAMES=1000000000 GRC_ADOPT=off GRC_STANDBY_FAULT=full-table) ;;
	c) CAPTURE_EXTRA_ENV+=(GRC_ARM_DEFER_FRAMES=1000000000 GRC_ADOPT=arm GRC_STANDBY_FAULT=full-table) ;;
	sabotage-validation-log-ignored)
		CAPTURE_EXTRA_ENV+=(GRC_ARM_DEFER_FRAMES=1000000000 GRC_ADOPT=arm GRC_STANDBY_FAULT=full-table
			GRC_VALIDATION_LOG_SABOTAGE=ignored)
		;;
	n) CAPTURE_EXTRA_ENV+=(GRC_EXTENSION=) ;;
	s) CAPTURE_EXTRA_ENV+=(GRC_MODE=standby) ;;
	s-off) CAPTURE_EXTRA_ENV+=(GRC_MODE=standby GRC_ADOPT=off) ;;
	esac
	CAPTURE_WITH_PATCH=0
	run_capture "$dir" "$G8A_VLC_QUIT" none
	CAPTURE_WITH_PATCH=1
	"$REPO_ROOT/node_modules/.bin/tsx" --conditions=development "$SCRIPT_DIR/lib/gate8-scale-checks.ts" --capture "$dir"
	rm -rf "${dir:?}/$RECORDING_NAME" "${dir:?}/store" "${dir:?}/evidence/resources.jsonl"
}

# LAR7: G8A_ONLY_COST=1 runs g8a's registry-cost timing group alone (the import, then the 15 cost
# legs), so the cost judgement can be repeated cheaply. Read only registry-cost from such a run:
# every other g8a check fails for missing evidence, so the gate's verdict is meaningless.
G8A_ONLY_COST="${G8A_ONLY_COST:-0}"
# Run the import and only the named timing group. Read only that check from such a run:
# every other g8a check lacks evidence, so the overall gate verdict is meaningless.
G8A_ONLY_VLC="${G8A_ONLY_VLC:-0}"
G8A_ONLY_REGCOST="${G8A_ONLY_REGCOST:-0}"

run_g8a() {
	run_import_g8a
	if [ "$G8A_ONLY_COST" = 1 ] || [ "$G8A_ONLY_VLC" = 1 ] || [ "$G8A_ONLY_REGCOST" = 1 ]; then
		run_g8a_cost
		return
	fi
	echo "run-gate8: g8a born (armed at birth, every object created under the hooks)"
	run_capture_g8a "$OUT/g8a/born/capture" born "${G8A_ENV[@]}"
	echo "run-gate8: g8a born-adopt (GRC_ADOPT=arm at birth: nothing to adopt)"
	run_capture_g8a "$OUT/g8a/born-adopt/capture" born "${G8A_ENV[@]}" GRC_ADOPT=arm
	echo "run-gate8: g8a late (armed at frame $G8A_ARM_FRAME, GRC_ADOPT=arm)"
	run_capture_g8a "$OUT/g8a/late/capture" late "${G8A_ENV[@]}" GRC_ADOPT=arm
	echo "run-gate8: g8a late-strict (late, GRC_UNKNOWN_ITEM unset: the residue fails)"
	run_capture_g8a "$OUT/g8a/late-strict/capture" late GRC_STREAM_VERSION=8 GRC_ADOPT=arm
	echo "run-gate8: g8a late-thread (late, armed from a worker thread: adopt-thread)"
	run_capture_g8a "$OUT/g8a/late-thread/capture" thread "${G8A_ENV[@]}" GRC_ADOPT=arm
	echo "run-gate8: g8a late-workers (late at GRC_TEXTURE_WORKERS=2: adopted textures on workers)"
	run_capture_g8a "$OUT/g8a/late-workers/capture" late "${G8A_ENV[@]}" GRC_ADOPT=arm "${G8T_WORKERS_ENV[@]}"
	echo "run-gate8: g8a deferred (loaded at birth, armed at frame $G8A_ARM_FRAME by GRC_ARM_DEFER_FRAMES; LAR0)"
	run_capture_g8a "$OUT/g8a/deferred/capture" deferred "${G8A_ENV[@]}" GRC_ADOPT=arm
	echo "run-gate8: g8a sabotage-registry-keep-freed (deferred, the free hook keeps registry entries)"
	run_capture_g8a "$OUT/g8a/sabotage-registry-keep-freed/capture" deferred "${G8A_ENV[@]}" GRC_ADOPT=arm \
		GRC_ADOPT_FAULT=registry-keep-freed
	# LS1: GRC_MODE=standby (the standby table published, never armed;
	# GRC_ADOPT implied), judged by standby-hot-zero and registry-live-bound against the loader's own
	# creates, and the two sabotages of those checks.
	echo "run-gate8: g8a standby (GRC_MODE=standby: loaded at birth, never armed; LS1)"
	run_capture_g8a "$OUT/g8a/standby/capture" standby "${G8A_ENV[@]}" GRC_MODE=standby
	local s
	for s in full-table drop-tracked; do
		echo "run-gate8: g8a sabotage-standby-$s (standby, GRC_STANDBY_FAULT=$s)"
		run_capture_g8a "$OUT/g8a/sabotage-standby-$s/capture" standby "${G8A_ENV[@]}" GRC_MODE=standby \
			GRC_STANDBY_FAULT="$s"
	done
	for s in adopt-skip-state adopt-no-redraw adopt-skip-layers; do
		echo "run-gate8: g8a sabotage-$s (capture)"
		run_capture_g8a "$OUT/g8a/sabotage-$s/capture" late "${G8A_ENV[@]}" GRC_ADOPT=arm \
			GRC_SABOTAGE="$s" GRC_SABOTAGE_FRAME="$G8A_ARM_FRAME"
	done
	for s in "${G8R_FAULTS[@]}"; do
		echo "run-gate8: g8a fault-$s (capture, GRC_ADOPT_FAULT)"
		run_capture_g8a "$OUT/g8a/fault-$s/capture" late "${G8A_ENV[@]}" GRC_ADOPT=arm GRC_ADOPT_FAULT="$s"
	done

	echo "run-gate8: bringing up private gamescope for g8a's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8a"
	legs_par_begin
	echo "run-gate8: g8a reference (unarmed, rendered)"
	mkdir -p "$OUT/g8a/reference/shots"
	LEG_ENV=(RS_FIXTURE_SHOT_DIR="$OUT/g8a/reference/shots" RS_FIXTURE_STEP_LOG="$OUT/g8a/reference/steps.jsonl"
		RS_FIXTURE_ARM_FRAME="$G8A_ARM_FRAME")
	run_rendered "$OUT/g8a/reference" "$G8A_FIXTURE_DIR"
	echo "run-gate8: g8a receivers (born, late, late patch sink)"
	run_rendered_receiver "$OUT/g8a/born/capture" "$OUT/g8a/born/receiver"
	run_rendered_receiver "$OUT/g8a/late/capture" "$OUT/g8a/late/receiver"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	run_rendered_receiver "$OUT/g8a/late/capture" "$OUT/g8a/late/receiver-patch"
	for s in adopt-skip-state adopt-no-redraw adopt-skip-layers; do
		echo "run-gate8: g8a sabotage-$s (receiver)"
		run_rendered_receiver "$OUT/g8a/sabotage-$s/capture" "$OUT/g8a/sabotage-$s/receiver"
	done
	for s in "${G8R_FAULTS_RENDERED[@]}"; do
		echo "run-gate8: g8a fault-$s (receiver)"
		run_rendered_receiver "$OUT/g8a/fault-$s/capture" "$OUT/g8a/fault-$s/receiver"
	done
	legs_par_end
	gs_teardown "$OUT/gamescope-g8a"
	GS_RUN_DIR=""

	run_g8a_cost
}

# registry-cost (LAR0, a timing group): real time, each leg under the exclusive quiet lock.
run_g8a_cost() {
	local -a cost_dirs=()
	local r c
	for r in $(seq 1 "$G8A_COST_ROUNDS"); do
		for c in "${G8A_COST_CONFIGS[@]}"; do
			cost_dirs+=("$OUT/g8a/registry-cost/$c-$r")
		done
	done
	if [ "$G8A_ONLY_VLC" != 1 ] && ! legs_skip_group registry-cost "${cost_dirs[@]}"; then
		for r in $(seq 1 "$G8A_COST_ROUNDS"); do
			for c in "${G8A_COST_CONFIGS[@]}"; do
				echo "run-gate8: g8a registry-cost/$c-$r (capture-scale, born, GRC_ADOPT config $c)"
				timing_leg "g8a-registry-cost-$c-$r" run_registry_cost_capture "$OUT/g8a/registry-cost/$c-$r" "$c"
			done
		done
	fi
	if [ "$G8A_ONLY_REGCOST" = 1 ]; then
		return
	fi
	# LS0: validation-log-cost, the config order rotated by the round.
	local -a vlc_dirs=()
	local k n="${#G8A_VLC_CONFIGS[@]}"
	for r in $(seq 1 "$G8A_VLC_ROUNDS"); do
		for c in "${G8A_VLC_CONFIGS[@]}"; do
			vlc_dirs+=("$OUT/g8a/validation-log-cost/$c-$r")
		done
	done
	if ! legs_skip_group validation-log-cost "${vlc_dirs[@]}"; then
		for r in $(seq 1 "$G8A_VLC_ROUNDS"); do
			for k in $(seq 0 $((n - 1))); do
				c="${G8A_VLC_CONFIGS[$(((k + r - 1) % n))]}"
				echo "run-gate8: g8a validation-log-cost/$c-$r (capture-scale, loaded and unarmed)"
				timing_leg "g8a-validation-log-cost-$c-$r" run_validation_log_cost_capture \
					"$OUT/g8a/validation-log-cost/$c-$r" "$c"
			done
		done
	fi
}

# ------------------------------------------------------------------------------------- g8h
G8H_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate8-size"
# The fixture's arm frame K (fixtures/gate8-size/loader.gd, expected.json arm_frame).
G8H_ARM_FRAME=12
G8H_ENV=(GRC_STREAM_VERSION=8 GRC_UNKNOWN_ITEM=skip GRC_ROOT_SIZE=presentation:640x360)

run_import_g8h() {
	echo "run-gate8: g8h import (fixture, receiver)"
	LEG_ENV=()
	run_headless "$OUT/g8h/import/fixture" none -- mise exec -- godot --headless --path "$G8H_FIXTURE_DIR" --import
	LEG_ENV=()
	run_headless "$OUT/g8h/import/receiver" none -- mise exec -- godot --headless --path "$RECEIVER_DIR" --import
	local leg
	for leg in fixture receiver; do
		if [ "$(cat "$OUT/g8h/import/$leg/exit-code.txt")" != "0" ]; then
			echo "run-gate8: g8h import ($leg) failed, see $OUT/g8h/import/$leg/stdout.log" >&2
			exit 1
		fi
	done
}

# run_capture_g8h <dir> <born|late> <env word...>: a headless capture of the fixture (64x64 host
# window), armed at birth (main scene res://born.tscn) or late (size.tscn at frame K), with the
# fixture's own size probe beside it.
run_capture_g8h() {
	local dir="$1" arm="$2" scene=""
	shift 2
	[ "$arm" = born ] && scene="res://born.tscn"
	mkdir -p "$dir"
	CAPTURE_FIXTURE_DIR="$G8H_FIXTURE_DIR"
	CAPTURE_EXTRA_ENV=("$@" RS_FIXTURE_ARM="$arm" RS_FIXTURE_ARM_FRAME="$G8H_ARM_FRAME"
		RS_FIXTURE_SIZE_LOG="$dir/size.jsonl")
	run_capture "$dir" "" none "$scene"
}

run_g8h() {
	run_import_g8h
	echo "run-gate8: g8h born (presentation: armed at birth)"
	run_capture_g8h "$OUT/g8h/born/capture" born "${G8H_ENV[@]}"
	echo "run-gate8: g8h late (armed at frame $G8H_ARM_FRAME, GRC_ADOPT=arm, presentation:)"
	run_capture_g8h "$OUT/g8h/late/capture" late "${G8H_ENV[@]}" GRC_ADOPT=arm
	echo "run-gate8: g8h late-observe (late, no presentation policy: the degenerate control)"
	run_capture_g8h "$OUT/g8h/late-observe/capture" late GRC_STREAM_VERSION=8 GRC_UNKNOWN_ITEM=skip GRC_ADOPT=arm
	echo "run-gate8: g8h sabotage-size-before-adopt (skip)"
	run_capture_g8h "$OUT/g8h/sabotage-size-before-adopt/capture" late "${G8H_ENV[@]}" GRC_ADOPT=arm \
		GRC_SABOTAGE=size-before-adopt GRC_SABOTAGE_FRAME="$G8H_ARM_FRAME"
	echo "run-gate8: g8h sabotage-size-before-adopt-strict"
	run_capture_g8h "$OUT/g8h/sabotage-size-before-adopt-strict/capture" late GRC_STREAM_VERSION=8 \
		GRC_ROOT_SIZE=presentation:640x360 GRC_ADOPT=arm \
		GRC_SABOTAGE=size-before-adopt GRC_SABOTAGE_FRAME="$G8H_ARM_FRAME"

	echo "run-gate8: bringing up private gamescope for g8h's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8h"
	legs_par_begin
	echo "run-gate8: g8h reference (unarmed, rendered at 640x360)"
	mkdir -p "$OUT/g8h/reference/shots"
	LEG_ENV=(RS_FIXTURE_SHOT_DIR="$OUT/g8h/reference/shots" RS_FIXTURE_STEP_LOG="$OUT/g8h/reference/steps.jsonl"
		RS_FIXTURE_ARM_FRAME="$G8H_ARM_FRAME")
	run_rendered "$OUT/g8h/reference" "$G8H_FIXTURE_DIR"
	echo "run-gate8: g8h receivers (born, late, late patch sink, sabotage, observe control)"
	run_rendered_receiver "$OUT/g8h/born/capture" "$OUT/g8h/born/receiver"
	run_rendered_receiver "$OUT/g8h/late/capture" "$OUT/g8h/late/receiver"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	run_rendered_receiver "$OUT/g8h/late/capture" "$OUT/g8h/late/receiver-patch"
	run_rendered_receiver "$OUT/g8h/sabotage-size-before-adopt/capture" "$OUT/g8h/sabotage-size-before-adopt/receiver"
	run_rendered_receiver "$OUT/g8h/late-observe/capture" "$OUT/g8h/late-observe/receiver"
	legs_par_end
	gs_teardown "$OUT/gamescope-g8h"
	GS_RUN_DIR=""
}

# ------------------------------------------------------------------------------------- g8c
G8C_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate8-ct"

run_import_g8c() {
	echo "run-gate8: g8c import (fixture, receiver)"
	LEG_ENV=()
	run_headless "$OUT/g8c/import/fixture" none -- mise exec -- godot --headless --path "$G8C_FIXTURE_DIR" --import
	LEG_ENV=()
	run_headless "$OUT/g8c/import/receiver" none -- mise exec -- godot --headless --path "$RECEIVER_DIR" --import
	local leg
	for leg in fixture receiver; do
		if [ "$(cat "$OUT/g8c/import/$leg/exit-code.txt")" != "0" ]; then
			echo "run-gate8: g8c import ($leg) failed, see $OUT/g8c/import/$leg/stdout.log" >&2
			exit 1
		fi
	done
}

# run_capture_rendered_g8c <dir>: the armed /8 capture on a rendered host (the private gamescope):
# both sinks, the store, the step log and the fixture's own shots.
run_capture_rendered_g8c() {
	local dir="$1"
	mkdir -p "$dir/evidence" "$dir/store" "$dir/shots"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm GRC_STREAM_VERSION=8
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/$RECORDING_NAME"
		GRC_STREAM_PATCH_OUT="$dir/$PATCH_RECORDING_NAME" GRC_RESOURCE_STORE_DIR="$dir/store"
		RS_FIXTURE_STEP_LOG="$dir/steps.jsonl" RS_FIXTURE_SHOT_DIR="$dir/shots"
	)
	run_rendered "$dir" "$G8C_FIXTURE_DIR"
}

# HSD (render-stream-12.md "Headless defaults (HSD)"): the same fixture captured on a HEADLESS host
# at /12 -- the streaming seat's shape. `headless/capture` takes the defaults (the canvas-texture
# shim arms by itself), `headless-off/capture` is the pre-HSD control (all three compensations
# explicitly off: every canvas-texture draw refused canvas-texture-headless).
run_capture_headless_g8c() {
	local dir="$1"
	shift
	mkdir -p "$dir"
	CAPTURE_FIXTURE_DIR="$G8C_FIXTURE_DIR"
	CAPTURE_EXTRA_ENV=(GRC_STREAM_VERSION=12 "$@")
	run_capture "$dir" "" none
}

run_g8c_headless() {
	RECORDING_NAME=recording.rs12
	PATCH_RECORDING_NAME=recording-patch.rs12
	echo "run-gate8: g8c headless/capture (/12, headless host, headless defaults)"
	run_capture_headless_g8c "$OUT/g8c/headless/capture"
	echo "run-gate8: g8c headless-off/capture (/12, headless host, the three compensations off)"
	run_capture_headless_g8c "$OUT/g8c/headless-off/capture" GRC_HEADLESS_CANVAS_TEXTURE=off \
		GRC_HEADLESS_PARTICLES=off GRC_PREDRAW_PUMP=0
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8
}

run_g8c_headless_receivers() {
	RECORDING_NAME=recording.rs12
	PATCH_RECORDING_NAME=recording-patch.rs12
	local leg
	for leg in headless headless-off; do
		RECEIVER_EXTRA_ENV=(RS_RECEIVER_PROTOCOL=12)
		run_rendered_receiver "$OUT/g8c/$leg/capture" "$OUT/g8c/$leg/receiver"
	done
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_PROTOCOL=12)
	run_rendered_receiver "$OUT/g8c/headless/capture" "$OUT/g8c/headless/receiver-patch"
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8
}

run_g8c() {
	run_import_g8c
	run_g8c_headless
	echo "run-gate8: bringing up private gamescope for g8c's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8c"
	echo "run-gate8: g8c reference (unarmed, rendered at 640x360)"
	mkdir -p "$OUT/g8c/reference/shots"
	LEG_ENV=(RS_FIXTURE_SHOT_DIR="$OUT/g8c/reference/shots" RS_FIXTURE_STEP_LOG="$OUT/g8c/reference/steps.jsonl")
	run_rendered "$OUT/g8c/reference" "$G8C_FIXTURE_DIR"
	echo "run-gate8: g8c capture (/8, armed at birth, on the rendered host)"
	run_capture_rendered_g8c "$OUT/g8c/capture"
	legs_par_begin
	echo "run-gate8: g8c receivers (full and patch sinks)"
	run_rendered_receiver "$OUT/g8c/capture" "$OUT/g8c/receiver"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	run_rendered_receiver "$OUT/g8c/capture" "$OUT/g8c/receiver-patch"
	legs_par_end
	run_g8c_headless_receivers
	gs_teardown "$OUT/gamescope-g8c"
	GS_RUN_DIR=""
}

# ------------------------------------------------------------------------------------ g8ctl
G8CTL_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate8-ct-late"
# LAR1: the `deferred` leg loads the capture in the loader's
# `_enter_tree`, before any CanvasTexture exists, and defers the arm to frame 12
# (GRC_ARM_DEFER_FRAMES=11), so every CanvasTexture is adopted from the registry's recorded channels;
# its receivers are judged against the unarmed reference. The `late` leg loads the capture at frame
# 12, after everything exists (load-late, the residual path under F1): the cached `.tres` is adopted
# from the resource cache (PM9) and the runtime CanvasTextures are refused, typed no-image.
# GRC_UNKNOWN_ITEM=skip as every late gate 8 leg. GRC_ADOPT_FAULT=no-resources (on `late`) is the
# capture with no lazy adoption; registry-off (on `deferred`) records nothing, LAR1's sabotage.
G8CTL_ARM_FRAME=12
G8CTL_LATE_ENV=(GRC_STREAM_VERSION=8 GRC_ADOPT=arm RS_FIXTURE_ARM=late RS_FIXTURE_ARM_FRAME=$G8CTL_ARM_FRAME \
	GRC_UNKNOWN_ITEM=skip)
G8CTL_DEFERRED_ENV=(GRC_STREAM_VERSION=8 GRC_ADOPT=arm RS_FIXTURE_ARM=deferred \
	GRC_ARM_DEFER_FRAMES=$((G8CTL_ARM_FRAME - 1)) GRC_UNKNOWN_ITEM=skip)

run_import_g8ctl() {
	echo "run-gate8: g8ctl import (fixture, receiver)"
	LEG_ENV=()
	run_headless "$OUT/g8ctl/import/fixture" none -- mise exec -- godot --headless --path "$G8CTL_FIXTURE_DIR" --import
	run_headless "$OUT/g8ctl/import/receiver" none -- mise exec -- godot --headless --path "$RECEIVER_DIR" --import
	[ -f "$OUT/g8ctl/import/fixture/skipped-by-tier.txt" ] && return 0
	if [ "$(cat "$OUT/g8ctl/import/fixture/exit-code.txt")" != "0" ]; then
		echo "run-gate8: g8ctl import (fixture) failed, see $OUT/g8ctl/import/fixture/stdout.log" >&2
		exit 1
	fi
}

# run_capture_rendered_g8ctl <dir> <env word...>: an armed /8 capture on the rendered host (the
# private gamescope): both sinks, the store, the step log and the fixture's own shots.
run_capture_rendered_g8ctl() {
	local dir="$1"
	shift
	mkdir -p "$dir/evidence" "$dir/store" "$dir/shots"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm "$@"
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/$RECORDING_NAME"
		GRC_STREAM_PATCH_OUT="$dir/$PATCH_RECORDING_NAME" GRC_RESOURCE_STORE_DIR="$dir/store"
		RS_FIXTURE_STEP_LOG="$dir/steps.jsonl" RS_FIXTURE_SHOT_DIR="$dir/shots"
	)
	run_rendered "$dir" "$G8CTL_FIXTURE_DIR"
}

run_g8ctl() {
	run_import_g8ctl
	echo "run-gate8: bringing up private gamescope for g8ctl's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8ctl"
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8
	echo "run-gate8: g8ctl reference (unarmed, rendered at 640x360)"
	mkdir -p "$OUT/g8ctl/reference/shots"
	LEG_ENV=(RS_FIXTURE_SHOT_DIR="$OUT/g8ctl/reference/shots" RS_FIXTURE_STEP_LOG="$OUT/g8ctl/reference/steps.jsonl")
	run_rendered "$OUT/g8ctl/reference" "$G8CTL_FIXTURE_DIR"
	echo "run-gate8: g8ctl deferred/capture (/8, loaded at birth, armed at frame $G8CTL_ARM_FRAME: CanvasTextures adopted from the registry)"
	run_capture_rendered_g8ctl "$OUT/g8ctl/deferred/capture" "${G8CTL_DEFERRED_ENV[@]}"
	echo "run-gate8: g8ctl late/capture (/8, loaded at frame $G8CTL_ARM_FRAME: the residual path, PM9 adopted, runtime refused)"
	run_capture_rendered_g8ctl "$OUT/g8ctl/late/capture" "${G8CTL_LATE_ENV[@]}"
	echo "run-gate8: g8ctl fault-no-resources/capture (late, GRC_ADOPT_FAULT=no-resources)"
	run_capture_rendered_g8ctl "$OUT/g8ctl/fault-no-resources/capture" "${G8CTL_LATE_ENV[@]}" \
		GRC_ADOPT_FAULT=no-resources
	echo "run-gate8: g8ctl sabotage-registry-off/capture (deferred, GRC_ADOPT_FAULT=registry-off)"
	run_capture_rendered_g8ctl "$OUT/g8ctl/sabotage-registry-off/capture" "${G8CTL_DEFERRED_ENV[@]}" \
		GRC_ADOPT_FAULT=registry-off
	echo "run-gate8: g8ctl receivers of the deferred capture (full and patch sinks)"
	run_rendered_receiver "$OUT/g8ctl/deferred/capture" "$OUT/g8ctl/deferred/receiver"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	run_rendered_receiver "$OUT/g8ctl/deferred/capture" "$OUT/g8ctl/deferred/receiver-patch"
	gs_teardown "$OUT/gamescope-g8ctl"
	GS_RUN_DIR=""
}

# ------------------------------------------------------------------------------------ g8ctsp
G8CTSP_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate8-ct-spine"
# LATE-SPINE (late-arm spine CanvasTexture adoption): the capture loads at fixture frame 8 and its
# arm is deferred (GRC_ARM_DEFER_FRAMES=6) to frame 14, after the runtime CanvasTexture (frame 10)
# but before the arm; adopted under GRC_ADOPT=arm from the canvas_texture_* hooks' registry (the
# draw's own texture reference -- the drawing node has no `texture`). GRC_ADOPT_FAULT=no-resources is
# the pre-LATE-SPINE capture (nothing adopted lazily: the draw stays unknown-texture).
G8CTSP_LATE_ENV=(GRC_STREAM_VERSION=8 GRC_ADOPT=arm RS_FIXTURE_ARM_FRAME=8 GRC_ARM_DEFER_FRAMES=6 \
	GRC_UNKNOWN_ITEM=skip)

run_import_g8ctsp() {
	echo "run-gate8: g8ctsp import (fixture, receiver)"
	LEG_ENV=()
	run_headless "$OUT/g8ctsp/import/fixture" none -- mise exec -- godot --headless --path "$G8CTSP_FIXTURE_DIR" --import
	run_headless "$OUT/g8ctsp/import/receiver" none -- mise exec -- godot --headless --path "$RECEIVER_DIR" --import
	[ -f "$OUT/g8ctsp/import/fixture/skipped-by-tier.txt" ] && return 0
	if [ "$(cat "$OUT/g8ctsp/import/fixture/exit-code.txt")" != "0" ]; then
		echo "run-gate8: g8ctsp import (fixture) failed, see $OUT/g8ctsp/import/fixture/stdout.log" >&2
		exit 1
	fi
}

# run_capture_rendered_g8ctsp <dir> <env word...>: an armed /8 capture on the rendered host (the
# private gamescope): both sinks, the store, the step log and the fixture's own shots.
run_capture_rendered_g8ctsp() {
	local dir="$1"
	shift
	mkdir -p "$dir/evidence" "$dir/store" "$dir/shots"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm "$@"
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/$RECORDING_NAME"
		GRC_STREAM_PATCH_OUT="$dir/$PATCH_RECORDING_NAME" GRC_RESOURCE_STORE_DIR="$dir/store"
		RS_FIXTURE_STEP_LOG="$dir/steps.jsonl" RS_FIXTURE_SHOT_DIR="$dir/shots"
	)
	run_rendered "$dir" "$G8CTSP_FIXTURE_DIR"
}

run_g8ctsp() {
	run_import_g8ctsp
	echo "run-gate8: bringing up private gamescope for g8ctsp's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8ctsp"
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8
	echo "run-gate8: g8ctsp reference (unarmed, rendered at 640x360)"
	mkdir -p "$OUT/g8ctsp/reference/shots"
	LEG_ENV=(RS_FIXTURE_SHOT_DIR="$OUT/g8ctsp/reference/shots" RS_FIXTURE_STEP_LOG="$OUT/g8ctsp/reference/steps.jsonl")
	run_rendered "$OUT/g8ctsp/reference" "$G8CTSP_FIXTURE_DIR"
	echo "run-gate8: g8ctsp late/capture (/8, loaded at frame 8, arm deferred to frame 14, GRC_ADOPT=arm)"
	run_capture_rendered_g8ctsp "$OUT/g8ctsp/late/capture" "${G8CTSP_LATE_ENV[@]}"
	echo "run-gate8: g8ctsp fault-no-resources/capture (GRC_ADOPT_FAULT=no-resources)"
	run_capture_rendered_g8ctsp "$OUT/g8ctsp/fault-no-resources/capture" "${G8CTSP_LATE_ENV[@]}" \
		GRC_ADOPT_FAULT=no-resources
	echo "run-gate8: g8ctsp receivers (full and patch sinks), judged against the reference shots"
	run_rendered_receiver "$OUT/g8ctsp/late/capture" "$OUT/g8ctsp/late/receiver"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	run_rendered_receiver "$OUT/g8ctsp/late/capture" "$OUT/g8ctsp/late/receiver-patch"
	gs_teardown "$OUT/gamescope-g8ctsp"
	GS_RUN_DIR=""
}

# ------------------------------------------------------------------------------------ g8res
G8RES_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate8-res"
# LATE-RES (fidelity gap #5): the late arm (fixtures/gate8-res/loader.gd at frame 12, after every
# pre-arm resource exists), then a post-arm draw referencing a pre-arm texture, a pre-arm
# ParticleProcessMaterial and a pre-arm item. Adopted under GRC_ADOPT=arm at their first post-arm
# reference; GRC_UNKNOWN_ITEM=skip as every late gate 8 leg. GRC_ADOPT_FAULT=no-resources is the
# pre-LATE-RES capture (nothing adopted lazily: unknown-texture, unknown-material, unknown items).
# LAR5: the pre-arm emitter is refused preload-particles on the late arm, so the emitter and its
# process material are judged on the deferred arm (loader.gd RS_FIXTURE_ARM=deferred: loaded at
# birth, armed at frame 12 by GRC_ARM_DEFER_FRAMES=11, adopted from the late-arm registry).
G8RES_LATE_ENV=(GRC_STREAM_VERSION=12 GRC_ADOPT=arm RS_FIXTURE_ARM=late RS_FIXTURE_ARM_FRAME=12 \
	GRC_UNKNOWN_ITEM=skip)
G8RES_DEFERRED_ENV=(GRC_STREAM_VERSION=12 GRC_ADOPT=arm RS_FIXTURE_ARM=deferred RS_FIXTURE_ARM_FRAME=12 \
	GRC_ARM_DEFER_FRAMES=11 GRC_UNKNOWN_ITEM=skip)

run_import_g8res() {
	echo "run-gate8: g8res import (fixture)"
	LEG_ENV=()
	run_headless "$OUT/g8res/import/fixture" none -- mise exec -- godot --headless --path "$G8RES_FIXTURE_DIR" --import
	[ -f "$OUT/g8res/import/fixture/skipped-by-tier.txt" ] && return 0
	if [ "$(cat "$OUT/g8res/import/fixture/exit-code.txt")" != "0" ]; then
		echo "run-gate8: g8res import (fixture) failed, see $OUT/g8res/import/fixture/stdout.log" >&2
		exit 1
	fi
}

# run_capture_rendered_g8res <dir> <env word...>: an armed /12 capture on the rendered host (the
# private gamescope): both sinks, the store and the evidence.
run_capture_rendered_g8res() {
	local dir="$1"
	shift
	mkdir -p "$dir/evidence" "$dir/store"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm "$@"
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/$RECORDING_NAME"
		GRC_STREAM_PATCH_OUT="$dir/$PATCH_RECORDING_NAME" GRC_RESOURCE_STORE_DIR="$dir/store"
	)
	RENDERED_EXTRA_ARGS=(--fixed-fps 60)
	run_rendered "$dir" "$G8RES_FIXTURE_DIR"
	RENDERED_EXTRA_ARGS=()
}

run_g8res() {
	run_import_g8res
	echo "run-gate8: bringing up private gamescope for g8res's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8res"
	RECORDING_NAME=recording.rs12
	PATCH_RECORDING_NAME=recording-patch.rs12
	echo "run-gate8: g8res late/capture (/12, armed at frame 12, GRC_ADOPT=arm: texture and items adopted, the emitter refused preload-particles)"
	run_capture_rendered_g8res "$OUT/g8res/late/capture" "${G8RES_LATE_ENV[@]}"
	echo "run-gate8: g8res deferred/capture (/12, loaded at birth, armed at frame 12: emitter and process materials adopted from the registry; LAR5)"
	run_capture_rendered_g8res "$OUT/g8res/deferred/capture" "${G8RES_DEFERRED_ENV[@]}"
	echo "run-gate8: g8res fault-no-resources/capture (late, GRC_ADOPT_FAULT=no-resources)"
	run_capture_rendered_g8res "$OUT/g8res/fault-no-resources/capture" "${G8RES_LATE_ENV[@]}" \
		GRC_ADOPT_FAULT=no-resources
	echo "run-gate8: g8res sabotage-registry-queue-drop/capture (deferred, GRC_ADOPT_FAULT=registry-queue-drop: the loader-thread texture is never adopted; LAR6)"
	run_capture_rendered_g8res "$OUT/g8res/sabotage-registry-queue-drop/capture" "${G8RES_DEFERRED_ENV[@]}" \
		GRC_ADOPT_FAULT=registry-queue-drop
	gs_teardown "$OUT/gamescope-g8res"
	GS_RUN_DIR=""
	# LAR5: back to the /8 names, as g8pt does (a later group, g8a with --legs g8res,g8a, reads them).
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8
}

# ------------------------------------------------------------------------------------ g8cg
G8CG_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate8-cg"
# The late arm frame (fixtures/gate8-cg/loader.gd, expected.json arm_frame).
G8CG_ARM_FRAME=12
G8CG_SABOTAGES=(drop-canvas-group full-backbuffer-copy)

run_import_g8cg() {
	echo "run-gate8: g8cg import (fixture, receiver)"
	LEG_ENV=()
	run_headless "$OUT/g8cg/import/fixture" none -- mise exec -- godot --headless --path "$G8CG_FIXTURE_DIR" --import
	LEG_ENV=()
	run_headless "$OUT/g8cg/import/receiver" none -- mise exec -- godot --headless --path "$RECEIVER_DIR" --import
	local leg
	for leg in fixture receiver; do
		[ -f "$OUT/g8cg/import/$leg/skipped-by-tier.txt" ] && continue
		if [ "$(cat "$OUT/g8cg/import/$leg/exit-code.txt")" != "0" ]; then
			echo "run-gate8: g8cg import ($leg) failed, see $OUT/g8cg/import/$leg/stdout.log" >&2
			exit 1
		fi
	done
}

# run_capture_g8cg <dir> <born|late> <env word...>: a headless capture of the fixture (both sinks,
# the store, the step log), armed at birth or at fixture frame G8CG_ARM_FRAME.
run_capture_g8cg() {
	local dir="$1" arm="$2"
	shift 2
	mkdir -p "$dir"
	CAPTURE_FIXTURE_DIR="$G8CG_FIXTURE_DIR"
	CAPTURE_EXTRA_ENV=("$@" RS_FIXTURE_ARM="$arm" RS_FIXTURE_ARM_FRAME="$G8CG_ARM_FRAME")
	run_capture "$dir" "" none
}

run_g8cg() {
	run_import_g8cg
	RECORDING_NAME=recording.rs10
	PATCH_RECORDING_NAME=recording-patch.rs10
	echo "run-gate8: g8cg capture (/10, armed at birth)"
	run_capture_g8cg "$OUT/g8cg/capture" born GRC_STREAM_VERSION=10
	echo "run-gate8: g8cg late/capture (/10, armed at frame $G8CG_ARM_FRAME, GRC_ADOPT=arm)"
	run_capture_g8cg "$OUT/g8cg/late/capture" late GRC_STREAM_VERSION=10 GRC_ADOPT=arm \
		GRC_UNKNOWN_ITEM=skip GRC_TEXTURE_DECODE=engine
	RECORDING_NAME=recording.rs9
	PATCH_RECORDING_NAME=recording-patch.rs9
	echo "run-gate8: g8cg capture-v9 (/9, the negative control: the pre-/10 wire)"
	run_capture_g8cg "$OUT/g8cg/capture-v9" born GRC_STREAM_VERSION=9

	echo "run-gate8: bringing up private gamescope for g8cg's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8cg"
	legs_par_begin
	local r
	for r in reference reference-repeat; do
		echo "run-gate8: g8cg $r (unarmed, rendered at 640x360)"
		mkdir -p "$OUT/g8cg/$r/shots"
		# CGR: each reference run gets a private user data dir, so its GLES3 shader cache
		# (user://shader_cache) starts empty; a shared one let the repeat load the first run's (or,
		# in a parallel region, a concurrently written) program binaries and differ.
		mkdir -p "$OUT/g8cg/$r/xdg-data"
		LEG_ENV=(RS_FIXTURE_SHOT_DIR="$OUT/g8cg/$r/shots" RS_FIXTURE_STEP_LOG="$OUT/g8cg/$r/steps.jsonl"
			XDG_DATA_HOME="$OUT/g8cg/$r/xdg-data")
		run_rendered "$OUT/g8cg/$r" "$G8CG_FIXTURE_DIR"
	done
	echo "run-gate8: g8cg receiver-v9 (the /9 capture replayed)"
	run_rendered_receiver "$OUT/g8cg/capture-v9" "$OUT/g8cg/receiver-v9"
	RECORDING_NAME=recording.rs10
	PATCH_RECORDING_NAME=recording-patch.rs10
	echo "run-gate8: g8cg receivers (/10 full and patch sinks, the late capture)"
	run_rendered_receiver "$OUT/g8cg/capture" "$OUT/g8cg/receiver"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	run_rendered_receiver "$OUT/g8cg/capture" "$OUT/g8cg/receiver-patch"
	run_rendered_receiver "$OUT/g8cg/late/capture" "$OUT/g8cg/late/receiver"
	local s
	for s in "${G8CG_SABOTAGES[@]}"; do
		echo "run-gate8: g8cg sabotage-$s (receiver, RS_RECEIVER_SABOTAGE=$s)"
		RECEIVER_EXTRA_ENV=(RS_RECEIVER_SABOTAGE="$s")
		run_rendered_receiver "$OUT/g8cg/capture" "$OUT/g8cg/sabotage-$s/receiver"
	done
	legs_par_end
	rm -rf "$OUT/g8cg/reference/xdg-data" "$OUT/g8cg/reference-repeat/xdg-data"
	gs_teardown "$OUT/gamescope-g8cg"
	GS_RUN_DIR=""
	RECORDING_NAME=recording.rs11
	PATCH_RECORDING_NAME=recording-patch.rs11
	echo "run-gate8: g8cg production client replays"
	run_capture_g8cg "$OUT/g8cg/client-capture" born GRC_STREAM_VERSION=11
	run_capture_g8cg "$OUT/g8cg/client-late-capture" late GRC_STREAM_VERSION=11 GRC_ADOPT=arm \
		GRC_UNKNOWN_ITEM=skip GRC_TEXTURE_DECODE=engine
	( cd "$REPO_ROOT" && quiet_run shared run-gate8:g8cg-client -- mise exec -- pnpm exec tsx --conditions=development \
		"$SCRIPT_DIR/client-replay-check.ts" --source "$OUT" --canvas-group ) \
		>"$OUT/g8cg/client-legs.log" 2>&1 || echo "run-gate8: g8cg client legs failed, see $OUT/g8cg/client-legs.log" >&2
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8
}

# ------------------------------------------------------------------------------------ g8mm
G8MM_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate8-mm"
# The frame the capture sabotages start at (fixtures/gate8-mm/expected.json sabotage_frame): every
# cell is live by then, and steps 1 and 2 (frames 20 and 40) fall either side of it.
G8MM_SABOTAGE_FRAME=30
G8MM_SABOTAGES=(perturb-instance stale-buffer)
# PM9, LAR2: the `deferred` arm loads the capture
# in the loader's _enter_tree and defers the arm to frame 12 (GRC_ARM_DEFER_FRAMES=11), so every
# multimesh is adopted from the registry's recorded allocation; the `late` arm
# (fixtures/gate8-mm/loader.gd RS_FIXTURE_ARM=late at frame 12, after every multimesh and draw
# exists: load-late) refuses every one, typed preload-multimesh (F1). Both under GRC_ADOPT=arm,
# GRC_UNKNOWN_ITEM=skip as every late gate 8 leg. On `deferred`: GRC_ADOPT_FAULT=no-resources (no
# lazy adoption: every add_multimesh unknown-multimesh), registry-off (nothing recorded: fails
# mm-registry-source) and registry-mm-stride (PM9's stride guess: fails mm-registry-exact).
G8MM_ARM_FRAME=12
G8MM_LATE_ENV=(GRC_STREAM_VERSION=11 GRC_ADOPT=arm RS_FIXTURE_ARM=late RS_FIXTURE_ARM_FRAME=$G8MM_ARM_FRAME \
	GRC_UNKNOWN_ITEM=skip)
G8MM_DEFERRED_ENV=(GRC_STREAM_VERSION=11 GRC_ADOPT=arm RS_FIXTURE_ARM=deferred \
	GRC_ARM_DEFER_FRAMES=$((G8MM_ARM_FRAME - 1)) GRC_UNKNOWN_ITEM=skip)
G8MM_ONLY_LATE="${G8MM_ONLY_LATE:-0}"

run_import_g8mm() {
	echo "run-gate8: g8mm import (fixture, receiver)"
	LEG_ENV=()
	run_headless "$OUT/g8mm/import/fixture" none -- mise exec -- godot --headless --path "$G8MM_FIXTURE_DIR" --import
	LEG_ENV=()
	run_headless "$OUT/g8mm/import/receiver" none -- mise exec -- godot --headless --path "$RECEIVER_DIR" --import
	local leg
	for leg in fixture receiver; do
		[ -f "$OUT/g8mm/import/$leg/skipped-by-tier.txt" ] && continue
		if [ "$(cat "$OUT/g8mm/import/$leg/exit-code.txt")" != "0" ]; then
			echo "run-gate8: g8mm import ($leg) failed, see $OUT/g8mm/import/$leg/stdout.log" >&2
			exit 1
		fi
	done
}

# run_capture_rendered_g8mm <dir> <env word...>: an armed capture on the rendered host (the private
# gamescope) at --fixed-fps 60: both sinks, the store, the hook log, the step log, the fixture's
# frame log and its shots.
run_capture_rendered_g8mm() {
	local dir="$1"
	shift
	mkdir -p "$dir/evidence" "$dir/store" "$dir/shots"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm "$@"
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/$RECORDING_NAME"
		GRC_STREAM_PATCH_OUT="$dir/$PATCH_RECORDING_NAME" GRC_RESOURCE_STORE_DIR="$dir/store"
		RS_FIXTURE_STEP_LOG="$dir/steps.jsonl" RS_FIXTURE_SHOT_DIR="$dir/shots"
		RS_FIXTURE_MM_LOG="$dir/mm-frames.jsonl"
	)
	RENDERED_EXTRA_ARGS=(--fixed-fps 60)
	run_rendered "$dir" "$G8MM_FIXTURE_DIR"
	RENDERED_EXTRA_ARGS=()
}

# g8mm_prev_seqs <capture dir>: the CSV of the seqs published at each settle frame's previous frame
# (the receivers shoot them too, beside the reference's step-<k>-prev.png).
g8mm_prev_seqs() {
	local f out=""
	for f in $(python3 -c 'import json,sys
for l in open(sys.argv[1]):
    l=l.strip()
    if l: print(json.loads(l)["settle_frame"])' "$1/steps.jsonl" 2>/dev/null); do
		out="$out${out:+,}$(seq_at_frame "$1/$RECORDING_NAME" "$((f - 1))")"
	done
	echo "$out"
}

# run_g8mm_late (PM9, LAR2): the late-armed captures and the deferred capture's native receivers,
# in g8mm's gamescope.
run_g8mm_late() {
	echo "run-gate8: g8mm deferred/capture (/11, loaded at birth, armed at frame $G8MM_ARM_FRAME: multimeshes adopted from the registry)"
	run_capture_rendered_g8mm "$OUT/g8mm/deferred/capture" "${G8MM_DEFERRED_ENV[@]}"
	echo "run-gate8: g8mm fault-no-resources/capture (deferred, GRC_ADOPT_FAULT=no-resources)"
	run_capture_rendered_g8mm "$OUT/g8mm/fault-no-resources/capture" "${G8MM_DEFERRED_ENV[@]}" \
		GRC_ADOPT_FAULT=no-resources
	local s
	for s in registry-off registry-mm-stride; do
		echo "run-gate8: g8mm sabotage-$s/capture (deferred, GRC_ADOPT_FAULT=$s)"
		run_capture_rendered_g8mm "$OUT/g8mm/sabotage-$s/capture" "${G8MM_DEFERRED_ENV[@]}" \
			GRC_ADOPT_FAULT="$s"
	done
	echo "run-gate8: g8mm late/capture (/11, loaded at frame $G8MM_ARM_FRAME: the residual, every multimesh refused preload-multimesh)"
	run_capture_rendered_g8mm "$OUT/g8mm/late/capture" "${G8MM_LATE_ENV[@]}"
	legs_par_begin
	local cap leg extra
	cap="$OUT/g8mm/deferred/capture"
	extra=""
	[ -f "$cap/steps.jsonl" ] && extra="$(g8mm_prev_seqs "$cap")"
	for leg in deferred/receiver deferred/receiver-patch; do
		echo "run-gate8: g8mm $leg (native, /11)"
		RECEIVER_EXTRA_ENV=(RS_RECEIVER_PROTOCOL=11)
		RECEIVER_EXTRA_SHOTS="$extra"
		[ "${leg##*/}" = receiver-patch ] && RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
		RENDERED_EXTRA_ARGS=(--fixed-fps 60)
		run_rendered_receiver "$cap" "$OUT/g8mm/$leg"
	done
	legs_par_end
	RENDERED_EXTRA_ARGS=()
}

# run_g8mm_headless_deferred (LAR2): the deferred arm on the dummy host, whose multimesh getters
# answer 0 instances: the registry's allocation is what the adoption carries (mm-registry-headless).
run_g8mm_headless_deferred() {
	echo "run-gate8: g8mm headless-deferred/capture (/11, headless, loaded at birth, armed at frame $G8MM_ARM_FRAME)"
	mkdir -p "$OUT/g8mm/headless-deferred/capture"
	CAPTURE_FIXTURE_DIR="$G8MM_FIXTURE_DIR"
	CAPTURE_EXTRA_ENV=("${G8MM_DEFERRED_ENV[@]}"
		RS_FIXTURE_MM_LOG="$OUT/g8mm/headless-deferred/capture/mm-frames.jsonl")
	CAPTURE_EXTRA_ARGS=(--fixed-fps 60)
	run_capture "$OUT/g8mm/headless-deferred/capture" "" none
}

run_g8mm() {
	run_import_g8mm
	# The checker validates every recording through rs-core-check too (incremental, a no-op when
	# current).
	echo "run-gate8: g8mm build-rs-core.sh (rs-core-check)"
	mkdir -p "$OUT/g8mm"
	bash "$SCRIPT_DIR/build-rs-core.sh" >"$OUT/g8mm/build-rs-core.log" 2>&1 || {
		echo "run-gate8: build-rs-core.sh failed, see $OUT/g8mm/build-rs-core.log" >&2
		exit 1
	}
	echo "run-gate8: bringing up private gamescope for g8mm's rendered captures"
	gs_start 640 360 "$OUT/gamescope-g8mm"
	RECORDING_NAME=recording.rs11
	PATCH_RECORDING_NAME=recording-patch.rs11
	if [ "$G8MM_ONLY_LATE" = 1 ]; then
		local r
		for r in reference; do
			echo "run-gate8: g8mm $r (unarmed, rendered at 640x360, --fixed-fps 60)"
			mkdir -p "$OUT/g8mm/$r/shots" "$OUT/g8mm/$r/xdg-data"
			LEG_ENV=(RS_FIXTURE_SHOT_DIR="$OUT/g8mm/$r/shots" RS_FIXTURE_STEP_LOG="$OUT/g8mm/$r/steps.jsonl"
				XDG_DATA_HOME="$OUT/g8mm/$r/xdg-data")
			RENDERED_EXTRA_ARGS=(--fixed-fps 60)
			run_rendered "$OUT/g8mm/$r" "$G8MM_FIXTURE_DIR"
		done
		# LAR2: the born capture mm-registry-exact compares the deferred one with.
		echo "run-gate8: g8mm capture (/11, armed at birth, rendered, --fixed-fps 60)"
		run_capture_rendered_g8mm "$OUT/g8mm/capture" GRC_STREAM_VERSION=11
		run_g8mm_late
		rm -rf "$OUT/g8mm/reference/xdg-data"
		gs_teardown "$OUT/gamescope-g8mm"
		GS_RUN_DIR=""
		echo "run-gate8: g8mm headless/capture (/11, headless: no frame_pre_draw)"
		mkdir -p "$OUT/g8mm/headless/capture"
		CAPTURE_FIXTURE_DIR="$G8MM_FIXTURE_DIR"
		CAPTURE_EXTRA_ENV=(GRC_STREAM_VERSION=11 RS_FIXTURE_MM_LOG="$OUT/g8mm/headless/capture/mm-frames.jsonl")
		CAPTURE_EXTRA_ARGS=(--fixed-fps 60)
		run_capture "$OUT/g8mm/headless/capture" "" none
		run_g8mm_headless_deferred
		RECORDING_NAME=recording.rs8
		PATCH_RECORDING_NAME=recording-patch.rs8
		return 0
	fi
	echo "run-gate8: g8mm capture (/11, armed at birth, rendered, --fixed-fps 60)"
	run_capture_rendered_g8mm "$OUT/g8mm/capture" GRC_STREAM_VERSION=11
	local s
	for s in "${G8MM_SABOTAGES[@]}"; do
		echo "run-gate8: g8mm sabotage-$s (capture, $s @$G8MM_SABOTAGE_FRAME)"
		run_capture_rendered_g8mm "$OUT/g8mm/sabotage-$s/capture" GRC_STREAM_VERSION=11 \
			GRC_SABOTAGE="$s" GRC_SABOTAGE_FRAME="$G8MM_SABOTAGE_FRAME"
	done
	RECORDING_NAME=recording.rs10
	PATCH_RECORDING_NAME=recording-patch.rs10
	echo "run-gate8: g8mm capture-v10 (/10, the negative control: no multimesh on the wire)"
	run_capture_rendered_g8mm "$OUT/g8mm/capture-v10" GRC_STREAM_VERSION=10
	# PM2: the unarmed references and the native receivers, in the same gamescope.
	legs_par_begin
	local r
	for r in reference reference-repeat; do
		echo "run-gate8: g8mm $r (unarmed, rendered at 640x360, --fixed-fps 60)"
		mkdir -p "$OUT/g8mm/$r/shots" "$OUT/g8mm/$r/xdg-data"
		# A private user data dir per reference (CGR: no shared GLES3 shader cache).
		LEG_ENV=(RS_FIXTURE_SHOT_DIR="$OUT/g8mm/$r/shots" RS_FIXTURE_STEP_LOG="$OUT/g8mm/$r/steps.jsonl"
			XDG_DATA_HOME="$OUT/g8mm/$r/xdg-data")
		RENDERED_EXTRA_ARGS=(--fixed-fps 60)
		run_rendered "$OUT/g8mm/$r" "$G8MM_FIXTURE_DIR"
	done
	echo "run-gate8: g8mm receiver-v10 (the /10 capture replayed: no multimesh drawn)"
	run_rendered_receiver "$OUT/g8mm/capture-v10" "$OUT/g8mm/receiver-v10"
	RECORDING_NAME=recording.rs11
	PATCH_RECORDING_NAME=recording-patch.rs11
	echo "run-gate8: g8mm receivers (/11 full and patch sinks)"
	local prev=""
	[ -f "$OUT/g8mm/capture/steps.jsonl" ] && prev="$(g8mm_prev_seqs "$OUT/g8mm/capture")"
	RECEIVER_STATE=1
	RECEIVER_EXTRA_SHOTS="$prev"
	run_rendered_receiver "$OUT/g8mm/capture" "$OUT/g8mm/receiver"
	RECEIVER_STATE=1
	RECEIVER_EXTRA_SHOTS="$prev"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	run_rendered_receiver "$OUT/g8mm/capture" "$OUT/g8mm/receiver-patch"
	echo "run-gate8: g8mm sabotage-undrawn-multimesh (receiver: the pre-PM2 planner)"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_SABOTAGE=undrawn-multimesh)
	run_rendered_receiver "$OUT/g8mm/capture" "$OUT/g8mm/sabotage-undrawn-multimesh/receiver"
	echo "run-gate8: g8mm sabotage-ignore-identity-transform (receiver: the pre-UIT receiver)"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_SABOTAGE=ignore-identity-transform)
	run_rendered_receiver "$OUT/g8mm/capture" "$OUT/g8mm/sabotage-ignore-identity-transform/receiver"
	for s in "${G8MM_SABOTAGES[@]}"; do
		echo "run-gate8: g8mm sabotage-$s (receiver on the sabotaged patch sink)"
		prev=""
		[ -f "$OUT/g8mm/sabotage-$s/capture/steps.jsonl" ] && prev="$(g8mm_prev_seqs "$OUT/g8mm/sabotage-$s/capture")"
		RECEIVER_EXTRA_SHOTS="$prev"
		RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
		run_rendered_receiver "$OUT/g8mm/sabotage-$s/capture" "$OUT/g8mm/sabotage-$s/receiver-patch"
	done
	legs_par_end
	# PM9: the late-armed captures and their native receivers.
	run_g8mm_late
	rm -rf "$OUT/g8mm/reference/xdg-data" "$OUT/g8mm/reference-repeat/xdg-data"
	gs_teardown "$OUT/gamescope-g8mm"
	GS_RUN_DIR=""
	RECORDING_NAME=recording.rs11
	PATCH_RECORDING_NAME=recording-patch.rs11
	echo "run-gate8: g8mm headless/capture (/11, headless: no frame_pre_draw)"
	mkdir -p "$OUT/g8mm/headless/capture"
	CAPTURE_FIXTURE_DIR="$G8MM_FIXTURE_DIR"
	CAPTURE_EXTRA_ENV=(GRC_STREAM_VERSION=11 RS_FIXTURE_MM_LOG="$OUT/g8mm/headless/capture/mm-frames.jsonl")
	CAPTURE_EXTRA_ARGS=(--fixed-fps 60)
	run_capture "$OUT/g8mm/headless/capture" "" none
	run_g8mm_headless_deferred
	echo "run-gate8: g8mm production client replays"
	(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development \
		"$SCRIPT_DIR/client-replay-check.ts" --source "$OUT" --multimesh) \
		>"$OUT/g8mm/client-legs.log" 2>&1 || echo "run-gate8: g8mm client legs failed, see $OUT/g8mm/client-legs.log" >&2

	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8
}

# ------------------------------------------------------------------------------------ g8pt
G8PT_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate8-pt"
# The frame the capture sabotages start at (fixtures/gate8-pt/expected.json sabotage_frame): every
# emitter is live by then, and D_ONESHOT's second restart (step 2, frame 40) falls after it.
G8PT_SABOTAGE_FRAME=30
G8PT_SABOTAGES=(perturb-seed drop-restart)
# Every g8pt capture: /12 (or the /11 control) with the node map connected (GRC_ADOPT=arm), which
# the particle_process_material builtin reads through (render-stream-12.md).
G8PT_ENV=(GRC_ADOPT=arm)
# PM6a: every rendered g8pt leg runs to frame 120, past the fixture's tail shots (95 and 110:
# D_ONESHOT's second burst alive, then gone one lifetime after its restart at 40).
G8PT_QUIT=120
G8PT_TAIL_FRAMES=(95 110)
# PM6a: the receiver sabotages (render-stream-12.md "As built (PM6a)"): the pre-PM6 planner, and a
# receiver that ignores particle_emits.
G8PT_RECEIVER_SABOTAGES=(undrawn-particles ignore-particle-emits)
# PM7: the late arm (fixtures/gate8-pt/loader.gd RS_FIXTURE_ARM=late at frame 12, after every
# emitter has drawn), adopted under GRC_ADOPT=arm; GRC_UNKNOWN_ITEM=skip as every late gate 8 leg.
G8PT_LATE_ENV=(GRC_STREAM_VERSION=12 RS_FIXTURE_ARM=late RS_FIXTURE_ARM_FRAME=12 GRC_UNKNOWN_ITEM=skip)
# LAR4: the deferred arm (loader.gd RS_FIXTURE_ARM=deferred): loaded at birth, armed at frame 12 by
# GRC_ARM_DEFER_FRAMES=11, so every resource is adopted from the late-arm registry.
G8PT_DEFERRED_ENV=(GRC_STREAM_VERSION=12 RS_FIXTURE_ARM=deferred RS_FIXTURE_ARM_FRAME=12 GRC_ARM_DEFER_FRAMES=11 GRC_UNKNOWN_ITEM=skip)
G8PT_ONLY_LATE="${G8PT_ONLY_LATE:-0}"

# g8pt_extra_seqs <capture dir>: the CSV of the seqs published at each settle frame's previous frame
# and at each tail frame (the receivers shoot them beside the settle seqs).
g8pt_extra_seqs() {
	local f out=""
	for f in $(python3 -c 'import json,sys
for l in open(sys.argv[1]):
    l=l.strip()
    if l: print(json.loads(l)["settle_frame"] - 1)' "$1/steps.jsonl" 2>/dev/null) "${G8PT_TAIL_FRAMES[@]}"; do
		out="$out${out:+,}$(seq_at_frame "$1/$RECORDING_NAME" "$f")"
	done
	echo "$out"
}

run_import_g8pt() {
	echo "run-gate8: g8pt import (fixtures gate8-pt, gate8-mm and gate8-ptc, receiver)"
	local leg project
	for leg in fixture mm-fixture ptc-fixture receiver; do
		project="$G8PT_FIXTURE_DIR"
		[ "$leg" = mm-fixture ] && project="$G8MM_FIXTURE_DIR"
		[ "$leg" = ptc-fixture ] && project="$G8PTC_FIXTURE_DIR"
		[ "$leg" = receiver ] && project="$RECEIVER_DIR"
		LEG_ENV=()
		run_headless "$OUT/g8pt/import/$leg" none -- mise exec -- godot --headless --path "$project" --import
		[ -f "$OUT/g8pt/import/$leg/skipped-by-tier.txt" ] && continue
		if [ "$(cat "$OUT/g8pt/import/$leg/exit-code.txt")" != "0" ]; then
			echo "run-gate8: g8pt import ($leg) failed, see $OUT/g8pt/import/$leg/stdout.log" >&2
			exit 1
		fi
	done
}

# run_capture_rendered_g8pt <dir> <env word...>: an armed capture of gate8-pt on the rendered host
# (the private gamescope) at --fixed-fps 60: both sinks, the store, the hook log and the step log.
run_capture_rendered_g8pt() {
	local dir="$1"
	shift
	mkdir -p "$dir/evidence" "$dir/store"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm "${G8PT_ENV[@]}" "$@"
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/$RECORDING_NAME"
		GRC_STREAM_PATCH_OUT="$dir/$PATCH_RECORDING_NAME" GRC_RESOURCE_STORE_DIR="$dir/store"
		RS_FIXTURE_STEP_LOG="$dir/steps.jsonl" RS_FIXTURE_QUIT_FRAME="$G8PT_QUIT"
	)
	RENDERED_EXTRA_ARGS=(--fixed-fps 60)
	run_rendered "$dir" "$G8PT_FIXTURE_DIR"
	RENDERED_EXTRA_ARGS=()
}

# run_capture_headless_g8pt <dir> <fixture dir> <env word...>: an armed headless /12 capture at
# --fixed-fps 60, both sinks and the store.
run_capture_headless_g8pt() {
	local dir="$1" fixture="$2"
	shift 2
	mkdir -p "$dir"
	CAPTURE_FIXTURE_DIR="$fixture"
	CAPTURE_EXTRA_ENV=("${G8PT_ENV[@]}" "$@")
	CAPTURE_EXTRA_ARGS=(--fixed-fps 60)
	run_capture "$dir" "" none
}

# run_g8pt_references: the unarmed references (PM6a), each with its own user data dir.
run_g8pt_references() {
	local r
	for r in reference reference-repeat; do
		echo "run-gate8: g8pt $r (unarmed, rendered at 640x360, --fixed-fps 60)"
		mkdir -p "$OUT/g8pt/$r/shots" "$OUT/g8pt/$r/xdg-data"
		# A private user data dir per reference (CGR: no shared GLES3 shader cache).
		LEG_ENV=(RS_FIXTURE_SHOT_DIR="$OUT/g8pt/$r/shots" RS_FIXTURE_STEP_LOG="$OUT/g8pt/$r/steps.jsonl"
			RS_FIXTURE_QUIT_FRAME="$G8PT_QUIT" XDG_DATA_HOME="$OUT/g8pt/$r/xdg-data")
		RENDERED_EXTRA_ARGS=(--fixed-fps 60)
		run_rendered "$OUT/g8pt/$r" "$G8PT_FIXTURE_DIR"
	done
}

# PFB (render-stream-12.md "As built (PFB)"): fixtures/gate8-ptc, three emitters whose colour
# comes from the process material, on both backends: the unarmed references on gl_compatibility
# (the runner's opengl3) and on Forward+ (the last --rendering-method/--rendering-driver wins), an
# armed /12 capture on the Forward+ host, and the native gl_compatibility receivers of it (honest,
# and under the receiver sabotage gl-particle-colors: the pre-PFB receiver). A host without Vulkan
# falls back to opengl3; the fixture prints its rendering method and the checks type that leg
# unavailable.
G8PTC_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate8-ptc"
G8PTC_QUIT=40
G8PTC_FWDPLUS_ARGS=(--rendering-method forward_plus --rendering-driver vulkan)
# PSE: no-subparticle-stub is the pre-PSE receiver (the switched cells' emit_subparticle left in).
G8PTC_RECEIVER_SABOTAGES=(gl-particle-colors no-subparticle-stub)
G8PT_ONLY_PTC="${G8PT_ONLY_PTC:-0}"

run_g8pt_ptc() {
	local r
	for r in reference-gl reference-fwdplus; do
		echo "run-gate8: g8pt ptc/$r (gate8-ptc unarmed, rendered at 640x360, --fixed-fps 60)"
		mkdir -p "$OUT/g8pt/ptc/$r/shots" "$OUT/g8pt/ptc/$r/xdg-data"
		LEG_ENV=(RS_FIXTURE_SHOT_DIR="$OUT/g8pt/ptc/$r/shots" RS_FIXTURE_STEP_LOG="$OUT/g8pt/ptc/$r/steps.jsonl"
			RS_FIXTURE_QUIT_FRAME="$G8PTC_QUIT" XDG_DATA_HOME="$OUT/g8pt/ptc/$r/xdg-data")
		RENDERED_EXTRA_ARGS=(--fixed-fps 60)
		[ "$r" = reference-fwdplus ] && RENDERED_EXTRA_ARGS+=("${G8PTC_FWDPLUS_ARGS[@]}")
		run_rendered "$OUT/g8pt/ptc/$r" "$G8PTC_FIXTURE_DIR"
	done
	local dir="$OUT/g8pt/ptc/capture"
	echo "run-gate8: g8pt ptc/capture (/12, armed at birth, Forward+ host)"
	mkdir -p "$dir/evidence" "$dir/store"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm "${G8PT_ENV[@]}"
		GRC_STREAM_VERSION=12 GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/$RECORDING_NAME"
		GRC_STREAM_PATCH_OUT="$dir/$PATCH_RECORDING_NAME" GRC_RESOURCE_STORE_DIR="$dir/store"
		RS_FIXTURE_STEP_LOG="$dir/steps.jsonl" RS_FIXTURE_QUIT_FRAME="$G8PTC_QUIT"
		XDG_DATA_HOME="$dir/xdg-data"
	)
	RENDERED_EXTRA_ARGS=(--fixed-fps 60 "${G8PTC_FWDPLUS_ARGS[@]}")
	run_rendered "$dir" "$G8PTC_FIXTURE_DIR"
	rm -rf "$OUT/g8pt/ptc/reference-gl/xdg-data" "$OUT/g8pt/ptc/reference-fwdplus/xdg-data" "$dir/xdg-data"
	echo "run-gate8: g8pt ptc/receiver (native gl_compatibility, /12)"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_PROTOCOL=12)
	RENDERED_EXTRA_ARGS=(--fixed-fps 60)
	run_rendered_receiver "$dir" "$OUT/g8pt/ptc/receiver"
	local s
	for s in "${G8PTC_RECEIVER_SABOTAGES[@]}"; do
		echo "run-gate8: g8pt ptc/sabotage-$s (receiver)"
		RECEIVER_EXTRA_ENV=(RS_RECEIVER_PROTOCOL=12 RS_RECEIVER_SABOTAGE="$s")
		RENDERED_EXTRA_ARGS=(--fixed-fps 60)
		run_rendered_receiver "$dir" "$OUT/g8pt/ptc/sabotage-$s/receiver"
	done
	RENDERED_EXTRA_ARGS=()
}

run_g8pt_client() {
	local ptc="$OUT/g8pt/ptc"
	[ -f "$ptc/capture/recording.rs12" ] || return 0
	echo "run-gate8: g8pt ptc production client (distinct process keys and shared-key sabotage)"
	(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development \
		"$SCRIPT_DIR/client-replay-check.ts" --source "$OUT" --particles) \
		>"$ptc/client-legs.log" 2>&1 || echo "run-gate8: ptc client legs failed, see $ptc/client-legs.log" >&2
}

# run_g8pt_late (PM7): the late-armed captures and their native receivers, in g8pt's gamescope
# (RECORDING_NAME is the /12 one). LAR5: the late capture refuses every pre-arm emitter
# (preload-particles), so like the fault capture (the pre-PM7 capture) it adopts no emitter.
run_g8pt_late() {
	echo "run-gate8: g8pt late/capture (/12, armed at frame 12, GRC_ADOPT=arm: pre-arm emitters refused preload-particles)"
	run_capture_rendered_g8pt "$OUT/g8pt/late/capture" "${G8PT_LATE_ENV[@]}"
	echo "run-gate8: g8pt fault-no-particles/capture (late, GRC_ADOPT_FAULT=no-particles)"
	run_capture_rendered_g8pt "$OUT/g8pt/fault-no-particles/capture" "${G8PT_LATE_ENV[@]}" \
		GRC_ADOPT_FAULT=no-particles
	echo "run-gate8: g8pt late-cmbt/capture (late, RS_FIXTURE_LATE_SHADER=1: the post-arm unknown-shader process material)"
	run_capture_rendered_g8pt "$OUT/g8pt/late-cmbt/capture" "${G8PT_LATE_ENV[@]}" \
		RS_FIXTURE_LATE_SHADER=1
	echo "run-gate8: g8pt deferred/capture (/12, loaded at birth, armed at frame 12: adopted from the registry; LAR4)"
	run_capture_rendered_g8pt "$OUT/g8pt/deferred/capture" "${G8PT_DEFERRED_ENV[@]}"
	echo "run-gate8: g8pt deferred-cmbt/capture (deferred, RS_FIXTURE_LATE_SHADER=1)"
	run_capture_rendered_g8pt "$OUT/g8pt/deferred-cmbt/capture" "${G8PT_DEFERRED_ENV[@]}" \
		RS_FIXTURE_LATE_SHADER=1
	echo "run-gate8: g8pt sabotage-registry-drop-binding/capture (deferred, GRC_ADOPT_FAULT=registry-drop-binding)"
	run_capture_rendered_g8pt "$OUT/g8pt/sabotage-registry-drop-binding/capture" "${G8PT_DEFERRED_ENV[@]}" \
		GRC_ADOPT_FAULT=registry-drop-binding
	echo "run-gate8: g8pt sabotage-registry-off/capture (deferred, GRC_ADOPT_FAULT=registry-off: every emitter refused preload-particles)"
	run_capture_rendered_g8pt "$OUT/g8pt/sabotage-registry-off/capture" "${G8PT_DEFERRED_ENV[@]}" \
		GRC_ADOPT_FAULT=registry-off
	echo "run-gate8: g8pt sabotage-registry-skip-particles/capture (deferred, GRC_ADOPT_FAULT=registry-skip-particles)"
	run_capture_rendered_g8pt "$OUT/g8pt/sabotage-registry-skip-particles/capture" "${G8PT_DEFERRED_ENV[@]}" \
		GRC_ADOPT_FAULT=registry-skip-particles
	# LS1: the deferred arm without draw in its standby table; the shader
	# clock then misses the standby frames' draws (fails standby-clock).
	echo "run-gate8: g8pt sabotage-standby-no-draw/capture (deferred, GRC_STANDBY_FAULT=no-draw)"
	run_capture_rendered_g8pt "$OUT/g8pt/sabotage-standby-no-draw/capture" "${G8PT_DEFERRED_ENV[@]}" \
		GRC_STANDBY_FAULT=no-draw
	legs_par_begin
	local cap leg extra
	for leg in deferred/receiver deferred/receiver-patch deferred-cmbt/receiver fault-no-particles/receiver \
		sabotage-registry-drop-binding/receiver sabotage-registry-skip-particles/receiver; do
		cap="$OUT/g8pt/${leg%%/*}/capture"
		extra=""
		[ -f "$cap/steps.jsonl" ] && extra="$(g8pt_extra_seqs "$cap")"
		echo "run-gate8: g8pt $leg (native, /12)"
		RECEIVER_EXTRA_ENV=(RS_RECEIVER_PROTOCOL=12)
		RECEIVER_EXTRA_SHOTS="$extra"
		[ "${leg##*/}" = receiver-patch ] && RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
		RENDERED_EXTRA_ARGS=(--fixed-fps 60)
		run_rendered_receiver "$cap" "$OUT/g8pt/$leg"
	done
	legs_par_end
	RENDERED_EXTRA_ARGS=()
}

# run_g8pt_headless_deferred (LAR4): the deferred arm on the dummy host with the particles shim (the
# /12 headless default): process parameters must equal the born capture's (pt-registry-params).
run_g8pt_headless_deferred() {
	echo "run-gate8: g8pt headless-deferred/capture (/12, headless, loaded at birth, armed at frame 12; the particles shim by default)"
	run_capture_headless_g8pt "$OUT/g8pt/headless-deferred/capture" "$G8PT_FIXTURE_DIR" "${G8PT_DEFERRED_ENV[@]}"
}

run_g8pt() {
	run_import_g8pt
	echo "run-gate8: g8pt build-rs-core.sh (rs-core-check)"
	mkdir -p "$OUT/g8pt"
	bash "$SCRIPT_DIR/build-rs-core.sh" >"$OUT/g8pt/build-rs-core.log" 2>&1 || {
		echo "run-gate8: build-rs-core.sh failed, see $OUT/g8pt/build-rs-core.log" >&2
		exit 1
	}
	echo "run-gate8: bringing up private gamescope for g8pt's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8pt"
	RECORDING_NAME=recording.rs12
	PATCH_RECORDING_NAME=recording-patch.rs12
	local s
	if [ "$G8PT_ONLY_PTC" = 1 ]; then
		run_g8pt_ptc
		gs_teardown "$OUT/gamescope-g8pt"
		GS_RUN_DIR=""
		run_g8pt_client
		RECORDING_NAME=recording.rs8
		PATCH_RECORDING_NAME=recording-patch.rs8
		return 0
	fi
	if [ "$G8PT_ONLY_LATE" = 1 ]; then
		run_g8pt_references
		run_g8pt_late
		gs_teardown "$OUT/gamescope-g8pt"
		GS_RUN_DIR=""
		RECORDING_NAME=recording.rs12
		PATCH_RECORDING_NAME=recording-patch.rs12
		run_g8pt_headless_deferred
		RECORDING_NAME=recording.rs8
		PATCH_RECORDING_NAME=recording-patch.rs8
		return 0
	fi
	echo "run-gate8: g8pt capture (/12, armed at birth, GRC_ADOPT=arm, rendered, --fixed-fps 60)"
	run_capture_rendered_g8pt "$OUT/g8pt/capture" GRC_STREAM_VERSION=12
	for s in "${G8PT_SABOTAGES[@]}"; do
		echo "run-gate8: g8pt sabotage-$s (capture, $s @$G8PT_SABOTAGE_FRAME)"
		run_capture_rendered_g8pt "$OUT/g8pt/sabotage-$s/capture" GRC_STREAM_VERSION=12 \
			GRC_SABOTAGE="$s" GRC_SABOTAGE_FRAME="$G8PT_SABOTAGE_FRAME"
	done
	# FRZ-P: the particle freeze. frzp is the frozen seat (the fixture freezes
	# A_BOX and D_ONESHOT and nudges the one-shot); frzp-grant is the same scene unfrozen under the
	# grant (the wire-byte-identity witness: the grant alone must not alter transaction bytes).
	echo "run-gate8: g8pt frzp/capture (/12, frozen A_BOX+D_ONESHOT, GRC_FREEZE_PARTICLES=on)"
	run_capture_rendered_g8pt "$OUT/g8pt/frzp/capture" GRC_STREAM_VERSION=12 \
		GRC_FREEZE_PARTICLES=on RS_FIXTURE_FREEZE=1
	echo "run-gate8: g8pt frzp-grant/capture (/12, grant only, no game freeze)"
	run_capture_rendered_g8pt "$OUT/g8pt/frzp-grant/capture" GRC_STREAM_VERSION=12 \
		GRC_FREEZE_PARTICLES=on
	for s in freeze-drop-events freeze-send-positions; do
		echo "run-gate8: g8pt sabotage-$s (capture, frozen seat, $s @$G8PT_SABOTAGE_FRAME)"
		run_capture_rendered_g8pt "$OUT/g8pt/sabotage-$s/capture" GRC_STREAM_VERSION=12 \
			GRC_FREEZE_PARTICLES=on RS_FIXTURE_FREEZE=1 \
			GRC_SABOTAGE="$s" GRC_SABOTAGE_FRAME="$G8PT_SABOTAGE_FRAME"
	done
	# PM6a: the unarmed references and the native receivers (render-stream-12.md "As built
	# (PM6a)"), every one at --fixed-fps 60 in the same gamescope (run_rendered consumes
	# RENDERED_EXTRA_ARGS, so each launch sets it): the receivers simulate the emitters on their own
	# RenderingServer, one transaction a frame.
	legs_par_begin
	run_g8pt_references
	local extra=""
	[ -f "$OUT/g8pt/capture/steps.jsonl" ] && extra="$(g8pt_extra_seqs "$OUT/g8pt/capture")"
	echo "run-gate8: g8pt receiver (the /12 full sink replayed natively: the emitters re-issued)"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_PROTOCOL=12)
	RECEIVER_EXTRA_SHOTS="$extra"
	RENDERED_EXTRA_ARGS=(--fixed-fps 60)
	run_rendered_receiver "$OUT/g8pt/capture" "$OUT/g8pt/receiver"
	echo "run-gate8: g8pt receiver-patch (the /12 patch sink)"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_PROTOCOL=12)
	RECEIVER_EXTRA_SHOTS="$extra"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	RENDERED_EXTRA_ARGS=(--fixed-fps 60)
	run_rendered_receiver "$OUT/g8pt/capture" "$OUT/g8pt/receiver-patch"
	# FRZ-P: the frozen seat's full sink replayed natively (the emitters re-issued, A_BOX and
	# D_ONESHOT's bursts judged against the reference).
	extra=""
	[ -f "$OUT/g8pt/frzp/capture/steps.jsonl" ] && extra="$(g8pt_extra_seqs "$OUT/g8pt/frzp/capture")"
	echo "run-gate8: g8pt frzp/receiver (native, /12, the frozen seat)"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_PROTOCOL=12)
	RECEIVER_EXTRA_SHOTS="$extra"
	RENDERED_EXTRA_ARGS=(--fixed-fps 60)
	run_rendered_receiver "$OUT/g8pt/frzp/capture" "$OUT/g8pt/frzp/receiver"
	echo "run-gate8: g8pt sabotage-freeze-drop-events/receiver (native, /12, the frozen seat, events dropped)"
	extra=""
	[ -f "$OUT/g8pt/sabotage-freeze-drop-events/capture/steps.jsonl" ] &&
		extra="$(g8pt_extra_seqs "$OUT/g8pt/sabotage-freeze-drop-events/capture")"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_PROTOCOL=12)
	RECEIVER_EXTRA_SHOTS="$extra"
	RENDERED_EXTRA_ARGS=(--fixed-fps 60)
	run_rendered_receiver "$OUT/g8pt/sabotage-freeze-drop-events/capture" "$OUT/g8pt/sabotage-freeze-drop-events/receiver"
	for s in "${G8PT_RECEIVER_SABOTAGES[@]}"; do
		echo "run-gate8: g8pt sabotage-$s (receiver)"
		RECEIVER_EXTRA_ENV=(RS_RECEIVER_PROTOCOL=12 RS_RECEIVER_SABOTAGE="$s")
		RECEIVER_EXTRA_SHOTS="$extra"
		RENDERED_EXTRA_ARGS=(--fixed-fps 60)
	run_rendered_receiver "$OUT/g8pt/capture" "$OUT/g8pt/sabotage-$s/receiver"
	done
	echo "run-gate8: g8pt sabotage-drop-restart (receiver on the sabotaged patch sink)"
	extra=""
	[ -f "$OUT/g8pt/sabotage-drop-restart/capture/steps.jsonl" ] &&
		extra="$(g8pt_extra_seqs "$OUT/g8pt/sabotage-drop-restart/capture")"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_PROTOCOL=12)
	RECEIVER_EXTRA_SHOTS="$extra"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	RENDERED_EXTRA_ARGS=(--fixed-fps 60)
	run_rendered_receiver "$OUT/g8pt/sabotage-drop-restart/capture" "$OUT/g8pt/sabotage-drop-restart/receiver-patch"
	legs_par_end
	RENDERED_EXTRA_ARGS=()
	run_g8pt_late
	run_g8pt_ptc
	rm -rf "$OUT/g8pt/reference/xdg-data" "$OUT/g8pt/reference-repeat/xdg-data"
	RECORDING_NAME=recording.rs11
	PATCH_RECORDING_NAME=recording-patch.rs11
	echo "run-gate8: g8pt capture-v11 (/11, the negative control: no particles on the wire)"
	run_capture_rendered_g8pt "$OUT/g8pt/capture-v11" GRC_STREAM_VERSION=11
	gs_teardown "$OUT/gamescope-g8pt"
	GS_RUN_DIR=""
	run_g8pt_client
	RECORDING_NAME=recording.rs12
	PATCH_RECORDING_NAME=recording-patch.rs12
	# HSD: at /12 a headless host arms the shims and the pump by default, so the controls switch
	# them off explicitly and the shim/pump legs (and their /13 twins) take the defaults.
	echo "run-gate8: g8pt headless/capture (/12, headless, GRC_HEADLESS_PARTICLES=off: every emitter RID())"
	run_capture_headless_g8pt "$OUT/g8pt/headless/capture" "$G8PT_FIXTURE_DIR" GRC_STREAM_VERSION=12 \
		GRC_HEADLESS_PARTICLES=off GRC_PREDRAW_PUMP=0 GRC_HEADLESS_CANVAS_TEXTURE=off
	echo "run-gate8: g8pt headless-shim/capture (/12, headless, the particles shim by default)"
	run_capture_headless_g8pt "$OUT/g8pt/headless-shim/capture" "$G8PT_FIXTURE_DIR" GRC_STREAM_VERSION=12
	# W13b: its /13 twin (w13-file-equiv-g8pt: transcoded to /12, it is headless-shim's recording).
	echo "run-gate8: g8pt headless-shim13/capture (/13 twin of headless-shim, the defaults)"
	RECORDING_NAME=recording.rs13 PATCH_RECORDING_NAME=recording-patch.rs13 \
		run_capture_headless_g8pt "$OUT/g8pt/headless-shim13/capture" "$G8PT_FIXTURE_DIR" \
		GRC_STREAM_VERSION=13
	echo "run-gate8: g8pt headless-pump/capture (gate8-mm, /12, headless, the pump by default)"
	# The gate8-mm legs run without GRC_ADOPT, exactly as g8mm's headless/capture (/11) does, so
	# headless-nopump is that leg at /12: the byte-identity witness of a /12 stream without particles
	# (render-stream-12.md "Byte identity with /11").
	G8PT_ENV=()
	run_capture_headless_g8pt "$OUT/g8pt/headless-pump/capture" "$G8MM_FIXTURE_DIR" GRC_STREAM_VERSION=12 \
		RS_FIXTURE_MM_LOG="$OUT/g8pt/headless-pump/capture/mm-frames.jsonl"
	echo "run-gate8: g8pt headless-pump13/capture (/13 twin of headless-pump, W13b; the defaults)"
	RECORDING_NAME=recording.rs13 PATCH_RECORDING_NAME=recording-patch.rs13 \
		run_capture_headless_g8pt "$OUT/g8pt/headless-pump13/capture" "$G8MM_FIXTURE_DIR" \
		GRC_STREAM_VERSION=13 \
		RS_FIXTURE_MM_LOG="$OUT/g8pt/headless-pump13/capture/mm-frames.jsonl"
	echo "run-gate8: g8pt headless-nopump/capture (gate8-mm, /12, headless, GRC_PREDRAW_PUMP=0: pt-pump's control)"
	run_capture_headless_g8pt "$OUT/g8pt/headless-nopump/capture" "$G8MM_FIXTURE_DIR" GRC_STREAM_VERSION=12 \
		GRC_PREDRAW_PUMP=0 GRC_HEADLESS_PARTICLES=off GRC_HEADLESS_CANVAS_TEXTURE=off \
		RS_FIXTURE_MM_LOG="$OUT/g8pt/headless-nopump/capture/mm-frames.jsonl"
	G8PT_ENV=(GRC_ADOPT=arm)
	run_g8pt_headless_deferred
	run_g8pt_native13
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8

}

# run_g8pt_native13 (W13d, render-stream-13.md "As built (W13d)"): the native receiver at /13 on
# g8pt's headless /13 twins and their /12 twins (gate8-w11-tool.ts native-plan --set pt13: the four
# legs W13c's GSW replays, at the same frames), each at --fixed-fps 60 (headless-shim's emitters
# simulate one 1/60 s step a transaction) under <run>/g8pt/<capture's directory>/receiver;
# lib/gate8-w13-native-checks.ts judges them (native-pt13-*, mm13-reference).
run_g8pt_native13() {
	[ -d "$OUT/g8pt/headless-pump13/capture" ] || [ -d "$OUT/g8pt/headless-shim13/capture" ] || return 0
	echo "run-gate8: g8pt native13 legs (gate8-w11-tool.ts native-plan --set pt13)"
	local plan="$OUT/g8pt/native-plan-pt13.tsv" leg capture sink shots sabotage canvas
	if ! (cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development \
		"$SCRIPT_DIR/gate8-w11-tool.ts" native-plan --set pt13 --source "$OUT") >"$plan" 2>"$OUT/g8pt/native-plan-pt13.log"; then
		echo "run-gate8: g8pt native-plan --set pt13 failed, see $OUT/g8pt/native-plan-pt13.log" >&2
		return 0
	fi
	gs_start 640 360 "$OUT/gamescope-g8pt13"
	while IFS=$'\t' read -r -u 3 leg capture sink shots sabotage canvas; do
		[ -z "$leg" ] && continue
		echo "run-gate8: g8pt $leg ($capture/$sink, native, --fixed-fps 60)"
		run_g8w11_receiver "$OUT/g8pt/$leg" "$OUT/g8pt/$capture" "$sink" "$shots" "$sabotage" "$canvas" --fixed-fps 60
	done 3<"$plan"
	gs_teardown "$OUT/gamescope-g8pt13"
	GS_RUN_DIR=""
}

# ----------------------------------------------------------------------------------- g8w11
G8W11_SCALE_DIR="$EXPERIMENT_DIR/fixtures/capture-scale"
G8W11_SCENE_DIR="$EXPERIMENT_DIR/fixtures/gate6-scene"
G8W11_MESH_DIR="$EXPERIMENT_DIR/fixtures/gate5-mesh"
# The frame the scale sabotages start at (well after every mesh has turned dynamic).
G8W11_SABOTAGE_FRAME=20
G8W11_ENV=(GRC_STREAM_VERSION=11 GRC_RESOURCE_INLINE_MAX_BYTES=4096)
# capture-scale (P3-CAP) at a tenth of its items and small textures: STS2's combat shape for the
# meshes (187, 76 updated a frame, every pose new) and its identical redraws (150 items a frame,
# RS_SCALE_REDRAWS), cheap enough for a correctness leg.
G8W11_SCALE_ENV=("${SCALE_MIRROR_ENV[@]}" RS_FIXTURE_ARM=born GRC_ROOT_SIZE=presentation:1920x1080 RS_SCALE_ITEMS=600
	RS_SCALE_TEXTURES=24 RS_SCALE_TEX_W=64 RS_SCALE_TEX_H=64 RS_SCALE_DRAWN_TEXTURES=24
	RS_SCALE_FLOAT_TEXTURES=16 RS_SCALE_SHADERS=8 RS_SCALE_MATERIALS=80 RS_SCALE_WARMUP=10 RS_SCALE_REDRAWS=150)
G8W11_SCALE_QUIT=60
G8W11_SCENE_QUIT=300

run_import_g8w11() {
	echo "run-gate8: g8w11 import (gate6-scene, gate5-mesh, receiver)"
	local project leg
	for leg in scene mesh receiver; do
		project="$G8W11_SCENE_DIR"
		[ "$leg" = mesh ] && project="$G8W11_MESH_DIR"
		[ "$leg" = receiver ] && project="$RECEIVER_DIR"
		LEG_ENV=()
		run_headless "$OUT/g8w11/import/$leg" none -- mise exec -- godot --headless --path "$project" --import
		[ -f "$OUT/g8w11/import/$leg/skipped-by-tier.txt" ] && continue
		if [ "$(cat "$OUT/g8w11/import/$leg/exit-code.txt")" != "0" ]; then
			echo "run-gate8: g8w11 import ($leg) failed, see $OUT/g8w11/import/$leg/stdout.log" >&2
			exit 1
		fi
	done
}

# run_capture_g8w11 <dir> <fixture dir> <quit frame|""> <env word...>: a /11 headless capture,
# both sinks and the store.
run_capture_g8w11() {
	local dir="$1" fixture="$2" quit="$3"
	shift 3
	mkdir -p "$dir"
	CAPTURE_FIXTURE_DIR="$fixture"
	CAPTURE_EXTRA_ENV=("${G8W11_ENV[@]}" "$@")
	run_capture "$dir" "$quit" none
}

# W11t (render-stream-11.md "As built (W11t)"): the /11 live coding, live. A capture-scale /11 host
# with a listener and a tap, and lib/coding-receiver.ts viewers decoding in rs-core's wasm
# (LiveCoding) and acking on arrival. Viewer specs are <offer>:<window> (an empty offer sends no
# live_coding). Each viewer writes what it decoded; the host's tap holds what it formed.
G8W11_CODING_QUIT=420
# W13b: G8W11_CODING_ROOT (default coding) names the legs' directory under g8w11/ (coding13 for the
# /13 legs), and a spec may name the viewer's version, <offer>:<window>:<version> (default 11).
run_g8w11_coding_leg() {
	local dir="$OUT/g8w11/${G8W11_CODING_ROOT:-coding}/$1" waited=0 port="" k=0 spec pid
	local v_offer v_window v_version
	shift
	local -a henv=() pids=()
	while [ $# -gt 0 ] && [ "$1" != "--" ]; do
		henv+=("$1")
		shift
	done
	shift
	local host="$dir/host"
	mkdir -p "$host/evidence" "$host/tap"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$host/evidence" GRC_LIVE_LISTEN=127.0.0.1:0 GRC_LIVE_TAP_DIR="$host/tap"
		GRC_LIVE_MAX_CONNECTIONS="$#" "${G8W11_ENV[@]}" "${G8W11_SCALE_ENV[@]}"
		RS_FIXTURE_QUIT_FRAME="$G8W11_CODING_QUIT" "${henv[@]}"
	)
	start_headless_bg "$host" -- "$BINARY" --headless --max-fps 60 --path "$G8W11_SCALE_DIR"
	pid="$BG_PID"
	[ -z "$pid" ] && return 0
	while [ "$waited" -lt 400 ] && [ ! -s "$host/evidence/live.json" ] && kill -0 "$pid" 2>/dev/null; do
		sleep 0.05
		waited=$((waited + 1))
	done
	if grep -q '"status": "listening"' "$host/evidence/live.json" 2>/dev/null; then
		port="$(sed -n 's/^ *"port": \([0-9][0-9]*\),*$/\1/p' "$host/evidence/live.json")"
	fi
	if [ -z "$port" ]; then
		echo "the live host is not listening (see $host/evidence/live.json)" >"$dir/skipped.txt"
	else
		for spec in "$@"; do
			k=$((k + 1))
			mkdir -p "$dir/viewer-$k"
			IFS=: read -r v_offer v_window v_version <<<"$spec"
			(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development \
				"$SCRIPT_DIR/lib/coding-receiver.ts" --url "ws://127.0.0.1:$port/render-stream" \
				--out "$dir/viewer-$k" --offer "$v_offer" --window "$v_window" \
				--version "${v_version:-11}" --timeout-s 90) \
				>"$dir/viewer-$k/stdout.log" 2>&1 &
			pids+=("$!")
		done
		for spec in "${pids[@]}"; do
			wait "$spec" || true
		done
	fi
	finish_bg "$host" "$pid" "$HEADLESS_TIMEOUT_S"
}

# TAG1: item identity at /13 on fixtures/tag-scene.
# One headless host per leg (late arm at fixture frame 12, GRC_ADOPT=arm, GRC_UNKNOWN_ITEM=skip, the
# fixture's steps 90 frames after the first hello so every viewer started beside the host is in),
# writing the fixture's oracle and the capture's id log, and lib/coding-receiver.ts viewers at /13.
# A viewer spec is name|offer|window|item_meta request ("" asks nothing)|extra coding-receiver args.
TAG_DIR="$EXPERIMENT_DIR/fixtures/tag-scene"
TAG_REQUEST='{"fields":["class","script","scene","path"],"groups":["rs_hand","rs_text","rs_none"],"meta_keys":["rs_tag","rs_slot","rs_missing"]}'
TAG_QUIT=600
run_g8tag_leg() {
	local dir="$OUT/g8tag/$1" waited=0 port="" spec pid k=0 name offer win request extra
	shift
	local -a henv=() pids=()
	while [ $# -gt 0 ] && [ "$1" != "--" ]; do
		henv+=("$1")
		shift
	done
	shift
	local host="$dir/host"
	mkdir -p "$host/evidence" "$host/tap"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$host/evidence" GRC_STREAM_VERSION=13 GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip
		GRC_ROOT_SIZE=presentation:640x360 RS_FIXTURE_ARM=late RS_FIXTURE_QUIT_FRAME="$TAG_QUIT"
		GRC_ITEM_META=class,script,scene,path,groups,meta RS_FIXTURE_TAG_LOG="$host/oracle.jsonl"
		GRC_ITEM_META_LOG="$host/ids.jsonl"
	)
	if [ $# -gt 0 ]; then
		# The viewers started without a delay say hello in the same held frame (GRC_LIVE_AWAIT_HELLOS),
		# so their transactions carry the same seqs and lockstep ones share bytes from the first.
		local together=0
		for spec in "$@"; do
			[[ "$spec" == *connect-delay* ]] || together=$((together + 1))
		done
		LEG_ENV+=(GRC_LIVE_LISTEN=127.0.0.1:0 GRC_LIVE_TAP_DIR="$host/tap" GRC_LIVE_MAX_CONNECTIONS="$#"
			RS_FIXTURE_TAG_START=90 GRC_LIVE_AWAIT_HELLO_MS=30000 GRC_LIVE_AWAIT_HELLOS="$together")
	fi
	LEG_ENV+=("${henv[@]}")
	start_headless_bg "$host" -- "$BINARY" --headless --max-fps 60 --path "$TAG_DIR"
	pid="$BG_PID"
	[ -z "$pid" ] && return 0
	if [ $# -gt 0 ]; then
		while [ "$waited" -lt 400 ] && [ ! -s "$host/evidence/live.json" ] && kill -0 "$pid" 2>/dev/null; do
			sleep 0.05
			waited=$((waited + 1))
		done
		if grep -q '"status": "listening"' "$host/evidence/live.json" 2>/dev/null; then
			port="$(sed -n 's/^ *"port": \([0-9][0-9]*\),*$/\1/p' "$host/evidence/live.json")"
		fi
		if [ -z "$port" ]; then
			echo "the live host is not listening (see $host/evidence/live.json)" >"$dir/skipped.txt"
		else
			for spec in "$@"; do
				k=$((k + 1))
				IFS='|' read -r name offer win request extra <<<"$spec"
				mkdir -p "$dir/$name"
				local -a vargs=(--url "ws://127.0.0.1:$port/render-stream" --out "$dir/$name"
					--offer "$offer" --window "$win" --version 13 --timeout-s 90)
				[ -n "$request" ] && vargs+=(--item-meta "$request")
				# shellcheck disable=SC2206 # extra: whitespace-separated coding-receiver flags
				[ -n "$extra" ] && vargs+=($extra)
				(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development \
					"$SCRIPT_DIR/lib/coding-receiver.ts" "${vargs[@]}") >"$dir/$name/stdout.log" 2>&1 &
				pids+=("$!")
			done
			for spec in "${pids[@]}"; do
				wait "$spec" || true
			done
		fi
	fi
	finish_bg "$host" "$pid" "$HEADLESS_TIMEOUT_S"
}

run_g8tag() {
	echo "run-gate8: g8tag import (fixtures/tag-scene)"
	LEG_ENV=()
	run_headless "$OUT/g8tag/import" none -- mise exec -- godot --headless --path "$TAG_DIR" --import
	# The tag checks validate recordings through rs-core-check (lib/gate8-tag-checks.ts) and the
	# viewers decode in rs-gsw-wasm (lib/coding-receiver.ts loads rs-core/latest/gsw-rs). A remote
	# leg shard can hold g8tag without g8mm/g8pt/g8w11, so build both here (incremental: a no-op
	# when built; test/gate8-build-deps.py).
	mkdir -p "$OUT/g8tag"
	echo "run-gate8: g8tag build-rs-core.sh (rs-core-check, rs-gsw-wasm)"
	bash "$SCRIPT_DIR/build-rs-core.sh" >"$OUT/g8tag/build-rs-core.log" 2>&1 || {
		echo "run-gate8: build-rs-core.sh failed, see $OUT/g8tag/build-rs-core.log" >&2
		exit 1
	}
	local z="zstd-base,zstd" r="$TAG_REQUEST"
	echo "run-gate8: g8tag live (A, B ask; C does not; D joins late)"
	run_g8tag_leg live -- "a|$z|2|$r|" "b|$z|2|$r|" "c|$z|2||" "d|$z|2|$r|--connect-delay-ms 3000"
	echo "run-gate8: g8tag reconnect (A; E closes after 60 transactions, F connects after it)"
	run_g8tag_leg reconnect -- "a|$z|2|$r|" "e|$z|1|$r|--close-after-tx 60" "f|$z|2|$r|--connect-delay-ms 5000"
	echo "run-gate8: g8tag resync (drop-message: the coded viewer resyncs)"
	run_g8tag_leg resync GRC_SABOTAGE=drop-message GRC_SABOTAGE_FRAME=150 -- "a|$z|1|$r|"
	echo "run-gate8: g8tag refused (GRC_ITEM_META=class)"
	run_g8tag_leg refused GRC_ITEM_META=class -- \
		"a|$z|2|{\"fields\":[],\"groups\":[\"rs_hand\"],\"meta_keys\":[]}|" "b|$z|2|$r|"
	echo "run-gate8: g8tag file (both /13 file sinks, GRC_ITEM_META_FILE*, no viewer)"
	run_g8tag_leg file GRC_STREAM_OUT="$OUT/g8tag/file/host/recording.rs13" \
		GRC_STREAM_PATCH_OUT="$OUT/g8tag/file/host/recording-patch.rs13" \
		GRC_RESOURCE_STORE_DIR="$OUT/g8tag/file/host/store" GRC_ITEM_META_FILE=class,script,scene,path \
		GRC_ITEM_META_FILE_GROUPS=rs_hand,rs_text,rs_none GRC_ITEM_META_FILE_KEYS=rs_tag,rs_slot,rs_missing \
		RS_FIXTURE_TAG_START=20 --
	echo "run-gate8: g8tag grant-off (the grant set, a viewer that asks nothing)"
	run_g8tag_leg grant-off -- "c|$z|2||"
	echo "run-gate8: g8tag sabotages (in-shared, before-ready, skip-full, id-off-by-one)"
	run_g8tag_leg sabotage-in-shared GRC_ITEM_META_SABOTAGE=in-shared -- "a|$z|2|$r|" "b|$z|2|$r|" "c|$z|2||"
	run_g8tag_leg sabotage-before-ready GRC_ITEM_META_SABOTAGE=before-ready -- "a|$z|2|$r|"
	run_g8tag_leg sabotage-skip-full GRC_ITEM_META_SABOTAGE=skip-full GRC_SABOTAGE=drop-message \
		GRC_SABOTAGE_FRAME=150 -- "a|$z|1|$r|"
	run_g8tag_leg sabotage-id-off-by-one GRC_ITEM_META_SABOTAGE=id-off-by-one -- "a|$z|2|$r|"
}

# ID3 (render-stream-14.md): item_meta v2 (instance_id,
# mouse_filter, re-stamped rows) on fixtures/tag-scene's RS_FIXTURE_TAG_V2 variant, the /14 file
# sinks, the pure path on capture-scale and gate6-scene, and (G8ID14_ONLY_COST=1) the cost legs.
# A viewer spec is name|offer|window|version|item_meta request ("" asks nothing)|extra
# coding-receiver args.
ID_REQUEST='{"fields":["class","script","scene","path","instance_id","mouse_filter"],"groups":["rs_hand","rs_text","rs_none"],"meta_keys":["rs_tag","rs_slot","rs_missing"]}'
ID_REQUEST_13='{"fields":["class","script","scene","path"],"groups":[],"meta_keys":[]}'
ID_REQUEST_V2_AT_13='{"fields":["class","instance_id","mouse_filter"],"groups":[],"meta_keys":[]}'
ID_GRANT=class,script,scene,path,instance_id,mouse_filter,groups,meta
ID_QUIT=600
ID_DISARM=450
# G8ID14_ONLY_PURE=1 runs only the imports and the pure legs (the merge-base regression: run it with
# the base build's --extension and G8ID14_PURE_GRANT=class,script,scene,path,groups,meta, a grant the
# base parses, then cmp-rec.ts --tree the two g8id14/pure trees). G8ID14_ONLY_COST=1 runs only the
# id-cost timing group (capture-scale, real time, exclusive quiet lock): read only id-cost from it.
G8ID14_ONLY_PURE="${G8ID14_ONLY_PURE:-0}"
G8ID14_ONLY_COST="${G8ID14_ONLY_COST:-0}"
# Local correctness iteration: only the burst leg and its default-cap sabotage.
G8ID14_ONLY_BURST="${G8ID14_ONLY_BURST:-0}"
G8ID14_PURE_GRANT="${G8ID14_PURE_GRANT:-$ID_GRANT}"

# run_g8id14_viewers <dir> <port> <spec...>: the viewers, started together, waited for.
run_g8id14_viewers() {
	local dir="$1" port="$2" spec name offer win version request extra
	shift 2
	local -a pids=()
	for spec in "$@"; do
		IFS='|' read -r name offer win version request extra <<<"$spec"
		mkdir -p "$dir/$name"
		local -a vargs=(--url "ws://127.0.0.1:$port/render-stream" --out "$dir/$name"
			--offer "$offer" --window "$win" --version "$version" --timeout-s 90)
		[ -n "$request" ] && vargs+=(--item-meta "$request")
		# shellcheck disable=SC2206 # extra: whitespace-separated coding-receiver flags
		[ -n "$extra" ] && vargs+=($extra)
		(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development \
			"$SCRIPT_DIR/lib/coding-receiver.ts" "${vargs[@]}") >"$dir/$name/stdout.log" 2>&1 &
		pids+=("$!")
	done
	for spec in "${pids[@]}"; do
		wait "$spec" || true
	done
}

# run_g8id14_host <dir> <fixture dir> [env word...] -- [viewer spec...]: one headless host at
# <dir>/host (--max-fps 60, /13 unless the words say otherwise; later words win). With viewer
# specs: a listener, a tap and the viewers, the frame held until those started without a delay say
# hello (GRC_LIVE_AWAIT_HELLOS), so lockstep viewers share bytes from their first transaction.
run_g8id14_host() {
	local dir="$1" fixture="$2" waited=0 port="" pid spec
	shift 2
	local -a henv=()
	while [ $# -gt 0 ] && [ "$1" != "--" ]; do
		henv+=("$1")
		shift
	done
	shift
	local host="$dir/host"
	mkdir -p "$host/evidence" "$host/tap"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$host/evidence" GRC_STREAM_VERSION=13
	)
	if [ $# -gt 0 ]; then
		local together=0
		for spec in "$@"; do
			[[ "$spec" == *connect-delay* ]] || together=$((together + 1))
		done
		LEG_ENV+=(GRC_LIVE_LISTEN=127.0.0.1:0 GRC_LIVE_TAP_DIR="$host/tap" GRC_LIVE_MAX_CONNECTIONS="$#"
			GRC_LIVE_AWAIT_HELLO_MS=30000 GRC_LIVE_AWAIT_HELLOS="$together")
	fi
	LEG_ENV+=("${henv[@]}")
	start_headless_bg "$host" -- "$BINARY" --headless --max-fps 60 --path "$fixture"
	pid="$BG_PID"
	[ -z "$pid" ] && return 0
	if [ $# -gt 0 ]; then
		while [ "$waited" -lt 400 ] && [ ! -s "$host/evidence/live.json" ] && kill -0 "$pid" 2>/dev/null; do
			sleep 0.05
			waited=$((waited + 1))
		done
		if grep -q '"status": "listening"' "$host/evidence/live.json" 2>/dev/null; then
			port="$(sed -n 's/^ *"port": \([0-9][0-9]*\),*$/\1/p' "$host/evidence/live.json")"
		fi
		if [ -z "$port" ]; then
			echo "the live host is not listening (see $host/evidence/live.json)" >"$dir/skipped.txt"
		else
			run_g8id14_viewers "$dir" "$port" "$@"
		fi
	fi
	finish_bg "$host" "$pid" "$HEADLESS_TIMEOUT_S"
}

# run_g8id14_leg <leg> [env word...] -- [viewer spec...]: a tag-scene V2 host under g8id14/<leg>, armed
# late (frame 12) with GRC_ADOPT=arm and GRC_UNKNOWN_ITEM=skip, the full v2 grant, the fixture's
# oracle and the capture's id log, disarmed after ID_DISARM armed frames (the fixture dumps again
# at its quit frame, after the disarm). The steps start 90 frames after the first hello with
# viewers, 20 frames in without.
run_g8id14_leg() {
	local leg="$1"
	shift
	local -a henv=()
	while [ $# -gt 0 ] && [ "$1" != "--" ]; do
		henv+=("$1")
		shift
	done
	shift
	local host="$OUT/g8id14/$leg/host" start=20
	[ $# -gt 0 ] && start=90
	run_g8id14_host "$OUT/g8id14/$leg" "$TAG_DIR" GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip \
		GRC_ROOT_SIZE=presentation:640x360 RS_FIXTURE_ARM=late RS_FIXTURE_QUIT_FRAME="$ID_QUIT" \
		RS_FIXTURE_TAG_V2=1 RS_FIXTURE_TAG_START="$start" GRC_ITEM_META="$ID_GRANT" \
		RS_FIXTURE_TAG_LOG="$host/oracle.jsonl" GRC_ITEM_META_LOG="$host/ids.jsonl" \
		GRC_DISARM_AFTER_FRAMES="$ID_DISARM" "${henv[@]}" -- "$@"
}

# The pure path (the pure-path check), at /13 on
# capture-scale (g8w11's scale shape) and gate6-scene (animate): file sinks with no grant and with
# the v2 grant and nobody asking (run_capture, as g8w11), and live with a /13 viewer asking nothing
# (no grant; the v2 grant), one asking /13 fields and one asking v2 fields at /13 (refused).
run_g8id14_pure() {
	local fx dir env_name quit
	RECORDING_NAME=recording.rs13
	PATCH_RECORDING_NAME=recording-patch.rs13
	for fx in scale scene; do
		if [ "$fx" = scale ]; then
			dir="$G8W11_SCALE_DIR" quit="$G8W11_SCALE_QUIT"
			local -a fenv=("${G8W11_SCALE_ENV[@]}")
		else
			dir="$G8W11_SCENE_DIR" quit="$G8W11_SCENE_QUIT"
			local -a fenv=(GRC_ROOT_SIZE=enforce-min-size RS_FIXTURE_VARIANT=animate)
		fi
		echo "run-gate8: g8id14 pure/$fx-off (/13 file sinks, no grant)"
		CAPTURE_FIXTURE_DIR="$dir"
		CAPTURE_EXTRA_ENV=(GRC_STREAM_VERSION=13 "${fenv[@]}")
		run_capture "$OUT/g8id14/pure/$fx-off/capture" "$quit" none
		echo "run-gate8: g8id14 pure/$fx-grant (/13 file sinks, GRC_ITEM_META=$G8ID14_PURE_GRANT, nobody asks)"
		CAPTURE_FIXTURE_DIR="$dir"
		CAPTURE_EXTRA_ENV=(GRC_STREAM_VERSION=13 "${fenv[@]}" GRC_ITEM_META="$G8ID14_PURE_GRANT")
		run_capture "$OUT/g8id14/pure/$fx-grant/capture" "$quit" none
		local h="$OUT/g8id14/pure/$fx-live-off/host" z="zstd-base,zstd"
		echo "run-gate8: g8id14 pure/$fx-live-off (live, no grant, a /13 viewer asking nothing)"
		run_g8id14_host "$OUT/g8id14/pure/$fx-live-off" "$dir" "${fenv[@]}" RS_FIXTURE_QUIT_FRAME=240 \
			GRC_STREAM_OUT="$h/recording.rs13" GRC_STREAM_PATCH_OUT="$h/recording-patch.rs13" \
			GRC_RESOURCE_STORE_DIR="$h/store" -- "c|$z|2|13||"
		h="$OUT/g8id14/pure/$fx-live-grant/host"
		echo "run-gate8: g8id14 pure/$fx-live-grant (live, the v2 grant: /13 viewers asking nothing, /13 fields, v2 fields)"
		run_g8id14_host "$OUT/g8id14/pure/$fx-live-grant" "$dir" "${fenv[@]}" RS_FIXTURE_QUIT_FRAME=240 \
			GRC_ITEM_META="$G8ID14_PURE_GRANT" GRC_STREAM_OUT="$h/recording.rs13" \
			GRC_STREAM_PATCH_OUT="$h/recording-patch.rs13" GRC_RESOURCE_STORE_DIR="$h/store" -- \
			"c|$z|2|13||" "t|$z|2|13|$ID_REQUEST_13|" "r|$z|2|13|$ID_REQUEST_V2_AT_13|--connect-delay-ms 1500"
		if [ "$fx" = scale ] && [ "$G8ID14_ONLY_PURE" != 1 ]; then
			h="$OUT/g8id14/sabotage-v2-at-13/host"
			echo "run-gate8: g8id14 sabotage-v2-at-13 (pure/scale-live-grant, the v2 names accepted at /13)"
			run_g8id14_host "$OUT/g8id14/sabotage-v2-at-13" "$dir" "${fenv[@]}" RS_FIXTURE_QUIT_FRAME=240 \
				GRC_ITEM_META="$G8ID14_PURE_GRANT" GRC_ITEM_META_SABOTAGE=v2-at-13 GRC_STREAM_OUT="$h/recording.rs13" \
				GRC_STREAM_PATCH_OUT="$h/recording-patch.rs13" GRC_RESOURCE_STORE_DIR="$h/store" -- \
				"c|$z|2|13||" "t|$z|2|13|$ID_REQUEST_13|" "r|$z|2|13|$ID_REQUEST_V2_AT_13|--connect-delay-ms 1500"
		fi
	done
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8
}

# id-cost (G8ID14_ONLY_COST=1): capture-scale at its default scale, /13, live, one coded viewer at
# window 2 and a late joiner, real time under the exclusive quiet lock: 2,000 ColorRect nodes, a
# 1,700-node burst at frame 500, 4 filter flips a frame from frame 700, 900 frames. Configs: the v2
# grant with the viewers asking TAG1's fields (`fields13`) or those plus the v2 fields (`v2`), the
# grant with a viewer asking nothing (`grant-off`), and no grant (`no-grant`).
ID_BURST_ENV=(RS_FIXTURE_ARM=born GRC_ROOT_SIZE=presentation:1920x1080 RS_FIXTURE_QUIT_FRAME=900
	RS_SCALE_NODES=2000 RS_SCALE_NODE_BURST=1700 RS_SCALE_NODE_BURST_FRAME=500 RS_SCALE_FILTER_FLIPS=4
	RS_SCALE_FILTER_FLIP_FRAME=700 GRC_VALIDATION_LOG=off)
ID_COST_ENV=("${SCALE_MIRROR_ENV[@]}" "${ID_BURST_ENV[@]}")
ID_COST_REQ13='{"fields":["class","script","scene","path"],"groups":["scale_tagged"],"meta_keys":["scale_tag","scale_slot"]}'
ID_COST_REQV2='{"fields":["class","script","scene","path","instance_id","mouse_filter"],"groups":["scale_tagged"],"meta_keys":["scale_tag","scale_slot"]}'
# Correctness twin of fields13: no timing group, host row log enabled.
run_g8id14_burst() {
	local leg host z="zstd-base,zstd"
	for leg in tag-burst sabotage-mirror-cap-default; do
		host="$OUT/g8id14/$leg/host"
		local -a mirror=()
		[ "$leg" = tag-burst ] && mirror=("${SCALE_MIRROR_ENV[@]}")
		echo "run-gate8: g8id14 $leg (scale_slot 2000–3699, frame 500)"
		run_g8id14_host "$OUT/g8id14/$leg" "$G8W11_SCALE_DIR" "${ID_BURST_ENV[@]}" "${mirror[@]}" \
			GRC_ITEM_META="$ID_GRANT" GRC_ITEM_META_LOG="$host/ids.jsonl" -- "a|$z|2|13|$ID_COST_REQ13|"
	done
}

run_g8id14_cost() {
	local -a dirs=()
	local c z="zstd-base,zstd"
	for c in fields13 v2 grant-off no-grant; do
		dirs+=("$OUT/g8id14/id-cost/$c")
	done
	legs_skip_group id-cost "${dirs[@]}" && return 0
	LEGS_TIMING_GROUP=id-cost
	echo "run-gate8: g8id14 id-cost/fields13 (the v2 grant, TAG1's fields asked)"
	run_g8id14_host "$OUT/g8id14/id-cost/fields13" "$G8W11_SCALE_DIR" "${ID_COST_ENV[@]}" GRC_ITEM_META="$ID_GRANT" -- \
		"a|$z|2|13|$ID_COST_REQ13|" "d|$z|2|13|$ID_COST_REQ13|--connect-delay-ms 11500"
	echo "run-gate8: g8id14 id-cost/v2 (the v2 grant, the v2 fields asked)"
	run_g8id14_host "$OUT/g8id14/id-cost/v2" "$G8W11_SCALE_DIR" "${ID_COST_ENV[@]}" GRC_ITEM_META="$ID_GRANT" -- \
		"a|$z|2|14|$ID_COST_REQV2|" "d|$z|2|14|$ID_COST_REQV2|--connect-delay-ms 11500"
	echo "run-gate8: g8id14 id-cost/grant-off (the v2 grant, a viewer asking nothing)"
	run_g8id14_host "$OUT/g8id14/id-cost/grant-off" "$G8W11_SCALE_DIR" "${ID_COST_ENV[@]}" GRC_ITEM_META="$ID_GRANT" -- \
		"a|$z|2|13||"
	echo "run-gate8: g8id14 id-cost/no-grant (no grant, a viewer asking nothing)"
	run_g8id14_host "$OUT/g8id14/id-cost/no-grant" "$G8W11_SCALE_DIR" "${ID_COST_ENV[@]}" -- "a|$z|2|13||"
	LEGS_TIMING_GROUP=""
}

run_g8id14() {
	echo "run-gate8: g8id14 imports (fixtures/tag-scene, fixtures/gate6-scene)"
	LEG_ENV=()
	run_headless "$OUT/g8id14/import" none -- mise exec -- godot --headless --path "$TAG_DIR" --import
	LEG_ENV=()
	run_headless "$OUT/g8id14/import-scene" none -- mise exec -- godot --headless --path "$G8W11_SCENE_DIR" --import
	# The checks validate through rs-core-check and the viewers decode in rs-gsw-wasm (as g8tag).
	mkdir -p "$OUT/g8id14"
	echo "run-gate8: g8id14 build-rs-core.sh (rs-core-check, rs-gsw-wasm)"
	bash "$SCRIPT_DIR/build-rs-core.sh" >"$OUT/g8id14/build-rs-core.log" 2>&1 || {
		echo "run-gate8: build-rs-core.sh failed, see $OUT/g8id14/build-rs-core.log" >&2
		exit 1
	}
	if [ "$G8ID14_ONLY_BURST" = 1 ]; then
		run_g8id14_burst
		return
	fi
	if [ "$G8ID14_ONLY_COST" = 1 ]; then
		run_g8id14_cost
		return
	fi
	if [ "$G8ID14_ONLY_PURE" = 1 ]; then
		run_g8id14_pure
		return
	fi
	local z="zstd-base,zstd" r="$ID_REQUEST"
	echo "run-gate8: g8id14 live (A, B ask v2 at /14; C at /13 asks nothing; D joins late at /14)"
	run_g8id14_leg live -- "a|$z|2|14|$r|" "b|$z|2|14|$r|" "c|$z|2|13||" "d|$z|2|14|$r|--connect-delay-ms 6500"
	echo "run-gate8: g8id14 reconnect (A; E closes after 60 transactions, F connects after it)"
	run_g8id14_leg reconnect -- "a|$z|2|14|$r|" "e|$z|1|14|$r|--close-after-tx 60" "f|$z|2|14|$r|--connect-delay-ms 5000"
	echo "run-gate8: g8id14 one (A alone: the twin of instance-of-root and leak-connections)"
	run_g8id14_leg one -- "a|$z|2|14|$r|"
	echo "run-gate8: g8id14 sweep0 (GRC_ITEM_META_SWEEP=0: the signal alone; the twin of restamp-skip)"
	run_g8id14_leg sweep0 GRC_ITEM_META_SWEEP=0 -- "a|$z|2|14|$r|"
	echo "run-gate8: g8id14 sweep4 (GRC_ITEM_META_SWEEP=4; the twin of raw-filter)"
	run_g8id14_leg sweep4 GRC_ITEM_META_SWEEP=4 -- "a|$z|2|14|$r|"
	echo "run-gate8: g8id14 file (both /14 file sinks with the v2 fields, no viewer)"
	local fh="$OUT/g8id14/file/host"
	run_g8id14_leg file GRC_STREAM_VERSION=14 GRC_STREAM_OUT="$fh/recording.rs14" \
		GRC_STREAM_PATCH_OUT="$fh/recording-patch.rs14" GRC_RESOURCE_STORE_DIR="$fh/store" \
		GRC_ITEM_META_FILE=class,script,scene,path,instance_id,mouse_filter \
		GRC_ITEM_META_FILE_GROUPS=rs_hand,rs_text,rs_none GRC_ITEM_META_FILE_KEYS=rs_tag,rs_slot,rs_missing --
	run_g8id14_pure
	run_g8id14_burst
	echo "run-gate8: g8id14 sabotages (restamp-skip, raw-filter, instance-of-root, leak-connections)"
	run_g8id14_leg sabotage-restamp-skip GRC_ITEM_META_SWEEP=0 GRC_ITEM_META_SABOTAGE=restamp-skip -- "a|$z|2|14|$r|"
	run_g8id14_leg sabotage-raw-filter GRC_ITEM_META_SWEEP=4 GRC_ITEM_META_SABOTAGE=raw-filter -- "a|$z|2|14|$r|"
	run_g8id14_leg sabotage-instance-of-root GRC_ITEM_META_SABOTAGE=instance-of-root -- "a|$z|2|14|$r|"
	run_g8id14_leg sabotage-leak-connections GRC_ITEM_META_SABOTAGE=leak-connections -- "a|$z|2|14|$r|"
}

# TAG2: one headless tag-scene host (RS_FIXTURE_TAG_VARIANT <variant>, quitting at <quit>) and
# client-ext-check.ts with <extension> against it, its further arguments passed on (--sabotage,
# --mode). <pause> > 0 sleeps the host's main thread that many ms at step 100 (RS_FIXTURE_TAG_PAUSE_MS:
# a window with no transaction). run_g8tag2_leg <leg> <variant> <extension> <quit> <pause> [driver args...]
run_g8tag2_leg() {
	local dir="$OUT/g8tag2/$1" variant="$2" ext="$3" quit="$4" pause="$5" waited=0 port="" page pid rc
	shift 5
	local host="$dir/host"
	local -a diagnostic_args=()
	mkdir -p "$host/evidence" "$host/tap"
	page="$(legs_free_port)"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$host/evidence" GRC_STREAM_VERSION=13 GRC_ROOT_SIZE="presentation:${PRES:-640x360}"
		GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip RS_FIXTURE_ARM=late RS_FIXTURE_QUIT_FRAME="$quit"
		RS_FIXTURE_TAG_VARIANT="$variant"
		RS_FIXTURE_TAG_START=60 GRC_ITEM_META=scene,path,meta GRC_LIVE_LISTEN=127.0.0.1:0
		GRC_LIVE_TAP_DIR="$host/tap" GRC_LIVE_MAX_CONNECTIONS=3 GRC_LIVE_AWAIT_HELLO_MS=30000
		GRC_LIVE_ALLOWED_ORIGINS="http://127.0.0.1:$page"
	)
	[ "$pause" -gt 0 ] && LEG_ENV+=(RS_FIXTURE_TAG_PAUSE_MS="$pause")
	# Opt-in timestamp evidence; client-ext.json is retained for successful legs too.
	if [ "${RS_TAG2_DIAGNOSTIC:-0}" = 1 ] && [ "$pause" -gt 0 ]; then
		LEG_ENV+=(RS_TAG2_DIAGNOSTIC=1)
		diagnostic_args=(--diagnostic-host "$host")
	fi
	[ "${PRES:-640x360}" != 640x360 ] && LEG_ENV+=(RS_FIXTURE_TAG_EXPAND=1)
	start_headless_bg "$host" -- "$BINARY" --headless --max-fps 60 --path "$TAG_DIR"
	pid="$BG_PID"
	[ -z "$pid" ] && return 0
	while [ "$waited" -lt 400 ] && [ ! -s "$host/evidence/live.json" ] && kill -0 "$pid" 2>/dev/null; do
		sleep 0.05
		waited=$((waited + 1))
	done
	if grep -q '"status": "listening"' "$host/evidence/live.json" 2>/dev/null; then
		port="$(sed -n 's/^ *"port": \([0-9][0-9]*\),*$/\1/p' "$host/evidence/live.json")"
	fi
	if [ -z "$port" ]; then
		echo "the live host is not listening (see $host/evidence/live.json)" >"$dir/skipped.txt"
	else
		mkdir -p "$dir/page"
		(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/client-ext-check.ts" \
			--dir "$dir/page" --port "$page" --ws "ws://127.0.0.1:$port/render-stream" \
			--http "http://127.0.0.1:$port" --core "$OUT/g8tag2/core" --extension "$ext" --pres "${PRES:-640x360}" "${diagnostic_args[@]}" "$@") \
			>"$dir/page/stdout.log" 2>&1 && rc=0 || rc=$?
		echo "$rc" >"$dir/page/exit-code.txt"
	fi
	finish_bg "$host" "$pid" "$HEADLESS_TIMEOUT_S"
}

run_g8tag2() {
	echo "run-gate8: g8tag2 import (fixtures/tag-scene) and the client core"
	LEG_ENV=()
	run_headless "$OUT/g8tag2/import" none -- mise exec -- godot --headless --path "$TAG_DIR" --import
	mkdir -p "$OUT/g8tag2"
	bash "$REPO_ROOT/packages/render-stream-client/scripts/build-web.sh" "$OUT/g8tag2/core" \
		>"$OUT/g8tag2/core-build.log" 2>&1 || echo "run-gate8: g8tag2 core build failed (see core-build.log)"
	local v
	for v in base moved scaled hidden tinted; do
		echo "run-gate8: g8tag2 variant-$v (the game makes the change)"
		run_g8tag2_leg "variant-$v" "$v" none 300 0
	done
	for v in moved scaled hidden tinted; do
		echo "run-gate8: g8tag2 ext-$v (the base scene, an extension makes the change by tag)"
		run_g8tag2_leg "ext-$v" base "$v" 300 0
	done
	echo "run-gate8: g8tag2 identity (an identity override on every tagged item)"
	run_g8tag2_leg identity base identity 300 0
	echo "run-gate8: g8tag2 redraw (a 20-frame lift with no transaction)"
	run_g8tag2_leg redraw base redraw 300 3000
	echo "run-gate8: g8tag2 dispose (three mounts: none, moved, moved)"
	run_g8tag2_leg dispose base moved 3000 0 --mode dispose
	echo "run-gate8: g8tag2 sabotages (override-no-inherit, override-fast-path-miss, override-no-damage)"
	run_g8tag2_leg sabotage-override-no-inherit base moved 300 0 --sabotage override-no-inherit
	run_g8tag2_leg sabotage-override-fast-path-miss base moved 300 0 --sabotage override-fast-path-miss
	run_g8tag2_leg sabotage-override-no-damage base redraw 300 3000 --sabotage override-no-damage
	# Freeze Hand -- the step-80 move is held -- and its sabotages.
	echo "run-gate8: g8tag2 frz (freeze Hand: the step-80 move is held)"
	run_g8tag2_leg ext-frz base frz 300 0
	echo "run-gate8: g8tag2 frz sabotages (frozen-still-applies, frozen-sweeps)"
	run_g8tag2_leg sabotage-frozen-still-applies base frz 300 0 --sabotage frozen-still-applies
	run_g8tag2_leg sabotage-frozen-sweeps base frz 300 0 --sabotage frozen-sweeps
	# INP1: pointer mapping on the base scene under the `inp` extension (Card1 lifted, Card2 scaled),
	# in a CSS box of another aspect than the presentation (a letterbox), at 16:9 and 21:9.
	echo "run-gate8: g8tag2 inp (pointer mapping: 640x360, 840x360; sabotage inverse-skip)"
	run_g8tag2_leg inp base inp 300 0 --css 700x500
	PRES=840x360 run_g8tag2_leg inp-wide base inp 300 0 --css 700x500
	run_g8tag2_leg sabotage-inverse-skip base inp 300 0 --css 700x500 --sabotage inverse-skip
}

# ID2: one headless tag-scene host in its pick mode (RS_FIXTURE_TAG_PICK; the oracle in
# host/pick-oracle.json) and client-ext-check.ts with <extension> against it, further arguments passed
# on (--sabotage). run_g8id_leg <leg> <extension> [driver args...]
run_g8id_leg() {
	local dir="$OUT/g8id/$1" ext="$2" waited=0 port="" page pid rc
	shift 2
	local host="$dir/host" tsx="$REPO_ROOT/node_modules/.bin/tsx"
	[ -x "$tsx" ] || tsx="$(git -C "$REPO_ROOT" rev-parse --path-format=absolute --git-common-dir)/../node_modules/.bin/tsx"
	mkdir -p "$host/evidence" "$host/tap"
	page="$(legs_free_port)"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$host/evidence" GRC_STREAM_VERSION=13 GRC_ROOT_SIZE="presentation:640x360"
		GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip RS_FIXTURE_ARM=late RS_FIXTURE_QUIT_FRAME=260
		RS_FIXTURE_TAG_PICK=1 RS_FIXTURE_TAG_PICK_LOG="$host/pick-oracle.json"
		RS_FIXTURE_TAG_START=60 GRC_ITEM_META=scene,path,meta GRC_ITEM_META_LOG="$host/ids.jsonl" GRC_LIVE_LISTEN=127.0.0.1:0
		GRC_LIVE_TAP_DIR="$host/tap" GRC_LIVE_MAX_CONNECTIONS=3 GRC_LIVE_AWAIT_HELLO_MS=30000
		GRC_LIVE_ALLOWED_ORIGINS="http://127.0.0.1:$page"
	)
	if [ "$dir" = "$OUT/g8id/sabotage-no-reentry" ]; then
		LEG_ENV+=(GRC_ITEM_META_SABOTAGE=no-reentry)
	fi
	start_headless_bg "$host" -- "$BINARY" --headless --max-fps 60 --path "$TAG_DIR"
	pid="$BG_PID"
	[ -z "$pid" ] && return 0
	while [ "$waited" -lt 400 ] && [ ! -s "$host/evidence/live.json" ] && kill -0 "$pid" 2>/dev/null; do
		sleep 0.05
		waited=$((waited + 1))
	done
	if grep -q '"status": "listening"' "$host/evidence/live.json" 2>/dev/null; then
		port="$(sed -n 's/^ *"port": \([0-9][0-9]*\),*$/\1/p' "$host/evidence/live.json")"
	fi
	if [ -z "$port" ]; then
		echo "the live host is not listening (see $host/evidence/live.json)" >"$dir/skipped.txt"
	else
		mkdir -p "$dir/page"
		(cd "$REPO_ROOT" && mise exec -- "$tsx" --conditions=development "$SCRIPT_DIR/client-ext-check.ts" \
			--dir "$dir/page" --port "$page" --ws "ws://127.0.0.1:$port/render-stream" \
			--http "http://127.0.0.1:$port" --core "$OUT/g8id/core" --extension "$ext" --pres 640x360 "$@") \
			>"$dir/page/stdout.log" 2>&1 && rc=0 || rc=$?
		echo "$rc" >"$dir/page/exit-code.txt"
	fi
	finish_bg "$host" "$pid" "$HEADLESS_TIMEOUT_S"
}

run_g8id() {
	echo "run-gate8: g8id import (fixtures/tag-scene) and the client core"
	LEG_ENV=()
	run_headless "$OUT/g8id/import" none -- mise exec -- godot --headless --path "$TAG_DIR" --import
	mkdir -p "$OUT/g8id"
	bash "$REPO_ROOT/packages/render-stream-client/scripts/build-web.sh" "$OUT/g8id/core" \
		>"$OUT/g8id/core-build.log" 2>&1 || echo "run-gate8: g8id core build failed (see core-build.log)"
	echo "run-gate8: g8id pick (the fixture's filters, pickOrder(\"tree\")) and pick-default (no pickOrder)"
	run_g8id_leg pick pick
	run_g8id_leg pick-default pick-default
	echo "run-gate8: g8id sabotages (no-reentry, pick-draw-order, pick-no-rect, pick-no-clip)"
	local sab
	run_g8id_leg sabotage-no-reentry pick
	for sab in pick-draw-order pick-no-rect pick-no-clip; do
		run_g8id_leg "sabotage-$sab" pick --sabotage "$sab"
	done
}

# ID4: real public-client probes with host-fed filters, no explicit pickOrder.
run_g8id2_leg() {
	local leg="$1" mode="$2" dir="$OUT/g8id2/$1" waited=0 port="" pid page rc
	shift 2
	local host="$dir/host" tsx="$REPO_ROOT/node_modules/.bin/tsx"
	[ -x "$tsx" ] || tsx="$(git -C "$REPO_ROOT" rev-parse --path-format=absolute --git-common-dir)/../node_modules/.bin/tsx"
	page="$(legs_free_port)"
	mkdir -p "$host/evidence" "$dir/page"
	LEG_ENV=(GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$host/evidence" GRC_STREAM_VERSION=13 GRC_ROOT_SIZE=presentation:640x360
		GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip RS_FIXTURE_ARM=late RS_FIXTURE_QUIT_FRAME=260
		RS_FIXTURE_TAG_START=60 GRC_ITEM_META="$ID_GRANT" GRC_ITEM_META_LOG="$host/ids.jsonl"
		GRC_LIVE_LISTEN=127.0.0.1:0 GRC_LIVE_AWAIT_HELLO_MS=30000
		GRC_LIVE_ALLOWED_ORIGINS="http://127.0.0.1:$page" RS_FIXTURE_TAG_LOG="$host/oracle.jsonl")
	if [ "$mode" = pick ]; then
		LEG_ENV+=(RS_FIXTURE_TAG_PICK=1 RS_FIXTURE_TAG_PICK_LOG="$host/pick-oracle.json")
	else
		LEG_ENV+=(RS_FIXTURE_TAG_V2=1)
	fi
	start_headless_bg "$host" -- "$BINARY" --headless --max-fps 60 --path "$TAG_DIR"
	pid="$BG_PID"
	[ -z "$pid" ] && return 0
	while [ "$waited" -lt 400 ] && [ ! -s "$host/evidence/live.json" ] && kill -0 "$pid" 2>/dev/null; do
		sleep 0.05
		waited=$((waited + 1))
	done
	port="$(sed -n 's/^ *"port": \([0-9][0-9]*\),*$/\1/p' "$host/evidence/live.json")"
	if [ -z "$port" ]; then
		echo "the live host is not listening" >"$dir/skipped.txt"
	else
		(mise exec -- "$tsx" --conditions=development \
			"$REPO_ROOT/packages/render-stream-client/scripts/id2-check/driver.ts" \
			--dir "$dir/page" --port "$page" --ws "ws://127.0.0.1:$port/render-stream" \
			--http "http://127.0.0.1:$port" --core "$OUT/g8id2/core" --mode "$mode" "$@") \
			>"$dir/page/stdout.log" 2>&1 && rc=0 || rc=$?
		echo "$rc" >"$dir/page/exit-code.txt"
	fi
	finish_bg "$host" "$pid" "$HEADLESS_TIMEOUT_S"
}

run_g8id2() {
	LEG_ENV=()
	run_headless "$OUT/g8id2/import" none -- mise exec -- godot --headless --path "$TAG_DIR" --import
	mkdir -p "$OUT/g8id2"
	bash "$REPO_ROOT/packages/render-stream-client/scripts/build-web.sh" "$OUT/g8id2/core" \
		>"$OUT/g8id2/core-build.log" 2>&1
	run_g8id2_leg pick pick
	run_g8id2_leg restamp restamp
	run_g8id2_leg pure pure
	run_g8id2_leg tag1 tag1
	run_g8id2_leg sabotage-ignore-host-filter restamp --sabotage ignore-host-filter
}

# REC1: one headless tag-scene host at /13 with a live tap, and client-record-check.ts (the client
# package with the recorder on) against it; the driver exports the recording, replays it through
# rs-core-check, and the checker byte-compares it to the host's tap (lib/gate8-rec1-checks.ts).
run_g8rec1_leg() {
	local dir="$OUT/g8rec1/$1" waited=0 port="" page pid rc
	local host="$dir/host"
	mkdir -p "$host/evidence" "$host/tap"
	page="$(legs_free_port)"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$host/evidence" GRC_STREAM_VERSION=13 GRC_ROOT_SIZE="presentation:${PRES:-640x360}"
		GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip RS_FIXTURE_ARM=late RS_FIXTURE_QUIT_FRAME=300
		RS_FIXTURE_TAG_START=60 GRC_LIVE_LISTEN=127.0.0.1:0
		GRC_LIVE_TAP_DIR="$host/tap" GRC_LIVE_MAX_CONNECTIONS=3 GRC_LIVE_AWAIT_HELLO_MS=30000
		GRC_LIVE_ALLOWED_ORIGINS="http://127.0.0.1:$page"
	)
	start_headless_bg "$host" -- "$BINARY" --headless --max-fps 60 --path "$TAG_DIR"
	pid="$BG_PID"
	[ -z "$pid" ] && return 0
	while [ "$waited" -lt 400 ] && [ ! -s "$host/evidence/live.json" ] && kill -0 "$pid" 2>/dev/null; do
		sleep 0.05
		waited=$((waited + 1))
	done
	if grep -q '"status": "listening"' "$host/evidence/live.json" 2>/dev/null; then
		port="$(sed -n 's/^ *"port": \([0-9][0-9]*\),*$/\1/p' "$host/evidence/live.json")"
	fi
	if [ -z "$port" ]; then
		echo "the live host is not listening (see $host/evidence/live.json)" >"$dir/skipped.txt"
	else
		mkdir -p "$dir/page"
		(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/client-record-check.ts" \
			--dir "$dir/page" --port "$page" --ws "ws://127.0.0.1:$port/render-stream" \
			--http "http://127.0.0.1:$port" --core "$OUT/g8rec1/core" \
			--rs-core-check "$RS_CORE_CHECK" --pres "${PRES:-640x360}") \
			>"$dir/page/stdout.log" 2>&1 && rc=0 || rc=$?
		echo "$rc" >"$dir/page/exit-code.txt"
	fi
	finish_bg "$host" "$pid" "$HEADLESS_TIMEOUT_S"
}

run_g8rec1() {
	echo "run-gate8: g8rec1 import (fixtures/tag-scene), the client core and rs-core-check"
	LEG_ENV=()
	run_headless "$OUT/g8rec1/import" none -- mise exec -- godot --headless --path "$TAG_DIR" --import
	mkdir -p "$OUT/g8rec1"
	bash "$REPO_ROOT/packages/render-stream-client/scripts/build-web.sh" "$OUT/g8rec1/core" \
		>"$OUT/g8rec1/core-build.log" 2>&1 || echo "run-gate8: g8rec1 core build failed (see core-build.log)"
	bash "$SCRIPT_DIR/build-rs-core.sh" --native-only >"$OUT/g8rec1/build-rs-core.log" 2>&1 || {
		echo "run-gate8: build-rs-core.sh failed, see $OUT/g8rec1/build-rs-core.log" >&2
		exit 1
	}
	RS_CORE_CHECK="$REPO_ROOT/artifacts/render-stream/rs-core/$(sed -n 's/^sha=//p' "$OUT/g8rec1/build-rs-core.log" | tail -1)/bin/rs-core-check"
	echo "run-gate8: g8rec1 live (the client records; the export replays and equals the tap)"
	run_g8rec1_leg live
}

# W11d: native receivers live at /11 on a capture-scale host (as run_g8w11_coding_leg's, headless),
# one per spec: <name>:<RS_RECEIVER_LIVE_CODING value, "" for the default zstd-base,zstd>.
run_g8w11_coding_native_leg() {
	local dir="${G8W11_CODING_DIR:-$OUT/g8w11/coding}/$1" waited=0 port="" spec name pid page="" rc=0
	shift
	local -a henv=() pids=() names=()
	while [ $# -gt 0 ] && [ "$1" != "--" ]; do
		henv+=("$1")
		shift
	done
	shift
	local host="$dir/host"
	if [ -n "${G8W11_CLIENT_CORE:-}" ]; then
		page="$(legs_free_port)"
		henv+=(GRC_LIVE_ALLOWED_ORIGINS="http://127.0.0.1:$page" GRC_LIVE_AWAIT_HELLO_MS=30000)
	fi
	mkdir -p "$host/evidence" "$host/tap"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$host/evidence" GRC_LIVE_LISTEN=127.0.0.1:0 GRC_LIVE_TAP_DIR="$host/tap"
		GRC_LIVE_MAX_CONNECTIONS="$#" "${G8W11_ENV[@]}" "${G8W11_SCALE_ENV[@]}"
		RS_FIXTURE_QUIT_FRAME="$G8W11_CODING_QUIT" "${henv[@]}"
	)
	start_headless_bg "$host" -- "$BINARY" --headless --max-fps 60 --path "$G8W11_SCALE_DIR"
	pid="$BG_PID"
	[ -z "$pid" ] && return 0
	while [ "$waited" -lt 400 ] && [ ! -s "$host/evidence/live.json" ] && kill -0 "$pid" 2>/dev/null; do
		sleep 0.05
		waited=$((waited + 1))
	done
	if grep -q '"status": "listening"' "$host/evidence/live.json" 2>/dev/null; then
		port="$(sed -n 's/^ *"port": \([0-9][0-9]*\),*$/\1/p' "$host/evidence/live.json")"
	fi
	if [ -z "$port" ]; then
		echo "the live host is not listening (see $host/evidence/live.json)" >"$dir/skipped.txt"
	elif [ -n "$page" ]; then
		mkdir -p "$dir/client"
		(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/client-live-check.ts" \
			--dir "$dir/client" --port "$page" --ws "ws://127.0.0.1:$port/render-stream" \
			--http "http://127.0.0.1:$port" --core "$G8W11_CLIENT_CORE" --protocol "$G8W11_CLIENT_PROTOCOL" \
			--final-shot 1920x1080 --sabotage "$G8W11_CLIENT_SABOTAGE" --residency "$G8W11_CLIENT_RESIDENCY") \
			>"$dir/client/stdout.log" 2>&1 || rc=$?
		echo "$rc" >"$dir/client/exit-code.txt"
	else
		for spec in "$@"; do
			name="${spec%%:*}"
			mkdir -p "$dir/$name"
			LEG_ENV=(
				RS_RECEIVER_MODE=live RS_RECEIVER_URL="ws://127.0.0.1:$port/render-stream"
				RS_RECEIVER_PROTOCOL="${G8W11C_PROTOCOL:-11}"
				RS_RECEIVER_OUT="$dir/$name/applied.json" RS_RECEIVER_CACHE_DIR="$dir/$name/cache"
				${RECEIVER_EXTRA_ENV[@]+"${RECEIVER_EXTRA_ENV[@]}"}
			)
			[ -n "${spec#*:}" ] && LEG_ENV+=(RS_RECEIVER_LIVE_CODING="${spec#*:}")
			start_headless_bg "$dir/$name" -- "$BINARY" --headless --path "$RECEIVER_DIR"
			pids+=("$BG_PID")
			names+=("$name")
		done
		local k
		for k in "${!pids[@]}"; do
			[ -n "${pids[$k]}" ] && finish_bg "$dir/${names[$k]}" "${pids[$k]}" "$HEADLESS_TIMEOUT_S"
		done
	fi
	finish_bg "$host" "$pid" "$HEADLESS_TIMEOUT_S"
}

# GTS: g8w11c checks /11 coding recovery. A coded receiver is
# forced to resync (drop-message: the next based patch names a base it never got;
# coding-wrong-prefix: a broken prefix), then must skip to the full transaction and end ok.
run_g8w11c() {
	[ -f "$OUT/g8w11/import/receiver/exit-code.txt" ] || run_import_g8w11
	G8W11_CODING_DIR="$OUT/g8w11c"
	echo "run-gate8: g8w11c native-sabotage-drop-base (drop-message @120, a coded receiver)"
	run_g8w11_coding_native_leg native-sabotage-drop-base GRC_SABOTAGE=drop-message \
		GRC_SABOTAGE_FRAME=120 -- "coded:"
	echo "run-gate8: g8w11c native-sabotage-wrong-prefix (coding-wrong-prefix @120, a coded receiver)"
	run_g8w11_coding_native_leg native-sabotage-wrong-prefix GRC_SABOTAGE=coding-wrong-prefix \
		GRC_SABOTAGE_FRAME=120 -- "coded:"
	run_g8w11c_native13
	run_g8w11c_client13
	run_g8w11c_client_residency
	G8W11_CODING_DIR=""
}

# Exercise the production browser client's coding resync and the resulting draw.
run_g8w11c_client13() {
	local G8W11_CLIENT_CORE="$OUT/g8w11c/core" G8W11_CLIENT_SABOTAGE=""
	local G8W11_CLIENT_PROTOCOL=13 G8W11_CLIENT_RESIDENCY=off
	local -a fixture=(GRC_STREAM_VERSION=13 RS_SCALE_MESH_UPDATES=187)
	local hold="GRC_LIVE_HOLD_WINDOWS=$G8W11_CODING_QUIT-$G8W11_CODING_QUIT"
	mkdir -p "$OUT/g8w11c"
	bash "$REPO_ROOT/packages/render-stream-client/scripts/build-web.sh" "$G8W11_CLIENT_CORE" \
		>"$OUT/g8w11c/client-core-build.log" 2>&1
	echo "run-gate8: g8w11c production client (/13 coding recovery)"
	run_g8w11_coding_native_leg client13-honest "${fixture[@]}" "$hold" -- "client:"
	run_g8w11_coding_native_leg client13-predict-stale "${fixture[@]}" "$hold" \
		GRC_SABOTAGE=predict-stale GRC_SABOTAGE_FRAME=120 -- "client:"
	run_g8w11_coding_native_leg client13-zr-overrun "${fixture[@]}" "$hold" \
		GRC_SABOTAGE=zr-overrun GRC_SABOTAGE_FRAME=120 -- "client:"
	G8W11_CLIENT_SABOTAGE=no-predict-reset
	run_g8w11_coding_native_leg client13-sabotage-no-predict-reset "${fixture[@]}" \
		GRC_SABOTAGE=predict-stale GRC_SABOTAGE_FRAME=120 -- "client:"
}

# Measure the first draw and the first draw of the rebuilt applier at /11.
run_g8w11c_client_residency() {
	local G8W11_CLIENT_CORE="$OUT/g8w11c/core" G8W11_CLIENT_SABOTAGE=""
	local G8W11_CLIENT_PROTOCOL=11 G8W11_CLIENT_RESIDENCY=on
	local -a fixture=(GRC_STREAM_VERSION=11 GRC_SABOTAGE_FRAME=120
		"GRC_LIVE_HOLD_WINDOWS=$G8W11_CODING_QUIT-$G8W11_CODING_QUIT")
	echo "run-gate8: g8w11c production client (/11 texture residency and upload arena)"
	run_g8w11_coding_native_leg client-drop-base "${fixture[@]}" GRC_SABOTAGE=drop-message -- "client:"
	run_g8w11_coding_native_leg client-wrong-prefix "${fixture[@]}" GRC_SABOTAGE=coding-wrong-prefix -- "client:"
	G8W11_CLIENT_SABOTAGE=rebuild-reupload,arena-upload
	run_g8w11_coding_native_leg client-sabotage-uploads "${fixture[@]}" GRC_SABOTAGE=drop-message -- "client:"
}

# W13d (render-stream-13.md "As built (W13d)"): the native receiver's /13 resync legs
# use the capture-scale host (every mesh every frame) and one coded receiver at RS_RECEIVER_PROTOCOL=13:
#   native13-honest                     no sabotage: the final state's oracle
#   native13-predict-stale              host predict-stale @120: the receiver fails predict-check,
#                                       resyncs (reason coding), holds the patches before the full,
#                                       and ends on the honest leg's final state
#   native13-sabotage-no-predict-reset  the same with the receiver sabotage no-predict-reset: the
#                                       resync's full fails predict-check too, so the state stays
#   native13-zr-overrun                 W13r: host zr-overrun @120 (a patch's first zero run one
#                                       zero too long): the receiver fails zr-length and resyncs as
#                                       under predict-stale
# A native receiver is headless here (no shot: lib/gate8-w13-native-checks.ts compares the drawn
# dynamic bodies and the last frame).
run_g8w11c_native13() {
	local -a h13=(GRC_STREAM_VERSION=13 RS_SCALE_MESH_UPDATES=187)
	local -a RECEIVER_EXTRA_ENV=()
	# LF1: hold the quit frame until the receiver applied it, so each leg's last frame is the
	# quit frame (not whichever frame last had credit: 417/419 against 420 on hosted runners).
	local -a hold=(GRC_LIVE_HOLD_WINDOWS="$G8W11_CODING_QUIT-$G8W11_CODING_QUIT")
	G8W11C_PROTOCOL=13
	echo "run-gate8: g8w11c native13-honest (/13, a coded receiver)"
	run_g8w11_coding_native_leg native13-honest "${h13[@]}" "${hold[@]}" -- "coded:"
	echo "run-gate8: g8w11c native13-predict-stale (/13, predict-stale @120)"
	run_g8w11_coding_native_leg native13-predict-stale "${h13[@]}" "${hold[@]}" GRC_SABOTAGE=predict-stale \
		GRC_SABOTAGE_FRAME=120 -- "coded:"
	echo "run-gate8: g8w11c native13-zr-overrun (/13, zr-overrun @120)"
	run_g8w11_coding_native_leg native13-zr-overrun "${h13[@]}" "${hold[@]}" GRC_SABOTAGE=zr-overrun \
		GRC_SABOTAGE_FRAME=120 -- "coded:"
	# A sabotage leg by its path (lib/legs.sh skips it under RS_SABOTAGE_TIER=skip).
	echo "run-gate8: g8w11c native13-sabotage-no-predict-reset (/13, predict-stale @120, no-predict-reset)"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_SABOTAGE=no-predict-reset)
	run_g8w11_coding_native_leg native13-sabotage-no-predict-reset "${h13[@]}" GRC_SABOTAGE=predict-stale \
		GRC_SABOTAGE_FRAME=120 -- "coded:"
	G8W11C_PROTOCOL=11
}

run_g8w11_coding() {
	echo "run-gate8: g8w11 coding/live (zstd-base x2 at window 2, off, zstd at window 1)"
	run_g8w11_coding_leg live -- "zstd-base,zstd:2" "zstd-base,zstd:2" ":2" "zstd:1"
	echo "run-gate8: g8w11 coding/host-off (GRC_LIVE_CODING=off, a viewer offering zstd-base)"
	run_g8w11_coding_leg host-off GRC_LIVE_CODING=off -- "zstd-base,zstd:2"
	echo "run-gate8: g8w11 coding/sabotage-drop-base (drop-message @120 under zstd-base)"
	run_g8w11_coding_leg sabotage-drop-base GRC_SABOTAGE=drop-message GRC_SABOTAGE_FRAME=120 \
		-- "zstd-base,zstd:2"
	echo "run-gate8: g8w11 coding/sabotage-wrong-prefix (coding-wrong-prefix @120)"
	run_g8w11_coding_leg sabotage-wrong-prefix GRC_SABOTAGE=coding-wrong-prefix \
		GRC_SABOTAGE_FRAME=120 -- "zstd-base,zstd:2"
	echo "run-gate8: g8w11 coding/native (native receivers at /11: coded zstd-base,zstd and uncoded)"
	run_g8w11_coding_native_leg native -- "coded:" "off:off"
	echo "run-gate8: g8w11 coding/native-sabotage-drop-base (drop-message @120, a coded native receiver)"
	run_g8w11_coding_native_leg native-sabotage-drop-base GRC_SABOTAGE=drop-message \
		GRC_SABOTAGE_FRAME=120 -- "coded:"
	# The wire-level check (gate8-w11t-checks.ts coding-wire) codes the recordings with the
	# capture's encoder: rs_live_coding_tool, built with the capture.
}

# W13b (render-stream-13.md "As built (W13b)"): the coding legs at /13 (a /13 host; Node viewers at
# /13 un-predicting every transaction), under g8w11/coding13/. `live` adds a /12 viewer of the same
# host (w13-equiv: its stream against the /13 viewers' transcoded to /12); `sabotage-predict-stale`
# is the host sabotage (one patch predicted from H2 as H1: the viewer fails predict-check and
# resyncs, reason coding).
run_g8w11_coding13() {
	local G8W11_CODING_ROOT=coding13
	local -a v13=(GRC_STREAM_VERSION=13)
	echo "run-gate8: g8w11 coding13/live (/13: zstd-base x2 at window 2, off; a /12 zstd-base viewer)"
	run_g8w11_coding_leg live "${v13[@]}" -- "zstd-base,zstd:2:13" "zstd-base,zstd:2:13" ":2:13" \
		"zstd-base,zstd:2:12"
	echo "run-gate8: g8w11 coding13/host-off (/13, GRC_LIVE_CODING=off)"
	run_g8w11_coding_leg host-off "${v13[@]}" GRC_LIVE_CODING=off -- "zstd-base,zstd:2:13" "zstd:1:13"
	echo "run-gate8: g8w11 coding13/sabotage-drop-base (/13, drop-message @120 under zstd-base)"
	run_g8w11_coding_leg sabotage-drop-base "${v13[@]}" GRC_SABOTAGE=drop-message \
		GRC_SABOTAGE_FRAME=120 -- "zstd-base,zstd:2:13"
	echo "run-gate8: g8w11 coding13/sabotage-wrong-prefix (/13, coding-wrong-prefix @120)"
	run_g8w11_coding_leg sabotage-wrong-prefix "${v13[@]}" GRC_SABOTAGE=coding-wrong-prefix \
		GRC_SABOTAGE_FRAME=120 -- "zstd-base,zstd:2:13"
	# Every mesh moves every frame here (RS_SCALE_MESH_UPDATES=187, all of them): with the default
	# round robin a mesh moved at T did not move at T-1, so H2 = H1 for it and the stale coding
	# equals the honest one (the host skips such patches); then the first patch from frame 120 on
	# is the stale one.
	echo "run-gate8: g8w11 coding13/sabotage-predict-stale (/13, predict-stale @120, every mesh every frame)"
	run_g8w11_coding_leg sabotage-predict-stale "${v13[@]}" GRC_SABOTAGE=predict-stale \
		GRC_SABOTAGE_FRAME=120 RS_SCALE_MESH_UPDATES=187 -- "zstd-base,zstd:2:13"
}

# W13b: the /13 file sinks (GRC_STREAM_VERSION=13) on capture-scale and gate5-mesh, with /12 twins
# of the same fixture, frames and env (w13-file-equiv: the /13 recordings transcoded to /12 are
# the twins byte for byte, cmp-rec.ts), and perturb-vertex at /13 (dyn-wire still catches it on
# the transcoded recording).
run_g8w11_v13() {
	RECORDING_NAME=recording.rs13
	PATCH_RECORDING_NAME=recording-patch.rs13
	echo "run-gate8: g8w11 scale13/capture (capture-scale, /13, auto)"
	run_capture_g8w11 "$OUT/g8w11/scale13/capture" "$G8W11_SCALE_DIR" "$G8W11_SCALE_QUIT" \
		"${G8W11_SCALE_ENV[@]}" GRC_STREAM_VERSION=13
	echo "run-gate8: g8w11 scale13/sabotage-perturb-vertex (capture, /13, perturb-vertex @$G8W11_SABOTAGE_FRAME)"
	run_capture_g8w11 "$OUT/g8w11/scale13/sabotage-perturb-vertex/capture" "$G8W11_SCALE_DIR" \
		"$G8W11_SCALE_QUIT" "${G8W11_SCALE_ENV[@]}" GRC_STREAM_VERSION=13 GRC_SABOTAGE=perturb-vertex \
		GRC_SABOTAGE_FRAME="$G8W11_SABOTAGE_FRAME"
	echo "run-gate8: g8w11 mesh13/capture (gate5-mesh, /13, auto)"
	run_capture_g8w11 "$OUT/g8w11/mesh13/capture" "$G8W11_MESH_DIR" "" GRC_ROOT_SIZE=enforce-min-size \
		GRC_STREAM_VERSION=13
	RECORDING_NAME=recording.rs12
	PATCH_RECORDING_NAME=recording-patch.rs12
	echo "run-gate8: g8w11 /12 twins (scale13/v12, mesh13/v12)"
	run_capture_g8w11 "$OUT/g8w11/scale13/v12/capture" "$G8W11_SCALE_DIR" "$G8W11_SCALE_QUIT" \
		"${G8W11_SCALE_ENV[@]}" GRC_STREAM_VERSION=12
	run_capture_g8w11 "$OUT/g8w11/mesh13/v12/capture" "$G8W11_MESH_DIR" "" GRC_ROOT_SIZE=enforce-min-size \
		GRC_STREAM_VERSION=12
	run_g8w11_coding13
}

# W11d: the native receiver's g8w11 legs (gate8-w11-tool.ts native-plan: the GSW legs' captures,
# shot frames and sabotages), rendered in one private gamescope at each session's canvas size.
run_g8w11_receiver() {
	local dir="$1" capture_dir="$2" sink="$3" shots="$4" sabotage="$5" canvas="$6"
	# W13d: any further words are the receiver's own arguments (g8pt's --fixed-fps 60).
	shift 6
	local -a extra=("$@")
	# The leg's own copy is recording.rs<v> whichever sink it replays (run_rendered_receiver's
	# convention, which gate 7's browser legs mirror).
	RECORDING_NAME="recording.${sink##*.}"
	prepare_recording "$capture_dir/$sink" "$dir" || return 0
	mkdir -p "$dir/shots"
	LEG_ENV=(
		RS_RECEIVER_RECORDING="$dir/$RECORDING_NAME" RS_RECEIVER_OUT="$dir/applied.json"
		RS_RECEIVER_CACHE_DIR="$dir/cache" RS_RECEIVER_PERF_OUT="$dir/perf.json"
	)
	[ "$shots" != "-" ] && LEG_ENV+=(RS_RECEIVER_SHOT_SEQS="$shots")
	[ -d "$capture_dir/store" ] && LEG_ENV+=(RS_RECEIVER_STORE_DIR="$capture_dir/store")
	[ "$sabotage" != "-" ] && LEG_ENV+=(RS_RECEIVER_SABOTAGE="$sabotage")
	[ "$canvas" != "-" ] && RENDERED_EXTRA_ARGS=(--resolution "$canvas")
	[ "${#extra[@]}" -gt 0 ] && RENDERED_EXTRA_ARGS+=("${extra[@]}")
	run_rendered "$dir" "$RECEIVER_DIR"
}

run_g8w11_native() {
	echo "run-gate8: g8w11 native receiver legs (gate8-w11-tool.ts native-plan)"
	local plan="$OUT/g8w11/native-plan.tsv" leg capture sink shots sabotage canvas
	if ! (cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development \
		"$SCRIPT_DIR/gate8-w11-tool.ts" native-plan --source "$OUT") >"$plan" 2>"$OUT/g8w11/native-plan.log"; then
		echo "run-gate8: g8w11 native-plan failed, see $OUT/g8w11/native-plan.log" >&2
		return 0
	fi
	gs_start 640 360 "$OUT/gamescope-g8w11"
	while IFS=$'\t' read -r -u 3 leg capture sink shots sabotage canvas; do
		[ -z "$leg" ] && continue
		echo "run-gate8: g8w11 $leg ($capture/$sink, sabotage $sabotage)"
		run_g8w11_receiver "$OUT/g8w11/$leg" "$OUT/g8w11/$capture" "$sink" "$shots" "$sabotage" "$canvas"
	done 3<"$plan"
	gs_teardown "$OUT/gamescope-g8w11"
	GS_RUN_DIR=""
}

run_g8w11() {
	run_import_g8w11
	# The checker validates every recording through rs-core-check too: build it (incremental, a
	# no-op when current; native only, no wasm).
	# W11t: and rs-gsw-wasm, whose LiveCoding the coding legs' viewers decode with.
	echo "run-gate8: g8w11 build-rs-core.sh (rs-core-check, rs-gsw-wasm)"
	mkdir -p "$OUT/g8w11"
	bash "$SCRIPT_DIR/build-rs-core.sh" >"$OUT/g8w11/build-rs-core.log" 2>&1 || {
		echo "run-gate8: build-rs-core.sh failed, see $OUT/g8w11/build-rs-core.log" >&2
		exit 1
	}
	RECORDING_NAME=recording.rs11
	PATCH_RECORDING_NAME=recording-patch.rs11
	echo "run-gate8: g8w11 scale/capture (capture-scale, /11, auto)"
	run_capture_g8w11 "$OUT/g8w11/scale/capture" "$G8W11_SCALE_DIR" "$G8W11_SCALE_QUIT" \
		"${G8W11_SCALE_ENV[@]}"
	local s
	for s in cv-churn stale-dynamic perturb-vertex; do
		echo "run-gate8: g8w11 scale/sabotage-$s (capture, $s @$G8W11_SABOTAGE_FRAME)"
		run_capture_g8w11 "$OUT/g8w11/scale/sabotage-$s/capture" "$G8W11_SCALE_DIR" \
			"$G8W11_SCALE_QUIT" "${G8W11_SCALE_ENV[@]}" GRC_SABOTAGE="$s" \
			GRC_SABOTAGE_FRAME="$G8W11_SABOTAGE_FRAME"
	done
	echo "run-gate8: g8w11 scene/capture (gate6-scene animate, /11, auto)"
	run_capture_g8w11 "$OUT/g8w11/scene/capture" "$G8W11_SCENE_DIR" "$G8W11_SCENE_QUIT" \
		GRC_ROOT_SIZE=enforce-min-size RS_FIXTURE_VARIANT=animate
	echo "run-gate8: g8w11 scene/off (gate6-scene animate, /11, GRC_MESH_DYNAMIC=off)"
	run_capture_g8w11 "$OUT/g8w11/scene/off/capture" "$G8W11_SCENE_DIR" "$G8W11_SCENE_QUIT" \
		GRC_ROOT_SIZE=enforce-min-size RS_FIXTURE_VARIANT=animate GRC_MESH_DYNAMIC=off
	echo "run-gate8: g8w11 scene/sabotage-keep-carried (off, keep-carried)"
	run_capture_g8w11 "$OUT/g8w11/scene/sabotage-keep-carried/capture" "$G8W11_SCENE_DIR" \
		"$G8W11_SCENE_QUIT" GRC_ROOT_SIZE=enforce-min-size RS_FIXTURE_VARIANT=animate \
		GRC_MESH_DYNAMIC=off GRC_SABOTAGE=keep-carried GRC_SABOTAGE_FRAME=1
	echo "run-gate8: g8w11 mesh/capture (gate5-mesh, /11, auto)"
	run_capture_g8w11 "$OUT/g8w11/mesh/capture" "$G8W11_MESH_DIR" "" GRC_ROOT_SIZE=enforce-min-size
	run_g8w11_coding
	run_g8w11_v13
	RECORDING_NAME=recording.rs11
	PATCH_RECORDING_NAME=recording-patch.rs11
	# W11c: capture-scale under GRC_MESH_DYNAMIC=off (every pose a new inline hash: what a store
	# keeps without the /11 retention rule), and /10 twins of the honest captures (the same
	# fixture, frames and env at GRC_STREAM_VERSION=10: GSW's /10 path is judged against Godot by
	# g7-5 and g7-6, so its pixels are the oracle of GSW's /11 legs).
	echo "run-gate8: g8w11 scale/off (capture-scale, /11, GRC_MESH_DYNAMIC=off)"
	run_capture_g8w11 "$OUT/g8w11/scale/off/capture" "$G8W11_SCALE_DIR" "$G8W11_SCALE_QUIT" \
		"${G8W11_SCALE_ENV[@]}" GRC_MESH_DYNAMIC=off
	RECORDING_NAME=recording.rs10
	PATCH_RECORDING_NAME=recording-patch.rs10
	echo "run-gate8: g8w11 /10 twins (scale/v10, scene/v10, mesh/v10)"
	run_capture_g8w11 "$OUT/g8w11/scale/v10/capture" "$G8W11_SCALE_DIR" "$G8W11_SCALE_QUIT" \
		"${G8W11_SCALE_ENV[@]}" GRC_STREAM_VERSION=10
	run_capture_g8w11 "$OUT/g8w11/scene/v10/capture" "$G8W11_SCENE_DIR" "$G8W11_SCENE_QUIT" \
		GRC_ROOT_SIZE=enforce-min-size RS_FIXTURE_VARIANT=animate GRC_STREAM_VERSION=10
	run_capture_g8w11 "$OUT/g8w11/mesh/v10/capture" "$G8W11_MESH_DIR" "" GRC_ROOT_SIZE=enforce-min-size \
		GRC_STREAM_VERSION=10
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8

	# W11d: the native receiver applies /11 (render-stream-11.md "As built (W11d)").
	run_g8w11_native
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8


}

# ------------------------------------------------------------------------------------- g8f
G8F_SCENE="res://gate8_float.tscn"
G8F_FLOATS=RF,RGF,RGBF,RGBAF,RH,RGH,RGBH,RGBAH
G8F_ENV=(GRC_STREAM_VERSION=8 GRC_TEXTURE_DECODE=engine
	"GRC_RESOURCE_FORMATS=L8,LA8,R8,RG8,RGB8,RGBA8,$G8F_FLOATS")

# run_capture_g8f <dir> <env word...>: a headless capture of the float scene, its texture log
# (the fixture's independent expected payloads) beside it.
run_capture_g8f() {
	local dir="$1"
	shift
	mkdir -p "$dir"
	CAPTURE_EXTRA_ENV=("$@" RS_FIXTURE_TEXTURE_LOG="$dir/textures.jsonl" RS_FIXTURE_HDR_DUMP="$dir/hdr")
	run_capture "$dir" "" none "$G8F_SCENE"
}

run_g8f() {
	# the hdr textures need the editor import (g8t's), once per out dir
	if [ ! -f "$OUT/import/fixture/exit-code.txt" ]; then
		run_import_g8t
	fi
	echo "run-gate8: g8f capture (/8, decode engine, every float format permitted)"
	run_capture_g8f "$OUT/g8f/capture" "${G8F_ENV[@]}"
	echo "run-gate8: g8f workers/capture (the same, every copy on a texture worker, held back)"
	run_capture_g8f "$OUT/g8f/workers/capture" "${G8F_ENV[@]}" "${G8T_WORKERS_ENV[@]}"
	echo "run-gate8: g8f capture-default (/8, decode engine, default formats: floats stay refused)"
	run_capture_g8f "$OUT/g8f/capture-default" "${G8T_DECODE_ENV[@]}"
	echo "run-gate8: g8f refused-v6 (a /6 sink asking for float formats: policy-needs-v8)"
	RECORDING_NAME=recording.rs2
	PATCH_RECORDING_NAME=recording-patch.rs2
	run_capture_g8f "$OUT/g8f/refused-v6" "GRC_RESOURCE_FORMATS=L8,LA8,R8,RG8,RGB8,RGBA8,$G8F_FLOATS"
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8
	echo "run-gate8: g8f sabotage-perturb-decode (capture, from frame 1)"
	run_capture_g8f "$OUT/g8f/sabotage-perturb-decode/capture" "${G8F_ENV[@]}" \
		GRC_SABOTAGE=perturb-decode GRC_SABOTAGE_FRAME=1

	echo "run-gate8: bringing up private gamescope for g8f's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8f"
	legs_par_begin
	echo "run-gate8: g8f reference (hdr decompressed by the fixture, plain textures)"
	mkdir -p "$OUT/g8f/reference/shots"
	LEG_ENV=(RS_FIXTURE_SHOT_DIR="$OUT/g8f/reference/shots" RS_FIXTURE_STEP_LOG="$OUT/g8f/reference/steps.jsonl"
		RS_FIXTURE_TEXTURE_LOG="$OUT/g8f/reference/textures.jsonl" RS_FIXTURE_SOURCE=decoded
		RS_FIXTURE_DECODED_DIR="$OUT/g8f/capture/hdr")
	RENDERED_EXTRA_ARGS=("$G8F_SCENE")
	run_rendered "$OUT/g8f/reference" "$FIXTURE_DIR"
	echo "run-gate8: g8f receiver"
	run_rendered_receiver "$OUT/g8f/capture" "$OUT/g8f/receiver"
	echo "run-gate8: g8f receiver-patch"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	run_rendered_receiver "$OUT/g8f/capture" "$OUT/g8f/receiver-patch"
	echo "run-gate8: g8f sabotage-perturb-decode (receiver)"
	run_rendered_receiver "$OUT/g8f/sabotage-perturb-decode/capture" "$OUT/g8f/sabotage-perturb-decode/receiver"
	legs_par_end
	gs_teardown "$OUT/gamescope-g8f"
	GS_RUN_DIR=""
	RECORDING_NAME=recording.rs11
	PATCH_RECORDING_NAME=recording-patch.rs11
	echo "run-gate8: g8f production client replays"
	run_capture_g8f "$OUT/g8f/client-capture" "${G8F_ENV[@]}" GRC_STREAM_VERSION=11
	CAPTURE_EXTRA_ENV=("${G8T_DECODE_ENV[@]}" GRC_STREAM_VERSION=11)
	run_capture "$OUT/g8f/client-plain-capture" "" none
	( cd "$REPO_ROOT" && quiet_run shared run-gate8:g8f-client -- mise exec -- pnpm exec tsx --conditions=development \
		"$SCRIPT_DIR/client-replay-check.ts" --source "$OUT" --float-textures ) \
		>"$OUT/g8f/client-legs.log" 2>&1 || echo "run-gate8: g8f client legs failed, see $OUT/g8f/client-legs.log" >&2
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8
}

# ------------------------------------------------------------------------------------- g8m
G8M_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate8-mat"
# The fixture's arm frame K (gate8-adopt's loader, expected.json arm_frame).
G8M_ARM_FRAME=12
G8M_ENV=(GRC_STREAM_VERSION=8 GRC_UNKNOWN_ITEM=skip)
# LAR3: the deferred arm loads the capture in the loader's _enter_tree and defers the arm to frame K.
G8M_DEFERRED_ENV=(GRC_STREAM_VERSION=8 GRC_UNKNOWN_ITEM=skip GRC_ADOPT=arm
	GRC_ARM_DEFER_FRAMES=$((G8M_ARM_FRAME - 1)))

run_import_g8m() {
	echo "run-gate8: g8m import (fixture, receiver)"
	LEG_ENV=()
	run_headless "$OUT/g8m/import/fixture" none -- mise exec -- godot --headless --path "$G8M_FIXTURE_DIR" --import
	LEG_ENV=()
	run_headless "$OUT/g8m/import/receiver" none -- mise exec -- godot --headless --path "$RECEIVER_DIR" --import
	local leg
	for leg in fixture receiver; do
		if [ "$(cat "$OUT/g8m/import/$leg/exit-code.txt")" != "0" ]; then
			echo "run-gate8: g8m import ($leg) failed, see $OUT/g8m/import/$leg/stdout.log" >&2
			exit 1
		fi
	done
}

# run_capture_g8m <dir> <born|late|deferred> <env word...>: a headless capture of the fixture, armed
# at birth (main scene res://born.tscn), late (mat.tscn at frame K) or deferred (mat.tscn, loaded at
# birth, armed at frame K).
run_capture_g8m() {
	local dir="$1" arm="$2" scene=""
	shift 2
	[ "$arm" = born ] && scene="res://born.tscn"
	mkdir -p "$dir"
	CAPTURE_FIXTURE_DIR="$G8M_FIXTURE_DIR"
	CAPTURE_EXTRA_ENV=("$@" RS_FIXTURE_ARM="$arm" RS_FIXTURE_ARM_FRAME="$G8M_ARM_FRAME")
	run_capture "$dir" "" none "$scene"
}

run_g8m() {
	run_import_g8m
	echo "run-gate8: g8m born (armed at birth, every material and shader created under the hooks)"
	run_capture_g8m "$OUT/g8m/born/capture" born "${G8M_ENV[@]}"
	echo "run-gate8: g8m late (armed at frame $G8M_ARM_FRAME, GRC_ADOPT=arm)"
	run_capture_g8m "$OUT/g8m/late/capture" late "${G8M_ENV[@]}" GRC_ADOPT=arm
	local s
	for s in adopt-raw-shader-code adopt-skip-params; do
		echo "run-gate8: g8m sabotage-$s (capture)"
		run_capture_g8m "$OUT/g8m/sabotage-$s/capture" late "${G8M_ENV[@]}" GRC_ADOPT=arm \
			GRC_SABOTAGE="$s" GRC_SABOTAGE_FRAME="$G8M_ARM_FRAME"
	done
	echo "run-gate8: g8m deferred (loaded at birth, armed at frame $G8M_ARM_FRAME: adopted from the registry)"
	run_capture_g8m "$OUT/g8m/deferred/capture" deferred "${G8M_DEFERRED_ENV[@]}"
	for s in registry-off registry-skip-params; do
		echo "run-gate8: g8m sabotage-$s (deferred capture, GRC_ADOPT_FAULT=$s)"
		run_capture_g8m "$OUT/g8m/sabotage-$s/capture" deferred "${G8M_DEFERRED_ENV[@]}" \
			GRC_ADOPT_FAULT="$s"
	done
	echo "run-gate8: g8m fault-no-include-path (capture, GRC_ADOPT_FAULT: the typed shader-adopt-include)"
	run_capture_g8m "$OUT/g8m/fault-no-include-path/capture" late "${G8M_ENV[@]}" GRC_ADOPT=arm \
		GRC_ADOPT_FAULT=no-include-path

	echo "run-gate8: bringing up private gamescope for g8m's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8m"
	legs_par_begin
	echo "run-gate8: g8m reference (unarmed, rendered, gate 5.5's material oracle)"
	mkdir -p "$OUT/g8m/reference/shots"
	LEG_ENV=(RS_FIXTURE_SHOT_DIR="$OUT/g8m/reference/shots" RS_FIXTURE_STEP_LOG="$OUT/g8m/reference/steps.jsonl"
		RS_FIXTURE_MATERIAL_LOG="$OUT/g8m/reference/materials.jsonl" RS_FIXTURE_ARM_FRAME="$G8M_ARM_FRAME")
	run_rendered "$OUT/g8m/reference" "$G8M_FIXTURE_DIR"
	echo "run-gate8: g8m receivers (born, late, late patch sink, deferred, deferred patch sink, fault-no-include-path)"
	run_rendered_receiver "$OUT/g8m/born/capture" "$OUT/g8m/born/receiver"
	run_rendered_receiver "$OUT/g8m/late/capture" "$OUT/g8m/late/receiver"
	run_rendered_receiver "$OUT/g8m/deferred/capture" "$OUT/g8m/deferred/receiver"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	run_rendered_receiver "$OUT/g8m/late/capture" "$OUT/g8m/late/receiver-patch"
	run_rendered_receiver "$OUT/g8m/deferred/capture" "$OUT/g8m/deferred/receiver-patch"
	run_rendered_receiver "$OUT/g8m/fault-no-include-path/capture" "$OUT/g8m/fault-no-include-path/receiver"
	legs_par_end
	gs_teardown "$OUT/gamescope-g8m"
	GS_RUN_DIR=""
}

# ------------------------------------------------------------------------------------ g8kp
# G8kp: `passthrough` at /9 end to end.
G8KP_ENV=(GRC_STREAM_VERSION=9 GRC_TEXTURE_DECODE=engine GRC_TEXTURE_DELIVERY=passthrough)
# The families a desktop receiver masks to stand in for one without BC (a phone's view of BC).
G8KP_MASK="s3tc,bptc,rgtc"

# run_g8kp_live: g8kp/live/{host,receiver} (inside g8kp's gamescope).
run_g8kp_live() {
	local host="$OUT/g8kp/live/host" receiver="$OUT/g8kp/live/receiver" waited=0 port=""
	mkdir -p "$host/evidence" "$receiver"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$host/evidence" GRC_STREAM_OUT="$host/$RECORDING_NAME"
		GRC_RESOURCE_STORE_DIR="$host/store" GRC_LIVE_LISTEN=127.0.0.1:0 "${G8KP_ENV[@]}"
		RS_FIXTURE_STEP_FRAMES=600 RS_FIXTURE_QUIT_FRAME=780 RS_FIXTURE_STEP_LOG="$host/steps.jsonl"
		RS_FIXTURE_TEXTURE_LOG="$host/textures.jsonl"
	)
	start_headless_bg "$host" -- "$BINARY" --headless --max-fps 60 --path "$FIXTURE_DIR"
	local pid="$BG_PID"
	while [ "$waited" -lt 400 ] && [ ! -s "$host/evidence/live.json" ] && kill -0 "$pid" 2>/dev/null; do
		sleep 0.05
		waited=$((waited + 1))
	done
	if grep -q '"status": "listening"' "$host/evidence/live.json" 2>/dev/null; then
		port="$(sed -n 's/^ *"port": \([0-9][0-9]*\),*$/\1/p' "$host/evidence/live.json")"
	fi
	if [ -z "$port" ]; then
		echo "the live host is not listening (see g8kp/live/host/evidence/live.json)" >"$receiver/skipped.txt"
	else
		LEG_ENV=(
			RS_RECEIVER_MODE=live RS_RECEIVER_PROTOCOL=9 RS_RECEIVER_CREDIT_WINDOW=1
			RS_RECEIVER_URL="ws://127.0.0.1:$port/render-stream"
			RS_RECEIVER_OUT="$receiver/applied.json" RS_RECEIVER_CACHE_DIR="$receiver/cache"
		)
		RENDERED_EXTRA_ARGS=(--max-fps 60)
		run_rendered "$receiver" "$RECEIVER_DIR"
	fi
	finish_bg "$host" "$pid" "$HEADLESS_TIMEOUT_S"
}

run_g8kp() {
	if [ ! -f "$OUT/import/fixture/exit-code.txt" ]; then
		run_import_g8t
	fi
	if [ ! -f "$OUT/oracle/exit-code.txt" ]; then
		echo "run-gate8: oracle"
		run_oracle "$OUT/oracle"
	fi
	RECORDING_NAME=recording.rs9
	PATCH_RECORDING_NAME=recording-patch.rs9

	echo "run-gate8: g8kp capture (/9, GRC_TEXTURE_DELIVERY=passthrough)"
	CAPTURE_EXTRA_ENV=("${G8KP_ENV[@]}" RS_FIXTURE_TEXTURE_LOG="$OUT/g8kp/capture/textures.jsonl")
	run_capture "$OUT/g8kp/capture" "" none

	echo "run-gate8: g8kp workers/capture (the same at GRC_TEXTURE_WORKERS=2)"
	CAPTURE_EXTRA_ENV=("${G8KP_ENV[@]}" "${G8T_WORKERS_ENV[@]}"
		RS_FIXTURE_TEXTURE_LOG="$OUT/g8kp/workers/capture/textures.jsonl")
	run_capture "$OUT/g8kp/workers/capture" "" none

	echo "run-gate8: g8kp refused-basis/capture (GRC_TEXTURE_DELIVERY=basis-etc1s at /9: refused)"
	CAPTURE_EXTRA_ENV=(GRC_STREAM_VERSION=9 GRC_TEXTURE_DECODE=engine GRC_TEXTURE_DELIVERY=basis-etc1s
		RS_FIXTURE_TEXTURE_LOG="$OUT/g8kp/refused-basis/capture/textures.jsonl")
	CAPTURE_WITH_PATCH=0
	run_capture "$OUT/g8kp/refused-basis/capture" "" none

	# The production client accepts /11 and later. Use the same fixture and store,
	# captured at /11, for its three browser legs.
	RECORDING_NAME=recording.rs11
	CAPTURE_EXTRA_ENV=("${G8KP_ENV[@]}" GRC_STREAM_VERSION=11)
	run_capture "$OUT/g8kp/client-capture" "" none
	RECORDING_NAME=recording.rs9
	CAPTURE_WITH_PATCH=1

	echo "run-gate8: bringing up private gamescope for g8kp's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8kp"
	legs_par_begin
	echo "run-gate8: g8kp reference and reference-hw"
	run_reference_g8t "$OUT/g8kp/reference" decoded
	run_reference_g8t "$OUT/g8kp/reference-hw" ctex
	echo "run-gate8: g8kp receiver (block,decoded; the GPU's families)"
	run_rendered_receiver "$OUT/g8kp/capture" "$OUT/g8kp/receiver"
	echo "run-gate8: g8kp receiver-patch"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	run_rendered_receiver "$OUT/g8kp/capture" "$OUT/g8kp/receiver-patch"
	echo "run-gate8: g8kp receiver-masked ($G8KP_MASK masked: decoded)"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_GPU_FORMAT_MASK="$G8KP_MASK")
	run_rendered_receiver "$OUT/g8kp/capture" "$OUT/g8kp/receiver-masked"
	legs_par_end

	# live: a /9 passthrough host serving the fixture (the desktop family current for 600 frames at
	# --max-fps 60) and the native receiver, rendered, joining with RS_RECEIVER_PROTOCOL=9: its hello
	# offers render-stream.9 with texture_encodings and gpu_formats, and the block variants it picks
	# are fetched over HTTP like any payload.
	echo "run-gate8: g8kp live (host /9 passthrough + rendered native receiver at RS_RECEIVER_PROTOCOL=9)"
	run_g8kp_live
	gs_teardown "$OUT/gamescope-g8kp"
	GS_RUN_DIR=""
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8

	echo "run-gate8: g8kp production client (unmasked, masked, ignore-format-mask sabotage)"
	(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development \
		"$SCRIPT_DIR/client-replay-check.ts" --source "$OUT" --mask "$G8KP_MASK") \
		>"$OUT/g8kp/client-legs.log" 2>&1 || echo "run-gate8: g8kp client legs failed, see $OUT/g8kp/client-legs.log" >&2
}

# ------------------------------------------------------------------------------------ g8kc
# G8kc: the persisted cache, the prepare step, the path hook.
G8KC_ENV=(GRC_STREAM_VERSION=9 GRC_TEXTURE_DECODE=engine GRC_TEXTURE_DELIVERY=passthrough)
# Bound for the byte-budget leg: well under the fixture's decoded payloads (~190 kB).
G8KC_BOUND_BYTES=60000
G8KC_CACHE_ROOT=""

# run_g8kc_capture <dir> <cache dir or ""> [extra env words]: one headless capture, /9 passthrough.
run_g8kc_capture() {
	local dir="$1" cache="$2"
	shift 2
	mkdir -p "$dir"
	CAPTURE_EXTRA_ENV=("${G8KC_ENV[@]}" RS_FIXTURE_TEXTURE_LOG="$dir/textures.jsonl" "$@")
	if [ -n "$cache" ]; then
		CAPTURE_EXTRA_ENV+=(GRC_TEXTURE_CACHE_DIR="$cache")
	fi
	CAPTURE_WITH_PATCH=0
	run_capture "$dir" "" none
	CAPTURE_WITH_PATCH=1
}

# g8kc_keep_index <cache> <dir>: the cache's index and file listing, kept as evidence.
g8kc_keep_index() {
	local cache="$1" dir="$2"
	mkdir -p "$dir"
	cp "$cache/index-v1.jsonl" "$dir/index-v1.jsonl" 2>/dev/null || : >"$dir/index-v1.jsonl"
	(cd "$cache/sha256" 2>/dev/null && ls -l --time-style=+ . | sed '1d') >"$dir/files.txt" || : >"$dir/files.txt"
}

run_g8kc() {
	if [ ! -f "$OUT/import/fixture/exit-code.txt" ]; then
		run_import_g8t
	fi
	if [ ! -f "$OUT/oracle/exit-code.txt" ]; then
		echo "run-gate8: oracle"
		run_oracle "$OUT/oracle"
	fi
	RECORDING_NAME=recording.rs9
	PATCH_RECORDING_NAME=recording-patch.rs9
	local K="$OUT/g8kc"
	mkdir -p "$K"
	# Never inside a repository: a private directory under the user's cache.
	mkdir -p "${XDG_CACHE_HOME:-$HOME/.cache}/godot-render-stream"
	G8KC_CACHE_ROOT="$(mktemp -d "${XDG_CACHE_HOME:-$HOME/.cache}/godot-render-stream/g8kc.XXXXXX")"
	local C="$G8KC_CACHE_ROOT"

	echo "run-gate8: g8kc off/capture (no cache directory: the control)"
	run_g8kc_capture "$K/off/capture" ""
	echo "run-gate8: g8kc cold/capture (an empty cache)"
	run_g8kc_capture "$K/cold/capture" "$C/main"
	g8kc_keep_index "$C/main" "$K/cold/cache"
	echo "run-gate8: g8kc warm/capture (the same cache, a second session)"
	run_g8kc_capture "$K/warm/capture" "$C/main"
	g8kc_keep_index "$C/main" "$K/warm/cache"
	echo "run-gate8: g8kc warm-workers/capture (the same at GRC_TEXTURE_WORKERS=2)"
	run_g8kc_capture "$K/warm-workers/capture" "$C/main" "${G8T_WORKERS_ENV[@]}"

	# prepare: the fixture's imported .ctex files (the 64x64 set the scene loads, not the 2048x2048
	# cost textures) into a second, empty cache; prepared/capture then needs nothing derived.
	echo "run-gate8: g8kc prepare (scripts/prepare-textures.sh --list, into an empty cache)"
	mkdir -p "$K/prepare"
	find "$FIXTURE_DIR/.godot/imported" -maxdepth 1 -name '*.ctex' ! -name 'cost_*' | LC_ALL=C sort >"$K/prepare/list.txt"
	LEG_ENV=()
	run_headless "$K/prepare" none -- "$SCRIPT_DIR/prepare-textures.sh" --cache "$C/prepared" \
		--list "$K/prepare/list.txt" --out "$K/prepare/out" --binary "$BINARY" \
		--extension "$EXTENSION" --calibration "$CALIBRATION"
	g8kc_keep_index "$C/prepared" "$K/prepare/cache"
	echo "run-gate8: g8kc prepared/capture (a session on the prepared cache)"
	run_g8kc_capture "$K/prepared/capture" "$C/prepared"

	echo "run-gate8: g8kc bounded/capture (GRC_TEXTURE_CACHE_MAX_BYTES=$G8KC_BOUND_BYTES)"
	run_g8kc_capture "$K/bounded/capture" "$C/bounded" GRC_TEXTURE_CACHE_MAX_BYTES="$G8KC_BOUND_BYTES"
	g8kc_keep_index "$C/bounded" "$K/bounded/cache"

	# sabotage-corrupt: a copy of the warm cache with three files damaged. The session must detect
	# the two that no longer match their names (never serving them), derive and store the three
	# again, and the session after it must find the repaired cache clean.
	echo "run-gate8: g8kc sabotage-corrupt (a flipped byte, a truncated file, a deleted file)"
	cp -a "$C/main" "$C/corrupt"
	local -a files
	mapfile -t files < <(find "$C/corrupt/sha256" -name '*.grt' | LC_ALL=C sort | head -3)
	mkdir -p "$K/sabotage-corrupt"
	if [ "${#files[@]}" -eq 3 ]; then
		printf '\377' | dd of="${files[0]}" bs=1 seek=40 conv=notrunc status=none
		truncate -s 10 "${files[1]}"
		rm -f "${files[2]}"
		printf '{"flipped": "%s", "truncated": "%s", "deleted": "%s"}\n' \
			"$(basename "${files[0]}" .grt)" "$(basename "${files[1]}" .grt)" \
			"$(basename "${files[2]}" .grt)" >"$K/sabotage-corrupt/damaged.json"
		cp "$C/corrupt/index-v1.jsonl" "$K/sabotage-corrupt/index-before.jsonl"
	fi
	run_g8kc_capture "$K/sabotage-corrupt/capture" "$C/corrupt"
	g8kc_keep_index "$C/corrupt" "$K/sabotage-corrupt/cache"
	run_g8kc_capture "$K/sabotage-corrupt/after/capture" "$C/corrupt"

	# uastc-cold / uastc-warm (G8ku): fixtures/gate8-basis under basis-uastc (its lazy encodes
	# attached at the wait frame, so the cold session stores every one) twice on one directory: the
	# second session serves every UASTC variant from the cache and runs zero encodes.
	if [ ! -f "$OUT/g8ku/import/fixture/exit-code.txt" ]; then
		run_import_g8ku
	fi
	echo "run-gate8: g8kc uastc-cold / uastc-warm (UASTC encodes through the cache)"
	CAPTURE_WITH_PATCH=0
	run_capture_g8ku "$K/uastc-cold/capture" GRC_TEXTURE_CACHE_DIR="$C/uastc"
	g8kc_keep_index "$C/uastc" "$K/uastc-cold/cache"
	run_capture_g8ku "$K/uastc-warm/capture" GRC_TEXTURE_CACHE_DIR="$C/uastc"
	g8kc_keep_index "$C/uastc" "$K/uastc-warm/cache"

	# uastc-prepare / uastc-prepared (G8kf): the same fixture's step-0 images saved as Image .res
	# files (an unarmed dump run), fed to scripts/prepare-textures.sh --list on an empty directory
	# (its /9 basis-uastc sink and end-of-stream drain), then one session on that directory: it must
	# run zero UASTC encodes and serve every variant the cold session built.
	echo "run-gate8: g8kc uastc-prepare (the fixture's images through prepare-textures.sh) / uastc-prepared"
	mkdir -p "$K/uastc-prepare/res"
	LEG_ENV=(RS_FIXTURE_DUMP_RES_DIR="$K/uastc-prepare/res")
	run_headless "$K/uastc-prepare/dump" none -- "$BINARY" --headless --path "$G8KU_FIXTURE_DIR"
	find "$K/uastc-prepare/res" -maxdepth 1 -name '*.res' | LC_ALL=C sort >"$K/uastc-prepare/list.txt"
	LEG_ENV=()
	run_headless "$K/uastc-prepare" none -- "$SCRIPT_DIR/prepare-textures.sh" --cache "$C/uastc-prep" \
		--list "$K/uastc-prepare/list.txt" --out "$K/uastc-prepare/out" --binary "$BINARY" \
		--extension "$EXTENSION" --calibration "$CALIBRATION"
	g8kc_keep_index "$C/uastc-prep" "$K/uastc-prepare/cache"
	run_capture_g8ku "$K/uastc-prepared/capture" GRC_TEXTURE_CACHE_DIR="$C/uastc-prep"
	g8kc_keep_index "$C/uastc-prep" "$K/uastc-prepared/cache"
	CAPTURE_WITH_PATCH=1

	# adopt-cold / adopt-warm (D9a): a pre-arm VRAM-compressed texture (gate8-adopt's chip_bc), armed
	# late with GRC_ADOPT=arm at /8, goes through the same copy as any hooked texture, so the cache
	# serves its adoption on the second session. (/8: the adopt fixture's own policy, no delivery mode.)
	if [ ! -f "$OUT/g8a/import/fixture/exit-code.txt" ]; then
		run_import_g8a
	fi
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8
	echo "run-gate8: g8kc adopt-cold / adopt-warm (late adoption through the cache)"
	CAPTURE_WITH_PATCH=0
	run_capture_g8a "$K/adopt-cold/capture" late "${G8A_ENV[@]}" GRC_ADOPT=arm GRC_TEXTURE_CACHE_DIR="$C/adopt"
	run_capture_g8a "$K/adopt-warm/capture" late "${G8A_ENV[@]}" GRC_ADOPT=arm GRC_TEXTURE_CACHE_DIR="$C/adopt"
	CAPTURE_WITH_PATCH=1

	rm -rf "$G8KC_CACHE_ROOT"
	G8KC_CACHE_ROOT=""
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8
}

# ------------------------------------------------------------------------------------- g8l
# G8g: one live leg per gate 8 fixture at render-stream/8,
# the host's file sink beside it, the same receiver replaying that sink, and D14's reverse-proxy
# leg. Every leg lives under g8l/<fixture>/ (host/, receiver/, replay/; proxy/ adds proxy/):
#   tex    gate8-tex's main scene under g8t's decode policy (GRC_TEXTURE_DECODE=engine)
#   float  gate8-tex's float scene under g8f's policy (every float format permitted)
#   adopt  gate8-adopt armed late at K (GRC_ADOPT=arm, skip, decode: G8a and G8r's lazy resources)
#   size   gate8-size armed late at K with presentation:640x360 (G8h)
#   mat    gate8-mat armed late at K (G8m's materials and shaders)
#   proxy  tex again, its receiver connected through scripts/lib/reverse-proxy.ts (an HTTP/1.1
#          reverse proxy forwarding the upgrade and every GET): D14 without a wire change
#   basis  G8kb: gate8-basis at render-stream/9 under g8ku's basis-uastc policy (no wait knob: the
#          lazy uastc variants publish when their encodes finish), the receiver and its replay at
#          RS_RECEIVER_PROTOCOL=9 with RS_RECEIVER_VARIANT_POLICY=upgrade, so the live /9 hello
#          states uastc and the variants are fetched and transcoded over HTTP (texture-delivery-
#          design.md Q3, Q6); its tap and sink are .rs9.
# A host is the fixture headless at --max-fps 60 with its /8 file sink and store, a live listener
# on 127.0.0.1:0 (lib/legs.sh moves it to GATE7_HOST_PORT for a browser), and
# GRC_LIVE_AWAIT_HELLO_MS (its timeline waits at the first armed frame for the receiver's hello, so
# a slow browser misses nothing). It lingers to G8L_QUIT_FRAME so every payload GET is served
# before it ends, and (LF2) holds that quit frame until its receiver applied it
# (GRC_LIVE_HOLD_WINDOWS=q-q): the hub sends no final
# state at finish, so without the hold a leg ended on 299 or 300 by whether credit came back in the
# last tick, and g8l-lan-served / g8l-wss-served compared two such coin flips with tex's (about 3
# runs in 5 failed on hosted runners). No g8l receiver is a sabotage that never acks, so every host
# takes the hold. The live receiver is rendered at 640x360, speaks render-stream/8
# (RS_RECEIVER_PROTOCOL=8: a gate 8 policy host offers only .8) and shoots its final state after the
# end record (RS_RECEIVER_SHOT_FINAL=1); the replay is run_rendered_receiver on the host's own
# recording (its checkpoints). Correctness legs: the checks judge states and the final
# image, never cadence, so they hold no timing group natively.
G8L_FIXTURES=(tex float adopt size mat proxy basis)
# Every fixture's default quit is below 60 (tex/float S+N+11, adopt K+38, size K+26, mat K+24);
# at 60 fps the linger is about 4 s.
G8L_QUIT_FRAME=300
G8L_AWAIT_HELLO_MS=60000
# CAR2: the lan leg's overrides of the host's listen address and environment, and of the address
# and environment its receiver connects with (all empty for every other leg).
G8L_LISTEN=""
G8L_HOST_EXTRA_ENV=()
G8L_RECEIVER_HOST=""
G8L_RECEIVER_EXTRA_ENV=()

# g8l_spec <fixture>: G8L_PROJECT, G8L_SCENE (empty: the project's main scene) and G8L_ENV (the
# host's policy and fixture words) for one fixture, from its file group's own captures.
g8l_spec() {
	G8L_SCENE=""
	G8L_VERSION=8
	G8L_RECEIVER_ENV=()
	case "$1" in
	tex | proxy)
		G8L_PROJECT="$FIXTURE_DIR"
		G8L_ENV=("${G8T_DECODE_ENV[@]}")
		;;
	float)
		G8L_PROJECT="$FIXTURE_DIR"
		G8L_SCENE="$G8F_SCENE"
		G8L_ENV=("${G8F_ENV[@]}")
		;;
	adopt)
		G8L_PROJECT="$G8A_FIXTURE_DIR"
		G8L_ENV=("${G8A_ENV[@]}" GRC_ADOPT=arm RS_FIXTURE_ARM=late RS_FIXTURE_ARM_FRAME="$G8A_ARM_FRAME")
		;;
	size)
		G8L_PROJECT="$G8H_FIXTURE_DIR"
		G8L_ENV=("${G8H_ENV[@]}" GRC_ADOPT=arm RS_FIXTURE_ARM=late RS_FIXTURE_ARM_FRAME="$G8H_ARM_FRAME")
		;;
	mat)
		G8L_PROJECT="$G8M_FIXTURE_DIR"
		G8L_ENV=("${G8M_ENV[@]}" GRC_ADOPT=arm RS_FIXTURE_ARM=late RS_FIXTURE_ARM_FRAME="$G8M_ARM_FRAME")
		;;
	basis)
		G8L_PROJECT="$G8KU_FIXTURE_DIR"
		G8L_ENV=("${G8KU_ENV[@]}")
		G8L_VERSION=9
		G8L_RECEIVER_ENV=(RS_RECEIVER_VARIANT_POLICY=upgrade RS_RECEIVER_TRANSCODE_LOG=1)
		;;
	vp)
		# VS4 (g8vl): the viewport-scene fixture, armed at birth, served live at /16.
		G8L_PROJECT="$G8VP_FIXTURE_DIR"
		G8L_SCENE="res://born.tscn"
		G8L_ENV=("${G8VP_BORN_ENV[@]}")
		G8L_VERSION=16
		;;
	vp-late)
		# VS5 (g8vl late): the same fixture loaded into standby (GRC_MODE=standby after the host's
		# GRC_MODE=arm: the later word wins) and armed through RenderStreamCapture.arm() at frame K.
		G8L_PROJECT="$G8VP_FIXTURE_DIR"
		G8L_ENV=("${G8VP_LATE_ENV[@]}")
		G8L_VERSION=16
		;;
	esac
}

# start_g8l_host <dir> <fixture>: the fixture's live host in the background (header above); sets
# LIVE_HOST_PID and LIVE_PORT ("" when the host is not listening).
start_g8l_host() {
	local dir="$1"
	g8l_host_env "$dir" "$2"
	local -a argv=("$BINARY" --headless --max-fps 60 --path "$G8L_PROJECT")
	[ -n "$G8L_SCENE" ] && argv+=("$G8L_SCENE")
	start_headless_bg "$dir" -- "${argv[@]}"
	LIVE_HOST_PID="$BG_PID"
	g8l_await_listening "$dir"
}

# g8l_host_env <dir> <fixture>: g8l_spec, the host's directories and its LEG_ENV (header above).
g8l_host_env() {
	local dir="$1"
	g8l_spec "$2"
	mkdir -p "$dir/evidence" "$dir/tap"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/recording.rs$G8L_VERSION"
		GRC_RESOURCE_STORE_DIR="$dir/store" GRC_LIVE_LISTEN="${G8L_LISTEN:-127.0.0.1:0}" GRC_LIVE_TAP_DIR="$dir/tap"
		GRC_LIVE_AWAIT_HELLO_MS="$G8L_AWAIT_HELLO_MS" GRC_LIVE_HOLD_WINDOWS="$G8L_QUIT_FRAME-$G8L_QUIT_FRAME"
		RS_FIXTURE_QUIT_FRAME="$G8L_QUIT_FRAME" RS_FIXTURE_STEP_LOG="$dir/steps.jsonl" "${G8L_ENV[@]}"
		${G8L_HOST_EXTRA_ENV[@]+"${G8L_HOST_EXTRA_ENV[@]}"}
	)
}

# g8l_await_listening <dir>: waits (up to 30 s) for the host at <dir> (LIVE_HOST_PID) to write
# evidence/live.json, and sets LIVE_PORT ("" when it is not listening).
g8l_await_listening() {
	local dir="$1" waited=0
	LIVE_PORT=""
	while [ "$waited" -lt 600 ] && [ ! -s "$dir/evidence/live.json" ] && [ -n "$LIVE_HOST_PID" ] &&
		kill -0 "$LIVE_HOST_PID" 2>/dev/null; do
		sleep 0.05
		waited=$((waited + 1))
	done
	if grep -q '"status": "listening"' "$dir/evidence/live.json" 2>/dev/null; then
		LIVE_PORT="$(sed -n 's/^ *"port": \([0-9][0-9]*\),*$/\1/p' "$dir/evidence/live.json")"
	fi
	echo "run-gate8: ${dir#"$OUT"/} listening on port ${LIVE_PORT:-<none>}"
}

# g8l_receiver <leg dir> <port>: the live receiver on 127.0.0.1:<port> (the host's, or the proxy's).
g8l_receiver() {
	local dir="$1/receiver" port="$2"
	mkdir -p "$dir"
	if [ -z "$port" ]; then
		echo "the live host (or its proxy) is not listening (see $1/host/evidence/live.json)" >"$dir/skipped.txt"
		echo "run-gate8: ${dir#"$OUT"/} skipped: nothing is listening" >&2
		return 0
	fi
	LEG_ENV=(
		RS_RECEIVER_MODE=live RS_RECEIVER_URL="ws://${G8L_RECEIVER_HOST:-127.0.0.1}:$port/render-stream"
		RS_RECEIVER_PROTOCOL="$G8L_VERSION" "${G8L_RECEIVER_ENV[@]}"
		${G8L_RECEIVER_EXTRA_ENV[@]+"${G8L_RECEIVER_EXTRA_ENV[@]}"}
		RS_RECEIVER_OUT="$dir/applied.json" RS_RECEIVER_CACHE_DIR="$dir/cache" RS_RECEIVER_SHOT_FINAL=1
	)
	# G8z (manifest-matches-hello): RS_G8_MANIFEST_HELLO=1 sends protocol/features/render-stream-8/
	# native.json's sha256 in the hello, which the host's live-summary.json records.
	if [ "${RS_G8_MANIFEST_HELLO:-0}" = 1 ]; then
		local mf="$EXPERIMENT_DIR/protocol/features/render-stream-8/native.json"
		# VS4: a /16 leg is a GSW leg and sends render-stream-16's gsw-canvas manifest.
		[ "$G8L_VERSION" != 16 ] || mf="$EXPERIMENT_DIR/protocol/features/render-stream-16/gsw-canvas.json"
		[ -f "$mf" ] || { echo "run-gate8: RS_G8_MANIFEST_HELLO=1: $mf missing" >&2; exit 2; }
		LEG_ENV+=(RS_RECEIVER_MANIFEST_SHA256="$(sha256sum "$mf" | cut -d' ' -f1)")
	fi
	RENDERED_EXTRA_ARGS=(--max-fps 60)
	run_rendered "$dir" "$RECEIVER_DIR"
}

# start_g8l_proxy <dir> <target port>: scripts/lib/reverse-proxy.ts in front of the host; sets
# PROXY_PID and PROXY_PORT ("" when it did not bind).
start_g8l_proxy() {
	local dir="$1" target="$2" waited=0
	mkdir -p "$dir"
	PROXY_PID=""
	PROXY_PORT=""
	[ -n "$target" ] || return 0
	(cd "$REPO_ROOT" && exec mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/lib/reverse-proxy.ts" \
		--target-port "$target" --log "$dir/requests.jsonl" --stats-out "$dir/stats.json") \
		>"$dir/stdout.log" 2>"$dir/stderr.log" &
	local wrapper=$!
	while [ "$waited" -lt 600 ] && ! grep -q listening_port "$dir/stdout.log" 2>/dev/null && kill -0 "$wrapper" 2>/dev/null; do
		sleep 0.05
		waited=$((waited + 1))
	done
	PROXY_PORT="$(sed -n 's/^{"listening_port":\([0-9][0-9]*\),.*$/\1/p' "$dir/stdout.log" | head -1)"
	PROXY_PID="$(sed -n 's/^.*"pid":\([0-9][0-9]*\)}.*$/\1/p' "$dir/stdout.log" | head -1)"
	printf '{"target_port": %s, "listen_port": %s}\n' "$target" "${PROXY_PORT:-null}" >"$dir/ports.json"
	echo "run-gate8: ${dir#"$OUT"/} reverse proxy on ${PROXY_PORT:-<none>} -> $target"
}

stop_g8l_proxy() {
	[ -n "${PROXY_PID:-}" ] || return 0
	kill "$PROXY_PID" 2>/dev/null || true
	local i
	for i in $(seq 1 100); do
		kill -0 "$PROXY_PID" 2>/dev/null || break
		sleep 0.05
	done
	PROXY_PID=""
}

run_g8l() {
	# G8L_ONLY=ext,api,trk,inject (a local iteration knob, not a tier): only those native headless legs,
	# none of the rendered fixtures and no gamescope.
	if [ -n "${G8L_ONLY:-}" ]; then
		case ",$G8L_ONLY," in *,ext,*) run_g8l_ext ;; esac
		case ",$G8L_ONLY," in
		*,api,*)
			run_g8l_api
			;;
		esac
		case ",$G8L_ONLY," in *,trk,*) run_g8l_trk ;; esac
		case ",$G8L_ONLY," in *,inject,*) run_g8l_inject ;; esac
		return 0
	fi
	# Each fixture's editor import, once per out dir (its file group's, when that ran first).
	[ -f "$OUT/import/fixture/exit-code.txt" ] || run_import_g8t
	[ -f "$OUT/g8a/import/fixture/exit-code.txt" ] || run_import_g8a
	[ -f "$OUT/g8h/import/fixture/exit-code.txt" ] || run_import_g8h
	[ -f "$OUT/g8m/import/fixture/exit-code.txt" ] || run_import_g8m
	[ -f "$OUT/g8ku/import/fixture/exit-code.txt" ] || run_import_g8ku
	echo "run-gate8: bringing up private gamescope for g8l's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8l"
	local f leg via
	for f in "${G8L_FIXTURES[@]}"; do
		leg="$OUT/g8l/$f"
		via=""
		[ "$f" = proxy ] && via=" through the reverse proxy"
		echo "run-gate8: g8l $f (live host at /8, receiver over render-stream.8$via)"
		start_g8l_host "$leg/host" "$f"
		if [ "$f" = proxy ]; then
			start_g8l_proxy "$leg/proxy" "$LIVE_PORT"
			g8l_receiver "$leg" "$PROXY_PORT"
		else
			g8l_receiver "$leg" "$LIVE_PORT"
		fi
		finish_bg "$leg/host" "$LIVE_HOST_PID" "$HEADLESS_TIMEOUT_S"
		LIVE_HOST_PID=""
		[ "$f" = proxy ] && stop_g8l_proxy
		echo "run-gate8: g8l $f replay (the host's /$G8L_VERSION file sink, the same receiver)"
		local recording_name="$RECORDING_NAME"
		RECORDING_NAME="recording.rs$G8L_VERSION"
		RECEIVER_EXTRA_ENV=("${G8L_RECEIVER_ENV[@]}")
		# G8kb: basis's variants attach whenever their encodes finish, after its step checkpoints;
		# its replay also shoots the sink's last transaction (seq = frame, from 1), the state the
		# live receiver's final shot shows.
		if [ "$f" = basis ]; then
			RECEIVER_EXTRA_SHOTS="$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["stream"]["transactions"])' \
				"$leg/host/evidence/result.json" 2>/dev/null || true)"
		fi
		run_rendered_receiver "$leg/host" "$leg/replay"
		RECORDING_NAME="$recording_name"
	done
	run_g8l_lan
	run_g8l_ext
	run_g8l_api
	run_g8l_trk
	run_g8l_inject
	run_g8l_wss
	gs_teardown "$OUT/gamescope-g8l"
	GS_RUN_DIR=""
}

# CAR2: tex once more, served on the LAN. The host binds
# 0.0.0.0 under GRC_LIVE_EXPOSE=lan with GRC_LIVE_AUTH=token and an Origin allow-list; its receiver
# connects through this machine's non-loopback address with the token. No wss: F6 allows plain ws
# on the LAN, recorded as `tls: none` in live-carriers.json (never in live.json, whose
# render-stream-live/1 shape and loopback assertion by g1c stay as they are). A machine with no
# non-loopback IPv4 address leaves g8l/lan/unavailable.txt, typed `unavailable` for the checker.
g8l_lan_address() {
	python3 - <<'PY'
import socket
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
try:
    s.connect(("192.0.2.1", 9))  # no packet is sent: this only picks the source address
    a = s.getsockname()[0]
    if not a.startswith("127.") and a != "0.0.0.0":
        print(a)
except OSError:
    pass
PY
}

run_g8l_lan() {
	local leg="$OUT/g8l/lan" ip
	ip="$(g8l_lan_address)"
	if [ -z "$ip" ]; then
		mkdir -p "$leg"
		echo "unavailable: this machine has no non-loopback IPv4 address" >"$leg/unavailable.txt"
		echo "run-gate8: g8l lan unavailable: no non-loopback IPv4 address"
		return 0
	fi
	echo "run-gate8: g8l lan (host on 0.0.0.0, receiver through $ip, token and origins required)"
	mkdir -p "$leg"
	printf '%s\n' "$ip" >"$leg/lan-address.txt"
	G8L_LISTEN="0.0.0.0:0"
	G8L_HOST_EXTRA_ENV=(GRC_LIVE_EXPOSE=lan GRC_LIVE_AUTH=token "GRC_LIVE_ALLOWED_ORIGINS=http://$ip:8080")
	start_g8l_host "$leg/host" tex
	G8L_RECEIVER_HOST="$ip"
	G8L_RECEIVER_EXTRA_ENV=(RS_RECEIVER_ALLOW_LAN=1 RS_RECEIVER_TOKEN_FILE="$leg/host/evidence/live-token")
	g8l_receiver "$leg" "$LIVE_PORT"
	finish_bg "$leg/host" "$LIVE_HOST_PID" "$HEADLESS_TIMEOUT_S"
	LIVE_HOST_PID=""
	G8L_LISTEN=""
	G8L_HOST_EXTRA_ENV=()
	G8L_RECEIVER_HOST=""
	G8L_RECEIVER_EXTRA_ENV=()
}

# CAR6: fixtures/carrier-ext registers a GDScript carrier
# through the capture's RenderStreamCarrier class (GRC_LIVE_CARRIERS=ws,gdpeer) and carries one
# live session over it: its peer opens connection 1, keeps the bytes the hub sends and writes
# peer/peer.json and peer/received.bin, which the checker compares with the hub's tap of that
# connection. `ext/host` is the honest leg; `ext/sabotage-drop-one` has the peer drop its second
# binary message (RS_CARRIER_PEER_SABOTAGE), which the byte comparison must catch (a sabotage leg:
# RS_SABOTAGE_TIER=skip skips it). Headless only, no receiver and no gamescope. Native only: a
G8L_EXT_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/carrier-ext"

run_g8l_ext_leg() {
	local dir="$1"
	shift
	mkdir -p "$dir/evidence" "$dir/tap" "$dir/peer"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_VERSION=8 GRC_LIVE_LISTEN=127.0.0.1:0
		GRC_LIVE_TAP_DIR="$dir/tap" GRC_LIVE_CARRIERS=ws,gdpeer GRC_ARM_DEFER_FRAMES=2
		GRC_DISARM_AFTER_FRAMES=60 RS_FIXTURE_QUIT_FRAME=300 RS_CARRIER_PEER_OUT="$dir/peer" "$@"
	)
	run_headless "$dir" none -- "$BINARY" --headless --max-fps 60 --path "$G8L_EXT_FIXTURE_DIR"
}

run_g8l_ext() {
	local leg="$OUT/g8l/ext"
	echo "run-gate8: g8l ext (fixture import)"
	LEG_ENV=()
	run_headless "$leg/import/fixture" none -- mise exec -- godot --headless --path "$G8L_EXT_FIXTURE_DIR" --import
	if [ "$(cat "$leg/import/fixture/exit-code.txt")" != "0" ]; then
		echo "run-gate8: g8l ext import failed, see $leg/import/fixture/stdout.log" >&2
		exit 1
	fi
	echo "run-gate8: g8l ext (a GDScript carrier gdpeer beside ws)"
	run_g8l_ext_leg "$leg/host"
	echo "run-gate8: g8l ext sabotage-drop-one (the peer drops its second binary message)"
	run_g8l_ext_leg "$leg/sabotage-drop-one" RS_CARRIER_PEER_SABOTAGE=drop-one
}

# Singleton API: native headless, real-time driver. No receiver extension is needed.
G8L_API_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/live-swap"
run_g8l_api_leg() {
	local dir="$1"
	shift
	mkdir -p "$dir/evidence" "$dir/tap" "$dir/driver"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=standby
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_VERSION=8 GRC_LIVE_LISTEN=127.0.0.1:0
		GRC_LIVE_TAP_DIR="$dir/tap" GRC_LIVE_CARRIERS=ws,gdswap
		GRC_LIVE_HELLO_TIMEOUT_MS=500 GRC_TEXTURE_WORKERS=2 GRC_TEXTURE_WORKER_DELAY_MS=250
		RS_SWAP_OUT="$dir/driver" RS_FIXTURE_QUIT_FRAME=1500 "$@"
	)
	run_headless "$dir" none -- "$BINARY" --headless --max-fps 60 --path "$G8L_API_FIXTURE_DIR"
}

run_g8l_api() {
	local leg="$OUT/g8l/api" port waited=0

	LEG_ENV=()
	run_headless "$leg/import/fixture" none -- mise exec -- godot --headless --path "$G8L_API_FIXTURE_DIR" --import
	if [ "$(cat "$leg/import/fixture/exit-code.txt")" != "0" ]; then
		echo "run-gate8: g8l api import failed, see $leg/import/fixture/stdout.log" >&2
		exit 1
	fi
	if [ -z "${G8L_API_ONLY:-}" ] || [ "${G8L_API_ONLY:-}" = admission ]; then
		run_g8l_api_leg "$leg/rearm-admission-standby" RS_SWAP_ADMISSION=standby GRC_ADOPT=arm \
			GRC_LIVE_CARRIERS=ws GRC_TEST_INFLIGHT_SITE=admission GRC_TEST_INFLIGHT_DELAY_MS=10000
		run_g8l_api_leg "$leg/rearm-admission-counted" RS_SWAP_ADMISSION=counted GRC_ADOPT=arm \
			GRC_LIVE_CARRIERS=ws GRC_TEST_INFLIGHT_SITE=admission GRC_TEST_INFLIGHT_DELAY_MS=10000
		run_g8l_api_leg "$leg/sabotage-standby-view-off" RS_SWAP_ADMISSION=standby GRC_ADOPT=arm \
			GRC_LIVE_CARRIERS=ws GRC_TEST_INFLIGHT_SITE=admission GRC_TEST_INFLIGHT_DELAY_MS=10000 \
			GRC_REARM_FAULT=standby-view-off
		run_g8l_api_leg "$leg/sabotage-hot-view-off" RS_SWAP_ADMISSION=standby GRC_ADOPT=arm \
			GRC_LIVE_CARRIERS=ws GRC_TEST_INFLIGHT_SITE=admission GRC_TEST_INFLIGHT_DELAY_MS=10000 \
			GRC_REARM_FAULT=hot-view-off
		[ "${G8L_API_ONLY:-}" != admission ] || return 0
	fi
	if [ "${G8L_API_ONLY:-}" = skip-inflight-wait ]; then
		run_g8l_api_leg "$leg/sabotage-skip-inflight-wait" RS_SWAP_LOADER_THREAD=1 GRC_TEST_INFLIGHT_DELAY_MS=4000 \
			GRC_REARM_FAULT=skip-inflight-wait
		return 0
	fi
	if [ "${G8L_API_ONLY:-}" = rearm-quit-pending ]; then
		local attempt
		for attempt in 1 2 3 4 5; do
			run_g8l_api_leg "$leg/rearm-quit-pending-$attempt" RS_SWAP_EXPECT=quit-pending \
				RS_SWAP_LOADER_THREAD=1 GRC_TEST_INFLIGHT_DELAY_MS=4000
			[ "$(cat "$leg/rearm-quit-pending-$attempt/exit-code.txt")" = 0 ] || return 1
		done
		return 0
	fi
	if [ "${G8L_API_ONLY:-}" = evidence-dir ]; then
		run_g8l_api_leg "$leg/evidence-dir" RS_SWAP_EXPECT=evidence-dir
		return 0
	fi
	if [ "${G8L_API_ONLY:-}" = arm-failed-inject ]; then
		mkdir -p "$leg/arm-failed-inject"
		python3 -u -c 'import socket, time; s=socket.socket(); s.bind(("127.0.0.1",0)); s.listen(); print(s.getsockname()[1], flush=True); time.sleep(120)' \
			>"$leg/arm-failed-inject/held-port.txt" &
		G8L_API_PORT_PID=$!
		while [ ! -s "$leg/arm-failed-inject/held-port.txt" ] && kill -0 "$G8L_API_PORT_PID" 2>/dev/null && [ "$waited" -lt 100 ]; do
			sleep 0.05
			waited=$((waited + 1))
		done
		port="$(cat "$leg/arm-failed-inject/held-port.txt")"
		[[ "$port" =~ ^[0-9]+$ ]] || return 1
		run_g8l_api_leg "$leg/arm-failed-inject" RS_SWAP_EXPECT=arm-failed \
			"GRC_LIVE_LISTEN=127.0.0.1:$port" GRC_LIVE_CARRIERS=ws \
			GRC_LIVE_TRACKS=input GRC_LIVE_TRACK_INPUT_INJECT=reference
		kill "$G8L_API_PORT_PID" 2>/dev/null || true
		wait "$G8L_API_PORT_PID" 2>/dev/null || true
		G8L_API_PORT_PID=""
		return 0
	fi
	run_g8l_api_leg "$leg/rearm-quit-pending" RS_SWAP_EXPECT=quit-pending \
		RS_SWAP_LOADER_THREAD=1 GRC_TEST_INFLIGHT_DELAY_MS=4000
	echo "run-gate8: g8l api host (scheduled singleton arm and disarm, twice)"
	run_g8l_api_leg "$leg/host"
	run_g8l_api_leg "$leg/evidence-dir" RS_SWAP_EXPECT=evidence-dir
	# Keep the socket owned until the failure leg ends: choosing a free port and closing it races.
	mkdir -p "$leg/arm-failed"
	python3 -u -c 'import socket, time; s=socket.socket(); s.bind(("127.0.0.1",0)); s.listen(); print(s.getsockname()[1], flush=True); time.sleep(120)' \
		>"$leg/arm-failed/held-port.txt" 2>"$leg/arm-failed/held-port.log" &
	G8L_API_PORT_PID=$!
	while [ ! -s "$leg/arm-failed/held-port.txt" ] && kill -0 "$G8L_API_PORT_PID" 2>/dev/null && [ "$waited" -lt 100 ]; do
		sleep 0.05
		waited=$((waited + 1))
	done
	port="$(cat "$leg/arm-failed/held-port.txt")"
	if ! [[ "$port" =~ ^[0-9]+$ ]]; then
		echo "run-gate8: g8l api could not hold a port" >&2
		exit 1
	fi
	echo "run-gate8: g8l api arm-failed (listener port already bound)"
	run_g8l_api_leg "$leg/arm-failed" RS_SWAP_EXPECT=arm-failed "GRC_LIVE_LISTEN=127.0.0.1:$port"
	echo "run-gate8: g8l api arm-failed-ws (ws-only listener port already bound)"
	run_g8l_api_leg "$leg/arm-failed-ws" RS_SWAP_EXPECT=arm-failed "GRC_LIVE_LISTEN=127.0.0.1:$port" GRC_LIVE_CARRIERS=ws \
		GRC_LIVE_TRACKS=input GRC_LIVE_TRACK_INPUT_INJECT=reference
	kill "$G8L_API_PORT_PID" 2>/dev/null || true
	wait "$G8L_API_PORT_PID" 2>/dev/null || true
	G8L_API_PORT_PID=""
	echo "run-gate8: g8l api sabotage-api-early-armed"
	run_g8l_api_leg "$leg/sabotage-api-early-armed" GRC_API_FAULT=api-early-armed
	echo "run-gate8: g8l api sabotage-disarm-joins-on-main"
	run_g8l_api_leg "$leg/sabotage-disarm-joins-on-main" GRC_API_FAULT=disarm-joins-on-main
	# LS3: the same two-round lifecycle under a loader thread that creates textures across both
	# disarms. Every create is held in flight for 4 s, longer than an arm lasts, so the write that
	# began after each `armed` is still pending when the disarm releases the mirror. Then the two
	# re-arm faults: the release not waiting for that write, and the root min_size not restored.
	echo "run-gate8: g8l api rearm-inflight (loader thread, creates held in flight)"
	run_g8l_api_leg "$leg/rearm-inflight" RS_SWAP_LOADER_THREAD=1 GRC_TEST_INFLIGHT_DELAY_MS=4000
	echo "run-gate8: g8l api rearm-materialize (off-main enabled check held before knows)"
	run_g8l_api_leg "$leg/rearm-materialize" RS_SWAP_LOADER_THREAD=1 RS_SWAP_LOADER_MATERIALIZE=1 \
		GRC_ADOPT=arm RS_SWAP_LOADER_MAX_PER_ARM=1 RS_SWAP_LOADER_INTERVAL_MS=100 \
		GRC_TEST_INFLIGHT_DELAY_MS=4000 GRC_TEST_INFLIGHT_SITE=materialize
	echo "run-gate8: g8l api sabotage-skip-inflight-wait"
	run_g8l_api_leg "$leg/sabotage-skip-inflight-wait" RS_SWAP_LOADER_THREAD=1 GRC_TEST_INFLIGHT_DELAY_MS=4000 \
		GRC_REARM_FAULT=skip-inflight-wait
	echo "run-gate8: g8l api sabotage-skip-root-restore"
	run_g8l_api_leg "$leg/sabotage-skip-root-restore" GRC_REARM_FAULT=skip-root-restore
}

# TRK2: fixtures/track-input binds the `input` track kind
# through the capture's RenderStreamTrack class (GRC_LIVE_TRACKS=input) and wires it to the
# gsw-input/1 reference injector. scripts/lib/track-input-client.ts (a raw-socket track client)
# runs four phases against the live listener while the host runs: delivered (a key and a left
# click reach Input and the test Control), release-on-kill (a socket destroyed mid-hold), release-
# on-idle (a client that goes silent: track-idle after 3 x keepalive) and no-receiver (the fixture
# unbinds: 1013). It writes client.json; the fixture writes events.jsonl; the checker judges both
# (g8l-trk-*). Four sabotage legs, each caught by one check: the capture's track-no-release
# (release-on-kill) and the fixture's drop-messages (delivered), keep-held (release-on-idle) and
# stay-bound (no-receiver), RS_TRACK_INPUT_SABOTAGE. TRK5 adds g8l/trk/caps: the same phases with
# GRC_LIVE_TRACK_CAPS=hmac, the client minting a capability from live-track-cap-key (g8l-trk-caps:
# the receiver's info carries its subject). Headless, no receiver, real time (the idle
# phase is wall-clock; no fast frames). Native only, as the ext legs.
G8L_TRK_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/track-input"
G8L_TRK_KEEPALIVE_MS=250
G8L_TRK_SABOTAGES=(no-release drop-messages keep-held stay-bound)

# run_g8l_trk_leg <dir> [env word...]: the fixture's live host in the background and the track
# client against it; the host quits when the client writes control/quit (frame 3600 at the latest).
run_g8l_trk_leg() {
	local dir="$1" waited=0 port=""
	shift
	mkdir -p "$dir/evidence" "$dir/tap" "$dir/control"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_VERSION=8 GRC_LIVE_LISTEN=127.0.0.1:0
		GRC_LIVE_TAP_DIR="$dir/tap" GRC_LIVE_TRACKS=input GRC_LIVE_TRACK_KEEPALIVE_MS="$G8L_TRK_KEEPALIVE_MS"
		GRC_ARM_DEFER_FRAMES=2 RS_FIXTURE_QUIT_FRAME=3600 RS_TRACK_INPUT_LOG="$dir/events.jsonl"
		RS_TRACK_INPUT_CONTROL="$dir/control" "$@"
	)
	start_headless_bg "$dir" -- "$BINARY" --headless --max-fps 60 --path "${G8L_TRK_LEG_FIXTURE:-$G8L_TRK_FIXTURE_DIR}"
	[ -n "$BG_PID" ] || return 0 # skipped by tier
	while [ "$waited" -lt 600 ] && [ ! -s "$dir/evidence/live.json" ] && kill -0 "$BG_PID" 2>/dev/null; do
		sleep 0.05
		waited=$((waited + 1))
	done
	if grep -q '"status": "listening"' "$dir/evidence/live.json" 2>/dev/null; then
		port="$(sed -n 's/^ *"port": \([0-9][0-9]*\),*$/\1/p' "$dir/evidence/live.json")"
	fi
	local cred=()
	if [ -s "$dir/evidence/live-track-cap-key" ]; then
		cred=(--cap-key-file "$dir/evidence/live-track-cap-key" --cap-subject g8l-trk-viewer) # TRK5
	elif [ -s "$dir/evidence/live-track-input-token" ]; then
		cred=(--credential-file "$dir/evidence/live-track-input-token")
	fi
	if [ -n "$port" ] && [ "${#cred[@]}" -gt 0 ]; then
		(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/lib/track-input-client.ts" \
			--port "$port" "${cred[@]}" --events "$dir/events.jsonl" \
			--control "$dir/control" --out "$dir/client.json" --keepalive-ms "$G8L_TRK_KEEPALIVE_MS") \
			>"$dir/client.log" 2>&1 || echo "run-gate8: ${dir#"$OUT"/} track client failed, see client.log" >&2
	else
		echo "run-gate8: ${dir#"$OUT"/} is not listening with a track credential" >&2
	fi
	: >"$dir/control/quit"
	finish_bg "$dir" "$BG_PID" "$HEADLESS_TIMEOUT_S"
}

run_g8l_trk() {
	local leg="$OUT/g8l/trk" s
	echo "run-gate8: g8l trk (fixture import)"
	LEG_ENV=()
	run_headless "$leg/import/fixture" none -- mise exec -- godot --headless --path "$G8L_TRK_FIXTURE_DIR" --import
	if [ "$(cat "$leg/import/fixture/exit-code.txt")" != "0" ]; then
		echo "run-gate8: g8l trk import failed, see $leg/import/fixture/stdout.log" >&2
		exit 1
	fi
	echo "run-gate8: g8l trk (a RenderStreamTrack receiver and the gsw-input injector, four client phases)"
	run_g8l_trk_leg "$leg/host"
	echo "run-gate8: g8l trk caps (TRK5: GRC_LIVE_TRACK_CAPS=hmac, a minted per-viewer capability)"
	run_g8l_trk_leg "$leg/caps" GRC_LIVE_TRACK_CAPS=hmac
	for s in "${G8L_TRK_SABOTAGES[@]}"; do
		echo "run-gate8: g8l trk sabotage-$s"
		if [ "$s" = no-release ]; then
			run_g8l_trk_leg "$leg/sabotage-$s" GRC_SABOTAGE=track-no-release
		else
			run_g8l_trk_leg "$leg/sabotage-$s" RS_TRACK_INPUT_SABOTAGE="$s"
		fi
	done
}

# TRK6: GRC_LIVE_TRACK_INPUT_INJECT=
# reference makes the capture itself the `input` receiver (an embedded copy of the gsw-input
# reference injector), so a stock project gets input from a track with no script at all.
# fixtures/track-inject is that project (an observer only, no addon, no RenderStreamTrack use);
# fixtures/track-inject-addon is the same project beside the project's own copy of the addon (the
# embedded classes are renamed, so they must load beside the global GswInput* classes). Both run
# under the TRK2 track client (four phases, the unbind phase frees the injector node), judged by
# the g8l-trk-inject-* checks. Legs: host (stock project), addon (project ships the addon), config
# (GRC_LIVE_TRACK_INPUT_CONFIG reaches configure()), addon-strict (HYG2: fixtures/track-inject-addon-strict,
# the addon project with exclude_addons=false: the same four client phases), strict-compile (HYG2: see
# run_g8l_strict_probe) and refuse-* (bad values refuse live as a whole), and three sabotages:
# warnings (HYG2: strict-compile with the embedded script's @warning_ignore_start head stripped),
# no-release (GRC_SABOTAGE=track-inject-no-release: the built-in injector
# ignores closed()) and off (the same fixture without the injector: track-no-receiver). Native
# only, headless, real time, as g8l/trk.
G8L_INJECT_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/track-inject"
G8L_INJECT_ADDON_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/track-inject-addon"
G8L_INJECT_STRICT_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/track-inject-addon-strict"
G8L_INJECT_SABOTAGES=(no-release off)
G8L_INJECT_CONFIG='{"accept_kinds":["key"],"lease_ms":20000}'

# run_g8l_inject_refusal <dir> <expected reason prefix> [env word...]: the capture boots the stock
# fixture with a bad injection setting and must refuse live (live.json), no listener.
run_g8l_inject_refusal() {
	local dir="$1"
	shift
	mkdir -p "$dir/evidence"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_VERSION=8 GRC_LIVE_LISTEN=127.0.0.1:0
		GRC_ARM_DEFER_FRAMES=2 RS_FIXTURE_QUIT_FRAME=60 "$@"
	)
	run_headless "$dir" none -- "$BINARY" --headless --max-fps 60 --path "$G8L_INJECT_FIXTURE_DIR"
}

# run_g8l_strict_probe <dir> [env word...] (HYG2): GDScript warnings exist only in a debug-enabled
# engine, and the release template that the capture arms on has none, so no capture leg can show a
# warning being or not being an error. This leg runs fixtures/track-inject-addon-strict's
# compile_probe.gd under the repo's 4.5.1 editor binary (debug-enabled, warnings live, the
# project's exclude_addons=false and warnings-as-errors in force) against the generated script the
# capture embeds (capture/build/generated, beside the gdextension): the project's own addon must
# compile and the embedded script must compile because of its @warning_ignore_start head.
# RS_PROBE_STRIP_WARNING_HEAD=1 (the sabotage leg) removes the head: reload must fail.
run_g8l_strict_probe() {
	local dir="$1"
	shift
	mkdir -p "$dir"
	LEG_ENV=(RS_PROBE_SCRIPT="$(dirname "$EXTENSION")/generated/rs_track_inject_script.gd" RS_PROBE_OUT="$dir/probe.json" "$@")
	run_headless "$dir" none -- env -C "$REPO_ROOT" mise exec -- godot --headless --path "$G8L_INJECT_STRICT_FIXTURE_DIR" \
		--script res://compile_probe.gd
}

run_g8l_inject() {
	local leg="$OUT/g8l/inject" s fixture
	for fixture in "$G8L_INJECT_FIXTURE_DIR" "$G8L_INJECT_ADDON_FIXTURE_DIR" "$G8L_INJECT_STRICT_FIXTURE_DIR"; do
		echo "run-gate8: g8l inject (fixture import: ${fixture##*/})"
		LEG_ENV=()
		run_headless "$leg/import/${fixture##*/}" none -- mise exec -- godot --headless --path "$fixture" --import
		if [ "$(cat "$leg/import/${fixture##*/}/exit-code.txt")" != "0" ]; then
			echo "run-gate8: g8l inject import failed, see $leg/import/${fixture##*/}/stdout.log" >&2
			exit 1
		fi
	done
	G8L_TRK_LEG_FIXTURE="$G8L_INJECT_FIXTURE_DIR"
	echo "run-gate8: g8l inject (a stock project: no script receiver, four client phases)"
	run_g8l_trk_leg "$leg/host" GRC_LIVE_TRACK_INPUT_INJECT=reference
	echo "run-gate8: g8l inject config (GRC_LIVE_TRACK_INPUT_CONFIG reaches configure())"
	run_g8l_trk_leg "$leg/config" GRC_LIVE_TRACK_INPUT_INJECT=reference GRC_LIVE_TRACK_INPUT_CONFIG="$G8L_INJECT_CONFIG"
	for s in "${G8L_INJECT_SABOTAGES[@]}"; do
		echo "run-gate8: g8l inject sabotage-$s"
		if [ "$s" = no-release ]; then
			run_g8l_trk_leg "$leg/sabotage-$s" GRC_LIVE_TRACK_INPUT_INJECT=reference GRC_SABOTAGE=track-inject-no-release
		else
			run_g8l_trk_leg "$leg/sabotage-$s"
		fi
	done
	echo "run-gate8: g8l inject addon (the project ships the gsw_input addon: global classes beside the embedded copy)"
	G8L_TRK_LEG_FIXTURE="$G8L_INJECT_ADDON_FIXTURE_DIR"
	run_g8l_trk_leg "$leg/addon" GRC_LIVE_TRACK_INPUT_INJECT=reference
	echo "run-gate8: g8l inject addon-strict (HYG2: warnings are errors for addons too, exclude_addons=false)"
	G8L_TRK_LEG_FIXTURE="$G8L_INJECT_STRICT_FIXTURE_DIR"
	run_g8l_trk_leg "$leg/addon-strict" GRC_LIVE_TRACK_INPUT_INJECT=reference
	G8L_TRK_LEG_FIXTURE=""
	echo "run-gate8: g8l inject strict-compile (HYG2: the editor engine, warnings as errors, exclude_addons=false)"
	run_g8l_strict_probe "$leg/strict-compile"
	echo "run-gate8: g8l inject sabotage-warnings (the embedded script without its @warning_ignore_start head)"
	run_g8l_strict_probe "$leg/sabotage-warnings" RS_PROBE_STRIP_WARNING_HEAD=1
	echo "run-gate8: g8l inject refusals (bad values refuse live as a whole)"
	run_g8l_inject_refusal "$leg/refuse-value" GRC_LIVE_TRACKS=input GRC_LIVE_TRACK_INPUT_INJECT=bogus
	run_g8l_inject_refusal "$leg/refuse-no-grant" GRC_LIVE_TRACK_INPUT_INJECT=reference
	run_g8l_inject_refusal "$leg/refuse-config-key" GRC_LIVE_TRACKS=input GRC_LIVE_TRACK_INPUT_INJECT=reference \
		GRC_LIVE_TRACK_INPUT_CONFIG='{"no_such_setting":1}'
	run_g8l_inject_refusal "$leg/refuse-config-json" GRC_LIVE_TRACKS=input GRC_LIVE_TRACK_INPUT_INJECT=reference \
		GRC_LIVE_TRACK_INPUT_CONFIG='[1,2'
	run_g8l_inject_refusal "$leg/refuse-config-alone" GRC_LIVE_TRACKS=input GRC_LIVE_TRACK_INPUT_CONFIG='{}'
	run_g8l_inject_refusal "$leg/refuse-sabotage" GRC_LIVE_TRACKS=input GRC_SABOTAGE=track-inject-no-release
}

# CAR4: tex once more with a certificate pair, so the real
# host's `ws` serves ws+wss on its one port through the net module (entry.cpp loads it for the pair,
# without `wt`). The receiver connects over plain ws from loopback, which D12 still serves (the
# Godot receiver has no wss client of its own here); while the host runs, `openssl s_client`
# checks that the same port speaks TLS 1.3 with that certificate and answers HTTP over it. The
# pair is generated here with the openssl CLI and its key deleted after the leg; nothing is
# committed. Native only. Without openssl the leg leaves g8l/wss/unavailable.txt.
run_g8l_wss() {
	local leg="$OUT/g8l/wss" pki="$OUT/g8l/wss/pki"
	mkdir -p "$pki"
	if ! command -v openssl >/dev/null 2>&1; then
		echo "unavailable: no openssl CLI to make the test certificate" >"$leg/unavailable.txt"
		echo "run-gate8: g8l wss unavailable: no openssl"
		return 0
	fi
	echo "run-gate8: g8l wss (tex with GRC_LIVE_TLS_CERT/KEY; plaintext receiver from loopback; s_client over TLS)"
	if ! bash "$SCRIPT_DIR/build-rs-net.sh" --no-test >"$leg/build-rs-net.log" 2>&1; then
		echo "run-gate8: g8l wss: build-rs-net.sh failed, see $leg/build-rs-net.log" >&2
		exit 1
	fi
	openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -keyout "$pki/key.pem" \
		-out "$pki/cert.pem" -days 2 -subj /CN=localhost -addext "subjectAltName=DNS:localhost,IP:127.0.0.1" \
		>"$pki/openssl.log" 2>&1
	openssl x509 -in "$pki/cert.pem" -outform der | sha256sum | cut -d' ' -f1 >"$leg/cert-sha256.txt"
	G8L_HOST_EXTRA_ENV=(GRC_LIVE_TLS_CERT="$pki/cert.pem" GRC_LIVE_TLS_KEY="$pki/key.pem")
	start_g8l_host "$leg/host" tex
	if [ -n "$LIVE_PORT" ]; then
		printf 'GET /render-stream-wss-probe HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n' |
			timeout 10 openssl s_client -connect "127.0.0.1:$LIVE_PORT" -servername localhost -CAfile "$pki/cert.pem" \
				-verify_return_error -alpn http/1.1 -ign_eof >"$leg/s_client.txt" 2>&1 || true
	fi
	g8l_receiver "$leg" "$LIVE_PORT"
	finish_bg "$leg/host" "$LIVE_HOST_PID" "$HEADLESS_TIMEOUT_S"
	LIVE_HOST_PID=""
	G8L_HOST_EXTRA_ENV=()
	rm -f "$pki/key.pem"
}

# ------------------------------------------------------------------------------------ g8ku
# G8ku: `basis-uastc` at /9 end to end.
G8KU_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate8-basis"
# The fixture's step-1 frame: the `updated` texture's in-place update, and the frame the capture
# legs attach every lazy encode at (GRC_TEXTURE_ENCODE_WAIT_FRAME), so the recordings are exact.
G8KU_WAIT_FRAME=12
G8KU_ENV=(GRC_STREAM_VERSION=9 GRC_TEXTURE_DECODE=engine GRC_TEXTURE_DELIVERY=basis-uastc)

run_import_g8ku() {
	echo "run-gate8: g8ku import (fixture)"
	LEG_ENV=()
	run_headless "$OUT/g8ku/import/fixture" none -- mise exec -- godot --headless --path "$G8KU_FIXTURE_DIR" --import
	if [ "$(cat "$OUT/g8ku/import/fixture/exit-code.txt")" != "0" ]; then
		echo "run-gate8: g8ku import failed, see $OUT/g8ku/import/fixture/stdout.log" >&2
		exit 1
	fi
}

# run_capture_g8ku <dir> <env word...>: a headless /9 basis-uastc capture of the fixture, the lazy
# variants attached at G8KU_WAIT_FRAME.
run_capture_g8ku() {
	local dir="$1"
	shift
	CAPTURE_FIXTURE_DIR="$G8KU_FIXTURE_DIR"
	CAPTURE_EXTRA_ENV=("${G8KU_ENV[@]}" GRC_TEXTURE_ENCODE_WAIT_FRAME="$G8KU_WAIT_FRAME"
		RS_FIXTURE_UPDATE_FRAME="$G8KU_WAIT_FRAME" "$@")
	run_capture "$dir" "" none
}

# run_reference_g8ku <dir> <procedural|oracle> [cpu|blocks]: a rendered fixture run, shots
# step-<k>; oracle: from step 1 the uastc textures are the oracle's CPU decodes (cpu) or its
# transcoded blocks sampled by the GPU (blocks).
run_reference_g8ku() {
	local dir="$1" source="$2" draw="${3:-cpu}"
	mkdir -p "$dir/shots"
	LEG_ENV=(RS_FIXTURE_SHOT_DIR="$dir/shots" RS_FIXTURE_STEP_LOG="$dir/steps.jsonl"
		RS_FIXTURE_SOURCE="$source" RS_FIXTURE_UPDATE_FRAME="$G8KU_WAIT_FRAME")
	[ "$source" = oracle ] && LEG_ENV+=(RS_FIXTURE_KTX2_DIR="$OUT/g8ku/capture/store"
		RS_FIXTURE_ORACLE_OUT="$dir/oracle" RS_FIXTURE_ORACLE_DRAW="$draw")
	run_rendered "$dir" "$G8KU_FIXTURE_DIR"
}

# run_g8ku_live: g8ku/live/{host,receiver} (inside g8ku's gamescope): no wait knob, so the
# variants publish when their encodes finish; the receiver joins at RS_RECEIVER_PROTOCOL=9. While
# it runs, one stored KTX2 is fetched with Accept-Encoding: zstd (live/host/ktx2-get.{headers,body}).
# GRT6: the receiver runs RS_RECEIVER_VARIANT_POLICY=upgrade. Under the default `keep` it takes a uastc
# variant only if the first snapshot naming the texture already lists it, i.e. only if the host's
# encode pool (about 1 s of CPU on 2 workers) beat the receiver's start; a 4-vCPU hosted runner lost
# that race on every run, the dev box won it. `upgrade` takes the variant whenever it lands.
run_g8ku_live() {
	local host="$OUT/g8ku/live/host" receiver="$OUT/g8ku/live/receiver" waited=0 port=""
	mkdir -p "$host/evidence" "$receiver"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$host/evidence" GRC_STREAM_OUT="$host/$RECORDING_NAME"
		GRC_RESOURCE_STORE_DIR="$host/store" GRC_LIVE_LISTEN=127.0.0.1:0 "${G8KU_ENV[@]}"
		RS_FIXTURE_UPDATE_FRAME=600 RS_FIXTURE_QUIT_FRAME=780 RS_FIXTURE_STEP_LOG="$host/steps.jsonl"
	)
	start_headless_bg "$host" -- "$BINARY" --headless --max-fps 60 --path "$G8KU_FIXTURE_DIR"
	local pid="$BG_PID"
	while [ "$waited" -lt 400 ] && [ ! -s "$host/evidence/live.json" ] && kill -0 "$pid" 2>/dev/null; do
		sleep 0.05
		waited=$((waited + 1))
	done
	if grep -q '"status": "listening"' "$host/evidence/live.json" 2>/dev/null; then
		port="$(sed -n 's/^ *"port": \([0-9][0-9]*\),*$/\1/p' "$host/evidence/live.json")"
	fi
	if [ -z "$port" ]; then
		echo "the live host is not listening (see g8ku/live/host/evidence/live.json)" >"$receiver/skipped.txt"
	else
		(
			local i=0 ktx=""
			while [ "$i" -lt 200 ] && [ -z "$ktx" ]; do
				ktx="$(find "$host/store/sha256" -name '*.ktx2' 2>/dev/null | sort | head -1)"
				[ -z "$ktx" ] && sleep 0.05
				i=$((i + 1))
			done
			if [ -n "$ktx" ]; then
				# HC1: the host pins (makes servable) only once a viewer said hello, so a GET right
				# after the file sink stores the file 404s. Wait for the pin line naming the hash.
				local j=0 h
				h="$(basename "$ktx" .ktx2)"
				while [ "$j" -lt 400 ] &&
					! grep '"pin"' "$host/evidence/resources.jsonl" 2>/dev/null | grep -q "$h"; do
					sleep 0.05
					j=$((j + 1))
				done
				curl -s --max-time 5 -H 'Accept-Encoding: zstd, gzip' -D "$host/ktx2-get.headers" \
					-o "$host/ktx2-get.body" "http://127.0.0.1:$port/resources/sha256/$(basename "$ktx" .ktx2)" ||
					echo "curl failed: $?" >"$host/ktx2-get.error"
				basename "$ktx" .ktx2 >"$host/ktx2-get.hash"
			else
				echo "no .ktx2 in the host store within 10 s" >"$host/ktx2-get.error"
			fi
		) &
		local probe=$!
		LEG_ENV=(
			RS_RECEIVER_MODE=live RS_RECEIVER_PROTOCOL=9 RS_RECEIVER_CREDIT_WINDOW=1
			RS_RECEIVER_VARIANT_POLICY=upgrade
			RS_RECEIVER_URL="ws://127.0.0.1:$port/render-stream" RS_RECEIVER_TRANSCODE_LOG=1
			RS_RECEIVER_OUT="$receiver/applied.json" RS_RECEIVER_CACHE_DIR="$receiver/cache"
		)
		RENDERED_EXTRA_ARGS=(--max-fps 60)
		run_rendered "$receiver" "$RECEIVER_DIR"
		wait "$probe" 2>/dev/null || true
	fi
	finish_bg "$host" "$pid" "$HEADLESS_TIMEOUT_S"
}

run_g8ku() {
	run_import_g8ku
	RECORDING_NAME=recording.rs9
	PATCH_RECORDING_NAME=recording-patch.rs9

	echo "run-gate8: g8ku capture (/9, GRC_TEXTURE_DELIVERY=basis-uastc, variants at frame $G8KU_WAIT_FRAME)"
	run_capture_g8ku "$OUT/g8ku/capture"
	echo "run-gate8: g8ku workers/capture (the same at GRC_TEXTURE_WORKERS=2)"
	run_capture_g8ku "$OUT/g8ku/workers/capture" "${G8T_WORKERS_ENV[@]}"
	echo "run-gate8: g8ku sabotage-perturb-ktx2/capture (one KTX2 byte flipped after hashing)"
	if ! legs_sabotage_skipped "$OUT/g8ku/sabotage-perturb-ktx2/capture"; then
		run_capture_g8ku "$OUT/g8ku/sabotage-perturb-ktx2/capture" GRC_TEXTURE_ENCODE_FAULT=perturb-ktx2
	fi
	echo "run-gate8: g8ku pending/capture (G8kf: the same at GRC_TEXTURE_PENDING=publish)"
	# 250 ms jobs: the first frame alone takes ~100 ms, so most textures are still pending at seq 1
	run_capture_g8ku "$OUT/g8ku/pending/capture" "${G8T_WORKERS_ENV[@]}" GRC_TEXTURE_WORKER_DELAY_MS=250 \
		GRC_TEXTURE_PENDING=publish
	echo "run-gate8: g8ku sabotage-corrupt-ktx2/capture (level 0 damaged before hashing: the transcode fails)"
	if ! legs_sabotage_skipped "$OUT/g8ku/sabotage-corrupt-ktx2/capture"; then
		run_capture_g8ku "$OUT/g8ku/sabotage-corrupt-ktx2/capture" GRC_TEXTURE_ENCODE_FAULT=corrupt-ktx2
	fi

	echo "run-gate8: bringing up private gamescope for g8ku's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8ku"
	legs_par_begin
	echo "run-gate8: g8ku reference, reference-oracle and reference-oracle-hw"
	run_reference_g8ku "$OUT/g8ku/reference" procedural
	run_reference_g8ku "$OUT/g8ku/reference-oracle" oracle cpu
	run_reference_g8ku "$OUT/g8ku/reference-oracle-hw" oracle blocks
	echo "run-gate8: g8ku receiver (keep), receiver-upgrade, sabotage-perturb-ktx2/receiver"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_TRANSCODE_LOG=1)
	run_rendered_receiver "$OUT/g8ku/capture" "$OUT/g8ku/receiver"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_VARIANT_POLICY=upgrade RS_RECEIVER_TRANSCODE_LOG=1)
	run_rendered_receiver "$OUT/g8ku/capture" "$OUT/g8ku/receiver-upgrade"
	if [ -f "$OUT/g8ku/sabotage-perturb-ktx2/capture/$RECORDING_NAME" ]; then
		RECEIVER_EXTRA_ENV=(RS_RECEIVER_VARIANT_POLICY=upgrade RS_RECEIVER_TRANSCODE_LOG=1)
		run_rendered_receiver "$OUT/g8ku/sabotage-perturb-ktx2/capture" "$OUT/g8ku/sabotage-perturb-ktx2/receiver"
	fi
	echo "run-gate8: g8ku pending/receiver, sabotage-corrupt-ktx2/receiver (G8kf)"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_VARIANT_POLICY=upgrade RS_RECEIVER_TRANSCODE_LOG=1)
	run_rendered_receiver "$OUT/g8ku/pending/capture" "$OUT/g8ku/pending/receiver"
	if [ -f "$OUT/g8ku/sabotage-corrupt-ktx2/capture/$RECORDING_NAME" ]; then
		RECEIVER_EXTRA_ENV=(RS_RECEIVER_VARIANT_POLICY=upgrade RS_RECEIVER_TRANSCODE_LOG=1)
		run_rendered_receiver "$OUT/g8ku/sabotage-corrupt-ktx2/capture" "$OUT/g8ku/sabotage-corrupt-ktx2/receiver"
	fi
	legs_par_end
	echo "run-gate8: g8ku live (host /9 basis-uastc + rendered native receiver at RS_RECEIVER_PROTOCOL=9)"
	run_g8ku_live
	gs_teardown "$OUT/gamescope-g8ku"
	GS_RUN_DIR=""
	local mode leg core="$OUT/g8ku/client-core"
	bash "$REPO_ROOT/packages/render-stream-client/scripts/build-web.sh" "$core" \
		>"$OUT/g8ku/client-core-build.log" 2>&1
	for mode in compressed rgba transcode-failure; do
		leg="client-$mode"
		[ "$mode" = transcode-failure ] && leg="sabotage-$leg"
		LEG_ENV=(RS_RECEIVER_UASTC_CASE="$mode")
		run_headless "$OUT/g8ku/$leg" none -- mise exec -- pnpm exec tsx --conditions=development \
			"$EXPERIMENT_DIR/web/client-check/uastc.ts" "$core" "$OUT/g8ku/$leg"
	done
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8


}

# ------------------------------------------------------------------------------------- g8htr
# HTR (rs_texture_release.h): GRC_HEADLESS_TEXTURE_RELEASE=on forwards a 1x1
# L8 placeholder to the dummy rasterizer for every captured VRAM-tier create. Every leg under
# g8htr/. The off twin of each pair sets the variable to `off` (so both are timed alike);
# tex-default leaves it unset (the default path: no result.json key, no evidence file).
G8HTR_ARM=(GRC_HEADLESS_TEXTURE_RELEASE=on)
G8HTR_ALWAYS=(GRC_HEADLESS_TEXTURE_RELEASE=always)
G8HTR_OFF=(GRC_HEADLESS_TEXTURE_RELEASE=off)
# tex-budget-on: a budget the fixture's step-0 payloads exceed, so the stream ends before step 1.
G8HTR_BUDGET_BYTES="${G8HTR_BUDGET_BYTES:-40000}"

run_import_g8htr() {
	echo "run-gate8: g8htr import (gate8-tex and gate8-adopt sources and fixtures, receiver)"
	LEG_ENV=()
	run_headless "$OUT/g8htr/import/tex-sources" none -- mise exec -- godot --headless --path "$FIXTURE_DIR" --script res://make_sources.gd
	LEG_ENV=()
	run_headless "$OUT/g8htr/import/tex-fixture" none -- mise exec -- godot --headless --path "$FIXTURE_DIR" --import
	LEG_ENV=()
	run_headless "$OUT/g8htr/import/adopt-sources" none -- mise exec -- godot --headless --path "$G8A_FIXTURE_DIR" --script res://make_sources.gd
	LEG_ENV=()
	run_headless "$OUT/g8htr/import/adopt-fixture" none -- mise exec -- godot --headless --path "$G8A_FIXTURE_DIR" --import
	LEG_ENV=()
	run_headless "$OUT/g8htr/import/receiver" none -- mise exec -- godot --headless --path "$RECEIVER_DIR" --import
	local leg
	for leg in tex-sources tex-fixture adopt-sources adopt-fixture receiver; do
		if [ "$(cat "$OUT/g8htr/import/$leg/exit-code.txt")" != "0" ]; then
			echo "run-gate8: g8htr import ($leg) failed, see $OUT/g8htr/import/$leg/stdout.log" >&2
			exit 1
		fi
	done
}

# run_capture_g8htr_tex <dir> <env word...>: a headless gate8-tex capture with its texture log.
run_capture_g8htr_tex() {
	local dir="$1"
	shift
	mkdir -p "$dir"
	CAPTURE_EXTRA_ENV=("$@" RS_FIXTURE_TEXTURE_LOG="$dir/textures.jsonl")
	run_capture "$dir" "" none
}

# A never-armed seat loads both texture families and probes its ImageTexture before quitting.
G8HTR_STANDBY_QUIT=50
G8HTR_STANDBY_ENV=("${G8T_DECODE_ENV[@]}" RS_FIXTURE_STEP_FRAMES=30 RS_FIXTURE_IMAGETEXTURE=1
	RS_FIXTURE_IDLE_ACTION_FRAME=40)
run_capture_g8htr_standby() {
	local dir="$1"
	shift
	mkdir -p "$dir"
	CAPTURE_EXTRA_ENV=("$@" GRC_MODE=standby
		RS_FIXTURE_TEXTURE_LOG="$dir/textures.jsonl" RS_FIXTURE_EVENT_LOG="$dir/events.jsonl")
	run_capture "$dir" "$G8HTR_STANDBY_QUIT" none
}

# run_capture_rendered_g8htr <dir>: the armed gate8-tex capture on the private gamescope (g8c's
# rendered path): the switch must be ignored there.
run_capture_rendered_g8htr() {
	local dir="$1"
	mkdir -p "$dir/evidence" "$dir/store"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		"${G8T_DECODE_ENV[@]}" "${G8HTR_ARM[@]}" GRC_RESOURCE_STORE_DIR="$dir/store"
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/$RECORDING_NAME"
		RS_FIXTURE_STEP_LOG="$dir/steps.jsonl" RS_FIXTURE_TEXTURE_LOG="$dir/textures.jsonl"
	)
	run_rendered "$dir" "$FIXTURE_DIR"
}

# run_cost_capture_g8htr <dir> <off|on>: the g8t cost variant (2048x2048 VRAM textures, one per
# frame, held) with the switch off or on, kept running to frame G8HTR_COST_QUIT so
# perf-timeline.jsonl (one sample a second) has RSS samples after the last create; the recording
# and the store go (the result.json counters and perf-timeline.jsonl are judged).
run_cost_capture_g8htr() {
	local dir="$1" config="$2"
	mkdir -p "$dir"
	cat /proc/loadavg >"$dir/loadavg.txt" 2>/dev/null || true
	CAPTURE_EXTRA_ENV=("${G8T_DECODE_ENV[@]}" RS_FIXTURE_VARIANT=cost
		RS_FIXTURE_TEXTURE_LOG="$dir/textures.jsonl")
	if [ "$config" = on ]; then
		CAPTURE_EXTRA_ENV+=("${G8HTR_ARM[@]}")
	else
		CAPTURE_EXTRA_ENV+=("${G8HTR_OFF[@]}")
	fi
	CAPTURE_WITH_PATCH=0
	run_capture "$dir" "$G8HTR_COST_QUIT" none
	CAPTURE_WITH_PATCH=1
	"$REPO_ROOT/node_modules/.bin/tsx" --conditions=development "$SCRIPT_DIR/lib/gate8-scale-checks.ts" --capture "$dir"
	rm -rf "${dir:?}/$RECORDING_NAME" "${dir:?}/store"
}

# run_cost_standby_g8htr <dir> <off|always>: never armed; the control cycle writes RSS at
# each phase end. Pin glibc's mmap threshold to disable its dynamic adjustment, so every
# released 2-4 MiB buffer is an mmapped chunk returned on free. Both legs use the same pin.
run_cost_standby_g8htr() {
	local dir="$1" config="$2"
	mkdir -p "$dir"
	cat /proc/loadavg >"$dir/loadavg.txt" 2>/dev/null || true
	CAPTURE_EXTRA_ENV=("${G8T_DECODE_ENV[@]}" RS_FIXTURE_VARIANT=cost
		RS_FIXTURE_TEXTURE_LOG="$dir/textures.jsonl" GRC_MODE=standby GRC_SWAP_CYCLE=150:150:1:control
		MALLOC_MMAP_THRESHOLD_=131072 GRC_TEST_EVICT_RSS=1 GRC_HEADLESS_TEXTURE_RELEASE="$config")
	CAPTURE_WITH_PATCH=0
	run_capture "$dir" "$G8HTR_COST_QUIT" none
	CAPTURE_WITH_PATCH=1
}

G8HTR_COST_ROUNDS="${G8HTR_COST_ROUNDS:-3}"
G8HTR_COST_QUIT=600
# The gate8-tex deferred arm (LAR0's GRC_ARM_DEFER_FRAMES on the texture fixture): step 0's
# textures are created under the hooks before the arm, so they are inactive (kept) and adoption
# reads them back at the arm, GRC_ADOPT=arm with the product's unknown-item policy.
G8HTR_DEFER_ENV=("${G8T_DECODE_ENV[@]}" GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip GRC_ARM_DEFER_FRAMES=5)

# G8HTR_ONLY_COST=1 runs g8htr's htr-cost timing group alone (the import, then the cost legs), so
# the cost judgement can be repeated cheaply. Read only htr-cost from such a run: every other g8htr
# check fails for missing evidence.
G8HTR_ONLY_COST="${G8HTR_ONLY_COST:-0}"

run_g8htr() {
	run_import_g8htr
	local g="$OUT/g8htr" arm pair
	if [ "$G8HTR_ONLY_COST" = 1 ]; then
		run_g8htr_cost
		return
	fi

	echo "run-gate8: g8htr tex-default/off/on (gate8-tex, /8, GRC_TEXTURE_DECODE=engine)"
	run_capture_g8htr_tex "$g/tex-default/capture" "${G8T_DECODE_ENV[@]}"
	run_capture_g8htr_tex "$g/tex-off/capture" "${G8T_DECODE_ENV[@]}" "${G8HTR_OFF[@]}"
	run_capture_g8htr_tex "$g/tex-on/capture" "${G8T_DECODE_ENV[@]}" "${G8HTR_ARM[@]}"
	echo "run-gate8: g8htr tex-workers-on (GRC_TEXTURE_WORKERS=2, every copy on a held-back worker)"
	run_capture_g8htr_tex "$g/tex-workers-on/capture" "${G8T_DECODE_ENV[@]}" "${G8T_WORKERS_ENV[@]}" "${G8HTR_ARM[@]}"
	echo "run-gate8: g8htr tex-refused-on (/8, GRC_TEXTURE_DECODE=off, set explicitly since TDE: the block formats are refused)"
	run_capture_g8htr_tex "$g/tex-refused-on/capture" GRC_STREAM_VERSION=8 GRC_TEXTURE_DECODE=off "${G8HTR_ARM[@]}"
	echo "run-gate8: g8htr tex-budget-on (GRC_RESOURCE_BUDGET_BYTES=$G8HTR_BUDGET_BYTES: the stream ends before step 1)"
	run_capture_g8htr_tex "$g/tex-budget-on/capture" "${G8T_DECODE_ENV[@]}" "${G8HTR_ARM[@]}" \
		GRC_RESOURCE_BUDGET_BYTES="$G8HTR_BUDGET_BYTES"
	echo "run-gate8: g8htr invalid (GRC_HEADLESS_TEXTURE_RELEASE=maybe: refused)"
	run_capture_g8htr_tex "$g/invalid/capture" "${G8T_DECODE_ENV[@]}" GRC_HEADLESS_TEXTURE_RELEASE=maybe

	echo "run-gate8: g8htr tex-passthrough-off/on (/9, GRC_TEXTURE_DELIVERY=passthrough)"
	RECORDING_NAME=recording.rs9
	PATCH_RECORDING_NAME=recording-patch.rs9
	run_capture_g8htr_tex "$g/tex-passthrough-off/capture" "${G8KP_ENV[@]}" "${G8HTR_OFF[@]}"
	run_capture_g8htr_tex "$g/tex-passthrough-on/capture" "${G8KP_ENV[@]}" "${G8HTR_ARM[@]}"
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8

	echo "run-gate8: g8htr adopt-{born,late,deferred}-{off,on} (gate8-adopt)"
	for arm in born late deferred; do
		local -a adopt=()
		[ "$arm" = born ] || adopt=(GRC_ADOPT=arm)
		run_capture_g8a "$g/adopt-$arm-off/capture" "$arm" "${G8A_ENV[@]}" ${adopt[@]+"${adopt[@]}"} "${G8HTR_OFF[@]}"
		run_capture_g8a "$g/adopt-$arm-on/capture" "$arm" "${G8A_ENV[@]}" ${adopt[@]+"${adopt[@]}"} "${G8HTR_ARM[@]}"
	done
	# gate8-adopt's ChipBc is created before the hooks are patched even under `deferred` (adopted
	# from the resource cache), so the fault knob cannot reach it there; the texture fixture's
	# deferred arm has VRAM textures created under the hooks before the arm, which adoption reads.
	echo "run-gate8: g8htr tex-deferred-off/on (gate8-tex, armed at frame 6, GRC_ADOPT=arm: step 0 pre-arm)"
	run_capture_g8htr_tex "$g/tex-deferred-off/capture" "${G8HTR_DEFER_ENV[@]}" "${G8HTR_OFF[@]}"
	run_capture_g8htr_tex "$g/tex-deferred-on/capture" "${G8HTR_DEFER_ENV[@]}" "${G8HTR_ARM[@]}"
	# Disable reload so the negative test still exposes the released dummy copy.
	echo "run-gate8: g8htr sabotage-ignore-predicate (tex-deferred-on, GRC_HEADLESS_TEXTURE_RELEASE_FAULT=ignore-predicate)"
	run_capture_g8htr_tex "$g/sabotage-ignore-predicate/capture" "${G8HTR_DEFER_ENV[@]}" "${G8HTR_ARM[@]}" \
		GRC_HEADLESS_TEXTURE_RELEASE_FAULT=ignore-predicate GRC_ADOPT_FAULT=reload-off
	echo "run-gate8: g8htr sabotage-omit-create-on (tex-on, GRC_SABOTAGE=omit-op texture_2d_create from frame 1)"
	run_capture_g8htr_tex "$g/sabotage-omit-create-on/capture" "${G8T_DECODE_ENV[@]}" "${G8HTR_ARM[@]}" \
		GRC_SABOTAGE=omit-op GRC_SABOTAGE_OP=texture_2d_create GRC_SABOTAGE_FRAME=1

	echo "run-gate8: g8htr standby-always (never armed, .ctex loads queued at set_path)"
	run_capture_g8htr_standby "$g/standby-always/capture" "${G8HTR_STANDBY_ENV[@]}" "${G8HTR_ALWAYS[@]}"
	echo "run-gate8: g8htr fault-always-ignore-predicate (standby ImageTexture negative test, fault knob ignore-predicate)"
	run_capture_g8htr_standby "$g/fault-always-ignore-predicate/capture" "${G8HTR_STANDBY_ENV[@]}" "${G8HTR_ALWAYS[@]}" \
		GRC_HEADLESS_TEXTURE_RELEASE_FAULT=ignore-predicate
	echo "run-gate8: g8htr tex-always (born, registry off: always equals on)"
	run_capture_g8htr_tex "$g/tex-always/capture" "${G8T_DECODE_ENV[@]}" "${G8HTR_ALWAYS[@]}"
	echo "run-gate8: g8htr tex-refused-adopt-on/tex-refused-always (armed, decode off, registry on)"
	run_capture_g8htr_tex "$g/tex-refused-adopt-on/capture" GRC_STREAM_VERSION=8 GRC_TEXTURE_DECODE=off GRC_ADOPT=arm "${G8HTR_ARM[@]}"
	run_capture_g8htr_tex "$g/tex-refused-always/capture" GRC_STREAM_VERSION=8 GRC_TEXTURE_DECODE=off GRC_ADOPT=arm "${G8HTR_ALWAYS[@]}"

	# These pairs judge RSS, not time, so RS_SKIP_TIMING_GROUPS does not filter them.
	local r c
	for r in $(seq 1 "$G8HTR_COST_ROUNDS"); do
		for c in off always; do
			echo "run-gate8: g8htr cost-standby/$c-$r (never armed, switch $c)"
			run_cost_standby_g8htr "$g/cost-standby/$c-$r" "$c"
		done
	done

	echo "run-gate8: bringing up private gamescope for g8htr's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8htr"
	echo "run-gate8: g8htr rendered-on (a rendered capture: the switch is ignored, not-headless)"
	run_capture_rendered_g8htr "$g/rendered-on/capture"
	legs_par_begin
	for pair in tex-off tex-on; do
		echo "run-gate8: g8htr $pair/receiver"
		run_rendered_receiver "$g/$pair/capture" "$g/$pair/receiver"
	done
	legs_par_end
	gs_teardown "$OUT/gamescope-g8htr"
	GS_RUN_DIR=""

	run_g8htr_cost
}

# htr-cost (a timing group): real time, each leg under the exclusive quiet lock, interleaved.
run_g8htr_cost() {
	local g="$OUT/g8htr"
	local -a cost_dirs=()
	local r c
	for r in $(seq 1 "$G8HTR_COST_ROUNDS"); do
		for c in off on; do cost_dirs+=("$g/cost/$c-$r"); done
	done
	if ! legs_skip_group htr-cost "${cost_dirs[@]}"; then
		for r in $(seq 1 "$G8HTR_COST_ROUNDS"); do
			for c in off on; do
				echo "run-gate8: g8htr cost/$c-$r (the g8t cost variant, switch $c)"
				timing_leg "g8htr-cost-$c-$r" run_cost_capture_g8htr "$g/cost/$c-$r" "$c"
			done
		done
	fi
}

# ------------------------------------------------------------------------------------- g8sw
# LS3 (live-swap-design.md Q3): GRC_SWAP_CYCLE on capture-scale, the paired standby control, the
# capture's own accounting, threads, sockets and RSS across disarms, and the re-arm sabotages.
# Every leg under g8sw/. fixtures/capture-scale (born, so the first arm holds the scene), 120
# textures kept identity-sized (GRC_HTTP_ENCODING=off: RSS sees them), an in-process viewer
# (RS_SCALE_VIEWER=1: the served set pins the bodies while a viewer is connected), malloc_trim at
# every disarm, real time at 60 fps. A swap leg is GRC_MODE=arm GRC_ADOPT=arm (a disarm publishes the
# standby table) under GRC_SWAP_CYCLE=<armed>:<idle>:<n>; the control is GRC_MODE=standby under
# <armed>:<idle>:<n>:control and never arms. lib/gate8-swap-checks.ts pairs them by cycle index.
#
# MALLOC_MMAP_THRESHOLD_ pins glibc's mmap threshold at its static default, which switches off the
# dynamic adjustment: left on, the first freed 1.3 MB payload blocks raise the threshold, the next
# arm's blocks come from the brk heap, and malloc_trim(0) cannot return the fragmented heap after the
# disarm (the idle RSS then sits 57-117 MB above the control's, varying run to run). That is
# allocator state, the same for any process; pinned, the swap run settles a fixed ~19 MB above the
# control (the arm's retained pages) and does not drift. Control and swap legs both get it.
G8SW_ENV=("${G8A_VLC_ENV[@]}" RS_SCALE_TEXTURES=120 GRC_HTTP_ENCODING=off GRC_LIVE_LISTEN=127.0.0.1:0
	GRC_TEST_TRIM_AT_DISARM=1 GRC_TEST_MEMORY_ACCOUNTING=1 RS_SCALE_VIEWER=1 MALLOC_MMAP_THRESHOLD_=131072)

# run_g8sw_leg <dir> <armed> <idle> <n> <swap|control> [env word...]: one leg. Quit frame: every phase
# (a control has a leading idle phase 0) plus slack. Only the swap-cycle rows, the per-arm
# teardown.json files, the frame log and the scale report are judged; the recording, the stores and
# the hook logs go.
run_g8sw_leg() {
	local dir="$1" armed="$2" idle="$3" n="$4" kind="$5" quit
	local HEADLESS_TIMEOUT_S="$HEADLESS_TIMEOUT_S"
	shift 5
	mkdir -p "$dir"
	cat /proc/loadavg >"$dir/loadavg.txt" 2>/dev/null || true
	CAPTURE_FIXTURE_DIR="$G8A_COST_DIR"
	CAPTURE_EXTRA_ENV=("${G8SW_ENV[@]}" RS_SCALE_FRAME_LOG="$dir/frames.csv" RS_SCALE_REPORT="$dir/scale-report.json")
	CAPTURE_EXTRA_ARGS=(--max-fps 60)
	if [ "$kind" = control ]; then
		CAPTURE_EXTRA_ENV+=(GRC_MODE=standby GRC_SWAP_CYCLE="$armed:$idle:$n:control")
		quit=$((idle + n * (armed + idle) + 60))
	else
		CAPTURE_EXTRA_ENV+=(GRC_MODE=arm GRC_ADOPT=arm GRC_SWAP_CYCLE="$armed:$idle:$n")
		# A disarm takes frames (the first one closes a recording of every armed frame: 50 to 330
		# frames a run), and a phase begins after it, so the last idle row ends later than
		# n*(armed+idle): 900 startup frames and 400 per cycle cover every disarm (the capture
		# idles in standby after the last phase).
		quit=$((n * (armed + idle) + 900 + 400 * n))
	fi
	case "$dir" in
	*/cycle/*)
		# Two full real-time quit budgets plus startup/teardown slack; short legs keep the default.
		HEADLESS_TIMEOUT_S=$(((quit * 2 + 59) / 60 + 60))
		# Preserve the runner's effective timeout beside the child's other invocation evidence.
		CAPTURE_EXTRA_ENV+=(RS_G8SW_TIMEOUT_S="$HEADLESS_TIMEOUT_S")
		;;
	esac
	CAPTURE_EXTRA_ENV+=(RS_SCALE_PREALLOC_FRAMES="$quit" "$@")
	CAPTURE_WITH_PATCH=0
	run_capture "$dir" "$quit" none
	CAPTURE_WITH_PATCH=1
	"$REPO_ROOT/node_modules/.bin/tsx" --conditions=development "$SCRIPT_DIR/lib/gate8-scale-checks.ts" --capture "$dir"
	rm -rf "${dir:?}/$RECORDING_NAME" "${dir:?}/$RECORDING_NAME".arm-* "${dir:?}/store" "${dir:?}/store".arm-* \
		"${dir:?}/evidence/resources.jsonl" "${dir:?}"/evidence/arm-*/resources.jsonl
}

run_g8sw() {
	local g="$OUT/g8sw" kind
	# Correctness legs (remote-capable): 240 armed and 240 idle frames, three cycles.
	echo "run-gate8: g8sw short/swap (capture-scale, born, GRC_SWAP_CYCLE=240:240:3)"
	run_g8sw_leg "$g/short/swap" 240 240 3 swap
	echo "run-gate8: g8sw short/control (standby, 240:240:3:control)"
	run_g8sw_leg "$g/short/control" 240 240 3 control
	echo "run-gate8: g8sw short/warm-workers (short/swap with GRC_TEXTURE_WORKERS=2)"
	run_g8sw_leg "$g/short/warm-workers" 240 240 3 swap GRC_TEXTURE_WORKERS=2
	for kind in keep-served keep-listener keep-hub skip-mirror-reset; do
		echo "run-gate8: g8sw short/sabotage-$kind (short/swap with GRC_REARM_FAULT=$kind)"
		run_g8sw_leg "$g/short/sabotage-$kind" 240 240 3 swap GRC_REARM_FAULT="$kind"
	done
	# swap-cycle (a timing group, local only): ten 1800-frame cycles, the control first, then the swap
	# run, each under the exclusive quiet lock (about 11 minutes a leg at 60 fps).
	if ! legs_skip_group swap-cycle "$g/cycle/control" "$g/cycle/swap"; then
		echo "run-gate8: g8sw cycle/control (standby, 1800:1800:10:control)"
		timing_leg g8sw-cycle-control run_g8sw_leg "$g/cycle/control" 1800 1800 10 control
		echo "run-gate8: g8sw cycle/swap (born, GRC_SWAP_CYCLE=1800:1800:10)"
		timing_leg g8sw-cycle-swap run_g8sw_leg "$g/cycle/swap" 1800 1800 10 swap
	fi
}

# ------------------------------------------------------------------------------------- g8re
# LS3 (live-swap-design.md Q3 "Proving nothing left behind"): rearm-equivalence on gate8-adopt and
# gate8-tex, and ID3's re-arm round on tag-scene. Every leg under g8re/, all headless at
# --max-fps 60 (every schedule below is in frames; a hold for a viewer's hello stops the whole
# timeline, so no leg depends on wall time). Judged by lib/gate8-rearm-checks.ts.
#
# rearm-equivalence: per fixture a pair of /8 captures with file sinks.
#   <fx>/rearm  run B: GRC_ADOPT=arm, the arm deferred to K1 (GRC_ARM_DEFER_FRAMES=K1-1: the hooks
#               and the registry see every create from load), the capture's own swap cycle
#               (GRC_SWAP_CYCLE=<armed>:<idle>:2) and a fixed GRC_LIVE_LISTEN port. A
#               lib/null-receiver.ts viewer connects during arm 1 (arm 1's first publish is held
#               for its hello, GRC_LIVE_AWAIT_HELLO_MS; arm 2 disables it with an empty arm(options) value),
#               and ends with arm 1's close. The cycle disarms, idles while the fixture changes,
#               and re-arms at K2 on the same port; arm 2 (recording.rs8.arm-2) runs to the quit.
#   <fx>/once   run A: the same env without the cycle, the hold and the viewer, armed once at K2
#               (GRC_ARM_DEFER_FRAMES=K2-1). K2 is arm 2's first frame (its adoption frame), read
#               from rearm's evidence/swap-cycle.jsonl: the first idle phase's last callback asks
#               for the arm, the next one arms, and the frame after it is K2.
# adopt (fixtures/gate8-adopt, RS_FIXTURE_ARM=deferred): the fixture's schedule at
# RS_FIXTURE_ARM_FRAME=30 changes the scene at 34, 44 and 54; K1 8 and 32 armed frames cover 34,
# the disarm comes at 40, 6 idle frames cover 44 and arm 2 (K2 about 49) covers 54 and its settle
# to the quit at 70, before arm 2's own 32 frames run out.
# tex (fixtures/gate8-tex): step 0 at load (desktop family), step 1 at 31 (RS_FIXTURE_STEP_FRAMES=30:
# the mobile family and a fresh lossless `control`, every texture created while disarmed); K1 1
# (armed at load) and 20 armed frames cover step 0, 12 idle frames step 1, arm 2 (K2 about 36)
# runs to the quit at 50.
# tex-evict: the same texture schedule with always releasing eligible copies while disarmed.
# tex-warm: tex-htr's /11 schedule with two workers and undrawn update/free probes;
# workers warms normally, warm-off is the fault knob negative test. Both are B-only.
# float-hold: /8 float textures with step 1 in the first disarmed idle phase; off-main fills
# happen at load and in arm 1. Three standby arms are compared against an armed-at-load capture.
# float-recover: /8 float textures with step 1 inside arm 1 and an off-main material parameter
# naming a pre-arm texture. The hold-off fault knob refuses the textures before they change.
G8RE_ADOPT_ENV=("${G8A_ENV[@]}" GRC_ADOPT=arm RS_FIXTURE_ARM=deferred RS_FIXTURE_ARM_FRAME=30)
G8RE_ADOPT_K1=8
G8RE_ADOPT_CYCLE=32:6:2
G8RE_ADOPT_QUIT=70
G8RE_TEX_ENV=("${G8T_DECODE_ENV[@]}" GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip RS_FIXTURE_STEP_FRAMES=30)
G8RE_TEX_K1=1
G8RE_TEX_CYCLE=20:12:2
G8RE_TEX_QUIT=50
# tex-htr keeps rows A/B desktop, changes C/D while disarmed, evicts the mobile copies,
# and probes a path-less ImageTexture after disarm. /11 retains its source block body for restore.
# B logs its idle-action frame; A repeats the action at exactly that frame before K2.
G8RE_TEX_HTR_ENV=(GRC_STREAM_VERSION=11 GRC_TEXTURE_DECODE=engine GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip RS_FIXTURE_STEP_FRAMES=30
	GRC_HEADLESS_TEXTURE_RELEASE=on RS_FIXTURE_STEP1_ROWS=cd RS_FIXTURE_EVICT=1 RS_FIXTURE_IMAGETEXTURE=1)
G8RE_TEX_EVICT_ENV=(GRC_STREAM_VERSION=11 GRC_TEXTURE_DECODE=engine GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip RS_FIXTURE_STEP_FRAMES=30
	GRC_HEADLESS_TEXTURE_RELEASE=always RS_FIXTURE_STEP1_ROWS=cd RS_FIXTURE_EVICT=1 RS_FIXTURE_IMAGETEXTURE=1)
G8RE_TEX_HTR_K1=1
G8RE_TEX_HTR_CYCLE=20:20:2
G8RE_TEX_HTR_QUIT=60
G8RE_TEX_WARM_ENV=("${G8RE_TEX_HTR_ENV[@]}" GRC_TEXTURE_WORKERS=2 RS_FIXTURE_WARM_PROBE=1)
G8RE_FLOAT_HOLD_ENV=("${G8F_ENV[@]}" RS_FIXTURE_STEP_FRAMES=76 RS_FIXTURE_OFFMAIN=1
	RS_FIXTURE_OFFMAIN_ARMED_FRAME=45)
G8RE_FLOAT_HOLD_CYCLE=30:30:3
G8RE_FLOAT_HOLD_QUIT=230
G8RE_FLOAT_RECOVER_ENV=("${G8F_ENV[@]}" RS_FIXTURE_STEP_FRAMES=40 RS_FIXTURE_RECOVER=1
	RS_FIXTURE_RECOVER_PARAM_FRAME=45)
G8RE_FLOAT_RECOVER_CYCLE=30:30:2
G8RE_FLOAT_RECOVER_QUIT=150
# The re-arm round (id/): g8id14's live host on fixtures/tag-scene (RS_FIXTURE_TAG_V2, armed late at
# frame 12, GRC_ADOPT=arm, the full v2 grant, the fixture's oracle and the capture's id log), with
# GRC_SWAP_CYCLE in place of GRC_DISARM_AFTER_FRAMES: two cycles of 300 armed and 60 idle frames
# (arm 1 covers the steps at 110-151 and the dump at 240; arm 2 runs from about fixture frame 375
# to 675), RS_FIXTURE_TAG_DUMP_AT adding a dump in the first idle phase (345) and in arm 2 (560);
# the quit dump (760) follows the second disarm. One /14 viewer asking the v2 fields per arm
# (id/arm1, id/arm2), each started once its arm listens on the fixed port and held for.
G8RE_ID_CYCLE=300:60:2
G8RE_ID_QUIT=760
G8RE_ID_DUMPS=345,560

run_import_g8re() {
	echo "run-gate8: g8re imports (gate8-adopt and gate8-tex sources and fixtures, tag-scene)"
	LEG_ENV=()
	run_headless "$OUT/g8re/import/adopt-sources" none -- mise exec -- godot --headless --path "$G8A_FIXTURE_DIR" --script res://make_sources.gd
	LEG_ENV=()
	run_headless "$OUT/g8re/import/adopt-fixture" none -- mise exec -- godot --headless --path "$G8A_FIXTURE_DIR" --import
	LEG_ENV=()
	run_headless "$OUT/g8re/import/tex-sources" none -- mise exec -- godot --headless --path "$FIXTURE_DIR" --script res://make_sources.gd
	LEG_ENV=()
	run_headless "$OUT/g8re/import/tex-fixture" none -- mise exec -- godot --headless --path "$FIXTURE_DIR" --import
	LEG_ENV=()
	run_headless "$OUT/g8re/import/tag" none -- mise exec -- godot --headless --path "$TAG_DIR" --import
	local leg
	for leg in adopt-sources adopt-fixture tex-sources tex-fixture tag; do
		if [ "$(cat "$OUT/g8re/import/$leg/exit-code.txt")" != "0" ]; then
			echo "run-gate8: g8re import ($leg) failed, see $OUT/g8re/import/$leg/stdout.log" >&2
			exit 1
		fi
	done
}

# g8re_wait_listening <live.json> <pid> <port>: waits (up to 60 s, while <pid> lives) until the
# file says the listener is up on <port>; returns 1 if it never does.
g8re_wait_listening() {
	local file="$1" pid="$2" port="$3" waited=0
	while [ "$waited" -lt 1200 ] && kill -0 "$pid" 2>/dev/null; do
		if grep -q '"status": "listening"' "$file" 2>/dev/null &&
			grep -q "\"port\": $port\b" "$file" 2>/dev/null; then
			return 0
		fi
		sleep 0.05
		waited=$((waited + 1))
	done
	return 1
}

# run_g8re_b <dir> <fixture> <K1> <cycle> <quit> <env word...>: the re-arm half,
# also used by the texture fault knobs. G8RE_VIEWER_PROTOCOL defaults to /8; tex-htr uses /11.
run_g8re_b() {
	local b="$1" fixture="$2" k1="$3" cycle="$4" quit="$5" port pid
	shift 5
	uptime
	port="$(legs_free_port)"
	mkdir -p "$b/evidence" "$b/client"
	echo "$port" >"$b/port.txt"
	echo "run-gate8: g8re ${b#"$OUT/g8re/"} (K1=$k1, GRC_SWAP_CYCLE=$cycle, viewer protocol ${G8RE_VIEWER_PROTOCOL:-8}, quit $quit)"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$b/evidence" GRC_STREAM_OUT="$b/$RECORDING_NAME"
		RS_FIXTURE_STEP_LOG="$b/steps.jsonl" RS_FIXTURE_EVENT_LOG="$b/events.jsonl"
		GRC_VALIDATION_LOG=on GRC_RESOURCE_STORE_DIR="$b/store"
		GRC_STREAM_PATCH_OUT="$b/$PATCH_RECORDING_NAME" RS_FIXTURE_QUIT_FRAME="$quit"
		"$@" GRC_LIVE_LISTEN="127.0.0.1:$port" GRC_ARM_DEFER_FRAMES=$((k1 - 1))
		GRC_SWAP_CYCLE="$cycle" GRC_LIVE_AWAIT_HELLO_MS=20000 GRC_SWAP_CYCLE_REARM_AWAIT_HELLO_MS=
	)
	start_headless_bg "$b" -- "$BINARY" --headless --max-fps 60 --path "$fixture"
	pid="$BG_PID"
	[ -n "$pid" ] || return 0
	if g8re_wait_listening "$b/evidence/live.json" "$pid" "$port"; then
		(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/lib/null-receiver.ts" \
			--url "ws://127.0.0.1:$port/render-stream" --out "$b/client" --protocol "${G8RE_VIEWER_PROTOCOL:-8}" --window 2 \
			--timeout-s 90 >"$b/client/stdout.log" 2>&1)
		echo "$?" >"$b/client/exit.txt"
	else
		echo "arm 1 never listened on $port (see evidence/live.json)" >"$b/client/skipped.txt"
	fi
	finish_bg "$b" "$pid" "$HEADLESS_TIMEOUT_S"
}

# run_g8re_pair <fx> <fixture dir> <K1> <cycle> <quit> <env word...>: run B then A.
run_g8re_pair() {
	local fx="$1" fixture="$2" k1="$3" cycle="$4" quit="$5"
	shift 5
	local b="$OUT/g8re/$fx/rearm" a="$OUT/g8re/$fx/once" port k2 idle
	run_g8re_b "$b" "$fixture" "$k1" "$cycle" "$quit" "$@"
	port="$(cat "$b/port.txt")"
	k2="$(jq -s '[.[] | select(.phase == "idle" and .cycle == 1)][0] | if . == null then empty else .end_frame + 2 end' \
		"$b/evidence/swap-cycle.jsonl" 2>/dev/null || true)"
	mkdir -p "$a"
	if ! [[ "$k2" =~ ^[0-9]+$ ]]; then
		echo "no first idle phase in $b/evidence/swap-cycle.jsonl: no K2" >"$a/no-k2.txt"
		return 0
	fi
	echo "$k2" >"$b/k2.txt"
	CAPTURE_EXTRA_ENV=("$@" GRC_LIVE_LISTEN="127.0.0.1:$port" GRC_ARM_DEFER_FRAMES=$((k2 - 1))
		RS_FIXTURE_EVENT_LOG="$a/events.jsonl")
	# Only the texture fixture has an idle action; the adoption fixture keeps its own schedule.
	if [ "$fixture" = "$FIXTURE_DIR" ]; then
		idle="$(jq -s '[.[] | select(.event == "idle-action")][0].frame // empty' "$b/events.jsonl" 2>/dev/null || true)"
		if ! [[ "$idle" =~ ^[0-9]+$ ]]; then
			echo 'no idle-action event in run B' >"$a/no-idle-action.txt"
			CAPTURE_EXTRA_ENV=()
			return 0
		fi
		CAPTURE_EXTRA_ENV+=(RS_FIXTURE_IDLE_ACTION_FRAME="$idle")
	fi
	uptime
	echo "run-gate8: g8re $fx/once (armed once at K2=$k2, quit $quit)"
	CAPTURE_FIXTURE_DIR="$fixture"
	CAPTURE_EXTRA_ARGS=(--max-fps 60)
	run_capture "$a" "$quit" none
}

run_g8re_tex_htr_faults() {
	local name leg
	for name in reload-off swap swap-skip-verify skip-htr-restore; do
		leg="$OUT/g8re/tex-htr/$name"
		local -a fault_env=()
		case "$name" in
			reload-off) fault_env=(GRC_ADOPT_FAULT=reload-off) ;;
			swap | swap-skip-verify)
				mkdir -p "$leg/ctex"
				fault_env=(RS_FIXTURE_CTEX_DIR="$leg/ctex" RS_FIXTURE_CTEX_SWAP=1)
				[ "$name" != swap-skip-verify ] || fault_env+=(GRC_ADOPT_FAULT=reload-skip-verify)
				;;
			skip-htr-restore) fault_env=(GRC_ADOPT_FAULT=skip-htr-restore) ;;
		esac
		G8RE_VIEWER_PROTOCOL=11 run_g8re_b "$leg" "$FIXTURE_DIR" "$G8RE_TEX_HTR_K1" \
			"$G8RE_TEX_HTR_CYCLE" "$G8RE_TEX_HTR_QUIT" "${G8RE_TEX_HTR_ENV[@]}" "${fault_env[@]}"
	done
}

# run_g8re_id: the re-arm round (g8re/id/host, viewers g8re/id/arm1 and g8re/id/arm2).
run_g8re_id() {
	local leg="$OUT/g8re/id" host="$OUT/g8re/id/host" port pid
	port="$(legs_free_port)"
	mkdir -p "$host/evidence" "$host/tap"
	echo "$port" >"$host/port.txt"
	echo "run-gate8: g8re id (tag-scene V2 live host, GRC_SWAP_CYCLE=$G8RE_ID_CYCLE, one /14 v2 viewer per arm on 127.0.0.1:$port)"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$host/evidence" GRC_STREAM_VERSION=13
		GRC_LIVE_LISTEN="127.0.0.1:$port" GRC_LIVE_TAP_DIR="$host/tap" GRC_LIVE_MAX_CONNECTIONS=1
		GRC_LIVE_AWAIT_HELLO_MS=30000 GRC_LIVE_AWAIT_HELLOS=1
		GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip GRC_ROOT_SIZE=presentation:640x360 RS_FIXTURE_ARM=late
		RS_FIXTURE_QUIT_FRAME="$G8RE_ID_QUIT" RS_FIXTURE_TAG_V2=1 RS_FIXTURE_TAG_START=90
		GRC_ITEM_META="$ID_GRANT" RS_FIXTURE_TAG_LOG="$host/oracle.jsonl" GRC_ITEM_META_LOG="$host/ids.jsonl"
		GRC_SWAP_CYCLE="$G8RE_ID_CYCLE" RS_FIXTURE_TAG_DUMP_AT="$G8RE_ID_DUMPS" RS_FIXTURE_TAG_REARM_REENTRY=1
	)
	start_headless_bg "$host" -- "$BINARY" --headless --max-fps 60 --path "$TAG_DIR"
	pid="$BG_PID"
	[ -n "$pid" ] || return 0
	local arm live
	for arm in 1 2; do
		live="$host/evidence/live.json"
		[ "$arm" = 1 ] || live="$host/evidence/arm-$arm/live.json"
		if g8re_wait_listening "$live" "$pid" "$port"; then
			run_g8id14_viewers "$leg" "$port" "arm$arm|zstd-base,zstd|2|14|$ID_REQUEST|"
		else
			mkdir -p "$leg/arm$arm"
			echo "arm $arm never listened on $port (see ${live#"$leg"/})" >"$leg/arm$arm/skipped.txt"
		fi
	done
	finish_bg "$host" "$pid" "$HEADLESS_TIMEOUT_S"
}

run_g8re_float_hold() {
	local leg d
	for leg in standby fault-hold-off born; do
		d="$OUT/g8re/float-hold/$leg/capture"
		mkdir -p "$d"
		local -a env=("${G8RE_FLOAT_HOLD_ENV[@]}" RS_FIXTURE_TEXTURE_LOG="$d/textures.jsonl"
			RS_FIXTURE_OFFMAIN_LOG="$d/offmain.jsonl")
		[ "$leg" = born ] || env+=(GRC_MODE=standby GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip GRC_SWAP_CYCLE="$G8RE_FLOAT_HOLD_CYCLE")
		[ "$leg" != fault-hold-off ] || env+=(GRC_ADOPT_FAULT=hold-off)
		uptime
		echo "run-gate8: g8re float-hold/$leg/capture"
		CAPTURE_FIXTURE_DIR="$FIXTURE_DIR"
		CAPTURE_EXTRA_ENV=("${env[@]}")
		run_capture "$d" "$G8RE_FLOAT_HOLD_QUIT" none "$G8F_SCENE"
	done
}

run_g8re_float_recover() {
	local leg d
	for leg in standby fault-republish born; do
		d="$OUT/g8re/float-recover/$leg/capture"
		mkdir -p "$d"
		local -a env=("${G8RE_FLOAT_RECOVER_ENV[@]}" RS_FIXTURE_TEXTURE_LOG="$d/textures.jsonl"
			RS_FIXTURE_RECOVER_LOG="$d/recover.jsonl")
		[ "$leg" = born ] || env+=(GRC_MODE=standby GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip
			GRC_SWAP_CYCLE="$G8RE_FLOAT_RECOVER_CYCLE")
		[ "$leg" != standby ] || env+=(GRC_ADOPT_FAULT=hold-off)
		[ "$leg" != fault-republish ] || env+=(GRC_ADOPT_FAULT=hold-off-skip-republish)
		uptime
		echo "run-gate8: g8re float-recover/$leg/capture"
		CAPTURE_FIXTURE_DIR="$FIXTURE_DIR"
		CAPTURE_EXTRA_ENV=("${env[@]}")
		run_capture "$d" "$G8RE_FLOAT_RECOVER_QUIT" none "$G8F_SCENE"
	done
}

# G8RE_ONLY: comma-separated adopt,tex,id,tex-htr,tex-evict,tex-htr-faults,tex-warm,float-hold,float-recover; unset runs all.
g8re_selected() { [[ ",${G8RE_ONLY:-adopt,tex,id,tex-htr,tex-evict,tex-htr-faults,tex-warm,float-hold,float-recover}," == *",$1,"* ]]; }

run_g8re() {
	run_import_g8re
	mkdir -p "$OUT/g8re"
	local fx
	for fx in adopt tex id tex-htr tex-evict tex-htr-faults tex-warm float-hold float-recover; do
		if ! g8re_selected "$fx"; then
			mkdir -p "$OUT/g8re/$fx"
			echo 'not selected by G8RE_ONLY' >"$OUT/g8re/$fx/not-selected.txt"
		fi
	done
	# the re-arm round's viewers decode in rs-gsw-wasm and its checks validate through rs-core-check
	echo "run-gate8: g8re build-rs-core.sh (rs-core-check, rs-gsw-wasm)"
	bash "$SCRIPT_DIR/build-rs-core.sh" >"$OUT/g8re/build-rs-core.log" 2>&1 || {
		echo "run-gate8: build-rs-core.sh failed, see $OUT/g8re/build-rs-core.log" >&2
		exit 1
	}
	g8re_selected adopt && run_g8re_pair adopt "$G8A_FIXTURE_DIR" "$G8RE_ADOPT_K1" "$G8RE_ADOPT_CYCLE" "$G8RE_ADOPT_QUIT" \
		"${G8RE_ADOPT_ENV[@]}"
	g8re_selected tex && run_g8re_pair tex "$FIXTURE_DIR" "$G8RE_TEX_K1" "$G8RE_TEX_CYCLE" "$G8RE_TEX_QUIT" "${G8RE_TEX_ENV[@]}"
	if g8re_selected id; then run_g8re_id; fi
	if g8re_selected tex-htr; then
		G8RE_VIEWER_PROTOCOL=11 run_g8re_pair tex-htr "$FIXTURE_DIR" "$G8RE_TEX_HTR_K1" \
			"$G8RE_TEX_HTR_CYCLE" "$G8RE_TEX_HTR_QUIT" "${G8RE_TEX_HTR_ENV[@]}"
	fi
	if g8re_selected tex-evict; then
		G8RE_VIEWER_PROTOCOL=11 run_g8re_pair tex-evict "$FIXTURE_DIR" "$G8RE_TEX_HTR_K1" \
			"$G8RE_TEX_HTR_CYCLE" "$G8RE_TEX_HTR_QUIT" "${G8RE_TEX_EVICT_ENV[@]}"
	fi
	if g8re_selected tex-htr-faults; then run_g8re_tex_htr_faults; fi
	if g8re_selected tex-warm; then
		local name leg
		for name in workers warm-off; do
			leg="$OUT/g8re/tex-warm/$name"
			local -a fault_env=()
			[ "$name" != warm-off ] || fault_env+=(GRC_ADOPT_FAULT=warm-off)
			G8RE_VIEWER_PROTOCOL=11 run_g8re_b "$leg" "$FIXTURE_DIR" "$G8RE_TEX_HTR_K1" \
				"$G8RE_TEX_HTR_CYCLE" "$G8RE_TEX_HTR_QUIT" "${G8RE_TEX_WARM_ENV[@]}" "${fault_env[@]}"
		done
	fi
	if g8re_selected float-hold; then run_g8re_float_hold; fi
	if g8re_selected float-recover; then run_g8re_float_recover; fi
}

# ------------------------------------------------------------------------------------- g8tdr
# TDR: GRT1 texture bodies are zstd-coded at rest where they are built.
# Every leg under g8tdr/. The captures are /9 with the stock delivery (passthrough: a block variant
# beside each host-decoded RGBA8 texture); the live host is /11 (the null receiver speaks /11 with
# live_coding, and /11 keeps the /9 block variants), two texture workers (min bytes at its default).
G8TDR_ENV=(GRC_STREAM_VERSION=9 GRC_TEXTURE_DECODE=engine)
G8TDR_LIVE_ENV=(GRC_STREAM_VERSION=11 GRC_TEXTURE_DECODE=engine GRC_TEXTURE_WORKERS=2 GRC_HOOK_LOG=on)
G8TDR_LIVE_QUIT=600

run_import_g8tdr() {
	echo "run-gate8: g8tdr import (gate8-tex sources and fixture)"
	LEG_ENV=()
	run_headless "$OUT/g8tdr/import/tex-sources" none -- mise exec -- godot --headless --path "$FIXTURE_DIR" --script res://make_sources.gd
	LEG_ENV=()
	run_headless "$OUT/g8tdr/import/tex-fixture" none -- mise exec -- godot --headless --path "$FIXTURE_DIR" --import
	local leg
	for leg in tex-sources tex-fixture; do
		if [ "$(cat "$OUT/g8tdr/import/$leg/exit-code.txt")" != "0" ]; then
			echo "run-gate8: g8tdr import ($leg) failed, see $OUT/g8tdr/import/$leg/stdout.log" >&2
			exit 1
		fi
	done
}

# run_g8tdr_probe <host dir> <port>: while the live host runs, once its pins are in resources.jsonl
# (every pinned payload of this fixture is a GRT1 texture body, `payload_bytes` its identity size),
# three curl GETs of the largest: get-lan (gzip, deflate: what Chromium sends to a plain-http LAN
# host), get-zstd (Accept-Encoding: zstd) and get-identity (no Accept-Encoding). Under the default
# GRC_HTTP_ENCODING=zstd,gzip the gzip body is made on the host's sibling pool after the pin;
# get-lan goes first, as a browser's cold GET does, and is answered with gzip either way: chunked
# while the encode runs, with Content-Length once it is made. The hash goes to get.hash.
run_g8tdr_probe() {
	local host="$1" port="$2" i=0 hash="" log="$1/evidence/resources.jsonl"
	while [ "$i" -lt 600 ] && [ -z "$hash" ]; do
		if grep -q '"op":"pin"' "$log" 2>/dev/null; then
			# one second for the rest of the first pin batch, then the largest
			sleep 1
			hash="$(jq -rs '[.[] | select(.op == "pin")] | max_by(.payload_bytes) | .hash' "$log" 2>/dev/null)"
			[ "$hash" = null ] && hash=""
		fi
		[ -z "$hash" ] && sleep 0.05
		i=$((i + 1))
	done
	if [ -z "$hash" ]; then
		echo "no pin line in resources.jsonl within 30 s" >"$host/get.error"
		return 0
	fi
	echo "$hash" >"$host/get.hash"
	local url="http://127.0.0.1:$port/resources/sha256/$hash"
	curl -s --max-time 10 -H 'Accept-Encoding: gzip, deflate' -D "$host/get-lan.headers" -o "$host/get-lan.body" "$url" ||
		echo "curl failed: $?" >"$host/get-lan.error"
	curl -s --max-time 10 -H 'Accept-Encoding: zstd' -D "$host/get-zstd.headers" -o "$host/get-zstd.body" "$url" ||
		echo "curl failed: $?" >"$host/get-zstd.error"
	curl -s --max-time 10 -D "$host/get-identity.headers" -o "$host/get-identity.body" "$url" ||
		echo "curl failed: $?" >"$host/get-identity.error"
}

# run_g8tdr_live <name> <probe 0|1> <env word...>: g8tdr/<name>/host, a live gate8-tex host (no file
# sink, so no store index) and lib/null-receiver.ts as its viewer (viewer/null-receiver.json).
run_g8tdr_live() {
	local name="$1" probe="$2" host="$OUT/g8tdr/$1/host" waited=0 port=""
	shift 2
	local viewer="$OUT/g8tdr/$name/viewer"
	mkdir -p "$host/evidence" "$viewer"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$host/evidence" GRC_LIVE_LISTEN=127.0.0.1:0 "${G8TDR_LIVE_ENV[@]}" "$@"
		RS_FIXTURE_QUIT_FRAME="$G8TDR_LIVE_QUIT" RS_FIXTURE_STEP_LOG="$host/steps.jsonl"
	)
	start_headless_bg "$host" -- "$BINARY" --headless --max-fps 60 --path "$FIXTURE_DIR"
	local pid="$BG_PID"
	[ -n "$pid" ] || return 0
	while [ "$waited" -lt 400 ] && [ ! -s "$host/evidence/live.json" ] && kill -0 "$pid" 2>/dev/null; do
		sleep 0.05
		waited=$((waited + 1))
	done
	if grep -q '"status": "listening"' "$host/evidence/live.json" 2>/dev/null; then
		port="$(sed -n 's/^ *"port": \([0-9][0-9]*\),*$/\1/p' "$host/evidence/live.json")"
	fi
	if [ -z "$port" ]; then
		echo "the live host is not listening (see g8tdr/$name/host/evidence/live.json)" >"$viewer/skipped.txt"
	else
		local probe_pid=""
		if [ "$probe" = 1 ]; then
			run_g8tdr_probe "$host" "$port" &
			probe_pid=$!
		fi
		(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/lib/null-receiver.ts" \
			--url "ws://127.0.0.1:$port/render-stream" --out "$viewer" --protocol 11 --window 1 \
			--timeout-s 90 >"$viewer/stdout.log" 2>&1)
		echo "$?" >"$viewer/exit.txt"
		[ -z "$probe_pid" ] || wait "$probe_pid" 2>/dev/null || true
	fi
	finish_bg "$host" "$pid" "$HEADLESS_TIMEOUT_S"
}

run_g8tdr() {
	run_import_g8tdr
	local g="$OUT/g8tdr"
	echo "run-gate8: g8tdr sync/capture (/9, GRC_TEXTURE_DECODE=engine, stock delivery and coding)"
	RECORDING_NAME=recording.rs9
	PATCH_RECORDING_NAME=recording-patch.rs9
	run_capture_g8htr_tex "$g/sync/capture" "${G8TDR_ENV[@]}"
	echo "run-gate8: g8tdr sync-off/capture (the same, GRC_HTTP_ENCODING=off: nothing coded at rest)"
	run_capture_g8htr_tex "$g/sync-off/capture" "${G8TDR_ENV[@]}" GRC_HTTP_ENCODING=off
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8
	echo "run-gate8: g8tdr live/host (/11, GRC_TEXTURE_WORKERS=2, null receiver, three GETs of the largest texture)"
	run_g8tdr_live live 1
	echo "run-gate8: g8tdr sabotage-at-rest-keep-identity/host (GRC_AT_REST_FAULT=keep-identity)"
	run_g8tdr_live sabotage-at-rest-keep-identity 0 GRC_AT_REST_FAULT=keep-identity
}

# ------------------------------------------------------------------------------------- g8hint
# render-stream-15.md: resource hints and the texture size override on fixtures/hint-scene, armed
# late (GRC_ARM_DEFER_FRAMES=K-1, GRC_ADOPT=arm: the pre-arm textures reach the warm pass). Every
# leg under g8hint/. The captures are headless; the reference and the replay receivers render.
G8HINT_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/hint-scene"
G8HINT_ARM_FRAME=10
G8HINT_LATE_ENV=(GRC_TEXTURE_DECODE=engine GRC_ADOPT=arm GRC_ARM_DEFER_FRAMES=$((G8HINT_ARM_FRAME - 1))
	RS_FIXTURE_ARM_FRAME="$G8HINT_ARM_FRAME")
G8HINT_ENV=(GRC_STREAM_VERSION=15 "${G8HINT_LATE_ENV[@]}")
G8HINT_SABOTAGES=(hint-unknown-hash hint-early-unhint hint-edited-path)

run_import_g8hint() {
	echo "run-gate8: g8hint import (hint-scene sources and fixture, receiver)"
	LEG_ENV=()
	run_headless "$OUT/g8hint/import/sources" none -- mise exec -- godot --headless --path "$G8HINT_FIXTURE_DIR" --script res://make_sources.gd
	LEG_ENV=()
	run_headless "$OUT/g8hint/import/fixture" none -- mise exec -- godot --headless --path "$G8HINT_FIXTURE_DIR" --import
	LEG_ENV=()
	run_headless "$OUT/g8hint/import/receiver" none -- mise exec -- godot --headless --path "$RECEIVER_DIR" --import
	local leg
	for leg in sources fixture receiver; do
		if [ "$(cat "$OUT/g8hint/import/$leg/exit-code.txt")" != "0" ]; then
			echo "run-gate8: g8hint import ($leg) failed, see $OUT/g8hint/import/$leg/stdout.log" >&2
			exit 1
		fi
	done
}

# run_capture_g8hint <dir> <env word...>: a headless file-sink capture of the fixture (full and
# patch sinks, the store at <dir>/store).
run_capture_g8hint() {
	local dir="$1"
	shift
	mkdir -p "$dir"
	CAPTURE_FIXTURE_DIR="$G8HINT_FIXTURE_DIR"
	CAPTURE_EXTRA_ENV=("$@" RS_FIXTURE_TEXTURE_LOG="$dir/textures.jsonl")
	run_capture "$dir" "" none
}

# run_g8hint_probe <host dir> <port> <pid> <hint mode>: while the live host runs, a GET for every hint its
# evidence/hints.jsonl logs on a live connection, as soon as the line appears (the host flushes
# each line). One probe.jsonl line per hash with the HTTP status and the body's SHA-256.
# The on-mode control also samples whether the connection unhinted before the request.
run_g8hint_probe() {
	local host="$1" port="$2" pid="$3" mode="$4" log="$1/evidence/hints.jsonl" out="$1/probe.jsonl"
	local -A seen=()
	local hash sink status sha unhinted rounds=0
	: >"$out"
	while kill -0 "$pid" 2>/dev/null && [ "$rounds" -lt 6000 ]; do
		rounds=$((rounds + 1))
		if [ -s "$log" ]; then
			while read -r hash sink; do
				[ -n "$hash" ] && [ -z "${seen[$hash]:-}" ] || continue
				seen[$hash]=1
				rm -f "$host/probe.body"
				unhinted=""
				if [ "$mode" = on ]; then
					unhinted=',"unhinted_before":false'
					if jq -es --arg h "$hash" --arg sink "$sink" \
						'map(select(.hash == $h and .sink == $sink and (.op == "hint" or .op == "unhint")))
						| last | .op == "unhint"' "$log" >/dev/null 2>&1; then
						unhinted=',"unhinted_before":true'
					fi
				fi
				status="$(curl -s --max-time 5 -o "$host/probe.body" -w '%{http_code}' \
					"http://127.0.0.1:$port/resources/sha256/$hash" 2>/dev/null)" || true
				[[ "$status" =~ ^[0-9]{3}$ ]] || status=000
				sha=""
				[ ! -f "$host/probe.body" ] || sha="$(sha256sum "$host/probe.body" | awk '{print $1}')"
				printf '{"hash":"%s","status":%d,"sha256":"%s"%s}\n' \
					"$hash" "$((10#$status))" "$sha" "$unhinted" >>"$out"
			done < <(jq -r 'select(.op == "hint" and (.sink | startswith("live:"))) | [.hash, .sink] | @tsv' "$log" 2>/dev/null)
		fi
		sleep 0.02
	done
	rm -f "$host/probe.body"
}

# run_g8hint_live <dir> <hint mode> [env word...]: the fixture as a live /15 host (no file sink) holding its
# first armed publish for the receiver's hello, the native receiver at
# RS_RECEIVER_PROTOCOL=15 (headless, so it fetches what transactions name and ignores the hints),
# and the probe beside them.
run_g8hint_live() {
	local host="$1/host" recv="$1/receiver" mode="$2" waited=0 port="" pid
	shift 2
	mkdir -p "$host/evidence" "$recv"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$host/evidence" GRC_LIVE_LISTEN=127.0.0.1:0 GRC_LIVE_AWAIT_HELLO_MS=20000
		GRC_VALIDATION_LOG=on "${G8HINT_ENV[@]}" GRC_RESOURCE_HINTS="$mode" RS_FIXTURE_STEP_LOG="$host/steps.jsonl"
		RS_FIXTURE_TEXTURE_LOG="$host/textures.jsonl" "$@"
	)
	start_headless_bg "$host" -- "$BINARY" --headless --max-fps 60 --path "$G8HINT_FIXTURE_DIR"
	pid="$BG_PID"
	[ -n "$pid" ] || return 0
	while [ "$waited" -lt 600 ] && kill -0 "$pid" 2>/dev/null; do
		if grep -q '"status": "listening"' "$host/evidence/live.json" 2>/dev/null; then
			port="$(sed -n 's/^ *"port": \([0-9][0-9]*\),*$/\1/p' "$host/evidence/live.json")"
			[ -n "$port" ] && break
		fi
		sleep 0.05
		waited=$((waited + 1))
	done
	if [ -z "$port" ]; then
		echo "the live host is not listening (see g8hint/live/host/evidence/live.json)" >"$recv/skipped.txt"
	else
		run_g8hint_probe "$host" "$port" "$pid" "$mode" &
		local probe_pid=$!
		LEG_ENV=(
			RS_RECEIVER_MODE=live RS_RECEIVER_URL="ws://127.0.0.1:$port/render-stream" RS_RECEIVER_PROTOCOL=15
			RS_RECEIVER_OUT="$recv/applied.json" RS_RECEIVER_CACHE_DIR="$recv/cache"
		)
		start_headless_bg "$recv" -- "$BINARY" --headless --path "$RECEIVER_DIR"
		[ -n "$BG_PID" ] && finish_bg "$recv" "$BG_PID" "$HEADLESS_TIMEOUT_S"
		wait "$probe_pid" 2>/dev/null || true
	fi
	finish_bg "$host" "$pid" "$HEADLESS_TIMEOUT_S"
}

run_g8hint() {
	run_import_g8hint
	local g="$OUT/g8hint" s
	RECORDING_NAME=recording.rs15
	PATCH_RECORDING_NAME=recording-patch.rs15
	echo "run-gate8: g8hint honest/capture (/15, armed at $G8HINT_ARM_FRAME, GRC_ADOPT=arm)"
	# On mode ignores the list and still hints all eligible textures.
	run_capture_g8hint "$g/honest/capture" "${G8HINT_ENV[@]}" GRC_RESOURCE_HINTS=on \
		GRC_RESOURCE_HINT_PATHS=res://hint/p1.tres
	for s in "${G8HINT_SABOTAGES[@]}"; do
		echo "run-gate8: g8hint sabotage-$s/capture (GRC_HINT_SABOTAGE=$s)"
		run_capture_g8hint "$g/sabotage-$s/capture" "${G8HINT_ENV[@]}" GRC_HINT_SABOTAGE="$s"
	done
	echo "run-gate8: g8hint live (/15 live host, native receiver at /15, a GET per hint)"
	run_g8hint_live "$g/live" on
	echo "run-gate8: g8hint integrator (/15 live host, allowlisted warm and create textures)"
	run_g8hint_live "$g/integrator" integrator \
		GRC_RESOURCE_HINT_PATHS=res://hint/a3.tres,res://hint/a1.tres,res://hint/p3.tres,res://hint/p1.tres,res://hint/p2.tres,res://hint/missing.tres,res://hint/late.tres \
		RS_FIXTURE_LATE_PATH=1 \
		GRC_LIVE_TAP_DIR="$g/integrator/host/tap"

	RECORDING_NAME=recording.rs13
	PATCH_RECORDING_NAME=recording-patch.rs13
	echo "run-gate8: g8hint v13/capture (the same at /13: no hints, no size override)"
	run_capture_g8hint "$g/v13/capture" GRC_STREAM_VERSION=13 "${G8HINT_LATE_ENV[@]}"

	echo "run-gate8: bringing up private gamescope for g8hint's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8hint"
	legs_par_begin
	echo "run-gate8: g8hint reference (unarmed, rendered)"
	mkdir -p "$g/reference/shots"
	LEG_ENV=(RS_FIXTURE_SHOT_DIR="$g/reference/shots" RS_FIXTURE_STEP_LOG="$g/reference/steps.jsonl"
		RS_FIXTURE_ARM_FRAME="$G8HINT_ARM_FRAME")
	run_rendered "$g/reference" "$G8HINT_FIXTURE_DIR"
	echo "run-gate8: g8hint receivers (honest /15 and the /13 control)"
	RECORDING_NAME=recording.rs15
	run_rendered_receiver "$g/honest/capture" "$g/honest/receiver"
	RECORDING_NAME=recording.rs13
	run_rendered_receiver "$g/v13/capture" "$g/v13/receiver"
	legs_par_end
	gs_teardown "$OUT/gamescope-g8hint"
	GS_RUN_DIR=""
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8
}

# --------------------------------------------------------------------------------------- g8vp
# render-stream-16.md viewport surfaces on fixtures/viewport-scene. `born` arms at load (GRC_MODE=arm,
# main scene res://born.tscn); `late` loads into standby (GRC_MODE=standby, GRC_ADOPT=arm) and the
# fixture's loader arms through RenderStreamCapture.arm() at frame K, the consumer's route. Every leg
# under g8vp/<leg>/capture: /16 file sinks (both encodings, the store), steps.jsonl and the
# loader's arm.jsonl. The headless legs exercise constructor adjacency and the node route; the
# rendered legs (the private gamescope) bind proxies by render-target RID.
G8VP_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/viewport-scene"
# The directory the capture helpers write under (g8vl's reference capture lives under g8vl/).
G8VP_DIR="$OUT/g8vp"
G8VP_ARM_FRAME=12
G8VP_BORN_ENV=(GRC_STREAM_VERSION=16 GRC_UNKNOWN_ITEM=skip GRC_MODE=arm RS_FIXTURE_ARM=born)
G8VP_LATE_ENV=(GRC_STREAM_VERSION=16 GRC_UNKNOWN_ITEM=skip GRC_MODE=standby GRC_ADOPT=arm RS_FIXTURE_ARM=late
	RS_FIXTURE_ARM_FRAME="$G8VP_ARM_FRAME")

run_import_g8vp() {
	echo "run-gate8: g8vp import (viewport-scene fixture)"
	LEG_ENV=()
	run_headless "$OUT/g8vp/import/fixture" none -- mise exec -- godot --headless --path "$G8VP_FIXTURE_DIR" --import
	[ -f "$OUT/g8vp/import/fixture/skipped-by-tier.txt" ] && return 0
	if [ "$(cat "$OUT/g8vp/import/fixture/exit-code.txt")" != "0" ]; then
		echo "run-gate8: g8vp import (fixture) failed, see $OUT/g8vp/import/fixture/stdout.log" >&2
		exit 1
	fi
}

# run_capture_g8vp <leg> <born|late> <env word...>: a headless capture of the fixture at
# g8vp/<leg>/capture (born: main scene res://born.tscn).
run_capture_g8vp() {
	local dir="$G8VP_DIR/$1/capture" arm="$2" scene=""
	shift 2
	[ "$arm" = born ] && scene="res://born.tscn"
	mkdir -p "$dir"
	CAPTURE_FIXTURE_DIR="$G8VP_FIXTURE_DIR"
	CAPTURE_EXTRA_ENV=("$@" RS_FIXTURE_ARM_LOG="$dir/arm.jsonl")
	run_capture "$dir" "" none "$scene"
}

# run_capture_rendered_g8vp <leg> <born|late> <env word...>: the same capture on the rendered host
# (the private gamescope), with the fixture's own shots at each settle frame.
run_capture_rendered_g8vp() {
	local dir="$G8VP_DIR/$1/capture" arm="$2"
	shift 2
	mkdir -p "$dir/evidence" "$dir/store" "$dir/shots"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_VALIDATION_LOG=on "$@"
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/$RECORDING_NAME"
		GRC_STREAM_PATCH_OUT="$dir/$PATCH_RECORDING_NAME" GRC_RESOURCE_STORE_DIR="$dir/store"
		RS_FIXTURE_STEP_LOG="$dir/steps.jsonl" RS_FIXTURE_SHOT_DIR="$dir/shots" RS_FIXTURE_ARM_LOG="$dir/arm.jsonl"
	)
	[ "$arm" = born ] && RENDERED_EXTRA_ARGS=(res://born.tscn)
	run_rendered "$dir" "$G8VP_FIXTURE_DIR"
}

run_g8vp() {
	run_import_g8vp
	local s
	RECORDING_NAME=recording.rs16
	PATCH_RECORDING_NAME=recording-patch.rs16
	echo "run-gate8: g8vp born (/16, armed at birth)"
	run_capture_g8vp born born "${G8VP_BORN_ENV[@]}"
	echo "run-gate8: g8vp late (/16, standby, RenderStreamCapture.arm() at frame $G8VP_ARM_FRAME, GRC_ADOPT=arm)"
	run_capture_g8vp late late "${G8VP_LATE_ENV[@]}"
	echo "run-gate8: g8vp off (born, GRC_VIEWPORTS=off: the /15 typing on a /16 sink)"
	run_capture_g8vp off born "${G8VP_BORN_ENV[@]}" GRC_VIEWPORTS=off
	echo "run-gate8: g8vp sabotage-no-adjacency (born, GRC_VIEWPORT_SABOTAGE=no-adjacency)"
	run_capture_g8vp sabotage-no-adjacency born "${G8VP_BORN_ENV[@]}" GRC_VIEWPORT_SABOTAGE=no-adjacency
	for s in no-node-route wrong-order; do
		echo "run-gate8: g8vp sabotage-$s (late, GRC_VIEWPORT_SABOTAGE=$s)"
		run_capture_g8vp "sabotage-$s" late "${G8VP_LATE_ENV[@]}" GRC_VIEWPORT_SABOTAGE="$s"
	done
	RECORDING_NAME=recording.rs15
	PATCH_RECORDING_NAME=recording-patch.rs15
	echo "run-gate8: g8vp v15 (born at /15: the hooks planned, nothing live)"
	run_capture_g8vp v15 born "${G8VP_BORN_ENV[@]}" GRC_STREAM_VERSION=15
	RECORDING_NAME=recording.rs16
	PATCH_RECORDING_NAME=recording-patch.rs16

	echo "run-gate8: bringing up private gamescope for g8vp's rendered legs"
	gs_start 640 360 "$OUT/gamescope-g8vp"
	echo "run-gate8: g8vp born-rendered (/16, armed at birth, rendered host)"
	run_capture_rendered_g8vp born-rendered born "${G8VP_BORN_ENV[@]}"
	echo "run-gate8: g8vp late-rendered (/16, standby, API arm at frame $G8VP_ARM_FRAME, rendered host)"
	run_capture_rendered_g8vp late-rendered late "${G8VP_LATE_ENV[@]}"
	# The native receiver replays each capture at the settle frames to diagnose refusal.
	echo "run-gate8: g8vp born/receiver (the headless born capture, replayed rendered)"
	run_rendered_receiver "$OUT/g8vp/born/capture" "$OUT/g8vp/born/receiver"
	echo "run-gate8: g8vp born-rendered/receiver (the rendered born capture, replayed rendered)"
	run_rendered_receiver "$OUT/g8vp/born-rendered/capture" "$OUT/g8vp/born-rendered/receiver"
	echo "run-gate8: g8vp late/receiver (the headless late capture, replayed rendered)"
	run_rendered_receiver "$OUT/g8vp/late/capture" "$OUT/g8vp/late/receiver"
	echo "run-gate8: g8vp late-rendered/receiver (the rendered late capture, replayed rendered)"
	run_rendered_receiver "$OUT/g8vp/late-rendered/capture" "$OUT/g8vp/late-rendered/receiver"
	gs_teardown "$OUT/gamescope-g8vp"
	GS_RUN_DIR=""
	local core="$OUT/g8vp/client-core"
	bash "$REPO_ROOT/packages/render-stream-client/scripts/build-web.sh" "$core" \
		>"$OUT/g8vp/client-core.log" 2>&1 || return 1
	echo "run-gate8: g8vp production client replays"
	(cd "$REPO_ROOT" && quiet_run shared run-gate8:g8vp-client -- mise exec -- pnpm exec tsx --conditions=development \
		"$SCRIPT_DIR/client-replay-check.ts" --source "$OUT" --viewports --core "$core") >"$OUT/g8vp/client-run.log" 2>&1 ||
		echo "run-gate8: g8vp client replay failed (see $OUT/g8vp/client-run.log)" >&2
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8
}

# g8vl, the viewport-scene fixture live at /16 in the production browser client. The
# reference is a rendered file-sink capture of the born fixture (its own Godot shots); `on` is the
# default client, `client-off` the client with `viewports: false`.
# VS5 completes the live matrix: `late` (standby, armed through the API at frame K), `rendered`
# and `late-rendered` (the born and late hosts on the private gamescope). Every host is a live host
# holding its first publish for the receiver's hello; the scene is static from its last step, so
# every leg's final shot is judged against the reference's last step.
G8VL_LEGS=(on late rendered late-rendered client-off sabotage-viewports-on origin-refused sabotage-no-cors)

# start_g8vl_rendered_host <dir> <fixture>: the fixture's live host on the rendered host (the
# group's private gamescope, where render-target RIDs are real), in the background; sets
# LIVE_HOST_PID and LIVE_PORT as start_g8l_host does, and holds the quiet lock as
# start_headless_bg holds it for a headless live host (a gate 7 live leg's exclusive hold, or the
# shared one), released by finish_bg.
start_g8vl_rendered_host() {
	local dir="$1" opens=0
	LIVE_HOST_PID=""
	LIVE_PORT=""
	legs_sabotage_skipped "$dir" && return 0
	g8l_host_env "$dir" "$2"
	legs_par_wait
	if legs__timing_opens; then
		opens=1
		timing_leg_begin "${LEGS_TIMING_GROUP:-gate7-live}:$(legs__rel "$dir")"
	else
		legs_lock_enter "$dir"
	fi
	local -a extra=(--max-fps 60)
	[ -n "$G8L_SCENE" ] && extra+=("$G8L_SCENE")
	gs_require_live
	write_invocation "$dir" "$BINARY" --path "$G8L_PROJECT" --rendering-driver opengl3 --display-driver x11 "${extra[@]}"
	echo "DISPLAY=$GS_DISPLAY" >>"$dir/env.txt"
	GS_GODOT_ENV=("${LEG_ENV[@]}")
	gs_launch_godot "$GS_DISPLAY" "$BINARY" "$G8L_PROJECT" "$dir/stdout.log" "${extra[@]}"
	LIVE_HOST_PID="$GS_LAST_GODOT_PID"
	if [ "$opens" = 1 ]; then
		LEGS_TIMING_OPENER="$LIVE_HOST_PID"
	elif [ -z "$LEGS_TIMING_LABEL" ]; then
		LEGS_LOCK_BG+=("$LIVE_HOST_PID")
	fi
	sleep 0.3
	if [ -d "/proc/$LIVE_HOST_PID" ]; then
		gs_verify_display_ownership "$GS_DISPLAY" "$GS_PID" "$GS_SID" "$LIVE_HOST_PID" "$dir/display-ownership.json" ||
			echo "run-gate8: WARNING: $dir display ownership check failed, see display-ownership.json" >&2
	fi
	g8l_await_listening "$dir"
}

run_g8vl() {
	mkdir -p "$OUT/g8vl"
	local core="$OUT/g8vl/core"
	bash "$REPO_ROOT/packages/render-stream-client/scripts/build-web.sh" "$core" \
		>"$OUT/g8vl/core-build.log" 2>&1 || {
			echo "run-gate8: g8vl client core build failed (see $OUT/g8vl/core-build.log)" >&2
			return 1
		}
	[ -f "$OUT/g8vp/import/fixture/exit-code.txt" ] || run_import_g8vp
	local saved_dir="$G8VP_DIR" leg d fixture page_port viewports rc
	G8VP_DIR="$OUT/g8vl"
	RECORDING_NAME=recording.rs16
	PATCH_RECORDING_NAME=recording-patch.rs16
	echo "run-gate8: bringing up private gamescope for g8vl's rendered reference and hosts"
	gs_start 640 360 "$OUT/gamescope-g8vl"
	echo "run-gate8: g8vl reference (/16, armed at birth, rendered host: the Godot shots)"
	run_capture_rendered_g8vp reference born "${G8VP_BORN_ENV[@]}"
	for leg in "${G8VL_LEGS[@]}"; do
		d="$OUT/g8vl/$leg"
		legs_sabotage_skipped "$d/host" && continue
		page_port="$(legs_free_port)"
		G8L_HOST_EXTRA_ENV=(GRC_LIVE_ALLOWED_ORIGINS="http://127.0.0.1:$page_port")
		case "$leg" in
		origin-refused)
			G8L_HOST_EXTRA_ENV=(GRC_LIVE_ALLOWED_ORIGINS=http://127.0.0.1:1 GRC_LIVE_AWAIT_HELLO_MS=12000)
			;;
		sabotage-no-cors) G8L_HOST_EXTRA_ENV+=(GRC_SABOTAGE=no-cors) ;;
		esac
		viewports=on
		[ "$leg" = client-off ] && viewports=off
		fixture=vp
		case "$leg" in late | late-rendered) fixture=vp-late ;; esac
		case "$leg" in
		rendered | late-rendered)
			echo "run-gate8: g8vl $leg (rendered live host at /16, browser receiver over render-stream.16)"
			start_g8vl_rendered_host "$d/host" "$fixture"
			;;
		*)
			echo "run-gate8: g8vl $leg (headless live host at /16, browser receiver over render-stream.16)"
			start_g8l_host "$d/host" "$fixture"
			;;
		esac
		mkdir -p "$d/receiver"
		if [ -n "$LIVE_PORT" ]; then
			rc=0
			(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/client-live-check.ts" \
				--dir "$d/receiver" --port "$page_port" --ws "ws://127.0.0.1:$LIVE_PORT/render-stream" \
				--http "http://127.0.0.1:$LIVE_PORT" --core "$core" --protocol 16 \
				--viewports "$viewports" --final-shot 640x360) >"$d/receiver/stdout.log" 2>&1 || rc=$?
			echo "$rc" >"$d/receiver/exit-code.txt"
		fi
		finish_bg "$d/host" "$LIVE_HOST_PID" "$HEADLESS_TIMEOUT_S"
		LIVE_HOST_PID=""
	done
	G8L_HOST_EXTRA_ENV=()
	gs_teardown "$OUT/gamescope-g8vl"
	GS_RUN_DIR=""
	G8VP_DIR="$saved_dir"
	RECORDING_NAME=recording.rs8
	PATCH_RECORDING_NAME=recording-patch.rs8
}

# Use the same live scene and transition frames as the desktop suspension checks.
run_g8lc() {
	local d leg rc page_port frames shot_frames
	local shot_window_end=1080
	local scene="$EXPERIMENT_DIR/fixtures/gate6-scene"
	local core="$OUT/g8lc/core"
	mkdir -p "$OUT/g8lc"
	bash "$REPO_ROOT/packages/render-stream-client/scripts/build-web.sh" "$core" >"$OUT/g8lc/core-build.log" 2>&1
	LEG_ENV=()
	run_headless "$OUT/g8lc/import" none -- mise exec -- godot --headless --path "$scene" --import
	[ "$(cat "$OUT/g8lc/import/exit-code.txt")" = 0 ] || return 1
	for leg in hidden-2s hidden-30s frozen-30s reload close sabotage-no-reconnect; do
		d="$OUT/g8lc/$leg"
		legs_sabotage_skipped "$d/host" && continue
		frames="$shot_window_end"
		case "$leg" in hidden-30s | frozen-30s) frames=3180 ;; esac
		page_port="$(legs_free_port)"
		mkdir -p "$d/host/evidence" "$d/host/tap" "$d/receiver"
		LEG_ENV=(
			GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm GRC_STREAM_VERSION=12
			GRC_EVIDENCE_DIR="$d/host/evidence" GRC_LIVE_TAP_DIR="$d/host/tap"
			GRC_LIVE_LISTEN=127.0.0.1:0 GRC_LIVE_AWAIT_HELLO_MS=60000
			GRC_LIVE_ALLOWED_ORIGINS="http://127.0.0.1:$page_port" GRC_ROOT_SIZE=enforce-min-size
			RS_FIXTURE_VARIANT=animate RS_FIXTURE_TIMELINE=live RS_FIXTURE_QUIT_FRAME="$frames"
		)
		echo "run-gate8: g8lc $leg"
		start_headless_bg "$d/host" -- "$BINARY" --headless --max-fps 60 --path "$scene"
		LIVE_HOST_PID="$BG_PID"
		g8l_await_listening "$d/host"
		if [ -n "$LIVE_PORT" ]; then
			rc=0
			(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/client-live-check.ts" \
				--dir "$d/receiver" --port "$page_port" --ws "ws://127.0.0.1:$LIVE_PORT/render-stream" \
				--http "http://127.0.0.1:$LIVE_PORT" --core "$core" --protocol 12 --lifecycle "$leg") >"$d/receiver/stdout.log" 2>&1 || rc=$?
			echo "$rc" >"$d/receiver/exit-code.txt"
		fi
		finish_bg "$d/host" "$LIVE_HOST_PID" "$HEADLESS_TIMEOUT_S"
		LIVE_HOST_PID=""
	done
	# Render the same fixture timeline at the frames the client actually drew.
	shot_frames="$(python3 - "$OUT/g8lc" "$shot_window_end" <<'PY'
import json
from pathlib import Path
import sys

root = Path(sys.argv[1])
last_frame = int(sys.argv[2])
frames = set()
for path in root.glob("*/receiver/client-check.json"):
    shot = json.loads(path.read_text()).get("lifecycle", {}).get("shot")
    if shot and shot["frame"] <= last_frame:
        frames.add(shot["frame"])
print(",".join(map(str, sorted(frames))))
PY
)"
	if [ -n "$shot_frames" ]; then
		d="$OUT/g8lc/reference"
		echo "run-gate8: g8lc rendered reference at frames $shot_frames"
		mkdir -p "$d/shots"
		gs_start 640 360 "$OUT/gamescope-g8lc"
		LEG_ENV=(RS_FIXTURE_VARIANT=animate RS_FIXTURE_TIMELINE=live
			RS_FIXTURE_SHOT_FRAMES="$shot_frames" RS_FIXTURE_SHOT_DIR="$d/shots")
		run_rendered "$d" "$scene"
		gs_teardown "$OUT/gamescope-g8lc"
		GS_RUN_DIR=""
	fi
}

# Preserve the six-minute texture-churn fixture and the one MiB store budget.
run_g8soak() {
	local d leg rc page_port mode
	local scene="$EXPERIMENT_DIR/fixtures/gate6-scene"
	local core="$OUT/g8soak/core"
	mkdir -p "$OUT/g8soak"
	bash "$REPO_ROOT/packages/render-stream-client/scripts/build-web.sh" "$core" >"$OUT/g8soak/core-build.log" 2>&1
	LEG_ENV=()
	run_headless "$OUT/g8soak/import" none -- mise exec -- godot --headless --path "$scene" --import
	[ "$(cat "$OUT/g8soak/import/exit-code.txt")" = 0 ] || return 1
	for leg in soak-scene sabotage-soak-no-evict; do
		d="$OUT/g8soak/$leg"
		legs_sabotage_skipped "$d/host" && continue
		page_port="$(legs_free_port)"
		mkdir -p "$d/host/evidence" "$d/receiver"
		LEG_ENV=(
			GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm GRC_STREAM_VERSION=12
			GRC_EVIDENCE_DIR="$d/host/evidence" GRC_HOOK_LOG=off
			GRC_LIVE_LISTEN=127.0.0.1:0 GRC_LIVE_AWAIT_HELLO_MS=60000
			GRC_LIVE_ALLOWED_ORIGINS="http://127.0.0.1:$page_port" GRC_ROOT_SIZE=enforce-min-size
			RS_FIXTURE_VARIANT=animate RS_FIXTURE_TIMELINE=soak RS_FIXTURE_STEP_LOG="$d/host/steps.jsonl"
		)
		echo "run-gate8: g8soak $leg"
		start_headless_bg "$d/host" -- "$BINARY" --headless --max-fps 60 --path "$scene"
		LIVE_HOST_PID="$BG_PID"
		g8l_await_listening "$d/host"
		if [ -n "$LIVE_PORT" ]; then
			mode=on
			[ "$leg" != sabotage-soak-no-evict ] || mode=no-evict
			rc=0
			(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/client-live-check.ts" \
				--dir "$d/receiver" --port "$page_port" --ws "ws://127.0.0.1:$LIVE_PORT/render-stream" \
				--http "http://127.0.0.1:$LIVE_PORT" --core "$core" --protocol 12 --measure-s 360 --soak "$mode") >"$d/receiver/stdout.log" 2>&1 || rc=$?
			echo "$rc" >"$d/receiver/exit-code.txt"
		fi
		finish_bg "$d/host" "$LIVE_HOST_PID" 420
		LIVE_HOST_PID=""
	done
}

for group in "${GROUPS_RUN[@]}"; do
	case "$group" in
	g8vl) run_g8vl ;;
	g8lc) run_g8lc ;;
	g8soak) run_g8soak ;;
	g8htr) run_g8htr ;;
	g8tdr) run_g8tdr ;;
	g8hint) run_g8hint ;;
	g8vp) run_g8vp ;;
	g8kp) run_g8kp ;;
	g8kc) run_g8kc ;;
	g8ku) run_g8ku ;;
	g8t) run_g8t ;;
	g8f) run_g8f ;;
	g8a) run_g8a ;;
	g8h) run_g8h ;;
	g8c) run_g8c ;;
	g8ctl) run_g8ctl ;;
	g8ctsp) run_g8ctsp ;;
	g8cg) run_g8cg ;;
	g8w11) run_g8w11 ;;
	g8w11c) run_g8w11c ;;
	g8mm) run_g8mm ;;
	g8pt) run_g8pt ;;
	g8res) run_g8res ;;
	g8m) run_g8m ;;
	g8l) run_g8l ;;
	g8tag) run_g8tag ;;
	g8id14) run_g8id14 ;;
	g8tag2) run_g8tag2 ;;
	g8id) run_g8id ;;
	g8id2) run_g8id2 ;;
	g8rec1) run_g8rec1 ;;
	g8sw) run_g8sw ;;
	g8re) run_g8re ;;
	esac
done

# Checker: writes $OUT/result.json and exits non-zero unless gate_passed.
echo "run-gate8: running checker"
cd "$REPO_ROOT"
legs_run_checker mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/check-gate8.ts" --out "$OUT"
