#!/usr/bin/env python3
"""Prepare an isolated profiling library; summarize its rendered resources-probe traces.

prepare OUT emits copied sources and a CMake wrapper. Configure OUT/build and build only
render_stream_capture under quiet.sh shared. Pass OUT/build/render_stream_capture.gdextension
as probe-capture-attach.sh --resources --extension. The production sources stay untouched.
Run at least three fresh probes, recording load/GPU utilization alongside each run, then
report RUN... to summarize each resident arm. This diagnostic includes tracing overhead;
use its results as upper bounds under the recorded load, never as an idle timing budget.
census RUN... reads uninstrumented census/staging counters for resident arms or a census-only probe.
Resident runs also report the API-call timings for their three arms.
materials RUN... reads arm_ns and the exclusive phase counters from ordinary resource results.
prepare-shaders PROJECT copies gate8-mat with a rendered first-arm/re-arm/re-attach driver.
shaders RUN... reports those arms' phase counters and SHA-256 of every adopted shader's code.
It requires zero refusals on Forward+; GL permits only texture/not-2d-unproven refusals.
Multiple runs compare refusal family/reason/dependents per arm against the first run of
each renderer, ignoring process-local RIDs and frame numbers. Pass A then B for parity.
The in-flight/default-texture times are subsets of the texture phases, not additional phases.
frames RUN... reports the worst three attached callbacks with inclusive phase timings and
the callback time outside those phases. In particular, hello-wait is fixture synchronization,
not adoption work. Frame numbers are capture callback numbers, not the fixture's process ticks.
MB is decimal logical payload: image source data, multimesh floats, mesh buffers, shader UTF-8
and material Variant slots (24 bytes each). Descriptor metadata is excluded from the byte count.
The resources fixture uses inline material values/RIDs; heap payloads reject the measurement.
The total unions arm/callback/materialize wall spans through first publication and subtracts
the explicitly timed browser-hello wait. It includes tracing/descheduling and fixed setup cost;
ms/MB on these small resources is not a bandwidth or large-texture scaling estimate.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("mode", choices=("prepare", "report", "frames", "materials", "census", "prepare-shaders", "shaders"))
parser.add_argument("paths", nargs="+", type=Path)
args = parser.parse_args()
root = Path(__file__).resolve().parents[3]
cap = root / "render-stream/capture"
if args.mode == "prepare-shaders":
    assert len(args.paths) == 1
    dest = args.paths[0]
    shutil.copytree(root / "render-stream/fixtures/gate8-mat", dest,
                    ignore=shutil.ignore_patterns(".godot"))
    (dest / "loader.gd").write_text('''extends Node
## Runner-owned driver for the unmodified gate8-mat scene.
var arm_frame: int = 12
var _api: Object
var _out: String
var _frame: int = 0
var _since: int = 0
var _round: int = 0
var _phase: String = "before-load"

func _ready() -> void:
\t_out = OS.get_environment("RS_SHADER_PROBE_OUT")

func _invoke(method: String) -> void:
\tvar status: int = _api.call(method, {"linger_ms": 0} if method == "disarm" else {})
\tif status != OK:
\t\tpush_error("shader probe: %s returned %d" % [method, status])
\t\tget_tree().quit(1)

func _armed(info: Dictionary) -> void:
\t_phase = "streaming"
\t_since = _frame
\tvar file := FileAccess.open(_out.path_join("armed-%d.json" % _round), FileAccess.WRITE)
\tfile.store_string(JSON.stringify({"info": info, "state": _api.call("state")}))

func _disarmed(_info: Dictionary) -> void:
\t# Capture writes this load-lifetime file again at each disarm.
\tvar result := FileAccess.get_file_as_string(OS.get_environment("GRC_EVIDENCE_DIR").path_join("result.json"))
\tvar file := FileAccess.open(_out.path_join("result-%d.json" % _round), FileAccess.WRITE)
\tfile.store_string(result)
\t_phase = "settled"

func _arm_failed(reason: Variant) -> void:
\tpush_error("shader probe: arm failed: " + str(reason))
\tget_tree().quit(1)

func _process(_delta: float) -> void:
\t_frame += 1
\tif _phase == "before-load" and _frame == arm_frame:
\t\tvar status := GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION"))
\t\tif status != GDExtensionManager.LOAD_STATUS_OK:
\t\t\tpush_error("shader probe: extension load failed: " + str(status))
\t\t\tget_tree().quit(1)
\t\t\treturn
\t\t_api = Engine.get_singleton("RenderStreamCapture")
\t\t_api.connect("armed", _armed)
\t\t_api.connect("disarmed", _disarmed)
\t\t_api.connect("arm_failed", _arm_failed)
\t\t_invoke("attach")
\t\t_phase = "arming"
\t\t_invoke("arm")
\telif _phase == "streaming" and _frame >= _since + 24:
\t\tget_viewport().get_texture().get_image().save_png(_out.path_join("native-%d.png" % _round))
\t\t_phase = "disarming"
\t\t_invoke("disarm")
\telif _phase == "settled":
\t\tif _round == 2:
\t\t\tget_tree().quit()
\t\t\treturn
\t\tif _round == 1:
\t\t\t_invoke("detach")
\t\t_round += 1
\t\t_since = _frame
\t\t_phase = "between-arms"
\telif _phase == "between-arms" and _frame >= _since + 12:
\t\tif _round == 2:
\t\t\t_invoke("attach")
\t\t_phase = "arming"
\t\t_invoke("arm")
''')
    raise SystemExit(0)

if args.mode == "shaders":
    rows = []
    refusal_baselines = {}
    for path in args.paths:
        base = path / "shaders"
        host_log = (base / "host/stdout.log").read_text()
        if any("Vulkan" in line and "Forward+" in line for line in host_log.splitlines()):
            renderer = "forward_plus"
        elif any("OpenGL" in line and "Compatibility" in line for line in host_log.splitlines()):
            renderer = "gl_compatibility"
        else:
            raise AssertionError(f"{path}: unknown shader probe renderer")
        for index, kind in enumerate(("first-arm", "rearm", "reattach"), 1):
            evidence = base / "evidence" / (f"arm-{index}" if index > 1 else "")
            result = json.loads((base / f"result-{index - 1}.json").read_text())
            recording = "recording.rs24" + (f".arm-{index}" if index > 1 else "")
            assert Path(result["stream"]["path"]).name == recording, f"{path}: stale {kind} result"
            stats = result["stream"]["gate8"]["adopt_stats"]["material_adoption"]
            parts = ("get_code", "temp_setup", "temp_set_code", "temp_get_rid", "temp_free",
                     "adopt", "defaults")
            subphases = [f"arm_shader_{part}_ns" for part in parts]
            if all(field in stats for field in subphases):
                assert sum(stats[field] for field in subphases) == stats["arm_shader_preprocessed_ns"], (
                    f"{path}: shader sub-phases do not sum to preprocessed time for {kind}")
            assert (base / f"armed-{index - 1}.json").is_file(), f"{path}: missing {kind}"
            assert (base / f"native-{index - 1}.png").is_file(), f"{path}: missing rendered {kind}"
            store = base / (f"store.arm-{index}" if index > 1 else "store")
            shaders = []
            for payload in sorted(store.rglob("*")):
                if not payload.is_file():
                    continue
                data = payload.read_bytes()
                if data[:8] != b"GRP1\r\n\x1a\n":
                    continue
                meta_len, = struct.unpack_from("<I", data, 8)
                code = data[12 + meta_len:]
                name = ("rel" if b"rel_tinted" in code else "main" if b"instance uniform" in code
                        else "spare" if b"tinted(" in code else "builtin")
                shaders.append(dict(name=name, payload_sha256=hashlib.sha256(data).hexdigest(),
                                    code_sha256=hashlib.sha256(code).hexdigest(), code_bytes=len(code)))
            assert {shader["name"] for shader in shaders} >= {"main", "rel", "spare"}, (
                f"{path}: missing gate8-mat shader payloads for {kind}")
            load_1min = float((base / "loadavg.txt").read_text().split()[0])
            refusals = json.loads((evidence / "refusals.json").read_text())["records"]
            assert stats["shaders_include_refused"] == 0, f"{path}: shader include refusal for {kind}"
            for refusal in refusals:
                assert (renderer == "gl_compatibility" and refusal["family"] == "texture"
                        and refusal["reason"] == "not-2d-unproven"), (
                    f"{path}: unexpected refusal for {renderer} {kind}: {refusal}")
            # Preserve multiplicity and dependents; only process-local RID/frame facts differ.
            signature = sorted(json.dumps({key: refusal[key] for key in ("family", "reason", "dependents")},
                                          sort_keys=True) for refusal in refusals)
            reference_path, reference = refusal_baselines.setdefault((renderer, kind), (path, signature))
            assert signature == reference, (
                f"{path}: refusal set differs for {renderer} {kind} from {reference_path}: "
                f"{signature} != {reference}")
            rows.append(dict(run=str(path.resolve()), renderer=renderer, arm=index, kind=kind,
                             load_1min=load_1min, **stats,
                             shader_payloads=shaders, refusals=refusals))
    print(json.dumps({"shader_adoption": rows}, indent=2))
    raise SystemExit(0)

if args.mode == "census":
    # Ordinary, uninstrumented resource probes. Frame intervals include synchronization;
    # staged_max_frame_ms isolates the census/texture drain from the browser hello wait.
    runs = []
    for path in args.paths:
        resident = path / "resident"
        single_arm = not resident.exists()
        state_path = path / "census-run-state.json"
        run_state = json.loads(state_path.read_text()) if state_path.exists() else None
        timing_path = resident / "api-timing.jsonl"
        timings = [json.loads(line) for line in timing_path.read_text().splitlines()] if timing_path.exists() else []
        sources = [(index, resident / f"resource-result-{index}.json") for index in range(3)]
        if single_arm:
            sources = [(0, path / "g8mm/capture/evidence/result.json")]
        for index, result_path in sources:
            result = json.loads(result_path.read_text())
            adoption = result["stream"]["gate8"]["adopt_stats"]
            resources = adoption["resources"]
            stage = adoption["staged"]
            frames_path = resident / f"adoption-frames-{index}.json"
            frames = [] if single_arm else json.loads(frames_path.read_text())["frames"]
            calls = {row["method"]: row["elapsed_us"] / 1000 for row in timings if row["round"] == index}
            census_ns = resources["census_ns"]
            slices = resources.get("census_slices", int(census_ns > 0))
            runs.append(dict(run=str(path.resolve()), arm=index, run_state=run_state, api_ms=calls,
                             max_arming_interval_ms=max((f["interval_us"] / 1000 for f in frames
                                                        if f["phase"] == "arming"), default=0),
                             staged_max_frame_ms=stage["max_frame_us"] / 1000,
                             census_ns=census_ns, census_ms=census_ns / 1e6, census_slices=slices,
                             census_slice_max_ns=resources.get("census_slice_max_ns", 0),
                             census_unit_max_ns=resources.get("census_unit_max_ns", 0),
                             census_listing_mode=resources.get("census_listing_mode", "list_directory" if census_ns else ""),
                             census_imported_hits=resources.get("census_imported_hits"),
                             result_counters={key: value for key, value in resources.items()
                                              if key in ("cache_paths", "fonts", "cached_compressed", "textures")
                                              or key.startswith("refused_") or key.endswith("_refused")},
                             census_mean_slice_ms=census_ns / slices / 1e6 if slices else 0,
                             census_slice_max_ms=resources.get("census_slice_max_ns", 0) / 1e6,
                             census_unit_max_ms=resources.get("census_unit_max_ns", 0) / 1e6,
                             census_unit_max_kind=resources.get("census_unit_max_kind", ""),
                             census_unit_max_path=resources.get("census_unit_max_path", ""),
                             census_unit_max_entries=resources.get("census_unit_max_entries", 0),
                             arm_to_first_publish_ms=stage["arm_to_first_publish_us"] / 1000))
    print(json.dumps({"label": "resource probe shape; frame intervals include synchronization", "arms": runs}, indent=2))
    raise SystemExit(0)

if args.mode == "materials":
    # Read ordinary result.json counters; no tracing library or profiling overhead is needed.
    # Baselines without phase counters still contribute arm_ns and their existing counts.
    phases = ("tag_node_map", "resolve_pending", "shader_cached", "shader_readback",
              "shader_preprocessed", "material_params", "instance_params", "texture_warm",
              "texture_queued", "texture_other")
    rows = []
    for path in args.paths:
        for index, kind in enumerate(("first-arm", "rearm", "reattach")):
            result = json.loads((path / f"resident/resource-result-{index}.json").read_text())
            stats = result["stream"]["gate8"]["adopt_stats"]["material_adoption"]
            row = dict(run=str(path.resolve()), arm=index, kind=kind, **stats)
            fields = [f"arm_{phase}_ns" for phase in phases]
            if all(field in stats for field in fields):
                total = sum(stats[field] for field in fields)
                assert abs(total - stats["arm_ns"]) <= stats["arm_ns"] * .05, (
                    f"{path}: arm {index} exclusive phase sum differs from arm_ns by over 5%")
                row["phase_sum_ns"] = total
            rows.append(row)
    print(json.dumps({"material_adoption": rows}, indent=2))
    raise SystemExit(0)

if args.mode in ("report", "frames"):
    def union_ns(spans):
        end = 0
        total = 0
        for lo, hi in sorted(spans):
            total += max(0, hi - max(lo, end))
            end = max(end, hi)
        return total

    runs = []
    for path in args.paths:
        if args.mode == "frames":
            rows = [json.loads(line.removeprefix("GRC_HITCH "))
                    for line in (path / "resident/host/stdout.log").read_text().splitlines()
                    if line.startswith("GRC_HITCH ")]
            frames = sorted((r for r in rows if r["kind"] == "callback"),
                            key=lambda r: r["end_ns"] - r["start_ns"], reverse=True)[:3]
            assert len(frames) == 3, f"{path}: expected at least three profiled callbacks"
            for frame in frames:
                children = [r for r in rows if r["kind"] not in ("callback", "first-publication")
                            and frame["start_ns"] <= r["start_ns"]
                            and r["end_ns"] <= frame["end_ns"]]
                spans = {}
                for row in children:
                    spans[row["kind"]] = spans.get(row["kind"], 0) + row["end_ns"] - row["start_ns"]
                total = frame["end_ns"] - frame["start_ns"]
                runs.append(dict(run=str(path.resolve()), frame=frame["frame"],
                                 callback_us=total / 1000,
                                 excluding_hello_us=(total - spans.get("hello-wait", 0)) / 1000,
                                 spans_us={key: value / 1000 for key, value in spans.items()},
                                 outside_spans_us=(total - union_ns(
                                     [(r["start_ns"], r["end_ns"]) for r in children])) / 1000))
            continue
        for name in ("resident-result.json", "resources-result.json"):
            result = json.loads((path / "resident" / name).read_text())
            assert result["status"] == "pass", f"{path}: {name} failed"
        groups = []
        for line in (path / "resident/host/stdout.log").read_text().splitlines():
            if not line.startswith("GRC_HITCH "):
                continue
            row = json.loads(line.removeprefix("GRC_HITCH "))
            if row["kind"] == "arm-start":
                groups.append([])
            groups[-1].append(row)
        assert len(groups) == 3, f"{path}: expected three arms"
        for index, rows in enumerate(groups):
            assert not any(r["kind"] == "unsupported-material-payload" for r in rows), (
                f"{path}: unsupported material payload; extend byte accounting before measuring"
            )
            publication = [r for r in rows if r["kind"] == "first-publication"]
            assert len(publication) == 1, f"{path}: arm {index} did not publish"
            arm = [r for r in rows if r["kind"] == "arm"]
            assert len(arm) == 1
            readbacks = [r for r in rows if r["kind"].startswith("readback-")]
            assert any(r["kind"] == "readback-texture" for r in readbacks)
            parts = {}
            for row in readbacks + [r for r in rows if r["kind"] == "mesh-bytes"]:
                key = row["kind"].removeprefix("readback-")
                parts[key] = parts.get(key, 0) + row["bytes"]
            byte_count = sum(parts.values())
            # Spans nest (materialize can recurse or run inside arm/callback): count their union.
            spans = [(r["start_ns"], r["end_ns"]) for r in rows
                     if r["kind"] in ("arm", "callback", "materialize")]
            wait = sum(r["end_ns"] - r["start_ns"] for r in rows if r["kind"] == "hello-wait")
            total_ms = (union_ns(spans) - wait) / 1e6
            arm_ms = (arm[0]["end_ns"] - arm[0]["start_ns"]) / 1e6
            ready = json.loads((path / f"resident/ready-{index}.json").read_text())
            runs.append(dict(run=str(path.resolve()), arm=index, arm_ms=arm_ms,
                             api_arm_ms=ready["info"]["arm_ms"],
                             first_publish_adoption_ms=total_ms - arm_ms,
                             total_ms=total_ms, readback_bytes=byte_count,
                             readback_MB=byte_count / 1e6, bytes_by_kind=parts,
                             getter_ms=sum(r["end_ns"] - r["start_ns"] for r in readbacks) / 1e6,
                             hello_wait_ms=wait / 1e6,
                             ms_per_MB=total_ms / (byte_count / 1e6)))
    print(json.dumps({"label": "upper bound under recorded load",
                      "frames" if args.mode == "frames" else "arms": runs}, indent=2))
    raise SystemExit(0)

assert len(args.paths) == 1
out = args.paths[0].resolve()
out.mkdir(parents=True)
header = r'''#pragma once
#include <chrono>
#include <cstdio>
#include <thread>
#include <cstdint>
namespace hitch {
inline thread_local bool active = false, published = false;
inline thread_local uint64_t frame = 0;
inline uint64_t now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
inline void row(const char *kind, uint64_t start, uint64_t end, uint64_t bytes = 0) {
  std::fprintf(stderr, "GRC_HITCH {\"kind\":\"%s\",\"frame\":%llu,\"start_ns\":%llu,\"end_ns\":%llu,\"bytes\":%llu}\n", kind, (unsigned long long)frame, (unsigned long long)start, (unsigned long long)end, (unsigned long long)bytes);
}
struct Span {
  const char *kind;
  uint64_t start;
  bool enabled;
  Span(const char *k) : kind(k), start(now()), enabled(active) {}
  ~Span() { if (enabled) row(kind, start, now()); }
};
struct Frame {
  Span span{"callback"};
  Frame(uint64_t f) { frame = f; }
  ~Frame() { if (active && published) { row("first-publication", span.start, now()); active = false; } }
};
template<class F> decltype(auto) call(const char *kind, F &&f) {
  Span span(kind);
  return f();
}
inline void arm() { active = true; published = false; row("arm-start", now(), now()); }
}
'''
(out/'hitch.h').write_text(header)
def source(name, edits):
    text = '#include "hitch.h"\n' + (cap/'src'/name).read_text()
    for old,new in edits:
        assert text.count(old) == 1, (name,old,text.count(old))
        text = text.replace(old,new)
    (out/name).write_text(text)
source('entry_frame.cpp', [
 ('void arm_now(const char *source) {', 'void arm_now(const char *source) {\n  hitch::arm();\n  hitch::Span hitch_arm("arm");'),
 ('void on_frame() {', 'void on_frame() {\n  hitch::Frame hitch_frame(g_state.frames_total + 1);'),
 ('void stream_publish(uint64_t frame) {', 'void stream_publish(uint64_t frame) {\n  hitch::Span hitch_publish("publish");'),
 ('    rs::adopt_frame_drain();', '    { hitch::Span span("adopt-drain"); rs::adopt_frame_drain(); }'),
 ('    if (rs::adopt_warm_poll()) {', '    if (hitch::call("warm-poll", [&] { return rs::adopt_warm_poll(); })) {'),
 ('  live_linger(false);', '  hitch::call("linger", [&] { live_linger(false); });'),
 ('#if SCENEWIRE_DEV_PATHS\n  resources_drain();\n#endif\n  live_drain(frame);',
  '#if SCENEWIRE_DEV_PATHS\n  hitch::call("resources-drain", [&] { resources_drain(); });\n#endif\n  hitch::call("live-drain", [&] { live_drain(frame); });'),
 ('    rs::mirror_instance().service_pending();', '    hitch::call("worker-delivery", [&] { rs::mirror_instance().service_pending(); });'),
 ('  hints_frame(frame);', '  hitch::call("hints", [&] { hints_frame(frame); });'),
 ('  rs::Captured snapshot = rs::mirror_snapshot(0, frame);', '  rs::Captured snapshot = hitch::call("snapshot", [&] { return rs::mirror_snapshot(0, frame); });'),
 ('  live_await_first_hello(frame);  //', '  { hitch::Span hitch_hello("hello-wait"); live_await_first_hello(frame); }  //'),
 ('    g_live.hub->on_frame_shared(frame, monotonic_ns(), shared, publish_epoch, snapshot_ns);',
  '    g_live.hub->on_frame_shared(frame, monotonic_ns(), shared, publish_epoch, snapshot_ns);\n    if (shared) hitch::published = true;'),
])
source('rs_adopt_resources.cpp', [
 ('bool materialize(std::uint64_t rid, RefKind ref, TextureProof proof, std::uint64_t item) {', 'bool materialize(std::uint64_t rid, RefKind ref, TextureProof proof, std::uint64_t item) {\n  hitch::Span hitch_materialize("materialize");'),
])
source('rs_adopt_internal.h', [
 ('  g_iface.object_method_bind_ptrcall(g_bind[id], instance, args, ret);', r'''  const bool measured = hitch::active &&
      (id == kRsTexture2dGet || id == kRsMultimeshGetBuffer || id == kRsMeshGetSurface || id == kRsShaderGetCode || id == kRsMaterialGetParam);
  const auto start = hitch::now();
  g_iface.object_method_bind_ptrcall(g_bind[id], instance, args, ret);
  const auto end = hitch::now();
  if (measured) {
    int64_t bytes = 0;
    if (id == kRsTexture2dGet) {
      void *image = g_iface.ref_get_object(ret);
      if (image) g_iface.object_method_bind_ptrcall(method_bind("Image", "get_data_size", 3905245786LL), image, nullptr, &bytes);
    } else if (id == kRsShaderGetCode) {
      bytes = g_iface.string_to_utf8_chars(ret, nullptr, 0);
    } else if (id == kRsMaterialGetParam) {
      const auto type = g_iface.variant_get_type(ret);
      // The resources fixture uses inline values and RID references, with no heap payload.
      if (type == GDEXTENSION_VARIANT_TYPE_STRING || type == GDEXTENSION_VARIANT_TYPE_ARRAY ||
          type == GDEXTENSION_VARIANT_TYPE_DICTIONARY || type >= GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY)
        hitch::row("unsupported-material-payload", start, end);
      bytes = 24; // Returned Godot Variant slot, not the referenced texture's storage.
    } else if (id == kRsMultimeshGetBuffer) {
      // Only a PackedFloat32Array return reaches here; launder the pointer so GCC does not
      // check this branch against the 8-byte RefSlot returns of the other bind ids.
      const uint8_t *packed = static_cast<const uint8_t *>(ret);
      asm("" : "+r"(packed));
      const uint8_t *cow = nullptr;
      std::memcpy(&cow, packed + 8, sizeof(cow));
      if (cow) { int64_t count = 0; std::memcpy(&count, cow - 8, 8); bytes = count * 4; }
    }
    hitch::row(id == kRsTexture2dGet ? "readback-texture" : id == kRsMultimeshGetBuffer ? "readback-multimesh" : id == kRsShaderGetCode ? "readback-shader" : id == kRsMaterialGetParam ? "readback-material" : "readback-mesh", start, end, bytes > 0 ? bytes : 0);
  }'''),
])
source('rs_adopt_textures.cpp', [
 ('    surfaces.push_back(a);', '    surfaces.push_back(a);\n    if (hitch::active) hitch::row("mesh-bytes", hitch::now(), hitch::now(), a.vertex_bytes + a.attribute_bytes + a.skin_bytes + a.index_bytes);'),
])
for piece in (cap/'src').glob('rs_adopt*.cpp'):
    if piece.name not in ('rs_adopt_resources.cpp', 'rs_adopt_textures.cpp'):
        (out/piece.name).write_bytes(piece.read_bytes())
cmake = f'''cmake_minimum_required(VERSION 3.22)
project(late_attach_hitch LANGUAGES C CXX)
add_subdirectory("{cap}" capture)
get_target_property(sources render_stream_capture SOURCES)
set(profile_sources)
foreach(source IN LISTS sources)
  if(source STREQUAL "src/entry_frame.cpp")
    list(APPEND profile_sources "{out}/entry_frame.cpp")
  elseif(source MATCHES "^src/(rs_adopt[a-z_]*[.]cpp)$")
    list(APPEND profile_sources "{out}/${{CMAKE_MATCH_1}}")
  else()
    list(APPEND profile_sources "{cap}/${{source}}")
  endif()
endforeach()
set_property(TARGET render_stream_capture PROPERTY SOURCES "${{profile_sources}}")
'''
(out/'CMakeLists.txt').write_text(cmake)
print(out)
