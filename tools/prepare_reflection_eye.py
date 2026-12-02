"""Prepare private native Plane definitions and binding edits for right-eye reflections."""

import argparse
import hashlib
import json
import struct
import zlib
from pathlib import Path

from audit_render_bindings import DEFAULT_INPUT, DOK_HEADER, hex_id, read_object_records
from prepare_geometry_eye import DATABASE, DATABASE_SHA256, GRAPH_ID, GRAPH_SHA256, verified_bytes


TARGETS = {
    "0xf7edb0a1": "half-size output",
    "0xf8813ee7": "full-size output",
    "0x80400bcf": "half-size history",
    "0xab287949": "full-size history",
}
NODES = {
    240: ("0x00266da8", "RealtimeLocalReflectionPass"),
    241: ("0x04a750ab", "MergeRLR2Pass"),
}
EXPECTED_FIELDS = {
    (240, "RLRRenderTargetObjectNameHash"): "0xf7edb0a1",
    (240, "RLRFullSizeRenderTargetObjectNameHash"): "0xf8813ee7",
    (240, "PrevRLRTextureObjectNameHash"): "0x80400bcf",
    (240, "FullSizePrevRLRTextureObjectNameHash"): "0xab287949",
    (241, "RLRTextureObjectNameHash"): "0xf7edb0a1",
    (241, "RLRFullSizeTextureObjectNameHash"): "0xf8813ee7",
}


def make_targets(input_dir, graphs):
    source_path = input_dir / DATABASE
    source = verified_bytes(source_path, DATABASE_SHA256)
    entries = read_object_records(source_path, DATABASE, source)
    stock = {entry["object_id"]: entry for entry in entries if entry["object_id"] in TARGETS}
    if stock.keys() != TARGETS.keys():
        raise ValueError("missing stock reflection targets")

    used = {entry["object_id"] for entry in entries}
    for graph in graphs.values():
        used.update(reference["key"] for reference in graph["references"])
    clones = {}
    records = bytearray()
    for key, role in TARGETS.items():
        entry = stock[key]
        if entry["class_id"] != "0x72233e17" or entry["bytes"] != 283:
            raise ValueError(f"unexpected Plane definition for {key}")
        clone_key = hex_id(zlib.crc32(f"DWOriginsVR.right.reflection.{key}".encode("ascii")))
        if clone_key == "0x00000000" or clone_key in used:
            raise ValueError(f"right-eye reflection key collides with {clone_key}")
        used.add(clone_key)
        start = entry["offset"]
        record = bytearray(source[start:start + entry["bytes"]])
        struct.pack_into("<I", record, 0x0C, int(clone_key, 16))
        records.extend(record)
        records.extend(bytes(-len(record) % 4))
        clones[key] = {"object_id": clone_key, "role": role, "source_offset": start}

    header = list(DOK_HEADER.unpack_from(source))
    header[3] = len(clones)
    header[5] = DOK_HEADER.size + len(records)
    return clones, DOK_HEADER.pack(*header) + records


def make_edits(graph, source, clones):
    for index, identity in NODES.items():
        node = graph["nodes"][index]
        if (node["record_id"], node["class_name"]) != identity:
            raise ValueError(f"unexpected reflection node at index {index}")

    seen = {}
    edits = []
    for node in graph["nodes"]:
        for spec in node["fields"]:
            for index, key in enumerate(spec.get("reference_values", [])):
                if key not in clones:
                    continue
                binding = (node["index"], spec.get("name"))
                if binding in seen or EXPECTED_FIELDS.get(binding) != key or spec["element_width"] != 4:
                    raise ValueError(f"unexpected reflection target binding {binding}")
                offset = spec["value_offset"] + 4 * index
                if struct.unpack_from("<I", source, offset)[0] != int(key, 16):
                    raise ValueError(f"reflection target mismatch at {offset:#x}")
                seen[binding] = key
                edits.append({"node_index": binding[0], "field": binding[1], "file_offset": offset,
                              "stock": key, "right": clones[key]["object_id"]})
    if seen != EXPECTED_FIELDS:
        raise ValueError("missing reflection target bindings")
    return edits


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path, default=DEFAULT_INPUT)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    schema = json.loads((args.input / "native-graph-schema.json").read_bytes())
    graphs = schema["graphs"]
    graph = graphs[GRAPH_ID]
    if schema["build"] != 21711288 or graph["sha256"] != GRAPH_SHA256:
        raise ValueError("expected the audited battle graph for build 21711288")
    source = verified_bytes(args.input / graph["asset"], GRAPH_SHA256)
    clones, database = make_targets(args.input, graphs)
    edits = make_edits(graph, source, clones)
    args.output.mkdir(parents=True, exist_ok=True)
    (args.output / "right-reflections.kidsobjdb").write_bytes(database)
    manifest = {"build": schema["build"], "graph": GRAPH_ID, "graph_sha256": GRAPH_SHA256,
                "database_sha256": hashlib.sha256(database).hexdigest(), "targets": clones, "edits": edits}
    (args.output / "reflection-bindings.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"Prepared {len(clones)} private Plane definitions and {len(edits)} right-eye reflection bindings.")


if __name__ == "__main__":
    main()
