Real layer lines of vkcube (Vulkan 1.0) from the tester's one-card stage2 run 2026-11-17 (vkcube-afr/layer-vkcube-97870.log).
The MIRROR_TOPOLOGY line is unchanged; vkcube-api10-twocard.log next to it holds the same line as a two-card layer would write it
(topology=TwoCard same_physical=0 vm_isolated=yes; replay stays skipped: the probe does not depend on the device pair).
vkcube-api10-rehearse.log: those lines verbatim.
vkcube-afr-api10-onecard.log: the whole layer log of that vkcube AFR run (exec=owner pattern=ab, 600 frames), verbatim; the container dry run's vkcube stand-in copies it (TwoCard edit in dual mode).
