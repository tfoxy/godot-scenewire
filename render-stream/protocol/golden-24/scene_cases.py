"""Resource delivery, dynamic geometry, particles and predictor cases."""

from pathlib import Path

from scene_layers import particles, predict_inputs

from case_builders import session, transaction
from predictor import split_records
from predictor_cases import predictor_cases
from wire import assemble, resolved, resource, unpack_record

meshes = particles.g11
variants = particles.g9
adoption = particles.g8
draw = particles.g6


def scene_records(states, stream_id, session_id, *, fulls=None, threshold=0, **options):
    delivery = "inline" if threshold == 16777216 else "out-of-band"
    hello, blocks = session(variants.session_record(
        stream_id, "file", "full" if fulls is None else "patch", session_id,
        delivery=delivery, **options,
    ))
    if 0 < threshold < 16777216:
        hello["resources"].update(delivery="mixed", inline_max_bytes=threshold)
    records = [(hello, blocks)]
    carried = set()
    for seq, state in enumerate(states, 1):
        eligible = [
            digest for digest in meshes.names(state)
            if len(meshes.PAYLOADS[digest]) <= threshold
        ] if threshold else []
        for digest in eligible:
            if digest not in carried:
                records.append(resource(meshes.PAYLOADS[digest]))
        carried = set(eligible)
        if fulls is None or seq in fulls:
            raw = draw.full_transaction_bytes(seq, seq, state)
        else:
            raw = draw.patch_transaction_bytes(seq, seq, seq - 1, states[seq - 2], state)
        records.append(transaction(raw))
    return records


def scene_cases(suite):
    alias_groups = {
        "dec.grt": adoption.PAYLOAD_DEC, "rgbaf.grt": adoption.PAYLOAD_RGBAF,
        "rh.grt": adoption.PAYLOAD_RH, "mip16.grt": variants.PAYLOAD_MIP16,
        "dxt5-4x4.grt": variants.PAYLOAD_DXT5_4,
        "dxt5-16x16-mips.grt": variants.PAYLOAD_DXT5_16M,
        "uastc-16x16-mips.ktx2": variants.KTX2_16, "uastc-4x4.ktx2": variants.KTX2_4,
        "shader-ppm.grp": particles.PPM_PAYLOAD,
    }
    for alias, payload in alias_groups.items():
        suite.payload(alias, payload)

    def add(name, states, stream, sid, oracle=None, **options):
        records = scene_records(states, stream, sid, **options)
        data, decoded = assemble(records)
        suite.valid(name, data, decoded, (oracle or name, resolved(
            [particles.resolved_state(state) for state in states]
        )))
        return records, data

    states = particles.STATES
    add("scene-full", states, "1" * 32, "0123456789abcdef" * 2, "scene")
    patch, _ = add("scene-patch", states, "2" * 32, "fedcba9876543210" * 2, "scene",
                   fulls={1, 5, 16, 21, 26})
    add("scene-inline", states, "3" * 32, "3" * 32, "scene", threshold=16777216)
    add("scene-mixed", states, "4" * 32, "4" * 32, "scene",
        fulls={1, 5, 16, 21, 26}, threshold=210)
    add("adoption-off", [meshes.mini_state({})], "5" * 32, "5" * 32,
        adoption=None, decode="off", mode="rgba", encoder=None)
    etc1s = (Path(__file__).resolve().parent / "inputs" / "etc1s-4x4.ktx2").read_bytes()
    etc1s_hash = suite.payload("etc1s-4x4.ktx2", etc1s)
    pixels = bytes(channel for i in range(16) for channel in
                   (19 + 13 * i, 255 - 11 * i, (7 + 17 * i) & 255, 255))
    decoded_body = draw.build_payload("RGBA8", 4, 4, False, pixels)
    decoded_hash = suite.payload("etc1s-decoded.grt", decoded_body)
    both = meshes.mini_state({})
    both["items"][1]["commands"] = [
        draw.add_texture_rect(1, False, False, [0.0, 0.0, 16.0, 16.0])
    ]
    both["textures"][1] = dict(draw.texture(
        kind="image", version=1, hash=decoded_hash, format="RGBA8",
        width=4, height=4, payload_bytes=len(decoded_body),
    ), variants=[variants.variant("etc1s", etc1s_hash, len(etc1s),
                                  params=variants.ENCODER + "/etc1s-q128/linear")])
    # Recover the two local bodies through the ordinary inline resource path.
    meshes.PAYLOADS.update({etc1s_hash: etc1s, decoded_hash: decoded_body})
    add("variants-etc1s", [both], "6" * 32, "6" * 32, mode="basis-etc1s",
        adoption=None, decode="off", threshold=16777216)
    prepare = meshes._copy(both)
    prepare["textures"][1] = prepare["textures"][1] | dict(variants=[
        variants.block_variant(variants.HASH_DXT5_4, variants.PAYLOAD_DXT5_4, "DXT5"),
        variants.uastc_variant(variants.KTX2_4),
    ])
    add("texture-prepare", [prepare], "7" * 32, "7" * 32,
        adoption=None, decode="off", threshold=16777216)
    predict, _ = add("predict", predict_inputs.PREDICT_STATES, "e" * 32, "d" * 32,
                        fulls={1, 7}, adoption=None, decode="off")
    for name, payload in (
        ("mesh1-dyn", meshes.MESH1_DYN_PAYLOAD),
        ("mesh1-tri", meshes.MESH1_TRI_PAYLOAD),
        ("mesh2-tri", meshes.MESH2_TRI_PAYLOAD),
    ):
        suite.index.setdefault("dynamic", []).append(suite.output(
            f"dynamic/{name}.body", meshes.body_of(payload)
        ))
    scene_errors(suite)
    predictor_cases(suite, patch, predict)



def normalize_scene_vector(data):
    records = []
    for raw in split_records(data, data[:8]):
        meta, blocks = unpack_record(raw)
        if meta["type"] == "session":
            records.append(session(raw))
        elif meta["type"] == "transaction":
            records.append(transaction(raw))
        elif meta["type"] != "end":
            records.append((meta, blocks))
    return assemble(records, companions=False)[0]


def scene_errors(suite):
    for layer in (adoption, variants, particles.g10, meshes, particles):
        for name, entry in layer.build_invalid_vectors().items():
            raw, code, *_ = entry
            suite.invalid(name, normalize_scene_vector(raw), code)
