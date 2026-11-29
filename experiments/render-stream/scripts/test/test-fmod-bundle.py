#!/usr/bin/env python3
"""Keep FMOD source and bundle-tool edits covered by both native CI runners."""
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
SCRIPTS = HERE.parent
spec = importlib.util.spec_from_file_location("smoke_plan", SCRIPTS / "lib/smoke-plan.py")
planner = importlib.util.module_from_spec(spec)
spec.loader.exec_module(planner)


class FmodBundleReach(unittest.TestCase):
    def test_module_edits_reach_both_native_bundle_runners(self):
        self.check_reach("experiments/render-stream/fmod/src/module.cpp")

    def test_builder_edits_reach_both_native_bundle_runners(self):
        self.check_reach("experiments/render-stream/scripts/build-fmod-bundle.sh")

    def check_reach(self, path):
        mapping = json.loads((SCRIPTS / "smoke-map.json").read_text())
        for tier in ("smoke", "full"):
            with self.subTest(tier=tier):
                plan = planner.plan(mapping, [path], str(HERE.parents[3]), tier=tier)
                self.assertEqual(plan["unmatched"], [])
                self.assertEqual({row["id"] for row in plan["runs"]}, {"pure", "windows", "macos"})


class MacosDeploymentTarget(unittest.TestCase):
    def run_bundle(self, x86_min="10.15", arm_min="11.0"):
        scratch = HERE.parents[3] / ".local"
        scratch.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="fmod-bundle-", dir=scratch) as temporary:
            root = Path(temporary)
            scripts = root / "experiments/render-stream/scripts"
            scripts.mkdir(parents=True)
            script = scripts / "build-fmod-bundle.sh"
            shutil.copyfile(SCRIPTS / script.name, script)
            build = scripts.parent / "fmod/build-macos"
            build.mkdir(parents=True)
            (build / "libgrc_fmod.dylib").touch()
            loader = build / "grc_fmod_smoke"
            loader.write_text("#!/bin/sh\nexit 0\n")
            loader.chmod(0o755)
            tools = root / "tools"
            tools.mkdir()
            stubs = {
                "uname": "echo Darwin\n",
                "cmake": 'printf "%s\\n" "$@" >> "$FMOD_TEST_CMAKE_LOG"\n',
                "lipo": "exit 0\n",
                "codesign": "exit 0\n",
                "vtool": '''case "$2" in
  x86_64) minimum="$FMOD_TEST_X86_MIN" ;;
  arm64) minimum="$FMOD_TEST_ARM_MIN" ;;
  *) exit 2 ;;
esac
printf 'Load command 0\n      cmd LC_BUILD_VERSION\n    minos %s\n' "$minimum"
''',
            }
            for name, body in stubs.items():
                tool = tools / name
                tool.write_text("#!/bin/sh\n" + body)
                tool.chmod(0o755)
            log = root / "cmake.log"
            env = dict(os.environ, PATH=str(tools) + os.pathsep + os.environ["PATH"],
                       CMAKE=str(tools / "cmake"), FMOD_TEST_CMAKE_LOG=str(log),
                       FMOD_TEST_X86_MIN=x86_min, FMOD_TEST_ARM_MIN=arm_min)
            result = subprocess.run(["bash", str(script), "--target", "macos", "--out", str(root / "out")],
                                    env=env, capture_output=True, text=True, timeout=30)
            return result, log.read_text()

    def test_macos_build_pins_and_checks_slice_minimums(self):
        result, args = self.run_bundle()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("-DCMAKE_OSX_DEPLOYMENT_TARGET=10.15\n", args)
        for arch, minimum in (("x86_64", "10.15"), ("arm64", "11.0")):
            self.assertIn(f"PASS FMOD macOS minimum: {arch} minos {minimum}", result.stdout)

    def test_macos_build_rejects_incorrect_or_missing_slice_minimums(self):
        for arch in ("x86_64", "arm64"):
            for minimum in ("15.0", ""):
                with self.subTest(arch=arch, minimum=minimum):
                    values = {"x86_min": "10.15", "arm_min": "11.0"}
                    values["x86_min" if arch == "x86_64" else "arm_min"] = minimum
                    result, _ = self.run_bundle(**values)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(f"FMOD macOS minimum mismatch: {arch}", result.stderr)


if __name__ == "__main__":
    unittest.main()
