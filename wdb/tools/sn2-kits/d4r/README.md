# d4r on SN2: steps to try (no script)

Project: https://github.com/countervolts/d4r (GPL-3.0-only). It runs NVIDIA's DLSS Super Resolution (`nvngx_dlss.dll`) on AMD Radeon
through OptiScaler plus a native engine, with ZLUDA (CUDA on ROCm/HIP) as the fallback. It is a proof of concept. Steps below
come from its README as fetched on 2026-12-13; re-read https://github.com/countervolts/d4r before starting, it moves fast.

Facts from the README that matter here:
- Linux (Proton) is supported; tested with GE-Proton11-3. Ours is GE-Proton11-16. VERIFY it works.
- RDNA2, RDNA3 and RDNA4 only (RX 9070 XT is gfx1201, native kernels with FP8). Anything older is unsupported.
- The zip holds OptiScaler as `dxgi.dll`, `d4r_boot.dll`, a d4r-patched vkd3d-proton (`d3d12.dll`, `d3d12core.dll`), AMD's FSR files
  and a `d4r/` folder. NVIDIA's files are not in the zip; `install.sh` downloads them and checks their SHA-256.
- `install.sh` needs bash, curl, sha256sum, 7-Zip and python3 with numpy. No sudo, ROCm not required.
- No Steam launch options are needed. `d4r_boot.dll` makes the game see an NVIDIA GPU.
- Frame generation (DLSS-G, RDNA3/4) is set up by `install.sh` too; fresh installs keep FG off.
- Avoid games with anti-cheat (OptiScaler injects a DLL).

## Conflicts with our setup (decide before installing)

- d4r replaces `d3d12.dll` and `d3d12core.dll` in the game folder. That bypasses our pinned vkd3d-proton (the `d3d12core_sha256` pin
  guards the Proton copy, not the game folder) and our `VKD3D_WDB_*` instrumentation DLLs. Run it on a **copy** of our tree's
  `Binaries/Win64`, not on the owner's game folder.
- Our tree's Win64 files are symlinks into the owner's game (VERIFY). Unlink before extracting so nothing writes through:
  `cp -a --remove-destination` the files d4r overwrites, or build a copy with `cp -aL` (about 220 MB for the exe).

## Steps

1. On the rig, make a backup and a working copy of our tree's Win64 (outside the owner's directory):
   `cp -a ~/wdb-test/twocard/sn2/tree/Subnautica2/Binaries/Win64 ~/wdb-test/twocard/kits/d4r-win64-backup`
   then, in the tree: replace the `Win64` symlinks with real files (`cp -aL`) so extraction cannot reach the owner's files.
2. Download the latest release zip `d4r-<version>.zip` from the project's releases (nightlies: https://github.com/countervolts/d4r-nightly).
   Check the file against what the release page publishes. The tester supplies it or approves the download.
3. Extract it into `~/wdb-test/twocard/sn2/tree/Subnautica2/Binaries/Win64/` (the folder with `Subnautica2-Win64-Shipping.exe`).
4. In that folder run `bash install.sh`. It downloads NVIDIA's DLLs into `d4r/` and builds the native models. Needs network.
5. Launch with our own script, not Steam: the kits' `lib.sh` launch path with `WINEDLLOVERRIDES_EXTRA="dxgi=n,b"` so Wine loads OptiScaler's
   `dxgi.dll` (VERIFY whether `d4r_boot.dll` already forces this). Example:
   `WINEDLLOVERRIDES_EXTRA="dxgi=n,b" bash ~/wdb-test/twocard/kits/neuralhub/play-neuralhub.sh`
   (its filter already matches `nvngx|ffx`; add `d4r|optiscaler` to the grep in `filter_logs` for this run).
6. In game: press Insert for OptiScaler's menu. Pick DLSS under DLSS Settings, render preset K (default), or FSR 4.1 for comparison.
   Settings live in `d4r/d4r.ini`; `[Kernels] PreferAccuracy = true` trades speed for fidelity.
7. Measure: MangoHud csv in the run folder, same scene as the frame-generation runs. Also note `d4r/` log files.

## Undo

Restore the backup: `rsync -a --delete ~/wdb-test/twocard/kits/d4r-win64-backup/ ~/wdb-test/twocard/sn2/tree/Subnautica2/Binaries/Win64/`.
That also removes `dxgi.dll` and the other d4r files. The prefix is not changed by d4r.

## Risks

- ZLUDA fallback paths can be much slower; check the GPU time in the OptiScaler overlay.
- DLSS needs the game to expose it (Subnautica 2 is UE5; upscaler plugins present are listed by `inventory.sh`). OptiScaler can inject DLSS
  into DX12 games that only have FSR/TSR inputs, but quality depends on the motion vectors the game provides (VERIFY).
- DLSS 5 is deliberately unsupported.
