"""Recover graph edges, native node schemas and resource references for build 21711288.

Requires external Capstone 5.0.7 and Unicorn 2.1.4 Python bindings. Only the
descriptor's property enumerator is emulated, with bounded code and scratch memory.
The executable and unpacked assets are read as files.
"""

import argparse
import hashlib
import json
import re
import struct
from collections import Counter, defaultdict
from pathlib import Path

import capstone
import unicorn
from capstone import x86_const
from unicorn import x86_const as cpu

from audit_render_bindings import (
    DEFAULT_INPUT,
    hex_id,
    parse_graph_id,
    read_manifest,
    read_object_records,
)
from native_view_pe import PeImage


IMAGE_SHA256 = "5b8599854143ef7483b272dfa28f7cae616add6b2a8c31550c8a0c8eb1bd63d9"
REGISTRAR = 0x19051D0
TYPE_WIDTHS = 0x35005B0
SCHEMA_COMPOUND = 0xD72D4D3E
BASE_VTABLE = 0x3500D28
EXECUTE_SLOT = 8
RENDER_PROVIDER_SKIP_BEGIN = 0x33D62E0
RENDER_PROVIDER_SKIP_END = 0x33D63B4
CHECK_SKIP_JUMP_TABLE = 0x1CA0BB0
CHECK_SKIP_TYPE_COUNT = 34
REGISTRATION_TAIL = re.compile(
    rb"\x4c\x8d\x05(.{4})\xba(.{4})\x48\x8b\xcb"
    rb"(?:\x48\x8b\x5c\x24.)?\x48\x83\xc4[\x20\x40][\x5b\x5f]\xe9(.{4})", re.S
)
# The initializer can set another static field or zero EDX before storing RAX.
STATIC_POINTER_STORE = re.compile(
    rb"\x48\x8d\x05(.{4})(?:\x48\xc7\x05.{8}|\x33\xd2)?\x48\x89\x05(.{4})", re.S
)
PROPERTY_NAME = re.compile(r"[A-Za-z_][A-Za-z_0-9]*\Z")
GRAPH_HEADER = struct.Struct("<8s6I")
NODE_HEADER = struct.Struct("<8s6I")
PROPERTY = struct.Struct("<3I")
SCHEMA_PROPERTY = struct.Struct("<2I2Q")
DESCRIPTOR_SLOTS = {"schema": 0x10, "class_id_function": 0x20, "factory": 0x98, "release": 0xA0}


def in_section(image, rva, section):
    start, _, size, _ = image.sections[section]
    return start <= rva < start + size


def rva_bytes(image, rva, size):
    offset = image.offset(rva)
    return image.data[offset:offset + size]


def pointer(image, rva):
    return image.read(image.offset(rva), "Q") - image.base


def ascii_name(image, rva):
    if not in_section(image, rva, ".rdata"):
        raise ValueError(f"name pointer {rva:#x} is outside .rdata")
    raw = rva_bytes(image, rva, 256).partition(b"\0")
    if not raw[1]:
        raise ValueError(f"unterminated name at {rva:#x}")
    name = raw[0].decode("ascii")
    if not PROPERTY_NAME.fullmatch(name):
        raise ValueError(f"unexpected name at {rva:#x}: {name!r}")
    return name


def registration_index(image, class_ids):
    entries = defaultdict(list)
    text_rva, raw, size, _ = image.sections[".text"]
    for match in REGISTRATION_TAIL.finditer(image.data, raw, raw + size):
        class_id = struct.unpack("<I", match[2])[0]
        site = text_rva + match.start() - raw
        target = site + len(match[0]) + struct.unpack("<i", match[3])[0]
        if target != REGISTRAR or class_id not in class_ids:
            continue
        function = image.containing_function(site)
        if function is None:
            continue
        storage = site + 7 + struct.unpack("<i", match[1])[0]
        start, end = function
        writes = defaultdict(list)
        for init in STATIC_POINTER_STORE.finditer(rva_bytes(image, start, end - start)):
            load = start + init.start()
            source = load + 7 + struct.unpack("<i", init[1])[0]
            store_end = start + init.end()
            destination = store_end + struct.unpack("<i", init[2])[0]
            writes[destination].append((source, store_end - 7))
        if len(writes[storage]) != 1 or len(writes[storage + 0x10]) != 1:
            continue
        descriptor, descriptor_store = writes[storage][0]
        name_rva, name_store = writes[storage + 0x10][0]
        if not in_section(image, descriptor + 0xA7, ".rdata"):
            continue
        try:
            name = ascii_name(image, name_rva)
        except ValueError:
            continue
        slots = {label: pointer(image, descriptor + slot) for label, slot in DESCRIPTOR_SLOTS.items()}
        if any(not in_section(image, rva, ".text") for rva in slots.values()):
            continue
        identity = b"\xb8" + struct.pack("<I", class_id) + b"\xc3"
        if rva_bytes(image, slots["class_id_function"], len(identity)) != identity:
            continue
        entries[class_id].append({
            "class_name": name, "registration_rva": start, "registrar_argument_rva": site,
            "registration_storage_rva": storage, "descriptor_rva": descriptor,
            "descriptor_store_rva": descriptor_store, "name_rva": name_rva,
            "name_store_rva": name_store,
            **{f"{label}_rva": rva for label, rva in slots.items()},
        })
    return entries


class SchemaEnumerator:
    """Evaluate the native 24-byte property descriptor provider under its Win64 ABI."""

    MEMORY = 0x1000000
    OUTPUT = MEMORY + 0x1000
    STACK = MEMORY + 0x9000
    RETURN = MEMORY + 0xA000
    LIMIT = 512

    def __init__(self, image):
        self.image = image
        self.vm = unicorn.Uc(unicorn.UC_ARCH_X86, unicorn.UC_MODE_64)
        for section, permissions in ((".text", unicorn.UC_PROT_READ | unicorn.UC_PROT_EXEC),
                                     (".rdata", unicorn.UC_PROT_READ)):
            rva, raw, size, _ = image.sections[section]
            address = image.base + rva
            self.vm.mem_map(address, (size + 0xFFF) & ~0xFFF, permissions)
            self.vm.mem_write(address, image.data[raw:raw + size])
        self.vm.mem_map(self.MEMORY, 0xB000, unicorn.UC_PROT_READ | unicorn.UC_PROT_WRITE)
        self.vm.hook_add(unicorn.UC_HOOK_CODE, self.restrict_code)
        self.initial_regs = self.vm.context_save()

    def restrict_code(self, vm, address, size, bounds):
        if not self.code_start <= address < address + size <= self.code_end:
            vm.emu_stop()

    def enumerate(self, entry):
        start = entry["schema_rva"]
        function = self.image.containing_function(start)
        if function and function[0] == start:
            end = function[1]
        else:
            padding = rva_bytes(self.image, start, 0x2000).find(b"\xcc" * 4)
            if padding <= 0:
                raise ValueError(f"no bounded schema body at {start:#x}")
            end = start + padding
        vm = self.vm
        self.code_start = self.image.base + start
        self.code_end = self.image.base + end
        vm.context_restore(self.initial_regs)
        vm.mem_write(self.MEMORY, bytes(0xA000))
        vm.mem_write(self.MEMORY, struct.pack("<3Q", self.image.base + entry["descriptor_rva"],
                                               0, self.image.base + entry["name_rva"]))
        stack_pointer = self.STACK - 8
        vm.mem_write(stack_pointer, struct.pack("<Q", self.RETURN))
        for reg, value in ((cpu.UC_X86_REG_RSP, stack_pointer), (cpu.UC_X86_REG_RCX, self.MEMORY),
                           (cpu.UC_X86_REG_RDX, self.OUTPUT), (cpu.UC_X86_REG_R8, self.LIMIT)):
            vm.reg_write(reg, value)
        vm.emu_start(self.code_start, self.RETURN, count=40000)
        if vm.reg_read(cpu.UC_X86_REG_RIP) != self.RETURN or vm.reg_read(cpu.UC_X86_REG_RSP) != self.STACK:
            raise ValueError("schema body did not return through its bounded call")
        count = vm.reg_read(cpu.UC_X86_REG_EAX)
        if count >= self.LIMIT:
            raise ValueError(f"schema field count {count} exceeds enumeration limit")
        data = vm.mem_read(self.OUTPUT, count * SCHEMA_PROPERTY.size)
        properties = []
        for type_word, field_id, name_va, _ in SCHEMA_PROPERTY.iter_unpack(data):
            name_rva = name_va - self.image.base
            properties.append({
                "property_id": hex_id(field_id), "name": ascii_name(self.image, name_rva),
                "name_rva": name_rva, "type": (type_word >> 24) & 0xF,
                "count": type_word & 0xFFFFFF, "type_word": hex_id(type_word),
            })
        return properties


class FactoryAudit:
    def __init__(self, image):
        self.image = image
        self.decoder = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
        self.decoder.detail = True

    def function(self, start):
        function = self.image.containing_function(start)
        if function and function[0] == start:
            end = function[1]
        else:
            padding = rva_bytes(self.image, start, 0x2000).find(b"\xcc" * 4)
            if padding <= 0:
                return []
            end = start + padding
        return list(self.decoder.disasm(rva_bytes(self.image, start, end - start), start))

    def assignments(self, instructions):
        # Record the RIP-relative address and the nearby object vptr write as evidence.
        image = self.image
        for index, instruction in enumerate(instructions):
            if instruction.id != x86_const.X86_INS_LEA:
                continue
            target, source = instruction.operands
            if source.type != x86_const.X86_OP_MEM or source.mem.base != x86_const.X86_REG_RIP:
                continue
            table = instruction.address + instruction.size + source.mem.disp
            if (not in_section(image, table + 23, ".rdata") or table % 8
                    or any(not in_section(image, pointer(image, table + slot), ".text")
                           for slot in (0, 8, 16))):
                continue
            for store in instructions[index + 1:index + 9]:
                if store.group(capstone.CS_GRP_JUMP) or store.group(capstone.CS_GRP_CALL):
                    break
                if store.id == x86_const.X86_INS_MOV:
                    dst, src = store.operands
                    if (dst.type == x86_const.X86_OP_MEM and dst.size == 8 and dst.mem.base
                            and not dst.mem.index and not dst.mem.disp
                            and dst.mem.base not in (x86_const.X86_REG_RSP, x86_const.X86_REG_RIP)
                            and src.type == x86_const.X86_OP_REG and src.reg == target.reg):
                        yield {"vtable_rva": table, "execute_slot_rva": pointer(image, table + EXECUTE_SLOT),
                               "load_rva": instruction.address, "store_rva": store.address,
                               "object_register": store.reg_name(dst.mem.base)}
                        break
                if target.reg in store.regs_access()[1]:
                    break

    def inspect(self, factory):
        body = self.function(factory)
        writes = list(self.assignments(body))
        direct = [entry for entry in writes if entry["vtable_rva"] != BASE_VTABLE]
        tables = {entry["vtable_rva"] for entry in direct}
        # A unique derived vptr replacing a base vptr on the same register is the
        # supported inline-construction pattern. Other writes remain evidence only.
        if len(tables) == 1:
            for derived in direct:
                for base in writes:
                    if (base["vtable_rva"] == BASE_VTABLE
                            and base["object_register"] == derived["object_register"]
                            and base["store_rva"] < derived["store_rva"]):
                        return {"status": "inline_vptr", "base_assignment": base, "candidates": direct}
        # Check one explicit constructor call depth. A helper can write unrelated
        # objects, so this route is recorded for review without confirming ownership.
        for call in body:
            if call.id != x86_const.X86_INS_CALL or call.operands[0].type != x86_const.X86_OP_IMM:
                continue
            callee = call.operands[0].imm
            if not in_section(self.image, callee, ".text"):
                continue
            for write in self.assignments(self.function(callee)):
                if write["vtable_rva"] != BASE_VTABLE:
                    direct.append({**write, "constructor_candidate_rva": callee, "call_rva": call.address})
        return {"status": "needs_review" if direct else "unresolved", "candidates": direct}


def unpack_graph(data, asset, widths):
    def require(condition, message):
        if not condition:
            raise ValueError(f"{asset}: {message}")

    require(len(data) >= GRAPH_HEADER.size, "truncated graph header")
    magic, header_size, version, count, graph_tag, flags, total = GRAPH_HEADER.unpack_from(data)
    expected_magic = b"_RGK0000" if asset.endswith(".kidsrender") else b"_TGK0000"
    require(magic == expected_magic and version == 14 and header_size == GRAPH_HEADER.size
            and total == len(data), "unsupported graph header")
    require(0 < count <= (total - header_size) // NODE_HEADER.size, "invalid node count")
    offset = header_size
    nodes = []
    edges = []
    for index in range(count):
        require(offset + NODE_HEADER.size <= total, f"truncated node header at {offset:#x}")
        magic, size, record_id, class_id, node_flags, property_count, link_count = NODE_HEADER.unpack_from(data, offset)
        end = offset + size
        padded_end = (end + 3) & ~3
        links_offset = offset + NODE_HEADER.size
        properties_offset = links_offset + 4 * link_count
        cursor = properties_offset + PROPERTY.size * property_count
        require(magic == b"INGK0000" and cursor <= end and padded_end <= total,
                f"invalid node bounds at {offset:#x}")
        links = list(struct.unpack_from(f"<{link_count}I", data, links_offset))
        require(all(target < count for target in links), f"invalid edge target at {offset:#x}")
        edges.extend({"from_node_index": index, "to_node_index": target or None, "edge_index": slot,
                      "file_offset": links_offset + slot * 4} for slot, target in enumerate(links))
        fields = []
        for property_index in range(property_count):
            header_offset = properties_offset + PROPERTY.size * property_index
            type_id, value_count, property_id = PROPERTY.unpack_from(data, header_offset)
            require(type_id < len(widths) and widths[type_id] > 0,
                    f"unknown property type {type_id} at {header_offset:#x}")
            width = widths[type_id]
            value_end = cursor + width * value_count
            require(value_end <= end, f"invalid property value bounds at {cursor:#x}")
            fields.append({"property_id": hex_id(property_id), "type": type_id, "count": value_count,
                           "element_width": width, "header_offset": header_offset,
                           "value_offset": cursor, "raw_hex": data[cursor:value_end].hex()})
            cursor = value_end
        require(cursor == end, f"unaccounted bytes in node {index} at {cursor:#x}")
        nodes.append({"index": index, "record_id": hex_id(record_id), "class_id": hex_id(class_id),
                      "offset": offset, "size": size, "flags": hex_id(node_flags),
                      "padding_hex": data[end:padded_end].hex(), "fields": fields})
        offset = padded_end
    require(offset == total, f"trailing graph bytes after {offset:#x}")
    return {"asset": asset, "format": expected_magic.decode("ascii"), "graph_tag": hex_id(graph_tag),
            "flags": hex_id(flags), "nodes": nodes, "edges": edges}


def reference_kind(name):
    if name.startswith("RenderGraphFile") and name.endswith("ResourceHash"):
        return "render_graph"
    if name.endswith(("ObjectNameHash", "ObjectNameHashArray", "ObjectHeaderNameHash", "ObjectHash")):
        return "object"
    if name.endswith("ResourceHash"):
        return "other_resource"
    return None


def annotate_graph(graph, schemas, graph_manifest, object_lookup, provider_skip_ids):
    unknown = Counter()
    resources = defaultdict(list)
    known_count = 0
    filtered_count = 0
    for node in graph["nodes"]:
        schema = schemas.get(node["class_id"], {})
        if schema.get("binding"):
            node["class_name"] = schema["binding"]["class_name"]
        if node["record_id"] in provider_skip_ids:
            node["skipped_by_render_provider"] = True
            filtered_count += 1
        properties = {(p["property_id"], p["type"], p["count"]): p["name"]
                      for p in schema.get("properties", [])}
        for field in node["fields"]:
            key = field["property_id"], field["type"], field["count"]
            name = properties.get(key)
            # An argument array's schema count is zero. Its factory matches
            # the ID and type (e.g. 0x82B8CF–0x82B8E5), then reads the count
            # from the serialized property. Fixed-size properties stay exact.
            if name is None and field["count"] > 0:
                name = properties.get((*key[:2], 0))
            if name is None:
                unknown[(node["class_id"], *key)] += 1
                continue
            known_count += 1
            field["name"] = name
            if name == "ViewID" and field["element_width"] == 1 and field["count"] == 1:
                node["view_id"] = int(field["raw_hex"], 16)
            kind = reference_kind(name)
            if kind is None or field["element_width"] != 4:
                continue
            values = [hex_id(value) for value, in struct.iter_unpack("<I", bytes.fromhex(field["raw_hex"]))]
            field["reference_kind"] = kind
            field["reference_values"] = values
            for slot, value in enumerate(values):
                if value != "0x00000000":
                    resources[kind, value].append({"node_index": node["index"], "field": name,
                                                   "array_index": slot,
                                                   "file_offset": field["value_offset"] + slot * 4})
    references = []
    for (kind, key), uses in sorted(resources.items()):
        entry = {"kind": kind, "key": key, "uses": uses}
        if kind == "render_graph" and key in graph_manifest:
            entry["manifest_asset"] = graph_manifest[key]["asset"]
        if kind == "object":
            entry["database_candidates"] = object_lookup.get(key, [])
        references.append(entry)
    graph["references"] = references
    graph["counts"] = {
        "nodes": len(graph["nodes"]), "links": len(graph["edges"]),
        "nodes_skipped_by_render_provider": filtered_count,
        "edges": sum(edge["to_node_index"] is not None for edge in graph["edges"]),
        "properties": known_count + unknown.total(), "named_properties": known_count,
        "unresolved_property_occurrences": unknown.total(),
        "reference_uses": sum(len(uses) for uses in resources.values()),
        "unique_references": len(references),
        "object_keys_without_local_definition": sum(entry["kind"] == "object" and not entry["database_candidates"]
                                                    for entry in references),
    }
    return unknown


def annotate_render_scopes(graph, skip_targets):
    """Recover the stock skip and attachment stacks in a render chain."""
    chain = [edge["to_node_index"] for edge in graph["edges"]]
    expected_chain = [*range(1, len(graph["nodes"])), None]
    if chain != expected_chain:
        raise ValueError(f"{graph['asset']} has a non-linear render chain")

    skip_scopes = []
    skip_stack = []
    attachment_scopes = []
    attachment_stack = []
    for node in graph["nodes"]:
        if node.get("skipped_by_render_provider"):
            continue
        index = node["index"]
        class_name = node.get("class_name")
        if class_name == "EndCheckSkip":
            if not skip_stack:
                raise ValueError(f"{graph['asset']} closes an absent skip scope at {index}")
            skip_stack.pop()["end_node_index"] = index
        if class_name == "EndScene":
            if not attachment_stack:
                raise ValueError(f"{graph['asset']} closes an absent attachment scope at {index}")
            scope = attachment_stack.pop()
            if scope["skip_scope_indices"] != [entry["begin_node_index"] for entry in skip_stack]:
                raise ValueError(f"{graph['asset']} changes guards at attachment scope end {index}")
            scope["end_node_index"] = index
        if skip_stack:
            node["enclosing_skip_scopes"] = [scope["begin_node_index"] for scope in skip_stack]
        if attachment_stack:
            node["enclosing_attachment_scopes"] = [scope["begin_node_index"] for scope in attachment_stack]
        if class_name == "BeginCheckSkip":
            field = next(field for field in node["fields"] if field.get("name") == "CheckSkipType")
            check_type = int(field["raw_hex"], 16) & 0x7F
            scope = {"begin_node_index": index, "check_type": check_type,
                     "predicate_rva": skip_targets.get(check_type)}
            skip_scopes.append(scope)
            skip_stack.append(scope)
        if class_name == "BeginScene":
            scope = describe_attachment_scope(node)
            attachment_scopes.append(scope)
            attachment_stack.append(scope)
    if skip_stack or attachment_stack:
        raise ValueError(f"{graph['asset']} has unclosed render scopes")
    graph["render_skip_scopes"] = skip_scopes
    graph["render_attachment_scopes"] = attachment_scopes


def describe_attachment_scope(node):
    fields = {field["name"]: field for field in node["fields"]}
    flag = int(fields["Flag"]["raw_hex"], 16)
    color_count = int(fields["ColorRenderTargetNum"]["raw_hex"], 16)
    color_keys = fields["ColorRenderTargetObjectNameHash"]["reference_values"]
    color_surfaces = tuple(value for value, in struct.iter_unpack(
        "<I", bytes.fromhex(fields["ColorRenderTargetSurfaceID"]["raw_hex"])))
    depth_key, = fields["DepthRenderTargetObjectNameHash"]["reference_values"]
    depth_surface, = struct.unpack("<I", bytes.fromhex(fields["DepthRenderTargetSurfaceID"]["raw_hex"]))
    # The factory at 0x7D3973/0x7D3982 chooses the authored attachments.
    active_color_count = color_count if flag & 0x0A else 0
    if active_color_count > min(len(color_keys), len(color_surfaces)):
        raise ValueError(f"too many color attachments at node {node['index']}")
    return {
        "begin_node_index": node["index"], "flag": flag,
        "skip_scope_indices": node.get("enclosing_skip_scopes", []),
        "authored_color_count": color_count,
        "colors": [{"key": key, "surface_id": surface}
                   for key, surface in zip(color_keys[:active_color_count], color_surfaces)],
        "depth": {"key": depth_key, "surface_id": depth_surface} if flag & 0x14 else None,
    }


def object_index(roots):
    index = defaultdict(list)
    for root in dict.fromkeys(path.resolve() for path in roots):
        for path in sorted(root.rglob("*.kidsobjdb")):
            asset = f"{root.name}/{path.relative_to(root).as_posix()}"
            for record in read_object_records(path, asset, path.read_bytes()):
                if record["object_id"] != "unknown":
                    index[record["object_id"]].append({key: record[key] for key in
                                                       ("database", "offset", "bytes", "class_id", "class_name")})
    return index


def audit(args):
    image = PeImage(args.image)
    digest = hashlib.sha256(image.data).hexdigest()
    if digest != IMAGE_SHA256:
        raise ValueError(f"unsupported executable SHA-256 {digest}")
    manifest_bytes = (args.input_dir / "manifest.json").read_bytes()
    manifest = read_manifest(args.input_dir, manifest_bytes)
    for entry in json.loads(manifest_bytes.decode("utf-8-sig")):
        if entry["type"] == "kidstask":
            task = json.dumps([{**entry, "type": "kidsrender"}]).encode()
            manifest.update(read_manifest(args.input_dir, task))

    widths = [image.read(image.offset(TYPE_WIDTHS + slot * 8), "Q") for slot in range(15)]
    # The RenderGraph provider compares raw record IDs at 0x918A30 before
    # instantiating a node. The task graph uses a different provider.
    provider_skip_ids = {
        hex_id(record_id)
        for record_id, in struct.iter_unpack(
            "<I", rva_bytes(image, RENDER_PROVIDER_SKIP_BEGIN,
                            RENDER_PROVIDER_SKIP_END - RENDER_PROVIDER_SKIP_BEGIN))
    }
    skip_targets = {
        check_type: rva
        for check_type, (rva,) in enumerate(
            struct.iter_unpack("<I", rva_bytes(image, CHECK_SKIP_JUMP_TABLE,
                                               CHECK_SKIP_TYPE_COUNT * 4)), 1)
    }
    graphs = {}
    for graph_id in sorted(set(args.graph or manifest)):
        entry = manifest[graph_id]
        if entry["status"] != "match":
            raise ValueError(f"{graph_id} failed manifest verification ({entry['status']})")
        graph = unpack_graph((args.input_dir / entry["asset"]).read_bytes(), entry["asset"], widths)
        graph["sha256"] = entry["actual_sha256"]
        graphs[graph_id] = graph

    counts = Counter(int(node["class_id"], 16) for graph in graphs.values() for node in graph["nodes"])
    ids = set(counts) | {SCHEMA_COMPOUND}
    registrations = registration_index(image, ids - {0})
    enumerator = SchemaEnumerator(image)
    factory = FactoryAudit(image)
    schemas = {}
    object_roots = [args.input_dir, *args.object_dir]
    if args.input_dir == DEFAULT_INPUT:
        object_roots.append(args.input_dir.with_name("native-view-dependencies-21711288"))
    objects = object_index(object_roots)
    for class_id in sorted(ids):
        row = {"node_count": counts[class_id]}
        schemas[hex_id(class_id)] = row
        if class_id == 0:
            row["status"] = "entry_record"
            continue
        candidates = registrations[class_id]
        if len(candidates) != 1:
            row.update(status="registration_unresolved", registration_candidates=candidates)
            continue
        row["binding"] = candidates[0]
        row["runtime"] = factory.inspect(row["binding"]["factory_rva"])
        try:
            row["properties"] = enumerator.enumerate(row["binding"])
            row["status"] = "resolved"
        except (unicorn.UcError, ValueError) as error:
            row.update(status="schema_unresolved", schema_error=str(error))

    unknown = Counter()
    for graph in graphs.values():
        is_render_graph = Path(graph["asset"]).suffix == ".kidsrender"
        skip_ids = provider_skip_ids if is_render_graph else set()
        unknown.update(annotate_graph(graph, schemas, manifest, objects, skip_ids))
        if is_render_graph:
            annotate_render_scopes(graph, skip_targets)
    matched_skip_ids = {
        node["record_id"]
        for graph in graphs.values()
        for node in graph["nodes"]
        if node.get("skipped_by_render_provider")
    }
    return {
        "build": 21711288, "image_sha256": digest, "image_base": image.base,
        "manifest_sha256": hashlib.sha256(manifest_bytes).hexdigest(),
        "analysis_versions": {"capstone": capstone.__version__, "unicorn": unicorn.__version__},
        "evidence_scope": {
            "edges": "Serialized successor indices, with target zero marked as terminal.",
            "properties": "Names require matching class, property ID, element type and count. Native variable-count schemas use zero for the declared count.",
            "references": "Reference fields are assigned by native schema name. Database matches are candidates for engine lookup.",
            "runtime": "Factory vptr assignments and corresponding virtual slots are static evidence.",
            "render_provider": "A filtered record is skipped before instantiation. Remaining records may still be skipped during traversal.",
            "render_skip_scopes": "After provider filtering, stock BeginCheckSkip and EndCheckSkip bracket a skip-bit scope in the linear render chain.",
            "render_attachment_scopes": "Stock BeginScene/EndScene scopes and authored attachments after factory flag checks. Runtime depth overrides, inherited targets and in-node bindings are resolved by the game.",
        },
        "type_widths": widths, "type_width_table_rva": TYPE_WIDTHS,
        "registrar_rva": REGISTRAR, "descriptor_slots": DESCRIPTOR_SLOTS,
        "runtime_execute_slot": EXECUTE_SLOT,
        "check_skip_jump_table_rva": CHECK_SKIP_JUMP_TABLE,
        "render_provider_filter": {
            "compare_rva": 0x918A30,
            "skip_rva": 0x918AA5,
            "table_start_rva": RENDER_PROVIDER_SKIP_BEGIN,
            "table_end_rva_exclusive": RENDER_PROVIDER_SKIP_END,
            "record_ids": sorted(provider_skip_ids),
            "unmatched_in_selected_graphs": sorted(provider_skip_ids - matched_skip_ids),
        },
        "coverage": {
            "graphs": len(graphs), "observed_classes_including_entry": len(counts),
            "observed_classes_with_binding": sum(bool(row.get("binding")) for row in schemas.values()
                                                 if row["node_count"]),
            "observed_classes_with_schema": sum(row["status"] == "resolved" for row in schemas.values()
                                                if row["node_count"]),
            "observed_classes_with_inline_vptr": sum(row.get("runtime", {}).get("status") == "inline_vptr"
                                                     for row in schemas.values() if row["node_count"]),
            **{key: sum(graph["counts"][key] for graph in graphs.values())
               for key in next(iter(graphs.values()))["counts"]},
        },
        "unresolved_fields": [
            {"class_id": class_id, "property_id": property_id, "type": type_id,
             "count": count, "occurrences": occurrences}
            for (class_id, property_id, type_id, count), occurrences in sorted(unknown.items())
        ],
        "classes": schemas, "graphs": graphs,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path, help="original DWORIGINS.exe for build 21711288")
    parser.add_argument("--input-dir", type=Path, default=DEFAULT_INPUT, help="unpacked assets and manifest")
    parser.add_argument("--graph", action="append", type=parse_graph_id, help="limit to this asset ID, repeatable")
    parser.add_argument("--object-dir", action="append", default=[], type=Path, help="additional unpacked object databases")
    parser.add_argument("--output", type=Path, help="default: native-graph-schema.json in input directory")
    args = parser.parse_args()
    output = args.output or args.input_dir / "native-graph-schema.json"
    try:
        report = audit(args)
        output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8", newline="\n")
    except (KeyError, OSError, ValueError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")
    print(json.dumps(report["coverage"], sort_keys=True))
    print(output)


if __name__ == "__main__":
    main()
