"""Inventory decoded view bindings in unpacked DWOriginsVR render assets."""

import argparse
import csv
import hashlib
import io
import json
import struct
from collections import Counter, defaultdict
from pathlib import Path, PureWindowsPath


DEFAULT_INPUT = Path(__file__).resolve().parents[1] / "build/unpacked/render-assets-21711288"
DEFAULT_GRAPHS = ("0x102dd706", "0x8698a511")
DECODED_CLASSES = ("ViewSetting", "View", "BeginScene")
REFERENCE_OBJECTS = {
    "0xe1b6a687": "View object",
    "0x064b746b": "Scene color",
    "0x087260e1": "HDR scene color",
    "0x104d2a22": "Flexible depth",
    "0x62590470": "Motion vectors",
    "0x2fbbc100": "Previous depth",
}
# Class names independently identified in docs/katana-camera.md.
OBJECT_CLASSES = {
    "0x97af26fd": "View",
    "0x72233e17": "Plane",
    "0x1aa4ed73": "FlexibleDepth",
}
DOK_HEADER = struct.Struct("<8s5I")
DOK_RECORD = struct.Struct("<8sI")
DOK_OBJECT = struct.Struct("<3I")


def hex_id(value):
    return f"0x{value:08x}"


def parse_graph_id(value):
    try:
        number = int(value, 16)
        if 0 <= number <= 0xFFFFFFFF:
            return hex_id(number)
    except ValueError:
        pass
    raise argparse.ArgumentTypeError(f"invalid 32-bit graph ID {value!r}")


def relative_asset(value):
    path = PureWindowsPath(value)
    if path.anchor or ".." in path.parts:
        raise ValueError(f"expected a relative asset path, got {value!r}")
    return path.as_posix()


def csv_rows(data):
    with io.StringIO(data.decode("utf-8-sig"), newline="") as stream:
        yield from csv.DictReader(stream)


def read_manifest(input_dir, manifest_data):
    graphs = {}
    for entry in json.loads(manifest_data.decode("utf-8-sig")):
        if entry["type"] != "kidsrender":
            continue
        graph_id = hex_id(int(entry["assetId"], 16))
        if graph_id in graphs:
            raise ValueError(f"duplicate graph ID in manifest {graph_id}")
        asset = relative_asset(entry["file"])
        path = input_dir / asset
        data = path.read_bytes() if path.is_file() else None
        actual_hash = hashlib.sha256(data).hexdigest() if data is not None else None
        actual_size = len(data) if data is not None else None
        matches = actual_hash == entry["sha256"].lower() and actual_size == entry["size"]
        graphs[graph_id] = {
            "asset": asset,
            "index": entry["index"],
            "pack": entry["pack"],
            "pack_offset": entry["offset"],
            "expected_bytes": entry["size"],
            "actual_bytes": actual_size,
            "expected_sha256": entry["sha256"],
            "actual_sha256": actual_hash,
            "status": "match" if matches else "missing" if data is None else "mismatch",
        }
    return graphs


def load_graph_nodes(inputs, assets):
    nodes_by_asset = {asset: {} for asset in assets}
    for row in csv_rows(inputs["graph-nodes.csv"]):
        asset = relative_asset(row["asset"])
        if asset not in nodes_by_asset:
            continue
        nodes = nodes_by_asset[asset]
        index = int(row["index"])
        if index in nodes:
            raise ValueError(f"duplicate node index {index} in {asset}")
        nodes[index] = {
            "index": index,
            "node_id": hex_id(int(row["record_id"], 16)),
            "class_id": hex_id(int(row["class_id"], 16)),
            "class_name": row["class_name"] or "unknown",
            "offset": int(row["offset"], 16),
            "bytes": int(row["bytes"]),
        }

    for row in csv_rows(inputs["view-resources.csv"]):
        asset = relative_asset(row["asset"])
        if asset not in nodes_by_asset:
            continue
        index = int(row["index"])
        node = nodes_by_asset[asset].get(index)
        if node is None or node["node_id"] != hex_id(int(row["node_id"], 16)):
            raise ValueError(f"attribute row disagrees with node index or ID at {asset}[{index}]")
        if node["class_name"] != row["class_name"] or row["class_name"] not in DECODED_CLASSES:
            raise ValueError(f"unexpected attribute class {row['class_name']} at {asset}[{index}]")
        field = row["field"]
        fields = node.setdefault("fields", {})
        if field in fields:
            raise ValueError(f"duplicate field {field} at {asset}[{index}]")
        if field.endswith("ObjectNameHash"):
            fields[field] = [hex_id(int(value, 16)) for value in row["values"].split()]
        else:
            fields[field] = [int(value, 16 if value.lower().startswith("0x") else 10)
                             for value in row["values"].split()]
    return nodes_by_asset


def read_object_records(path, asset, data):
    if len(data) < DOK_HEADER.size:
        raise ValueError(f"short DOK header in {path}")
    magic, offset, _, record_count, _, file_size = DOK_HEADER.unpack_from(data)
    if magic != b"_DOK0000" or offset != DOK_HEADER.size or file_size != len(data):
        raise ValueError(f"invalid DOK header in {path}")

    records = []
    for index in range(record_count):
        if offset + DOK_RECORD.size > len(data):
            raise ValueError(f"short DOK record header in {path} at {offset:#x}")
        magic, size = DOK_RECORD.unpack_from(data, offset)
        end = offset + size
        padded_end = (end + 3) & ~3
        if size < DOK_RECORD.size or padded_end > len(data):
            raise ValueError(f"invalid DOK record size in {path} at {offset:#x}")
        record = {"database": asset, "index": index, "offset": offset, "bytes": size}
        if magic == b"IDOK0000" and size >= DOK_RECORD.size + DOK_OBJECT.size:
            object_id, raw_class_id, _ = DOK_OBJECT.unpack_from(data, offset + DOK_RECORD.size)
            class_id = hex_id(raw_class_id)
            record.update(object_id=hex_id(object_id), class_id=class_id,
                          class_name=OBJECT_CLASSES.get(class_id, "unknown"))
        elif magic == b"RDOK0000":
            record.update(object_id="unknown", class_id="unknown", class_name="unknown")
        else:
            raise ValueError(f"unsupported DOK record {magic!r} in {path} at {offset:#x}")
        record.update(record_type=magic.decode("ascii"), payload_fields="unknown")
        records.append(record)
        offset = padded_end

    if offset != len(data):
        raise ValueError(f"DOK records cover {offset} of {len(data)} bytes in {path}")
    return records


def load_object_databases(input_dir):
    databases = []
    records_by_key = defaultdict(list)
    for path in sorted(input_dir.rglob("*.kidsobjdb")):
        asset = path.relative_to(input_dir).as_posix()
        data = path.read_bytes()
        records = read_object_records(path, asset, data)
        undecoded = []
        for record in records:
            if record["object_id"] == "unknown":
                undecoded.append(record)
            else:
                records_by_key[record["object_id"]].append(record)
        databases.append({
            "file": asset,
            "bytes": len(data),
            "sha256": hashlib.sha256(data).hexdigest(),
            "record_count": len(records),
            "undecoded_records": undecoded,
        })
    return databases, records_by_key


def summarize_graph(nodes, records_by_key):
    view_ids = {class_name: Counter() for class_name in DECODED_CLASSES}
    uses_by_key = defaultdict(list)
    decoded_nodes = []
    for _, node in sorted(nodes.items()):
        class_name = node["class_name"]
        if class_name not in DECODED_CLASSES:
            continue
        fields = node.get("fields", {})
        view_id_values = fields.get("ViewID", [])
        view_id = view_id_values[0] if len(view_id_values) == 1 else "unknown"
        view_ids[class_name][str(view_id)] += 1
        decoded_nodes.append({**node, "fields": fields})
        for field, values in fields.items():
            if not field.endswith("ObjectNameHash"):
                continue
            for array_index, key in enumerate(values):
                if key != "0x00000000":
                    uses_by_key[key].append({
                        "node_index": node["index"],
                        "node_id": node["node_id"],
                        "class_name": class_name,
                        "view_id": view_id,
                        "field": field,
                        "array_index": array_index,
                    })

    objects = {}
    for key, uses in sorted(uses_by_key.items()):
        matches = records_by_key.get(key, [])
        objects[key] = {"uses": uses, "database_candidates": matches}
    unresolved = [key for key, obj in objects.items() if not obj["database_candidates"]]
    extra_keys = sorted(objects.keys() - REFERENCE_OBJECTS.keys())
    return {
        "node_count": len(nodes),
        "decoded_class_node_count": len(decoded_nodes),
        "nodes_with_decoded_fields": sum(bool(node["fields"]) for node in decoded_nodes),
        "view_id_distribution_by_class": {name: dict(sorted(counts.items()))
                                          for name, counts in view_ids.items()},
        "unique_object_key_count": len(objects),
        "objects": objects,
        "unresolved_object_keys": unresolved,
        "reference_object_keys_present": sorted(REFERENCE_OBJECTS.keys() & objects.keys()),
        "reference_object_keys_absent": sorted(REFERENCE_OBJECTS.keys() - objects.keys()),
        "object_keys_beyond_reference_set": extra_keys,
        "nodes": decoded_nodes,
    }


def audit(input_dir, graph_ids):
    input_names = ("manifest.json", "graph-nodes.csv", "view-resources.csv")
    inputs = {name: (input_dir / name).read_bytes() for name in input_names}
    graphs = read_manifest(input_dir, inputs["manifest.json"])
    for graph_id in graph_ids:
        if graph_id not in graphs:
            raise ValueError(f"graph ID {graph_id} is absent from manifest.json")
        if graphs[graph_id]["status"] != "match":
            raise ValueError(f"selected graph {graph_id} does not match manifest.json")
    nodes_by_asset = load_graph_nodes(inputs, (graphs[key]["asset"] for key in graph_ids))
    databases, records_by_key = load_object_databases(input_dir)
    selected = {}
    for graph_id in graph_ids:
        asset = graphs[graph_id]["asset"]
        nodes = nodes_by_asset[asset]
        if not nodes:
            raise ValueError(f"selected graph {asset} has no rows in graph-nodes.csv")
        selected[graph_id] = {"asset": asset, **summarize_graph(nodes, records_by_key)}
    return {
        "scope": {
            "decoded_node_classes": DECODED_CLASSES,
            "limitations": [
                "Inventory uses the existing decoded CSV fields from three node classes. "
                "The full graph resource dependency closure remains unknown.",
                "Arrays keep their original order and zeros. No correspondence between "
                "ObjectNameHash and SurfaceID arrays has been inferred.",
                "Object matching uses IDs in IDOK headers from the unpacked databases. "
                "Runtime database choice, resource lifetimes, and resource sharing are unknown.",
                "Graph checks establish equality with the local manifest. CSV values and the "
                "manifest's archive provenance have not been independently re-extracted.",
            ],
        },
        "input_sha256": {name: hashlib.sha256(data).hexdigest() for name, data in inputs.items()},
        "manifest_graph_checks": dict(sorted(graphs.items())),
        "object_databases": databases,
        "reference_objects": REFERENCE_OBJECTS,
        "graphs": selected,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input-dir", type=Path, default=DEFAULT_INPUT,
                        help="directory containing the unpacked files and CSVs")
    parser.add_argument("--graph", action="append", type=parse_graph_id,
                        help="graph ID in hex, repeat for each graph (default: both candidates)")
    args = parser.parse_args()
    graph_ids = tuple(dict.fromkeys(args.graph or DEFAULT_GRAPHS))
    try:
        report = audit(args.input_dir, graph_ids)
        output = args.input_dir / "render-binding-audit.json"
        output.write_bytes((json.dumps(report, indent=2, ensure_ascii=False) + "\n").encode("utf-8"))
    except (KeyError, OSError, ValueError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")
    print(output)


if __name__ == "__main__":
    main()
