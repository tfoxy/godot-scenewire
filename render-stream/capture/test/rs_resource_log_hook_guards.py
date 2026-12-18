"""Check that only development builds run the resource logging taps."""

from pathlib import Path
import re
import sys


def source_in_mode(source, dev_paths):
    # Keep both sides of unrelated preprocessor conditions. Only the development
    # switch can establish that the diagnostic code is absent from OFF.
    conditions = []
    lines = []
    for line in source.splitlines():
        directive = re.fullmatch(r"\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b\s*(.*)", line)
        if directive is None:
            if False not in conditions:
                lines.append(line)
            continue
        kind, expr = directive.groups()
        if kind in ("if", "ifdef", "ifndef"):
            if kind == "if" and expr == "SCENEWIRE_DEV_PATHS":
                conditions.append(dev_paths)
            else:
                conditions.append(None)
        elif kind == "else":
            if conditions[-1] is not None:
                conditions[-1] = not conditions[-1]
        elif kind == "elif":
            if conditions[-1] is not None or "SCENEWIRE_DEV_PATHS" in expr:
                raise ValueError(f"unexpected development guard: {line}")
        else:
            conditions.pop()
    return "\n".join(lines)


def function(source, name):
    match = re.search(rf"^void {name}\([^{{]*\{{(.*?)^}}", source, re.M | re.S)
    if match is None:
        raise ValueError(f"missing function {name}")
    return match[1]


def main(src_dir):
    sources = [
        (Path(src_dir) / name).read_text()
        for name in ("hooks.cpp", "hooks_canvas.cpp", "hooks_materials.cpp", "hooks_viewports.cpp")
    ]
    on = "\n".join(source_in_mode(source, True) for source in sources)
    off = "\n".join(source_in_mode(source, False) for source in sources)
    failures = []
    checks = 0

    def expect(passed, message):
        nonlocal checks
        checks += 1
        if not passed:
            failures.append(message)

    for name, method in (
        ("hook_set_default_texture_filter", "canvas_item_set_default_texture_filter"),
        ("hook_set_default_texture_repeat", "canvas_item_set_default_texture_repeat"),
        ("hook_viewport_set_default_texture_filter", "viewport_set_default_texture_filter"),
        ("hook_viewport_set_default_texture_repeat", "viewport_set_default_texture_repeat"),
        ("hook_set_material", "canvas_item_set_material"),
        ("hooks_adopt_item_material", "canvas_item_set_material"),
        ("hook_set_use_parent_material", "canvas_item_set_use_parent_material"),
        ("hook_set_instance_shader_parameter", "canvas_item_set_instance_shader_parameter"),
        ("hooks_adopt_instance_param", "canvas_item_set_instance_shader_parameter"),
        ("hook_set_canvas_modulate", "canvas_set_modulate"),
        ("hook_canvas_light_attach_to_canvas", "canvas_light_attach_to_canvas"),
        ("hook_viewport_remove_canvas", "viewport_remove_canvas"),
        ("hook_viewport_set_global_canvas_transform", "viewport_set_global_canvas_transform"),
        ("hook_viewport_set_canvas_stacking", "viewport_set_canvas_stacking"),
        ("hook_canvas_set_item_mirroring", "canvas_set_item_mirroring"),
        ("hook_canvas_set_item_repeat", "canvas_set_item_repeat"),
        ("hook_canvas_set_parent", "canvas_set_parent"),
    ):
        off_body = function(off, name)
        call = f"resources().{method}("
        expect(call in function(on, name), f"{name} lost the {method} tap in ON")
        expect(call not in off_body, f"{name} still calls {method} in OFF")
        for diagnostic in ("log_active(", "tap_context("):
            expect(diagnostic not in off_body, f"{name} still uses {diagnostic} in OFF")
        expect("mirror()." in off_body, f"{name} lost its mirror call in OFF")
        if name.startswith("hook_"):
            expect("original<" in off_body, f"{name} lost its original call in OFF")

    for name in (
        "hook_set_instance_shader_parameter",
        "hooks_adopt_instance_param",
    ):
        on_body = function(on, name)
        off_body = function(off, name)
        for operation in ("rs::decode_variant(", "rs::materialize_param_texture(",
                          "mirror().set_instance_shader_parameter("):
            expect(operation in off_body, f"{name} lost {operation} in OFF")
        for diagnostic in ("now_ns(", "MaterialParamCopy", "describe_material_param("):
            expect(diagnostic in on_body, f"{name} lost {diagnostic} in ON")
            expect(diagnostic not in off_body, f"{name} still uses {diagnostic} in OFF")
    hook = function(off, "hook_set_instance_shader_parameter")
    expect("rs::decode_string_name(" in hook, "OFF lost the instance parameter name decode")

    for message in failures:
        print(f"FAIL: {message}", file=sys.stderr)
    print(f"Resource log hook guards: {checks} checks, {len(failures)} failure(s)")
    return bool(failures)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
