#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0+
"""
embed_hash.py — post-build .text integrity hash embedder

Reads an ELF binary, computes SHA-256 of its .text section,
and patches the hash into the __ipacc_text_hash symbol location.

Usage: embed_hash.py <binary> [toolchain_prefix]
  e.g.  embed_hash.py ipacc-ng /opt/arm32/arm-linux-gnueabihf-

After patching, the runtime anti_integrity_check() in anti_re.c reads
its own /proc/self/maps executable region, computes SHA-256, and
compares against the embedded value.
"""

import hashlib
import os
import re
import subprocess
import sys

READELF = "readelf"


def run_readelf(binary, *args):
    cmd = [READELF] + list(args) + [binary]
    return subprocess.check_output(cmd, stderr=subprocess.DEVNULL
                                   ).decode("utf-8", errors="replace")


def find_symbol_addr(binary, sym_name):
    """Find the virtual address and size of a symbol using readelf -s -W."""
    txt = run_readelf(binary, "-s", "-W")
    for line in txt.splitlines():
        parts = line.split()
        if len(parts) >= 8 and parts[-1] == sym_name:
            try:
                addr = int(parts[1], 16)
                size = int(parts[2], 0)
                return addr, size
            except ValueError:
                continue
    return None, None


# Regex for readelf -S -W section lines:
# [Nr] Name           Type     Addr     Off     Size   ES Flg Lk Inf Al
# [ 7] .text          PROGBITS 000101c0 0001c0 2584a2 00  AX  0   0 64
SEC_RE = re.compile(
    r'^\s*\[\s*\d+\]\s+'
    r'(?P<name>\S+)\s+'
    r'(?P<type>\S+)\s+'
    r'(?P<addr>[0-9a-fA-F]+)\s+'
    r'(?P<off>[0-9a-fA-F]+)\s+'
    r'(?P<size>[0-9a-fA-F]+)',
    re.MULTILINE
)


def find_section(binary, sec_name):
    """Find section address, file offset, and size.
       Returns (vaddr, file_offset, size) or (None, None, None)."""
    txt = run_readelf(binary, "-S", "-W")
    for m in SEC_RE.finditer(txt):
        if m.group("name") == sec_name:
            return (int(m.group("addr"), 16),
                    int(m.group("off"), 16),
                    int(m.group("size"), 16))
    return None, None, None


def find_section_for_addr(binary, sym_addr):
    """Find which section contains a given virtual address."""
    txt = run_readelf(binary, "-S", "-W")
    for m in SEC_RE.finditer(txt):
        addr = int(m.group("addr"), 16)
        size = int(m.group("size"), 16)
        if addr <= sym_addr < addr + size:
            return m.group("name")
    return None


def hash_file_range(binary, offset, size):
    """Read a byte range from a file and compute SHA-256."""
    with open(binary, "rb") as f:
        f.seek(offset)
        data = f.read(size)
    return hashlib.sha256(data).digest()


def patch_binary(binary, file_offset, data):
    """Write data at a specific byte offset in the file."""
    with open(binary, "r+b") as f:
        f.seek(file_offset)
        f.write(data)


def main():
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <binary> [toolchain_prefix]",
              file=sys.stderr)
        sys.exit(1)

    binary = sys.argv[1]
    if not os.path.exists(binary):
        print(f"ERROR: {binary} not found", file=sys.stderr)
        sys.exit(1)

    # If toolchain prefix given, use its readelf
    if len(sys.argv) >= 3 and sys.argv[2]:
        global READELF
        READELF = sys.argv[2] + "readelf"

    # Locate the hash placeholder symbol
    sym_addr, sym_size = find_symbol_addr(binary, "__ipacc_text_hash")
    if sym_addr is None:
        print(f"ERROR: __ipacc_text_hash symbol not found in {binary}",
              file=sys.stderr)
        sys.exit(1)
    if sym_size != 32:
        print(f"ERROR: __ipacc_text_hash has size {sym_size}, expected 32",
              file=sys.stderr)
        sys.exit(1)

    # Find which section the symbol lives in
    sym_sec = find_section_for_addr(binary, sym_addr)
    if sym_sec is None:
        print(f"ERROR: cannot find section for __ipacc_text_hash "
              f"at 0x{sym_addr:x}", file=sys.stderr)
        sys.exit(1)
    print(f"  Symbol  __ipacc_text_hash at 0x{sym_addr:x} "
          f"in section {sym_sec}")

    # Convert virtual address to file offset
    sec_addr, sec_offs, _ = find_section(binary, sym_sec)
    if sec_addr is None:
        print(f"ERROR: cannot find section {sym_sec}", file=sys.stderr)
        sys.exit(1)
    file_patch_offs = sec_offs + (sym_addr - sec_addr)
    print(f"  Section {sym_sec}: vaddr=0x{sec_addr:x} "
          f"file_off=0x{sec_offs:x}  patch_at=0x{file_patch_offs:x}")

    # Find .text section and compute its hash
    txt_addr, txt_offs, txt_size = find_section(binary, ".text")
    if txt_addr is None:
        print("ERROR: .text section not found", file=sys.stderr)
        sys.exit(1)
    print(f"  .text:   off=0x{txt_offs:x} size={txt_size}")

    txt_hash = hash_file_range(binary, txt_offs, txt_size)
    print(f"  SHA-256: {txt_hash.hex()}")

    # Patch the hash into the binary
    patch_binary(binary, file_patch_offs, txt_hash)
    print(f"  SUCCESS: patched 32 bytes at 0x{file_patch_offs:x}")


if __name__ == "__main__":
    main()
