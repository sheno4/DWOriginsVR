"""Extract only object databases defining requested IDs, using the pinned FData reader.

The external reader is a separate analysis dependency; no archive is modified.
"""

import argparse
from collections import defaultdict
import hashlib
import importlib.util
import json
from pathlib import Path
import struct


REPO = Path(__file__).resolve().parents[1]
HEADER = struct.Struct("<8s3Q4I")
OBJECT_DB_TYPE = 0x20A6A0BB


def index_entries(package_dir, name):
    data = (package_dir / f"{name}.rdb").read_bytes()
    rdx = (package_dir / f"{name}.rdx").read_bytes()
    if data[:8] != b"_DRK0000" or len(rdx) % 8:
        raise ValueError(f"invalid index {name}")
    archives = {index: archive for index, _, archive in struct.iter_unpack("<HHI", rdx)}
    offset, count = struct.unpack_from("<I", data, 8)[0], struct.unpack_from("<I", data, 16)[0]
    for _ in range(count):
        magic, size, footer_size, raw_size, _, asset_id, asset_type, _ = HEADER.unpack_from(data, offset)
        end = offset + size
        if magic != b"IDRK0000" or size < HEADER.size + footer_size or end > len(data):
            raise ValueError(f"invalid index record {name}:{offset:#x}")
        if asset_type == OBJECT_DB_TYPE:
            if footer_size != 13:
                yield {"index": name, "asset_id": asset_id, "skip": "unsupported locator"}
            else:
                tag, pack_offset, stored_size, archive_index, _ = struct.unpack_from("<HIIHB", data, end - 13)
                if tag != 0x401 or archive_index not in archives:
                    yield {"index": name, "asset_id": asset_id, "skip": "unsupported archive reference"}
                else:
                    yield {"index": name, "asset_id": asset_id, "pack": f"0x{archives[archive_index]:08x}.fdata",
                           "offset": pack_offset, "stored_size": stored_size, "raw_size": raw_size}
        offset = (end + 3) & ~3
    if offset != len(data):
        raise ValueError(f"index record coverage differs in {name}: {offset}/{len(data)}")


def definitions(data, wanted):
    if len(data) < 28 or data[:8] != b"_DOK0000":
        raise ValueError("invalid object database")
    offset, _, count, _, declared_size = struct.unpack_from("<5I", data, 8)
    if offset != 28 or declared_size != len(data):
        raise ValueError("invalid object database extent")
    found = []
    for _ in range(count):
        magic, size = struct.unpack_from("<8sI", data, offset)
        if size < 12 or offset + size > len(data) or magic not in (b"IDOK0000", b"RDOK0000"):
            raise ValueError(f"invalid object record at {offset:#x}")
        if magic == b"IDOK0000":
            if size < 24:
                raise ValueError("short object record")
            object_id, class_id, fields = struct.unpack_from("<III", data, offset + 12)
            if object_id in wanted:
                found.append({"object_id": f"0x{object_id:08x}", "class_id": f"0x{class_id:08x}",
                              "offset": offset, "bytes": size, "field_count": fields})
        offset = (offset + size + 3) & ~3
    if offset != len(data):
        raise ValueError("object records do not cover database")
    return found


def archive_for(entry, package_dir, additional_archives):
    candidates = [package_dir / entry["pack"], *additional_archives.get(entry["pack"], ())]
    for archive in candidates:
        if not archive.is_file():
            continue
        with archive.open("rb") as stream:
            stream.seek(entry["offset"])
            raw = stream.read(HEADER.size)
        if len(raw) != HEADER.size:
            continue
        header = HEADER.unpack(raw)
        if (header[0] == b"IDRK0000" and header[1] == entry["stored_size"]
                and header[3] == entry["raw_size"] and header[5] == entry["asset_id"]
                and header[6] == OBJECT_DB_TYPE):
            return archive, None
    reason = "archive header disagrees with index" if any(p.is_file() for p in candidates) else "archive absent"
    return None, reason


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--packages", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--object", action="append", required=True, type=lambda v: int(v, 16))
    parser.add_argument("--index", action="append", choices=("system", "root"))
    parser.add_argument("--archive-dir", action="append", default=[], type=Path,
                        help="additional installed FData directory, repeatable")
    parser.add_argument("--reader", type=Path,
                        default=REPO / "build/third-party/yumia_fdata_tools-9d8dc1f/yumia_mod_lib.py")
    args = parser.parse_args()
    wanted = set(args.object)
    if any(i < 0 or i > 0xFFFFFFFF for i in wanted):
        parser.error("object IDs must fit uint32")
    spec = importlib.util.spec_from_file_location("pinned_fdata_reader", args.reader)
    reader = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(reader)
    packages = args.packages.resolve()
    additional_archives = defaultdict(list)
    for directory in dict.fromkeys(path.resolve() for path in args.archive_dir):
        if not directory.is_dir():
            parser.error(f"archive directory does not exist: {directory}")
        for archive in sorted(directory.glob("*.fdata")):
            additional_archives[archive.name.lower()].append(archive)
    args.output.mkdir(parents=True, exist_ok=True)
    report = {"requested": [f"0x{i:08x}" for i in sorted(wanted)], "examined": 0,
              "reader_sha256": hashlib.sha256(args.reader.read_bytes()).hexdigest(),
              "matches": [], "skipped": [], "indices": args.index or ["system"]}
    for name in report["indices"]:
        for entry in index_entries(packages, name):
            if "skip" in entry:
                report["skipped"].append(entry)
                continue
            archive, reason = archive_for(entry, packages, additional_archives)
            if not archive:
                if reason != "archive absent":
                    raise ValueError(f"{reason}: {entry}")
                report["skipped"].append({**entry, "skip": reason})
                continue
            data, _, filename = reader.read_fdata_file(str(archive), entry["offset"])
            if len(data) != entry["raw_size"]:
                raise ValueError(f"decoded size differs: {entry}")
            if data[:8] != b"_DOK0000" and archive.parent != packages:
                report["skipped"].append({**entry, "archive_dir": str(archive.parent),
                                          "skip": "unsupported object archive payload", "magic_hex": data[:8].hex()})
                continue
            found = definitions(data, wanted)
            report["examined"] += 1
            if found:
                target = args.output / name / filename
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(data)
                report["matches"].append({**entry, "archive_dir": str(archive.parent),
                                          "file": target.relative_to(args.output).as_posix(),
                                          "sha256": hashlib.sha256(data).hexdigest(), "definitions": found})
    resolved = {int(item["object_id"], 16) for match in report["matches"] for item in match["definitions"]}
    report["unresolved"] = [f"0x{i:08x}" for i in sorted(wanted - resolved)]
    (args.output / "manifest.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"examined": report["examined"], "matches": report["matches"],
                      "skipped": len(report["skipped"]), "unresolved": report["unresolved"]}, indent=2))


if __name__ == "__main__":
    main()
