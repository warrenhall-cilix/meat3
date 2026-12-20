#include "scenarios.h"

namespace smoke {

const std::vector<Scenario>& all_scenarios() {
    static const std::vector<Scenario> s = {
        {"compute", sc_compute, false, "SSBO transform chain, verified on readback"},
        {"render_dynamic", sc_render_dynamic, false, "offscreen render with dynamic rendering, pixel check"},
        {"render_renderpass", sc_render_renderpass, false, "offscreen render with a render pass + framebuffer, pixel check"},
        {"timeline", sc_timeline, false, "timeline semaphores: host signal/wait, wait-before-signal, counter value"},
        {"binary_chain", sc_binary_chain, false, "binary semaphore chains across queues"},
        {"fences", sc_fences, false, "wait-any/all, reset, status"},
        {"queries", sc_queries, false, "occlusion, timestamp, pipeline statistics (get + copy results)"},
        {"descriptors", sc_descriptors, false, "descriptor update, copy, templates, push, push templates, mutable"},
        {"secondary", sc_secondary, false, "secondary command buffers via vkCmdExecuteCommands"},
        {"mt_record", sc_mt_record, false, "8 threads recording into separate pools"},
        {"mt_submit", sc_mt_submit, false, "threads submitting to one queue, then to every queue, mutex per queue"},
        {"churn", sc_churn, false, "10k mixed object create/destroy"},
        {"thread_exit", sc_thread_exit, false,
         "ruling 33: threads ended inside layer calls (pthread_exit from a SIGQUIT handler as Wine does, pthread_cancel), then a clean exit", true},
        {"bda_capture", sc_bda_capture, false,
         "ruling 32: a buffer and an allocation with application opaque capture addresses (needs --capture-replay)", true},
        {"api10_instance", sc_api10_instance, false,
         "a second instance with apiVersion 1.0 and no extensions, its physical devices and a device (the layer's internal "
         "VK_KHR_get_physical_device_properties2 addition, docs/REALAPPS.md D1)", true},
        {"bda", sc_bda, false, "buffer device address via push constants and a pointer table (windowed with --windowed)"},
        {"hostmem", sc_hostmem, false, "CPU writes to mapped memory every frame, GPU round trip"},
        {"upload_readback", sc_upload_readback, false, "D3D12-style upload heap / readback heap with fences"},
        {"gpu_upload_state", sc_gpu_upload_state, false,
         "ruling 60 / REALAPPS U3: a dispatch writes a buffer in host-visible coherent (upload-class) memory, the CPU reads it after each fence "
         "wait and writes a word of its own in between", true},
        {"upload_storage_ro", sc_upload_storage_ro, false,
         "review F3: a WDB_SMOKE_UPLOAD_MB (24) MiB upload-class buffer bound as a storage buffer through a pipeline that only reads it, "
         "constants written by a second thread every frame, five completion points per frame; prints frame times", true},
        {"upload_partial", sc_upload_partial, false,
         "review F3: a dispatch writes 16 bytes in the middle of a WDB_SMOKE_UPLOAD_MB (24) MiB upload-class buffer, read back every frame "
         "while a second thread writes constants elsewhere in it (copied to a readback buffer and checked)", true},
        {"present", sc_present, true, "swapchain acquire + present (windowed only)"},
        {"present_static", sc_present_static, true,
         "--frames presents of one known clear colour at ~60 Hz, TRANSFER_DST-only swapchain (HUD screenshot test; windowed only)", true},
        {"afr_clear", sc_afr_clear, true,
         "AFR: --frames presents, each cleared (vkCmdClearColorImage) to a colour that is a function of the frame number; prints AFR_EXPECT per frame (windowed only)", true},
        {"afr_draw", sc_afr_draw, true,
         "AFR: as afr_clear with dynamic rendering into the swapchain image: clear colour + a centred quad of a second colour (windowed only)", true},
        {"afr_inflight", sc_afr_inflight, true,
         "AFR: as afr_clear with two frames in flight (waits for the fence of frame k-2; windowed only)", true},
        {"afr_fullsize", sc_afr_fullsize, true,
         "AFR handover measurement: as afr_draw at 2560x1440 (the window asks for it, else the surface decides; --width/--height override), "
         "prints the extent and bytes per frame (windowed only)", true, 2560, 1440},
        {"afr_gpuload", sc_afr_gpuload, true,
         "AFR pacing measurement: as afr_fullsize, two frames in flight, plus one full-screen pass whose fragment shader loops --gpu-load "
         "times per pixel (default 2000; --gpu-load-a / --gpu-load-b per owning device under WDB_AFR_PATTERN, --calibrate <ms> picks "
         "both), presented with --present-mode (default immediate); prints AFR_GPULOAD with the application's frame-time percentiles "
         "and the loads (windowed only)",
         true, 2560, 1440},
        {"afr_vkd3d", sc_afr_vkd3d, true,
         "pair mode stage 3: vkd3d-proton's submit structure (6 vkQueueSubmit2 a frame, transition batches, the serialising binary, an async compute "
         "thread on a second queue anchored by GPU waits / counter reads / processor waits plus unanchored submits, the 2-batch blit submit and the "
         "frame-complete empty submit); needs a second queue of the graphics family (windowed only)",
         true},
        {"afr_mixed", sc_afr_mixed, true,
         "AFR xfer variant: one command buffer per frame uploads into a 1x1 image every third frame, renders, and blits the image to the "
         "swapchain; a separate readback checks the image on A (windowed only)", true},
        {"afr_layout", sc_afr_layout, true,
         "AFR xfer variant: a 16x16 image walks a chain of layouts across frames (barriers in render command buffers), cleared every "
         "third frame (windowed only)", true},
        {"afr_layout_rp", sc_afr_layout_rp, true,
         "AFR xfer variant: as afr_layout with the clear and the first transition done by a legacy render pass (windowed only)", true},
        {"afr_secondary", sc_afr_secondary, true,
         "AFR xfer variant: as afr_mixed with the upload in a secondary and a render-pass-continue secondary in the dynamic rendering "
         "(windowed only)", true},
        {"afr_cached_upload", sc_afr_cached_upload, true,
         "AFR / mirror, Stage 2b P10: every frame a new colour written by the CPU into a HOST_CACHED staging buffer (a ring of three slots) "
         "and copied to a 1x1 image (odd frames through a device-local buffer), blitted to the swapchain; readback of the image on A "
         "(windowed only)", true},
        {"afr_deep", sc_afr_deep, true, "AFR: as afr_clear with three frames in flight and minImageCount = the surface's minimum (windowed only)", true},
        {"afr_recreate", sc_afr_recreate, true,
         "AFR: as afr_inflight; recreates the swapchain with oldSwapchain at frame 15 and destroys it right after a present at frame 30 (needs --frames 40; windowed only)",
         true},
        {"afr_idle", sc_afr_idle, true, "AFR: as afr_clear, vkQueueWaitIdle / vkDeviceWaitIdle alternately right after each present (windowed only)", true},
        {"afr_acquire", sc_afr_acquire, true, "AFR: as afr_inflight, acquires with timeout 0 (spinning) on odd frames and 100 ms on even ones (windowed only)", true},
        {"afr_late", sc_afr_late, true,
         "AFR: as afr_inflight, prints AFR_RESULT per frame; continues on SUBOPTIMAL, recreates the swapchain on OUT_OF_DATE (windowed only)", true},
        {"after_degrade", sc_after_degrade, false,
         "--frames frames after a stalled submit: host-side calls, resets, frees, objects made afterwards, GPU work (mirror stall test)", true},
        {"after_degrade_mt", sc_after_degrade_mt, false,
         "two threads record, submit, wait and destroy for --frames iterations across a stalled submit (mirror stall test)", true},
        {"afr_dep_accum", sc_afr_dep_accum, true,
         "AFR: an image accumulated across frames (loadOp LOAD, additive blend) copied to the swapchain; prints AFR_EXPECT and AFR_SELFCHECK (windowed only)", true},
        {"afr_dep_pingpong", sc_afr_dep_pingpong, true,
         "AFR: two history images, frame k samples history[(k%2)^1] and renders into history[k%2], then blits it (TAA pattern; windowed only)", true},
        {"afr_dep_bindless", sc_afr_dep_bindless, true,
         "AFR: afr_dep_pingpong sampling the history through an update-after-bind descriptor array indexed in the shader, plus a G-buffer cleared every frame and a static image (needs WDB_SMOKE_BINDLESS=1; windowed only)",
         true},
        {"afr_dep_sampled", sc_afr_dep_sampled, true,
         "AFR: a ping-pong history sampled through a one-descriptor set only (DXVK-style: GENERAL, global barriers), presented through three rotating back buffers copied to the swapchain (windowed only)",
         true},
        {"afr_dep_accum_rp", sc_afr_dep_accum_rp, true,
         "AFR: afr_dep_accum with a legacy render pass + framebuffer, implicit layout transitions (windowed only)", true},
        {"afr_dep_static", sc_afr_dep_static, true,
         "AFR: an image rendered once in frame 0 and copied to the swapchain in every frame (P6 when=written; windowed only)", true},
        {"afr_dep_rtkeep", sc_afr_dep_rtkeep, true,
         "AFR: a render target kept in COLOR_ATTACHMENT_OPTIMAL and cleared at the start of every frame (vkd3d-proton's shape, ruling 56); "
         "WDB_SMOKE_RT_ACCESS=memory, WDB_SMOKE_PRESERVE_AT=<k>, WDB_SMOKE_FREEZE_AT=<k> (windowed only)",
         true},
        {"afr_dep_mixed", sc_afr_dep_mixed, true,
         "AFR: one command buffer per frame uploads a texture from CPU-written staging memory and draws with it (windowed only)", true},
        {"afr_dep_occlusion", sc_afr_dep_occlusion, true,
         "AFR: an occlusion query around a draw, read with vkGetQueryPoolResults the frame after (windowed only)", true},
        {"afr_dep_occlusion_copy", sc_afr_dep_occlusion_copy, true,
         "AFR: afr_dep_occlusion resolved with vkCmdCopyQueryPoolResults into a host-readable buffer (windowed only)", true},
        {"afr_dep_readback", sc_afr_dep_readback, true,
         "AFR: each frame renders, copies the whole render target to a host buffer in the same command buffer, host checks after the fence (windowed only)", true},
        {"afr_bufstate", sc_afr_bufstate, true,
         "AFR (ruling 60, REALAPPS R1): a compute dispatch advances a 16-byte state buffer in device-local memory every frame and a draw shows it; "
         "frame k shows the state after k+1 steps (WDB_SMOKE_BUFSTATE_SPLIT=1: the dispatch in its own command buffer; windowed only)", true},
        {"afr_dep_timestamps", sc_afr_dep_timestamps, true,
         "AFR: timestamps at the start and end of each frame's command buffer, checked for the specified ordering only (windowed only)", true},
        {"dep_history", sc_dep_history, true,
         "Stage 2b P5: inter-frame dependencies of every kind for the dependency recon (WDB_AFR_REPORT); DEP_EXPECT per frame from frame 4 "
         "(windowed only)", true},
        {"sparse", sc_sparse, true,
         "ruling 61: a sparse residency texture with only the sampled blocks and the mip tail bound (vkQueueBindSparse with semaphores the "
         "uploads wait on), one block uploaded, the other filled through a buffer aliasing its page, drawn by texelFetch at (0,0) and the "
         "centre; unbound and rebound to another page at frame frames/2 with new colours; a sparse buffer (pages 0 and 2 of four) filled "
         "and read back, then unbound; prints AFR_EXPECT / AFR_SELFCHECK and SPARSE_CHECK (windowed only)",
         true},
        {"afr_xqread", sc_afr_xqread, true,
         "pair mode round 1c (G1-G3): an upload on the second queue in even frame e is drawn by frame e + 1 through an indirect argument "
         "(firstInstance picks a coloured half), with only frame e's render-only batch waiting for it; a conflict command buffer (a "
         "dispatch writing the next frame's indirect arguments in device-local memory, a store into host-visible storage, a readback) "
         "is drawn by the next frame; self-checking, prints AFR_XQREAD (windowed only)",
         true, 1024, 576},
        {"afr_accel", sc_afr_accel, true,
         "pair mode round 5 (ruling 93b): each frame a command buffer with no pipeline updates a top-level acceleration structure in place and "
         "clones it (WDB_SMOKE_ACCEL_QUERY=1: also a compacted-size query), then the frame clears and presents; needs WDB_SMOKE_ACCEL=1 "
         "(acceleration structures enabled); prints AFR_ACCEL (windowed only)",
         true, 640, 360},
        {"afr_split", sc_afr_split, true,
         "pair mode stage 0 (SUBLIST-DESIGN.md): one list per frame mixing BOTH-class work (a buffer-writing dispatch, WDB_SMOKE_SPLIT_QUERY=1: "
         "a buffer-writing draw inside an occlusion query, WDB_SMOKE_ACCEL=1: a top-level structure update) and OWNER-class work (image-only "
         "draws, a timestamp, a readback, a ray-query dispatch and a trace through an image-only ray-tracing pipeline); self-checking the "
         "readback; WDB_SMOKE_SPLIT_QMIX=1|late (round 11, R11-F1): a list run whole on both cards (a WAIT query copy) resets the timestamp "
         "slots the split list writes; =taint (round 12b, REVIEW-L11 L11-1): a list kept whole only by a marked pool X resets the frame pool's "
         "slots in front of the split list; prints AFR_SPLIT (windowed only)",
         true, 640, 360},
        {"afr_xwait", sc_afr_xwait, true,
         "pair mode round 8 (M8-XWAIT.md): frame k writes shared memory (a readback buffer, a query pool, an event, host-visible memory through a "
         "buffer device address), frame k + 1 reads it, on one queue or across two (WDB_SMOKE_XWAIT=same|xq|query|loading|bda|event); no binary "
         "wait on any batch; prints AFR_XWAIT (windowed only)",
         true, 640, 360},
        {"afr_descbuf", sc_afr_descbuf, true,
         "pair mode round 12 (M11-EXTENSIONS.md): each frame one list binds a descriptor buffer holding a storage-buffer descriptor of S (host-"
         "visible with WDB_SMOKE_DESCBUF=hv, device-local with dev) and dispatches a buffer-writing pipeline through it (no descriptor set); "
         "needs VK_EXT_descriptor_buffer (under the pair layer WDB_PAIR_SHOW=descriptor_buffer); self-checking S[0]; prints AFR_DESCBUF (windowed only)",
         true, 640, 360},
        {"afr_gamelike", sc_afr_gamelike, true,
         "AFR tuning workload: a deferred renderer with temporal accumulation (depth pre-pass, --gl-draws G-buffer draws from a mapped ring, "
         "--gl-passes lighting passes, history, post), streaming uploads, occlusion and timestamp queries, optional multi-threaded recording; "
         "self-checking (AFR_EXPECT / AFR_SELFCHECK) and prints AFR_GAMELIKE (windowed only)",
         true, 2560, 1440},
    };
    return s;
}

}  // namespace smoke
