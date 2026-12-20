// wdb_smoke: a headless (plus optional windowed) Vulkan application that exercises everything WDB's mirror mode must
// handle and checks the results against CPU reference values. Each scenario runs in its own forked child with its own
// VkInstance + VkDevice, so a failure, crash or hang in one cannot affect the others; the parent never touches Vulkan.
//
// Output (stdout and <out>/wdb_smoke-<timestamp>.log):
//   DIAG ...                    device/driver/memory/extension header (once)
//   SMOKE scenario=<n> result=pass|fail|skip reason=... dur_ms=... val_errors=...
//   SMOKE_RESULT pass=.. fail=.. skip=..
// Exit status: 0 no failure, 1 at least one failure, 2 usage error.
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "scenarios.h"

using namespace smoke;

namespace {

struct ChildResult {
    std::string result = "fail", reason;
    uint32_t val_errors = 0;
};

bool wants_window(const Scenario& sc, const Opts& o) {
    return o.windowed && (sc.windowed || std::strcmp(sc.name, "bda") == 0 || std::strcmp(sc.name, "thread_exit") == 0);
}

void print_failure_details(const char* scenario, const Ctx& ctx, const std::vector<std::string>& detail) {
    Reporter& r = Reporter::get();
    for (const std::string& d : detail) r.line("  mismatch: %s", d.c_str());
    if (ctx.props.deviceName[0]) r.line("  %s", ctx.device_line().c_str());
    (void)scenario;
}

// Test hook for the harness itself: WDB_SMOKE_INJECT=<scenario>:<fail|crash|hang|timeout|vkerror> makes that scenario misbehave
// so the failure reporting (mismatch lines, crash/hang isolation, watchdog) can be verified.
void inject_fault(const char* scenario) {
    const char* e = std::getenv("WDB_SMOKE_INJECT");
    if (!e) return;
    const std::string spec = e;
    const size_t colon = spec.find(':');
    if (colon == std::string::npos || spec.substr(0, colon) != scenario) return;
    const std::string mode = spec.substr(colon + 1);
    if (mode == "crash") {
        set_stage("injected crash");
        raise(SIGSEGV);
    } else if (mode == "hang") {
        set_stage("injected hang");
        for (;;) pause();
    } else if (mode == "timeout") {
        throw TimeoutError("injected bounded-wait expiry");
    } else if (mode == "vkerror") {
        throw VkError(VK_ERROR_DEVICE_LOST, "injected vkQueueSubmit");
    } else if (mode == "fail") {
        MismatchLog m;
        for (uint32_t i = 0; i < 40; ++i) m.check("injected[" + std::to_string(i) + "]", i, i + 1);
        throw Fail("injected: " + m.summary(), m.lines());
    }
}

// Runs in the forked child (or in-process with --no-fork).
ChildResult run_scenario_body(const Scenario& sc, const Opts& opt_in, bool diag_only) {
    Opts opt = opt_in;
    if (!opt.size_given && sc.want_w && sc.want_h) {
        opt.width = sc.want_w;
        opt.height = sc.want_h;
    }
    Reporter& R = Reporter::get();
    ChildResult res;
    res.result = "pass";
    Ctx ctx;
    std::vector<std::string> detail;
    try {
        // Wine installs its SIGQUIT handler at start-up, before any Vulkan layer loads (ruling 47): so does thread_exit.
        if (!diag_only && std::strcmp(sc.name, "thread_exit") == 0) install_wine_style_quit_handler();
        ctx.init(opt, diag_only ? opt.windowed : wants_window(sc, opt));
        if (diag_only) {
            ctx.print_diag("DIAG");
            res.reason = ctx.device_line();  // handed to the parent for crash/hang reports
        } else {
            set_stage("%s: start", sc.name);
            inject_fault(sc.name);
            sc.fn(ctx);
        }
    } catch (const Skip& s) {
        res.result = "skip";
        res.reason = s.what();
    } catch (const Fail& f) {
        res.result = "fail";
        res.reason = f.what();
        detail = f.detail;
    } catch (const TimeoutError& e) {
        res.result = "fail";
        res.reason = std::string("timeout: ") + e.what();
    } catch (const VkError& e) {
        res.result = "fail";
        res.reason = std::string("Vulkan error: ") + e.what() + " (stage: " + read_stage() + ")";
    } catch (const std::exception& e) {
        res.result = "fail";
        res.reason = std::string("exception: ") + e.what() + " (stage: " + read_stage() + ")";
    }
    if (res.result == "fail") print_failure_details(sc.name, ctx, detail);
    const bool vvl = ctx.vvl_loaded;
    set_stage("%s: teardown", sc.name);
    ctx.shutdown();
    res.val_errors = g_debug.errors.load();
    const uint32_t warns = g_debug.warnings.load();
    if (res.val_errors || warns) {
        R.line("VALIDATION scenario=%s errors=%u warnings=%u vvl_loaded=%d", sc.name, res.val_errors, warns, vvl ? 1 : 0);
        std::lock_guard<std::mutex> lk(g_debug.mu);
        for (const std::string& m : g_debug.first) R.line("  %s", m.c_str());
    }
    if (res.result == "pass" && vvl && res.val_errors > 0) {
        res.result = "fail";
        res.reason = std::to_string(res.val_errors) + " validation error(s) with the Khronos validation layer loaded";
    }
    return res;
}

const char* sig_name(int s) {
    switch (s) {
        case SIGSEGV: return "SIGSEGV";
        case SIGABRT: return "SIGABRT";
        case SIGBUS: return "SIGBUS";
        case SIGFPE: return "SIGFPE";
        case SIGILL: return "SIGILL";
        case SIGKILL: return "SIGKILL";
        case SIGTERM: return "SIGTERM";
        default: return "signal";
    }
}

double mono_s() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

// Forks, runs `body` in the child and waits (bounded) in the parent.
ChildResult run_forked(const std::string& name, const std::function<ChildResult()>& body, double timeout_s, double global_deadline) {
    int fds[2];
    if (pipe(fds) != 0) {
        ChildResult r;
        r.reason = std::string("pipe failed: ") + std::strerror(errno);
        return r;
    }
    std::fflush(stdout);
    set_stage("%s: forking", name.c_str());
    const pid_t pid = fork();
    if (pid < 0) {
        ChildResult r;
        r.reason = std::string("fork failed: ") + std::strerror(errno);
        close(fds[0]);
        close(fds[1]);
        return r;
    }
    if (pid == 0) {
        close(fds[0]);
        smoke::g_child_result_fd = fds[1];  // thread_exit hands its result over itself, then ends the process with exit()
        ChildResult r = body();
        const std::string msg = encode_child_result(r.result, r.reason, r.val_errors);
        ssize_t w = write(fds[1], msg.data(), msg.size());
        (void)w;
        std::fflush(stdout);
        _exit(0);
    }
    close(fds[1]);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    const double start = mono_s();
    std::string buf;
    int status = 0;
    bool exited = false, timed_out = false, global_out = false;
    auto drain = [&] {
        char b[512];
        ssize_t n;
        while ((n = read(fds[0], b, sizeof b)) > 0) buf.append(b, static_cast<size_t>(n));
    };
    while (!exited) {
        const pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            exited = true;
            break;
        }
        drain();
        const double now = mono_s();
        if (now - start > timeout_s) timed_out = true;
        if (now > global_deadline) timed_out = global_out = true;
        if (timed_out) break;
        timespec ts{0, 10 * 1000 * 1000};
        nanosleep(&ts, nullptr);
    }
    ChildResult r;
    if (timed_out) {
        const std::string stage = read_stage();
        Reporter::get().line("FAIL watchdog: scenario '%s' %s after %.0f s (last stage: %s); killing it", name.c_str(),
                             global_out ? "hit the global watchdog" : "exceeded its time limit", mono_s() - start, stage.c_str());
        kill(pid, SIGKILL);
        for (int i = 0; i < 500 && !exited; ++i) {  // up to 5 s for the kernel to reap a process stuck in a driver
            if (waitpid(pid, &status, WNOHANG) == pid) exited = true;
            else {
                timespec ts{0, 10 * 1000 * 1000};
                nanosleep(&ts, nullptr);
            }
        }
        r.reason = std::string(global_out ? "global watchdog" : "watchdog timeout") + " in stage '" + stage + "'";
        close(fds[0]);
        return r;
    }
    drain();
    close(fds[0]);
    std::string result, reason;
    uint32_t verr = 0;
    if (decode_child_result(buf, &result, &reason, &verr)) {
        r.result = result;
        r.reason = reason;
        r.val_errors = verr;
        // A result followed by a crash or a failing exit status (thread_exit's own process exit) is a failure.
        if (WIFSIGNALED(status)) {
            r.result = "fail";
            r.reason = std::string("crashed after its result: ") + sig_name(WTERMSIG(status)) + " (signal " + std::to_string(WTERMSIG(status)) + ")";
        } else if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
            r.result = "fail";
            r.reason = "exited with status " + std::to_string(WEXITSTATUS(status)) + " after its result";
        }
        return r;
    }
    if (WIFSIGNALED(status))
        r.reason = std::string("crashed: ") + sig_name(WTERMSIG(status)) + " (signal " + std::to_string(WTERMSIG(status)) +
                   ") in stage '" + read_stage() + "'";
    else
        r.reason = "child exited with status " + std::to_string(WEXITSTATUS(status)) + " without a result, stage '" + read_stage() + "'";
    return r;
}

}  // namespace

int main(int argc, char** argv) {
    const std::vector<wdbt::OptSpec> specs = {
        {"scenario", true, "scenario name, comma separated list, or 'all' (default all)"},
        {"list", false, "list the scenarios and exit"},
        {"out", true, "output directory (default: $WDB_LOG_DIR or ./)"},
        {"timeout", true, "hard limit per scenario in seconds (default 120); a hung scenario is killed and fails"},
        {"global-timeout", true, "global watchdog for the whole run in seconds (default 1800)"},
        {"op-timeout", true, "limit for every fence/semaphore/acquire wait in seconds (default 15)"},
        {"seed", true, "seed for the generated test data (default 1)"},
        {"windowed", false, "also run the windowed parts (xcb, else VK_EXT_headless_surface): present, bda with a swapchain"},
        {"no-bda", false, "do not enable bufferDeviceAddress (the bda scenario then skips; chaos exec: a cross-driver pair executes on B only then)"},
        {"frames", true, "frames for hostmem, upload_readback, after_degrade(_mt), present and windowed bda (default 60)"},
        {"width", true, "window width in pixels (default 1280; afr_fullsize 2560); also the headless-surface swapchain width"},
        {"height", true, "window height in pixels (default 720; afr_fullsize 1440)"},
        {"surface-format", true, "swapchain format for present / present_static / afr_*: unorm (default) or srgb"},
        {"present-case", true, "present_static variant: plain (default), no_wait (presents without wait semaphores, after a host fence wait), waits33 (33 wait "
                               "semaphores), recreate (oldSwapchain recreate at frames 40 and 80), two_swapchains (two windows, one present)"},
        {"token", false, "afr_* frame loops: wait at the top of each frame on a timeline semaphore signalled by an empty batch right "
                          "before each present (the frame-start gate's token site), instead of on the frame's fence"},
        {"poll-counter", false, "afr_* frame loops with --token: poll the frame-end timeline's counter value right after the frame-end signal of every frame "
                                 "device B owns (WDB_AFR_PATTERN); AFR_POLL polls=<n> below=<n> at the end (the stall lane, STALL.md)"},
        {"poll-delay-us", true, "with --poll-counter: microseconds between the frame-end signal and the poll (default 0; lavapipe needs about 2000 for A's empty batch to finish)"},
        {"load", true, "afr_* frames: repeat the frame's clear (or its quad) this many more times, the same pixels, to make frames GPU-bound "
                         "(default 0)"},
        {"gpu-load", true, "afr_gpuload: fragment-shader loop iterations per pixel of its full-screen pass (default 2000)"},
        {"content", true, "afr_* draw scenarios (afr_draw, afr_fullsize, afr_gpuload, ...): none (default: flat colours and a quad) | noise | gradient | "
                          "scene: the frame is a full-screen pass of test content for packed transfers (ruling 58, docs/GAMELIKE.md \"Content modes\"); "
                          "UNORM swapchains only"},
        {"gpu-load-a", true, "afr_gpuload: iterations per pixel in the frames device A owns (default --gpu-load)"},
        {"gpu-load-b", true, "afr_gpuload: iterations per pixel in the frames device B owns under WDB_AFR_PATTERN (default --gpu-load); the image stays full size"},
        {"calibrate", true, "afr_gpuload: before the measured frames, time short fenced bursts and pick --gpu-load-a / -b so each device's frame takes about this "
                            "many milliseconds of GPU time (printed in AFR_GPULOAD as load_a= load_b=)"},
        {"present-mode", true, "afr_* swapchains: fifo (default), mailbox or immediate (afr_gpuload defaults to immediate); falls back to fifo when the surface lacks it"},
        {"gl-draws", true, "afr_gamelike: small G-buffer draws per frame (default 3000)"},
        {"gl-passes", true, "afr_gamelike: full-screen lighting passes per frame, 1..16 (default 1)"},
        {"gl-gpu-ms", true, "afr_gamelike: target GPU time per frame in ms, reached by adapting the lighting pass's fragment loop (default 0: none)"},
        {"gl-cpu-ms", true, "afr_gamelike: busy CPU time per frame in ms before recording (default 0)"},
        {"gl-threads", true, "afr_gamelike: G-buffer recording threads, 1..8 (default 1; 2+ record secondary command buffers)"},
        {"xq-parity", true, "afr_xqread: even (default) or odd: the frames that upload (under pattern ab: card A's or card B's; the next frame, on the other card, reads the upload)"},
        {"xq-big-mb", true, "afr_xqread: MiB copied device-local to device-local before the upload's indirect arguments (default 128; 0 = none): it delays the other card's twin, so a read that is not ordered after the upload shows stale arguments"},
        {"gl-upload-mb", true, "afr_gamelike: streaming texture upload through a staging buffer, MiB (default 4; 0 = none)"},
        {"gl-upload-every", true, "afr_gamelike: frames between streaming uploads (default 4)"},
        {"gl-iters", true, "afr_gamelike: lighting-loop iterations per pixel: fixed, or the start value under --gl-gpu-ms (which needs --gl-queries on; AFR_GAMELIKE iters= is the value reached)"},
        {"gl-iters-b", true, "afr_gamelike: lighting-loop iterations per pixel of the frames device B owns under WDB_AFR_PATTERN (default 0: --gl-iters for every frame); a mismatched pair's balance"},
        {"gl-ring", true, "afr_gamelike: on (default): draw data copied from the mapped ring to a device-local storage buffer; off: push constants per draw (no buffer the GPU writes: lavapipe's only memory type is host-visible, so such a write runs the frame on both devices)"},
        {"gl-upload-queue", true, "afr_gamelike: main (default) or second: the streaming upload is submitted on a second queue of the graphics family, the frame waits for it with a semaphore (falls back to main when the device has no such queue)"},
        {"gl-queries", true, "afr_gamelike: on (default) or off: the timestamp pair and the occlusion query (the layer runs frames with timestamps on both devices); ts: the timestamp pair only, no occlusion query (bench 40.19: a conflict list without a non-timestamp query)"},
        {"gl-history", true, "afr_gamelike: on (default) or off: the temporal pass that reads last frame's history target; single: one history image updated in place each frame (through a scratch target and a copy) that both devices write in their own frames, restarting over two frames every period (ruling 66's own history: AFR_EXPECT_OWN gives the pixels when each device reads the history it wrote two frames earlier); pairs: the ping-pong history of on, restarting over two frames every period (ruling 68.10's own pairs: AFR_EXPECT_OWN gives the pixels when each device copies the half it wrote into the other half on its own card)"},
        {"gl-expect", true, "afr_gamelike: what the self-check compares each frame with: sync (default: AFR_EXPECT) | own (--gl-history single or pairs: AFR_EXPECT before the history went own, between AFR_EXPECT_OWN and AFR_EXPECT until the next restart, AFR_EXPECT_OWN exactly from then on; AFR_SELFCHECK_OWN reports the phases)"},
        {"gl-mips", true, "afr_gamelike: off (default) or on: two images with 4 mip levels written every frame (each level cleared to its own value), of which the next frame reads only the base level of one and only the last level of the other (blitted into the lighting's second input; texel (0,0) shows the first, the centre texel the second); not with --gl-static (ruling 65)"},
        {"gl-tex", true, "afr_gamelike: off (default) or on: the lighting adds the streamed texture (--gl-upload-mb, filled with one value per upload) texel for texel, so the checked texels show the last upload; with --gl-upload-every 2 under pattern ab every upload is in card A's frames and card B's frames are right only if the upload reached card B (pair mode's transfer twin, DESIGN-REVIEW.md PMR-9); not with --gl-static or --gl-mips"},
        {"gl-events", true, "afr_gamelike: off (default) or on: the G-buffer's layout transition at the start of its pass is made by vkCmdSetEvent + vkCmdWaitEvents carrying the image barrier (and the event reset after), so pair mode's twin must replay it as a pipeline barrier (DESIGN-REVIEW.md PMR-15)"},
        {"gl-bufw", true, "afr_gamelike: off (default) | own | ts | conflict: a compute dispatch that advances a device-local storage buffer every frame (ruling 60's buffer-writing work): own = in its own command buffer ahead of the frame's in the same batch (pair mode runs it on both cards); ts = the same with a timestamp pair (ruling 75 PMR-1: still both); conflict = inside the frame's command buffer, which also has the readback / queries (a counted conflict: owner only); readback = its own command buffer that also copies the buffer into host-visible memory (ruling 81c: under WDB_PAIR_CONFLICT=both on both cards, =owner on the owner); hvstore = its own command buffer whose dispatch writes a storage buffer in host-visible memory (M1R-11: owner only)"},
        {"gl-bufw-n", true, "afr_gamelike: with --gl-bufw, buffer-writing dispatches per recording, each followed by a barrier (default 1, 1..256; bench 40.19: a list with the dispatch count of a game's big conflict list)"},
        {"gl-bufw-split", true, "afr_gamelike: off (default) or on: with --gl-bufw conflict, a SECOND list first in the frame's batch: one buffer-writing dispatch into a second device-local buffer and a copy of it into host-visible memory (a small readback conflict: under WDB_PAIR_CONFLICT=all on both cards, and with WDB_PAIR_SPLIT=1 a list the driver splits; bench 40.19: a split list beside the treated one); dispatch (round 19b, bench 40.20): the same second list without the copy (no OWNER work: left whole by the driver unless WDB_PAIR_PIPE_OWNER names its pipeline)"},
        {"gl-bufw-pipes", true, "afr_gamelike: with --gl-bufw, compute pipelines (distinct objects of the same shader) the dispatches cycle through (default 1, 1..8)"},
        {"gl-bufw-variants", true, "afr_gamelike: off (default) or on: with --gl-bufw, pipeline i of --gl-bufw-pipes carries a specialization map entry for an id the shader does not use (constantID 4000, value i): the same SPIR-V and behaviour, a distinct pipeline hash (round 19, WDB_PAIR_PIPE_OWNER, bench 40.20)"},
        {"gl-static", true, "afr_gamelike: off (default) or on: an image rendered once, in frame 0, and added to the lighting in every frame (an image written once that must still reach the other device; ruling 66)"},
        {"gl-hist-extra", true, "afr_gamelike: 0..3 more cross-frame images, each read (one texel copied to a buffer) at the frame's start and then cleared by a render pass: 1 depth history (D32, frame size), 2 + motion vectors (R16G16_SFLOAT, frame size), 3 + exposure (R32_SFLOAT, 1x1); default 0 (the cost of dependency synchronisation, AFR.md 17.8)"},
        {"gl-drop-extra", true, "afr_gamelike: with --gl-hist-extra >= 1, at this frame (0: never, the default) wait for every frame in flight by its fence (not an idle), then free the depth history's memory and destroy it, as an application does at a resize or a level change; later frames go without it (ruling 67 review R1: a held copy-in naming it must land before the driver destroys it)"},
        {"gl-load", true, "afr_gamelike: the load operation of the lighting target and of the history being written: dontcare (default) or load (their old contents are kept and a full-screen pass draws over every texel, as Direct3D 12 and OpenGL engines bind a target without a clear: a read to the layer, not to the picture; ruling 63)"},
        {"gl-split", true, "afr_gamelike: how a frame is submitted (ruling 67, AFR.md 17.18): off (default: one command buffer, one submit) | late (a renderer with a late temporal pass: the heavy work into the offscreen targets in its own submit, then the pass that reads last frame's history and writes the new one, then the present pass: three submits) | early (two submits, the history read in the first: the depth pre-pass to the temporal pass, then the present pass)"},
        {"gl-batch", true, "afr_gamelike: with --gl-split, submit (default: each part in its own submit) | one (the parts are the command buffers of ONE batch of one submit: pair mode's split path, bench step 40)"},
        {"gl-hist-rest", true, "afr_gamelike: where the ping-pong history targets rest between frames: sampled (default: SHADER_READ_ONLY_OPTIMAL) or attachment (COLOR_ATTACHMENT_OPTIMAL: moved to SHADER_READ_ONLY by the temporal pass that reads one and by the post that reads the other, back after the post; --gl-history on only)"},
        {"gl-rt-layout", true, "afr_gamelike: where the G-buffer and the lighting target rest between frames: sampled (default: SHADER_READ_ONLY_OPTIMAL, the layout their last read leaves) or attachment (moved back to COLOR_ATTACHMENT_OPTIMAL after their last read, generic access masks: ruling 56's proof can show nothing reads them, AFR.md 17.9)"},
        {"device", true, "physical device index (default: discrete, then integrated, then first)"},
        {"no-fork", false, "run the scenarios in this process (no crash/hang isolation; for debuggers)"},
        {"help", false, "show this help"},
    };
    wdbt::Args args;
    std::string err;
    if (!args.parse(argc, argv, specs, &err)) {
        std::fprintf(stderr, "wdb_smoke: %s\n", err.c_str());
        return 2;
    }
    if (args.has("help")) {
        std::printf("%s", wdbt::Args::help_text("wdb_smoke", "Vulkan smoke test for WDB mirror mode: runs scenarios against CPU reference values.", specs).c_str());
        return 0;
    }
    const std::vector<Scenario>& all = all_scenarios();
    if (args.has("list")) {
        // [full-size]: the scenario asks for its own window size (afr_fullsize, the handover measurement). run_stage3.sh's
        // handover gate runs every scenario with this tag and its smoke_afr_extra step leaves them out.
        for (const Scenario& s : all)
            std::printf("%-18s %s%s%s%s\n", s.name, s.what, s.windowed ? " [windowed only]" : "", s.explicit_only ? " [not in all]" : "",
                        s.want_w && s.want_h ? " [full-size]" : "");
        return 0;
    }
    std::vector<std::string> known;
    std::vector<bool> explicit_only;
    for (const Scenario& s : all) {
        known.push_back(s.name);
        explicit_only.push_back(s.explicit_only);
    }
    std::vector<std::string> chosen;
    if (!select_scenarios(args.str("scenario", "all"), known, &chosen, &err, explicit_only)) {
        std::fprintf(stderr, "wdb_smoke: %s (see --list)\n", err.c_str());
        return 2;
    }
    Opts opt;
    const char* env_out = std::getenv("WDB_LOG_DIR");
    opt.out = args.str("out", env_out && *env_out ? env_out : "./");
    opt.op_timeout_s = args.f64("op-timeout", 15.0);
    opt.seed = args.u64("seed", 1);
    opt.windowed = args.has("windowed");
    opt.token = args.has("token");
    opt.poll_counter = args.has("poll-counter");
    opt.poll_delay_us = static_cast<uint32_t>(args.u64("poll-delay-us", 0));
    opt.load = static_cast<uint32_t>(args.u64("load", 0));
    opt.no_bda = args.has("no-bda");
    opt.frames = static_cast<uint32_t>(args.u64("frames", 60));
    opt.frames_given = args.has("frames");
    opt.size_given = args.has("width") || args.has("height");
    opt.width = static_cast<uint32_t>(args.u64("width", 1280));
    opt.height = static_cast<uint32_t>(args.u64("height", 720));
    if (opt.width < 16 || opt.height < 16 || opt.width > 16384 || opt.height > 16384) {
        std::fprintf(stderr, "wdb_smoke: --width and --height must be 16..16384\n");
        return 2;
    }
    opt.device = args.has("device") ? static_cast<int>(args.u64("device", 0)) : -1;
    opt.surface_format = args.str("surface-format", "unorm");
    if (opt.surface_format != "unorm" && opt.surface_format != "srgb") {
        std::fprintf(stderr, "wdb_smoke: --surface-format must be unorm or srgb\n");
        return 2;
    }
    opt.present_case = args.str("present-case", "plain");
    if (opt.present_case != "plain" && opt.present_case != "no_wait" && opt.present_case != "waits33" && opt.present_case != "recreate" &&
        opt.present_case != "two_swapchains") {
        std::fprintf(stderr, "wdb_smoke: --present-case must be plain, no_wait, waits33, recreate or two_swapchains\n");
        return 2;
    }
    opt.gpu_load = static_cast<uint32_t>(args.u64("gpu-load", 2000));
    {
        const std::string cm = args.str("content", "none");
        opt.content = cm == "none" ? 0u : cm == "noise" ? 1u : cm == "gradient" ? 2u : cm == "scene" ? 3u : 99u;
        if (opt.content == 99u) {
            std::fprintf(stderr, "wdb_smoke: --content must be none, noise, gradient or scene\n");
            return 2;
        }
    }
    opt.gpu_load_a = static_cast<uint32_t>(args.u64("gpu-load-a", opt.gpu_load));
    opt.gpu_load_b = static_cast<uint32_t>(args.u64("gpu-load-b", opt.gpu_load));
    opt.calibrate_ms = args.f64("calibrate", 0.0);
    if (opt.calibrate_ms < 0 || opt.calibrate_ms > 1000) {
        std::fprintf(stderr, "wdb_smoke: --calibrate must be 0..1000 milliseconds\n");
        return 2;
    }
    opt.present_mode = args.str("present-mode", "");
    if (!opt.present_mode.empty() && opt.present_mode != "fifo" && opt.present_mode != "mailbox" && opt.present_mode != "immediate") {
        std::fprintf(stderr, "wdb_smoke: --present-mode must be fifo, mailbox or immediate\n");
        return 2;
    }
    opt.gl_draws = static_cast<uint32_t>(args.u64("gl-draws", 3000));
    opt.gl_passes = static_cast<uint32_t>(args.u64("gl-passes", 1));
    opt.gl_gpu_ms = args.f64("gl-gpu-ms", 0.0);
    opt.gl_cpu_ms = args.f64("gl-cpu-ms", 0.0);
    opt.gl_threads = static_cast<uint32_t>(args.u64("gl-threads", 1));
    opt.gl_iters = static_cast<uint32_t>(args.u64("gl-iters", 0));
    opt.gl_iters_b = static_cast<uint32_t>(args.u64("gl-iters-b", 0));
    opt.gl_upload_mb = static_cast<uint32_t>(args.u64("gl-upload-mb", 4));
    opt.xq_big_mb = static_cast<uint32_t>(args.u64("xq-big-mb", 128));
    {
        const std::string xp = args.str("xq-parity", "even");
        if (xp != "even" && xp != "odd") {
            std::fprintf(stderr, "wdb_smoke: --xq-parity even|odd\n");
            return 2;
        }
        opt.xq_odd = xp == "odd";
    }
    opt.gl_upload_every = static_cast<uint32_t>(args.u64("gl-upload-every", 4));
    opt.gl_hist_extra = static_cast<uint32_t>(args.u64("gl-hist-extra", 0));
    opt.gl_drop_extra = static_cast<uint32_t>(args.u64("gl-drop-extra", 0));
    {
        const std::string rl = args.str("gl-rt-layout", "sampled");
        if (rl != "sampled" && rl != "attachment") {
            std::fprintf(stderr, "wdb_smoke: --gl-rt-layout must be sampled or attachment\n");
            return 2;
        }
        opt.gl_rt_attachment = rl == "attachment";
        const std::string sp = args.str("gl-split", "off");
        if (sp != "off" && sp != "late" && sp != "early") {
            std::fprintf(stderr, "wdb_smoke: --gl-split must be off, late or early\n");
            return 2;
        }
        opt.gl_split = sp == "late" ? 1u : sp == "early" ? 2u : 0u;
        const std::string gb = args.str("gl-batch", "submit");
        if (gb != "submit" && gb != "one") {
            std::fprintf(stderr, "wdb_smoke: --gl-batch must be submit or one\n");
            return 2;
        }
        opt.gl_batch_one = gb == "one";
        const std::string hr = args.str("gl-hist-rest", "sampled");
        if (hr != "sampled" && hr != "attachment") {
            std::fprintf(stderr, "wdb_smoke: --gl-hist-rest must be sampled or attachment\n");
            return 2;
        }
        opt.gl_hist_attachment = hr == "attachment";
        const std::string gload = args.str("gl-load", "dontcare");
        if (gload != "dontcare" && gload != "load") {
            std::fprintf(stderr, "wdb_smoke: --gl-load must be dontcare or load\n");
            return 2;
        }
        opt.gl_load = gload == "load";
    }
    if (opt.gl_hist_extra > 3) {
        std::fprintf(stderr, "wdb_smoke: --gl-hist-extra must be 0..3\n");
        return 2;
    }
    {
        const std::string h = args.str("gl-history", "on");
        if (h != "on" && h != "off" && h != "single" && h != "pairs") {
            std::fprintf(stderr, "wdb_smoke: --gl-history must be on, off, single or pairs\n");
            return 2;
        }
        opt.gl_history = h != "off";
        opt.gl_history_single = h == "single";
        opt.gl_history_pairs = h == "pairs";
        const std::string ge = args.str("gl-expect", "sync");
        if (ge != "sync" && ge != "own") {
            std::fprintf(stderr, "wdb_smoke: --gl-expect must be sync or own\n");
            return 2;
        }
        opt.gl_expect_own = ge == "own";
        const std::string st = args.str("gl-static", "off");
        if (st != "on" && st != "off") {
            std::fprintf(stderr, "wdb_smoke: --gl-static must be on or off\n");
            return 2;
        }
        opt.gl_static = st == "on";
        const std::string mp = args.str("gl-mips", "off");
        if ((mp != "on" && mp != "off") || (mp == "on" && opt.gl_static)) {
            std::fprintf(stderr, "wdb_smoke: --gl-mips must be on or off, and not on with --gl-static on\n");
            return 2;
        }
        opt.gl_mips = mp == "on";
        const std::string q = args.str("gl-queries", "on");
        if (q != "on" && q != "off" && q != "ts") {
            std::fprintf(stderr, "wdb_smoke: --gl-queries must be on, off or ts\n");
            return 2;
        }
        opt.gl_queries = q != "off";
        opt.gl_occl = q == "on";
        const std::string r = args.str("gl-ring", "on");
        if (r != "on" && r != "off") {
            std::fprintf(stderr, "wdb_smoke: --gl-ring must be on or off\n");
            return 2;
        }
        opt.gl_ring = r == "on";
        const std::string uq = args.str("gl-upload-queue", "main");
        if (uq != "main" && uq != "second") {
            std::fprintf(stderr, "wdb_smoke: --gl-upload-queue must be main or second\n");
            return 2;
        }
        opt.gl_upload_second = uq == "second";
        const std::string gt = args.str("gl-tex", "off");
        if ((gt != "on" && gt != "off") || (gt == "on" && (opt.gl_static || opt.gl_mips))) {
            std::fprintf(stderr, "wdb_smoke: --gl-tex must be on or off, and not on with --gl-static on or --gl-mips on\n");
            return 2;
        }
        opt.gl_tex = gt == "on";
        const std::string ge2 = args.str("gl-events", "off");
        if (ge2 != "on" && ge2 != "off") {
            std::fprintf(stderr, "wdb_smoke: --gl-events must be on or off\n");
            return 2;
        }
        opt.gl_events = ge2 == "on";
        const std::string bw = args.str("gl-bufw", "off");
        if (bw != "off" && bw != "own" && bw != "ts" && bw != "conflict" && bw != "readback" && bw != "hvstore") {
            std::fprintf(stderr, "wdb_smoke: --gl-bufw must be off, own, ts, conflict, readback or hvstore\n");
            return 2;
        }
        opt.gl_bufw = bw == "own" ? 1u : bw == "ts" ? 2u : bw == "conflict" ? 3u : bw == "readback" ? 4u : bw == "hvstore" ? 5u : 0u;
        opt.gl_bufw_n = static_cast<uint32_t>(args.u64("gl-bufw-n", 1));
        opt.gl_bufw_pipes = static_cast<uint32_t>(args.u64("gl-bufw-pipes", 1));
        const std::string bws = args.str("gl-bufw-split", "off");
        if ((bws != "off" && bws != "on" && bws != "dispatch") || (bws != "off" && opt.gl_bufw != 3u)) {
            std::fprintf(stderr, "wdb_smoke: --gl-bufw-split must be off, on or dispatch (on / dispatch only with --gl-bufw conflict)\n");
            return 2;
        }
        opt.gl_bufw_split = bws == "on" ? 1u : bws == "dispatch" ? 2u : 0u;
        const std::string bwv = args.str("gl-bufw-variants", "off");
        if (bwv != "off" && bwv != "on") {
            std::fprintf(stderr, "wdb_smoke: --gl-bufw-variants must be off or on\n");
            return 2;
        }
        opt.gl_bufw_variants = bwv == "on";
        if (opt.gl_bufw_n < 1 || opt.gl_bufw_n > 256 || opt.gl_bufw_pipes < 1 || opt.gl_bufw_pipes > 8) {
            std::fprintf(stderr, "wdb_smoke: --gl-bufw-n must be 1..256 and --gl-bufw-pipes 1..8\n");
            return 2;
        }
    }
    if (opt.gl_passes < 1 || opt.gl_passes > 16 || opt.gl_threads < 1 || opt.gl_threads > 8 || opt.gl_upload_mb > 256 || opt.gl_draws > 100000 ||
        opt.gl_gpu_ms < 0 || opt.gl_cpu_ms < 0 || opt.gl_gpu_ms > 1000 || opt.gl_cpu_ms > 1000) {
        std::fprintf(stderr, "wdb_smoke: --gl-passes 1..16, --gl-threads 1..8, --gl-upload-mb 0..256, --gl-draws 0..100000, --gl-*-ms 0..1000\n");
        return 2;
    }
    const double timeout_s = args.f64("timeout", 120.0);
    const double global_s = args.f64("global-timeout", 1800.0);
    const bool fork_mode = !args.has("no-fork");
    if (!args.error().empty()) {
        std::fprintf(stderr, "wdb_smoke: %s\n", args.error().c_str());
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);

    Reporter& R = Reporter::get();
    R.open("wdb_smoke", opt.out);
    init_stage_shm();
    const double t_start = mono_s();
    const double deadline = t_start + global_s;
    R.line("SMOKE_START tool=wdb_smoke scenarios=%zu seed=%llu windowed=%d frames=%u timeout_s=%.0f op_timeout_s=%.0f isolation=%s log=%s",
           chosen.size(), static_cast<unsigned long long>(opt.seed), opt.windowed ? 1 : 0, opt.frames, timeout_s, opt.op_timeout_s,
           fork_mode ? "fork" : "none", R.path().empty() ? "-" : R.path().c_str());

    std::string device_line;
    // Diagnostics header: its own throwaway instance + device, so a driver crash here is reported, not fatal.
    {
        Scenario diag{"diagnostics", nullptr, false, ""};
        auto body = [&] {
            g_debug.errors = 0;
            g_debug.warnings = 0;
            return run_scenario_body(diag, opt, true);
        };
        const ChildResult r = fork_mode ? run_forked("diagnostics", body, timeout_s, deadline) : body();
        if (r.result != "pass") R.line("DIAG unavailable: %s (%s)", r.reason.c_str(), r.result.c_str());
        else device_line = r.reason;
    }

    unsigned pass = 0, fail = 0, skip = 0;
    bool global_dead = false;
    for (const std::string& name : chosen) {
        const Scenario* sc = nullptr;
        for (const Scenario& s : all)
            if (name == s.name) sc = &s;
        const double t0 = mono_s();
        ChildResult r;
        if (global_dead || t0 > deadline) {
            global_dead = true;
            r.result = "fail";
            r.reason = "not run: global watchdog expired";
        } else if (sc->windowed && !opt.windowed) {
            r.result = "skip";
            r.reason = "windowed only (run with --windowed)";
        } else {
            auto body = [&] {
                g_debug.errors = 0;
                g_debug.warnings = 0;
                g_debug.first.clear();
                return run_scenario_body(*sc, opt, false);
            };
            r = fork_mode ? run_forked(name, body, timeout_s, deadline) : body();
            if (r.reason.find("global watchdog") == 0) global_dead = true;
        }
        const uint64_t dur_ms = static_cast<uint64_t>((mono_s() - t0) * 1000.0);
        const bool no_child_report = r.reason.find("crashed:") == 0 || r.reason.find("watchdog") != std::string::npos ||
                                     r.reason.find("child exited") == 0 || r.reason.find("global watchdog") != std::string::npos;
        if (r.result == "fail" && no_child_report && !device_line.empty()) R.line("  %s", device_line.c_str());
        R.line("%s", smoke_line(name, r.result, r.reason, dur_ms, r.val_errors).c_str());
        (r.result == "pass" ? pass : r.result == "skip" ? skip : fail)++;
    }
    R.line("%s", smoke_result_line(pass, fail, skip).c_str());
    R.line("SMOKE_DONE total_s=%.1f log=%s", mono_s() - t_start, R.path().empty() ? "-" : R.path().c_str());
    R.close();
    return fail ? 1 : 0;
}
