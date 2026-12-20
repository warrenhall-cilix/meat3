"""scripts/run_smooth_pair.sh end to end against a fake wdb_smoke and a fake xrandr (no GPU, no Docker needed):
window size (never the whole X screen), the layer-defaults configuration, rejection of a run whose alternate frames went off,
files written into the run directory and not the caller's, the exit status.
Run: /usr/bin/python3 -m unittest discover -s tests/tools
"""
import os
import shutil
import stat
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, "..", "..", "scripts", "run_smooth_pair.sh")
REPORT = os.path.join(HERE, "..", "..", "tools", "smooth_report.py")

FAKE_SMOKE = r'''#!/usr/bin/env bash
if [ "${1:-}" = --help ]; then echo "--no-bda"; exit 0; fi
w=0 h=0 out=. cal='' sweep=0 frames=0 gla=
while [ $# -gt 0 ]; do
  case $1 in
    --width) w=$2; shift ;; --height) h=$2; shift ;; --out) out=$2; shift ;; --calibrate) cal=$2; shift ;;
    --gpu-load-a) sweep=1; gla=$2; shift ;; --frames) frames=$2; shift ;;
  esac
  shift
done
# The device: DRI_PRIME=pci-0000_03_00_0 -> 0000:03:00.0 (FAKE_IGNORE_PRIME: the device-select layer is missing, always 0000:03:00.0).
pci=0000:03:00.0
if [ -n "${DRI_PRIME:-}" ] && [ -z "${FAKE_IGNORE_PRIME:-}" ]; then p=${DRI_PRIME#pci-}; pci=$(echo "$p" | sed -E 's/^([0-9a-f]{4})_([0-9a-f]{2})_([0-9a-f]{2})_([0-9a-f])$/\1:\2:\3.\4/'); fi
echo "DIAG pci=$pci"
echo "$pci ${DRI_PRIME:-} ${WDB_DISABLE:-} cal=$cal" >>"$FAKE_RECORD.dev"
echo "$w $h" >>"$FAKE_RECORD"
echo "fake smoke log" >"$out/wdb_smoke-fake.log"
afr=0
[ -z "${WDB_DISABLE:-}" ] && [ "${WDB_MODE:-}" = afr ] && afr=1
if [ -z "${WDB_DISABLE:-}" ]; then
  {
    for k in WDB_AFR_PACE WDB_AFR_PACE_POLICY WDB_AFR_DEPTH WDB_AFR_PRESENT_QUEUE WDB_AFR_PHASE; do echo "[I] config: $k=x (default)"; done
    echo "[I] AFR_INIT dev=D0 state=on reason=none pattern=ab exec=owner handover=host verify=0 xfer=on depth=${WDB_AFR_DEPTH:-2} transport=hostptr latency=off latency_site=auto present_queue=${WDB_AFR_PRESENT_QUEUE:-own} present_queue_knob=${WDB_AFR_PRESENT_QUEUE:-auto} present_queue_why=${WDB_AFR_PRESENT_QUEUE:+knob}${WDB_AFR_PRESENT_QUEUE:-auto_radv_nonblocking}"
    echo "[I] AFR_PACE_INIT dev=D0 mode=${WDB_AFR_PACE:-auto} alternating=1 force=0 alpha_pm=125 warmup=8 max_interval_us=50000 policy=${WDB_AFR_PACE_POLICY:-release}"
    echo "[I] MIRROR_TOPOLOGY topology=TwoCard b_exec=full"
  } >>"$WDB_LOG"
  bad=''
  if [ "$afr" = 1 ] && [ "$sweep" = 1 ]; then
    case ${FAKE_OFF:-none} in
      all) bad=1 ;;
      once) if [ ! -e "$FAKE_RECORD.once" ]; then : >"$FAKE_RECORD.once"; bad=1; fi ;;
      depth3) [ "${WDB_AFR_DEPTH:-}" = 3 ] && bad=1 ;;
    esac
  fi
  [ -n "$bad" ] && echo "[W] AFR_OFF dev=D0 reason=b_degraded frame=0" >>"$WDB_LOG"
  echo "[I] AFR_SCREEN why=destroy dev=D0 sc=0x1 src=present_wait present_mode=immediate released=300 reported=290 missed=0 dropped=0 int_n=289 int_us_p50=8300 int_us_p95=9000 int_us_p99=9500 int_us_max=20000 alt_pm=${FAKE_ALT:-150} age_a_n=145 age_a_us_p50=20000 age_a_us_p99=25000 age_b_n=145 age_b_us_p50=21000 age_b_us_p99=26000" >>"$WDB_LOG"
  echo "[I] AFR_STATS why=destroy state=$([ -n "$bad" ] && echo off || echo on) off_reason=none pattern=ab exec=owner present_queue=${WDB_AFR_PRESENT_QUEUE:-own}" >>"$WDB_LOG"
fi
# A model of the 2026-11-23 two-card evidence: a card's frame takes load / 200 ms (B's card is 5 per cent slower: 0000:07:00.0), but a
# calibration under AFR (the layer on, WDB_MODE=afr) measures twice that per fenced frame, so it picks half the load.
if [ -n "$cal" ]; then
  per=200; [ "$pci" = 0000:07:00.0 ] && per=190
  if [ "$afr" = 1 ]; then la=$(awk -v t="$cal" -v p="$per" 'BEGIN { printf "%d", t * p / 2 }'); else la=$(awk -v t="$cal" -v p="$per" 'BEGIN { printf "%d", t * p }'); fi
  lb=$la
  [ "$afr" = 1 ] || lb=$la
  echo "AFR_GPULOAD_CAL target_ms=$cal load_a=64,1,1,$la load_b=64,1,1,$lb t_a_ms=1,1,1,$cal t_b_ms=$([ "$afr" = 1 ] && echo 1,1,1,$cal || echo 0,0,0,0) chosen_a=$la chosen_b=$lb"
  echo "AFR_GPULOAD frames=$frames present_mode=immediate app_ft_us_avg=8000 app_ft_us_p50=8000 app_alt_pm=12 load_a=$la load_b=$lb calibrated=1"
elif [ -n "${WDB_DISABLE:-}" ] && [ -n "$gla" ]; then
  ft=$((gla * 5))
  echo "AFR_GPULOAD frames=$frames present_mode=immediate app_ft_us_avg=$ft app_ft_us_p50=$ft app_alt_pm=12 load_a=$gla load_b=$gla calibrated=0"
else
  echo "AFR_GPULOAD frames=$frames present_mode=immediate app_ft_us_avg=8000 app_ft_us_p50=8000 app_alt_pm=12 load_a=100 load_b=300 calibrated=0"
fi
exit 0
'''

FAKE_LSPCI = r'''#!/usr/bin/env bash
# lspci -n -s <bdf>: two identical RX 9070 XT at 03:00.0 and 07:00.0
while [ $# -gt 0 ]; do [ "$1" = -s ] && s=$2; shift; done
case ${s:-} in *03:00.0 | *07:00.0) echo "${s#0000:} 0300: 1002:7550 (rev c0)" ;; esac
'''

FAKE_XRANDR = r'''#!/usr/bin/env bash
cat <<EOT
Screen 0: minimum 16 x 16, current 5440 x 2560, maximum 32767 x 32767
DP-1 connected primary 2560x1440+0+0 (normal left inverted right x axis y axis) 697mm x 392mm
   2560x1440    165.00*+
HDMI-1 connected 1920x1080+2560+0 (normal left inverted right x axis y axis) 527mm x 296mm
   1920x1080     60.00*+
DP-2 disconnected (normal left inverted right x axis y axis)
EOT
'''

TIMEOUT_SHIM = '#!/usr/bin/env bash\nwhile [ "${1:-}" = -k ]; do shift 2; done\nshift\nexec "$@"\n'
SETSID_SHIM = '#!/usr/bin/env bash\nexec "$@"\n'


def put(path, text):
    with open(path, "w") as f:
        f.write(text)
    os.chmod(path, os.stat(path).st_mode | stat.S_IXUSR)


@unittest.skipUnless(shutil.which("bash"), "bash")
class SmoothPairScript(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        t = self.tmp.name
        self.bin = os.path.join(t, "bin")
        self.cwd = os.path.join(t, "cwd")
        os.makedirs(self.bin)
        os.makedirs(self.cwd)
        put(os.path.join(t, "wdb_smoke"), FAKE_SMOKE)
        put(os.path.join(self.bin, "xrandr"), FAKE_XRANDR)
        put(os.path.join(self.bin, "lspci"), FAKE_LSPCI)
        # stand-ins for tools a Mac lacks (the script uses timeout and setsid)
        if not shutil.which("timeout"):
            put(os.path.join(self.bin, "timeout"), TIMEOUT_SHIM)
        if not shutil.which("setsid"):
            put(os.path.join(self.bin, "setsid"), SETSID_SHIM)
        with open(os.path.join(t, "layer.so"), "w") as f:
            f.write("x")
        self.record = os.path.join(t, "record.txt")
        self.out = os.path.join(t, "out")

    def tearDown(self):
        self.tmp.cleanup()

    def run_script(self, *args, off="none", **extra):
        env = dict(os.environ, PATH=self.bin + os.pathsep + os.environ["PATH"], FAKE_RECORD=self.record, FAKE_OFF=off, **extra)
        t = self.tmp.name
        cmd = ["bash", SCRIPT, "--out", self.out, "--smoke", os.path.join(t, "wdb_smoke"), "--layer-so", os.path.join(t, "layer.so"),
               "--reps", "1", "--frames", "5", "--per-run-s", "30", "--budget-s", "600", *args]
        return subprocess.run(cmd, cwd=self.cwd, env=env, capture_output=True, text=True, timeout=300)

    def sizes(self):
        with open(self.record) as f:
            return {ln.strip() for ln in f if ln.strip()}

    def test_default_size_is_2560x1440_not_the_whole_screen(self):
        p = self.run_script()
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(self.sizes(), {"2560 1440"})  # xrandr's "current" is 5440 x 2560 here
        with open(os.path.join(self.out, "setup.txt")) as f:
            self.assertIn("width=2560 height=1440", f.read())

    def test_width_height_and_output(self):
        self.assertEqual(self.run_script("--width", "1280", "--height", "720").returncode, 0)
        self.assertEqual(self.sizes(), {"1280 720"})
        shutil.rmtree(self.out)
        os.remove(self.record)
        p = self.run_script("--output", "HDMI-1")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(self.sizes(), {"1920 1080"})
        shutil.rmtree(self.out)
        p = self.run_script("--output", "DP-2")  # disconnected: refused in one line
        self.assertEqual(p.returncode, 2)
        self.assertIn("--output DP-2", p.stderr)

    def test_default_configuration_sets_no_pacing_or_queue_knob(self):
        self.assertEqual(self.run_script().returncode, 0)
        d = os.path.join(self.out, "runs", "afr_default", "r1")
        with open(os.path.join(d, "cmd.txt")) as f:
            cmd = f.read()
        for knob in ("WDB_AFR_PACE", "WDB_AFR_DEPTH", "WDB_AFR_PRESENT_QUEUE", "WDB_AFR_PACE_POLICY", "WDB_AFR_PHASE", "WDB_AFR_LATENCY"):
            self.assertNotIn(knob + "=", cmd)
        with open(os.path.join(self.out, "SMOOTH.md")) as f:
            md = f.read()
        self.assertIn("afr default (default)", md)
        self.assertIn("present_queue_why=auto_radv_nonblocking", md)  # what the layer chose in it
        self.assertIn("depth=2", md)

    def test_logs_and_caches_go_to_the_run_directory(self):
        self.assertEqual(self.run_script().returncode, 0)
        self.assertEqual(os.listdir(self.cwd), [])
        self.assertTrue(os.path.exists(os.path.join(self.out, "runs", "afr_default", "r1", "wdb_smoke-fake.log")))

    def test_alternate_frames_off_in_every_run_is_rejected_retried_and_invalid(self):
        p = self.run_script(off="all")
        self.assertEqual(p.returncode, 4, p.stderr)
        self.assertIn("REJECTED afr_default/r1", p.stderr)
        self.assertIn("INVALID afr_default/r1", p.stderr)
        self.assertTrue(os.path.exists(os.path.join(self.out, "rejected", "afr_default-r1-try1", "wdb.log")))
        self.assertTrue(os.path.exists(os.path.join(self.out, "runs", "afr_default", "r1", "invalid.txt")))
        with open(os.path.join(self.out, "SMOOTH.md")) as f:
            md = f.read()
        self.assertIn("OFF (not valid)", md)
        self.assertIn("NOT VALID", md)
        self.assertNotIn("Smoothest on screen", md)
        self.assertIn("Verdict: No verdict: alternate frames were off", md)

    def test_one_bad_run_is_retried_and_the_retry_counts(self):
        p = self.run_script(off="once")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("REJECTED", p.stderr)
        self.assertNotIn("INVALID", p.stderr)
        self.assertTrue(os.path.isdir(os.path.join(self.out, "rejected")))
        with open(os.path.join(self.out, "SMOOTH.md")) as f:
            self.assertNotIn("NOT VALID", f.read())

    def test_invalid_configuration_is_not_ranked_the_others_are(self):
        p = self.run_script(off="depth3")
        self.assertEqual(p.returncode, 4, p.stderr)
        with open(os.path.join(self.out, "SMOOTH.md")) as f:
            md = f.read()
        self.assertIn("NOT VALID", md)
        verdict = md.split("Verdict:", 1)[1]
        self.assertIn("Not ranked", verdict)
        self.assertNotIn("**afr pace-off d3", verdict.split("Not ranked", 1)[0])

    def setup_txt(self):
        with open(os.path.join(self.out, "setup.txt")) as f:
            return f.read()

    def sweep_cmds(self):
        cmds = []
        for root, _, files in os.walk(os.path.join(self.out, "runs")):
            if "cmd.txt" in files:
                with open(os.path.join(root, "cmd.txt")) as f:
                    cmds.append((os.path.relpath(root, self.out), f.read()))
        return cmds

    def test_target_ms_is_one_cards_frame_calibrated_without_the_layer(self):
        # 2026-11-23, two RX 9070 XT: the calibration under AFR picked loads for 6 ms per card frame when 12 was asked (the fenced
        # frames under the layer took twice the card's time). The target is one card's frame by itself: the loads come from runs
        # without the layer, and device A alone then takes the target.
        p = self.run_script("--target-ms", "12")
        self.assertEqual(p.returncode, 0, p.stderr)
        st = self.setup_txt()
        self.assertIn("load_a=2400 load_b=2400 cal=nolayer_per_device", st)  # not 1200 (what AFR's fenced frames give)
        self.assertIn("cal_check=ok base_nolayer_ft_ms=12.00 target_ms=12", st)
        with open(os.path.join(self.out, "calibrate", "cmd.txt")) as f:
            cal = f.read()
        self.assertIn("WDB_DISABLE=1", cal)
        self.assertNotIn("WDB_MODE=afr", cal)
        for where, cmd in self.sweep_cmds():
            self.assertIn("--gpu-load-a 2400", cmd, where)

    def test_pair_calibrates_each_card_alone_by_its_address(self):
        p = self.run_script("--pair", "0000:03:00.0", "0000:07:00.0", "--target-ms", "12")
        self.assertEqual(p.returncode, 0, p.stderr)
        st = self.setup_txt()
        self.assertIn("pair_kind=identical", st)
        self.assertIn("load_a=2400 load_b=2280 cal=nolayer_per_device", st)  # B's card 5 per cent slower in the fake
        with open(os.path.join(self.out, "calibrate", "cmd.txt")) as f:
            self.assertIn("DRI_PRIME=pci-0000_03_00_0", f.read())
        with open(os.path.join(self.out, "calibrate-b", "cmd.txt")) as f:
            self.assertIn("DRI_PRIME=pci-0000_07_00_0", f.read())
        for where, cmd in self.sweep_cmds():
            self.assertIn("--gpu-load-a 2400", cmd, where)
            if "base_nolayer" in where:
                self.assertIn("DRI_PRIME=pci-0000_03_00_0", cmd)
            else:
                self.assertIn("--gpu-load-b 2400" if "base_" in where else "--gpu-load-b 2280", cmd, where)

    def test_pair_stops_when_the_device_choice_is_not_honoured(self):
        p = self.run_script("--pair", "0000:03:00.0", "0000:07:00.0", FAKE_IGNORE_PRIME="1")
        self.assertEqual(p.returncode, 4, p.stderr)
        self.assertIn("the calibration of 0000:07:00.0 ran on 0000:03:00.0", p.stderr)
        self.assertFalse(os.path.isdir(os.path.join(self.out, "runs")))

    def test_report_only_is_unchanged(self):
        self.assertEqual(self.run_script().returncode, 0)
        os.remove(os.path.join(self.out, "SMOOTH.md"))
        p = self.run_script("--report-only")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertTrue(os.path.exists(os.path.join(self.out, "SMOOTH.md")))


if __name__ == "__main__":
    unittest.main()
