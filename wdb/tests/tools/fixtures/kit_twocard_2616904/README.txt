Trimmed from the first two-card run (kit 2616904, two RX 9070 XT, 2026-11-23 03:11-03:16 UTC):
wdb/dist/reports-2616904/twocard/stage/stage3-tester-pc-20261122-201138.
- summary.txt: the header, the step table (with the "AFR ON TWO CARDS (first check)" line inside it and probe_p2p's
  "skipped by WDB_STAGE3_SKIP" row) and the decision table; the outcome blocks are left out.
- stage3-console.log: the first lines and the [n/38] step result lines.
- inventory.txt: verbatim (SLOT link x8 at the root ports, the card's own link x16 inside its switch).
- recon/recon.txt: the lspci display lines and the "sysfs PCI display devices" section.
- smoke-afr-big-owner/: stdout.txt's SMOKE lines; each layer log's header, AFR_INIT, MIRROR_TOPOLOGY and final AFR_STATS lines
  (28347 is the parent, no frames; 28479 afr_fullsize, 28832 afr_gpuload, 28959 afr_gamelike).
Used by tests/tools/test_kit_report.py (TwoCard2616904) and scripts/test-kit-twocard.sh (kit_scen_logs, fullsize_handover_text).
