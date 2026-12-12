#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The Blueberry Pie OS Authors
# Usage: check-symbols.py --sdk SDK --binary FILE [--binary FILE]... [--obj DIR]...
#   Fails when a FILE, or an object file below a DIR, defines a symbol that libSystem
#   exports. Driver bundles run it on their binaries and objects before they ship.
#   Other checks can import it and use libsystem_exports() and defined().
import argparse
from pathlib import Path
import re
import struct


def thin_data(path):
    data = path.read_bytes()
    if len(data) < 32:
        raise SystemExit("Truncated object: " + str(path))
    fat_magic = struct.unpack_from(">I", data)[0]
    if fat_magic in (0xCAFEBABE, 0xCAFEBABF):
        count = struct.unpack_from(">I", data, 4)[0]
        stride = 32 if fat_magic == 0xCAFEBABF else 20
        for i in range(count):
            offset = 8 + i * stride
            cpu = struct.unpack_from(">I", data, offset)[0]
            if cpu == 0x0100000C:
                start, size = struct.unpack_from(">QQ" if stride == 32 else ">II", data, offset + 8)
                data = data[start:start + size]
                break
        else:
            raise SystemExit("No arm64 slice: " + str(path))
    if len(data) < 32:
        raise SystemExit("Truncated arm64 object: " + str(path))
    magic, cpu = struct.unpack_from("<II", data)
    if magic != 0xFEEDFACF or cpu != 0x0100000C:
        raise SystemExit("Expected an arm64 Mach-O: " + str(path))
    return data


def trie_symbols(data):
    names = set()

    def uleb(offset):
        value, shift = 0, 0
        while offset < len(data) and shift < 64:
            byte = data[offset]
            offset += 1
            value |= (byte & 127) << shift
            if not byte & 128:
                return value, offset
            shift += 7
        raise SystemExit("Malformed export trie integer")

    def visit(offset, prefix, ancestors):
        if offset in ancestors or offset >= len(data):
            raise SystemExit("Malformed export trie node")
        terminal, cursor = uleb(offset)
        if terminal:
            names.add(prefix)
        cursor += terminal
        if cursor >= len(data):
            raise SystemExit("Truncated export trie node")
        count = data[cursor]
        cursor += 1
        for _ in range(count):
            end = data.index(b"\0", cursor)
            label = data[cursor:end].decode()
            child, cursor = uleb(end + 1)
            visit(child, prefix + label, ancestors | {offset})

    visit(0, "", set())
    return names


def symbols(path, exported=False):
    data = thin_data(path)
    count = struct.unpack_from("<I", data, 16)[0]
    offset = 32
    symtab = None
    trie = None
    for _ in range(count):
        command, length = struct.unpack_from("<II", data, offset)
        if length < 8 or offset + length > len(data):
            raise SystemExit("Malformed load command: " + str(path))
        if command == 2:
            symtab = struct.unpack_from("<4I", data, offset + 8)
        if command in (0x22, 0x80000022):
            trie = struct.unpack_from("<II", data, offset + 40)
        if command == 0x80000033:
            trie = struct.unpack_from("<II", data, offset + 8)
        offset += length
    if exported and trie and trie[1]:
        start, size = trie
        if start + size > len(data):
            raise SystemExit("Malformed export trie: " + str(path))
        return trie_symbols(data[start:start + size])
    if symtab is None:
        raise SystemExit("No symbol table: " + str(path))
    symoff, nsyms, stroff, strsize = symtab
    if symoff + nsyms * 16 > len(data) or stroff + strsize > len(data):
        raise SystemExit("Malformed symbol table: " + str(path))
    names = set()
    for i in range(nsyms):
        string, type_, section, description, value = struct.unpack_from("<IBBHQ", data, symoff + i * 16)
        if type_ & 0xE0 or not type_ & 1 or (type_ & 0x0E) == 0:
            continue
        if exported and type_ & 0x10:
            continue
        if string >= strsize:
            raise SystemExit("Malformed symbol name: " + str(path))
        end = data.index(b"\0", stroff + string, stroff + strsize)
        names.add(data[stroff + string:end].decode())
    return names


def defined(files):
    names = set()
    for path in files:
        names.update(symbols(path))
    return names


def libsystem_exports(sdk):
    files = list(sdk.rglob("libSystem*.tbd"))
    files += [f for f in sdk.rglob("*.tbd") if f.parent.name == "system"]
    exports = set()
    if files:
        for f in files:
            exports.update(re.findall(r"(?<![A-Za-z0-9_])_[A-Za-z][A-Za-z0-9_.$]*", f.read_text()))
        origin = "SDK .tbd stubs"
    else:
        libraries = list(sdk.rglob("libSystem*.dylib"))
        libraries += [f for f in sdk.rglob("*.dylib") if f.parent.name == "system"]
        unique = {f.resolve() for f in libraries if f.is_file()}
        if not unique:
            print("SDK library entries: " + ", ".join(str(f.relative_to(sdk)) for f in sdk.rglob("*System*")))
            raise SystemExit("No libSystem exports in SDK")
        for f in sorted(unique):
            exports.update(symbols(f, exported=True))
        origin = "SDK Mach-O libraries; .tbd stubs absent"
    if "_malloc" not in exports or "_strlen" not in exports:
        raise SystemExit("Cannot read complete libSystem exports from " + origin)
    return exports, origin


if __name__ == "__main__":
    p = argparse.ArgumentParser(description="Reject definitions of libSystem symbols")
    p.add_argument("--sdk", type=Path, required=True)
    p.add_argument("--binary", type=Path, action="append", required=True)
    p.add_argument("--obj", type=Path, action="append", default=[])
    a = p.parse_args()
    exports, origin = libsystem_exports(a.sdk)
    objects = [obj for directory in a.obj for obj in sorted(directory.rglob("*.o"))]
    clashes = defined(a.binary + objects) & exports
    if clashes:
        raise SystemExit("libSystem symbol clashes: " + ", ".join(sorted(clashes)))
    print(f"symbols: {len(exports)} libSystem exports from {origin}; no definitions clash")
