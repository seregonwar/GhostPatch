# CheatRunner-ng

**PS5 cheat runner with a web dashboard for `ps-game-patch` XML patches, with a GPU DMA backend designed for firmware 14.42 and DMAP-only support for firmware 10.01.**

CheatRunner-ng is a standalone ELF payload: send it to the console loader, open the HTTP dashboard (port **7422**), and it applies patches in the [illusionyy/ps-game-patch](https://github.com/illusionyy/ps-game-patch) format (`bytes`, `bytes32`, `mask`, etc.) to the memory of the running game.

Unlike classic loaders that read/write `.text` through `mdbg` or DMAP, on 14.42 retail code is execute-only (XOM/NPTXO). CheatRunner-ng uses the **GPU**: it maps a shared page visible to the GPU, temporarily rewrites that page's GPU page-table leaf to point at the physical frame of the game page, runs a `PM4 DMA_DATA` copy, and restores the PTE. The CPU process never directly touches the execute-only page. The primary injection path creates a hidden user-special compute queue (`0xC0408121`) and writes `DMA_DATA` + marker packets straight into its GPU ring via the privileged doorbell ioctl (`0xC010811C`), bypassing the `FRAME_OPEN` gate on the older `/dev/gc` `GPU_GC_SUBMIT` path; that legacy path remains as a fallback when the compute queue is unavailable.

> **Status:** parser, planning and build are verified. On a real 14.42 console (`0x14420001`) the direct compute-queue GPU backend initializes, passes **GPU Selftest** (3 alias-PTE read/write rounds, compute-path markers at 0 ms), serves `/api/read`, and applies a test patch through `backend=gpu` without taking the game's gfx-ring ownership. See *Limitations and safety*.

---

## Features

- Detects the running game: PID, TitleID, version (`contentVersion`), executable, main module base and size.
- Recursively scans XML patches in:
  - `/data/CheatRunner-ng/patches/xml_prospero` (primary)
  - `/data/CheatRunner-ng/patches/xml`
  - `/data/CheatRunner-ng/patches` (loose files)
  - `/data/cheatrunner/patches` and `/data/elf-arsenal/patches` (compatibility)
- Lists every `<Metadata>` compatible with TitleID, `AppVer`, `AppElf`, plus its line count.
- **Dry-run**: resolves patterns and verifies memory through the selected backend without writing.
- **Apply**: all-or-nothing writes with backup, read-back verification, and rollback on error.
- Memory backends: **Auto** (DMAP first, GPU fallback if DMAP is unavailable), **GPU DMA**, **DMAP** (CPU/direct map; on 10.01 it also patches execute-only game code through the non-XO DMAP alias, while on 14.42 XO pages stay refused).
- **XO exemption list** panel/API (read-only): reads the kernel exemption list (`0x20A4690`) and shows the running game's authority id and whether it is listed. Writing the list is **disabled**: on 14.42 it is a confirmed dead end and causes a kernel panic.
- Refuses to write to execute-only pages until **Allow writing to execute-only (XO) pages** is checked (to avoid accidental tests).
- **GPU Selftest** with detailed diagnostics: verifies GPU visibility of the transfer/command buffers, logs VMID/root, alias leaf shift, old/new PTE values, physical address, ioctl results/retries, marker latency, and the first differing byte if a copy mismatches.
- **Game monitor** in the log: records when a game process appears/disappears, with PID, TitleID, version, executable, base and size.
- **Network recovery**: if the network becomes inactive under the listener (errno 163, e.g. rest mode/network restart), the server closes the dead socket, waits, and rebinds on the same port without spamming the log.
- Log files in `/data/CheatRunner-ng/cheatrunner.log` (rotated to `.1` above 2 MB) and in the dashboard.

### Supported XML format

The parser is adapted from `ps5upload` (GPLv3) and covers:

- `<TitleID><ID>…</ID></TitleID>` (case-insensitive match)
- `<Metadata Title Name Author Note AppVer AppElf ImageBase>`
- `<Line>`: `byte`, `bytes`, `bytes16`, `bytes32`, `bytes64`, `float32`, `float64`, `utf8`, `utf16`
- `mask`, `mask_*`, `mask_jump32`, `patchCall`, `mask_patchCall`
- `AppVer="mask"`/`"all"` and comma-separated lists
- Explicit `ImageBase` (PS4 default `0x400000`); `ImageBase="0x0"` means an offset from the module base
- Signed decimal or hex `Offset` (e.g. `+16`, `-4`, `0xf80`)

Patches that modify PS5 game `.text` typically use `mask` (pattern scan) and therefore need to read/write XO pages: this is the main use case for the GPU backend.

---

## Build

Requirements:

- WSL/Linux with `make`, `python3`, `clang`/`lld`;
- a **[ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk)** checkout updated with **14.42** support (`crt/kernel.c` must contain `case 0x14420000`) and **10.01** support (`case 0x10010000`), `KERNEL_ADDRESS_DMAP_BASE`, `kernel_proc_getpaddr`.
  - The old local SDK that stops at 13.60 **will not work**: on 14.42 the CRT exits with `-ENOSYS` before reaching `main`.
  - A build of `ps5-payload-dev/sdk` master with `crt1.o` rebuilt was used.
  - `tools/fetch-sdk-1442.sh` automates this: it downloads the prebuilt SDK v0.50 release, clones `ps5-payload-dev/sdk` master, rebuilds `crt1.o`, and installs it with the current `kernel.h`.
  - The same ELF runs on both firmware families: support is selected at runtime from `kernel_get_fw_version()`.

```sh
tools/fetch-sdk-1442.sh "$HOME/ps5-payload-sdk"
export PS5_PAYLOAD_SDK="$HOME/ps5-payload-sdk"
export LLVM_CONFIG=/usr/bin/llvm-config-18   # must match the installed LLVM used by the SDK wrappers
make            # -> build/CheatRunner-ng.elf
make test       # host self-test: parser + engine (synthetic + real XML when present)
make clean
```

Build tested successfully: `build/CheatRunner-ng.elf` (64-bit PIE x86-64 ELF, stripped).

### Building for firmware 10.01

The `0x10010000` (10.01) kernel offsets are already in `ps5-payload-dev/sdk` master, so no source change is needed to target 10.01; a normal build produces an ELF that runs on either 10.01 or 14.42:

```sh
export PS5_PAYLOAD_SDK="$HOME/ps5-payload-sdk"
export LLVM_CONFIG=/usr/bin/llvm-config-18
make VERSION=0.1.0-1001   # -> build/CheatRunner-ng.elf (version string embedded in dashboard/API)
```

On 10.01 the 14.42-only GPU DMA backend is disabled automatically at runtime and the payload uses the DMAP backend only (see *Firmware 10.01 notes* below).

### CI and releases

- `.github/workflows/ci.yml` runs on every push and pull request: host parser/engine tests against the real `ps-game-patch` XML files, dashboard JavaScript syntax check, and a full PS5 ELF build with the 14.42 SDK, uploading the ELF as an artifact.
- `.github/workflows/release.yml` publishes releases in two ways:
  - **Manual from Actions:** open **Actions → Release → Run workflow**, pick the branch, choose a `channel` (`stable`, `beta`, `alpha`, `rc`), optionally enter a `version` and toggle `draft`. Leave `version` empty to auto-increment from the latest stable tag `vX.Y.Z`; for non-stable channels a base version automatically gets `-<channel>.<run_number>` appended (e.g. `0.2.0-beta.12`). The workflow runs the tests, builds the ELF with that version embedded, writes its SHA-256, creates the tag/release, marks non-stable builds as prereleases, and attaches `CheatRunner-ng.elf` and `CheatRunner-ng.elf.sha256`.
  - **Tag push:** pushing a semver tag such as `v0.2.0` (stable) or `v0.2.0-beta.1` (prerelease) runs the same test/build/release pipeline.
- Build version can be overridden locally with `make VERSION=0.2.0` (used by the release workflow so the binary reports the released version).

---

## Console usage

1. Make sure the jailbreak/elfldr is running (on 14.42 use `elfldr` v0.28+ or the one bundled with ElNino).
2. Copy the XML patches, for example:
   ```
   /data/CheatRunner-ng/patches/xml_prospero/<TITLEID>.xml
   ```
   You can copy the files from `ps-game-patch/patches/xml_prospero/` (6 files, 18 Metadata entries, 109 lines at the time of verification).
3. Send `build/CheatRunner-ng.elf` to elfldr (port 9021).
4. Open `http://<PS5-IP>:7422/` from a PC/phone (the port can be changed in `/data/CheatRunner-ng/config.ini` with `port=...`).
5. Launch the game, press **Refresh**, and verify the target information.
6. **First validation**: press **Selftest memoria**. On 14.42 it runs 3 GPU read/write rounds on its own buffer through an alias PTE; on 10.01 it exercises the page-table walk and the DMAP alias read/write (it never touches the game).
7. Pick a patch and press **Dry-run**: it verifies patterns and protections without writing.
8. Only after that, check **Allow writing to execute-only (XO) pages** and press **Apply** (on 10.01, execute-only code pages are writable through the DMAP alias; on 14.42 only the GPU backend can write them, so if the dry-run reports XO writes select **Backend: GPU DMA** / `backend=gpu` before applying).

### Manual diagnostics

From the dashboard (*GPU Diagnostics* section) or via the API:

```sh
curl "http://PS5:7422/api/read?va=0x...&len=64"
curl -X POST "http://PS5:7422/api/write?va=0x...&hex=9090&allow_code=1"
```

Main endpoints:

| Method | Path | Description |
|---|---|---|
| GET | `/api/status` | FW, GPU/DMAP state (`gpuSupported`, `dmap`), running game |
| GET | `/api/patches` | List of XML patches compatible with the running game |
| POST | `/api/apply?file=...&meta=N&dry_run=0/1&allow_code=0/1&backend=auto|gpu|dmap` | Apply one `<Metadata>` entry (`auto` = DMAP first, GPU on 14.42 only) |
| POST | `/api/selftest` | 14.42: GPU DMA test on its own memory; other FW: DMAP/selftest |
| GET | `/api/exempt` | Read the XO exemption list and the running game's authority id/status (read-only; 14.42 offset, `supported:false` on 10.01) |
| POST | `/api/exempt` | Always refused: writing the XO exemption list is disabled |
| GET | `/api/read?va=0x...&len=N&backend=auto|gpu|dmap|mdbg` | Read a game VA (GPU on 14.42; on 10.01 `auto` tries Sony `mdbg` first, then DMAP; `len` up to 65536) |
| POST | `/api/write?va=0x...&hex=...&allow_code=0/1&backend=auto|gpu|dmap` | Write + verification |
| GET | `/api/logs` | Latest log lines |

---

## Firmware 10.01 notes (DMAP-only)

- **Why there is no GPU path**: the GPU DMA backend in `gpu_dma.c`/`gpu_compute.c` is built from 14.42 kernel offsets (GPU VMID records at `data_base+0x2EFA570`, GC softc/owner slots, direct compute queue ioctls `0xC0408121`/`0xC010811C`/`0xC00C810E`, magic tuples) and is only correct on the 14.42 family. On any other firmware `gpu_dma_open()`, `gpu_compute_open()`, `cr_xolist_*()` and `/api/exempt` refuse to run, `/api/status` reports `gpu: "unsupported", gpuSupported:false`, and `backend=gpu` returns an explicit error. This prevents sending 14.42-only ioctls/offsets to a 10.01 kernel.
- **What is used instead**: the DMAP backend in `mem_backend.c`:
  1. `walk_pte()` walks the target process page table using the SDK offsets (`KERNEL_OFFSET_PROC_P_VMSPACE = 0x200`, `VMSPACE_VM_PMAP = 0x2e8`, `pm_pml4/cr3` at `+0x20/+0x28`; for 10.01 these match the SDK's `KERNEL_OFFSET_VMSPACE_VM_PMAP = 0x2e8`).
  2. `dmap_page_safe()` checks the process PTE and the direct-map alias PTE. On 10.01 a process PTE with the XO bit (1<<58) is allowed through the alias when the alias PTE itself is not XO; on 14.42 process-XO pages remain refused because direct-map access traps there.
  3. Data is copied via `kernel_copyin`/`kernel_copyout` on `KERNEL_ADDRESS_DMAP_BASE + physical_address`, with the DMAP base derived at payload start by the SDK CRT (works on 10.01).
- **Kernel offsets** used on 10.01 come from `ps5-payload-dev/sdk` master `case 0x10010000` (`ALLPROC +0x2765D70`, `ROOTVNODE +0x2FA3510`, `SECURITY_FLAGS +0x0D79064`, `BUS_DATA_DEVICES +0x1F65718`, `VMSPACE_P_ROOT 0x1d0`, `VMSPACE_VM_PMAP 0x2e8`); the self-jailbreak (`privilege.c`), module lookup (`kproc+0x3e8` dynlib list) and target resolution use the same SDK helpers.
- **Patch compatibility on 10.01**: data patches and code patches both work. Data goes through the DMAP alias; code on process-XO pages is written through the same non-XO DMAP alias. Verified on hardware against `PPSA06980` `01.000.000`: Master Code (2 caves + 2 hooks, 4 XO writes) was applied through DMAP and the patched hook/cave bytes read back identically while the game kept running; No Cooldown and Inf Money planned correctly in dry-run. The engine still requires **Allow writing to execute-only (XO) pages** for XO targets and reports the XO-write count in dry-run/apply results.
- **Reading execute-only pages (mdbg)**: `/api/read` accepts `backend=mdbg`, which calls the SDK's `mdbg_copyout()` (Sony's debug memory-read syscall, temporarily using the coredump authid + full caps and restoring them). On 10.01 `auto` tries `mdbg` first and only falls back to DMAP if it fails, so `/api/read` can be used to dump the decrypted game module; DMAP can also read process-XO pages through the alias on 10.01. `backend=mdbg` is read-only and rejected for writes.
- **Selftest on 10.01**: `POST /api/selftest` runs a DMAP self-test on the payload's own buffer (PTE walk + DMAP alias read/write + readback), which validates the exact primitives patches use without touching the game.
- **Exemption list**: `0x20A4690` is a 14.42 offset, so on 10.01 `/api/exempt` returns `supported:false` and does not read it.

> Status: the 10.01 build compiles with the SDK master CRT (`case 0x10010000`), passes the host tests, and has been exercised on a physical 10.01 console: PTE probing, DMAP writes to execute-only game text, and a full Master Code apply (5 writes, 4 on XO pages) on `PPSA06980` `01.000.000` all succeeded. Run **Selftest memoria** first and use **Dry-run** before applying patches.

---

## Firmware 14.42 notes (statically verified)

- Kernel 14.42: `r231233/releases/14.42 Dec 10 2026 11:49:12`, build `J04049958`.
- Offsets unchanged compared with 14.22/14.23:
  - `pager_table`: `DATA_BASE + 0xE13E00`
  - `GPU_RECORDS`: `DATA_BASE + 0x2EFA570` (0x100-byte record per VMID; GPU root at `record+0x38`)
  - `xolist` (`auth sm sx`): `DATA_BASE + 0x20A4690` (u32 count, then u64 ids)
  - `VMSPACE_VMID`: `0x1EC`; `VMSPACE_VM_PMAP`: `0x2E8`; `PROC_P_VMSPACE`: `0x200`
  - `SHELLCORE_AUTHID`: `0x4801000000000013`
- GPU PTE: bit 0 `VALID`, bit 5 (`0x20`) READ, bit 6 (`0x40`) WRITE, bit 54 leaf, bit 56 "more" (8 KiB table at `+0x800`). The physical frame number occupies bits 12..47; bits 48..63 are mapping attributes (the console sets bit 50 on its GPU mappings), so GPU/CPU physical-address validation masks off the attribute bits while leaf rewrites preserve the proven replacement behavior.
- In `vm_map_protect`, the kernel refuses `GPU_W` on pager-backed XO pages; CheatRunner-ng works around this by **never calling mprotect on the game page**, instead rewriting the leaf in its own GPU page table via `kernel_copyin` (the same technique ElNino uses for `security_flags`).
- Compute-queue injection uses `/dev/gc` queue magic set 1 (`0x0769c766/0x72e8e3c1/0xdb72af28/0xd245ed58`), which the kernel maps to the hidden HQD tuple `(me=2, pipe=3, queue=4, param=0x14)`. It allocates a 16 KiB PQ ring (`ring_code=0xc`), an RPTR report page and a 4 KiB EOP ring in a 64 KiB GPU-visible shm mapping, saves/clears/restores the softc GC queue-creation owner (`softc+0x41338`) around create/destroy, and only rings the doorbell after the ring bytes are cache-flushed. Each batch is an ACB-style `DMA_DATA` followed by an 8-dword `RELEASE_MEM` cache-flush marker (action `0x14`, event index 5, gcr `0x703`, data_sel 1). The queue is destroyed/recreated if the ring approaches its end so the doorbell WPTR never reaches `0x1000` (which the kernel rejects).
- Every stage-2 `/dev/gc` ioctl also enters the kernel's `own_gfx_ring` gate (`softc+0x412b8`). After every queue-create/doorbell/destroy (and every legacy submit) CheatRunner-ng immediately calls ioctl `0xC0048116` (the same `gc_imdone_main` release GnmDriver uses), and it closes the GPU session when idle, so the payload never leaves a game sleeping on `other process uses gfx`. Kernel GC structure addresses are computed relative to `KERNEL_ADDRESS_DATA_BASE`, which also handles the `0x14420001` build stamp and any boot-time kernel slide.
- Selftest and `/api/read` have been verified against a running game, and an XML test patch applied with `backend=gpu` writes/verifies a game page without blocking the game's gfx ownership. On a GPU timeout the PTE is left untouched and the payload reports `GPU fatal: restart the PS5`.

### Alternative: exemption list

The XO exemption list is still present and unchanged (`0x20A4690`), and CheatRunner-ng can read it to show the running game's authority id and whether it is listed. **Writing to the list is disabled**: on 14.42 it is a confirmed dead end and causes a kernel panic. The `POST /api/exempt` route returns an error and the dashboard has no Add/Remove controls.

---

## Limitations and safety

- First version focused on **XML patches** and the **main module** (`eboot.bin` / `tllr-boot.bin`); `.prx`/`.sprx` modules are not yet supported as targets (module `AppElf` is refused).
- No persistent autoload or combined multi-patch selection: each `<Metadata>` entry is applied individually.
- GPU writes to XO `.text` are experimental: always run **GPU Selftest** and **Dry-run**; keep a console restart ready.
- Modifying GPU PTEs is delicate: an unexpected error can cause a kernel panic. The process always uses fresh GPU leaves (never reused) and restores the leaf after every transfer.
- It is not a jailbreak or exploit: it requires an already jailbroken console and an active loader.
- Back up your save files before using cheats.

---

## Layout

```
src/
  game_patch.c/h     PS-Game-Patch XML parser (from ps5upload, GPLv3)
  patch_engine.c/h   pattern resolution, conflicts, apply/rollback
  gpu_dma.c/h        GPU DMA via alias PTE + /dev/gc (14.42)
  gpu_compute.c/h    direct user-special compute queue ring/doorbell injector
  mem_backend.c/h    process PTE inspection and DMAP fallback (10.01 allows XO game pages via the non-XO alias; 14.42 refuses XO)
  xolist.c/h         XO exemption list reader (read-only) + SELF/authid parser
  target.c/h         game, PID, module, version detection
  web.c/h            HTTP server + JSON API
  cr_log.c/h         console/file/tail logging
  main.c
web/index.html       dashboard
tools/gen_web.py     embed dashboard
tools/fetch-sdk-1442.sh  build a 14.42-capable payload SDK
tools/selftest.c     host self-test
.github/workflows/   CI (push/PR) and release (v* tags)
```

## Credits and license

- XML parser adapted from [phantomptr/ps5upload](https://github.com/phantomptr/ps5upload) (`payload/src/game_patch.c`).
- GPU DMA research: [BreadJS/elnino](https://github.com/BreadJS/elnino), [cragson/ps5-hen](https://github.com/cragson/ps5-hen), [EchoStretch/ps5-app-dumper](https://github.com/EchoStretch/ps5-app-dumper) (`gpuwalk.h`, `gpuall.c`).
- Patch format: [illusionyy/ps-game-patch](https://github.com/illusionyy/ps-game-patch).
- Project distributed under **GNU GPL v3.0** (see `LICENSE`).
