"""The calls that can hand a headless shim's private CanvasTexture, particles or skeleton RID
to the engine. free() is judged by itself (fork_layouts.py, private-rid-free).

Each entry says where the RID arrives, where the call and the command it queues may write it,
and, where the walk (rid_walk.py) cannot show the call, what it reports there. fork_layouts.py
walks the entries
(private-rid-calls). `unclassified` compares them with the capture's own hooks.
"""

from __future__ import annotations

import os
import re
from typing import NamedTuple

FORK, OFFICIAL = "fork", "official"
BOTH = (FORK, OFFICIAL)

ARGUMENTS = ("rdi", "rsi", "rdx", "rcx", "r8", "r9")


def reg(name):
    """By value in that register."""
    return ("reg", name)


def stack(offset):
    """On the stack, `offset` bytes past the return address."""
    return ("stack", offset)


def variant(name):
    """Inside a Variant passed by reference: type RID, the value 8 bytes in."""
    return ("variant", name)


class Entry(NamedTuple):
    where: tuple
    # (place, offset, size) of every write of the RID, or of a value made from it, outside the
    # walk's own frame. A place is "command" (the block of the queued command), "returned" (what
    # a skipped call returned), "block" (a new block that is not the command), "stack" (the
    # caller's frame) or "unnamed" (nowhere the walk can name; no offset).
    writes: frozenset
    # The call returns through memory, so %rdi is that slot and the object is in %rsi.
    sret: bool = False


def command(offset):
    return ("command", offset, 8)


def returned(offset, size=8):
    return ("returned", offset, size)


def unnamed(size=8):
    return ("unnamed", None, size)


def entry(where, *writes, sret=False):
    return Entry(where, frozenset(writes), sret)


ENTRIES: dict[str, Entry] = {
    # Canvas items. Beside the queued command, these write into the item's own command list, at
    # places the walk only partly names.
    "canvas_item_add_texture_rect": entry(reg("rcx"), command(64), returned(80), unnamed()),
    "canvas_item_add_texture_rect_region": entry(
        reg("rcx"), command(80), returned(80), unnamed(2), unnamed(4), unnamed()),
    "canvas_item_add_msdf_texture_rect_region": entry(
        reg("rcx"), command(88), returned(80), unnamed(4), unnamed()),
    "canvas_item_add_lcd_texture_rect_region": entry(
        reg("rcx"), command(72), returned(80), unnamed(4), unnamed()),
    "canvas_item_add_nine_patch": entry(
        reg("r8"), command(88), returned(52, 16), returned(96), unnamed(16), unnamed()),
    "canvas_item_add_primitive": entry(reg("r9"), command(40), returned(152), unnamed()),
    "canvas_item_add_polygon": entry(reg("r9")),
    "canvas_item_add_triangle_array": entry(
        stack(16), command(48), returned(48), ("stack", 24, 8), unnamed(16), unnamed()),
    "canvas_item_add_mesh": entry(reg("r9"), command(40), returned(80), unnamed()),
    "canvas_item_add_multimesh": entry(reg("rcx"), command(40), returned(32), unnamed()),
    "canvas_item_add_particles": entry(reg("rdx"), command(48), returned(24), unnamed()),
    "canvas_item_add_particles#texture": entry(reg("rcx"), command(40), returned(32), unnamed()),
    "canvas_light_set_texture": entry(reg("rdx"), command(40), unnamed()),
    "canvas_item_set_material": entry(reg("rdx"), command(40), unnamed()),
    "canvas_item_set_instance_shader_parameter": entry(variant("rcx")),
    # Textures.
    "texture_2d_update": entry(reg("rsi"), command(56)),
    "texture_3d_update": entry(reg("rsi"), command(56)),
    "texture_external_update": entry(reg("rsi"), command(56)),
    "texture_proxy_update": entry(reg("rsi"), command(48)),
    "texture_proxy_update#to": entry(reg("rdx"), command(40)),
    "texture_2d_get": entry(reg("rdx"), command(48), sret=True),
    "texture_2d_layer_get": entry(reg("rdx"), command(56), sret=True),
    "texture_3d_get": entry(reg("rdx"), command(48), sret=True),
    "texture_replace": entry(reg("rsi"), command(48)),
    "texture_replace#by": entry(reg("rdx"), command(40)),
    "texture_set_size_override": entry(reg("rsi"), command(48)),
    "texture_set_path": entry(reg("rsi"), command(48)),
    "texture_get_path": entry(reg("rdx"), command(48), sret=True),
    "texture_drawable_generate_mipmaps": entry(reg("rsi"), command(40)),
    "texture_get_format": entry(reg("rsi"), command(48)),
    "texture_set_detect_3d_callback": entry(reg("rsi"), command(56)),
    "texture_set_detect_normal_callback": entry(reg("rsi"), command(56)),
    "texture_set_detect_roughness_callback": entry(reg("rsi"), command(56)),
    "texture_set_force_redraw_if_visible": entry(reg("rsi"), command(48)),
    "texture_get_rd_texture": entry(reg("rsi"), command(56)),
    "texture_get_native_handle": entry(reg("rsi"), command(56)),
    "texture_proxy_create": entry(reg("rsi"), command(40)),
    "texture_drawable_blit_rect": entry(reg("rsi")),
    # CanvasTextures.
    "canvas_texture_set_channel": entry(reg("rsi"), command(56)),
    "canvas_texture_set_channel#texture": entry(reg("rcx"), command(40)),
    "canvas_texture_set_shading_parameters": entry(reg("rsi"), command(64)),
    "canvas_texture_set_texture_filter": entry(reg("rsi"), command(48)),
    "canvas_texture_set_texture_repeat": entry(reg("rsi"), command(48)),
    # Materials and shader parameters.
    "material_set_param": entry(variant("rcx"), command(48)),
    "shader_set_default_texture_parameter": entry(reg("rcx"), command(48)),
    "global_shader_parameter_add": entry(variant("rcx"), command(48)),
    "global_shader_parameter_set": entry(variant("rdx"), command(48)),
    "global_shader_parameter_set_override": entry(variant("rdx"), command(48)),
    # The 3D and environment calls a game can hand a texture or particles to.
    "instance_set_base": entry(reg("rdx"), command(40), returned(0), returned(24), unnamed()),
    "instance_create2": entry(reg("rsi")),
    "instance_geometry_set_shader_parameter": entry(variant("rcx")),
    "light_set_projector": entry(reg("rdx"), command(40)),
    "light_area_set_texture": entry(reg("rdx"), command(40)),
    "decal_set_texture": entry(reg("rcx"), command(40)),
    "particles_collision_set_field_texture": entry(reg("rdx"), command(40)),
    "viewport_set_vrs_texture": entry(reg("rdx"), command(40)),
    "environment_set_adjustment": entry(reg("r8"), command(40), unnamed()),
    "environment_set_glow": entry(reg("r9"), command(40), unnamed()),
    "lightmap_set_textures": entry(reg("rdx"), command(48)),
    "lightmap_set_shadowmask_textures": entry(reg("rdx"), command(40)),
    "bake_render_uv2": entry(reg("rdx"), command(64), sret=True),
    "bake_render_area_light_atlas": entry(reg("rsi")),
    # Particles.
    **{name: entry(reg("rsi"), command(48)) for name in (
        "particles_set_mode particles_set_emitting particles_get_emitting particles_set_amount "
        "particles_set_amount_ratio particles_set_lifetime particles_set_one_shot "
        "particles_set_pre_process_time particles_request_process_time particles_set_explosiveness_ratio "
        "particles_set_randomness_ratio particles_set_speed_scale particles_set_use_local_coordinates "
        "particles_set_process_material particles_set_fixed_fps particles_set_interpolate "
        "particles_set_fractional_delta particles_set_collision_base_size particles_set_seed "
        "particles_set_transform_align particles_set_transform_align_channel_filter "
        "particles_set_transform_align_axis particles_set_trails particles_is_inactive "
        "particles_set_subemitter particles_set_draw_order particles_set_draw_passes "
        "particles_set_interp_to_end").split()},
    "particles_get_current_aabb": entry(reg("rdx"), command(48), sret=True),
    "particles_set_custom_aabb": entry(reg("rsi"), command(64)),
    "particles_set_trail_bind_poses": entry(reg("rsi"), command(56)),
    "particles_set_draw_pass_mesh": entry(reg("rsi"), command(56)),
    "particles_set_emitter_velocity": entry(reg("rsi"), command(56)),
    "particles_set_emission_transform": entry(reg("rsi"), command(88)),
    "particles_emit": entry(reg("rsi"), command(136)),
    "particles_request_process": entry(reg("rsi"), command(40)),
    "particles_restart": entry(reg("rsi"), command(40)),
    "particles_set_subemitter#sub": entry(reg("rdx"), command(40)),
    # Skeletons. The transform getters return through a hidden first argument.
    "skeleton_allocate_data": entry(reg("rsi"), command(48)),
    "skeleton_get_bone_count": entry(reg("rsi"), command(48)),
    "skeleton_bone_set_transform": entry(reg("rsi"), command(96)),
    "skeleton_bone_get_transform": entry(reg("rdx"), command(56), sret=True),
    "skeleton_bone_set_transform_2d": entry(reg("rsi"), command(72), unnamed()),
    "skeleton_bone_get_transform_2d": entry(reg("rdx"), command(56), sret=True),
    "skeleton_set_base_transform_2d": entry(reg("rsi"), command(64)),
    "skeleton_set_bone_transforms_2d": entry(reg("rsi"), command(72)),
    "canvas_item_attach_skeleton": entry(reg("rdx"), command(40), unnamed()),
    "instance_attach_skeleton": entry(reg("rdx"), command(40), unnamed()),
}

# Never walked: the RIDs arrive in an array, which the walk does not follow.
NOT_WALKED = {
    "texture_drawable_blit_rect": "the RIDs arrive in an array; not walked",
    "bake_render_area_light_atlas": "the RIDs arrive in an array; not walked",
}

# The kinds of problem the walk reports (rid_walk.py).
ADDRESS = "address made from the RID"
BRANCH = "signed or sign test of the RID"
INDEXED = "indexed read of memory that holds the RID"
CALLS = "calls through the RID"
JUMP = "jump the walk cannot follow"
KEPT = "a queued command in which the RID was not found"
LIBRARY = "library call receives the RID"
NEAR_ARGUMENTS = "unresolved call with the RID near its stack arguments"
RECEIVES = "unresolved call receives the RID"
RECURSION = "recursion"
SKIPPED = "the RID is put where a skipped callee was handed the address"
STATES = "too many states"
STRING = "string instruction reads memory that holds the RID"
UNMODELLED = "instruction the walk does not model"


def described(write: tuple) -> str:
    place, offset, size = write
    return f"{place}{'' if offset is None else f'+{offset:#x}'} ({size} bytes)"


class NotShown(NamedTuple):
    """One call on one engine that the walk does not show. `problems` and `writes` are what the
    walk reports, and the check holds it to them: the kinds of problem, and the writes of the RID
    the entry does not name. `hand` is what reading the instructions adds, which nothing checks."""
    problems: frozenset
    writes: frozenset = frozenset()
    hand: str = ""

    def __str__(self) -> str:
        line = f"the walk reports {', '.join(sorted(self.problems))}"
        if self.writes:
            line += "; beyond its entry it writes the RID to " + ", ".join(
                map(described, sorted(self.writes, key=str)))
        return line + (f"; by hand, unchecked: {self.hand}" if self.hand else "; not traced")


def _not_shown(*problems: str, writes: tuple = (), hand: str = "") -> NotShown:
    return NotShown(frozenset(problems), frozenset(writes), hand)


_STORED = (("command", 48, 8), ("unnamed", None, 8))
_PARAMETER_PROBLEMS = (RECEIVES, RECURSION, STATES)
_PARAMETER = {
    FORK: _not_shown(*_PARAMETER_PROBLEMS, STRING, writes=_STORED),
    OFFICIAL: _not_shown(*_PARAMETER_PROBLEMS, writes=_STORED),
}
_POLYGON = (("command", 40, 8), ("returned", 48, 8))

# Walked, and not shown. Each is walked all the same: the walk has to report exactly what is
# listed, so that this list stays true. label -> {engine: NotShown}.
NOT_SHOWN: dict[str, dict[str, NotShown]] = {
    "canvas_item_attach_skeleton": {engine: _not_shown(
        ADDRESS, hand="the addresses are in the item's command list, separate from its skeleton field")
        for engine in BOTH},
    "instance_attach_skeleton": {engine: _not_shown(
        ADDRESS, UNMODELLED, hand="the bit test uses the instance base type and the addresses come "
        "from its geometry data, separate from its skeleton field") for engine in BOTH},
    "canvas_item_add_polygon": {
        FORK: _not_shown(STATES, writes=_POLYGON),
        OFFICIAL: _not_shown(BRANCH, writes=(*_POLYGON, ("unnamed", None, 8), ("unnamed", None, 16)),
                             hand="it cannot tell the size of the triangle index list from the RID, "
                                  "and what it tests is not the RID")},
    "canvas_item_add_triangle_array": {FORK: _not_shown(
        UNMODELLED, hand="it cannot tell the points it compares from the RID, and they are not the RID")},
    "canvas_item_set_instance_shader_parameter": {
        **_PARAMETER,
        FORK: _not_shown(*_PARAMETER_PROBLEMS, NEAR_ARGUMENTS, STRING, writes=_STORED)},
    "texture_3d_get": {FORK: _not_shown(STATES)},
    "instance_set_base": {OFFICIAL: _not_shown(STATES)},
    "instance_create2": {
        FORK: _not_shown(ADDRESS, CALLS, JUMP, NEAR_ARGUMENTS, writes=(
            ("command", 40, 8), ("returned", 0, 8), ("returned", 24, 8), ("unnamed", None, 8))),
        OFFICIAL: _not_shown(ADDRESS, KEPT, NEAR_ARGUMENTS, STATES,
                             writes=(("command", 40, 8), ("unnamed", None, 8)))},
    "instance_geometry_set_shader_parameter": _PARAMETER,
}


def not_shown(engine: str) -> dict[str, str]:
    """label -> why, for one engine: what is not walked and what the walk cannot show."""
    return {**{label: str(each[engine]) for label, each in NOT_SHOWN.items() if engine in each},
            **NOT_WALKED}


def stored_unnamed() -> list[str]:
    """The entries whose writes include a place the walk cannot name."""
    return sorted(label for label, each in ENTRIES.items() if any(w[0] == "unnamed" for w in each.writes))


def variant_calls() -> list[str]:
    """The calls that take the RID as a Variant, by name."""
    return sorted({label.split("#")[0] for label, each in ENTRIES.items() if each.where[0] == "variant"})


# --- The comparison with the capture's hooks ----------------------------------------------

# Parameter names that are never a headless shim's private RID or a Variant.
OTHER_OBJECTS = frozenset(
    "item viewport canvas parent mesh multimesh material shader light camera scenario instance "
    "next next_pass".split())
# (method, parameter) the name alone does not settle: a material's RID.
OTHER_PARAMETERS = frozenset({("material_set_next_pass", "rid"), ("material_set_render_priority", "rid")})
# `const void *` parameters that are a StringName or a String, never a Variant.
STRINGS = frozenset("name code path path_hint".split())
# Judged by private-rid-free.
FREE = "free"


def hooked(sources: dict[str, str]) -> dict[str, list[str]]:
    """method -> the parameters of its hook, `self` apart, from the capture's hook sources."""
    text = "\n".join(sources.values())
    table = re.findall(r'\{(k\w+),\s*"(\w+)",', sources["hooks_state.cpp"])
    thunks = {key: found[1] for key, body in re.findall(r"thunk_ptr<(k\w+)>\(\)\s*\{(.*?)\}\n", text, re.S)
              if (found := re.search(r"&(hook_\w+)", body))}
    signatures = {name: [" ".join(p.split()) for p in params.split(",") if p.strip()] for name, params
                  in re.findall(r"^[^\n=;{}]*?\b(hook_\w+)\(void \*(?:self)?([^)]*)\)", text, re.M)}
    if not table:
        raise ValueError("no hook table in hooks_state.cpp")
    unread = [method for key, method in table if thunks.get(key) not in signatures]
    if unread:
        raise ValueError("no signature found for the hooks of " + ", ".join(unread))
    return {method: signatures[thunks[key]] for key, method in table}


def hook_sources(directory: str) -> dict[str, str]:
    out = {}
    for name in sorted(os.listdir(directory)):
        if name.startswith("hooks") and name.endswith(".cpp"):
            with open(os.path.join(directory, name), encoding="utf-8") as handle:
                out[name] = handle.read()
    return out


def arrivals(parameters: list[str]):
    """(parameter, where it arrives) for a method's parameters, `this` in %rdi before them."""
    registers, on_stack = list(ARGUMENTS[1:]), 0
    for parameter in parameters:
        if re.match(r"(?:float|double)\b[^*]*\Z", parameter):
            continue  # passed in a vector register
        if registers:
            yield parameter, ("reg", registers.pop(0))
        else:
            yield parameter, ("stack", on_stack)
            on_stack += 8


def unclassified(hooks: dict[str, list[str]]) -> list[str]:
    """What the hooks forward that could be a shim's RID and has no entry that says so."""
    out = []
    for method, parameters in hooks.items():
        for parameter, where in arrivals(parameters):
            rid = re.search(r"\bRID\b[\s*&]*(\w+)\Z", parameter)
            value = re.match(r"const void \*(\w+)\Z", parameter)
            if rid:
                name = rid[1]
                if name in OTHER_OBJECTS or (method, name) in OTHER_PARAMETERS or method == FREE:
                    continue
                expected = where
            elif value and value[1] not in STRINGS:
                name, expected = value[1], ("variant", where[1])
            else:
                continue
            if not any(label.split("#")[0] == method and each.where == expected
                       for label, each in ENTRIES.items()):
                out.append(f"{method}: {name} in {' '.join(map(str, expected))}")
    return out
