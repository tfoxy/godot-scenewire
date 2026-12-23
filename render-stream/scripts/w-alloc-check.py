#!/usr/bin/env python3
"""Check the private allocator in an unstripped llvm-mingw capture image."""

from pathlib import Path
import runpy
import subprocess
import sys

PE = runpy.run_path(str(Path(__file__).with_name("w-imports.py")))["PE"]


def check(nm, path, mode="on"):
    image = PE(Path(path).read_bytes())
    symbols = {}
    for line in subprocess.check_output([nm, "-C", path], text=True).splitlines():
        fields = line.split(maxsplit=2)
        if len(fields) == 3 and fields[1] in ("t", "T"):
            symbols[fields[2]] = int(fields[0], 16)

    if mode not in ("off", "on", "counted"):
        sys.exit(f"unknown allocator mode: {mode}")
    for name in ("grc_heap_allocated_bytes", "grc_deallocate"):
        if (name in symbols) != (mode == "counted"):
            sys.exit(f"{path}: unexpected {name} presence for mode {mode}")
    if mode == "off":
        if "grc_allocate" in symbols or "mi_malloc" in symbols:
            sys.exit(f"{path}: unexpected private allocator in default build")
        print(f"{path}: private allocator absent")
        return

    # PE32+ TLS directory contains a VA pointing to a null-terminated VA array.
    tls, _ = image.locate(image.directories[9][0], 40)
    va, = image.unpack("<Q", tls + 24)
    callbacks = []
    while True:
        offset, _ = image.locate(va - image.image_base, 8)
        address, = image.unpack("<Q", offset)
        if not address:
            break
        callbacks.append(address)
        va += 8
    for name in ("grc_heap_attach", "grc_heap_detach"):
        if callbacks.count(symbols.get(name)) != 1:
            sys.exit(f"{path}: expected one {name} in PE TLS callbacks")
    if callbacks[0] != symbols["grc_heap_attach"]:
        sys.exit(f"{path}: heap attach must precede CRT thread initialization")
    if callbacks[-1] != symbols["grc_heap_detach"]:
        sys.exit(f"{path}: heap detach must follow CRT thread destruction")
    if Path(path).suffix.lower() == ".dll":
        pe, = image.unpack("<I", 0x3C)
        entry, = image.unpack("<I", pe + 24 + 16)
        if image.image_base + entry != symbols.get("grc_dll_startup"):
            sys.exit(f"{path}: missing post-CRT allocator teardown at DLL entry")
    for prefix, count in (("operator new", 8), ("operator delete", 12)):
        found = sum(s.startswith(prefix) for s in symbols)
        if found != count:
            sys.exit(f"{path}: expected {count} {prefix} definitions, found {found}")
    print(f"{path}: allocator TLS callbacks present, 8 new and 12 delete definitions, "
          f"accounting={mode == 'counted'}")


if __name__ == "__main__":
    check(*sys.argv[1:])
