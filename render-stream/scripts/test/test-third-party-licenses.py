#!/usr/bin/env python3
"""third-party-licenses.py without cargo or a toolchain: crate licence lookup (files, a LICENSES/
directory, the checked upstream copies) and the refusal of a component with no licence text."""
import importlib.util
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("third_party_licenses", HERE.parent / "third-party-licenses.py")
tpl = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tpl)


def package(name, kinds=("lib",), source="registry+https://github.com/rust-lang/crates.io-index",
            manifest=None):
    return dict(id=name, name=name, version="1.0.0", source=source,
                manifest_path=manifest or f"/registry/{name}/Cargo.toml",
                targets=[dict(kind=list(kinds))])


class LinkedCrates(unittest.TestCase):
    def linked(self, packages, edges, root="root"):
        metadata = dict(packages=packages, resolve=dict(root=root, nodes=[
            dict(id=p["id"], deps=[dict(pkg=d, dep_kinds=[dict(kind=None)]) for d in edges.get(p["id"], [])])
            for p in packages]))
        done = subprocess.CompletedProcess([], 0, stdout=json.dumps(metadata), stderr="")
        with mock.patch.object(tpl.subprocess, "run", return_value=done):
            linked, macros = tpl.linked_crates(Path("Cargo.toml"), root, "x86_64-unknown-linux-gnu", ())
        return [p["name"] for p in linked], [p["name"] for p in macros]

    def test_macro_dependencies_are_not_linked(self):
        packages = [package("root", source=None, manifest="/repo/root/Cargo.toml"), package("serde"),
                    package("derive", ("proc-macro",)), package("syn")]
        linked, macros = self.linked(packages, {"root": ["serde", "derive"], "derive": ["syn"]})
        self.assertEqual((linked, macros), (["serde"], ["derive"]))

    def test_own_path_crates_are_skipped_but_vendored_ones_kept(self):
        packages = [package("root", source=None, manifest="/repo/root/Cargo.toml"),
                    package("core", source=None, manifest="/repo/core/Cargo.toml"),
                    package("patched", source=None, manifest="/repo/rs-net/vendor/patched/Cargo.toml")]
        linked, _ = self.linked(packages, {"root": ["core", "patched"]})
        self.assertEqual(linked, ["patched"])

    def test_every_adapter_names_its_library(self):
        self.assertEqual({lib for _, lib in tpl.ADAPTERS.values()}, {"librs_core_ext.so", "rs_core_ext.dll"})


class CrateTexts(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="third-party-licenses-")
        self.dir = Path(self.temporary.name)

    def tearDown(self):
        self.temporary.cleanup()

    def crate(self, name, files=(), source="registry+https://github.com/rust-lang/crates.io-index"):
        directory = self.dir / name
        directory.mkdir()
        (directory / "Cargo.toml").write_text("[package]\n")
        for path, text in files:
            (directory / path).parent.mkdir(parents=True, exist_ok=True)
            (directory / path).write_text(text)
        return dict(name=name, version="1.0.0", license="MIT OR Apache-2.0", source=source,
                    manifest_path=str(directory / "Cargo.toml"))

    def test_licence_files_are_included(self):
        text = tpl.crate_section(self.crate("a", [("LICENSE-MIT", "mit text"), ("COPYING", "copying")]), {})
        self.assertIn("Rust crate a 1.0.0 (crates.io); declared licence: MIT OR Apache-2.0", text)
        self.assertIn("mit text", text)
        self.assertIn("copying", text)

    def test_linux_adapter_without_toolchain_root(self):
        crate = self.crate("a", [("LICENSE-MIT", "mit text")])
        out = self.dir / "THIRD_PARTY_LICENSES.txt"
        with mock.patch.dict(tpl.os.environ, {}, clear=True), \
                mock.patch.object(tpl, "linked_crates", return_value=([crate], [])) as linked, \
                mock.patch.object(tpl, "rust_std_texts", return_value=[("std", "std licence")]):
            self.assertEqual(tpl.main(["--adapter", "linux-x86_64", "--out", str(out)]), 0)
        linked.assert_called_once_with(tpl.RS / "rs-core-capi/Cargo.toml", "rs-core-capi",
                                       "x86_64-unknown-linux-gnu", ())
        text = out.read_text(encoding="utf-8")
        self.assertIn("librs_core_ext.so (x86_64-unknown-linux-gnu)", text)
        self.assertIn("Godot Engine GDExtension interface header", text)
        self.assertIn("Rust standard library", text)
        self.assertIn("Rust crate a 1.0.0", text)
        self.assertIn("mit text", text)
        self.assertEqual(text.count("Used by: librs_core_ext.so\n"), 3)

    def test_licenses_directory_is_included(self):
        text = tpl.crate_section(self.crate("b", [("LICENSES/MIT.txt", "dir mit")]), {})
        self.assertIn("--- LICENSES/MIT.txt ---", text)
        self.assertIn("dir mit", text)

    def test_crate_without_licence_text_is_refused(self):
        with self.assertRaisesRegex(tpl.LicenseError, "c 1.0.0 .* ships no licence file"):
            tpl.crate_section(self.crate("c"), {})

    def test_empty_licence_file_is_refused(self):
        with self.assertRaisesRegex(tpl.LicenseError, "is empty"):
            tpl.crate_section(self.crate("d", [("LICENSE", "  \n")]), {})

    def test_upstream_copy_fills_a_missing_file(self):
        text = tpl.crate_section(self.crate("e", source=None), {"e 1.0.0": [("LICENSE-MIT", "upstream")]})
        self.assertIn("(vendored in render-stream/rs-net/vendor)", text)
        self.assertIn("upstream", text)

    def test_recorded_upstream_copies_match_their_digests(self):
        overrides = tpl.load_overrides()
        for crate in ("wtransport 0.7.2", "wtransport-proto 0.7.2", "is 0.12.0", "str0m-proto 0.8.0",
                      "httlib-huffman 0.3.4"):
            self.assertTrue(overrides[crate], crate)

    def test_vendored_sources_have_licence_texts(self):
        for _, _, path in tpl.VENDORED:
            self.assertTrue(tpl.read_text(tpl.RS / path), path)

    def test_every_vendored_tree_is_listed(self):
        listed = {Path(path).parent.as_posix() for _, _, path in tpl.VENDORED}
        trees = {f"third_party/{p.name}" for p in (tpl.RS / "third_party").iterdir() if p.is_dir()}
        self.assertIn("third_party/astcenc", trees)
        self.assertLessEqual(trees, listed)
        vendored = {f"capture/vendor/{p.name}" for p in (tpl.RS / "capture/vendor").iterdir() if p.is_dir()}
        self.assertIn("capture/vendor/zlib-ng", vendored)
        self.assertLessEqual(vendored, listed)

    def test_section_without_text_is_refused(self):
        with self.assertRaisesRegex(tpl.LicenseError, "no licence text"):
            tpl.section("nothing", "x.dll", [])

    def test_rust_copyright_html_becomes_text(self):
        text = tpl.html_to_text("<html><style>p{}</style><h1>Title</h1><p>A &amp; B</p></html>")
        self.assertEqual(text, "Title\nA & B")


if __name__ == "__main__":
    unittest.main()
