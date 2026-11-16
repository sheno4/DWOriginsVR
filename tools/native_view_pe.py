"""Read PE addresses and enumerate candidate code references without running the image."""

import argparse
import bisect
import struct
from pathlib import Path


class PeImage:
    def __init__(self, path):
        self.data = Path(path).read_bytes()
        headers = self.read(0x3C, "I")
        if self.data[headers:headers + 4] != b"PE\0\0":
            raise ValueError("missing PE signature")
        section_count = self.read(headers + 6, "H")
        optional_size = self.read(headers + 20, "H")
        optional = headers + 24
        if self.read(optional, "H") != 0x20B:
            raise ValueError("expected a PE32+ image")
        self.base = self.read(optional + 24, "Q")
        section_headers = optional + optional_size
        self.sections = {}
        for index in range(section_count):
            header = section_headers + index * 40
            name, virtual_size, rva, size, raw = struct.unpack_from("<8s4I", self.data, header)
            self.sections[name.rstrip(b"\0").decode()] = (rva, raw, size, virtual_size)
        directory, size = struct.unpack_from("<2I", self.data, optional + 112 + 3 * 8)
        start = self.offset(directory)
        self.functions = list(struct.iter_unpack("<3I", self.data[start:start + size]))
        self.function_starts = [entry[0] for entry in self.functions]

    def read(self, offset, format):
        return struct.unpack_from("<" + format, self.data, offset)[0]

    def offset(self, rva):
        for start, raw, count, _ in self.sections.values():
            if start <= rva < start + count:
                return raw + rva - start
        raise ValueError(f"RVA {rva:#x} is not backed by the file")

    def containing_function(self, rva):
        index = bisect.bisect_right(self.function_starts, rva) - 1
        if index >= 0:
            start, end, _ = self.functions[index]
            if start <= rva < end:
                return start, end
        return None

    def find_bytes(self, section, sequence):
        rva, raw, count, _ = self.sections[section]
        cursor = raw
        while (cursor := self.data.find(sequence, cursor, raw + count)) >= 0:
            yield rva + cursor - raw
            cursor += 1

    def call_references(self, target):
        for opcode in (b"\xe8", b"\xe9"):
            for rva in self.find_bytes(".text", opcode):
                displacement = self.read(self.offset(rva) + 1, "i")
                if rva + 5 + displacement == target:
                    yield rva

    def rip_references(self, target):
        # RIP-relative MOV/LEA patterns. An instruction disassembly confirms alignment.
        for opcode in (b"\x8b", b"\x8d", b"\x89"):
            for rva in self.find_bytes(".text", opcode):
                offset = self.offset(rva)
                if self.data[offset + 1] & 0xC7 == 5:
                    displacement = self.read(offset + 2, "i")
                    if rva + 6 + displacement == target:
                        prefix = self.data[offset - 1]
                        yield rva - int(0x40 <= prefix <= 0x4F)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("operation", choices=("call", "rip", "pointer", "hex", "vtable", "func", "descriptor"))
    parser.add_argument("values", nargs="+")
    parser.add_argument("--count", type=int, default=32)
    parser.add_argument("--section", default=".rdata")
    arguments = parser.parse_args()
    image = PeImage(arguments.image)
    for value in arguments.values:
        print(value)
        if arguments.operation == "hex":
            hits = image.find_bytes(arguments.section, bytes.fromhex(value))
        else:
            target = int(value, 16)
            if arguments.operation == "descriptor":
                # This layout is observed in this game's graph-node description
                # tables. The caller must supply the table found at registration;
                # adjacency to another function is not evidence of membership.
                for label, slot in (("schema", 0x10), ("class_id_function", 0x20),
                                    ("factory", 0x98), ("release", 0xA0)):
                    pointer = image.read(image.offset(target + slot), "Q")
                    rva = pointer - image.base
                    raw = image.data[image.offset(rva):image.offset(rva) + 6]
                    suffix = f" returns {struct.unpack_from('<I', raw, 1)[0]:08X}" \
                        if label == "class_id_function" and raw[0] == 0xB8 and raw[5] == 0xC3 else ""
                    print(f"  {label} +{slot:02X} -> {rva:08X}{suffix}")
                continue
            if arguments.operation == "vtable":
                for slot in range(arguments.count):
                    offset = slot * 8
                    pointer = image.read(image.offset(target + offset), "Q")
                    print(f"  {offset:03X}  {pointer - image.base:08X}" if pointer >= image.base
                          else f"  {offset:03X}  [{pointer:016X}]")
                continue
            if arguments.operation == "call":
                hits = image.call_references(target)
            elif arguments.operation == "rip":
                hits = image.rip_references(target)
            elif arguments.operation == "pointer":
                hits = image.find_bytes(arguments.section, struct.pack("<Q", target + image.base))
            else:
                hits = (target,)
        for hit in sorted(hits):
            function = image.containing_function(hit)
            annotation = f" in {function[0]:08X}-{function[1]:08X}" if function else ""
            print(f"  {hit:08X}{annotation}")


if __name__ == "__main__":
    main()
