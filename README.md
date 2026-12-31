# GhostPatch

**GhostPatch** is a PS5 memory-patching payload and web dashboard for
[ps-game-patch](https://github.com/illusionyy/ps-game-patch) XML files. It
detects the running game, resolves patches, and applies or dry-runs them with
backends tailored to the console firmware:

- **Firmware 14.42 (`0x14420000`)** - GPU DMA (direct MMIO compute-queue
  ring, with legacy `/dev/gc` fallback) and DMAP (CPU direct-map) backends.
  GPU is opt-in; DMAP is used for normal memory and safely refuses
  execute-only pages.
- **Firmware 10.01 (`0x10010000`)** — DMAP backend only. On 10.01 the DMAP
  alias of a process execute-only page is non-XO, so code patches can be
  applied through DMAP without the 14.42 GPU stack.

GhostPatch is a standalone ELF payload with an embedded HTTP server. Deploy it
with an ELF loader, open the dashboard on port `7422`, and manage patches from
a browser or the JSON API.

> GhostPatch was previously named **CheatRunner-ng**. The payload file is now
> `GhostPatch.elf`, the default data directory is `/data/GhostPatch`, and a
> legacy `/data/CheatRunner-ng/patches` tree plus legacy `config.ini` are still
> scanned for compatibility.

---

## Key features

- **Running-game detection** — PID, TitleID, content version, executable path,
  main module base and size; changes are recorded by the built-in monitor.
- **XML patch discovery** — recursively scans the patch directories for
  matching TitleID XML files and lists every compatible `<Metadata>` entry.
- **Dry-run and apply** — pattern resolution, conflict checks, all-or-nothing
  writes with backup/read-back verification, and rollback on error.
- **Memory backends**:
  - **Auto** — DMAP first; on 10.01 code patches use the non-XO DMAP alias; on
    14.42 XO pages are refused and the GPU backend is selected explicitly.
  - **DMAP** — `kernel_copyin`/`kernel_copyout` through the kernel direct map.
    Supports XO code pages only on 10.01, where the DMAP alias is non-XO.
  - **GPU DMA** - 14.42-only backend. Rewrites a fresh GPU page-table leaf to
    the target frame, copies via `PM4 DMA_DATA`, and restores the leaf. The
    primary path programs a hidden user-special compute HQD directly through
    the kernel's GC MMIO/MQD/doorbell mappings (no `/dev/gc` open, no game
    reset); the legacy `/dev/gc` compute-queue and `GPU_GC_SUBMIT` paths
    remain as fallback when the GPU is idle.
  - **mdbg** — read-only debug memory reads (`/api/read` only). Used on 10.01
    Auto reads; rejected for writes and patch application.
- **XO page protection** — writes to execute-only pages require an explicit
  confirmation (`allow_code=1` or the dashboard checkbox) and report the
  number of XO writes in dry-run/apply results.
- **Memory diagnostics** — PTE/DMAP probing (`/api/xoprobe`), DMAP selftest,
  GPU selftest, address read/write, and read-only kernel-text diagnostics
  (`/api/kprobe`).
- **XO exemption list** — read-only viewer for the 14.42 kernel exemption
  list. Writing is intentionally disabled because it is a confirmed dead end
  and causes a kernel panic.
- **Network recovery** — handles PS5 network-inactive errors (errno 163) by
  closing the listener and rebinding when the network returns.
- **Rotation logging** — console logs plus `/data/GhostPatch/ghostpatch.log`
  (rotated to `.1` above 2 MiB).

---

## Firmware and backend behavior

### Firmware 10.01

10.01 uses the DMAP backend only; the 14.42 GPU ioctls and kernel offsets are
disabled at runtime (`gpuSupported:false`).

On 10.01 a game process page can have the XO bit (bit 58) set in its process
PTE while the kernel direct-map alias of the same physical frame does not.
GhostPatch verifies both PTEs and permits a process-XO write through DMAP only
when the direct-map alias itself is not XO. This is the verified hardware
behavior on 10.01.

`/api/read` Auto tries Sony's `mdbg` debug read first (useful for reading
execute-only code pages) and falls back to DMAP. Use `backend=mdbg` or
`backend=dmap` to request a specific path.

### Firmware 14.42

The 14.42 kernel enables **NPTXO**. Static analysis of the decrypted 14.42 PUP
(kernel build `J04049958` and the hypervisor) shows that userland
execute-only/text-container guest-physical pages are marked with the XO
attribute in the hypervisor's **nested page tables** (`npt_xo.cpp`,
`NPTXO_LOAD_AREA_MAP`/`NPTXO_LOAD_AREA_UNMAP`, `MAP_FLAG_RESERVED_FOR_XO`).
Consequences:

- The guest direct-map PTE can look non-XO while the underlying nested PTE is
  XO. A DMAP access then still faults at nested-page-table level because the
  restriction applies to the guest-physical page, not just the process PTE.
- Therefore the 10.01 DMAP-XO bypass is **not enabled on 14.42**.
  `cr_dmap_xo_capable()` and `/api/status` (`dmapXo`) are true only for 10.01.
- DMAP works on 14.42 for non-XO pages (data and ordinary readable/writable
  mappings) and is the default Auto backend. XO pages are refused before any
  DMAP write is attempted.
- For XO text patches on 14.42, select **Backend: GPU DMA** explicitly
  (`backend=gpu`). Auto never opens `/dev/gc` while DMAP is available.

The 14.42 GPU backend has two paths:

1. **Direct MMIO HQD (primary).** GhostPatch selects a free hidden HQD slot
   (magic slots 60/61), snapshots the driver's preallocated MQD page for that
   slot, builds the 4 KiB MQD image with the same tables the queue-create
   handler uses, and programs the CP/HQD registers through the kernel's GC
   MMIO aperture (`qword_3FDA538`) and doorbell pointer (`qword_3DB1BF8`). It
   verifies `CP_HQD_ACTIVE` is clear before activation, uses the game's GPU
   VMID only for its own ring/rptr/EOP mappings, and tears the queue down
   with the driver's dequeue sequence before restoring the MQD snapshot. It
   **never opens `/dev/gc`** and never touches the game's GC context, gfx
   ownership or primary rings. GC client processes are briefly paused with
   `SIGSTOP` only while the shared `GRBM_GFX_CNTL` selector is being written
   and are resumed before the DMA runs. This is the path intended for XO text
   patches while a game is running.
2. **Legacy `/dev/gc` fallback.** Only if the direct queue is unavailable and
   the caller allows a device open: GhostPatch stops the game and waits for
   `GRBM_STATUS.GUI_ACTIVE` to clear, refuses the open if it does not drain,
   temporarily switches to the non-reset GC authid class for `gc_open`, then
   uses the GC queue ioctls or `GPU_GC_SUBMIT`. It releases the gfx-ring
   ownership after every ioctl and detaches its context before closing
   `/dev/gc`, restoring the remaining game owner.

### XO exemption list

On 14.42 the kernel exemption list is readable through `/api/exempt` and the
dashboard; it reports the list entries plus the running game's authority ID
and whether it is present. **Writes are disabled** — `POST /api/exempt`
always returns an error and there are no add/remove controls. On firmware
other than 14.42 the endpoint reports `supported:false` because the list
offset is 14.42-specific.

---

## Supported XML format

The parser is based on the `ps-game-patch` / `ps5upload` format and supports:

- `<TitleID><ID>...</ID></TitleID>` (case-insensitive matching)
- `<Metadata Title Name Author Note AppVer AppElf ImageBase>`
- `<Line>` types: `byte`, `bytes`, `bytes16`, `bytes32`, `bytes64`, `float32`,
  `float64`, `utf8`, `utf16`
- `mask`, `mask_*`, `mask_jump32`, `patchCall`, `mask_patchCall`
- `AppVer="mask"` / `"all"` and comma-separated version lists
- Explicit `ImageBase` (PS4 default `0x400000`); `ImageBase="0x0"` means an
  offset from the module base
- Signed decimal or hexadecimal `Offset` values (`+16`, `-4`, `0xf80`)

Only the main executable (`eboot.bin` / `tllr-boot.bin`) is supported; module
`AppElf` patches are listed but marked incompatible.

Patch files are read from these directories (first existing match wins for the
dashboard hint; all are scanned):

1. `/data/GhostPatch/patches` (requires `xml_prospero/` and `xml/` subfolders
   or loose XML files)
2. `/data/CheatRunner-ng/patches` (legacy compatibility)
3. `/data/cheatrunner/patches` (legacy compatibility)
4. `/data/elf-arsenal/patches` (legacy compatibility)

---

## Build

Requirements:

- Linux or WSL with `make`, `python3`, `bash`, and `clang`/`lld`;
- a [ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk) checkout
  containing firmware **14.42** (`crt/kernel.c` case `0x14420000`) and
  **10.01** (`case 0x10010000`) support, `KERNEL_ADDRESS_DMAP_BASE`, and
  `kernel_proc_getpaddr`.

`tools/fetch-sdk-1442.sh` automates setting up a working SDK tree: it
downloads the prebuilt v0.50 SDK, clones the rolling SDK master, rebuilds
`crt1.o`, and installs it with the current `kernel.h`.

```sh
tools/fetch-sdk-1442.sh "$HOME/ps5-payload-sdk"
export PS5_PAYLOAD_SDK="$HOME/ps5-payload-sdk"
export LLVM_CONFIG=/usr/bin/llvm-config-18   # match the installed LLVM
make clean
make                                        # -> build/GhostPatch.elf
make test                                   # host parser + planning selftest
```

Embed a version string in the dashboard/API:

```sh
make VERSION=0.2.0                          # -> build/GhostPatch.elf
```

### CI and releases

- **CI** (`.github/workflows/ci.yml`) runs on pushes and pull requests:
  host parser/engine tests against the `ps-game-patch` XML fixtures,
  dashboard JavaScript syntax validation, and a full PS5 ELF build with the
  SDK. The ELF and SHA-256 are uploaded as the `GhostPatch-elf` artifact.
- **Release** (`.github/workflows/release.yml`) supports both:
  - **Manual dispatch** — choose `channel` (`stable`, `beta`, `alpha`, `rc`),
    optional `version`, and `draft`. If `version` is empty, the workflow
    increments the patch component of the latest stable tag
    (`vX.Y.Z`); non-stable channels append `-<channel>.<run_number>` (for
    example `0.2.0-beta.12`). For an explicit version, stable channels reject
    prerelease suffixes; non-stable channels append the channel suffix when
    absent and require a matching `-<channel>` suffix otherwise.
  - **Tag push** — pushing a semver tag such as `v0.2.0` (stable) or
    `v0.2.0-beta.1` (prerelease) runs the same test/build/release pipeline.
  - Releases are marked prerelease for non-stable builds and attach
    `GhostPatch.elf` and `GhostPatch.elf.sha256`.

---

## Console usage

1. Start the jailbreak/ELF loader. On 14.42 use `elfldr` v0.28+ or the loader
   bundled with ElNino.
2. Copy patch files to the console, for example:
   ```text
   /data/GhostPatch/patches/xml_prospero/<TITLEID>.xml
   ```
   Old files under `/data/CheatRunner-ng/patches` continue to be discovered.
3. Send `build/GhostPatch.elf` to elfldr on port `9021`, for example:
   ```sh
   timeout 5 nc <PS5-IP> 9021 < build/GhostPatch.elf
   ```
4. Open `http://<PS5-IP>:7422/` in a browser. The port can be changed in
   `/data/GhostPatch/config.ini` with `port=...` (legacy
   `/data/CheatRunner-ng/config.ini` is accepted as fallback).
5. Launch the game, press **Aggiorna** (Refresh), and verify the target
   information.
6. Run **Selftest memoria** once. On both 10.01 and 14.42 the default selftest
   exercises the page-table walk and DMAP alias read/write on GhostPatch's own
   buffer and never touches the game. On 14.42, `POST /api/selftest?backend=gpu`
   opts into the GPU DMA selftest.
7. Pick a patch and run **Dry-run** first. It verifies target protection,
   pattern matches, and XO-write counts without writing.
8. Enable **Consenti scrittura su pagine execute-only (XO)** only when you
   intend to patch XO pages, then choose **Applica**. On 14.42 select
   **Backend: GPU DMA** for XO text patches; on 10.01 DMAP handles them.

---

## HTTP API

The server listens on `0.0.0.0:7422` by default (or the next free port in
`7422..7431`). Responses are JSON. `GET /` serves the dashboard.

| Method | Path | Description |
|---|---|---|
| GET | `/api/status` | Firmware, `gpuSupported`, `gpu`, `gpuFatal`, `dmap`, `dmapXo`, running game info, build version |
| GET | `/api/patches` | Compatible `<Metadata>` entries for the running game, with source file and compatibility flags |
| POST | `/api/apply?file=...&meta=N&dry_run=0/1&allow_code=0/1&backend=auto\|gpu\|dmap&verbose=0/1` | Validate/apply one metadata entry. `mdbg` is rejected as read-only |
| POST | `/api/selftest` | Default DMAP selftest (all firmware where DMAP is available); add `?backend=gpu` for the 14.42 GPU selftest |
| GET | `/api/read?va=0x...&len=N&backend=auto\|gpu\|dmap\|mdbg&pid=PID` | Read game VA (`len` 1..65536). Optional `pid` rejects the request with `target pid changed` if the target changed |
| POST | `/api/write?va=0x...&hex=...&allow_code=0/1&backend=auto\|gpu\|dmap` | Write bytes and verify read-back. `mdbg` is read-only |
| GET | `/api/xoprobe?va=...` | Read-only process PTE, physical address, and DMAP alias PTE (`proc_xo`, `dmap_xo`). Use `self=1` to inspect GhostPatch's own mapping |
| GET | `/api/kprobe` | Experimental read-only kernel-text/DMAP diagnostic (prints PTE/PA and bytes through kernel VA and DMAP alias) |
| GET | `/api/exempt` | Read the 14.42 XO exemption list and current game authority status (`supported:false` on other firmware) |
| POST | `/api/exempt` | Always refused: exemption-list writes are disabled |
| GET | `/api/logs` | Recent log tail |

### Read/write notes

- `len` on `/api/read` is limited to `65536` bytes.
- `allow_code=0` refuses writes to pages whose process PTE has XO set. The
  dashboard checkbox sends `allow_code=1` when checked; API callers must set
  it explicitly for XO targets.
- `/api/read?backend=auto` behavior:
  - 10.01: tries `mdbg` first, then DMAP.
  - 14.42: uses DMAP for non-XO pages (and reports failure for protected XO
    pages); GPU is only used if DMAP is unavailable.
  - Explicit `backend=gpu` on firmware other than 14.42 is rejected before
    touching the GPU or pausing the game.
- `/api/write?backend=auto` prefers DMAP when available; explicit
  `backend=gpu` is required for 14.42 XO text.
- `/api/apply?backend=auto` prefers DMAP when available. On 10.01 this
  includes XO pages via the non-XO DMAP alias. On 14.42 a plan with XO writes
  is refused with guidance to use `backend=gpu`.

### XO probe caveat

`/api/xoprobe` reports **guest page-table** XO bits (bit 58) in the process
PTE and DMAP alias PTE. On 14.42 it does not show NPTXO protection in the
hypervisor's nested page tables; a `dmap_xo=0` result on 14.42 does not mean
the page is safe to access through DMAP if it belongs to an NPTXO text
container.

---

## Dumping game memory

`tools/dump_mem.py` dumps the running game's main module through
`/api/read`. It requests chunks in 64 KiB by default, binds every request to
the original target PID, and falls back to page-aligned reads on unmapped
holes (failed ranges are zero-filled and recorded in the `.json` sidecar).

```sh
python tools/dump_mem.py --host 192.168.1.50 --out eboot.decrypted.mem
```

Useful options: `--backend mdbg|dmap` (default `mdbg`), `--base 0x...`,
`--size 0x...`, `--chunk 0x10000`, `--timeout 30`. If the target game exits
or is replaced during the dump, the request fails with `target pid changed`
and the script stops rather than mixing two processes.

---

## Limitations and safety

- Only the main executable module is supported as a patch target;
  `.prx`/`.sprx` module `AppElf` patches are rejected.
- Patches are applied individually; persistent autoload and multi-patch
  selection are not implemented.
- **14.42 XO text is protected by NPTXO** in addition to guest PTEs. DMAP
  cannot bypass it; use explicit GPU DMA for XO patches and test carefully.
  DMAP is verified for normal (non-XO) pages and as the default Auto backend.
- Opening `/dev/gc` while a game owns the GPU triggers the 14.42 driver's
  destructive primary-ring reset. The primary GPU path programs a hidden HQD
  directly through the GC MMIO/MQD/doorbell mappings and does not open
  `/dev/gc`; the legacy fallback is used only when the direct queue is
  unavailable and the GPU has been confirmed idle.
- GPU page-table manipulation is delicate; an unexpected error can require a
  console restart. The backend uses fresh GPU leaves and restores them after
  every transfer, and on a GPU timeout reports `GPU fatal: restart the PS5`.
- XO exemption-list writes are disabled; attempting them is unsafe on 14.42.
- GhostPatch requires an already jailbroken console and an active loader. It
  is not a jailbreak or exploit.
- Back up saves before applying cheats.

---

## Troubleshooting

| Symptom | Check |
|---|---|
| Payload does not start | Verify SDK `crt1.o` has the matching firmware case (14.42/10.01) and `PROSPERO` ELF launching works with your loader |
| Dashboard does not load | Check port in `/data/GhostPatch/config.ini`; server tries `7422..7431` if busy; look at console logs or `/api/logs` |
| `backend=gpu` says unsupported | GPU DMA is 14.42-only; on 10.01 use DMAP |
| XO patch fails on 14.42 with Auto/DMAP | Expected: NPTXO blocks DMAP on XO text. Select `backend=gpu` explicitly and run selftest/dry-run first |
| `DMAP cannot touch execute-only pages` | On 10.01 verify `dmapXo` in `/api/status`; on 14.42 use GPU DMA |
| Read fails with `memory read failed (backend=dmap)` | Page may be XO/NPTXO-protected or unmapped; try `/api/xoprobe?va=...` and check the game is running |
| GPU fatal | Restart the PS5 before further GPU operations |
| No game detected | Launch a title and refresh; GhostPatch locates `eboot.bin` and its `pfsmnt` app0 mount |

---

## Project layout

```text
src/
  game_patch.c/h     PS-Game-Patch XML parser (from ps5upload, GPLv3)
  patch_engine.c/h   pattern resolution, conflicts, apply/rollback
  gpu_dma.c/h        GPU DMA via alias PTE (direct HQD / legacy /dev/gc, 14.42)
  gpu_compute.c/h    direct MMIO hidden-HQD setup + compute queue ring/doorbell
  mem_backend.c/h    process PTE inspection, DMAP access, mdbg read, firmware gates
  xolist.c/h         XO exemption list reader (read-only) and SELF/authid parser
  target.c/h         game, PID, module, version detection
  web.c/h            HTTP server + JSON API
  cr_log.c/h         console/file/tail logging
  privilege.c/h      self-jailbreak helper
  main.c             payload entry point
web/index.html       dashboard
tools/gen_web.py     embed dashboard into the C build
tools/fetch-sdk-1442.sh  build a 14.42/10.01-capable payload SDK
tools/dump_mem.py    module memory dumper over /api/read
tools/selftest.c     host self-test (parser + planning engine)
.github/workflows/   CI and manual release workflow
```

---

## Credits and license

- XML parser adapted from [phantomptr/ps5upload](https://github.com/phantomptr/ps5upload) (`payload/src/game_patch.c`).
- Firmware 10.01 support and DMAP XO-alias work from
  [Zer0dayofficials' PR #1](https://github.com/seregonwar/GhostPatch/pull/1).
- GPU DMA research:
  [BreadJS/elnino](https://github.com/BreadJS/elnino),
  [cragson/ps5-hen](https://github.com/cragson/ps5-hen),
  [EchoStretch/ps5-app-dumper](https://github.com/EchoStretch/ps5-app-dumper)
  (`gpuwalk.h`, `gpuall.c`).
- Patch format: [illusionyy/ps-game-patch](https://github.com/illusionyy/ps-game-patch).
- Distributed under the **GNU General Public License v3.0** (see `LICENSE`).
