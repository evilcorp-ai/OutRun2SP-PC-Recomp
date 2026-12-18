# Architecture Specification — OutRun 2 SP SDX (Sega Lindbergh) PC Recomp

## 1. Target Binary Profile (`Jennifer`)

- **Platform:** Sega Lindbergh Yellow (x86-32 Linux, non-PIE `ET_EXEC`)
- **Entry Point:** `0x0804d668` (`_start`), `main` at `0x0804d822`
- **Virtual Memory Segments (`PT_LOAD`):**
  - Segment 0 (RX): `0x08048000` .. `0x081fbd10` (`filesz = 0x1b3d10`, `.init`, `.plt`, `.text`, `PSFD00`, `.fini`, `.rodata`, `.eh_frame`)
  - Segment 1 (RW): `0x081fcd20` .. `0x0896aec0` (`filesz = 0x675ac`, `memsz = 0x76e1a0`, `.data`, `.ctors`, `.dtors`, `.got`, `.bss`)
- **Dynamic Imports (`.rel.plt`):**
  - OpenGL / GLU / GLUT (`134` symbols)
  - Sega Audio API `SEGAAPI_*` (`27` symbols) + `kswap_collect` (`1` symbol)
  - POSIX Threads & Semaphores (`22` symbols)
  - libc / libm / GCC 3.3 `libstdc++.so.5` (`~130` symbols)
- **Copy Relocations (`.rel.dyn`):**
  - `22` entries (`21` `R_386_COPY` globals including `stderr`, EAX GUIDs, `glutBitmap9By15`, libstdc++ RTTI vtables, plus `__gmon_start__`).
- **Privileged Hardware I/O (`in` / `out`):**
  - Strictly isolated to `amDipsw*` (4 functions) and `amDongle*` (4 functions), all intercepted via manifest hooks.

## 2. Guest 32-bit Virtual Address Space on Win64

The Win64 runtime reserves a contiguous **4 GiB** address window (`VirtualAlloc(NULL, 0x100000000ULL, MEM_RESERVE, PAGE_NOACCESS)`) with base pointer `g_mem`.
Any 32-bit guest virtual address `va` (`uint32_t`) maps directly to `g_mem + (uint64_t)va`.

| Guest Address Range | Purpose |
|---|---|
| `0x08048000 .. 0x0896B000` | ELF `PT_LOAD` RX/RW image + `.bss` |
| `0x09000000 .. 0x09010000` | Synthetic PLT / import / `R_386_COPY` / `FILE*` / vtable stubs |
| `0x10000000 .. 0x28000000` | 384 MiB Guest Heap (`guest_malloc` / `guest_free` / `guest_realloc`) |
| `0x7F000000 .. 0x7FFF0000` | 15 MiB Main Thread Guest Stack (+ per-thread stacks below `0x7E000000`) |

Unmapped reads/writes immediately trigger a Windows `EXCEPTION_ACCESS_VIOLATION` inside the 4 GiB reservation, giving exact failing guest VA diagnostics.

## 3. Static Recompiler Design (`tools/recomp/`)

1. **`elf_loader.py`** parses sections, `.symtab` (`STT_FUNC` + zero-size labels), non-padding code gaps in `.text`, and the `.plt`/`.rel.plt` import table.
2. **`lifter.py`** translates all 183 observed x86-32 mnemonics (GPR/flags, branches/switches, string ops, 44 x87 FPU instructions, SSE/SSE2, and MMX in `PSFD00`) into clean C11 operating on `RecompContext* ctx`.
   - Every function uses its unique hex VA (`fn_0804d822`) to avoid collisions between `STB_LOCAL` symbols.
   - Manifest-listed hooks emit thin wrappers calling `hook_<name>(ctx)`.
3. **`codegen.py`** shards lifted functions across ~80–100 C translation units (`generated/recomp_000.c`..`recomp_NNN.c`) for fast parallel Ninja/MSVC builds.

## 4. Shader Transpiler (`tools/shaders/transpiler.py`)

`Jennifer` ships 284 `!!VP2.0` vertex programs (`shader/vs/*.vp`) and 18 `!!ARBfp1.0` / `NV_fragment_program2` fragment programs (`shader/fs/*.fp`). The transpiler converts assembly registers, swizzles, write masks, condition codes, and instructions into GLSL 330 core shaders (`generated/shaders/vs/*.glsl`, `generated/shaders/fs/*.glsl`).

## 5. Roadmap

- **Milestone 1 (Current):** Legal asset importer, ELF audit, full x86-32 → C static recompiler, VP2.0/ARBfp1.0 → GLSL transpiler, Win64 runtime core + shims, automated test suite, and initial `.ctors` / `main()` boot trace.
- **Milestone 2:** Live OpenGL + GLSL 330 shader pipeline rendering, Win32/SDL/XInput wheel & controller input mapped to `amJvs*`, and WASAPI `SEGAAPI` audio mixing.
- **Milestone 3:** Full gameplay stability through attract mode, race, stages, CRI Sofdec FMV playback, and force-feedback support.
- **Milestone 4:** High-resolution rendering enhancements, aspect ratio/widescreen tweaks, LAN multiplayer over WinSock2, and release packaging.
