"""Item metadata and resource hint fixtures for a patch scene."""

from copy import deepcopy

from advisory_cases import hint_for, unhint
from associated_cases import item_meta
from errors import rewrite
from scene_cases import particles, scene_records
from wire import assemble, before, resolved

FULLS = {1, 5, 16, 21, 26}
RESTAMPS = {(12, 7): 4, (17, 1): 2}
GRANT = dict(fields=["class", "scene", "path", "instance_id", "mouse_filter"],
             groups=["rs_hand", "rs_ui"], meta_keys=["rs_tag"])
REQUEST = GRANT | {"fields": ["class", "script", *GRANT["fields"][1:]]}


def base_records(states, **options):
    return scene_records(states, "2" * 32, "a" * 32, fulls=FULLS, **options)


def names(item, seq):
    scene = None if item % 5 == 0 else f"res://scenes/s{item % 3}.tscn"
    path = None if scene is None else ("." if item % 3 == 0 else f"Box/Node{item % 4}")
    instance = {5: "18446744073709551615", 10: None}.get(item, str(30000000000 + item * 1000003))
    mouse = None if item % 4 == 2 else (item % 3) | (4 if item in (5, 7) else 0)
    for (at, candidate), value in RESTAMPS.items():
        if candidate == item and at <= seq:
            mouse = value
    return dict(
        zip(GRANT["fields"], (
            ("Control", "Label", "Sprite2D", "TextureRect")[item % 4],
            scene, path, instance, mouse,
        ), strict=True),
        groups=item % 4,
        meta={"rs_tag": None if item % 2 else f"tag{item % 6}"},
    )


def metadata_records(states, records):
    table = {}
    previous_ids = set()
    rows = [records[0]]
    positions = {}
    snapshots = []
    for seq, (state, tx) in enumerate(zip(states, records[1:], strict=True), 1):
        full = tx[0]["encoding"] == "full"
        ids = set(state["items"])
        changed = ids if full else (ids - previous_ids) | {
            item for at, item in RESTAMPS if at == seq and item in previous_ids
        }
        info = {item: None if item in (3, 13) else names(item, seq) for item in sorted(ids)}
        snapshots.append(info)
        if full or changed:
            if full:
                table = {}
            start = len(table)

            def index(value):
                return None if value is None else table.setdefault(value, len(table))

            metadata = []
            for item in sorted(changed):
                values = info[item]
                if values is None:
                    metadata.append([item])
                    continue
                metadata.append([
                    item, *(index(values[k]) for k in ("class", "scene", "path")),
                    values["instance_id"], values["mouse_filter"], values["groups"],
                    index(values["meta"]["rs_tag"]),
                ])
            positions[seq] = len(rows)
            rows.append(item_meta("full" if full else "delta", GRANT if full else None,
                                  start, list(table)[start:], metadata))
        rows.append(tx)
        previous_ids = ids
    return rows, positions, snapshots


def metadata_cases(suite):
    states = particles.STATES
    rows, positions, snapshots = metadata_records(states, base_records(states))
    data, decoded = assemble(rows)
    oracle = resolved([particles.resolved_state(state) for state in states])
    for tx, info in zip(oracle["transactions"], snapshots, strict=True):
        tx["item_meta"] = dict(grant=GRANT, items=info)
    suite.valid("item-meta", data, decoded, ("item-meta", oracle))
    suite.index["valid"][-1]["item_meta_asked"] = REQUEST

    # Out-of-band hello context controls whether an otherwise valid record is expected.
    suite.index["contextual_invalid"] = [
        suite.output("invalid/item-meta-unexpected.rs24", data)
        | dict(version=24, error="item-meta-unexpected", item_meta_asked="none")
    ]

    def edit(seq, field, name, code, change):
        index = positions[seq]
        suite.invalid("item-meta-" + name, rewrite(data, index, lambda meta, _: change(meta[field])), code)

    fourth = positions[4]
    fifth = positions[5]
    suite.invalid("item-meta-orphan", assemble(
        rows + [item_meta("delta", None, len(rows[positions[26]][0]["strings"]), [], [])], companions=False,
    )[0], "item-meta-orphan")
    suite.invalid("item-meta-form", assemble(rows[:fourth] + [rows[1]] + rows[fourth+1:],
                                             companions=False)[0], "item-meta-form")
    suite.invalid("item-meta-missing", assemble(rows[:fifth] + rows[fifth+1:],
                                                companions=False)[0], "item-meta-missing")
    edit(4, "items", "id", "item-meta-id", lambda values: values.append([99]))
    suite.invalid("item-meta-string", rewrite(data, fourth, lambda meta, _: meta.update(
        strings_from=meta["strings_from"] + 1,
    )), "item-meta-string")
    for seq, item, name, column, value in (
        (1, 1, "instance-id-number", 4, 30000001000003),
        (4, 6, "instance-id-zero", 4, "0"),
        (1, 1, "instance-id-leading-zero", 4, "030000001000003"),
        (1, 2, "instance-id-long", 4, "100000000000000000000"),
        (5, 4, "instance-id-empty", 4, ""),
        (12, 7, "mouse-filter-range", 5, 7),
        (1, 1, "mouse-filter-string", 5, "1"),
        (4, 7, "string-column", 1, "TextureRect"),
    ):
        def change(values):
            row = next(row for row in values if row[0] == item)
            row[column] = value

        edit(seq, "items", name, "item-meta-schema", change)
    edit(1, "items", "schema", "item-meta-schema", lambda values: values[0].pop())
    edit(1, "items", "mouse-filter-missing", "item-meta-schema", lambda values: values[0].pop(5))

    hint_orphan = [*rows[:2], hint_for(rows[2][0]["textures"][0]), *rows[2:]]
    suite.invalid("hint-orphan", assemble(hint_orphan, companions=False)[0], "item-meta-orphan")


def hint_cases(suite):
    states = deepcopy(particles.STATES)
    for seq, state in enumerate(states, 1):
        if seq < 9:
            continue
        size = (15, 13) if seq < 13 else (17, 12) if seq < 17 else None
        state["textures"][11]["version"] += 1 if seq < 13 else 2 if seq < 17 else 3
        if size is not None:
            state["textures"][11]["size_override"] = list(size)
    rows = base_records(states)
    snapshots = [particles.resolved_state(state) for state in states]
    updates = {}
    for seq, (state, tx, snapshot) in enumerate(zip(states, rows[1:], snapshots, strict=True), 1):
        if seq in (9, 13, 17) and not any(t["id"] == 11 for t in tx[0]["textures"]):
            entry = next(t for t in snapshot["textures"] if t["id"] == 11)
            tx[0]["textures"].append(dict(entry))
            tx[0]["textures"].sort(key=lambda t: t["id"])
        size = state["textures"].get(11, {}).get("size_override")
        if size is not None:
            for entries in (tx[0]["textures"], snapshot["textures"]):
                for i, entry in enumerate(entries):
                    if entry["id"] == 11:
                        entries[i] = before(entry, "canvas", {"size_override": size})
        updates[seq] = {entry["id"]: entry for entry in tx[0]["textures"]}

    a = hint_for(updates[1][1], path="res://textures/icon.png")
    c = hint_for(updates[1][5], priority=1)
    b = hint_for(updates[3][1], cause="create", priority=2)
    g = hint_for(updates[7][11], cause="create", path="res://textures/atlas.png", priority=3)
    result = [rows[0]]
    offsets = {}
    for seq, tx in enumerate(rows[1:], 1):
        result.extend({1: [a, c], 3: [b], 7: [g]}.get(seq, []))
        offsets[seq] = len(result)
        result.append(tx)
        if seq == 12:
            result.append(unhint(c[0]["hash"]))

    data, decoded = assemble(result)
    suite.valid("hints", data, decoded, ("hints", resolved(snapshots)))

    def insert(name, seq, row, code):
        i = offsets[seq]
        suite.invalid(name, assemble(result[:i] + [row] + result[i:], companions=False)[0], code)

    insert("hint-duplicate", 3, a, "hint-duplicate")
    insert("hint-unknown", 5, unhint(states[4]["textures"][8]["hash"]), "hint-unknown")
    inline = base_records(states[:1], threshold=16777216)
    suite.invalid("hint-inline", assemble([inline[0], a, *inline[1:]], companions=False)[0], "hint-inline")
    suite.invalid("hint-meta", rewrite(data, offsets[3] - 1, lambda m, _: m.update(width=15)), "hint-meta")

    def add_block(meta, blocks):
        meta["blocks"] = [dict(name="payload", type="u8", count=1)]
        blocks.append(b"\0")

    suite.invalid("hint-blocks", rewrite(data, 2, add_block), "meta-schema")
    suite.invalid("hint-cause", rewrite(data, 1, lambda m, _: m.update(cause="game")), "meta-schema")

    def bad_size(seq, name, size, kind, code):
        def change(m, _):
            index = next(i for i, t in enumerate(m["textures"]) if t["kind"] == kind and
                         (kind == "placeholder" or t["id"] == 11))
            m["textures"][index] = before(m["textures"][index], "canvas", {"size_override": size})

        suite.invalid("size-override-" + name, rewrite(data, offsets[seq], change), code)

    bad_size(9, "equal", [16, 16], "image", "texture-entry")
    bad_size(1, "placeholder", [4, 4], "placeholder", "texture-entry")
    bad_size(9, "range", [16385, 13], "image", "meta-schema")
