#!/usr/bin/env bash
# Runs small Direct3D 11 and Direct3D 12 programs through Wine + DXVK / vkd3d-proton + the WDB layer on a real driver, with
# the Wine, DXVK and vkd3d-proton of each installed Proton, read-only: the Steam client and Steam's directories are never
# touched (one private prefix per Proton under <out>/pfx, created by that Proton's own `proton run`). Repeats the
# 2026-11-18 RTX 5080 run recorded in docs/stage2b/background/dxvk-on-wdb.md and vkd3d-on-wdb.md (section 9 of each).
#
#   scripts/run_translate_hw.sh --layer <libVkLayer_wdb_afr.so> --out <dir> [--gpu <BDF>] [--protons "p9 exp ge"]
#        [--programs "d3d11 d3d12" (default; also d3d12_tri d3d12_tri_off d3d12_tiled)]
#        [--configs "plain mirror afr_both afr_owner" (default; also recon afr_dep neg_depsync_off bexec bexec_afr measure measure_reads
#                   sparse_hide)]
#        [--frames N] [--size PX] [--interval 0|1]
#        [--lock <file>] [--timeout S] [--steam <steam root>] [--pair <BDF-B>] [--with-isolation]
#
# --with-isolation: keep WDB_TEST_ISOLATE from the caller's environment (no configuration of this script sets it). Ruling 62: the
# one-card isolation mode reset two machines on 2026-11-20; without this option the variable is removed before any run, and with
# it two warning lines are printed first. Run it only attended, on a machine whose owner agrees.
# --interval: the programs' DXGI sync interval (default 0: no vsync asked for; 1: vsync, which DXVK and vkd3d-proton turn into
# FIFO). WDB_VSYNC (ruling 55) in the caller's environment reaches the runs (they inherit it): the layer then overrides the mode.
# --pair <BDF-B>: a two-device pair instead of one card as both devices: WDB_TEST_SAME_DEVICE is left out and device B is that
# GPU (WDB_GPU_A=<--gpu> WDB_GPU_B=<BDF-B>). The chaos test mode is NOT exported (round 2, 2026-11-22: it forced WDB_TEST_CHAOS=1
# on a real pair, where chaos is banned); a WDB_TEST_CHAOS in the caller's environment is reported and removed.
#
# Programs: tools/d3d_win (d3d11_tri.exe: clear + textured quad + DYNAMIC constant buffer, dxvk_tri's scene; d3d12_clear.exe:
# flip swapchain, per frame barrier + clear + barrier; d3d12_tri.exe: root signature, two pipeline states, upload-heap
# constants, an offscreen scene, a HISTORY target read by the next frame, copy to the back buffer, a readback checked by the
# program every 10 frames; d3d12_tri_off: the same with --history off; d3d12_tiled.exe: ruling 61's regression test, a device
# created at D3D_FEATURE_LEVEL_12_0 as a game does, a reserved texture whose tiles UpdateTileMappings maps, unmaps and remaps,
# uploaded, drawn and read back), built here with clang + lld-link
# (scripts/make-d3d-win.sh).
# Protons: p9 = "Proton 9.0 (Beta)", exp = "Proton - Experimental", ge = the newest compatibilitytools.d/GE-Proton*, or a
# path to any Proton directory. Configurations, all with one card as both devices (WDB_TEST_SAME_DEVICE=1):
#   plain      no layer
#   mirror     WDB_MODE=mirror WDB_AFR_REPORT=1
#   afr_both   WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_PATTERN=ab
#   afr_owner  WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab, the layer's defaults: since DECISIONS ruling 54 that includes
#              WDB_AFR_DEPSYNC=auto (cross-frame images synchronised between the devices), as a game started without a profile
#   afr_dep    as afr_owner with WDB_AFR_DEPSYNC=auto given and WDB_AFR_REPORT=1 (the recon's AFR_DEP lines)
#   neg_depsync_off  THE NEGATIVE CONTROL: as afr_owner with WDB_AFR_DEPSYNC=off (each device renders only its own frames and
#              nothing is copied between them). Expected: a program that reads a history image (d3d12_tri) FAILS with
#              reason=readback_mismatch_*; such a failure is this configuration's PASS ("PASS (expected mismatch)"), a pass
#              there is its FAIL (the control did not detect the missing synchronisation). Programs without history
#              (d3d11, d3d12_tri_off, d3d12) must pass as usual.
#   bexec      as mirror, plus WDB_TEST_B_EXEC=full (B executes although the application uses buffer device addresses: on
#              one shared address space B's addresses are wrong by construction; for the layer's lines, not for pixels)
#   bexec_afr  as afr_dep, plus WDB_TEST_B_EXEC=full (the same caveat)
#   recon      WDB_MODE=recon (observation only: one DEVICE_EXT line per extension the translator asks for, nothing hidden)
#   measure    as mirror, plus WDB_AFR_DEPSYNC=auto and debug lines: the measure-only automatic selection (DECISIONS ruling 41;
#              AFR_DEP_AUTO state=would_promote, AFR_DEP_WOULD_SYNC per owner change): what two cards would synchronise
#   measure_reads  as measure with the old rule forced (WDB_TEST_DEPSYNC_RULE=reads)
#   sparse_hide  as mirror with WDB_SPARSE=hide (sparse hidden, the behaviour before ruling 61). THE REGRESSION CONTROL for
#              d3d12_tiled: its device creation at feature level 12_0 must FAIL with E_INVALIDARG, as the game's did (exit 3,
#              reason=create_device_fl_c000_hr_0x80070057): that failure is this configuration's PASS ("PASS (expected refusal)"),
#              a created device or any other refusal its FAIL (hr 0x887a0002, DXGI_ERROR_NOT_FOUND, is "no adapter": seen
#              2026-11-20 when a device filter matched no GPU). Other programs pass.
#   leak       as mirror, d3d11_tri --leak 1: the program exits with DXVK's threads alive, which Wine ends with pthread_exit
#              (ruling 33, the forced-unwind repro); leak_afr: the same as afr_both. d3d11 only (other programs: skipped).
# Only the given layer loads: VK_IMPLICIT_LAYER_PATH is set to a private manifest directory, which also leaves out every
# other implicit layer (an installed WDB layer, MangoHud, the Steam overlay, NVIDIA's optimus / present layers).
#
# Output: <out>/runs/<proton>/<program>/<config>/ (stdout.txt, stderr.txt, DXVK logs, layer-*.log), <out>/versions.txt,
# <out>/summary.txt (one block per run: the program's result line and the layer's key lines). A run passes when the
# program printed result=pass, its exit status is 0 AND no core dump was recorded for it: systemd-coredump's entries
# (coredumpctl) between the run's start and end whose executable lies in that Proton's directory or is the program
# (on the WoW64 Protons an abort at exit leaves exit status 0; the core is the only sign). coredumpctl missing: cores=n/a.
# Exit 0 when every run passed, 1 otherwise, 2 on a setup error.
#
# Environment for a desktop session (set by the caller): DISPLAY / WAYLAND_DISPLAY / XAUTHORITY / XDG_RUNTIME_DIR.
# WDB_GPU_A comes from --gpu (default: the environment's WDB_GPU_A, else empty: the layer's own choice).
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
layer="" out="" gpu=${WDB_GPU_A:-} protons="p9 exp ge" programs="d3d11 d3d12"
configs="plain mirror afr_both afr_owner" frames=300 size=256 lock="" run_timeout=90 interval=0
steam=${HOME}/.local/share/Steam
pair_b="" with_iso=0

usage() { sed -n '2,29p' "${BASH_SOURCE[0]}" >&2; exit 2; }
while [ $# -gt 0 ]; do
    case $1 in
        --layer) layer=$2; shift 2 ;;
        --out) out=$2; shift 2 ;;
        --gpu) gpu=$2; shift 2 ;;
        --protons) protons=$2; shift 2 ;;
        --programs) programs=$2; shift 2 ;;
        --configs) configs=$2; shift 2 ;;
        --frames) frames=$2; shift 2 ;;
        --size) size=$2; shift 2 ;;
        --interval) interval=$2; shift 2 ;;
        --lock) lock=$2; shift 2 ;;
        --timeout) run_timeout=$2; shift 2 ;;
        --steam) steam=$2; shift 2 ;;
        --pair) pair_b=$2; shift 2 ;;
        --with-isolation) with_iso=1; shift ;;
        *) usage ;;
    esac
done
[ -n "$layer" ] && [ -n "$out" ] || usage
# Ruling 62: the isolation mode never reaches a run unless asked for.
if [ "$with_iso" -eq 1 ]; then
    echo "WARNING: the one-card isolation mode (WDB_TEST_ISOLATE=got) reset two machines on 2026-11-20 (ruling 62)."
    echo "WARNING: run it only attended, on a machine whose owner agrees; without --with-isolation this script removes it."
elif [ -n "${WDB_TEST_ISOLATE:-}" ]; then
    echo "run_translate_hw: WDB_TEST_ISOLATE=$WDB_TEST_ISOLATE from the environment removed (ruling 62; --with-isolation keeps it)" >&2
    unset WDB_TEST_ISOLATE
fi
if [ -n "$pair_b" ] && [ -n "${WDB_TEST_CHAOS+x}" ]; then
    echo "run_translate_hw: WDB_TEST_CHAOS=${WDB_TEST_CHAOS} from the environment removed (--pair runs a real pair, never the chaos mode)" >&2
    unset WDB_TEST_CHAOS
fi
[ -f "$layer" ] || { echo "run_translate_hw: no layer library at $layer" >&2; exit 2; }
layer=$(cd "$(dirname "$layer")" && pwd)/$(basename "$layer")
mkdir -p "$out"
out=$(cd "$out" && pwd)

# Runs a command under the shared GPU lock when one was given (several people share the test machine).
locked() {
    [ -z "${WDB_GPU_WAIT:-}" ] || "$WDB_GPU_WAIT" true  # wait until no one else's GPU test runs (a shared machine)
    if [ -n "$lock" ]; then flock "$lock" "$@"; else "$@"; fi
}

proton_dir() {
    case $1 in
        p9) echo "$steam/steamapps/common/Proton 9.0 (Beta)" ;;
        exp) echo "$steam/steamapps/common/Proton - Experimental" ;;
        ge) find "$steam/compatibilitytools.d" -maxdepth 1 -name 'GE-Proton*' -type d 2>/dev/null | sort -V | tail -1 ;;
        *) echo "$1" ;;
    esac
}

# Proton 9 ships wine64 (+ a 32-bit wine); the WoW64 builds (10 and later, Experimental, GE 10+) ship one `wine`.
wine_bin() {
    if [ -x "$1/files/bin/wine64" ]; then echo "$1/files/bin/wine64"; else echo "$1/files/bin/wine"; fi
}

locked "$root/scripts/make-d3d-win.sh" "$out/bin" >/dev/null  # a compile: under the shared lock too

mkdir -p "$out/layer"
sed "s|@WDB_LIBRARY_PATH@|$layer|" "$root/layer/VkLayer_wdb_afr.json.in" > "$out/layer/VkLayer_wdb_afr.json"

: > "$out/versions.txt"
: > "$out/summary.txt"
fails=0

for p in $protons; do
    pdir=$(proton_dir "$p")
    if [ -z "$pdir" ] || [ ! -f "$pdir/proton" ]; then
        echo "run_translate_hw: Proton '$p' not found ($pdir)" | tee -a "$out/summary.txt" >&2
        fails=$((fails + 1))
        continue
    fi
    key=$(basename "$p")
    pfx=$out/pfx/$key
    wine=$(wine_bin "$pdir")
    wineserver=$pdir/files/bin/wineserver
    {
        echo "== $key: $pdir"
        echo "proton: $(cat "$pdir/version")"
        echo "dxvk: $(cat "$pdir"/files/lib*/wine/dxvk/version 2>/dev/null | sort -u | tr '\n' ' ')"
        echo "vkd3d-proton: $(cat "$pdir"/files/lib*/wine/vkd3d-proton/version 2>/dev/null | sort -u | tr '\n' ' ')"
        echo "wine: $wine"
    } >> "$out/versions.txt"

    # The prefix: Proton's own setup (copies its DXVK / vkd3d-proton DLLs into the prefix). -B: no .pyc into Steam's tree.
    if [ ! -d "$pfx/pfx/drive_c/windows/system32" ]; then
        mkdir -p "$pfx"
        # From the prefix directory: vkd3d-proton writes vkd3d-proton.cache into the working directory, and a caller's must stay clean.
        ( cd "$pfx" && STEAM_COMPAT_CLIENT_INSTALL_PATH=$steam STEAM_COMPAT_DATA_PATH=$pfx SteamAppId=0 SteamGameId=0 \
            locked timeout 300 python3 -B "$pdir/proton" run "$out/bin/d3d11_tri.exe" --frames 1 \
            > "$pfx/setup.log" 2>&1 ) || true
        WINEPREFIX=$pfx/pfx "$wineserver" -k 2>/dev/null || true
    fi

    for prog in $programs; do
        extra_prog=()
        case $prog in
            d3d11) exe=d3d11_tri.exe ;;
            d3d12) exe=d3d12_clear.exe ;;
            d3d12_tri) exe=d3d12_tri.exe; extra_prog=(--history on) ;;
            d3d12_tri_off) exe=d3d12_tri.exe; extra_prog=(--history off) ;;
            d3d12_tiled) exe=d3d12_tiled.exe ;;
            *) echo "run_translate_hw: unknown program $prog" >&2; exit 2 ;;
        esac
        for cfg in $configs; do
            d=$out/runs/$key/$prog/$cfg
            rm -rf "$d"
            mkdir -p "$d"
            env_run=(
                "WINEPREFIX=$pfx/pfx" "WINEDEBUG=-all"
                # Proton's own default routing: DXVK for D3D9-11 and DXGI, vkd3d-proton for D3D12, nvapi off.
                "WINEDLLOVERRIDES=d3d11,d3d10core,d3d9,dxgi,d3d12,d3d12core=n;nvapi,nvapi64=d"
                "DXVK_LOG_LEVEL=info" "DXVK_LOG_PATH=$d" "VKD3D_DEBUG=warn" "DISABLE_MANGOHUD=1"
                "VK_IMPLICIT_LAYER_PATH=$out/layer"
            )
            extra=("${extra_prog[@]}")
            case $cfg in leak | leak_afr)
                if [ "$prog" != d3d11 ]; then
                    rm -rf "$d"
                    echo "== $key $prog $cfg skipped (--leak is d3d11_tri's)" >> "$out/summary.txt"
                    continue
                fi
                extra=(--leak 1) ;;
            esac
            case $cfg in
                plain) ;;
                mirror | leak) env_run+=(WDB_ENABLE=1 WDB_MODE=mirror WDB_AFR_REPORT=1) ;;
                sparse_hide) env_run+=(WDB_ENABLE=1 WDB_MODE=mirror WDB_SPARSE=hide) ;;
                afr_both | leak_afr) env_run+=(WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_PATTERN=ab
                                    WDB_LOG_LEVEL=debug) ;;
                afr_owner) env_run+=(WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_LOG_LEVEL=debug) ;;
                afr_dep) env_run+=(WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPSYNC=auto
                                   WDB_AFR_REPORT=1) ;;
                neg_depsync_off) env_run+=(WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPSYNC=off
                                           WDB_LOG_LEVEL=debug) ;;
                bexec) env_run+=(WDB_ENABLE=1 WDB_MODE=mirror WDB_AFR_REPORT=1 WDB_TEST_B_EXEC=full) ;;
                bexec_afr) env_run+=(WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPSYNC=auto
                                     WDB_AFR_REPORT=1 WDB_TEST_B_EXEC=full) ;;
                recon) env_run+=(WDB_ENABLE=1 WDB_MODE=recon) ;;
                measure) env_run+=(WDB_ENABLE=1 WDB_MODE=mirror WDB_AFR_REPORT=1 WDB_AFR_DEPSYNC=auto WDB_LOG_LEVEL=debug) ;;
                measure_reads) env_run+=(WDB_ENABLE=1 WDB_MODE=mirror WDB_AFR_REPORT=1 WDB_AFR_DEPSYNC=auto WDB_TEST_DEPSYNC_RULE=reads
                                         WDB_LOG_LEVEL=debug) ;;
                *) echo "run_translate_hw: unknown config $cfg" >&2; exit 2 ;;
            esac
            if [ "$cfg" != plain ]; then
                if [ -n "$pair_b" ]; then
                    env_run+=("WDB_GPU_B=$pair_b" "WDB_PROCESS=$exe" "WDB_LOG_DIR=$d")
                else
                    env_run+=(WDB_TEST_SAME_DEVICE=1 "WDB_PROCESS=$exe" "WDB_LOG_DIR=$d")
                fi
                [ -z "$gpu" ] || env_run+=("WDB_GPU_A=$gpu")
            fi
            rc=0
            t0=$(date +%s)
            # From the run directory (vkd3d-proton.cache and any other file of the program's own land there, not in the caller's).
            ( cd "$d" && locked timeout "$run_timeout" env "${env_run[@]}" "$wine" "$out/bin/$exe" --frames "$frames" --size "$size" \
                --interval "$interval" "${extra[@]}" > "$d/stdout.txt" 2> "$d/stderr.txt" ) || rc=$?
            WINEPREFIX=$pfx/pfx "$wineserver" -k 2>/dev/null || true
            sleep 3  # systemd-coredump writes its entry asynchronously
            t1=$(date +%s)
            echo "$rc" > "$d/rc.txt"
            cores=n/a
            if command -v coredumpctl >/dev/null 2>&1; then
                coredumpctl --no-pager --no-legend list --since "@$t0" --until "@$((t1 + 1))" 2>/dev/null \
                    | grep -F -e "$pdir" -e "$exe" > "$d/cores.txt" || true
                cores=$(grep -c . "$d/cores.txt" || true)
            fi
            res=$(grep -E '_(TRI|CLEAR|TILED) result=' "$d/stdout.txt" | tail -1 || true)
            verdict=PASS
            if [ "$cfg" = sparse_hide ] && [ "$prog" = d3d12_tiled ]; then
                # Ruling 61's control: with sparse hidden vkd3d-proton cannot grant feature level 12_0, so the device is refused.
                # Only E_INVALIDARG is that refusal; another hr (0x887a0002: no adapter at all) proves nothing about sparse.
                case $res in *result=fail*reason=create_device_fl_c000_hr_0x80070057*) verdict="PASS (expected refusal)" ;;
                              *reason=create_device_fl_c000*) verdict="FAIL (control: refused with another hr than 0x80070057: ${res##*reason=})" ;;
                              *) verdict="FAIL (control: expected the feature level 12_0 device to be refused with WDB_SPARSE=hide)" ;; esac
                [ "$rc" -eq 3 ] || verdict="FAIL (control: exit $rc, expected 3)"
                [ "$cores" = n/a ] || [ "$cores" -eq 0 ] || verdict=FAIL
            elif [ "$cfg" = neg_depsync_off ] && [ "$prog" = d3d12_tri ]; then
                # The negative control on a history-reading program: the mismatch is the expected result.
                case $res in *result=fail*reason=readback_mismatch*) verdict="PASS (expected mismatch)" ;;
                              *) verdict="FAIL (negative control: expected a readback mismatch with WDB_AFR_DEPSYNC=off)" ;; esac
                [ "$cores" = n/a ] || [ "$cores" -eq 0 ] || verdict=FAIL
            else
                case $res in *result=pass*) ;; *) verdict=FAIL ;; esac
                [ "$rc" -eq 0 ] || verdict=FAIL
                [ "$cores" = n/a ] || [ "$cores" -eq 0 ] || verdict=FAIL
            fi
            case $verdict in PASS*) ;; *) fails=$((fails + 1)) ;; esac
            {
                echo "== $key $prog $cfg $verdict rc=$rc cores=$cores"
                echo "${res:-no result line}"
                # The layer's key lines (MIRROR_LOG_FORMAT.md, AFR.md): device, topology, AFR state, totals, drops.
                cat "$d"/layer-*.log 2>/dev/null | grep -E 'process filter: ACTIVE|DEVICE_EXT |MIRROR_DEVICE_CREATE|MIRROR_SPARSE|MIRROR_TOPOLOGY|AFR_INIT|AFR_OFF|AFR_SWAPCHAIN|MIRROR_EXT_DROPPED|MIRROR_PNEXT_STRIPPED|MIRROR_DROPS|AFR_DEP_TOTAL|AFR_DEP_FEND|AFR_RESULTS |AFR_DEP_SYNC_TOTAL|MIRROR_ASSERT|MIRROR_B_DEGRADED|MIRROR_LEAK' | sed 's/^/  /' || true
                cat "$d"/layer-*.log 2>/dev/null | grep -E 'AFR_STATS' | tail -1 | sed 's/^/  /' || true
                # Ruling 61: the sparse counters of the final MIRROR_STATS, and the program's own tiled-resources lines.
                cat "$d"/layer-*.log 2>/dev/null | grep -E 'MIRROR_STATS ' | tail -1 | grep -oE ' sparse=.*' | sed 's/^/ /' || true
                grep -E 'D3D12_TILED (config|tile|remap)' "$d/stdout.txt" 2>/dev/null | sed 's/^/  /' || true
                echo "  warn_error_lines=$(cat "$d"/layer-*.log 2>/dev/null | grep -cE '\b(WARN|ERROR)\b' || true)"
            } >> "$out/summary.txt"
        done
    done
done

echo "run_translate_hw: $fails failing run(s); summary in $out/summary.txt"
[ "$fails" -eq 0 ]
