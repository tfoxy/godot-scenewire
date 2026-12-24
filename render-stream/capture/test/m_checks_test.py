#!/usr/bin/env python3
"""Engine-free regression tests for Mach-O import/signature gates and native result plumbing."""

import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import platform
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch


SCRIPTS = Path(__file__).resolve().parents[2] / "scripts"


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


imports = load("m_imports", SCRIPTS / "m-imports.py")
sign = load("m_sign", SCRIPTS / "m-sign.py")
runner = load("m_run", SCRIPTS / "lib/m-run.py")
planner = load("smoke_plan", SCRIPTS / "lib/smoke-plan.py")
matrix = load("remote_matrix", SCRIPTS / "lib/remote-matrix.py")


def macho(arch="arm64", names=("/usr/lib/libSystem.B.dylib",), endian="<", identity=None):
    commands = []
    entries = [(0xC, name) if isinstance(name, str) else name for name in names]
    if identity:
        entries.insert(0, (0xD, identity))
    for cmd, name in entries:
        name = name.encode() + b"\0"
        length = (24 + len(name) + 7) & ~7
        commands.append(struct.pack(endian + "6I", cmd, length, 24, 0, 0, 0)
                        + name + bytes(length - 24 - len(name)))
    header = struct.pack(endian + "8I", 0xFEEDFACF,
                         next(cpu for cpu, label in imports.ARCHES.items() if label == arch),
                         0, 6 if identity else 2, len(commands), sum(map(len, commands)), 0, 0)
    return header + b"".join(commands)


def fat(images, endian=">", wide=False):
    stride = 32 if wide else 20
    offset = 8 + stride * len(images)
    offset = (offset + 7) & ~7
    entries, payload = [], bytes(offset - 8 - stride * len(images))
    for arch, data in images:
        cpu = next(cpu for cpu, label in imports.ARCHES.items() if label == arch)
        values = (cpu, 0, offset, len(data), 3) + ((0,) if wide else ())
        entries.append(struct.pack(endian + ("IIQQII" if wide else "5I"), *values))
        padding = (-len(data)) % 8
        payload += data + bytes(padding)
        offset += len(data) + padding
    return struct.pack(endian + "II", 0xCAFEBABF if wide else 0xCAFEBABE, len(images)) + b"".join(entries) + payload


class ImportTests(unittest.TestCase):
    def test_thin_byte_orders(self):
        for endian in ("<", ">"):
            for arch in ("arm64", "x86_64"):
                with self.subTest(endian=endian, arch=arch):
                    self.assertEqual(imports.slices(macho(arch, endian=endian))[0]["arch"], arch)

    def test_all_dylib_load_commands(self):
        for command in imports.LOADS:
            with self.subTest(command=command):
                self.assertEqual(imports.slices(macho(names=[(command, "@rpath/libc++.dylib")]))[0]["imports"],
                                 ["@rpath/libc++.dylib"])

    def test_universal_formats(self):
        for endian in ("<", ">"):
            for wide in (False, True):
                with self.subTest(endian=endian, wide=wide):
                    images = [(arch, macho(arch)) for arch in ("arm64", "x86_64")]
                    self.assertEqual([s["arch"] for s in imports.slices(fat(images, endian, wide))],
                                     ["arm64", "x86_64"])

    def test_allowlist(self):
        for path in ("/usr/lib/libc++.1.dylib", "/System/Library/Frameworks/Security.framework/Security"):
            self.assertTrue(imports.allowed(path))
        for path in ("/opt/homebrew/lib/libc++.dylib", "/usr/local/lib/foo.dylib", "@rpath/libc++.dylib",
                     "@loader_path/foo.dylib", "/usr/library/foo", "/usr/lib/../../opt/foo"):
            self.assertFalse(imports.allowed(path), path)

    def test_identity_is_not_import(self):
        image = imports.slices(macho(identity="@rpath/self.dylib"))[0]
        self.assertEqual(image["identity"], "@rpath/self.dylib")
        self.assertNotIn(image["identity"], image["imports"])

    def test_disallowed_in_only_one_slice_fails_cli(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "fat"
            path.write_bytes(fat([("x86_64", macho("x86_64")),
                                  ("arm64", macho(names=[(0x80000018, "/opt/homebrew/lib/bad.dylib")]))]))
            result = subprocess.run([sys.executable, "-I", str(SCRIPTS / "m-imports.py"),
                                     "--otool", "", "--require-universal", str(path)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("/opt/homebrew/lib/bad.dylib", result.stdout)
            self.assertIn("FAIL", result.stdout)

    def test_require_universal_rejects_thin(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "thin"
            path.write_bytes(macho())
            with patch.object(sys, "argv", ["m-imports", "--otool", "", "--require-universal", str(path)]):
                self.assertEqual(imports.main(), 2)

    def test_otool_crosscheck_including_identity(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "image"
            path.write_bytes(macho(identity="@rpath/self.dylib"))
            output = "image:\n\t@rpath/self.dylib (compatibility version 1.0.0, current version 1.0.0)\n\t/usr/lib/libSystem.B.dylib (compatibility version 1.0.0, current version 1.0.0)\n"
            with patch.object(imports.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, output)) as call:
                imports.inspect(path, "otool")
                self.assertEqual(call.call_args.args[0], ["otool", "-arch", "arm64", "-L", str(path)])
            with patch.object(imports.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, "image:\n")):
                with self.assertRaisesRegex(ValueError, "otool disagreement"):
                    imports.inspect(path, "otool")

    def test_truncation_and_command_corruption_fail_closed(self):
        valid = macho()
        malformed = [valid[:n] for n in (0, 3, 20, len(valid) - 1)]
        for field, value in ((16, 2), (20, 0), (36, 7), (40, 8)):
            data = bytearray(valid)
            struct.pack_into("<I", data, field, value)
            malformed.append(data)
        for index, data in enumerate(malformed):
            with self.subTest(index=index), self.assertRaises(ValueError):
                imports.slices(data)

    def test_unterminated_name(self):
        data = bytearray(macho(names=["x" * 7]))
        data[-1] = 120
        with self.assertRaisesRegex(ValueError, "unterminated"):
            imports.slices(data)

    def test_duplicate_overlapping_and_mismatched_slices(self):
        images = [(arch, macho(arch)) for arch in ("arm64", "x86_64")]
        valid = fat(images)
        malformed = [fat([images[0], images[0]])]
        for field, value in ((28, 0x0100000C), (36, struct.unpack_from(">I", valid, 16)[0]), (24, 64)):
            data = bytearray(valid)
            struct.pack_into(">I", data, field, value)
            malformed.append(data)
        for data in malformed:
            with self.assertRaises(ValueError):
                imports.slices(data)


class PlanningTests(unittest.TestCase):
    @unittest.skipUnless(platform.system() == "Linux", "local non-Darwin dispatcher regression")
    def test_local_capture_and_milestone_sweeps_defer_macos(self):
        with tempfile.TemporaryDirectory() as directory:
            for name, extra in (("capture", []), ("milestone", ["--milestone"])):
                with self.subTest(sweep=name):
                    out = Path(directory) / name
                    env = dict(os.environ)
                    env.pop("RS_VALIDATE_STUB", None)
                    result = subprocess.run([
                        "bash", str(SCRIPTS / "validate-increment.sh"),
                        "--paths", "render-stream/capture/src/rs_platform.h",
                        "--only", "macos", "--out", str(out), *extra,
                    ], env=env, text=True, capture_output=True, timeout=30)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn("macos deferred: needs scripts/remote-validate.sh --only macos",
                                  result.stdout)
                    plan = json.loads((out / "plan.json").read_text())
                    self.assertIn("macos", [run["id"] for run in plan["runs"]])
                    summary = json.loads((out / "validate-summary.json").read_text())
                    self.assertEqual(summary["failed"], 0)
                    self.assertEqual(summary["runs"], [])
                    self.assertEqual(summary["deferred"], [{
                        "id": "macos", "reason": "needs scripts/remote-validate.sh --only macos",
                    }])
                    self.assertFalse((out / "macos").exists(), "native runner must not launch")

    @unittest.skipUnless(platform.system() == "Linux", "explicit non-Darwin build refusal")
    def test_explicit_macos_build_still_refuses_linux(self):
        result = subprocess.run(["bash", str(SCRIPTS / "build-capture.sh"), "--target", "macos"],
                                text=True, capture_output=True, timeout=10)
        self.assertEqual(result.returncode, 2)
        self.assertIn("--target macos requires a macOS host", result.stderr)

    @unittest.skipUnless(platform.system() == "Linux", "Linux local dispatcher stubs")
    def test_dispatcher_stubs_still_run_and_preserve_failures(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            stub = root / "stub.sh"
            for rc in (0, 7):
                with self.subTest(rc=rc):
                    stub.write_text(f'exit {rc}\n')
                    out = root / str(rc)
                    result = subprocess.run([
                        "bash", str(SCRIPTS / "validate-increment.sh"),
                        "--paths", "render-stream/capture/src/rs_platform.h",
                        "--only", "macos", "--out", str(out),
                    ], env={**os.environ, "RS_VALIDATE_STUB": str(stub)},
                        text=True, capture_output=True, timeout=30)
                    self.assertEqual(result.returncode, int(rc != 0), result.stdout + result.stderr)
                    summary = json.loads((out / "validate-summary.json").read_text())
                    self.assertEqual(summary["deferred"], [])
                    self.assertEqual(summary["failed"], int(rc != 0))
                    self.assertEqual([(row["id"], row["rc"]) for row in summary["runs"]],
                                     [("macos", str(rc))])

    def test_macos_toolchain_reaches_native_plan(self):
        mapping = json.loads((SCRIPTS / "smoke-map.json").read_text())
        plan = planner.plan(mapping, ["render-stream/capture/cmake/macos.cmake"],
                            str(SCRIPTS.parents[1]), only="macos")
        self.assertIn({"id": "macos", "kind": "macos", "phase": "setup"}, plan["runs"])
        self.assertIn("macos", mapping["remote"]["capable"])

    def test_macos_native_live_swap_and_equivalence_plans(self):
        for enabled in (False, True):
            total = 9 if enabled else 5
            for det in ([], [3, 1]):
                with self.subTest(arm64=enabled, determinism=det), patch.object(matrix, "MACOS_ARM64", enabled, create=True):
                    plan = matrix.expand(["macos"], determinism=det, table={})
                    self.assertEqual(plan["include"], [])
                    self.assertEqual(plan["shards"], {"macos": total})
                    mixed = matrix.expand(["macos", "capture-build"], determinism=det, table={})
                    self.assertTrue(mixed["include"])
                    self.assertTrue(all(job["id"] == "capture-build" for job in mixed["include"]))
                    self.assertEqual(mixed["shards"]["macos"], total)

    def test_merge_requires_native_live_and_swap_architectures_and_equivalence(self):
        for enabled in (False, True):
            with tempfile.TemporaryDirectory() as directory, patch.object(matrix, "MACOS_ARM64", enabled, create=True):
                root = Path(directory)
                remote = root / "remote.json"
                plan = matrix.expand(["macos"], table={})
                remote.write_text(json.dumps(plan))
                jobs = []
                names = ["x86_64", "off-x86_64", "live-x86_64", "swap-x86_64", "equivalence"]
                if enabled:
                    names += ["arm64", "off-arm64", "live-arm64", "swap-arm64"]
                for name in names:
                    job = root / name
                    job.mkdir()
                    row = {"id": "macos", "phase": "setup", "rc": "0", "wall_s": 12,
                           "lock_wait_s": 0, "lock_hold_s": 0, "lock": {}, "lock_summaries": 0,
                           "skipped_by_tier": 0, "skipped_remote": [], "skipped_remote_groups": [],
                           "unavailable": [], "known_flakes": [], "failing": []}
                    (job / "validate-summary.json").write_text(json.dumps({"partial": True, "runs": [row]}))
                    jobs.append(str(job))
                selections = [(jobs, 0, "0")]
                selections.extend((jobs[:n], 1, "missing") for n in range(len(jobs)))
                selections.extend((jobs[:i] + jobs[i + 1:], 1, "missing") for i in range(len(jobs)))
                for selected, expected_rc, expected_row_rc in selections:
                    with self.subTest(arm64=enabled, jobs=selected):
                        result = subprocess.run([sys.executable, "-I", str(SCRIPTS / "lib/validate-summary.py"),
                            "--merge", "--out", str(root / "merged"), "--expect", "macos", "--remote-json",
                            str(remote), *selected], capture_output=True, text=True)
                        self.assertEqual(result.returncode, expected_rc, result.stdout + result.stderr)
                        summary = json.loads((root / "merged/validate-summary.json").read_text())
                        self.assertEqual(len(summary["runs"]), 1)
                        row = summary["runs"][0]
                        self.assertEqual(row["rc"], expected_row_rc)
                        self.assertEqual(summary["failed"], expected_rc)
                        self.assertEqual(summary["remote"]["suspended"], plan["suspended"])
                        if enabled:
                            self.assertNotIn("suspended", row)
                            self.assertNotIn("NOT RUN (suspended)", result.stdout)
                        else:
                            self.assertEqual(row["suspended"], plan["suspended"]["macos"])
                            self.assertEqual(len(row["suspended"]), 5)
                            self.assertIn("NOT RUN (suspended): macos-arm64, macos-off-arm64, macos-live-arm64, macos-swap-arm64, macos-equiv (arm64 comparison)", result.stdout)
                        if not expected_rc:
                            self.assertEqual(len(row["shards"]), len(names))


class SignatureAndRunnerTests(unittest.TestCase):
    def test_sign_verifies_every_architecture(self):
        with patch.object(sign.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, "", "")) as call:
            self.assertEqual(sign.verify("image", "codesign")["rc"], 0)
            self.assertEqual(call.call_args.args[0], ["codesign", "--verify", "--strict", "--all-architectures", "image"])

    def test_unsigned_rejected(self):
        with patch.object(sys, "argv", ["m-sign", "--codesign", "codesign", "arm64-image"]), \
                patch.object(sign.subprocess, "run", return_value=subprocess.CompletedProcess([], 1, "", "code object is not signed at all")):
            self.assertEqual(sign.main(), 1)

    def test_missing_codesign_is_error(self):
        with patch.object(sys, "argv", ["m-sign", "image"]), patch.object(sign.shutil, "which", return_value=None):
            self.assertEqual(sign.main(), 2)

    def test_sabotage_requires_exact_rejection_code(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "logs").mkdir()
            for actual, want in ((0, 1), (1, 0), (2, 1)):
                result = runner.run_check("negative", [sys.executable, "-c", f"raise SystemExit({actual})"],
                                          root, root, expected_rc=1)
                self.assertEqual(result["rc"], want)

    def test_ctest_counts_and_skipped_rejection(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "ctest.xml"
            path.write_text('<testsuite tests="1" failures="0"><testcase name="abi"/></testsuite>')
            self.assertEqual(runner.ctest_counts(path)["tests"], 1)
            for xml in ('<testsuite tests="0"/>', '<testsuite tests="1" skipped="1"><testcase/></testsuite>',
                        '<testsuite tests="1"><testcase><skipped/></testcase></testsuite>',
                        '<testsuite tests="2"><testcase/></testsuite>'):
                path.write_text(xml)
                with self.assertRaises(ValueError):
                    runner.ctest_counts(path)

    def test_ctest_requires_posix_suites_and_sigpipe_control_and_sabotage(self):
        names = ("rs_ws", "rs_carrier_set", "rs_texture_cache", "rs_publish",
                 "rs_sigpipe", "rs_sigpipe_no_nosigpipe")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "ctest.xml"
            for omitted in (None, *names):
                selected = [name for name in names if name != omitted]
                path.write_text(f'<testsuite tests="{len(selected)}">' +
                                ''.join(f'<testcase name="{name}"/>' for name in selected) +
                                '</testsuite>')
                if omitted is None:
                    self.assertEqual(runner.ctest_counts(path, required=names)["tests"], 6)
                else:
                    with self.assertRaisesRegex(ValueError, "missing required tests"):
                        runner.ctest_counts(path, required=names)

    def test_native_run_rejects_missing_sigpipe_sabotage_before_import_checks(self):
        with tempfile.TemporaryDirectory() as directory:
            repo = Path(directory)
            bundle = repo / "render-stream/capture/build/macos/bundle"
            bundle.mkdir(parents=True)
            names = ("rs_ws", "rs_carrier_set", "rs_texture_cache", "rs_publish", "rs_sigpipe")
            (bundle / "ctest.xml").write_text('<testsuite tests="5">' +
                ''.join(f'<testcase name="{name}"/>' for name in names) + '</testsuite>')
            out = repo / "out"
            with patch.object(sys, "argv", ["m-run", "--repo", str(repo), "--out", str(out),
                                            "--label", "macos-arm64"]), \
                    patch.object(runner.platform, "system", return_value="Darwin"), \
                    patch.object(runner.platform, "machine", return_value="arm64"), \
                    patch.object(runner, "run_check", return_value={"name": "m-build", "rc": 0,
                                                                   "wall_s": 0}) as build:
                self.assertEqual(runner.main(), 1)
            self.assertEqual(build.call_count, 1)
            self.assertIn("ctest missing required tests: ['rs_sigpipe_no_nosigpipe']",
                          (out / "logs/m-bundle.log").read_text())

    def test_wrong_host_preserves_failed_summary(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            with patch.object(sys, "argv", ["m-run", "--repo", str(root), "--out", str(root / "out"), "--label", "macos-arm64"]), \
                    patch.object(runner.platform, "system", return_value="Linux"):
                self.assertEqual(runner.main(), 1)
            summary = json.loads((root / "out/validate-summary.json").read_text())
            self.assertEqual(summary["runs"][0]["id"], "macos")
            self.assertEqual(summary["failed"], 1)
            self.assertTrue((root / "out/evidence/macos-arm64/m-bundle.log").exists())


class PhaseTests(unittest.TestCase):
    """m-run's two phases around the wait for the runtime bundle, on a stubbed host."""

    # What the unphased native run executes; the two phases must execute the same, in order.
    BUILD = ["m-build", "m-net-tests", "m-net-build", "m-imports", "m-sign"]
    RUNTIME = (["m-runtime-tests"]
               + ["m1-" + leg for leg in ("control", "validate", "arm", "refuse-shift", "refuse-image")]
               + [f"mfile-{gate}-{rep}" for rep in ("a", "b") for gate in ("gate0", "gate1", "gate2", "gate8")]
               + ["mfile-negative", "m-imports-sabotage-library", "m-imports-sabotage-host",
                  "m-imports-sabotage", "m-sign-sabotage-thin", "m-sign-sabotage-control",
                  "m-sign-sabotage-remove", "m-sign-sabotage"])
    OFF = ["m-capture-dev-paths-off", "m-net-dev-paths-off"]

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.repo = Path(directory.name).resolve()
        self.out, self.runtime = self.repo / "out", self.repo / "runtime"
        native = self.repo / "render-stream/capture/build/macos/bundle"
        (native / "bin").mkdir(parents=True)
        for name in ("bin/abi_convention_probe", "librender_stream_capture.dylib", "libgrc_fmod.dylib",
                     "build-info.txt"):
            (native / name).touch()
        (native / "rs-net-build.json").write_text(json.dumps(
            {"tests": {"target": "x86_64-apple-darwin", "ran": True}}))
        (native / "rs-net-check.json").write_text("{}")
        (native / "ctest.xml").write_text('<testsuite tests="6">' + "".join(
            f'<testcase name="{name}"/>' for name in runner.POSIX_CTESTS) + "</testsuite>")
        for arch in ("arm64", "x86_64"):
            (native.parent / arch).mkdir()
            (native.parent / arch / "CTestTestfile.cmake").touch()
        (self.runtime / "m1/ext").mkdir(parents=True)
        (self.runtime / "m1/host").touch()
        (self.runtime / "m1/m1-x86_64.json").write_text('{"template": "host"}')
        (self.runtime / "m1/godot_macos_release.universal").touch()
        (self.runtime / "mswap").mkdir()
        (self.runtime / "mswap/manifest.json").write_text(json.dumps({
            "schema": "render-stream-m-manifest/1", "tests": [
                {"name": "mswap", "exe": "mswap/mswap-driver.py", "interpreter": "python",
                 "args": ["--config", "mswap/mswap-{arch}.json"], "env": {}, "timeout_s": 1500}]}))
        self.clock, self.calls, self.cost, self.failing = 1000.0, [], {}, set()

    def check_stub(self, name, argv, repo, out, expected_rc=0, timeout_s=300, env=None):
        self.calls.append((name, argv, expected_rc, timeout_s))
        self.clock += self.cost.get(name, 1)
        (out / "logs" / (name + ".log")).write_text(
            "test result: ok. 1 passed; 0 failed; 0 ignored; 0 measured; 0 filtered out;\n")
        if name == "m-imports-sabotage":
            (out / "imports-sabotage.json").write_text(json.dumps({"binaries": [{"slices": [
                {"disallowed": [str(out / "sabotage/non-system.dylib")]}]}]}))
        return {"name": name, "rc": int(name in self.failing), "wall_s": 1.0}

    def m_run(self, *extra, stub=True):
        argv = ["m-run", "--repo", str(self.repo), "--out", str(self.out), "--label", "macos-x86_64", *extra]
        check = patch.object(runner, "run_check", side_effect=self.check_stub) if stub else contextlib.nullcontext()
        with patch.object(sys, "argv", argv), check, \
                patch.object(runner.platform, "system", return_value="Darwin"), \
                patch.object(runner.platform, "machine", return_value="x86_64"), \
                patch.object(runner.platform, "platform", return_value="macOS-stub"), \
                patch.object(runner.time, "time", side_effect=lambda: self.clock), \
                patch.dict(os.environ, {"GITHUB_STEP_SUMMARY": str(self.repo / "summary.md")}), \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            return runner.main()

    def build(self, *extra, setup=0, **kwargs):
        return self.m_run("--phase", "build", "--job-start", str(self.clock - setup), *extra, **kwargs)

    def resume(self, *extra, wait=0, before=0, after=0, **kwargs):
        # before and after: the job's active time on either side of the wait for the bundle.
        self.clock += before + wait + after
        return self.m_run("--phase", "runtime", "--waited", str(wait),
                          "--runtime-bundle", str(self.runtime), *extra, **kwargs)

    def report(self):
        return (json.loads((self.out / "m-run.json").read_text()),
                json.loads((self.out / "validate-summary.json").read_text()))

    def names(self):
        return [call[0] for call in self.calls]

    def off_report(self, rc=0):
        self.out.mkdir(exist_ok=True)
        (self.out / "logs").mkdir(exist_ok=True)
        for name in self.OFF:
            (self.out / "logs" / (name + ".log")).touch()
        (self.out / "dev-paths-off.json").write_text(json.dumps(
            [{"name": name, "rc": rc, "wall_s": 2.0} for name in self.OFF]))

    def test_phases_run_the_checks_commands_and_bounds_of_the_whole_run(self):
        for suite, build, rest in (("capture", self.BUILD, self.RUNTIME),
                                   ("swap", ["m-build"], ["m-imports", "m-sign", "mswap"])):
            with self.subTest(suite=suite):
                selected = ["--suite", suite]
                off = self.OFF if suite == "capture" else []
                if off:
                    self.off_report()
                    selected.append("--include-dev-paths-off")
                self.calls = []
                self.assertEqual(self.m_run(*selected, "--runtime-bundle", str(self.runtime)), 0)
                whole, (report, summary) = self.calls, self.report()
                self.assertEqual([call[0] for call in whole], build + rest)
                (self.out / "validate-summary.json").unlink()
                self.calls = []
                self.assertEqual(self.build(*selected), 0)
                self.assertEqual(self.names(), build)
                # A runtime phase that never runs must leave the shard unjudged.
                self.assertFalse((self.out / "validate-summary.json").exists())
                self.assertEqual(self.resume(*selected, wait=8000), 0)
                self.assertEqual(self.calls, whole)
                phased, phased_summary = self.report()
                self.assertEqual([c["name"] for c in phased["checks"]], off + build + rest)
                for key in ("checks", "ctest", "net", "groups", "rc"):
                    self.assertEqual(phased[key], report[key], key)
                self.assertEqual(phased_summary["runs"][0]["failing"], summary["runs"][0]["failing"])

    def test_waiting_costs_no_active_time_and_lends_none(self):
        self.cost = {"m-build": 5500}
        self.assertEqual(self.build(), 0)
        self.calls = []
        self.assertEqual(self.resume(wait=9000), 0)
        self.assertEqual(self.names(), self.RUNTIME)
        # 6000 s less the build phase's 5504: the 240 s legs keep their bound, the 900 s ones do not.
        bounds = {call[0]: call[3] for call in self.calls}
        self.assertEqual(bounds["m1-control"], 240)
        self.assertEqual(bounds["mfile-gate0-a"], 6000 - 5504 - 6)

    def test_work_around_the_wait_is_charged_and_the_wait_is_not(self):
        for suite, build, first, budget in (("capture", self.BUILD, "m-runtime-tests", 6000),
                                            ("swap", ["m-build"], "m-imports", 2700)):
            # An artifact that is there at once, and one that is late.
            for wait in (0, 9000.375):
                with self.subTest(suite=suite, wait=wait):
                    # 40 s are left after 905 of setup, the build checks, 6 more and a 50 s download.
                    self.calls = []
                    self.cost = {"m-build": budget - 40 - 905 - (len(build) - 1) - 6 - 50}
                    self.assertEqual(self.build("--suite", suite, setup=905), 0)
                    self.calls = []
                    self.resume("--suite", suite, wait=wait, before=6, after=50)
                    self.assertEqual((self.names()[0], self.calls[0][3]), (first, 40))

    def test_work_around_the_wait_can_exhaust_the_budget_before_any_runtime_check(self):
        for suite, build, budget in (("capture", self.BUILD, 6000), ("swap", ["m-build"], 2700)):
            for wait in (0, 9000.375):
                with self.subTest(suite=suite, wait=wait):
                    # One second over, and only with the work on both sides of the wait counted.
                    self.calls = []
                    self.cost = {"m-build": budget + 1 - 905 - (len(build) - 1) - 6 - 50}
                    self.assertEqual(self.build("--suite", suite, setup=905), 0)
                    self.assertEqual(self.resume("--suite", suite, wait=wait, before=6, after=50), 1)
                    self.assertEqual(self.names(), build)
                    report, summary = self.report()
                    self.assertEqual(report["rc"], 1)
                    self.assertEqual(summary["failed"], 1)
                    self.assertEqual(summary["runs"][0]["failing"], ["macos-x86_64:m-bundle"])
                    self.assertIn(f"{budget} s of active time ran out", (self.out / "logs/m-bundle.log").read_text())

    def test_an_exhausted_budget_fails_the_next_check_without_running_it(self):
        for suite, costly, last, budget in (("capture", "m1-arm", "m1-arm", 6000),
                                            ("swap", "m-imports", "m-imports", 2700)):
            with self.subTest(suite=suite):
                self.calls, self.cost = [], {"m-build": 1000, costly: budget}
                self.assertEqual(self.build("--suite", suite), 0)
                self.assertEqual(self.resume("--suite", suite), 1)
                self.assertEqual(self.names()[-1], last)
                self.assertEqual(self.report()[1]["runs"][0]["failing"], ["macos-x86_64:m-bundle"])
                self.assertIn(f"{budget} s of active time ran out", (self.out / "logs/m-bundle.log").read_text())

    def test_a_failed_build_phase_is_reported_without_any_runtime_check(self):
        for suite in ("capture", "swap"):
            with self.subTest(suite=suite):
                self.calls, self.failing = [], {"m-build"}
                self.assertEqual(self.build("--suite", suite), 1)
                # The wait was skipped, so there is no bundle and no resume time.
                self.assertEqual(self.m_run("--suite", suite, "--phase", "runtime",
                                            "--runtime-bundle", str(self.repo / "absent")), 1)
                self.assertEqual(self.names(), ["m-build"])
                report, summary = self.report()
                self.assertEqual([c["name"] for c in report["checks"]], ["m-build", "m-bundle"])
                self.assertEqual(summary["failed"], 1)
                self.assertTrue((self.out / "evidence/macos-x86_64/m-build.log").is_file())
                self.assertIn("m-build failed", (self.out / "evidence/macos-x86_64/m-bundle.log").read_text())

    def test_a_timed_out_build_phase_runs_no_runtime_check(self):
        with patch.object(runner.subprocess, "run",
                          side_effect=subprocess.TimeoutExpired("bash", 1800)) as process:
            self.assertEqual(self.build(stub=False), 1)
            self.assertEqual(self.resume(stub=False), 1)
        self.assertEqual(process.call_count, 1)
        self.assertEqual(process.call_args.kwargs["timeout"], 1800)
        self.assertEqual(self.report()[0]["checks"][0]["process_rc"], 124)

    def test_an_off_failure_does_not_stop_either_phase(self):
        self.off_report(rc=1)
        self.assertEqual(self.build("--include-dev-paths-off"), 0)
        self.assertEqual(self.resume(), 1)
        self.assertEqual(self.names(), self.BUILD + self.RUNTIME)
        self.assertEqual(self.report()[1]["runs"][0]["failing"], ["macos-x86_64:" + name for name in self.OFF])

    def test_the_off_shard_is_judged_as_part_of_the_macos_row(self):
        with patch.object(matrix, "MACOS_ARM64", False, create=True):
            plan = matrix.expand(["macos"], table={})
        remote = self.repo / "remote.json"
        remote.write_text(json.dumps(plan))
        others = []
        for name in ("x86_64", "live-x86_64", "swap-x86_64", "equivalence"):
            job = self.repo / name
            job.mkdir()
            row = {"id": "macos", "phase": "setup", "rc": "0", "wall_s": 12,
                   "lock_wait_s": 0, "lock_hold_s": 0, "lock": {}, "lock_summaries": 0,
                   "skipped_by_tier": 0, "skipped_remote": [], "skipped_remote_groups": [],
                   "unavailable": [], "known_flakes": [], "failing": []}
            (job / "validate-summary.json").write_text(json.dumps({"partial": True, "runs": [row]}))
            others.append(str(job))

        def merge(*jobs):
            merged = self.repo / "merged"
            result = subprocess.run([sys.executable, "-I", str(SCRIPTS / "lib/validate-summary.py"),
                "--merge", "--out", str(merged), "--expect", "macos", "--remote-json", str(remote),
                *jobs], capture_output=True, text=True)
            row, = json.loads((merged / "validate-summary.json").read_text())["runs"]
            return result.returncode, row["rc"], row["failing"]

        self.assertEqual(merge(*others), (1, "missing", []))
        for failed, expected in ((set(), (0, "0", [])),
                                 ({self.OFF[0]}, (1, "1", ["macos-x86_64:" + self.OFF[0]]))):
            with self.subTest(failed=failed):
                self.out, self.failing, self.calls = self.repo / f"off-{len(failed)}", failed, []
                self.assertEqual(self.m_run("--suite", "dev-paths-off"), len(failed))
                # Both builds run whatever the first one did, each with its own bound.
                self.assertEqual([(name, argv[2:], bound) for name, argv, _, bound in self.calls],
                                 [(self.OFF[0], ["--target", "macos", "--no-dev-paths"], 1800),
                                  (self.OFF[1], ["--target", "macos", "--no-dev-paths", "--no-test"], 1800)])
                report, summary = self.report()
                self.assertEqual([c["name"] for c in report["checks"]], self.OFF)
                self.assertEqual(summary["failed"], len(failed))
                self.assertEqual(merge(*others, str(self.out)), expected)
                for name in failed:
                    self.assertTrue((self.out / "evidence/macos-x86_64" / (name + ".log")).is_file())

    def test_a_missing_or_foreign_build_record_is_a_failure(self):
        for suite in (None, "swap"):
            with self.subTest(record=suite):
                if suite:
                    self.assertEqual(self.build("--suite", suite), 0)
                    self.calls = []
                self.assertEqual(self.resume(), 1)
                self.assertEqual(self.calls, [])
                self.assertEqual(self.report()[1]["runs"][0]["failing"], ["macos-x86_64:m-bundle"])
                self.assertIn("no usable build-phase record", (self.out / "logs/m-bundle.log").read_text())

    def test_the_runtime_phase_cannot_skip_its_bundle_or_wait_time(self):
        self.assertEqual(self.build(), 0)
        self.calls = []
        with self.assertRaises(SystemExit) as refused:
            self.m_run("--phase", "runtime", "--waited", "1")
        self.assertEqual(refused.exception.code, 2)
        self.assertEqual(self.m_run("--phase", "runtime", "--runtime-bundle", str(self.runtime)), 1)
        self.assertEqual(self.calls, [])


if __name__ == "__main__":
    # Expected negative diagnostics are useful under -v, but keep passing ctest output quiet.
    with contextlib.redirect_stdout(io.StringIO()):
        unittest.main()
