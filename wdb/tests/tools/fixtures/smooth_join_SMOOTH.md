# SMOOTH: on-screen cadence of AFR on a pair

SAME DEVICE (one card as both A and B, WDB_TEST_SAME_DEVICE=1): a rehearsal of the tool. The two "devices" time-share one GPU, so the cadence, alternation and frame-age figures below do NOT represent two cards; frame rate neither.

Setup: 2560x1440, present mode asked immediate, 120 frames per run, 1 runs per configuration, exec=owner pattern ab, target 12 ms per device frame, loads a=5795 b=5679, policy knob yes, present-queue knob yes.
Present mode obtained (application swapchain): immediate; on-screen source: present_wait.

Per configuration, the median over its good runs. Intervals in ms; alternation (alt) in per mille: |interval k - interval k-1| summed over the sum of intervals, 0 = perfectly even. scr = on screen (AFR_SCREEN), rel = the pacer's releases (AFR_PACE ft/alt), img = the image cadence (AFR_PACE img_*). age = on-screen frame age per device (AFR_SCREEN age_a/age_b; AFR_LAT k2rel when screen age is missing). svc = the pacer's service-time estimates hr_svc_a/b.

| config | runs ok | fps | scr p50 | scr p95 | scr p99 | scr alt | rel p50 | rel p99 | rel alt | img p50 | img p99 | img alt | age A p50/p99 | age B p50/p99 | svc A/B | late | dropped+missed | pq | state |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| afr pace-auto pol-image d2 q-app | 1/1 | 85.2 | 11.00 | 23.75 | 33.50 | 1660 | 12.00 | 33.25 | 547 | 13.00 | 33.21 | 1636 | 46.75/56.56 | 35.75/57.23 | 23.68/13.59 | 7 | 0 | app | on |
| afr pace-auto pol-image d2 q-own | 1/1 | 84.8 | 10.50 | 23.25 | 23.45 | 1605 | 12.00 | 23.25 | 357 | 10.25 | 23.25 | 1601 | 46.75/47.08 | 38.00/48.31 | 23.41/12.64 | 1 | 0 | own | on |
| afr pace-auto pol-image d3 q-app | 1/1 | 91.2 | 1.75 | 23.25 | 23.25 | 1960 | 11.25 | 23.00 | 379 | 21.00 | 23.05 | 2061 | 44.00/44.23 | 54.50/64.42 | 21.60/19.61 | 0 | 0 | app | on |
| afr pace-auto pol-image d3 q-own | 1/1 | 85.6 | 11.25 | 23.50 | 34.25 | 897 | 12.00 | 34.00 | 1070 | 11.50 | 31.75 | 1321 | 48.50/59.85 | 47.75/63.90 | 11.83/19.57 | 18 | 0 | own | on |
| afr pace-auto pol-release d2 q-app (default) | 1/1 | 91.3 | 11.25 | 22.75 | 22.97 | 1855 | 10.75 | 20.00 | 96 | 12.00 | 22.96 | 1847 | 44.00/44.09 | 33.75/43.79 | 22.13/19.35 | 0 | 0 | app | on |
| afr pace-auto pol-release d2 q-own | 1/1 | 85.6 | 11.25 | 23.00 | 23.50 | 1864 | 11.00 | 23.50 | 1577 | 3.00 | 23.25 | 1578 | 26.75/46.34 | 46.75/46.95 | 23.32/21.12 | 0 | 0 | own | on |
| afr pace-auto pol-release d3 q-app | 1/1 | 91.3 | 2.75 | 23.00 | 23.25 | 1872 | 10.75 | 20.25 | 96 | 20.00 | 23.25 | 1870 | 44.00/44.66 | 33.75/43.83 | 21.82/19.64 | 0 | 0 | app | on |
| afr pace-auto pol-release d3 q-own | 1/1 | 86.4 | 11.00 | 23.50 | 33.64 | 936 | 11.50 | 33.75 | 1278 | 11.50 | 23.50 | 1240 | 56.25/60.01 | 47.75/57.69 | 12.17/16.54 | 26 | 0 | own | on |
| afr pace-off d2 q-app | 1/1 | 91.6 | 4.25 | 23.75 | 23.75 | 1263 | 10.50 | 23.50 | 844 | 1.25 | 24.35 | 1838 | 22.00/43.92 | 32.00/44.57 | 22.13/22.21 | 0 | 0 | app | on |
| afr pace-off d2 q-own | 1/1 | 85.6 | 1.25 | 23.50 | 23.50 | 1932 | 10.25 | 23.25 | 1561 | 3.00 | 22.00 | 1557 | 26.75/33.27 | 47.00/47.20 | 23.05/23.69 | 0 | 0 | own | on |
| afr pace-off d3 q-app | 1/1 | 91.3 | 3.00 | 23.25 | 23.25 | 1914 | 10.50 | 21.25 | 242 | 19.75 | 23.25 | 1960 | 22.00/43.55 | 33.75/44.41 | 22.09/19.33 | 0 | 0 | app | on |
| afr pace-off d3 q-own | 1/1 | 86.6 | 11.00 | 32.75 | 33.75 | 1086 | 11.50 | 33.75 | 1217 | 11.50 | 31.50 | 1186 | 50.25/60.03 | 47.75/63.50 | 16.17/16.87 | 0 | 0 | own | on |
| mirror (A presents) | 1/1 | 90.4 | 10.75 | 12.64 | 12.64 | 123 | - | - | - | - | - | - | -/- | -/- | -/- | - | 0 | - | - |
| A alone, no layer | 1/1 | 92.4 | - | - | - | - | - | - | - | - | - | - | -/- | -/- | -/- | - | - | - | - |

Verdict: Smoothest on screen: **afr pace-auto pol-image d3 q-own** (on-screen alternation 897 per mille, interval p99 34.25 ms); against the default (afr pace-auto pol-release d2 q-app: 1855 per mille, p99 22.97 ms) it costs -6.2% in frame rate (85.6 vs 91.3 fps) and +10.2% in on-screen frame age (worse device's p50 48.50 vs 44.00 ms).

(Same device: the verdict proves the tool end to end, not which configuration is smoothest on two cards.)
