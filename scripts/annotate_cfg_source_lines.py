#!/usr/bin/env python3
import argparse
import re
from pathlib import Path


METADATA_DEF_RE = re.compile(
    r'^!(\d+)\s*=\s*(?:distinct\s+)?!(\w+)\((.*)\)\s*$', re.MULTILINE
)
DILOCATION_RE = re.compile(
    r'^!(\d+)\s*=\s*!DILocation\((.*)\)\s*$', re.MULTILINE
)
NODE_LABEL_RE = re.compile(r'(label="\{)(.*?)(:\\l\|)(.*?)(?="\];)')
DEBUG_REF_RE = re.compile(r'!dbg\s+!(\d+)')
SOURCE_SUFFIX_RE = re.compile(r' \[(?:[^\]]*:\d+|line \d+)\]$')


def decode_llvm_string(value):
    value = re.sub(
        r"\\([0-9A-Fa-f]{2})",
        lambda match: chr(int(match.group(1), 16)),
        value,
    )
    return value.replace(r"\"", '"').replace(r"\\", "\\")


def source_locations(ir_text):
    files = {}
    scope_files = {}
    scope_parents = {}

    for match in METADATA_DEF_RE.finditer(ir_text):
        metadata_id, kind, body = match.groups()
        file_match = re.search(r'filename:\s*"((?:\\.|[^"\\])*)"', body)
        if kind == "DIFile" and file_match:
            filename = decode_llvm_string(file_match.group(1))
            files[metadata_id] = filename.replace("\\", "/").rsplit("/", 1)[-1]

        file_ref = re.search(r"\bfile:\s*!(\d+)", body)
        if file_ref:
            scope_files[metadata_id] = file_ref.group(1)

        scope_ref = re.search(r"\bscope:\s*!(\d+)", body)
        if scope_ref:
            scope_parents[metadata_id] = scope_ref.group(1)

    locations = {}
    for match in DILOCATION_RE.finditer(ir_text):
        metadata_id, body = match.groups()
        line_match = re.search(r"\bline:\s*(\d+)", body)
        scope_match = re.search(r"\bscope:\s*!(\d+)", body)
        if line_match and scope_match and int(line_match.group(1)) > 0:
            locations[metadata_id] = (
                int(line_match.group(1)),
                scope_match.group(1),
            )

    def filename_for_scope(scope_id):
        seen = set()
        while scope_id and scope_id not in seen:
            seen.add(scope_id)
            file_id = scope_files.get(scope_id)
            if file_id in files:
                return files[file_id]
            scope_id = scope_parents.get(scope_id)
        return None

    return locations, filename_for_scope


def annotate_dot(ir_path, dot_path):
    ir_text = ir_path.read_text()
    dot_lines = dot_path.read_text().splitlines(keepends=True)
    locations, filename_for_scope = source_locations(ir_text)
    changed = False

    for index, line in enumerate(dot_lines):
        match = NODE_LABEL_RE.search(line)
        if not match:
            continue

        debug_location = next(
            (
                locations[debug_ref.group(1)]
                for debug_ref in DEBUG_REF_RE.finditer(match.group(4))
                if debug_ref.group(1) in locations
            ),
            None,
        )
        if debug_location is None:
            continue

        source_line, scope_id = debug_location
        filename = filename_for_scope(scope_id)
        source_label = (
            f"{filename}:{source_line}" if filename else f"line {source_line}"
        )
        block_label = SOURCE_SUFFIX_RE.sub("", match.group(2))
        replacement = (
            f"{match.group(1)}{block_label} [{source_label}]"
            f"{match.group(3)}{match.group(4)}"
        )
        dot_lines[index] = (
            line[: match.start()] + replacement + line[match.end() :]
        )
        changed = True

    if changed:
        dot_path.write_text("".join(dot_lines))


def main():
    parser = argparse.ArgumentParser(
        description="Add source locations to LLVM CFG DOT node labels."
    )
    parser.add_argument("ir_file", type=Path)
    parser.add_argument("dot_file", type=Path)
    args = parser.parse_args()
    annotate_dot(args.ir_file, args.dot_file)


if __name__ == "__main__":
    main()
