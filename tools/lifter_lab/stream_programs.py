#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Streams the GCN programs in the game's shader bundles to stdout for lifter_lab.

Reads dvdroot_ps4/shader/*.dcx of a CUSA03173 folder (read-only) and writes, per program,
a frame: "GCNP", u64 shader hash, u32 file kind (ppo/vpo/cpo/... as 3 ASCII bytes + 0),
u32 dword count, then the code. Nothing is written to disk: game data stays where it is.
Container walk (DCX = zlib after a DCA block, BND4 archives) as in Lantern Engine's
tools/re/shader_files.py.
"""
import struct
import sys
import zlib
from pathlib import Path

GCN_FIRST = b"\xff\x03\xeb\xbe"  # s_mov_b32 vcc_hi, literal
FOOTER = b"OrbShdr"


def undcx(data):
    if data[:4] != b"DCX\0":
        return data
    at = data.find(b"DCA\0")
    if at < 0:
        raise ValueError("DCX without a DCA block")
    header = struct.unpack(">I", data[at + 4:at + 8])[0]
    return zlib.decompress(data[at + header:])


def bnd4(data):
    count = struct.unpack_from("<I", data, 0x0C)[0]
    header_size = struct.unpack_from("<Q", data, 0x10)[0]
    entry_size = struct.unpack_from("<Q", data, 0x20)[0]
    wide = data[0x30] != 0
    for i in range(count):
        at = header_size + i * entry_size
        size = struct.unpack_from("<Q", data, at + 8)[0]
        offset = struct.unpack_from("<I", data, at + 0x18)[0]
        name_at = struct.unpack_from("<I", data, at + (0x20 if entry_size >= 0x24 else 0x1C))[0]
        if wide:
            end = name_at
            while data[end:end + 2] != b"\0\0":
                end += 2
            name = data[name_at:end].decode("utf-16-le")
        else:
            name = data[name_at:data.index(b"\0", name_at)].decode("cp932")
        yield name, data[offset:offset + size]


def files_in(name, data):
    data = undcx(data)
    if data[:4] == b"BND4":
        for sub, blob in bnd4(data):
            yield from files_in(sub.replace("\\", "/").split("/")[-1], blob)
    else:
        yield name, data


def programs(blob):
    at = 0
    while True:
        at = blob.find(FOOTER, at)
        if at < 0:
            return
        length = struct.unpack_from("<I", blob, at + 8)[0] >> 8
        shader_hash = struct.unpack_from("<Q", blob, at + 16)[0]
        first = blob.rfind(GCN_FIRST, 0, at)
        if first >= 0 and length >= 4 and first + length <= len(blob):
            yield shader_hash, blob[first:first + length]
        at += len(FOOTER)


def main():
    if len(sys.argv) != 2:
        print("usage: stream_programs.py <CUSA03173 folder>", file=sys.stderr)
        return 2
    seen = set()
    out = sys.stdout.buffer
    for path in sorted((Path(sys.argv[1]) / "dvdroot_ps4/shader").glob("*.dcx")):
        for name, blob in files_in(path.name, path.read_bytes()):
            kind = name.rsplit(".", 1)[-1][:3].encode("ascii", "replace").ljust(4, b"\0")
            for shader_hash, code in programs(blob):
                if shader_hash in seen:
                    continue
                seen.add(shader_hash)
                code = code[: len(code) // 4 * 4]
                out.write(b"GCNP" + struct.pack("<Q", shader_hash) + kind +
                          struct.pack("<I", len(code) // 4) + code)
    out.flush()
    print(f"{len(seen)} distinct programs streamed", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
