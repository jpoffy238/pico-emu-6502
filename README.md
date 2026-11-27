# pico-emu-6502

A port of the Java `simpleCPU` project's 6502 core to run on real Raspberry Pi Pico
hardware. Pure C, built with plain Makefiles - no CMake, no Maven.

## Status

Bootstrap stage only, following the same build order the original Java 6502 module itself
was built in: memory/bus model, then fetch/decode + a way to load code, then the single
most basic instruction (`LDA`) across all of its real addressing modes, before any other
instruction family.

- `include/cpu6502.h` / `src/cpu6502.c` - the `Cpu6502` register struct, `cpu6502_reset`/
  `cpu6502_step`, the eight addressing-mode resolvers `LDA` uses (Immediate, Zero Page,
  Zero Page,X, Absolute, Absolute,X, Absolute,Y, (Indirect,X), (Indirect,Y)), and `LDA`
  itself (opcodes `$A9/$A5/$B5/$AD/$BD/$B9/$A1/$B1`).
- `common/` - the `pico-emu-common` submodule (bus/device/RAM - CPU-independent code shared
  with the eventual `pico-emu-z80`).
- `test/test_cpu6502.c` - host-side tests (`make test`, plain native `gcc`, no Pico SDK)
  covering every addressing mode including the zero-page-wraparound and page-crossing
  quirks, plus the illegal-opcode stop condition.

## Not done yet

Every other instruction family, interrupts/NMI, cycle-accurate timing, and any real Pico
hardware bring-up - see `common/README.md` for why hardware bring-up is a separate,
not-yet-started step.

## Submodule note

`common`'s `.gitmodules` URL currently points at a local filesystem path
(`/home/jpoffen/git/pico-emu-common`) since neither repo has a remote yet. Cloning or
updating this submodule locally needs `git -c protocol.file.allow=always submodule update
--init` (modern git disables the plain `file://` transport by default). Once both repos are
pushed somewhere real, repoint the URL in `.gitmodules` and run `git submodule sync`.

## Building and testing

```
make test
```
