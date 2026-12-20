# fgbridge

Headless Vulkan bridge for the frame-generation card (GPU A). It connects to the layer's exporter (`$XDG_RUNTIME_DIR/wdb-tw.sock`
plus `/dev/shm/wdb-tw`, `src/layer/pair/pair_tw_proto.h`), imports the dma-bufs, and copies every new frame (colour, and motion
and depth when the layer sends them) into one plain file that a Windows program under Wine can map as `Z:\dev\shm\wdb-fgb`.

    fgbridge --pci 0000:03:00.0 [--poll-us 200] [--stats-s 1] [--once N] [--exit-on-close]

Files touched: reads `/dev/shm/wdb-tw` (and the socket); writes `/dev/shm/wdb-fgb` (layout in `fgb_proto.h`, two slots under a
seqlock; created via `wdb-fgb.tmp` + rename; removed on exit or when the game goes away). `--once N` exits 0 after N frames and
prints a `RESULT` line. Build: `tools/fgbridge/build.sh`.
