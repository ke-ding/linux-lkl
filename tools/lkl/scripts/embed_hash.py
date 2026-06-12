#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0+
"""
embed_hash.py — post-build .text integrity hash embedder

Reads an ELF binary, computes SHA-256 of the first PT_LOAD executable
segment, and patches the hash plus segment size into the binary.
Also extracts critical function prologue bytes for runtime INT3
breakpoint detection on x86.

Usage: embed_hash.py <binary> [toolchain_prefix]
  e.g.  embed_hash.py ipacc-ng /opt/arm32/arm-linux-gnueabihf-

Embedded symbols (placed in .rodata.integrity):
  __ipacc_text_hash[32]  — SHA-256 of the executable load segment
  __ipacc_text_size      — uint32_t: FileSiz of the executable load segment
  __ipacc_bp_guards[]    — array of { uint64_t addr; uint8_t bytes[8]; }
                           for runtime INT3 breakpoint detection on x86

After patching, the runtime anti_integrity_check() in anti_re.c locates
the executable mapping in /proc/self/maps, computes SHA-256 over the
first __ipacc_text_size bytes, and compares against __ipacc_text_hash.
"""

import hashlib
import os
import re
import struct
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


# Regex for readelf -S -W section lines
SEC_RE = re.compile(
    r'^\s*\[\s*\d+\]\s+'
    r'(?P<name>\S+)\s+'
    r'(?P<type>\S+)\s+'
    r'(?P<addr>[0-9a-fA-F]+)\s+'
    r'(?P<off>[0-9a-fA-F]+)\s+'
    r'(?P<size>[0-9a-fA-F]+)',
    re.MULTILINE
)


# Regex for readelf -l -W program header lines
PHDR_RE = re.compile(
    r'^\s*LOAD\s+'
    r'(?P<offset>0x[0-9a-fA-F]+)\s+'
    r'(?P<vaddr>0x[0-9a-fA-F]+)\s+'
    r'(?P<paddr>0x[0-9a-fA-F]+)\s+'
    r'(?P<filesz>0x[0-9a-fA-F]+)\s+'
    r'(?P<memsz>0x[0-9a-fA-F]+)\s+'
    r'(?P<flags>[RWE][ RWE][ RWE])\s+'
    r'(?P<align>0x[0-9a-fA-F]+)',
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


def find_text_segment(binary):
    """Find the first PT_LOAD executable segment.
       Returns (p_offset, p_filesz, p_vaddr) or (None, None, None)."""
    txt = run_readelf(binary, "-l", "-W")
    for m in PHDR_RE.finditer(txt):
        flags = m.group("flags")
        if 'E' in flags:  # executable
            return (int(m.group("offset"), 16),
                    int(m.group("filesz"), 16),
                    int(m.group("vaddr"), 16))
    return None, None, None


def find_section_vaddr(binary, sec_name):
    """Return the virtual address of a section, or None."""
    txt = run_readelf(binary, "-S", "-W")
    for m in SEC_RE.finditer(txt):
        if m.group("name") == sec_name:
            return int(m.group("addr"), 16)
    return None


def find_section_size(binary, sec_name):
    """Return the size of a section, or None."""
    txt = run_readelf(binary, "-S", "-W")
    for m in SEC_RE.finditer(txt):
        if m.group("name") == sec_name:
            return int(m.group("size"), 16)
    return None


def hash_file_range(binary, offset, size):
    """Read a byte range from a file and compute SHA-256."""
    with open(binary, "rb") as f:
        f.seek(offset)
        data = f.read(size)
    return hashlib.sha256(data).digest()


def read_file_bytes(binary, offset, size):
    """Read raw bytes at a file offset."""
    with open(binary, "rb") as f:
        f.seek(offset)
        return f.read(size)


def patch_binary(binary, file_offset, data):
    """Write data at a specific byte offset in the file."""
    with open(binary, "r+b") as f:
        f.seek(file_offset)
        f.write(data)


# Key functions whose prologues we guard against INT3 breakpoints.
GUARDED_FUNCTIONS = [
    "anti_re_early_init",
    "anti_bp_scan",
    "anti_integrity_check",
    "check_license",
    "main",
]

GUARD_PROLOGUE_LEN = 8   # bytes per function prologue
GUARD_ENTRY_SIZE = 16    # uint64_t addr (8) + uint8_t bytes[8]


def build_bp_guards(binary):
    """Extract virtual addresses and first N bytes of guarded functions.
       Returns bytes ready to patch into __ipacc_bp_guards."""
    entries = []

    for sym_name in GUARDED_FUNCTIONS:
        sym_addr, sym_size = find_symbol_addr(binary, sym_name)
        if sym_addr is None:
            print(f"  WARNING: symbol '{sym_name}' not found, skipping",
                  file=sys.stderr)
            continue
        if sym_size < GUARD_PROLOGUE_LEN:
            print(f"  WARNING: '{sym_name}' too small ({sym_size} bytes), "
                  f"skipping", file=sys.stderr)
            continue

        sym_sec = find_section_for_addr(binary, sym_addr)
        if sym_sec is None:
            print(f"  WARNING: cannot find section for {sym_name} "
                  f"at 0x{sym_addr:x}", file=sys.stderr)
            continue

        sec_addr, sec_offs, _ = find_section(binary, sym_sec)
        file_offset = sec_offs + (sym_addr - sec_addr)
        prologue = read_file_bytes(binary, file_offset, GUARD_PROLOGUE_LEN)

        if len(prologue) < GUARD_PROLOGUE_LEN:
            print(f"  WARNING: short read for '{sym_name}'", file=sys.stderr)
            continue

        entries.append((sym_addr, prologue))
        print(f"  Guard  {sym_name}: VA=0x{sym_addr:x} "
              f"prologue={prologue.hex()}")

    # Serialize: each entry is uint64_t addr (LE) + 8 raw bytes
    buf = b""
    for addr, prologue in entries:
        buf += struct.pack("<Q", addr)
        buf += prologue

    return buf, len(entries)


def va_to_file_offset(binary, vaddr):
    """Convert a virtual address to a file offset by matching sections."""
    txt = run_readelf(binary, "-S", "-W")
    for m in SEC_RE.finditer(txt):
        sec_addr = int(m.group("addr"), 16)
        sec_size = int(m.group("size"), 16)
        sec_offs = int(m.group("off"), 16)
        if sec_addr <= vaddr < sec_addr + sec_size:
            return sec_offs + (vaddr - sec_addr)
    return None


def main():
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <binary> [toolchain_prefix]",
              file=sys.stderr)
        sys.exit(1)

    binary = sys.argv[1]
    if not os.path.exists(binary):
        print(f"ERROR: {binary} not found", file=sys.stderr)
        sys.exit(1)

    if len(sys.argv) >= 3 and sys.argv[2]:
        global READELF
        READELF = sys.argv[2] + "readelf"

    # ── 1. Locate __ipacc_text_hash ──
    hash_addr, hash_size = find_symbol_addr(binary, "__ipacc_text_hash")
    if hash_addr is None:
        print("ERROR: __ipacc_text_hash symbol not found", file=sys.stderr)
        sys.exit(1)
    if hash_size != 32:
        print(f"ERROR: __ipacc_text_hash has size {hash_size}, expected 32",
              file=sys.stderr)
        sys.exit(1)

    hash_sec = find_section_for_addr(binary, hash_addr)
    hash_sec_addr, hash_sec_offs, _ = find_section(binary, hash_sec)
    hash_patch_offs = hash_sec_offs + (hash_addr - hash_sec_addr)
    print(f"  Symbol  __ipacc_text_hash at 0x{hash_addr:x} "
          f"in section {hash_sec}")
    print(f"  Section {hash_sec}: vaddr=0x{hash_sec_addr:x} "
          f"file_off=0x{hash_sec_offs:x}  patch_at=0x{hash_patch_offs:x}")

    # ── 2. Locate __ipacc_text_size ──
    size_addr, size_sym_size = find_symbol_addr(binary, "__ipacc_text_size")
    if size_addr is None:
        print("ERROR: __ipacc_text_size symbol not found", file=sys.stderr)
        sys.exit(1)
    if size_sym_size != 4:
        print(f"ERROR: __ipacc_text_size has size {size_sym_size}, "
              f"expected 4", file=sys.stderr)
        sys.exit(1)

    size_file_offs = va_to_file_offset(binary, size_addr)
    if size_file_offs is None:
        print(f"ERROR: cannot convert __ipacc_text_size VA 0x{size_addr:x} "
              f"to file offset", file=sys.stderr)
        sys.exit(1)
    print(f"  Symbol  __ipacc_text_size at VA=0x{size_addr:x} "
          f"file_off=0x{size_file_offs:x}")

    # ── 3. Locate __ipacc_bp_guards ──
    guard_addr, guard_sym_size = find_symbol_addr(binary, "__ipacc_bp_guards")
    if guard_addr is None:
        print("ERROR: __ipacc_bp_guards symbol not found", file=sys.stderr)
        sys.exit(1)

    guard_file_offs = va_to_file_offset(binary, guard_addr)
    if guard_file_offs is None:
        print(f"ERROR: cannot convert __ipacc_bp_guards VA 0x{guard_addr:x} "
              f"to file offset", file=sys.stderr)
        sys.exit(1)
    print(f"  Symbol  __ipacc_bp_guards at VA=0x{guard_addr:x} "
          f"size={guard_sym_size} file_off=0x{guard_file_offs:x}")

    # ── 4. Find PT_LOAD executable segment and compute hash ──
    txt_offs, txt_filesz, txt_vaddr = find_text_segment(binary)
    if txt_offs is None:
        print("ERROR: no executable PT_LOAD segment found", file=sys.stderr)
        sys.exit(1)
    print(f"  PT_LOAD EXEC: file_off=0x{txt_offs:x} "
          f"filesz={txt_filesz} (0x{txt_filesz:x}) vaddr=0x{txt_vaddr:x}")

    # On ARM32 the single RWE LOAD covers from file offset 0 (p_offset=0),
    # which includes the ELF header and program headers.  strip (which
    # runs after us) modifies ELF header fields like e_shnum, so if we
    # hash those bytes the runtime check will never match the post-strip
    # decompressed data.  Skip the ELF + program header region entirely.
    #
    # Hash range: [p_offset + hdr_end, p_offset + rodata_end) in file,
    # which maps to [p_vaddr + hdr_end, p_vaddr + rodata_end) in memory.
    with open(binary, "rb") as f:
        elf_hdr = f.read(52)
        e_phoff = struct.unpack_from("<I", elf_hdr, 28)[0]
        e_phentsize = struct.unpack_from("<H", elf_hdr, 42)[0]
        e_phnum = struct.unpack_from("<H", elf_hdr, 44)[0]
        hdr_end = e_phoff + e_phnum * e_phentsize
    print(f"  ELF hdr end: e_phoff=0x{e_phoff:x}"
          f" phentsize=0x{e_phentsize:x} phnum={e_phnum}"
          f" hdr_end=0x{hdr_end:x}")

    rodata_vaddr = find_section_vaddr(binary, ".rodata")
    rodata_size  = find_section_size(binary, ".rodata")
    if rodata_vaddr is not None and rodata_size is not None:
        rodata_end = rodata_vaddr + rodata_size
        hash_len = rodata_end - txt_vaddr - hdr_end
        print(f"  .rodata: vaddr=0x{rodata_vaddr:x} size=0x{rodata_size:x}"
              f"  .rodata_end=0x{rodata_end:x}"
              f"  hash_len(excl-hdr)={hash_len} (0x{hash_len:x})")
    else:
        hash_len = txt_filesz - hdr_end  # fallback
        print(f"  .rodata not found, using (filesz-hdr)={hash_len}")

    start_offs = txt_offs + hdr_end
    txt_hash = hash_file_range(binary, start_offs, hash_len)
    print(f"  SHA-256: {txt_hash.hex()}")

    # Patch __ipacc_text_size with payload size (excluding headers)
    txt_filesz = hash_len

    # ── 5. Build bp_guard entries ──
    guard_data, num_guards = build_bp_guards(binary)
    if len(guard_data) > guard_sym_size:
        print(f"  WARNING: bp_guard data ({len(guard_data)} bytes) exceeds "
              f"symbol size ({guard_sym_size}), truncating", file=sys.stderr)
        guard_data = guard_data[:guard_sym_size]

    # Pad remaining space with zeros
    if len(guard_data) < guard_sym_size:
        guard_data += b"\x00" * (guard_sym_size - len(guard_data))

    print(f"  Guards: {num_guards} functions, "
          f"{num_guards * GUARD_ENTRY_SIZE} bytes data")

    # ── 6. Patch everything ──
    patch_binary(binary, hash_patch_offs, txt_hash)
    print(f"  PATCH  hash: 32 bytes at 0x{hash_patch_offs:x}")

    size_bytes = struct.pack("<I", txt_filesz)
    patch_binary(binary, size_file_offs, size_bytes)
    print(f"  PATCH  text_size: {txt_filesz} (0x{txt_filesz:x}) "
          f"at 0x{size_file_offs:x}")

    patch_binary(binary, guard_file_offs, guard_data)
    print(f"  PATCH  bp_guards: {len(guard_data)} bytes "
          f"at 0x{guard_file_offs:x}")


if __name__ == "__main__":
    main()
