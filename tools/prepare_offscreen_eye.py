"""Build a standalone Katana offscreen Apply pass for build 21711288."""

import argparse
import hashlib
import json
import struct
from pathlib import Path

from audit_render_bindings import DEFAULT_INPUT, hex_id, parse_graph_id, read_object_records
from prepare_geometry_eye import DATABASE, DATABASE_SHA256, verified_bytes


BUILD = 21711288
GRAPH_ID = "0x7d27d0cb"
GRAPH_ASSET = f"system/{GRAPH_ID}.kidsrender"
GRAPH_SHA256 = "cb559335f4c460b5305be276a646f349fcdba1d8d155c81b6615cc47dd420644"
GRAPH_HEADER = struct.Struct("<8s6I")
NODE_HEADER = struct.Struct("<8s6I")
PROPERTY = struct.Struct("<3I")

# Stock graph 0x7D27D0CB wraps its simpler Apply in a color-only target scope.
# 0x0FD85E42 also runs Apply inside a color-only scope bound to the
# LinearLDRScene Plane, showing that the destination can be a texture.
# Each row is source index, record ID, class ID, byte size, property count,
# and the source edge. The compiled edges link the four selected records.
TEMPLATE = (
    (0, 0x102E0433, 0, 36, 0, 1),
    (57, 0x96C11E33, 0xE2C0442A, 211, 8, 58),
    (58, 0xDFA83231, 0xB2D30063, 641, 38, 59),
    (59, 0xAD06A201, 0x1F7C5CF8, 52, 1, 60),
)

BEGIN_PROPERTIES = {
    0x05D92ACC: (1, 1, 0x02),       # Flag
    0x6A68983C: (1, 1, 1),          # ColorRenderTargetNum
    0xD208055E: (5, 8, 0x0DA33736), # ColorRenderTargetObjectNameHash
    0xBFF6823E: (5, 8, 0),          # ColorRenderTargetSurfaceID
    0xC13FB0BE: (5, 1, 0),          # DepthRenderTargetObjectNameHash
    0xAF2E2D9E: (5, 1, 0),          # DepthRenderTargetSurfaceID
    0x72DB7EBD: (5, 1, 0),          # ViewObjectNameHash
    0x9075EDA0: (1, 1, 0),          # ViewID, relative to the caller's offset
}
# Descriptor 0x3355F28, schema 0x7D2E40. In this template, all other Apply
# properties are zero, including the secondary effects and temporal targets.
APPLY_NONZERO = {
    0x72DB7EBD: (5, 1, 0xE1B6A687), # ViewObjectNameHash
    0x17916AA9: (5, 1, 0xA1C83E34), # PostEffectObjectNameHash
    0xA773922C: (5, 1, 0x9C288AE0), # PostEffectParamObjectNameHash
    0x51332A47: (5, 1, 0x01DF34EB), # SceneTextureObjectNameHash
    0x56AB46F0: (5, 1, 0x4B3E039E), # DepthTextureObjectNameHash
    0x31C6BD74: (5, 1, 0x7E94C315), # NormalTextureObjectNameHash
    0x673B4423: (5, 1, 0x2A691F4A), # LightSceneTextureObjectNameHash
    0xDEB922FA: (5, 1, 0x4B3E039E), # StencilSurfaceForLightSceneObjectNameHash
}
END_PROPERTIES = {0x636CA9AE: (5, 1, 1)}  # WriteBackMask


def checked_record(source, node, expected, widths):
    index, record_id, class_id, size, count, successor = expected
    offset = node["offset"]
    end = offset + size
    padded_end = (end + 3) & ~3
    padding = source[end:padded_end]
    if (offset < GRAPH_HEADER.size or padded_end > len(source) or offset % 4
            or node["index"] != index or node["record_id"] != hex_id(record_id)
            or node["class_id"] != hex_id(class_id) or node["size"] != size
            or len(node["fields"]) != count or padding.hex() != node["padding_hex"]):
        raise ValueError(f"unexpected stock graph node {index}")
    record = bytearray(source[offset:end])
    if (NODE_HEADER.unpack_from(record) !=
            (b"INGK0000", size, record_id, class_id, int(node["flags"], 16), count, 1)
            or struct.unpack_from("<I", record, NODE_HEADER.size)[0] != successor):
        raise ValueError(f"unexpected stock graph header or edge at node {index}")

    first_property = NODE_HEADER.size + 4
    cursor = first_property + PROPERTY.size * count
    fields = {}
    for slot, item in enumerate(node["fields"]):
        header = first_property + PROPERTY.size * slot
        kind, elements, property_id = PROPERTY.unpack_from(record, header)
        width = widths[kind]
        value_end = cursor + width * elements
        if (not width or value_end > size or property_id in fields
                or item["property_id"] != hex_id(property_id) or item["type"] != kind
                or item["count"] != elements or item["element_width"] != width
                or item["header_offset"] != offset + header or item["value_offset"] != offset + cursor
                or item["raw_hex"] != record[cursor:value_end].hex()):
            raise ValueError(f"unexpected stock graph property at node {index}, field {slot}")
        fields[property_id] = (kind, elements, int.from_bytes(record[cursor:value_end], "little"), cursor)
        cursor = value_end
    if cursor != size:
        raise ValueError(f"unexpected stock graph record length at node {index}")
    return record, padding, fields


def compile_offscreen_eye(input_dir, schema_path, *, scene_color, depth, normal, light_scene, destination):
    resources = {
        "scene_color": scene_color,
        "depth": depth,
        "normal": normal,
        "light_scene": light_scene,
        "destination": destination,
    }
    if any(not 0 < key < 0xFFFFFFFF for key in resources.values()) or len(set(resources.values())) != len(resources):
        raise ValueError("expected five distinct eye resource IDs")

    schema = json.loads(schema_path.read_bytes())
    graph = schema["graphs"][GRAPH_ID]
    source = verified_bytes(input_dir / GRAPH_ASSET, GRAPH_SHA256)
    header = (b"_RGK0000", GRAPH_HEADER.size, 14, 63, 0x16805116, 0, len(source))
    if (schema["build"] != BUILD or graph["asset"] != GRAPH_ASSET or graph["sha256"] != GRAPH_SHA256
            or len(graph["nodes"]) != header[3] or GRAPH_HEADER.unpack_from(source) != header):
        raise ValueError("expected the audited offscreen stock graph for build 21711288")

    template = []
    for row in TEMPLATE:
        index = row[0]
        source_edges = [edge["to_node_index"] for edge in graph["edges"] if edge["from_node_index"] == index]
        if source_edges != [row[-1]]:
            raise ValueError(f"unexpected audited edge at stock graph node {index}")
        template.append(checked_record(source, graph["nodes"][index], row, schema["type_widths"]))

    begin, apply, end = (record[2] for record in template[1:])
    if {key: field[:3] for key, field in begin.items()} != BEGIN_PROPERTIES:
        raise ValueError("stock BeginScene no longer binds one color surface without depth")
    if ({key: field[:3] for key, field in apply.items() if field[2]} != APPLY_NONZERO
            or apply[0x9075EDA0][:3] != (1, 1, 0)):
        raise ValueError("stock Apply no longer has the audited non-temporal resource layout")
    if {key: field[:3] for key, field in end.items()} != END_PROPERTIES:
        raise ValueError("stock EndScene no longer restores the color target scope")

    database_path = input_dir / DATABASE
    database = verified_bytes(database_path, DATABASE_SHA256)
    stock_ids = {int(record["object_id"], 16) for record in read_object_records(database_path, DATABASE, database)
                 if record["object_id"] != "unknown"}
    stock_ids.update(int(ref["key"], 16) for item in schema["graphs"].values() for ref in item["references"])
    stock_ids.update(field[2] for field in APPLY_NONZERO.values())
    if stock_ids.intersection(resources.values()):
        raise ValueError("eye resource ID collides with an audited stock asset")

    bindings = (
        (1, 0xD208055E, "ColorRenderTargetObjectNameHash", destination),
        (2, 0x51332A47, "SceneTextureObjectNameHash", scene_color),
        (2, 0x56AB46F0, "DepthTextureObjectNameHash", depth),
        (2, 0x31C6BD74, "NormalTextureObjectNameHash", normal),
        (2, 0x673B4423, "LightSceneTextureObjectNameHash", light_scene),
        (2, 0xDEB922FA, "StencilSurfaceForLightSceneObjectNameHash", depth),
    )
    edits = []
    for index, property_id, name, value in bindings:
        record, _, fields = template[index]
        _, _, old, offset = fields[property_id]
        struct.pack_into("<I", record, offset, value)
        edits.append({"node_index": index, "field": name, "old": hex_id(old), "new": hex_id(value)})

    fragment = bytearray(source[:GRAPH_HEADER.size])
    for index, (record, padding, _) in enumerate(template):
        struct.pack_into("<I", record, NODE_HEADER.size, (index + 1) % len(template))
        fragment.extend(record)
        fragment.extend(padding)
    GRAPH_HEADER.pack_into(fragment, 0, *header[:3], len(template), *header[4:6], len(fragment))
    return bytes(fragment), {
        "build": BUILD,
        "source_graph": GRAPH_ID,
        "source_sha256": GRAPH_SHA256,
        "source_node_indices": [row[0] for row in TEMPLATE],
        "node_count": len(template),
        "bytes": len(fragment),
        "sha256": hashlib.sha256(fragment).hexdigest(),
        "bindings": {name: hex_id(value) for name, value in resources.items()},
        "edits": edits,
        "ready_for_game": False,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input-dir", type=Path, default=DEFAULT_INPUT)
    parser.add_argument("--schema", type=Path, help="defaults to native-graph-schema.json in the input directory")
    parser.add_argument("--scene-color-id", required=True, type=parse_graph_id)
    parser.add_argument("--depth-id", required=True, type=parse_graph_id)
    parser.add_argument("--normal-id", required=True, type=parse_graph_id)
    parser.add_argument("--light-scene-id", required=True, type=parse_graph_id)
    parser.add_argument("--output-id", required=True, type=parse_graph_id, help="independent final Plane resource ID")
    parser.add_argument("--output", required=True, type=Path, help="new .kidsrender file")
    args = parser.parse_args()
    try:
        graph, report = compile_offscreen_eye(
            args.input_dir, args.schema or args.input_dir / "native-graph-schema.json",
            scene_color=int(args.scene_color_id, 16), depth=int(args.depth_id, 16),
            normal=int(args.normal_id, 16), light_scene=int(args.light_scene_id, 16),
            destination=int(args.output_id, 16),
        )
        with args.output.open("xb") as output:
            output.write(graph)
    except (IndexError, KeyError, OSError, ValueError, struct.error) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
