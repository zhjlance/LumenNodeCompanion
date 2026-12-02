#pragma warning(disable : 4996)

#include "obs_abi.h"

#include <string.h>
#include <algorithm>

ObsApiTable g_obs{};
HMODULE g_dll_hmodule = nullptr;
std::mutex g_ctx_registry_mutex;
std::atomic<bool> g_hooks_installed{ false };

namespace {

std::vector<LumenSourceContext*> g_active_contexts;

typedef int (*avcodec_open2_fn)(void* avctx, const void* codec, void** options);
typedef int (*avformat_find_stream_info_fn)(void* ic, void** options);
typedef int (*av_opt_set_fn)(void* obj, const char* name, const char* val, int search_flags);
typedef int (*av_dict_set_fn)(void** pm, const char* key, const char* value, int flags);
typedef void (*av_dict_free_fn)(void** pm);
typedef void (*obs_source_output_audio_fn)(obs_source_t* source, const struct obs_source_audio_pkt* audio);
typedef bool (*os_sleepto_ns_fn)(uint64_t time_target);

avcodec_open2_fn Real_avcodec_open2 = nullptr;
avformat_find_stream_info_fn Real_avformat_find_stream_info = nullptr;
obs_source_output_audio_fn Real_obs_source_output_audio = nullptr;
os_sleepto_ns_fn Real_os_sleepto_ns = nullptr;
av_opt_set_fn p_av_opt_set = nullptr;
av_dict_set_fn p_av_dict_set = nullptr;
av_dict_free_fn p_av_dict_free = nullptr;

int Hooked_avcodec_open2(void* avctx, const void* codec, void** options) {
    if (avctx && p_av_opt_set) {
        p_av_opt_set(avctx, "threads", "1", 0);
        p_av_opt_set(avctx, "flags", "+low_delay", 0);
    }
    if (options && p_av_dict_set) {
        p_av_dict_set(options, "threads", "1", 0);
        p_av_dict_set(options, "flags", "+low_delay", 0);
        int ret = Real_avcodec_open2(avctx, codec, options);
        if (g_obs.blog) g_obs.blog(LOG_INFO, "[obs-lumen-source] Hooked avcodec_open2: threads=1, low_delay (ret=%d)", ret);
        return ret;
    }
    if (p_av_dict_set && p_av_dict_free) {
        void* local_opts = nullptr;
        p_av_dict_set(&local_opts, "threads", "1", 0);
        p_av_dict_set(&local_opts, "flags", "+low_delay", 0);
        int ret = Real_avcodec_open2(avctx, codec, &local_opts);
        p_av_dict_free(&local_opts);
        return ret;
    }
    return Real_avcodec_open2(avctx, codec, options);
}

int Hooked_avformat_find_stream_info(void* ic, void** options) {
    if (ic && p_av_opt_set) {
        p_av_opt_set(ic, "fflags", "-nobuffer", 0);
        p_av_opt_set(ic, "probesize", "262144", 0);
        p_av_opt_set(ic, "analyzeduration", "100000", 0);
        p_av_opt_set(ic, "fpsprobesize", "0", 0);
    }
    return Real_avformat_find_stream_info(ic, options);
}

bool Hooked_os_sleepto_ns(uint64_t time_target) {
    if (g_obs.os_gettime_ns && Real_os_sleepto_ns) {
        uint64_t now = g_obs.os_gettime_ns();
        if (time_target > now + 1000000ULL) {
            return Real_os_sleepto_ns(now + 500000ULL);
        }
    }
    return Real_os_sleepto_ns ? Real_os_sleepto_ns(time_target) : true;
}

void Hooked_obs_source_output_audio(obs_source_t* source, const struct obs_source_audio_pkt* audio) {
    if (source && audio && audio->frames > 0) {
        obs_source_t* parent_target = nullptr;
        uint64_t out_ts_ns = audio->timestamp;
        bool log_first_packet = false;

        {
            std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
            for (LumenSourceContext* ctx : g_active_contexts) {
                if (ctx && ctx->ffmpeg_child == source && ctx->self != nullptr) {
                    parent_target = ctx->self;
                    uint64_t now_ns = g_obs.os_gettime_ns ? g_obs.os_gettime_ns() : audio->timestamp;
                    uint32_t sr = (audio->samples_per_sec > 0) ? audio->samples_per_sec : 48000;
                    uint64_t step_ns = (static_cast<uint64_t>(audio->frames) * 1000000000ULL) / sr;

                    uint64_t target_anchor_ns = (now_ns > 50000000ULL) ? (now_ns - 50000000ULL) : now_ns;
                    if (ctx->next_obs_audio_ts_ns == 0 ||
                        ctx->next_obs_audio_ts_ns + 180000000ULL < now_ns ||
                        ctx->next_obs_audio_ts_ns > now_ns + 40000000ULL) {
                        ctx->next_obs_audio_ts_ns = target_anchor_ns;
                        if (!ctx->logged_first_audio) {
                            ctx->logged_first_audio = true;
                            log_first_packet = true;
                        }
                    }

                    out_ts_ns = ctx->next_obs_audio_ts_ns;
                    ctx->next_obs_audio_ts_ns += step_ns;
                    break;
                }
            }
        }

        if (parent_target && Real_obs_source_output_audio) {
            if (log_first_packet && g_obs.blog) {
                g_obs.blog(LOG_INFO, "[obs-lumen-source] First audio packet bridged to OBS mixer! sr=%u, frames=%u",
                    audio->samples_per_sec, audio->frames);
            }
            obs_source_audio_pkt fixed_pkt = *audio;
            fixed_pkt.timestamp = out_ts_ns;
            Real_obs_source_output_audio(parent_target, &fixed_pkt);
            return;
        }
    }

    if (Real_obs_source_output_audio) {
        Real_obs_source_output_audio(source, audio);
    }
}

bool PatchModuleIat(HMODULE hModule) {
    if (!hModule) return false;
    uint8_t* base = reinterpret_cast<uint8_t*>(hModule);
    auto* dos = reinterpret_cast<PIMAGE_DOS_HEADER>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<PIMAGE_NT_HEADERS>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    auto& imp_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (imp_dir.VirtualAddress == 0 || imp_dir.Size == 0) return false;

    auto* imp = reinterpret_cast<PIMAGE_IMPORT_DESCRIPTOR>(base + imp_dir.VirtualAddress);
    bool patched = false;

    for (; imp->Name != 0; ++imp) {
        const char* dll_name = reinterpret_cast<const char*>(base + imp->Name);
        if (HMODULE hImpDll = GetModuleHandleA(dll_name)) {
            if (!p_av_opt_set) p_av_opt_set = reinterpret_cast<av_opt_set_fn>(GetProcAddress(hImpDll, "av_opt_set"));
            if (!p_av_dict_set) p_av_dict_set = reinterpret_cast<av_dict_set_fn>(GetProcAddress(hImpDll, "av_dict_set"));
            if (!p_av_dict_free) p_av_dict_free = reinterpret_cast<av_dict_free_fn>(GetProcAddress(hImpDll, "av_dict_free"));
        }
        if (!imp->OriginalFirstThunk || !imp->FirstThunk) continue;

        auto* orig_thunk = reinterpret_cast<PIMAGE_THUNK_DATA>(base + imp->OriginalFirstThunk);
        auto* iat_thunk = reinterpret_cast<PIMAGE_THUNK_DATA>(base + imp->FirstThunk);

        for (; orig_thunk->u1.AddressOfData != 0; ++orig_thunk, ++iat_thunk) {
            if (IMAGE_SNAP_BY_ORDINAL(orig_thunk->u1.Ordinal)) continue;
            auto* by_name = reinterpret_cast<PIMAGE_IMPORT_BY_NAME>(base + orig_thunk->u1.AddressOfData);
            const char* fn_name = reinterpret_cast<const char*>(by_name->Name);

            auto patch_slot = [&](void* hook_fn, void** orig_out) {
                DWORD old_prot = 0;
                if (VirtualProtect(&iat_thunk->u1.Function, sizeof(ULONG_PTR), PAGE_EXECUTE_READWRITE, &old_prot)) {
                    uintptr_t cur_fn = static_cast<uintptr_t>(iat_thunk->u1.Function);
                    if (cur_fn != reinterpret_cast<uintptr_t>(hook_fn)) {
                        if (*orig_out == nullptr) *orig_out = reinterpret_cast<void*>(cur_fn);
                        iat_thunk->u1.Function = reinterpret_cast<ULONG_PTR>(hook_fn);
                    }
                    VirtualProtect(&iat_thunk->u1.Function, sizeof(ULONG_PTR), old_prot, &old_prot);
                    patched = true;
                }
            };

            if (strcmp(fn_name, "avcodec_open2") == 0) {
                patch_slot(reinterpret_cast<void*>(&Hooked_avcodec_open2), reinterpret_cast<void**>(&Real_avcodec_open2));
            }
            else if (strcmp(fn_name, "avformat_find_stream_info") == 0) {
                patch_slot(reinterpret_cast<void*>(&Hooked_avformat_find_stream_info), reinterpret_cast<void**>(&Real_avformat_find_stream_info));
            }
            else if (strcmp(fn_name, "os_sleepto_ns") == 0) {
                patch_slot(reinterpret_cast<void*>(&Hooked_os_sleepto_ns), reinterpret_cast<void**>(&Real_os_sleepto_ns));
            }
            else if (strcmp(fn_name, "obs_source_output_audio") == 0) {
                patch_slot(reinterpret_cast<void*>(&Hooked_obs_source_output_audio), reinterpret_cast<void**>(&Real_obs_source_output_audio));
            }
        }
    }
    return patched;
}

} // namespace

void RegisterLumenContext(LumenSourceContext* ctx) {
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
    if (std::find(g_active_contexts.begin(), g_active_contexts.end(), ctx) == g_active_contexts.end()) {
        g_active_contexts.push_back(ctx);
    }
}

void UnregisterLumenContext(LumenSourceContext* ctx) {
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
    g_active_contexts.erase(
        std::remove(g_active_contexts.begin(), g_active_contexts.end(), ctx),
        g_active_contexts.end());
}

bool IsNodeUsedByAnotherContext(const LumenSourceContext* requester, const lumen_desktop::DiscoveredNodeInfo& node) {
    std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
    for (const LumenSourceContext* other : g_active_contexts) {
        if (!other || other == requester) continue;
        if (!node.device_id.empty() && !other->bound_device_id.empty() && other->bound_device_id == node.device_id) {
            return true;
        }
        if (!other->phone_ip.empty() && other->phone_ip == node.ip) return true;
    }
    return false;
}

bool GetUnassignedNodeForContext(const LumenSourceContext* requester, lumen_desktop::DiscoveredNodeInfo& out_info) {
    std::vector<std::string> used_ips, used_ids;
    std::string my_bound_id, my_ip;
    {
        std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
        if (requester) {
            my_bound_id = requester->bound_device_id;
            my_ip = requester->phone_ip;
        }
        for (const LumenSourceContext* other : g_active_contexts) {
            if (!other || other == requester) continue;
            if (!other->phone_ip.empty()) used_ips.push_back(other->phone_ip);
            if (!other->bound_device_id.empty()) used_ids.push_back(other->bound_device_id);
        }
    }

    auto is_taken = [&](const lumen_desktop::DiscoveredNodeInfo& node) -> bool {
        if (!node.device_id.empty()) {
            for (const auto& uid : used_ids) if (uid == node.device_id) return true;
        }
        for (const auto& uip : used_ips) if (uip == node.ip) return true;
        return false;
    };

    auto nodes = lumen_desktop::GetActiveNodesSnapshot();
    if (!my_bound_id.empty()) {
        for (const auto& n : nodes) if (n.device_id == my_bound_id && !is_taken(n)) { out_info = n; return true; }
    }
    if (!my_ip.empty()) {
        for (const auto& n : nodes) if (n.ip == my_ip && !is_taken(n)) { out_info = n; return true; }
    }
    for (const auto& n : nodes) {
        if (!is_taken(n)) { out_info = n; return true; }
    }
    return false;
}

void InstallLowLatencyFFmpegHook() {
    if (g_hooks_installed.load()) return;
    HMODULE hObsFfmpeg = GetModuleHandleW(L"obs-ffmpeg.dll");
    if (!hObsFfmpeg) return;

    uint8_t* base = reinterpret_cast<uint8_t*>(hObsFfmpeg);
    auto* dos = reinterpret_cast<PIMAGE_DOS_HEADER>(base);
    if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
        auto* nt = reinterpret_cast<PIMAGE_NT_HEADERS>(base + dos->e_lfanew);
        auto& imp_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (imp_dir.VirtualAddress != 0) {
            auto* imp = reinterpret_cast<PIMAGE_IMPORT_DESCRIPTOR>(base + imp_dir.VirtualAddress);
            for (; imp->Name != 0; ++imp) {
                const char* dll_name = reinterpret_cast<const char*>(base + imp->Name);
                if (_strnicmp(dll_name, "avformat", 8) == 0) {
                    if (HMODULE hAvFormat = GetModuleHandleA(dll_name)) PatchModuleIat(hAvFormat);
                }
            }
        }
    }

    if (PatchModuleIat(hObsFfmpeg)) {
        g_hooks_installed.store(true);
        if (g_obs.blog) g_obs.blog(LOG_INFO, "[obs-lumen-source] Installed zero-latency & audio-bridge IAT hooks!");
    }
}

bool LoadObsFunctions() {
    HMODULE hObs = GetModuleHandleW(L"obs.dll");
    if (!hObs) hObs = GetModuleHandleW(L"libobs.dll");
    if (!hObs) hObs = LoadLibraryW(L"obs.dll");
    if (!hObs) return false;

#define BIND_REQ(fn) \
    g_obs.fn = reinterpret_cast<decltype(g_obs.fn)>(GetProcAddress(hObs, #fn)); \
    if (!g_obs.fn) return false;
#define BIND_OPT(fn) \
    g_obs.fn = reinterpret_cast<decltype(g_obs.fn)>(GetProcAddress(hObs, #fn));

    BIND_REQ(obs_get_version);
    BIND_REQ(obs_register_source_s);
    BIND_REQ(obs_source_create_private);
    BIND_REQ(obs_source_release);
    BIND_REQ(obs_source_update);
    BIND_REQ(obs_source_video_render);
    BIND_REQ(obs_source_get_width);
    BIND_REQ(obs_source_get_height);
    BIND_REQ(obs_source_add_active_child);
    BIND_REQ(obs_source_remove_active_child);
    BIND_REQ(obs_source_inc_showing);
    BIND_REQ(obs_source_dec_showing);
    BIND_REQ(obs_source_inc_active);
    BIND_REQ(obs_source_dec_active);
    BIND_REQ(obs_data_create);
    BIND_REQ(obs_data_release);
    BIND_REQ(obs_data_set_string);
    BIND_REQ(obs_data_set_int);
    BIND_REQ(obs_data_set_bool);
    BIND_REQ(obs_data_get_string);
    BIND_REQ(obs_data_get_int);
    BIND_REQ(obs_data_set_default_string);
    BIND_REQ(obs_data_set_default_int);
    BIND_REQ(obs_properties_create);
    BIND_REQ(obs_properties_add_list);
    BIND_REQ(obs_property_list_add_string);
    BIND_REQ(obs_property_list_add_int);
    BIND_REQ(obs_properties_add_text);
    BIND_REQ(obs_properties_add_int);
    BIND_REQ(obs_properties_add_button);

    BIND_OPT(blog);
    BIND_OPT(obs_source_create);
    BIND_OPT(obs_get_source_by_name);
    BIND_OPT(obs_source_get_settings);
    BIND_OPT(obs_source_get_id);
    BIND_OPT(obs_property_set_modified_callback);
    BIND_OPT(obs_source_set_async_unbuffered);
    BIND_OPT(obs_source_output_audio);
    BIND_OPT(os_gettime_ns);
    BIND_OPT(os_sleepto_ns);
    BIND_OPT(obs_source_set_monitoring_type);
    BIND_OPT(obs_source_set_muted);
    BIND_OPT(obs_queue_task);
    BIND_OPT(obs_scene_from_source);
    BIND_OPT(obs_scene_add);
    BIND_OPT(obs_scene_enum_items);
    BIND_OPT(obs_sceneitem_get_source);
    BIND_OPT(obs_sceneitem_set_pos);
    BIND_OPT(obs_sceneitem_set_alignment);
    BIND_OPT(obs_sceneitem_set_bounds_type);
    BIND_OPT(obs_sceneitem_set_bounds);
    BIND_OPT(obs_sceneitem_set_bounds_alignment);
#undef BIND_REQ
#undef BIND_OPT

    if (HMODULE hFrontend = GetModuleHandleW(L"obs-frontend-api.dll")) {
        g_obs.obs_frontend_add_tools_menu_item = reinterpret_cast<decltype(g_obs.obs_frontend_add_tools_menu_item)>(
            GetProcAddress(hFrontend, "obs_frontend_add_tools_menu_item"));
        g_obs.obs_frontend_get_current_scene = reinterpret_cast<decltype(g_obs.obs_frontend_get_current_scene)>(
            GetProcAddress(hFrontend, "obs_frontend_get_current_scene"));
    }

    if (!Real_obs_source_output_audio) Real_obs_source_output_audio = g_obs.obs_source_output_audio;
    if (!Real_os_sleepto_ns) Real_os_sleepto_ns = g_obs.os_sleepto_ns;
    return true;
}