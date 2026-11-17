"""Compile candidate per-eye target records and graph field edits for the main geometry passes."""

import argparse
import hashlib
import json
import struct
import zlib
from pathlib import Path

from audit_render_bindings import DEFAULT_INPUT, hex_id, read_object_records


GRAPH_ID = "0x8698a511"
GRAPH_SHA256 = "0771bea7f7c9c093bc4dd49fa77c9711d80d972dd3ffbd2ee21e6ebad5eb64a7"
DATABASE = "referenced-object-db/system/0x93fb3280.kidsobjdb"
DATABASE_SHA256 = "ffdd97db1fcfc444e28337debc4422e8ec07114390fc5cb00e6826928a067d59"
FIRST, LAST = 35, 53
NATIVE_OUTER_DEPTH_CLOSE = 99
MESHLET_LOD = 14
MESHLET_PREP = 34
MESHLET_HISTORY = 317
TARGET_CLASSES = {"0x72233e17": "Plane", "0xd8272294": "Array"}
SIZE_FIELDS = {0xB809B0DA: "width", 0xAFA78DC7: "height"}


def verified_bytes(path, digest):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"asset does not match build 21711288: {path}")
    return data


def field(node, name, width):
    matches = [item for item in node["fields"] if item.get("name") == name]
    if len(matches) != 1 or matches[0]["element_width"] != width:
        raise ValueError(f"{node['record_id']} has an unexpected {name} layout")
    value = bytes.fromhex(matches[0]["raw_hex"])
    if len(value) != matches[0]["count"] * width:
        raise ValueError(f"{node['record_id']} has a truncated {name} value")
    return [int.from_bytes(value[i:i + width], "little") for i in range(0, len(value), width)]


def collect_target_slots(nodes):
    slots = []
    for node in nodes:
        if node.get("class_name") != "BeginScene":
            continue
        flag, = field(node, "Flag", 1)
        count, = field(node, "ColorRenderTargetNum", 1)
        colors = field(node, "ColorRenderTargetObjectNameHash", 4)
        surfaces = field(node, "ColorRenderTargetSurfaceID", 4)
        depth, = field(node, "DepthRenderTargetObjectNameHash", 4)
        depth_surface, = field(node, "DepthRenderTargetSurfaceID", 4)
        if count > len(colors) or len(colors) != len(surfaces):
            raise ValueError(f"invalid color target count at node {node['index']}")
        # Factory 0x7D3973 clears the serialized color count unless bits
        # 0x02 or 0x08 are set. Node 43's serialized count 1 therefore binds
        # no color attachment. Depth uses a separate test at 0x7D3982.
        bindings = [("color", i, colors[i], surfaces[i]) for i in range(count if flag & 0x0A else 0)]
        if flag & 0x14 and depth:
            bindings.append(("depth", 0, depth, depth_surface))
        slots.extend({"node_index": node["index"], "attachment": attachment, "slot": slot,
                      "object_id": hex_id(key) if key else None, "surface": surface}
                     for attachment, slot, key, surface in bindings)
    return slots


def target_extent_offsets(record, type_widths):
    count, = struct.unpack_from("<I", record, 20)
    offset = 24 + 12 * count
    if offset > len(record):
        raise ValueError("truncated geometry object descriptors")
    result = {}
    for kind, elements, field_id in struct.iter_unpack("<3I", record[24:offset]):
        if kind >= len(type_widths) or not type_widths[kind]:
            raise ValueError(f"invalid geometry object field type {kind}")
        if field_id in SIZE_FIELDS:
            name = SIZE_FIELDS[field_id]
            if kind != 4 or elements != 1 or name in result:
                raise ValueError(f"unexpected geometry object {name} layout")
            result[name] = offset
        offset += type_widths[kind] * elements
    if offset != len(record) or set(result) != set(SIZE_FIELDS.values()):
        raise ValueError("geometry object fields do not match extent schema")
    return result


def plan(input_dir, schema_path, eye_size=None, *, full_geometry=False):
    schema = json.loads(schema_path.read_bytes())
    graph = schema["graphs"][GRAPH_ID]
    if schema["build"] != 21711288 or graph["sha256"] != GRAPH_SHA256:
        raise ValueError("expected the audited main render graph for build 21711288")
    source = verified_bytes(input_dir / "system/0x8698a511.kidsrender", GRAPH_SHA256)
    last = NATIVE_OUTER_DEPTH_CLOSE if full_geometry else LAST
    nodes = graph["nodes"][FIRST:last + 1]
    if (len(nodes) != last - FIRST + 1
            or any(node["index"] != index or "class_name" not in node
                   or any("name" not in item for item in node["fields"])
                   for index, node in enumerate(nodes, FIRST))
            or any(node.get("view_id", 0) != 0 for node in nodes)):
        raise ValueError("unexpected node schema or camera slot in the geometry interval")
    links = [(edge["from_node_index"], edge["to_node_index"]) for edge in graph["edges"]
             if FIRST <= edge["from_node_index"] <= last]
    if links != [(i, i + 1) for i in range(FIRST, last + 1)]:
        raise ValueError("geometry interval does not have the expected serialized order")
    if full_geometry:
        lod, setup, history = (graph["nodes"][i] for i in (MESHLET_LOD, MESHLET_PREP, MESHLET_HISTORY))
        if (lod.get("class_name") != "MeshletResolveLODPass" or lod["record_id"] != "0x084caadd"
                or field(lod, "MeshletResolveLODShaderObjectNameHash", 4) != [0x7ed01e3f]
                or setup.get("class_name") != "MeshletResolveLODPass" or setup["record_id"] != "0x3a516ba2"
                or history.get("class_name") != "MeshletGenerateHiZMap" or history["record_id"] != "0x917109cf"
                or field(history, "Flags", 4) != [0]
                or field(history, "SceneDepthTextureObjectNameHash", 4) != [0xe13ddb4f]):
            raise ValueError("unexpected meshlet setup or history output")
        # The original in-geometry HiZ pass is conditional on prior history.
        # The stock end-of-frame pass has no such condition and seeds its
        # selected view's history from that eye's final geometry depth.
        nodes = [lod, setup, *nodes, history]

    slots = collect_target_slots(nodes)
    target_ids = {slot["object_id"] for slot in slots if slot["object_id"]}
    db_path = input_dir / DATABASE
    data = verified_bytes(db_path, DATABASE_SHA256)
    entries = read_object_records(db_path, DATABASE, data)
    targets = {entry["object_id"]: entry for entry in entries if entry["object_id"] in target_ids}
    if targets.keys() != target_ids or len(targets) != 7:
        raise ValueError("missing geometry target definitions")

    # Prototype IDs are checked against the decoded asset set. The renderer's
    # live resource manager must also reject collisions before registration.
    seen = {entry["object_id"] for entry in entries}
    for item in schema["graphs"].values():
        seen.update(ref["key"] for ref in item["references"])
    target_records = {}
    for key, entry in sorted(targets.items()):
        new_key = hex_id(zlib.crc32(f"DWOriginsVR.right.geometry.{key}".encode("ascii")))
        if new_key in seen or new_key == "0x00000000":
            raise ValueError(f"right-eye ID collides with a known asset: {new_key}")
        seen.add(new_key)
        offset = entry["offset"]
        clone = bytearray(data[offset:offset + entry["bytes"]])
        struct.pack_into("<I", clone, 12, int(new_key, 16))
        extent_offsets = target_extent_offsets(clone, schema["type_widths"])
        if eye_size is not None:
            # Plane (0x852820) and Array (0x4E8C2E) preserve positive absolute
            # dimensions. A zero uses the window-sized renderer context.
            for name, size in zip(("width", "height"), eye_size):
                struct.pack_into("<i", clone, extent_offsets[name], size)
        target_records[key] = {
            "eye_object_id": new_key, "class": TARGET_CLASSES[entry["class_id"]],
            "source_offset": offset, "extent_offsets": extent_offsets, "record_hex": clone.hex(),
        }

    edits = []
    patched = bytearray(source)
    for node in nodes:
        for item in node["fields"]:
            for slot, key in enumerate(item.get("reference_values", [])):
                if item["reference_kind"] != "object" or key not in target_records:
                    continue
                offset = item["value_offset"] + 4 * slot
                if not node["offset"] <= offset <= node["offset"] + node["size"] - 4:
                    raise ValueError(f"field lies outside its node at {offset:#x}")
                if struct.unpack_from("<I", patched, offset)[0] != int(key, 16):
                    raise ValueError(f"resource field mismatch at {offset:#x}")
                new_key = target_records[key]["eye_object_id"]
                struct.pack_into("<I", patched, offset, int(new_key, 16))
                edits.append({"node_index": node["index"], "field": item["name"], "array_index": slot,
                              "file_offset": offset, "old": key, "new": new_key})
    for slot in slots:
        key = slot["object_id"]
        if key:
            slot["eye_object_id"] = target_records[key]["eye_object_id"]
    report = {
        "build": 21711288, "graph_id": GRAPH_ID, "graph_sha256": GRAPH_SHA256,
        "source_database": DATABASE, "source_database_sha256": DATABASE_SHA256,
        "node_interval": [FIRST, last], "eye_target_size": eye_size, "target_records": target_records,
        "field_edits": edits, "attachment_slots": slots,
        "patched_graph_sha256": hashlib.sha256(patched).hexdigest(),
        "ready_for_game": False,
        "remaining": [
            "Resolve the BeginScene context depth override and the BeginScene/EndScene state boundary.",
            "Register new objects and verify their allocation on the right-eye resource domain.",
            "Construct and cull the second view from the same submitted scene package.",
            "Set the viewport to the eye target size and resolve ViewSetting and view-specific meshlet LOD.",
            "Extend through lighting, postprocessing and independent output before OpenXR submission.",
        ],
    }
    if full_geometry:
        report["meshlet_nodes"] = [MESHLET_LOD, MESHLET_PREP, MESHLET_HISTORY]
    return report, graph, patched, data


def geometry_assets(report, graph, patched, database):
    """Emit the isolated interval and its object definitions for loader development."""
    root = graph["nodes"][0]
    if root["class_id"] != "0x00000000" or root["size"] != 36 or root["fields"]:
        raise ValueError("unexpected graph entry record")
    close = graph["nodes"][NATIVE_OUTER_DEPTH_CLOSE]
    if (close.get("class_name") != "EndScene" or close["record_id"] != "0xed355f90"
            or field(close, "WriteBackMask", 4) != [0x01000000]):
        raise ValueError("unexpected outer depth scope close")
    _, last = report["node_interval"]
    passes = graph["nodes"][FIRST:last + 1]
    if last == LAST:
        # The short prototype omits the rest of the original depth scope.
        passes = [*passes, close]
        report["prototype_scope_close"] = close["record_id"]
    else:
        passes = [graph["nodes"][MESHLET_LOD], graph["nodes"][MESHLET_PREP], *passes, graph["nodes"][MESHLET_HISTORY]]
    check_geometry_scopes(passes)
    selected = [root, *passes]
    fragment = bytearray(patched[:0x20])
    for index, node in enumerate(selected):
        offset = node["offset"]
        length = node["size"]
        record = bytearray(patched[offset:offset + length])
        if struct.unpack_from("<I", record, 28)[0] != 1:
            raise ValueError(f"expected one serialized successor at node {node['index']}")
        struct.pack_into("<I", record, 32, index + 1 if index + 1 < len(selected) else 0)
        fragment.extend(record)
        fragment.extend(bytes.fromhex(node["padding_hex"]))
    struct.pack_into("<I", fragment, 0x10, len(selected))
    struct.pack_into("<I", fragment, 0x1C, len(fragment))

    records = sorted(report["target_records"].values(), key=lambda entry: entry["eye_object_id"])
    object_file = bytearray(database[:0x1C])
    for entry in records:
        data = bytes.fromhex(entry["record_hex"])
        object_file.extend(data)
        object_file.extend(bytes(-len(data) % 4))
    struct.pack_into("<I", object_file, 0x10, len(records))
    struct.pack_into("<I", object_file, 0x18, len(object_file))
    read_object_records(Path("right-geometry-targets.kidsobjdb"), "right-geometry-targets", object_file)
    return {
        "right-geometry.kidsrender": fragment,
        "right-geometry-targets.kidsobjdb": object_file,
    }


def check_geometry_scopes(nodes):
    target_depth = 0
    skip_depths = []
    for node in nodes:
        name = node["class_name"]
        if name == "BeginScene":
            target_depth += 1
        elif name == "EndScene":
            target_depth -= 1
            if target_depth < 0:
                raise ValueError("geometry closes an inherited target")
        elif name == "BeginCheckSkip":
            skip_depths.append(target_depth)
        elif name == "EndCheckSkip":
            if not skip_depths or skip_depths.pop() != target_depth:
                raise ValueError("skipping a geometry block changes the target stack depth")
    if target_depth or skip_depths:
        raise ValueError("geometry leaves an open render scope")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input-dir", type=Path, default=DEFAULT_INPUT)
    parser.add_argument("--schema", type=Path, help="defaults to native-graph-schema.json in input directory")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--asset-directory", type=Path, help="new directory for standalone prototype assets")
    parser.add_argument("--eye-size", nargs=2, type=int, metavar=("WIDTH", "HEIGHT"),
                        help="write absolute target dimensions required by that OpenXR eye")
    parser.add_argument("--full-geometry", action="store_true",
                        help="include every stock geometry node through the original outer depth close")
    args = parser.parse_args()
    if args.eye_size is not None and not all(1 <= size <= 16384 for size in args.eye_size):
        parser.error("--eye-size dimensions must be between 1 and 16384")
    try:
        report, graph, patched, database = plan(
            args.input_dir, args.schema or args.input_dir / "native-graph-schema.json", args.eye_size,
            full_geometry=args.full_geometry)
        if args.output.exists():
            raise FileExistsError(args.output)
        if args.asset_directory:
            assets = geometry_assets(report, graph, patched, database)
            args.asset_directory.mkdir()
            for name, data in assets.items():
                (args.asset_directory / name).write_bytes(data)
            report["prototype_assets"] = {name: hashlib.sha256(data).hexdigest()
                                          for name, data in assets.items()}
        with args.output.open("x", encoding="utf-8") as stream:
            json.dump(report, stream, indent=2)
            stream.write("\n")
    except (KeyError, OSError, ValueError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")
    print(f"{len(report['target_records'])} target records, {len(report['field_edits'])} field edits")
    print(args.output)


if __name__ == "__main__":
    main()
