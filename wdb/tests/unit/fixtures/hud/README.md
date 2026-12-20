# HUD parser fixtures (tests/unit/test_hud_parse.cpp)

Synthetic, written by hand (none is a capture from real hardware; `run_stage1.sh` collects real ones into
`<rundir>/hud-fixtures/`).

- `gpu_metrics_v1_3.bin`: 120 bytes, `struct gpu_metrics_v1_3` little-endian, every unlisted byte 0xFF (unsupported):
  header 120/1/3; temperature edge 55, hotspot 71, mem 62; activity gfx 87, umc 34; socket power 245; energy accumulator
  123456789; system clock counter 987654321000; average clocks gfx 2450, soc 1200, uclk 1250; current clocks gfx 2510,
  soc 1250, uclk 1258; throttle status 0x4; fan 1650; PCIe x16 at 160 (16.0 GT/s); padding 0; firmware timestamp
  5555555; voltages soc 900, gfx 1050, mem 1350; padding1 0; indep throttle status 0x10. The test rebuilds the same bytes
  through its mirror struct and compares.
- `pp_dpm_sclk` (current 2970 MHz), `pp_dpm_mclk` (current 1258 MHz).
- `fdinfo_amdgpu_total`: client 17 on 0000:03:00.0, both `drm-total-vram` (2048 MiB, wins) and `drm-memory-vram`,
  gfx 1 s, compute 0.25 s. `fdinfo_amdgpu_memory`: an older kernel's layout (only `drm-memory-vram`, KiB; no compute
  line). `fdinfo_other`: an i915 client (ignored).

`scripts/test-hud-lavapipe.sh` builds its fake sysfs tree from `gpu_metrics_v1_3.bin` plus the values in its
`make_tree` function.
