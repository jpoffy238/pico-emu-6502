#!/usr/bin/env python3
"""Converts a crasm-produced Intel HEX file (":LLAAAATT[DD...]CC" records -
crasm only emits HEX or Motorola S-record, never a flat binary, unlike
z80-asm) into a C header with the bytes as a static array, so main.c can
load a program without needing a filesystem on the Pico. Mirrors
pico-emu-z80/firmware/z80bin_to_c.py's role, just for this different input
format.

Only type 00 (data) and 01 (EOF) records are handled - crasm, targeting a
plain 6502/6800/Z80 16-bit address space, never emits the extended-address
record types (02/04) a linear 32-bit-address tool would need.

Usage: hex_to_c.py input.hex array_name output.h
"""
import sys


def parse_records(text):
    records = []
    for line in text.splitlines():
        line = line.strip()
        if not line:
            continue
        if not line.startswith(":"):
            sys.exit(f"bad record (missing ':'): {line!r}")
        data = bytes.fromhex(line[1:])
        length, addr_hi, addr_lo, record_type = data[0], data[1], data[2], data[3]
        payload = data[4:4 + length]
        checksum = data[4 + length]
        computed = (-(sum(data[:4 + length]))) & 0xFF
        if computed != checksum:
            sys.exit(f"bad checksum in record {line!r}: expected {checksum:02x}, got {computed:02x}")
        address = (addr_hi << 8) | addr_lo
        records.append((record_type, address, payload))
    return records


def main():
    if len(sys.argv) != 4:
        sys.exit(f"usage: {sys.argv[0]} input.hex array_name output.h")
    in_path, array_name, out_path = sys.argv[1], sys.argv[2], sys.argv[3]

    with open(in_path) as f:
        records = parse_records(f.read())

    data_records = [(addr, payload) for (rtype, addr, payload) in records if rtype == 0x00]
    if not data_records:
        sys.exit(f"{in_path}: no data records found")

    load_addr = min(addr for addr, _ in data_records)
    end_addr = max(addr + len(payload) for addr, payload in data_records)

    # Zero-fill any gap between records, same simplifying assumption
    # z80bin_to_c.py makes - fine as long as the gap stays small, which
    # each of this project's own .asm files' address layout was chosen
    # to guarantee (see the firmware Makefile's own comments).
    code = bytearray(end_addr - load_addr)
    for addr, payload in data_records:
        offset = addr - load_addr
        code[offset:offset + len(payload)] = payload

    with open(out_path, "w") as f:
        f.write(f"/* Generated from {in_path} by hex_to_c.py - do not edit by hand. */\n")
        f.write(f"#define {array_name.upper()}_LOAD_ADDR 0x{load_addr:04x}\n")
        f.write(f"#define {array_name.upper()}_LEN {len(code)}\n")
        f.write(f"static const unsigned char {array_name}[{array_name.upper()}_LEN] = {{\n")
        for i in range(0, len(code), 12):
            chunk = code[i:i + 12]
            f.write("\t" + ", ".join(f"0x{b:02x}" for b in chunk) + ",\n")
        f.write("};\n")


if __name__ == "__main__":
    main()
