#!/usr/bin/env python3
"""Write THIRD_PARTY_LICENSES.txt for the Windows release DLLs or the receiver's GDExtension adapter.

The DLLs statically link third-party code, and its licences (zstd's BSD licence, for one) require
the notices in binary redistributions. One text file carries every licence text, in sections:

- render_stream_capture.dll: the vendored sources it compiles (Godot's GDExtension interface
  header, zlib, zlib-ng, zstd, mimalloc, basis_universal, astcenc);
- all three DLLs: the llvm-mingw toolchain runtimes linked statically (libc++, libc++abi,
  libunwind, compiler-rt; LLVM's LICENSE.TXT) and the mingw-w64 runtime;
- render_stream_net.dll: the Rust standard library (the toolchain's own copyright file and licence
  texts) and every crate it links: the normal (non-dev, non-build) dependency graph of
  render-stream-net for x86_64-pc-windows-gnullvm with the `rtc` feature, read offline from the
  locked Cargo.lock. Procedural macros run only at compile time and are listed, not included.
  A crate's text is every top-level LICENSE*/COPYING*/NOTICE* file of its package (and the files of
  a LICENSES/ directory); for a package
  that ships none, rs-net/licenses/sources.json names an upstream copy checked by sha256.

With --adapter, the file covers the native receiver adapter (librs_core_ext.so for Android arm64 or
Linux x86_64, rs_core_ext.dll for Windows x86_64) instead: the GDExtension interface header, the
statically linked toolchain runtimes (the Android NDK's LLVM notices, or llvm-mingw's as above),
the Rust standard library and the crates rs-core-capi links for that target, the WebTransport
client's among them (the vendored wtransport, QUIC and TLS). Scenewire's own crates are not listed.
Linux uses the system's C and C++ runtimes, so it needs only the Rust toolchain notices.
The adapter build scripts write it beside the library, so an app that ships the adapter ships its
notices.

Any component without a licence text fails the run. Standard library only, so it adds no
dependency; grc_fmod.dll links nothing third-party beyond the toolchain runtimes.

usage: third-party-licenses.py --llvm-mingw-root DIR --out FILE
       third-party-licenses.py --adapter android-arm64 --ndk-root DIR --out FILE
       third-party-licenses.py --adapter linux-x86_64 --out FILE
       third-party-licenses.py --adapter windows-x86_64 --llvm-mingw-root DIR --out FILE
"""

import argparse
import hashlib
import html
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import textwrap

RS = Path(__file__).resolve().parents[1]
NET = RS / "rs-net"
TARGET = "x86_64-pc-windows-gnullvm"
# adapter: (Rust target, library file name)
ADAPTERS = {
    "android-arm64": ("aarch64-linux-android", "librs_core_ext.so"),
    "linux-x86_64": ("x86_64-unknown-linux-gnu", "librs_core_ext.so"),
    "windows-x86_64": (TARGET, "rs_core_ext.dll"),
}
NDK_LLVM_NOTICE = "toolchains/llvm/prebuilt/linux-x86_64/NOTICE"
LICENSE_FILE = re.compile(r"^(licen[cs]e|copying|notice)", re.IGNORECASE)
RULE = "=" * 100

# (component, used by, path relative to render-stream/)
VENDORED = (
    ("Godot Engine GDExtension interface header (gdextension_interface.h)", "render_stream_capture.dll",
     "capture/vendor/LICENSE.txt"),
    ("zlib", "render_stream_capture.dll", "capture/vendor/zlib/LICENSE"),
    ("zlib-ng", "render_stream_capture.dll", "capture/vendor/zlib-ng/LICENSE"),
    ("Zstandard (zstd)", "render_stream_capture.dll", "capture/vendor/zstd/LICENSE"),
    ("mimalloc", "render_stream_capture.dll", "capture/vendor/mimalloc/LICENSE"),
    ("basis_universal", "render_stream_capture.dll", "third_party/basis_universal/LICENSE"),
    ("astcenc (Arm ASTC Encoder)", "render_stream_capture.dll", "third_party/astcenc/LICENSE.txt"),
)


class LicenseError(RuntimeError):
    pass


def read_text(path):
    try:
        text = Path(path).read_text(encoding="utf-8", errors="replace").strip()
    except OSError as error:
        raise LicenseError(f"cannot read {path}: {error}") from error
    if not text:
        raise LicenseError(f"{path} is empty")
    return text


def section(title, used_by, texts):
    """texts: (label, text) pairs, at least one."""
    if not texts:
        raise LicenseError(f"{title}: no licence text")
    out = [RULE, title, f"Used by: {used_by}", RULE, ""]
    for label, text in texts:
        out += [f"--- {label} ---", "", text, ""]
    return "\n".join(out)


def html_to_text(markup):
    markup = re.sub(r"<(script|style)\b[^>]*>.*?</\1>", "", markup, flags=re.S | re.I)
    markup = re.sub(r"<br\s*/?>|</(p|div|li|h[1-6]|tr|pre)>", "\n", markup, flags=re.I)
    text = html.unescape(re.sub(r"<[^>]+>", "", markup))
    lines = [line.rstrip() for line in text.splitlines()]
    return re.sub(r"\n{3,}", "\n\n", "\n".join(lines)).strip()


def rust_std_texts():
    sysroot = Path(subprocess.check_output(["rustc", "--print", "sysroot"], text=True).strip())
    docs = sysroot / "share/doc/rust"
    copyright_html = docs / "COPYRIGHT-library.html"
    texts = [("COPYRIGHT-library (the Rust toolchain's notices for the standard library)",
              html_to_text(read_text(copyright_html)))]
    for name in ("MIT.txt", "Apache-2.0.txt"):
        texts.append((f"licenses/{name}", read_text(docs / "licenses" / name)))
    return texts


def load_overrides():
    data = json.loads((NET / "licenses/sources.json").read_text(encoding="utf-8"))
    texts = {}
    for source, entry in data["sources"].items():
        parts = []
        for name, digest in sorted(entry["files"].items()):
            path = NET / "licenses" / source / name
            got = hashlib.sha256(path.read_bytes()).hexdigest()
            if got != digest:
                raise LicenseError(f"{path}: sha256 {got}, sources.json records {digest}")
            parts.append((f"{name} (upstream {entry['repository']} at {entry['commit']})", read_text(path)))
        texts[source] = parts
    return {crate: texts[source] for crate, source in data["crates"].items()}


def own_crate(pkg):
    """A path dependency outside a vendor/ directory is Scenewire's own code, under LICENSE."""
    return pkg.get("source") is None and "vendor" not in Path(pkg["manifest_path"]).parts


def linked_crates(manifest=NET / "Cargo.toml", root_name="render-stream-net", target=TARGET,
                  features=("rtc",)):
    """Normal third-party dependencies of a crate for one target: (linked, proc_macros)."""
    command = ["cargo", "metadata", "--format-version", "1", "--locked", "--offline",
               "--filter-platform", target, "--manifest-path", str(manifest)]
    if features:
        command += ["--features", ",".join(features)]
    metadata = json.loads(subprocess.run(command, check=True, capture_output=True, text=True).stdout)
    packages = {p["id"]: p for p in metadata["packages"]}
    nodes = {n["id"]: n for n in metadata["resolve"]["nodes"]}
    root = metadata["resolve"]["root"]
    if packages[root]["name"] != root_name:
        raise LicenseError(f"unexpected root package {packages[root]['name']}")
    reached, stack = set(), [root]
    while stack:
        node = stack.pop()
        if node in reached:
            continue
        reached.add(node)
        # A procedural macro's own dependencies run in the compiler, not in the built library.
        if any("proc-macro" in target["kind"] for target in packages[node]["targets"]):
            continue
        for dep in nodes[node]["deps"]:
            if any(kind["kind"] is None for kind in dep["dep_kinds"]):
                stack.append(dep["pkg"])
    reached.discard(root)
    linked, macros = [], []
    for identity in reached:
        pkg = packages[identity]
        if own_crate(pkg):
            continue
        if any("proc-macro" in target["kind"] for target in pkg["targets"]):
            macros.append(pkg)
        else:
            linked.append(pkg)
    key = lambda p: (p["name"], p["version"])  # noqa: E731
    return sorted(linked, key=key), sorted(macros, key=key)


def crate_section(pkg, overrides, used_by="render_stream_net.dll"):
    name, version = pkg["name"], pkg["version"]
    declared = pkg.get("license") or pkg.get("license_file")
    if not declared:
        raise LicenseError(f"crate {name} {version} declares no licence")
    directory = Path(pkg["manifest_path"]).parent
    files = []
    for entry in sorted(os.listdir(directory)):
        path = directory / entry
        if not LICENSE_FILE.match(entry):
            continue
        if path.is_file():
            files.append(entry)
        elif path.is_dir():  # a REUSE-style LICENSES/ directory
            files += [f"{entry}/{f}" for f in sorted(os.listdir(path)) if (path / f).is_file()]
    texts = [(f, read_text(directory / f)) for f in files]
    if not texts:
        texts = overrides.get(f"{name} {version}", [])
    if not texts:
        raise LicenseError(f"crate {name} {version} ({declared}) ships no licence file and "
                           "rs-net/licenses/sources.json has no upstream copy for it")
    source = "vendored in render-stream/rs-net/vendor" if pkg.get("source") is None else "crates.io"
    return section(f"Rust crate {name} {version} ({source}); declared licence: {declared}",
                   used_by, texts)


def llvm_mingw_sections(llvm, used_by):
    return [
        section("LLVM runtimes from llvm-mingw (libc++, libc++abi, libunwind, compiler-rt builtins)",
                used_by, [("llvm-mingw LICENSE.TXT", read_text(llvm / "LICENSE.TXT"))]),
        section("mingw-w64 runtime (CRT startup and import libraries, from llvm-mingw)", used_by,
                [("COPYING.MinGW-w64-runtime.txt",
                  read_text(llvm / "x86_64-w64-mingw32/share/mingw32/COPYING.MinGW-w64-runtime.txt"))]),
    ]


def macro_note(macros, library):
    if not macros:
        return []
    listed = ", ".join(f"{p['name']} {p['version']}" for p in macros)
    return [RULE, *textwrap.wrap(f"Procedural macros used to build {library} "
                                 f"(compile-time only, not contained in it): {listed}", 100), RULE, ""]


def build_adapter(adapter, toolchain_root):
    target, library = ADAPTERS[adapter]
    linked, macros = linked_crates(RS / "rs-core-capi/Cargo.toml", "rs-core-capi", target, ())
    overrides = load_overrides()
    parts = [
        f"Third-party licences for the Scenewire receiver adapter {library} ({target})",
        "",
        f"{library} is Scenewire (see its LICENSE and NOTICE) and statically links the third-party",
        "code below. Each section names the component and its licence texts.",
        "",
    ]
    title, _, path = VENDORED[0]
    parts.append(section(title, library, [(path, read_text(RS / path))]))
    if adapter == "android-arm64":
        parts.append(section(
            "LLVM runtimes from the Android NDK (libc++, libc++abi, libunwind, compiler-rt builtins)",
            library, [(f"NDK {NDK_LLVM_NOTICE}", read_text(Path(toolchain_root) / NDK_LLVM_NOTICE))]))
    elif adapter == "windows-x86_64":
        parts += llvm_mingw_sections(Path(toolchain_root), library)
    parts.append(section("Rust standard library", library, rust_std_texts()))
    parts += [crate_section(pkg, overrides, library) for pkg in linked]
    parts += macro_note(macros, library)
    return "\n".join(parts) + "\n", len(linked)


def build(llvm_mingw_root):
    llvm = Path(llvm_mingw_root)
    linked, macros = linked_crates()
    overrides = load_overrides()
    parts = [
        "Third-party licences for the Scenewire Windows DLLs",
        "",
        "render_stream_capture.dll, render_stream_net.dll and grc_fmod.dll are Scenewire (see LICENSE)",
        "and statically link the third-party code below. Each section names the component, the DLLs",
        "that contain it and its licence texts.",
        "",
    ]
    for title, used_by, path in VENDORED:
        parts.append(section(title, used_by, [(path, read_text(RS / path))]))
    parts += llvm_mingw_sections(llvm, "render_stream_capture.dll, render_stream_net.dll, grc_fmod.dll")
    parts.append(section("Rust standard library", "render_stream_net.dll", rust_std_texts()))
    for pkg in linked:
        parts.append(crate_section(pkg, overrides))
    parts += macro_note(macros, "render_stream_net.dll")
    return "\n".join(parts) + "\n", len(linked)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--adapter", choices=sorted(ADAPTERS))
    parser.add_argument("--llvm-mingw-root", type=Path, default=os.environ.get("LLVM_MINGW_ROOT"))
    parser.add_argument("--ndk-root", type=Path, default=os.environ.get("ANDROID_NDK_HOME"))
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args(argv)
    android = args.adapter == "android-arm64"
    linux = args.adapter == "linux-x86_64"
    toolchain = args.ndk_root if android else args.llvm_mingw_root
    if toolchain is None and not linux:
        parser.error(f"{'--ndk-root' if android else '--llvm-mingw-root'} is required")
    try:
        text, crates = build_adapter(args.adapter, toolchain) if args.adapter else build(toolchain)
    except (LicenseError, subprocess.CalledProcessError) as error:
        detail = getattr(error, "stderr", None) or ""
        print(f"third-party-licenses: {error}\n{detail}".rstrip(), file=sys.stderr)
        return 1
    args.out.write_text(text, encoding="utf-8")
    vendored = 1 if args.adapter else len(VENDORED)
    runtimes = "" if linux else "toolchain runtimes, "
    print(f"third-party-licenses: {args.out}: {vendored} vendored sources, {runtimes}"
          f"Rust std, {crates} crates ({len(text.encode())} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
