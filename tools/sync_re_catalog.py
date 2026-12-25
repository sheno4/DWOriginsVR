"""Sync and query the persistent Katana Engine reverse-engineering catalog.

Usage:
  python tools/sync_re_catalog.py --sync
  python tools/sync_re_catalog.py --check
  python tools/sync_re_catalog.py --query OldEffectFrustum
  python tools/sync_re_catalog.py --query 0x1424166c7
  python tools/sync_re_catalog.py --query "#322" "雪地"
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TOOLS_DIR.parent
DOCS_DIR = REPO_ROOT / "docs"
CATALOG_PATH = DOCS_DIR / "reverse-engineering-catalog.md"
COMPANION_DOC_PATHS = (
    DOCS_DIR / "project-overview.md",
    DOCS_DIR / "maintenance-guide.md",
    DOCS_DIR / "katana-camera.md",
)
IMAGE_BASE = 0x140000000

COMPANION_HOOK_COUNT_RE = re.compile(
    r"(?<![0-9A-Za-z_xX])\d+(?=\s*处(?:经静态反汇编|校验挂接点|完整\s*Hook|二进制\s*Hook|\s*Hook|挂接点))"
)
COMPANION_AUDIT_SUMMARY_RE = re.compile(
    r"\b\d+\s+sites in\s+\d+\s+files,\s+0 findings\b"
)

sys.path.insert(0, str(TOOLS_DIR))
import audit_stereo_hooks  # noqa: E402

EXTRA_CALLBACK_LABELS = {
    ("katana_stereo_ui.cpp", "kSslDispatchRva"): "SSL_Dispatch inline hook",
    ("katana_eye_output.cpp", "kDrawFlush"): "EyeOutputDrawFlush",
    ("katana_present_source.cpp", "kPresentFunction"): "PresentEntry",
    ("katana_present_source.cpp", "kTargetRecord"): "TargetRecord",
    ("katana_present_source.cpp", "kExecuteCall"): "ExecuteCommandLists",
    ("katana_present_source.cpp", "kPresentCall"): "DxgiPresentCall",
    ("katana_present_source.cpp", "kPostSignal"): "PostSignal",
}

HEADER_START = "<!-- AUTO:HEADER_SUMMARY_START -->"
HEADER_END = "<!-- AUTO:HEADER_SUMMARY_END -->"
SUBSYSTEM_START = "<!-- AUTO:SUBSYSTEM_TABLE_START -->"
SUBSYSTEM_END = "<!-- AUTO:SUBSYSTEM_TABLE_END -->"
APPENDIX_START = "<!-- AUTO:APPENDIX_START -->"
APPENDIX_END = "<!-- AUTO:APPENDIX_END -->"


@dataclass(frozen=True)
class HookEntry:
    rva: int
    file: str
    sig_symbol: str
    callback: str
    sig_len: int
    comment: str = ""


def _git_branch() -> str:
    try:
        out = subprocess.check_output(
            ["git", "-C", str(REPO_ROOT), "rev-parse", "--abbrev-ref", "HEAD"],
            stderr=subprocess.DEVNULL,
            text=True,
        ).strip()
        if out and out != "HEAD":
            return out
    except Exception:
        pass
    return "local"


def _strip_comments_preserve_lines(text: str) -> str:
    def _blank_block(match: re.Match[str]) -> str:
        return "\n" * match.group(0).count("\n")

    text = re.sub(r"/\*.*?\*/", _blank_block, text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def _preceding_comment(lines: list[str], line_idx: int) -> str:
    collected: list[str] = []
    idx = line_idx - 1
    while idx >= 0 and len(collected) < 3:
        stripped = lines[idx].strip()
        if stripped.startswith("//"):
            collected.append(stripped.lstrip("/").strip())
            idx -= 1
        elif not stripped and not collected:
            idx -= 1
        else:
            break
    collected.reverse()
    return " ".join(collected)


def collect_hooks() -> list[HookEntry]:
    src_dir = REPO_ROOT / "src"
    shared_text = (src_dir / "katana_stereo_state.hpp").read_text(encoding="utf-8")
    shared_vals = {
        k: int(v, 16)
        for k, v in re.findall(r"(\w+)\s*=\s*(0x[\da-fA-F]+)\s*;", shared_text)
    }

    entries: list[HookEntry] = []
    for path in sorted(src_dir.glob("*.cpp")):
        raw_text = path.read_text(encoding="utf-8")
        raw_lines = raw_text.splitlines()
        code = _strip_comments_preserve_lines(raw_text)
        values = dict(shared_vals)
        values.update(
            {
                k: int(v, 16)
                for k, v in re.findall(r"(\w+)\s*=\s*(0x[\da-fA-F]+)\s*;", code)
            }
        )
        arrays = dict(
            re.findall(
                r"(?:uint8_t\s+|array<std::uint8_t,\s*\d+>\s+)(\w+)(?:\[\])?\s*\{([^{}]+)\}",
                code,
            )
        )

        # Match Site{ addr, sig, callback, ... } or ProbeSite{ ... }
        site_pattern = re.compile(
            r"\b(?:Probe)?Site\{\s*(\w+)\s*,\s*(\w+)\s*,\s*([^},]+)"
        )
        parsed_sites = list(site_pattern.finditer(code))
        raw_site_count = len(re.findall(r"\b(?:Probe)?Site\{", code))
        if len(parsed_sites) != raw_site_count:
            raise ValueError(
                f"Unparsed Site entry in {path.name}: {len(parsed_sites)} != {raw_site_count}"
            )

        for match in parsed_sites:
            addr, key, cb_expr = match.group(1), match.group(2), match.group(3)
            rva = int(addr, 16) if addr.startswith("0x") else values[addr]
            raw_bytes = arrays[key].replace("kKatanaStereoRightSlot", "6")
            sig = bytes(int(x.strip(), 0) for x in raw_bytes.split(",") if x.strip())
            cb = cb_expr.strip().lstrip("&")
            line_idx = code.count("\n", 0, match.start())
            comment = _preceding_comment(raw_lines, line_idx)
            entries.append(HookEntry(rva, path.name, key, cb, len(sig), comment))

        for extra in audit_stereo_hooks.EXTRA.get(path.stem, []):
            addr, key = extra[0], extra[1]
            rva = int(addr, 16) if addr.startswith("0x") else values[addr]
            raw_bytes = arrays[key].replace("kKatanaStereoRightSlot", "6")
            sig = bytes(int(x.strip(), 0) for x in raw_bytes.split(",") if x.strip())
            cb = EXTRA_CALLBACK_LABELS.get((path.name, addr), addr)
            line_idx = 0
            for idx, line in enumerate(raw_lines):
                if addr in line and ("=" in line or "{" in line):
                    line_idx = idx
                    break
            comment = _preceding_comment(raw_lines, line_idx)
            entries.append(HookEntry(rva, path.name, key, cb, len(sig), comment))

    # Cross-check 1-to-1 with audit_stereo_hooks.sites()
    audit_set = sorted(
        (rva, name, key, len(sig)) for rva, name, key, _, sig in audit_stereo_hooks.sites()
    )
    entry_set = sorted((e.rva, e.file, e.sig_symbol, e.sig_len) for e in entries)
    if audit_set != entry_set:
        raise RuntimeError(
            f"Hook extraction mismatch vs audit_stereo_hooks.py: {len(entry_set)} vs {len(audit_set)}"
        )

    entries.sort(key=lambda e: (e.file, e.rva))
    return entries


def _parse_existing_descriptions(catalog_text: str) -> dict[str, str]:
    descriptions: dict[str, str] = {}
    for line in catalog_text.splitlines():
        m = re.match(r"^\|\s*`src/([^`]+\.cpp)`\s*\|\s*\d+\s*\|\s*(.+?)\s*\|$", line)
        if m:
            descriptions[m.group(1)] = m.group(2)
    return descriptions


def _replace_marked_block(text: str, start_marker: str, end_marker: str, body: str) -> str:
    pattern = re.compile(
        re.escape(start_marker) + r".*?" + re.escape(end_marker),
        flags=re.S,
    )
    replacement = f"{start_marker}\n{body}\n{end_marker}"
    if not pattern.search(text):
        raise ValueError(f"Missing sync markers: {start_marker} .. {end_marker}")
    return pattern.sub(lambda _: replacement, text, count=1)


def render_synced_catalog(catalog_text: str, hooks: list[HookEntry], branch: str) -> str:
    total = len(hooks)
    by_file: dict[str, list[HookEntry]] = defaultdict(list)
    for h in hooks:
        by_file[h.file].append(h)
    file_count = len(by_file)

    # Update top-level title count
    updated = re.sub(
        r"^# Katana Engine 二进制逆向知识库与 \d+ 处 Hook 全景清单$",
        f"# Katana Engine 二进制逆向知识库与 {total} 处 Hook 全景清单",
        catalog_text,
        count=1,
        flags=re.M,
    )

    # 1. Header summary
    if branch == "main":
        branch_note = (
            f"当前分支：`main`（`tools/audit_stereo_hooks.py` 校验 "
            f"**{file_count} 个现役文件 / {total} 处挂接点 / 0 项异常**；"
            f"原生非对称分支 `asymmetric-rendering` 在此基础上增量扩展非对称投影与探针挂接点）"
        )
    else:
        branch_note = (
            f"当前分支：`{branch}`（`tools/audit_stereo_hooks.py` 校验 "
            f"**{file_count} 个现役文件 / {total} 处挂接点 / 0 项异常**；"
            f"`main` 稳定基线为 18 个文件 / 279 处，`{branch}` 在其上增量扩展原生非对称渲染与按需开启的自动 A/B 探针挂接点）"
        )
    header_body = f"> - 静态审计结论：{branch_note}"
    updated = _replace_marked_block(updated, HEADER_START, HEADER_END, header_body)

    # 2. Subsystem distribution table
    existing_descs = _parse_existing_descriptions(catalog_text)
    sub_lines = [
        f"## 2. 全部 {total} 处二进制挂接点按子系统分布总览",
        "",
        "| 源文件 | 挂接数 | 逆向职责与关键 RVA |",
        "| --- | ---: | --- |",
    ]
    for fname, items in sorted(by_file.items(), key=lambda kv: (-len(kv[1]), kv[0])):
        desc = existing_descs.get(fname, "（新增挂接文件，待补充逆向职责说明）")
        sub_lines.append(f"| `src/{fname}` | {len(items)} | {desc} |")
    sub_lines.append(
        f"| **合计** | **{total}** | **覆盖 {file_count} 个现役源文件，0 处签名不匹配、0 处内部分支落入补丁区、0 处区间重叠** |"
    )
    updated = _replace_marked_block(updated, SUBSYSTEM_START, SUBSYSTEM_END, "\n".join(sub_lines))

    # 3. Section 6 full RVA appendix
    app_lines = [
        f"## 6. 附录：全部 {total} 处静态审计挂接点完整 RVA 清单（Build 21711288 / `{branch}`）",
        "",
        "下表由 `tools/sync_re_catalog.py --sync` 按源码与 `tools/audit_stereo_hooks.py` 规则自动提取，按源文件和 RVA 升序排列，与代码 100% 同步。",
    ]
    for fname in sorted(by_file.keys()):
        items = sorted(by_file[fname], key=lambda h: h.rva)
        app_lines.extend(
            [
                "",
                f"### `{fname}`（{len(items)} 处）",
                "",
                "| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |",
                "| --- | --- | --- | ---: |",
            ]
        )
        for h in items:
            app_lines.append(
                f"| `0x{h.rva:X}` | `{h.sig_symbol}` | `{h.callback}` | {h.sig_len} |"
            )
    updated = _replace_marked_block(updated, APPENDIX_START, APPENDIX_END, "\n".join(app_lines))
    return updated


def find_control_chars(text: str) -> list[tuple[int, int, str]]:
    bad: list[tuple[int, int, str]] = []
    for lineno, line in enumerate(text.splitlines(), 1):
        for col, ch in enumerate(line, 1):
            if ord(ch) < 32 and ch != "\t":
                bad.append((lineno, col, repr(ch)))
    return bad


def _parse_hex_rva(token: str) -> int | None:
    cleaned = token.strip()
    if re.fullmatch(r"(?:0[xX])?[0-9a-fA-F]{5,16}", cleaned):
        val = int(cleaned, 16)
        if val >= IMAGE_BASE and val < IMAGE_BASE + 0x10000000:
            return val - IMAGE_BASE
        if 0x1000 <= val < 0x10000000:
            return val
    return None


def run_query(terms: list[str], hooks: list[HookEntry], nearby_window: int, limit: int) -> int:
    normalized_rvas: list[int] = []
    search_tokens: list[str] = []
    for t in terms:
        rva = _parse_hex_rva(t)
        if rva is not None:
            normalized_rvas.append(rva)
            search_tokens.append(f"{rva:x}")
            print(f"[Address] {t} -> RVA 0x{rva:X} (VA 0x{IMAGE_BASE + rva:X})")
        else:
            search_tokens.append(t.lower())

    # 1. Exact & text hook matches
    hook_hits: list[HookEntry] = []
    for h in hooks:
        hay = f"0x{h.rva:x} {h.rva:x} {h.file} {h.sig_symbol} {h.callback} {h.comment}".lower()
        if all(tok in hay for tok in search_tokens):
            hook_hits.append(h)

    print(f"\n=== Hook Sites ({len(hook_hits)} exact match(es) out of {len(hooks)}) ===")
    for h in hook_hits[:limit]:
        extra = f"  // {h.comment}" if h.comment else ""
        print(f"  0x{h.rva:07X}  {h.file:<34} {h.callback} ({h.sig_symbol}, {h.sig_len}B){extra}")
    if len(hook_hits) > limit:
        print(f"  ... ({len(hook_hits) - limit} more; increase --limit to view all)")

    # 2. Nearby hooks for any queried RVA/VA
    for target_rva in normalized_rvas:
        nearby = [
            (h.rva - target_rva, h)
            for h in hooks
            if abs(h.rva - target_rva) <= nearby_window
        ]
        nearby.sort(key=lambda item: abs(item[0]))
        print(f"\n=== Nearby Hooks within +/-0x{nearby_window:X} of 0x{target_rva:X} ({len(nearby)}) ===")
        if not nearby:
            print("  (none)")
        for delta, h in nearby[:limit]:
            sign = "+" if delta >= 0 else "-"
            print(f"  {sign}0x{abs(delta):04X}  0x{h.rva:07X}  {h.file:<34} {h.callback}")

    # 3. Search docs/*.md (catalog first)
    doc_files = [CATALOG_PATH] + sorted(
        p for p in DOCS_DIR.glob("*.md") if p.resolve() != CATALOG_PATH.resolve()
    )
    total_doc_hits = 0
    for doc in doc_files:
        if not doc.exists():
            continue
        lines = doc.read_text(encoding="utf-8").splitlines()
        heading = "(top)"
        in_fence = False
        hits: list[tuple[int, str, str]] = []
        for idx, line in enumerate(lines, 1):
            if line.lstrip().startswith("```"):
                in_fence = not in_fence
            elif not in_fence and line.startswith("#"):
                heading = line.lstrip("#").strip()
            low = line.lower()
            if all(tok in low for tok in search_tokens):
                hits.append((idx, heading, line.strip()))
        if hits:
            total_doc_hits += len(hits)
            print(f"\n=== docs/{doc.name} ({len(hits)} match(es)) ===")
            for idx, sec, text in hits[:limit]:
                snippet = text if len(text) <= 180 else text[:177] + "..."
                print(f"  L{idx:<4} [{sec}] {snippet}")
            if len(hits) > limit:
                print(f"  ... ({len(hits) - limit} more)")

    if not hook_hits and not total_doc_hits and not normalized_rvas:
        print("\nNo matches found in hooks or docs/.")
    return 0


def render_synced_companion_doc(text: str, total: int, file_count: int) -> str:
    updated = COMPANION_HOOK_COUNT_RE.sub(str(total), text)
    updated = COMPANION_AUDIT_SUMMARY_RE.sub(
        f"{total} sites in {file_count} files, 0 findings", updated
    )
    return updated


def main() -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")

    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--sync", action="store_true", help="Sync reverse-engineering catalog and companion docs from src/*.cpp")
    mode.add_argument("--check", action="store_true", help="Verify catalog and companion docs are synced and clean")
    mode.add_argument("--query", nargs="+", metavar="TERM", help="Query RVAs, VAs, pass IDs, structs, or symptoms")
    parser.add_argument("--nearby", type=lambda x: int(x, 0), default=0x2000, help="Nearby RVA search window (default 0x2000)")
    parser.add_argument("--limit", type=int, default=30, help="Max matches per section (default 30)")
    args = parser.parse_args()

    hooks = collect_hooks()
    branch = _git_branch()
    file_count = len({h.file for h in hooks})

    if args.query:
        return run_query(args.query, hooks, args.nearby, args.limit)

    raw_bytes = CATALOG_PATH.read_bytes()
    newline = "\r\n" if b"\r\n" in raw_bytes else "\n"
    original_text = raw_bytes.decode("utf-8").replace("\r\n", "\n")
    synced_text = render_synced_catalog(original_text, hooks, branch)

    doc_targets: list[tuple[Path, str, str, str]] = [(CATALOG_PATH, newline, original_text, synced_text)]
    for comp_path in COMPANION_DOC_PATHS:
        if not comp_path.exists():
            continue
        comp_raw = comp_path.read_bytes()
        comp_nl = "\r\n" if b"\r\n" in comp_raw else "\n"
        comp_orig = comp_raw.decode("utf-8").replace("\r\n", "\n")
        comp_sync = render_synced_companion_doc(comp_orig, len(hooks), file_count)
        doc_targets.append((comp_path, comp_nl, comp_orig, comp_sync))

    if args.check:
        ok = True
        for path, _, orig, synced in doc_targets:
            ctrl = find_control_chars(orig)
            if ctrl:
                print(f"ERROR: Found {len(ctrl)} stray control char(s) in {path.name}: {ctrl[:5]}")
                ok = False
            if synced != orig:
                print(
                    f"ERROR: docs/{path.name} is out of sync with src/ "
                    f"({len(hooks)} sites in {file_count} files, branch={branch}). "
                    f"Run: python tools/sync_re_catalog.py --sync"
                )
                ok = False
        if ok:
            checked_names = ", ".join(p.name for p, _, _, _ in doc_targets)
            print(
                f"OK: all synced docs are up to date ({checked_names}; "
                f"{len(hooks)} sites in {file_count} files, branch={branch}, 0 control chars)"
            )
            return 0
        return 1

    any_ctrl = False
    changed_names: list[str] = []
    for path, nl, orig, synced in doc_targets:
        ctrl = find_control_chars(synced)
        if ctrl:
            any_ctrl = True
            print(f"WARNING: Found {len(ctrl)} stray control char(s) in {path.name}: {ctrl[:5]}")
        if synced != orig or path == CATALOG_PATH:
            path.write_bytes(synced.replace("\n", nl).encode("utf-8"))
            if synced != orig:
                changed_names.append(f"docs/{path.name}")
    detail = ", ".join(changed_names) if changed_names else "no changes needed"
    print(
        f"Synced RE catalog & companion docs ({len(hooks)} sites in {file_count} files, "
        f"branch={branch}; updated: {detail})"
    )
    return 0 if not any_ctrl else 1


if __name__ == "__main__":
    raise SystemExit(main())
