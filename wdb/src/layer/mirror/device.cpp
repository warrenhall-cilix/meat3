// Mirror mode, device: creation of A (filtered create info plus the layer's own requirements) and B, the topology
// probe, queues, destruction in the order B then A, and the leak report.
#include <algorithm>
#include <cstring>
#include <memory>

#include "generated/enum_strings.h"
#include "generated/mirror_cmds.h"
#include "layer/mirror/chain.h"
#include "layer/mirror/dep.h"
#include "layer/mirror/afr_bufreg.h"
#include "layer/mirror/afr_depsync.h"
#include "layer/mirror/afr_depsync_overlap.h"
#include "layer/mirror/afr_own_queue.h"
#include "layer/mirror/afr_screen.h"
#include "layer/mirror/afr_screen_rt.h"
#include "layer/mirror/afr_truedone_rt.h"
#include "layer/mirror/capture_replay.h"
#include "layer/mirror/memory.h"
#include "layer/mirror/mirror.h"
#include "layer/mirror/policy.h"
#include "layer/mirror/sparse.h"
#include "layer/mirror/state.h"

namespace wdb::mirror {
namespace {

std::atomic<int> g_live_devices{0};

bool has_name(const std::vector<std::string>& v, const char* n) { return std::find(v.begin(), v.end(), n) != v.end(); }
bool has_name(const std::vector<const char*>& v, const char* n) {
    return std::any_of(v.begin(), v.end(), [&](const char* s) { return std::strcmp(s, n) == 0; });
}

std::vector<std::string> device_ext_names(PFN_vkEnumerateDeviceExtensionProperties fn, VkPhysicalDevice pd) {
    std::vector<std::string> out;
    if (!fn) return out;
    uint32_t n = 0;
    if (fn(pd, nullptr, &n, nullptr) != VK_SUCCESS || n == 0) return out;
    std::vector<VkExtensionProperties> v(n);
    if (fn(pd, nullptr, &n, v.data()) < 0) return out;
    v.resize(n);
    for (const VkExtensionProperties& e : v) out.emplace_back(e.extensionName, strnlen(e.extensionName, sizeof e.extensionName));
    return out;
}

// bufferDeviceAddress / bufferDeviceAddressCaptureReplay as the physical device reports them.
void query_bda(PFN_vkGetPhysicalDeviceFeatures2 fn, VkPhysicalDevice pd, bool* bda, bool* replay) {
    *bda = *replay = false;
    if (!fn) return;
    VkPhysicalDeviceBufferDeviceAddressFeatures b{};
    b.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
    VkPhysicalDeviceFeatures2 f2{};
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f2.pNext = &b;
    fn(pd, &f2);
    *bda = b.bufferDeviceAddress == VK_TRUE;
    *replay = *bda && b.bufferDeviceAddressCaptureReplay == VK_TRUE;
}

// The chain A gets: the application's chain with bufferDeviceAddress (and capture/replay) switched on. An existing
// VkPhysicalDeviceVulkan12Features / VkPhysicalDeviceBufferDeviceAddressFeatures node is replaced by an edited copy
// (the nodes before it are copied too; the rest of the chain is shared); without one a new node is prepended.
// `ok` = false: the chain could not be copied (an unknown node before the target); the original is returned.
const void* with_bda(const void* head, bool replay, UnwrapCtx& c, bool* ok) {
    *ok = true;
    const VkBaseInStructure* target = find_chain_node(head, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    if (!target) target = find_chain_node(head, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES);
    auto enable = [&](VkBaseOutStructure* n) {
        if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
            auto* f = reinterpret_cast<VkPhysicalDeviceVulkan12Features*>(n);
            f->bufferDeviceAddress = VK_TRUE;
            if (replay) f->bufferDeviceAddressCaptureReplay = VK_TRUE;
        } else {
            auto* f = reinterpret_cast<VkPhysicalDeviceBufferDeviceAddressFeatures*>(n);
            f->bufferDeviceAddress = VK_TRUE;
            if (replay) f->bufferDeviceAddressCaptureReplay = VK_TRUE;
        }
    };
    if (!target) {
        auto* n = c.alloc<VkPhysicalDeviceBufferDeviceAddressFeatures>(1);
        if (!n) {
            *ok = false;
            return head;
        }
        *n = VkPhysicalDeviceBufferDeviceAddressFeatures{};
        n->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
        n->pNext = const_cast<void*>(head);
        enable(reinterpret_cast<VkBaseOutStructure*>(n));
        return n;
    }
    VkBaseOutStructure* first = nullptr;
    VkBaseOutStructure* last = nullptr;
    for (auto* n = static_cast<const VkBaseInStructure*>(head);; n = n->pNext) {
        VkBaseOutStructure* cp = copy_chain_node(n, c);
        if (!cp) {
            *ok = false;
            return head;
        }
        if (last) last->pNext = cp;
        else first = cp;
        last = cp;
        if (n == target) {
            cp->pNext = reinterpret_cast<VkBaseOutStructure*>(const_cast<VkBaseInStructure*>(target->pNext));  // the tail is shared with the application's chain
            enable(cp);
            break;
        }
    }
    return first;
}

// Ruling 57: timelineSemaphore as the physical device reports it.
void query_timeline(PFN_vkGetPhysicalDeviceFeatures2 fn, VkPhysicalDevice pd, bool* out) {
    *out = false;
    if (!fn) return;
    VkPhysicalDeviceTimelineSemaphoreFeatures t{};
    t.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
    VkPhysicalDeviceFeatures2 f2{};
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f2.pNext = &t;
    fn(pd, &f2);
    *out = t.timelineSemaphore == VK_TRUE;
}

// The chain with timelineSemaphore switched on, as with_bda: an existing VkPhysicalDeviceVulkan12Features or
// VkPhysicalDeviceTimelineSemaphoreFeatures node is replaced by an edited copy (the nodes before it copied, the tail shared);
// without one a VkPhysicalDeviceTimelineSemaphoreFeatures node is prepended. ok = false: the chain could not be copied.
const void* with_timeline(const void* head, UnwrapCtx& c, bool* ok) {
    *ok = true;
    const VkBaseInStructure* target = find_chain_node(head, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    if (!target) target = find_chain_node(head, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES);
    auto enable = [&](VkBaseOutStructure* n) {
        if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) reinterpret_cast<VkPhysicalDeviceVulkan12Features*>(n)->timelineSemaphore = VK_TRUE;
        else reinterpret_cast<VkPhysicalDeviceTimelineSemaphoreFeatures*>(n)->timelineSemaphore = VK_TRUE;
    };
    if (!target) {
        auto* n = c.alloc<VkPhysicalDeviceTimelineSemaphoreFeatures>(1);
        if (!n) {
            *ok = false;
            return head;
        }
        *n = VkPhysicalDeviceTimelineSemaphoreFeatures{};
        n->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
        n->pNext = const_cast<void*>(head);
        enable(reinterpret_cast<VkBaseOutStructure*>(n));
        return n;
    }
    if (target->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES
            ? reinterpret_cast<const VkPhysicalDeviceVulkan12Features*>(target)->timelineSemaphore
            : reinterpret_cast<const VkPhysicalDeviceTimelineSemaphoreFeatures*>(target)->timelineSemaphore)
        return head;  // the application asked for it
    VkBaseOutStructure* first = nullptr;
    VkBaseOutStructure* last = nullptr;
    for (auto* n = static_cast<const VkBaseInStructure*>(head);; n = n->pNext) {
        VkBaseOutStructure* cp = copy_chain_node(n, c);
        if (!cp) {
            *ok = false;
            return head;
        }
        if (last) last->pNext = cp;
        else first = cp;
        last = cp;
        if (n == target) {
            cp->pNext = reinterpret_cast<VkBaseOutStructure*>(const_cast<VkBaseInStructure*>(target->pNext));
            enable(cp);
            break;
        }
    }
    return first;
}

thread_local MDev* t_front_dev = nullptr;
PFN_vkVoidFunction front_gdpa(VkDevice, const char* name) {
    MDev* md = t_front_dev;
    if (!md) return nullptr;
    Route r = route_device_proc(name, md->api_version, md->app_exts);
    return r.kind == RouteKind::Mirror ? r.fn : nullptr;
}

void report_leaks() {
    // The wrapper counters are process-wide: only meaningful when this is the last mirror device.
    if (g_live_devices.load() != 1) return;
    size_t total = 0;
    for (size_t t = 1; t <= kWrapTypeCount; ++t) {
        const size_t n = wrapped_live(static_cast<WrapType>(t));
        if (!n) continue;
        total += n;
        WDB_LOG_ERROR("MIRROR_LEAK type=%s live=%zu", gen::enum_name_VkObjectType(static_cast<int64_t>(kWrapObjectType[t])), n);
    }
    if (total) WDB_LOG_ERROR("MIRROR_LEAK total=%zu (wrapped objects still alive at vkDestroyDevice)", total);
}

void register_queue(MDev& md, uint32_t family, uint32_t index, VkQueue a) {
    if (!a) return;
    std::lock_guard<wdb::UMutex> lk(md.qmu);
    for (const QueueEntry& e : md.queues)
        if (e.a == a) return;
    QueueEntry e{a, VK_NULL_HANDLE, family, index};
    if (md.hetero) {
        // chaos exec (H6): B's slot for this A queue; two A queues may share one B queue (the B-queue lock serialises them)
        const hetero::HeteroDev::Slot* sl = md.hetero->slot_of(family, index);
        if (sl && sl->b.family != hetero::kNone) {
            e.b = icd_get_queue(md.icd_b, sl->b.family, sl->b.index);
            e.b_family = sl->b.family;
            e.b_index = sl->b.index;
            e.b_shared = sl->shared;
        }
        WDB_LOG_INFO("MIRROR_CHAOS_MAP queue_slot a=%u:%u b=%s shared=%d", family, index,
                     sl && sl->b.family != hetero::kNone ? (std::to_string(sl->b.family) + ":" + std::to_string(sl->b.index)).c_str() : "none",
                     sl && sl->shared ? 1 : 0);
    } else {
        e.b = icd_get_queue(md.icd_b, family, index);  // B's queue is prepared by icd_get_queue
    }
    if (md.inst && md.inst->afr.requested) {
        // AFR: the A queue's layer mutex (P1 F10); the layer's own queue when it shares this one (P9) already has one
        e.aq = md.own.aq && md.own.family == family && md.own.index == index ? md.own.aq : &md.aq_store.emplace_back();
    }
    md.queues.push_back(e);
}

// AFR P9 (DECISIONS 22): the queue prepare_device_create asked for. Fetched below the loader, so it gets the loader's dispatch
// pointer before any call (as the transport's self-test queue; the application's own vkGetDeviceQueue of a shared one sets the
// same). Its layer mutex is made now: register_queue gives a shared queue's entry the same one.
void take_own_queue(MDev& md, const DeviceCreate& dc) {
    md.own.why = dc.own_why;
    if (!dc.own) return;
    VkQueue q = VK_NULL_HANDLE;
    md.tab[0]->GetDeviceQueue(md.dev[0], dc.own_family, dc.own_index, &q);
    if (!q || !md.data || !md.data->set_loader_data || md.data->set_loader_data(md.dev[0], q) != VK_SUCCESS) {
        md.own.why = "no_queue";
        return;
    }
    std::lock_guard<wdb::UMutex> lk(md.qmu);
    md.own.q = q;
    md.own.family = dc.own_family;
    md.own.index = dc.own_index;
    md.own.how = dc.own_how;
    md.own.aq = &md.aq_store.emplace_back();
}

}  // namespace

VkResult prepare_device_create(InstanceData& inst, VkPhysicalDevice pd, const VkDeviceCreateInfo* app, DeviceCreate& out) {
    InstanceState* st = inst.mirror;
    out.api_version = inst.api_version;
    UnwrapCtx c("vkCreateDevice", kCmd_vkCreateDevice);

    // 1. The application's extensions: what it may not see is dropped.
    out.a_exts.clear();
    for (uint32_t i = 0; i < app->enabledExtensionCount; ++i) {
        const char* n = app->ppEnabledExtensionNames[i];
        if (!n) continue;
        // chaos exec (3.3.1, check.defects c): the application is shown the intersection; what it enables anyway still reaches A,
        // and B gets it only when B has it (plan_b_device keeps B's list to what B has).
        const hetero::AppExtRoute rt = hetero::route_app_ext(ext_visible_to_app(n), st->pair != nullptr, st->pair && st->pair->b_has(n));
        if (rt.a) {
            out.a_exts.push_back(n);
            out.app_exts.emplace_back(n);
        }
        if (rt.why && !rt.a)
            WDB_LOG_WARN("MIRROR_EXT_DROPPED ext=%s reason=%s (the application enabled an extension the layer does not offer)", n, rt.why);
        else if (rt.why)
            WDB_LOG_WARN("MIRROR_EXT_DROPPED ext=%s reason=%s device=B (device B does not have it; A keeps it; B degrades where it cannot follow)", n, rt.why);
    }

    // 2. The layer's own requirements, on both devices, only where both support them and their dependencies hold.
    const std::vector<std::string> sup_a = device_ext_names(inst.table.EnumerateDeviceExtensionProperties, pd);
    const std::vector<std::string> sup_b = device_ext_names(st->bring.itab.EnumerateDeviceExtensionProperties, st->bring.phys);
    auto both = [&](const char* n) { return has_name(sup_a, n) && has_name(sup_b, n); };
    std::string added;
    auto add = [&](const char* n) {
        if (has_name(out.a_exts, n)) return;
        out.a_exts.push_back(n);
        added += (added.empty() ? "" : ",");
        added += n;
    };
    static const char* const kInternal[] = {"VK_KHR_external_memory",         "VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf",
                                            "VK_KHR_external_semaphore",      "VK_KHR_external_semaphore_fd", "VK_EXT_external_memory_host"};
    const bool v11 = inst.api_version >= VK_API_VERSION_1_1;  // the dependencies of the extensions below are core from 1.1
    if (v11) {
        for (const char* n : kInternal)
            if (both(n)) add(n);
    }
    // A's vkGetPhysicalDeviceFeatures2 as A's instance allows it (a 1.0 application: the KHR spelling the layer enabled; review F10).
    const PFN_vkGetPhysicalDeviceFeatures2 a_features2 =
        props2_pick(inst.table.GetPhysicalDeviceFeatures2, inst.table.GetPhysicalDeviceFeatures2KHR, st->a_props2);
    bool bda_a = false, replay_a = false, bda_b = false, replay_b = false;
    bool want_bda = false;
    if (inst.api_version >= VK_API_VERSION_1_2) {
        want_bda = true;
    } else if (v11 && both("VK_KHR_buffer_device_address")) {
        add("VK_KHR_buffer_device_address");
        want_bda = true;
    }
    // AFR transport (docs/stage2b/P2-transport.md T5): FOREIGN queue-family ownership between the two devices. afr mode only,
    // so mirror mode's internal_added is unchanged (F14, DECISIONS 10); appended last.
    if (v11 && st->afr.requested && both("VK_EXT_queue_family_foreign")) add("VK_EXT_queue_family_foreign");
    if (want_bda) {
        query_bda(a_features2, pd, &bda_a, &replay_a);
        query_bda(st->bring.itab.GetPhysicalDeviceFeatures2, st->bring.phys, &bda_b, &replay_b);
    }

    // 3. The application's own bufferDeviceAddress request (decides b_exec), then the chain for A.
    const VkBaseInStructure* v12 = find_chain_node(app->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    const VkBaseInStructure* bda = find_chain_node(app->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES);
    const VkBaseInStructure* bda_ext = find_chain_node(app->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_EXT);
    out.app_bda = (v12 && reinterpret_cast<const VkPhysicalDeviceVulkan12Features*>(v12)->bufferDeviceAddress) ||
                  (bda && reinterpret_cast<const VkPhysicalDeviceBufferDeviceAddressFeatures*>(bda)->bufferDeviceAddress) ||
                  (bda_ext && reinterpret_cast<const VkPhysicalDeviceBufferDeviceAddressFeaturesEXT*>(bda_ext)->bufferDeviceAddress);

    const void* a_head = app->pNext;
    out.a_bda = out.app_bda;
    out.bda_replay = false;
    const bool both_bda = want_bda && bda_a && bda_b;
    // Ruling 32: where the replay probe is not run (NVIDIA proprietary, one physical device) capture/replay is not enabled
    // either: B can never be address-paired there, and capture/replay allocations of two devices in one VA space start in the
    // same reserved range (2026-11-18: "VA Space alloc failed" kernel lines under vkd3d-proton with capture/replay on).
    const bool nv_a = st->bring.a.has_driver && st->bring.a.driver_id == static_cast<uint32_t>(VK_DRIVER_ID_NVIDIA_PROPRIETARY);
    // WDB_TEST_REPLAY_PROBE=skip keeps the rule's consequences (ruling 32 d); the application's own capture/replay features
    // and addresses never reach B on such a pair (32 a, b: plan_capture_replay).
    const CaptureReplayPlan crp = plan_capture_replay(same_physical_device(st->bring.a, st->bring.b), nv_a, st->replay_knob);
    if (!crp.layer_replay) replay_a = replay_b = false;
    out.b_capture_off = crp.b_capture_off;
    // chaos exec (H11): capture/replay only on a pair that may replay addresses (same driver)
    // ruling 42: or, behind WDB_TEST_XREPLAY=probe, a cross-driver pair with B = RADV, for an application that uses addresses
    const bool replay_ok = replay_a && replay_b && (!st->pair || st->pair->replay_allowed || (st->pair->xreplay && out.app_bda));
    if (both_bda && !bda_ext) {  // the EXT variant cannot share a chain with the KHR/core struct
        bool ok = true;
        const void* h = with_bda(a_head, replay_ok, c, &ok);
        if (ok) {
            a_head = h;
            out.a_bda = true;
            out.bda_replay = replay_ok;
        } else {
            WDB_LOG_WARN("MIRROR_DEVICE_CHAIN could not add bufferDeviceAddress to the create info (unknown structure in the chain); BDA capture/replay probe is skipped");
        }
    } else if (out.app_bda) {
        out.bda_replay = false;  // the application's own BDA request stands, without capture/replay
    }

    // Ruling 57 (WDB_AFR_DEPSYNC_WAIT=gpu only; nothing changes otherwise): timelineSemaphore on both devices for the overlapped
    // history copy. Core since 1.2; enabled by editing the chain as bufferDeviceAddress is (B's chain is copied from A's below).
    // Ruling 67a: WDB_AFR_DEPSYNC_WAIT=auto (the default) means gpu on a pair of two RADV devices, cpu otherwise.
    out.pair_two = !same_physical_device(st->bring.a, st->bring.b);
    // Ruling 67a: auto means gpu only on a RADV pair.
    out.pair_radv = afr::dsync::overlap::radv_pair(st->bring.a.has_driver, st->bring.a.driver_id, st->bring.b.has_driver, st->bring.b.driver_id);
    if (st->afr.requested && afr::dsync::overlap::wants_gpu(static_cast<afr::dsync::overlap::Wait>(st->afr.depsync_wait), out.pair_two, out.pair_radv)) {
        namespace ov = afr::dsync::overlap;
        ov::Fallback why = ov::Fallback::None;
        if (inst.api_version < VK_API_VERSION_1_2) {
            why = ov::Fallback::ApiVersion;
        } else {
            bool ta = false, tb = false;
            query_timeline(a_features2, pd, &ta);
            query_timeline(st->bring.itab.GetPhysicalDeviceFeatures2, st->bring.phys, &tb);
            if (!ta || !tb) {
                why = ov::Fallback::NoFeature;
            } else {
                bool ok = true;
                const void* h = with_timeline(a_head, c, &ok);
                if (ok) a_head = h;
                else why = ov::Fallback::Chain;
            }
        }
        out.timeline = why == ov::Fallback::None;
        out.timeline_why = static_cast<uint8_t>(why);
    }

    out.ext_host = has_name(out.a_exts, "VK_EXT_external_memory_host");
    out.ext_dmabuf = has_name(out.a_exts, "VK_KHR_external_memory_fd") && has_name(out.a_exts, "VK_EXT_external_memory_dma_buf");
    out.ext_foreign = has_name(out.a_exts, "VK_EXT_queue_family_foreign");

    out.a_info = *app;
    out.a_info.pNext = a_head;
    out.a_info.enabledExtensionCount = static_cast<uint32_t>(out.a_exts.size());
    out.a_info.ppEnabledExtensionNames = out.a_exts.data();

    // 4. B gets the same device without the loader's structures.
    size_t dropped = 0;
    const hetero::HeteroPair* pair = st->pair.get();
    const void* b_head = copy_chain(
        a_head, 1, c,
        [&](const VkBaseInStructure* n) { return n->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO || (pair && hetero::b_chain_drop(*pair, n)); },
        [&](const VkBaseInStructure* n) {
            ++dropped;
            WDB_LOG_WARN("MIRROR_DEVICE_CHAIN structure of unknown size dropped for device B (sType=%d)", static_cast<int>(n->sType));
        },
        [&](VkBaseOutStructure* n) {
            // Ruling 32 a: A keeps what the application asked; B's copy has no capture/replay feature (every *CaptureReplay
            // member of the generated feature table). The layer's own bufferDeviceAddressCaptureReplay is off here already.
            if (out.b_capture_off) out.b_capture_cleared += clear_capture_replay_features(n);
        });
    if (!c.ok()) return VK_ERROR_OUT_OF_HOST_MEMORY;
    if (out.b_capture_cleared)
        WDB_LOG_INFO("MIRROR_DEVICE_CHAIN %u capture/replay feature(s) of the application cleared for device B (one shared VA space, ruling 32)",
                     out.b_capture_cleared);
    out.b_exts = out.a_exts;
    out.b_info = out.a_info;
    out.b_info.pNext = b_head;
    out.b_info.ppEnabledExtensionNames = out.b_exts.data();
    if (pair) {
        // chaos exec (H6, 3.6.2): B's own queue infos (A's families mapped) and only the extensions B has
        out.b_planned = hetero::plan_b_device(*pair, &out.b_info, inst.api_version, &out.b_plan);
        if (out.b_planned) {
            out.b_info.queueCreateInfoCount = static_cast<uint32_t>(out.b_plan.queues.size());
            out.b_info.pQueueCreateInfos = out.b_plan.queues.data();
            out.b_info.enabledExtensionCount = static_cast<uint32_t>(out.b_plan.exts.size());
            out.b_info.ppEnabledExtensionNames = out.b_plan.exts.data();
        }
    }

    // Screen timing (WDB_AFR_SCREEN, AFR.md 19): VK_KHR_present_id + present_wait on A only (B never presents), after B's
    // copy; not in internal_added. Only when the knob asks, A has both with their features, and nothing in the chain names them.
    if (screen_rt::knob()) {
        namespace scr = afr::screen;
        scr::DeviceCaps caps;
        caps.has_present_id = has_name(sup_a, "VK_KHR_present_id");
        caps.has_present_wait = has_name(sup_a, "VK_KHR_present_wait");
        caps.has_present_timing = has_name(sup_a, "VK_EXT_present_timing");
        if (caps.has_present_id && caps.has_present_wait && a_features2) {
            VkPhysicalDevicePresentWaitFeaturesKHR fw{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR, nullptr, VK_FALSE};
            VkPhysicalDevicePresentIdFeaturesKHR fi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, &fw, VK_FALSE};
            VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fi, {}};
            a_features2(pd, &f2);
            caps.feat_present_id = fi.presentId == VK_TRUE;
            caps.feat_present_wait = fw.presentWait == VK_TRUE;
        }
        scr::Off off = scr::device_off(true, caps);
        if (off == scr::Off::None && (find_chain_node(out.a_info.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR) ||
                                      find_chain_node(out.a_info.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR)))
            off = scr::Off::AppPresentId;
        if (off == scr::Off::None) {
            auto* fw = c.alloc<VkPhysicalDevicePresentWaitFeaturesKHR>(1);
            auto* fi = c.alloc<VkPhysicalDevicePresentIdFeaturesKHR>(1);
            if (fw && fi) {
                *fw = VkPhysicalDevicePresentWaitFeaturesKHR{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR,
                                                             const_cast<void*>(out.a_info.pNext), VK_TRUE};
                *fi = VkPhysicalDevicePresentIdFeaturesKHR{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, fw, VK_TRUE};
                out.a_info.pNext = fi;
                if (!has_name(out.a_exts, "VK_KHR_present_id")) out.a_exts.push_back("VK_KHR_present_id");
                if (!has_name(out.a_exts, "VK_KHR_present_wait")) out.a_exts.push_back("VK_KHR_present_wait");
                out.a_info.enabledExtensionCount = static_cast<uint32_t>(out.a_exts.size());
                out.a_info.ppEnabledExtensionNames = out.a_exts.data();
                out.screen = true;
            } else {
                off = scr::Off::Disabled;
            }
        }
        out.screen_off = static_cast<uint8_t>(off);
    }

    // 5. AFR P9 (DECISIONS 22): one queue of another family for the layer's deferred present, on A only (B never presents;
    // b_info keeps the application's infos). Decided by the pure afr::ownq::choose; reported by AFR_INIT.
    out.app_queue_infos = app->queueCreateInfoCount;
    if (st->afr.requested && app->pQueueCreateInfos && app->queueCreateInfoCount) {
        std::vector<afr::ownq::Family> fam;
        if (inst.table.GetPhysicalDeviceQueueFamilyProperties) {
            uint32_t n = 0;
            inst.table.GetPhysicalDeviceQueueFamilyProperties(pd, &n, nullptr);
            std::vector<VkQueueFamilyProperties> qp(n);
            inst.table.GetPhysicalDeviceQueueFamilyProperties(pd, &n, qp.data());
            for (uint32_t i = 0; i < n && i < qp.size(); ++i) fam.push_back(afr::ownq::Family{qp[i].queueFlags, qp[i].queueCount});
        }
        // Ruling 46: `auto` asks for the queue on RADV only (device A's driver, as bring-up identified it).
        const afr::ownq::Driver drv = afr::ownq::classify_driver(st->bring.a.has_driver, st->bring.a.driver_id);
        const afr::ownq::Choice ch = afr::ownq::choose(st->afr.present_queue, drv, st->afr.depth > 0, st->afr.test_own_same_family, fam.data(),
                                                       static_cast<uint32_t>(fam.size()), app->pQueueCreateInfos, app->queueCreateInfoCount);
        out.own_why = ch.why;
        if (ch.own) {
            const uint32_t napp = app->queueCreateInfoCount;
            auto* qi = c.alloc<VkDeviceQueueCreateInfo>(napp + 1);
            auto* prio = c.alloc<float>(fam[ch.family].count);
            const uint32_t nq = qi && prio ? afr::ownq::edit_queue_infos(app->pQueueCreateInfos, napp, ch, qi, prio, fam[ch.family].count) : 0;
            if (nq) {
                out.a_info.queueCreateInfoCount = nq;
                out.a_info.pQueueCreateInfos = qi;
                out.own = true;
                out.own_how = static_cast<uint8_t>(ch.how);
                out.own_family = ch.family;
                out.own_index = ch.index;
            } else {
                out.own_why = "create_info";
            }
        }
    }

    WDB_LOG_INFO("MIRROR_DEVICE_CREATE exts_app=%zu exts_requested=%u internal_added=%s bda_app=%d bda_a=%d bda_replay=%d ext_host=%d ext_dmabuf=%d chain_dropped_b=%zu",
                 out.app_exts.size(), app->enabledExtensionCount, added.empty() ? "-" : added.c_str(), out.app_bda ? 1 : 0, out.a_bda ? 1 : 0,
                 out.bda_replay ? 1 : 0, out.ext_host ? 1 : 0, out.ext_dmabuf ? 1 : 0, dropped);
    return VK_SUCCESS;
}

VkResult on_device_created(InstanceData& inst, DeviceData& dev, DeviceCreate& dc, bool recon_overlay) {
    InstanceState* st = inst.mirror;
    auto md = std::make_unique<MDev>();
    md->data = &dev;
    md->inst = st;
    md->phys_a = dev.phys;
    md->dev[0] = dev.device;
    md->tab[0] = &dev.table;
    md->api_version = dc.api_version;
    md->app_exts = dc.app_exts;
    md->app_bda = dc.app_bda;
    md->bda_replay = dc.bda_replay;
    md->b_capture_off = dc.b_capture_off;
    md->ext_host = dc.ext_host;
    md->ext_dmabuf = dc.ext_dmabuf;
    md->ext_foreign = dc.ext_foreign;
    md->timeline = dc.timeline;
    md->timeline_why = dc.timeline_why;
    md->pair_two = dc.pair_two;
    md->pair_radv = dc.pair_radv;
    {  // Ruling 61: what this device does with sparse resources, and why (MIRROR_SPARSE at instance creation has the comparison)
        const VkPhysicalDeviceFeatures* ef = dc.a_info.pEnabledFeatures;
        if (!ef)
            if (const auto* f2 = reinterpret_cast<const VkPhysicalDeviceFeatures2*>(find_chain_node(dc.a_info.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2)))
                ef = &f2->features;
        std::string en;
        if (ef) {
            VkBool32 v[9];
            sparse::features_of(*ef, v);
            for (int i = 0; i < 9; ++i)
                if (v[i]) en += (en.empty() ? "" : ",") + std::string(sparse::kFeatureNames[i]);
        }
        WDB_LOG_INFO("MIRROR_SPARSE_DEVICE shown=%d reason=%s knob=%s app_enabled=%s", st->sparse_shown ? 1 : 0, st->sparse_reason,
                     sparse::to_string(static_cast<sparse::Knob>(st->sparse_knob)), en.empty() ? "-" : en.c_str());
    }
    screen_rt::device_created(*md, dc.screen, dc.screen_off);  // AFR.md 19 (no-op without WDB_AFR_SCREEN)
    for (uint32_t i = 0; i < dc.app_queue_infos && i < dc.a_info.queueCreateInfoCount && dc.a_info.pQueueCreateInfos; ++i) {  // the app's (P9)
        const VkDeviceQueueCreateInfo& q = dc.a_info.pQueueCreateInfos[i];
        if (q.flags == 0 && q.queueCount > 0) md->families.push_back(q.queueFamilyIndex);
    }
    md->fail_policy = st->fail_policy;
    md->wait_limit_ns = sync::ms_to_ns(st->wait_limit_ms);
    md->b_lag_ns = sync::b_lag_budget_ns(st->b_lag_ms, st->wait_limit_ms);
    md->lag_per_object = st->lag_per_object;
    md->created_ns = mono_ns();
    md->queues.reserve(16);

    auto failed = [&](const std::string& why) -> VkResult {
        if (st->strict && !hetero::strict_fails(true, st->icd_cfg.chaos, st->bring.hetero, why)) chaos_strict_ignored(why);
        else if (st->strict) {
            WDB_LOG_ERROR("MIRROR_FALLBACK action=fail reason=%s strict=1", why.c_str());
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        WDB_LOG_ERROR("MIRROR_FALLBACK action=pass_through reason=%s strict=0 (this device runs without device B)", why.c_str());
        return VK_SUCCESS;
    };

    // Chaos exec: a hetero B is created only from the pair's plan (mapped queue infos, B's extensions); defence in depth.
    if (st->bring.hetero && (!st->pair || !dc.b_planned)) return failed("chaos_unmappable: no B queue for the application's queues");

    IcdStatus s = icd_create_device(st->bring, &dc.b_info, &md->icd_b, st->icd_cfg.isolation, &md->iso);  // WP12: GOT isolation when requested
    if (st->pair) hetero::log_device_b(*st->pair, dc.b_plan, s.ok(), s.ok() ? VK_SUCCESS : s.vk, dc.bda_replay);
    if (!s.ok()) return failed(std::string("device_b:") + to_string(s.code) + " vk=" + gen::enum_name_VkResult(static_cast<int64_t>(s.vk)) + (s.detail.empty() ? "" : " " + s.detail));
    md->dev[1] = md->icd_b.device;
    md->tab[1] = &md->icd_b.table;
    // B's GPU clock for the handover split (AFR.md 12.9): the period and each family's valid bits.
    PFN_vkGetPhysicalDeviceProperties bprops = st->bring.itab.GetPhysicalDeviceProperties;
    if (!bprops) bprops = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(icd_get_physdev_proc(st->bring, "vkGetPhysicalDeviceProperties"));
    if (bprops) {
        VkPhysicalDeviceProperties bp{};
        bprops(st->bring.phys, &bp);
        md->b_ts_period = bp.limits.timestampPeriod;
    }
    if (auto qfp = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(icd_get_physdev_proc(st->bring, "vkGetPhysicalDeviceQueueFamilyProperties"))) {
        uint32_t nq = 0;
        qfp(st->bring.phys, &nq, nullptr);
        std::vector<VkQueueFamilyProperties> qp(nq);
        qfp(st->bring.phys, &nq, qp.data());
        // vkCmdResetQueryPool needs a graphics or compute family: a transfer-only one is left without the split
        for (uint32_t i = 0; i < nq && i < 16; ++i) {
            md->b_ts_bits[i] = (qp[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ? qp[i].timestampValidBits : 0;
            md->b_qflags[i] = qp[i].queueFlags;
        }
    }

    // The probe needs both devices, and what they were created with.
    VkPhysicalDeviceMemoryProperties mem_a{};
    if (inst.table.GetPhysicalDeviceMemoryProperties) inst.table.GetPhysicalDeviceMemoryProperties(dev.phys, &mem_a);
    ProbeInput pi;
    pi.a = ProbeSide{dev.device, &dev.table, mem_a, dc.a_bda, dc.bda_replay, dc.ext_host, dc.ext_dmabuf};
    pi.b = ProbeSide{md->icd_b.device, &md->icd_b.table, st->bring.b_mem, dc.a_bda, dc.bda_replay, dc.ext_host, dc.ext_dmabuf};
    pi.a_id = &st->bring.a;
    pi.b_id = &st->bring.b;
    pi.new_render_fds = st->bring.new_render_fds;
    pi.app_bda = dc.app_bda;
    pi.force = st->exec_force;
    pi.replay_knob = st->replay_knob;  // ruling 32: WDB_TEST_REPLAY_PROBE
    pi.force_shadow = test_mem_has(st->test_mem, "shadow");  // no direct_a under record_only; memory.cpp also caps the shared rungs
    pi.no_probe = test_mem_has(st->test_mem, "no_probe");    // testing: skip the hostptr / dmabuf probes (host_probe_skip)
    pi.hetero = st->bring.hetero;  // chaos exec: H11 decides b_exec; va skipped, replay only when allowed, no dmabuf probe across drivers
    if (st->pair) {
        pi.replay_allowed = st->pair->replay_allowed;
        pi.mem_map = st->pair->mem.b;
        pi.b_icd_other = st->pair->b_icd_other;
        pi.same_driver = st->pair->same_driver;
        // ruling 42: the cross-driver probe runs only when the pair qualifies and both devices were created with capture/replay
        const hetero::XReplayRun x = hetero::xreplay_run(st->pair->xreplay, st->pair->xreplay_skip, st->pair->replay_allowed, dc.app_bda, dc.bda_replay);
        pi.xreplay = x.run;
        pi.xreplay_skip = x.skip;
        md->xreplay = x.run;
        pi.b_cap = st->chaos_b_max_mb << 20;  // 3.8.3: the probes' B allocations are admitted against the cap
    }
    pi.iso = md->iso;  // WP12: decide_report finalises the isolation verdict (replay/va) and may force SameIso / record_only
    // Ruling 48 (a): the two-device dmabuf probe copies on B's GPU: index 0 of the first family B was created with that can copy.
    if (auto qfp = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(icd_get_physdev_proc(st->bring, "vkGetPhysicalDeviceQueueFamilyProperties"))) {
        uint32_t nq = 0;
        qfp(st->bring.phys, &nq, nullptr);
        std::vector<VkQueueFamilyProperties> qp(nq);
        qfp(st->bring.phys, &nq, qp.data());
        for (uint32_t i = 0; i < dc.b_info.queueCreateInfoCount && dc.b_info.pQueueCreateInfos; ++i) {
            const VkDeviceQueueCreateInfo& q = dc.b_info.pQueueCreateInfos[i];
            if (q.flags != 0 || q.queueCount == 0 || q.queueFamilyIndex >= nq) continue;
            if (!(qp[q.queueFamilyIndex].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT))) continue;
            pi.b.family = q.queueFamilyIndex;
            pi.b.queue = icd_get_queue(md->icd_b, q.queueFamilyIndex, 0);  // prepared; register_queue fetches it again later
            break;
        }
    }
    md->report = probe_topology(pi);  // logs MIRROR_TOPOLOGY
    md->bexec.store(static_cast<uint8_t>(md->report.caps.b_exec), std::memory_order_relaxed);
    if (st->pair && md->report.caps.hetero) {
        // chaos exec (3.1): the device's slots (every queue the application created), B's budget, the merged atom size
        std::vector<std::pair<uint32_t, uint32_t>> app_q;
        for (uint32_t i = 0; i < dc.app_queue_infos && i < dc.a_info.queueCreateInfoCount && dc.a_info.pQueueCreateInfos; ++i) {
            const VkDeviceQueueCreateInfo& q = dc.a_info.pQueueCreateInfos[i];
            if (q.flags == 0) app_q.emplace_back(q.queueFamilyIndex, q.queueCount);
        }
        md->hetero = hetero::make_dev(*st->pair, *st, app_q, dc.b_plan.sg_force);
        md->MirrorDevice::hetero = md->hetero;
    }
    mem_device_created(*md);          // memory.cpp: host-rung ceiling, dirty tracker (MIRROR_MEM_INIT, MIRROR_DIRTY)
    take_own_queue(*md, dc);          // AFR P9: before afr::device_created, which reports it (AFR_INIT present_queue=)
    afr::device_created(*md);         // afr.cpp: md->afr under WDB_MODE=afr (AFR_INIT)
    afr::dsync::mirror_device_created(*md);  // ruling 41: WDB_MODE=mirror + WDB_AFR_DEPSYNC=auto: the measure-only selection
    dep::device_created(*md);         // dep.cpp: md->dep under WDB_AFR_REPORT (AFR_DEP_INIT), mirror and afr mode

    if (recon_overlay) {
        t_front_dev = md.get();
        vkuInitDeviceDispatchTable(dev.device, &md->front, front_gdpa);
        t_front_dev = nullptr;
        dev.fwd = &md->front;
    }
    g_live_devices.fetch_add(1);
    stats().first_ns.store(mono_ns());
    dev.mirror = md.release();
    return VK_SUCCESS;
}

void before_device_destroy(DeviceData& dev) {
    MDev* md = dev.mirror;
    if (md) guard_void("test_abandon_hold", [&] { test_abandon_hold(*md); });  // WDB_TEST_B_ABANDON=hold only
    if (!md || !md->afr) return;
    guard_void("afr::before_device_destroy", [&] { afr::before_device_destroy(*md); });
    afr::dsync::quiesce(*md);  // ruling 57: after the present thread's drain (its work may queue behind a copy-in); before B's idle
    guard_void("afr::td::stop", [&] { afr::td::stop(*md); });  // WDB_AFR_TRUE_DONE's watchers, after the present thread
}

void on_device_destroying(DeviceData& dev) {
    MDev* md = dev.mirror;
    if (!md) return;
    bool destroy_b = true;
    if (md->icd_b.device != VK_NULL_HANDLE) {
        VkResult idle = VK_SUCCESS;
        if (md->b_usable()) idle = b_device_idle(*md);  // bounded; a stuck B is declared failed
        // A B that is already degraded / lost (or just became so) still owns internal fences and stall objects: bounded best effort.
        if (!md->b_usable() || idle != VK_SUCCESS) destroy_b = b_teardown_unusable(*md);
    }
    afr::device_destroying(*md);  // the handover objects, now that B is drained; md->afr stays for the final AFR_STATS
    afr::dsync::mirror_device_destroying(*md);  // ruling 41 measure-only (mirror mode): AFR_DEP_SYNC_TOTAL, before the tracker goes
    screen_rt::device_destroying(*md);  // AFR.md 19: after the present thread; its helpers joined, final AFR_SCREEN lines
    dep::device_destroying(*md);  // the recon's AFR_DEP_TOTAL why=destroy, its table and AFR_DEP_FEND; frees the tracker
    if (g_bufreg.load(std::memory_order_relaxed)) afr::bufreg::device_destroying(*md);  // ruling 60: the device's registry entries go
    // What it queued for an out-of-use B came after the drain above: run now with B idle (or lost), or dropped with an
    // abandoned B (invariant 22). Nothing is queued when B is in use or settled.
    if (md->icd_b.device != VK_NULL_HANDLE && md->deferred.size()) {
        if (destroy_b) md->deferred.release(md->dev[1]);
        else b_abandon_deferred(*md);
    }
    if (md->hetero) hetero::log_budget(*md, "destroy");
    log_stats(md, "destroy");  // before the memory state goes: it reports the dirty backend and the per-submit figures
    mem_device_destroying(*md);  // memory.cpp: final MIRROR_MEM, leaked shadows, stops the dirty tracker
    report_leaks();
    log::flush();  // bounded; an application that _exit()s right after vkDestroyDevice must not lose these lines
    dev.mirror = nullptr;
    dev.fwd = &dev.table;
    if (destroy_b) icd_destroy_device(&md->icd_b);  // B first; the caller destroys A next. An abandoned (stuck) B is left alone
    g_live_devices.fetch_sub(1);
    if (md->afr && afr::present_thread_stuck(*md)) {
        // The present thread is still inside an A call (P1 section 4): deleting the MDev would be a use-after-free when the
        // driver returns. Leaked with what the thread may touch; A's vkDestroyDevice still goes ahead (accepted risk R8).
        // Its code must stay mapped too: the loader dlcloses the layer at vkDestroyInstance.
        const bool pinned = icd_pin_layer();
        WDB_LOG_ERROR("MIRROR_LEAK mdev=1 reason=present_thread layer_pinned=%d", pinned ? 1 : 0);
        return;
    }
    dep::device_free(*md);  // P8: the frame-end detection kept for the destroy AFR_GATE line
    afr::device_free(*md);
    delete md->hetero;  // only here, with the MDev (critique 13: it leaks with a leaked MDev above)
    delete md;
}

PFN_vkVoidFunction get_device_proc(DeviceData& dev, const char* name) {
    MDev* md = dev.mirror;
    if (!md) return nullptr;
    Route r = route_device_proc(name, md->api_version, md->app_exts);
    if (r.kind == RouteKind::Mirror) return r.fn;
    // Debug only: the commands an application asked for and did not get. why=unmirrored: the layer has no entry point at
    // all (a gap when the application enabled the providing extension or core version); why=gated: the command exists
    // but its core version or extension is not enabled on this device (normal for loaders that resolve every known name).
    if (name && log::enabled(log::Level::Debug)) {
        uint32_t core = 0;
        const char* exts = nullptr;
        const bool known = find_mirror_cmd(name, &core, &exts) != nullptr;
        WDB_LOG_DEBUG("MIRROR_PROC_NULL name=%s why=%s", name, known ? "gated" : "unmirrored");
    }
    return nullptr;
}

// ---- hand-written device commands ---------------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks* alloc, VkDevice* out) {
    return layer_create_device(pd, ci, alloc, out);
}
VKAPI_ATTR void VKAPI_CALL hw_vkDestroyDevice(VkDevice device, const VkAllocationCallbacks* alloc) { layer_destroy_device(device, alloc); }

VKAPI_ATTR void VKAPI_CALL hw_vkGetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* pQueue) {
    MDev* md = md_of_device(device);
    if (!md || !pQueue) return;
    md->tab[0]->GetDeviceQueue(md->dev[0], family, index, pQueue);
    guard_void("vkGetDeviceQueue", [&] { register_queue(*md, family, index, *pQueue); });
}

VKAPI_ATTR void VKAPI_CALL hw_vkGetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* info, VkQueue* pQueue) {
    MDev* md = md_of_device(device);
    if (!md || !info || !pQueue) return;
    *pQueue = VK_NULL_HANDLE;
    if (info->flags != 0) return;  // protected queues are hidden
    if (md->tab[0]->GetDeviceQueue2) md->tab[0]->GetDeviceQueue2(md->dev[0], info, pQueue);
    else md->tab[0]->GetDeviceQueue(md->dev[0], info->queueFamilyIndex, info->queueIndex, pQueue);
    guard_void("vkGetDeviceQueue2", [&] { register_queue(*md, info->queueFamilyIndex, info->queueIndex, *pQueue); });
}

// Ruling 61: the sparse memory requirements of a sparse image are A's (B's were compared with A's at the image's creation:
// sparse::check_image_reqs; a difference degrades B). While sparse is hidden (WDB_SPARSE=hide, a pair that differs) no sparse image
// can exist, so none is reported, as before (vkd3d-proton loads these as mandatory: they must resolve). Guarded like every entry point.
namespace {
bool sparse_on(const MDev* md) { return md && md->inst && md->inst->sparse_shown; }
}  // namespace
VKAPI_ATTR void VKAPI_CALL hw_vkGetImageSparseMemoryRequirements(VkDevice device, VkImage image, uint32_t* count, VkSparseImageMemoryRequirements* out) {
    guard_void("vkGetImageSparseMemoryRequirements", [&] {
        MDev* md = md_of_device(device);
        Wrapped* w = checked(image);
        if (!count) return;
        if (!sparse_on(md) || !w || !(w->mask & kMaskA) || !md->tab[0]->GetImageSparseMemoryRequirements) {
            *count = 0;
            return;
        }
        md->tab[0]->GetImageSparseMemoryRequirements(md->dev[0], handle_from<VkImage>(w->real[0]), count, out);
    });
}
namespace {
void image_sparse_reqs2(VkDevice device, const VkImageSparseMemoryRequirementsInfo2* info, uint32_t* count, VkSparseImageMemoryRequirements2* out,
                        PFN_vkGetImageSparseMemoryRequirements2 VkuDeviceDispatchTable::*fn) {
    MDev* md = md_of_device(device);
    if (!count) return;
    Wrapped* w = info ? checked(info->image) : nullptr;
    if (!sparse_on(md) || !w || !(w->mask & kMaskA) || !(md->tab[0]->*fn)) {
        *count = 0;
        return;
    }
    VkImageSparseMemoryRequirementsInfo2 a = *info;  // no handle in its pNext (none is defined)
    a.image = handle_from<VkImage>(w->real[0]);
    (md->tab[0]->*fn)(md->dev[0], &a, count, out);
}
void device_image_sparse_reqs(VkDevice device, const VkDeviceImageMemoryRequirements* info, uint32_t* count, VkSparseImageMemoryRequirements2* out,
                              PFN_vkGetDeviceImageSparseMemoryRequirements VkuDeviceDispatchTable::*fn) {
    MDev* md = md_of_device(device);
    if (!count) return;
    if (!sparse_on(md) || !info || !info->pCreateInfo || !(md->tab[0]->*fn)) {
        *count = 0;
        return;
    }
    ArenaScope arena;
    UnwrapCtx c("vkGetDeviceImageSparseMemoryRequirements", kCmd_vkGetDeviceImageSparseMemoryRequirements);
    auto* ci = c.alloc<VkImageCreateInfo>(1);
    if (!ci) {
        *count = 0;
        return;
    }
    *ci = *info->pCreateInfo;
    ci->pNext = walk_pnext(info->pCreateInfo->pNext, 0, c);
    if (!c.ok()) {
        count_drop(kCmd_vkGetDeviceImageSparseMemoryRequirements, c.err_reason);
        *count = 0;
        return;
    }
    VkDeviceImageMemoryRequirements a = *info;
    a.pCreateInfo = ci;
    (md->tab[0]->*fn)(md->dev[0], &a, count, out);
}
}  // namespace
VKAPI_ATTR void VKAPI_CALL hw_vkGetImageSparseMemoryRequirements2(VkDevice d, const VkImageSparseMemoryRequirementsInfo2* i, uint32_t* count, VkSparseImageMemoryRequirements2* o) {
    guard_void("vkGetImageSparseMemoryRequirements2", [&] { image_sparse_reqs2(d, i, count, o, &VkuDeviceDispatchTable::GetImageSparseMemoryRequirements2); });
}
VKAPI_ATTR void VKAPI_CALL hw_vkGetImageSparseMemoryRequirements2KHR(VkDevice d, const VkImageSparseMemoryRequirementsInfo2* i, uint32_t* count, VkSparseImageMemoryRequirements2* o) {
    guard_void("vkGetImageSparseMemoryRequirements2KHR", [&] { image_sparse_reqs2(d, i, count, o, &VkuDeviceDispatchTable::GetImageSparseMemoryRequirements2KHR); });
}
VKAPI_ATTR void VKAPI_CALL hw_vkGetDeviceImageSparseMemoryRequirements(VkDevice d, const VkDeviceImageMemoryRequirements* i, uint32_t* count, VkSparseImageMemoryRequirements2* o) {
    guard_void("vkGetDeviceImageSparseMemoryRequirements", [&] { device_image_sparse_reqs(d, i, count, o, &VkuDeviceDispatchTable::GetDeviceImageSparseMemoryRequirements); });
}
VKAPI_ATTR void VKAPI_CALL hw_vkGetDeviceImageSparseMemoryRequirementsKHR(VkDevice d, const VkDeviceImageMemoryRequirements* i, uint32_t* count, VkSparseImageMemoryRequirements2* o) {
    guard_void("vkGetDeviceImageSparseMemoryRequirementsKHR", [&] { device_image_sparse_reqs(d, i, count, o, &VkuDeviceDispatchTable::GetDeviceImageSparseMemoryRequirementsKHR); });
}

}  // namespace wdb::mirror
