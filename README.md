# Sony ILME-FX3 (Ver. 7.02) Open-Gate & 3:2 Playback Research

> **WARNING — OFFLINE EMULATION RESEARCH ONLY (DO NOT FLASH)**
>
> The permanent-plugin prototype in `emu/` (`libopengate.c`) has **only been verified in offline Unicorn AArch64 CPU emulation** against unpacked Sony FX3 7.02 firmware images. **Do not write anything to your FX3's flash (`nflasha15` / `nflasha5`)** until a physical hardware recovery / eMMC backup path (Sony 15-pin Multi UART + RP2040) is proven on real FX3 hardware.
>
> For **safe, volatile RAM-only open gate + in-camera 3:2 playback today** (battery pull restores 100% stock), use [ArcaneLantern/fx3-open-gate-test](https://github.com/ArcaneLantern/fx3-open-gate-test) and our hardware-verified 3:2 playback fix in [PR #12](https://github.com/ArcaneLantern/fx3-open-gate-test/pull/12).

## What is in this repo
**Source code and documentation only** — zero Sony proprietary binaries or firmware files are included.

1. **[MAP.md](MAP.md)** — Static/runtime architectural map of Sony ILME-FX3 Ver. 7.02 (`im.elf`, `libIMDB.so`, `libtestcmd_scn.so`, `libsencore.so`, `appFw.so`, `av-cam.bin`, `cpapp-b.bin`, `libmpr.so`, and `DmmCfg.bin`), including:
   - Hardware-proven cold+warm boot hook: `libIMDB.so` slot `[51]` (`libInfraGetVersion.so`, `id=0x32f`), confirmed in live FX3 `/proc/snsc_boot_time` at `400.811 ms` (`Ir 094_res_all` warm resume) with 100% passthrough to untouched stock `/usr/lib/libInfraGetVersion.so` + detached background `pthread` worker.
   - Root-cause trace and hardware-verified 7-instruction fix (`avdec32_fx3_v1`) for in-camera 3:2 (`3840×2560`) 10-bit playback on FX3 7.02.
2. **[playback_fix/](playback_fix/)** — Generator, ARM64 machine-code emulator, and ELF E2E test harness for **`avdec32_fx3_v1`** (hardware-verified on physical ILME-FX3 7.02 for XAVC HS 4K 10-bit HEVC, XAVC S-I 4K 10-bit All-Intra 4:2:2, and stock 16:9 clips; submitted upstream in [ArcaneLantern/fx3-open-gate-test#12](https://github.com/ArcaneLantern/fx3-open-gate-test/pull/12)).
3. **[emu/](emu/)** — Offline-emulated permanent-plugin prototype (`/usr/lib/libopengate.so`, ~46 KB freestanding AArch64):
   - Hooks `libIMDB.so` slot `[51]` (`id=0x32f`, 100% passthrough to untouched `/usr/lib/libInfraGetVersion.so` + detached `pthread` readiness worker) without modifying any core Sony binary on disk (`appFw.so`, `av-cam.bin`, `cpapp-b.bin`, `libmpr.so` remain 100% stock on flash and are patched in RAM at boot).
   - Integrates all 598 sites / 38 guards: `L5 + L16 + L19v2 + S16 + I19` + `avdec32_fx3_v1` (with full-stream `/proc/self/maps`, cached `/dev/mem` writes, 64-byte CP DMA read cache, and VIPT color-aligned `mmap` + `CTR_EL0` + `dc cvau`/`ic ivau` I-cache maintenance) — **3-mode `reconcile()` round-trip verified live on physical FX3 7.02 silicon (RAM-only, 0 flash writes, 4.58 s)**.
   - 3 modes: `OFF (0)`, `OPEN_GATE_4K (1)` (3:2 recording + 3:2 playback), and `PLAYBACK_ONLY (2)` (stock 16:9 / 60p / 120p / S&Q recording with 3:2 playback active).
   - SD/CFexpress boot override markers: `OPENGATE.OFF` (highest priority emergency stock boot) > `OPENGATE.PB` > `OPENGATE.ON` > persisted `/setting/open_gate.dat`.
   - **`emu/run_fx3_emu.py`** runs **19/19 Unicorn AArch64 emulation checks** (including C1 1.5 s Photo-mode hold toggle + FX3 red Tally LED blink feedback via `InfraInput::GetPhyKeyStatusCache` + `0x905d0046`) against your own locally unpacked FX3 7.02 firmware images (`im.elf`, `libIMDB.so`, `appFw.so`, `cpapp-b.bin`, `av-cam.bin`, `libmpr.so`).

## Reproducing the offline Unicorn emulation
Supply your own locally decrypted/unpacked FX3 7.02 `BODYDATA.DAT` (via `fwtool.py`) and a sibling clone of `ArcaneLantern/fx3-open-gate-test`:

```bash
python3 -m venv .venv && .venv/bin/pip install unicorn pyelftools ziglang
export FX3_UNPACKED_DIR=/path/to/unpacked/firmware.tar_unpacked/0700_part_image/dev
export FX3_KIT_DIR=/path/to/fx3-open-gate-test

.venv/bin/python emu/gen_sites.py
.venv/bin/python -m ziglang cc -target aarch64-linux-gnu -std=gnu11 -O2 -Wall -Wextra -Werror \
  -fPIC -shared -fvisibility=hidden -nostdlib -ffreestanding \
  -fno-stack-protector -fno-builtin -fno-asynchronous-unwind-tables \
  -Wl,-soname,libopengate.so -Wl,-z,max-page-size=4096 \
  emu/libopengate.c -o emu/build/libopengate.so
.venv/bin/python emu/run_fx3_emu.py
```

## Credits
Built on [ArcaneLantern/fx3-open-gate-test](https://github.com/ArcaneLantern/fx3-open-gate-test) and [ma1co/Sony-PMCA-RE](https://github.com/ma1co/Sony-PMCA-RE).
