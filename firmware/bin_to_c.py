#!/usr/bin/env python3
"""Converts a cl65-produced flat binary (bdos.cfg's ROM region, file=%O -
unlike crasm, cl65 emits a raw binary directly, no hex/S-record step) into
a C header with the bytes as a static array, same output shape as
hex_to_c.py's own generated headers so main.c's cpu6502_load() call site
looks identical either way. The load address isn't in the file itself (a
flat binary has no address field at all), so it's a required argument
instead of being inferred.

Usage: bin_to_c.py input.bin load_addr array_name output.h
"""
import sys


def main():
    if len(sys.argv) != 5:
        sys.exit(f"usage: {sys.argv[0]} input.bin load_addr array_name output.h")
    in_path, load_addr_str, array_name, out_path = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
    load_addr = int(load_addr_str, 0)

    with open(in_path, "rb") as f:
        code = f.read()
    if not code:
        sys.exit(f"{in_path}: empty file")

    with open(out_path, "w") as f:
        f.write(f"/* Generated from {in_path} by bin_to_c.py - do not edit by hand. */\n")
        f.write(f"#define {array_name.upper()}_LOAD_ADDR 0x{load_addr:04x}\n")
        f.write(f"#define {array_name.upper()}_LEN {len(code)}\n")
        f.write(f"static const unsigned char {array_name}[{array_name.upper()}_LEN] = {{\n")
        for i in range(0, len(code), 12):
            chunk = code[i:i + 12]
            f.write("\t" + ", ".join(f"0x{b:02x}" for b in chunk) + ",\n")
        f.write("};\n")


if __name__ == "__main__":
    main()
