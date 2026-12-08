#!/usr/bin/env python3
"""third-party-licenses.py without cargo or a toolchain: crate licence lookup (files, a LICENSES/
directory, the checked upstream copies) and the refusal of a component with no licence text."""
import importlib.util
from pathlib import Path
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("third_party_licenses", HERE.parent / "third-party-licenses.py")
tpl = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tpl)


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

    def test_section_without_text_is_refused(self):
        with self.assertRaisesRegex(tpl.LicenseError, "no licence text"):
            tpl.section("nothing", "x.dll", [])

    def test_rust_copyright_html_becomes_text(self):
        text = tpl.html_to_text("<html><style>p{}</style><h1>Title</h1><p>A &amp; B</p></html>")
        self.assertEqual(text, "Title\nA & B")


if __name__ == "__main__":
    unittest.main()
