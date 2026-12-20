"""Static x64 build 21711288 audit. Never load the target image."""
import argparse
import hashlib
import re
import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from native_view_pe import PeImage


EXTRA = {
    'katana_stereo_ui': [('kSslDispatchRva', 'kSslDispatchBytes')],
    'katana_eye_output': [('kDrawFlush', 'drawFlush')],
    'katana_present_source': [('kPresentFunction', 'kEntryBytes'), ('kTargetRecord', 'kRecordBytes'),
                              ('kExecuteCall', 'kExecuteBytes', 'kExecuteQueueLoad'),
                              ('kPresentCall', 'kPresentBytes', 'kPresentCallSetup'),
                              ('kPostSignal', 'kPostSignalBytes')],
}


def sites():
    for path in sorted((Path(__file__).resolve().parents[1] / 'src').glob('*.cpp')):
        code = re.sub(r'//[^\n]*|/\*.*?\*/', '', path.read_text(encoding='utf-8'), flags=re.S)
        shared = (path.parent / 'katana_stereo_state.hpp').read_text(encoding='utf-8')
        values = {k: int(v, 16) for k, v in re.findall(r'(\w+)\s*=\s*(0x[\da-fA-F]+)\s*;', shared + code)}
        arrays = dict(re.findall(r'(?:uint8_t\s+|array<std::uint8_t,\s*\d+>\s+)(\w+)(?:\[\])?\s*\{([^{}]+)\}', code))
        hooks = re.findall(r'\b(?:Probe)?Site\{\s*(\w+),\s*(\w+),', code)
        if len(hooks) != len(re.findall(r'\b(?:Probe)?Site\{', code)):
            raise ValueError(f'unparsed hook in {path}')
        hooks.extend(EXTRA.get(path.stem, []))
        for addr, key, *prefix in hooks:
            rva = int(addr, 16) if addr.startswith('0x') else values[addr]
            raw = arrays[key].replace('kKatanaStereoRightSlot', '6')
            sig = bytes(int(x.strip(), 0) for x in raw.split(',') if x.strip())
            start = values[prefix[0]] if prefix else rva
            assert start <= rva < start + len(sig)
            yield rva, path.name, key, start, sig


def direct_branches(pe, targets, dumpbin, image_path):
    # Search every byte, including leaf functions outside .pdata. Only decode
    # candidate source windows to exclude immediates/data that resemble opcodes.
    start, raw, size, _ = pe.sections['.text']
    code = pe.data[raw:raw + size]
    candidates = {}
    for m in re.finditer(rb'(?=[\xe8\xe9]|\x0f[\x80-\x8f])', code):
        pos = m.start()
        end = pos + (6 if code[pos] == 15 else 5)
        dest = start + end + struct.unpack_from('<i', code, end - 4)[0]
        if dest in targets:
            candidates[start + pos] = dest
    for rva in targets:
        for pos in range(rva - start - 129, rva - start + 127):
            if (code[pos] in (0xeb, 0xe0, 0xe1, 0xe2, 0xe3) or 0x70 <= code[pos] <= 0x7f):
                if start + pos + 2 + struct.unpack_from('b', code, pos + 1)[0] == rva:
                    candidates[start + pos] = rva
    windows = {}
    for source, dest in candidates.items():
        func = pe.containing_function(source)
        if func:
            begin = func[0]
        else:
            pos = source - start
            pad = code.rfind(b'\xcc\xcc', max(0, pos - 4096), pos)
            begin = start + pad + 2 if pad >= 0 else source
        windows.setdefault(begin, []).append((source, dest))
    for begin, refs in windows.items():
        end = max(a for a, _ in refs) + 15
        out = subprocess.check_output([dumpbin, '/nologo', '/disasm:nobytes',
                                       f'/range:{pe.base + begin:#x},{pe.base + end:#x}', image_path])
        for a, b in re.findall(rb'(?im)^\s*([a-f0-9]{16}):\s*(?:j\w+|loop\w*|call)\s+([a-f0-9]{16})', out):
            dest = int(b, 16) - pe.base
            if dest in targets:
                yield int(a, 16) - pe.base, dest


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image')
    parser.add_argument('dumpbin')
    args = parser.parse_args()
    image = PeImage(args.image)
    digest = hashlib.sha256(image.data).hexdigest()
    if digest != '5b8599854143ef7483b272dfa28f7cae616add6b2a8c31550c8a0c8eb1bd63d9':
        raise SystemExit('Unexpected EXE hash ' + digest)
    hooks = sorted(sites())
    bad = 0
    interiors = {}
    for i, (rva, name, key, addr, signature) in enumerate(hooks):
        offset = image.offset(addr)
        if image.data[offset:offset + len(signature)] != signature:
            print('Signature mismatch', hex(rva), name, key)
            bad += 1
        if i and rva - hooks[i-1][0] < 14:
            print('Overlap', hex(hooks[i-1][0]), hooks[i-1][1], hex(rva), name)
            bad += 1
        interiors.update({rva + j: (hex(rva), name, key) for j in range(1, 14)})
    for a, b in sorted(set(direct_branches(image, interiors, args.dumpbin, args.image))):
        print('Interior branch', hex(a), '->', hex(b), *interiors[b])
        bad += 1
    print(f'{len(hooks)} sites in {len(set(h[1] for h in hooks))} files, {bad} findings, SHA256={digest}')
    raise SystemExit(bool(bad))
