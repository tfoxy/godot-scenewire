#!/usr/bin/env python3
"""Each attachment thunk is instantiated beside its piece-local hook so it can inline it."""

import argparse
from collections import Counter, defaultdict
from pathlib import Path
import re


HEADER = "hooks_internal.h"
STATE = "hooks_state.cpp"
HOOK_ID = r"k\w+"
ACCESSOR = rf"template <> void \*thunk_ptr<({HOOK_ID})>\(\)"
DEFINITION = re.compile(
    rf"^{ACCESSOR} \{{ return as_ptr\(&AttachmentThunk<({HOOK_ID}), "
    r"&(hook_\w+)>::call\); \}$",
    re.MULTILINE,
)
DECLARATION = re.compile(rf"^{ACCESSOR};$", re.MULTILINE)
SPEC = re.compile(rf'\{{({HOOK_ID}),\s*"[^"]+",\s*thunk_ptr<({HOOK_ID})>\(\)\}},')
HIDDEN_PRIMARY = 'template <HookId Id> __attribute__((visibility("hidden"))) void *thunk_ptr();'


def hook_ids(header: str) -> list[str]:
    enum = re.search(r"\benum HookId\s*:\s*size_t\s*\{([^}]+)\};", header)
    if enum is None:
        raise ValueError("HookId enum is missing")
    values = {}
    names = {}
    next_index = 0
    for item in filter(None, (item.strip() for item in enum[1].split(","))):
        match = re.fullmatch(rf"({HOOK_ID})(?:\s*=\s*({HOOK_ID}))?", item)
        if match is None or (match[2] and match[2] not in values):
            raise ValueError(f"cannot read HookId enumerator {item}")
        name, alias = match.groups()
        index = values[alias] if alias else next_index
        values[name] = index
        # kAddTriangleArray names the hook at the value shared with kRequiredHookCount.
        names[index] = name
        next_index = index + 1
    if names.get(next_index - 1) != "kHookCount" or set(names) != set(range(next_index)):
        raise ValueError("HookId must have contiguous slots ending at kHookCount")
    return [names[index] for index in range(next_index - 1)]


def conditional_thunk_lines(file: str, text: str) -> list[str]:
    """thunk_ptr lines under #if/#ifdef: a build without that condition would lose the accessor,
    declaration or kSpecs row, and the hook would silently fall back to an extra call per hooked call."""
    lines = text.splitlines()
    directives = [line.strip() for line in lines if line.strip().startswith("#")]
    # A header's include guard (#ifndef X / #define X) is the one conditional it may sit under.
    guarded = (file == HEADER and len(directives) >= 2 and re.fullmatch(r"#\s*ifndef\s+(\w+)", directives[0])
               and directives[1].split()[-1] == directives[0].split()[-1])
    base, depth, found = (1 if guarded else 0), 0, []
    for line in lines:
        stripped = line.strip()
        if re.match(r"#\s*if", stripped):
            depth += 1
        elif re.match(r"#\s*endif", stripped):
            depth -= 1
        elif "thunk_ptr" in stripped and depth > base:
            found.append(stripped)
    return found


def check(sources: dict[str, str]) -> int:
    # Keep strings such as kSpecs method names while removing C++ comments.
    without_comments = {}
    for file, text in sources.items():
        without_comments[file] = re.sub(
            r'("(?:\\.|[^"\\\n])*")|//[^\n]*|/\*.*?\*/',
            lambda match: match[1] if match[1] is not None else " " + "\n" * match[0].count("\n"),
            text,
            flags=re.DOTALL,
        )
    for file, text in without_comments.items():
        for line in conditional_thunk_lines(file, text):
            hook_id = re.search(rf"thunk_ptr<({HOOK_ID})>", line)
            name = hook_id[1] if hook_id else "the thunk_ptr primary template"
            raise ValueError(f"{name} in {file} sits under a preprocessor conditional: {line}")
    header = without_comments[HEADER]
    ids = hook_ids(header)
    if HIDDEN_PRIMARY not in header.splitlines():
        raise ValueError('thunk_ptr primary template needs __attribute__((visibility("hidden")))')

    bodies = defaultdict(list)
    accessors = {}
    for file, text in without_comments.items():
        instantiation = re.search(
            r"^[ \t]*(?:extern\s+)?(template\s+struct\s+AttachmentThunk\b[^\n]*)",
            text,
            re.MULTILINE,
        )
        if instantiation:
            raise ValueError(f"{file} explicitly instantiates {instantiation[1]}")
        # Hook definitions close at column zero, including ones with multiline signatures.
        for hook, body in re.findall(r"^\w+ (hook_\w+)\([^;{}]*\)\s*\{(.*?)^}", text, re.M | re.S):
            bodies[hook].append((file, body))
        for hook_id, thunk_id, hook in DEFINITION.findall(text):
            if file == HEADER:
                raise ValueError(f"{hook_id} ({hook}) defines its accessor in {HEADER}, expected a source file")
            if hook_id not in ids:
                raise ValueError(f"{hook_id} ({hook}) has an accessor for an unknown HookId in {file}")
            if hook_id != thunk_id:
                raise ValueError(f"{hook_id} ({hook}) in {file} returns AttachmentThunk<{thunk_id}>")
            if hook_id in accessors:
                other_file, other_hook = accessors[hook_id]
                raise ValueError(f"{hook_id} ({hook}) in {file} duplicates the accessor for "
                                 f"{other_hook} in {other_file}")
            accessors[hook_id] = (file, hook)

    declarations = Counter(DECLARATION.findall(header))
    for hook_id in sorted(declarations.keys() - set(ids)):
        raise ValueError(f"{hook_id} has a header declaration for an unknown HookId")
    for hook_id in ids:
        if hook_id not in accessors:
            raise ValueError(f"{hook_id} is missing its accessor definition")
        file, hook = accessors[hook_id]
        if declarations[hook_id] != 1:
            raise ValueError(f"{hook_id} ({hook}) has {declarations[hook_id]} header declarations, expected one")
        if len(bodies[hook]) != 1 or bodies[hook][0][0] != file:
            raise ValueError(f"{hook_id} ({hook}) needs exactly one hook definition in {file}, "
                             f"found in {[path for path, _ in bodies[hook]]}")
        _, body = bodies[hook][0]
        counts = re.findall(r"\bbump\s*\(([^()]*)\)", body)
        if [count.strip() for count in counts] != [hook_id]:
            raise ValueError(f"{hook_id} ({hook}) in {file} must call bump({hook_id}) exactly once, "
                             f"found {counts}")

    table = re.search(r"^const HookSpec kSpecs\[\] = \{\n(.*?)^};",
                      without_comments.get(STATE, ""), re.M | re.S)
    if table is None:
        raise ValueError(f"{STATE} is missing the kSpecs table")
    rows = []
    for line in filter(None, (line.strip() for line in table[1].splitlines())):
        match = SPEC.fullmatch(line)
        if match is None:
            raise ValueError(f"malformed kSpecs entry {line}")
        hook_id, accessor_id = match.groups()
        if hook_id not in accessors:
            raise ValueError(f"kSpecs has an entry for unknown HookId {hook_id}")
        if hook_id != accessor_id:
            raise ValueError(f"kSpecs entry for {hook_id} ({accessors[hook_id][1]}) "
                             f"uses thunk_ptr<{accessor_id}>")
        rows.append(hook_id)
    counts = Counter(rows)
    for hook_id in ids:
        if counts[hook_id] != 1:
            raise ValueError(f"{hook_id} ({accessors[hook_id][1]}) has "
                             f"{counts[hook_id]} kSpecs entries, expected one")

    # hook_name() indexes kSpecs directly for multimesh and particles.
    bounds = []
    for bound in ("kFirstMultimeshHook", "kLastParticlesHook"):
        match = re.search(rf"\bconstexpr HookId {bound}\s*=\s*({HOOK_ID});", header)
        if match is None or match[1] not in ids:
            raise ValueError(f"{bound} must name a HookId")
        bounds.append(ids.index(match[1]))
    first, last = bounds
    if first > last:
        raise ValueError("kFirstMultimeshHook follows kLastParticlesHook")
    for index in range(first, last + 1):
        hook_id = ids[index]
        if rows[index] != hook_id:
            raise ValueError(f"kSpecs index {index} for {hook_id} ({accessors[hook_id][1]}) "
                             f"contains {rows[index]}")
    return len(ids)


def self_test() -> None:
    hooks = {
        "kSetVisible": "hook_set_visible",
        "kSetClip": "hook_set_clip",
        "kMultimeshCreate": "hook_multimesh_create",
        "kParticlesSetMode": "hook_particles_set_mode",
        "kParticlesSetEmitting": "hook_particles_set_emitting",
    }
    enum = "enum HookId : size_t {\n" + "".join(f"  {hook_id},\n" for hook_id in hooks)
    ranges = ("constexpr HookId kFirstMultimeshHook = kMultimeshCreate;\n"
              "constexpr HookId kLastParticlesHook = kParticlesSetEmitting;\n")
    header = (enum + "  kHookCount,\n};\n" + ranges + HIDDEN_PRIMARY + "\n"
              + "".join(f"template <> void *thunk_ptr<{hook_id}>();\n" for hook_id in hooks))
    specs = {hook_id: f'    {{{hook_id}, "{hook}", thunk_ptr<{hook_id}>()}},\n'
             for hook_id, hook in hooks.items()}
    state = "const HookSpec kSpecs[] = {\n" + "".join(specs.values()) + "};\n"
    definitions = {hook_id: f"template <> void *thunk_ptr<{hook_id}>() {{ return "
                            f"as_ptr(&AttachmentThunk<{hook_id}, &{hook}>::call); }}\n"
                   for hook_id, hook in hooks.items()}
    canvas = "hooks_canvas.cpp"
    pieces = {HEADER: header, STATE: state, canvas: "", "hooks_particles.cpp": ""}
    for hook_id, hook in hooks.items():
        file = canvas if hook_id in ("kSetVisible", "kSetClip") else "hooks_particles.cpp"
        pieces[file] += f"void {hook}(bool enabled) {{\n  bump({hook_id});\n}}\n{definitions[hook_id]}"
    if check(pieces) != len(hooks):
        raise ValueError("self-test fixture did not cover every hook")

    visible_def = definitions["kSetVisible"]
    canvas_text = pieces[canvas]
    mode, emitting = specs["kParticlesSetMode"], specs["kParticlesSetEmitting"]
    swaps = {"hook_set_visible": "hook_set_clip", "hook_set_clip": "hook_set_visible"}
    swapped_hooks = re.sub(r"&(hook_set_visible|hook_set_clip)\b",
                           lambda match: "&" + swaps[match[1]], canvas_text)
    cases = (
        ("accessor returns another id's thunk",
         {canvas: canvas_text.replace("AttachmentThunk<kSetVisible,", "AttachmentThunk<kSetClip,")},
         "returns AttachmentThunk<kSetClip>"),
        ("missing declaration",
         {HEADER: header.replace("template <> void *thunk_ptr<kSetVisible>();\n", "")},
         "kSetVisible (hook_set_visible) has 0 header declarations"),
        ("accessor defined in another file",
         {canvas: canvas_text.replace(visible_def, ""), STATE: state + visible_def},
         "kSetVisible (hook_set_visible) needs exactly one hook definition in hooks_state.cpp"),
        ("kSpecs entry names another id's accessor",
         {STATE: state.replace("thunk_ptr<kSetVisible>()", "thunk_ptr<kSetClip>()")},
         "kSpecs entry for kSetVisible (hook_set_visible) uses thunk_ptr<kSetClip>"),
        ("same-signature hooks swapped",
         {canvas: swapped_hooks},
         "kSetVisible (hook_set_clip) in hooks_canvas.cpp must call bump(kSetVisible) exactly once"),
        ("declaration under a dev-paths conditional",
         {HEADER: header.replace("template <> void *thunk_ptr<kSetClip>();\n",
                                 "#if SCENEWIRE_DEV_PATHS\ntemplate <> void *thunk_ptr<kSetClip>();\n#endif\n")},
         "kSetClip in hooks_internal.h sits under a preprocessor conditional"),
        ("accessor under a conditional",
         {canvas: canvas_text.replace(visible_def, "#ifdef GRC_X\n" + visible_def + "#endif\n")},
         "kSetVisible in hooks_canvas.cpp sits under a preprocessor conditional"),
        ("kSpecs row under a conditional",
         {STATE: state.replace(specs["kSetClip"], "#if SCENEWIRE_DEV_PATHS\n" + specs["kSetClip"] + "#endif\n")},
         "kSetClip in hooks_state.cpp sits under a preprocessor conditional"),
        ("particles rows swapped",
         {STATE: state.replace(mode + emitting, emitting + mode)},
         "for kParticlesSetMode (hook_particles_set_mode) contains kParticlesSetEmitting"),
    )
    for name, mutation, message in cases:
        try:
            check(pieces | mutation)
        except ValueError as error:
            if message not in str(error):
                raise ValueError(f"self-test {name}: unexpected diagnostic {error}") from error
        else:
            raise ValueError(f"self-test accepted {name}")
    print(f"hooks_thunk self-test: {len(cases)}/{len(cases)} invalid inputs rejected")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    try:
        if args.self_test:
            self_test()
        else:
            src = Path(__file__).resolve().parents[1] / "src"
            paths = [*sorted(src.glob("hooks*.cpp")), src / HEADER]
            count = check({path.name: path.read_text(encoding="utf-8") for path in paths})
            print(f"hooks_thunk: {count} hooks checked")
    except (OSError, ValueError) as error:
        parser.exit(1, f"hooks_thunk: FAIL {error}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
