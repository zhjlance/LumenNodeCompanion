#pragma warning(disable : 4996)

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <shellapi.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "shell32.lib")

// ============================================================================
// 1. OBS Studio 核心 C ABI 类型声明（免 SDK 头文件直连 obs.dll）
// ============================================================================
typedef struct obs_module obs_module_t;
typedef struct obs_source obs_source_t;
typedef struct obs_data obs_data_t;
typedef struct obs_properties obs_properties_t;
typedef struct obs_property obs_property_t;
typedef struct gs_effect gs_effect_t;

enum obs_source_type {
    OBS_SOURCE_TYPE_INPUT = 0,
    OBS_SOURCE_TYPE_FILTER = 1,
    OBS_SOURCE_TYPE_TRANSITION = 2,
    OBS_SOURCE_TYPE_SCENE = 3,
};

enum obs_combo_type {
    OBS_COMBO_TYPE_INVALID = 0,
    OBS_COMBO_TYPE_EDITABLE = 1,
    OBS_COMBO_TYPE_LIST = 2,
};

enum obs_combo_format {
    OBS_COMBO_FORMAT_INVALID = 0,
    OBS_COMBO_FORMAT_INT = 1,
    OBS_COMBO_FORMAT_FLOAT = 2,
    OBS_COMBO_FORMAT_STRING = 3,
};

enum obs_text_type {
    OBS_TEXT_DEFAULT = 0,
    OBS_TEXT_PASSWORD = 1,
    OBS_TEXT_MULTILINE = 2,
};

enum obs_monitoring_type {
    OBS_MONITORING_TYPE_NONE = 0,
    OBS_MONITORING_TYPE_MONITOR_ONLY = 1,
    OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT = 2,
};

#define OBS_SOURCE_VIDEO            (1 << 0)
#define OBS_SOURCE_AUDIO            (1 << 1)
#define OBS_SOURCE_ASYNC            (1 << 2)
#define OBS_SOURCE_CUSTOM_DRAW      (1 << 3)
#define OBS_SOURCE_DO_NOT_DUPLICATE (1 << 8)

#define LOG_INFO 300
#define MAX_AV_PLANES 8

enum obs_audio_format {
    OBS_AUDIO_FORMAT_UNKNOWN = 0,
    OBS_AUDIO_FORMAT_U8BIT = 1,
    OBS_AUDIO_FORMAT_16BIT = 2,
    OBS_AUDIO_FORMAT_32BIT = 3,
    OBS_AUDIO_FORMAT_FLOAT = 4,
    OBS_AUDIO_FORMAT_U8BIT_PLANAR = 5,
    OBS_AUDIO_FORMAT_16BIT_PLANAR = 6,
    OBS_AUDIO_FORMAT_32BIT_PLANAR = 7,
    OBS_AUDIO_FORMAT_FLOAT_PLANAR = 8,
};

enum obs_speaker_layout {
    OBS_SPEAKERS_UNKNOWN = 0,
    OBS_SPEAKERS_MONO = 1,
    OBS_SPEAKERS_STEREO = 2,
    OBS_SPEAKERS_2POINT1 = 3,
    OBS_SPEAKERS_4POINT0 = 4,
    OBS_SPEAKERS_4POINT1 = 5,
    OBS_SPEAKERS_5POINT1 = 6,
    OBS_SPEAKERS_7POINT1 = 8,
};

struct obs_source_audio_pkt {
    const uint8_t* data[MAX_AV_PLANES];
    uint32_t frames;
    enum obs_speaker_layout speakers;
    enum obs_audio_format format;
    uint32_t samples_per_sec;
    uint64_t timestamp;
};

typedef void (*obs_source_enum_proc_t)(obs_source_t* parent, obs_source_t* child, void* param);
typedef bool (*obs_property_clicked_t)(obs_properties_t* props, obs_property_t* property, void* data);
typedef bool (*obs_property_modified_t)(obs_properties_t* props, obs_property_t* property, obs_data_t* settings);

struct obs_source_info {
    const char* id;
    enum obs_source_type type;
    uint32_t output_flags;
    const char* (*get_name)(void* type_data);
    void* (*create)(obs_data_t* settings, obs_source_t* source);
    void (*destroy)(void* data);
    uint32_t(*get_width)(void* data);
    uint32_t(*get_height)(void* data);
    void (*get_defaults)(obs_data_t* settings);
    obs_properties_t* (*get_properties)(void* data);
    void (*update)(void* data, obs_data_t* settings);
    void (*activate)(void* data);
    void (*deactivate)(void* data);
    void (*show)(void* data);
    void (*hide)(void* data);
    void (*video_tick)(void* data, float seconds);
    void (*video_render)(void* data, gs_effect_t* effect);
    void* filter_video;
    void* filter_audio;
    void (*enum_active_sources)(void* data, obs_source_enum_proc_t enum_callback, void* param);
    void (*save)(void* data, obs_data_t* settings);
    void (*load)(void* data, obs_data_t* settings);
    void* mouse_click;
    void* mouse_move;
    void* mouse_wheel;
    void* focus;
    void* key_click;
    void* filter_remove;
    void* type_data;
    void* free_type_data;
    void* audio_render;
    void (*enum_all_sources)(void* data, obs_source_enum_proc_t enum_callback, void* param);
};

// ============================================================================
// 2. 运行时动态绑定 obs.dll 导出函数 + obs-ffmpeg.dll 零延迟与音频直通 IAT 钩子
// ============================================================================
static uint32_t(*p_obs_get_version)(void) = nullptr;
static void (*p_blog)(int log_level, const char* format, ...) = nullptr;
static void (*p_obs_register_source_s)(const struct obs_source_info* info, size_t size) = nullptr;
static obs_source_t* (*p_obs_source_create_private)(const char* id, const char* name, obs_data_t* settings) = nullptr;
static void (*p_obs_source_release)(obs_source_t* source) = nullptr;
static void (*p_obs_source_update)(obs_source_t* source, obs_data_t* settings) = nullptr;
static obs_data_t* (*p_obs_source_get_settings)(const obs_source_t* source) = nullptr;
static void (*p_obs_source_video_render)(obs_source_t* source) = nullptr;
static uint32_t(*p_obs_source_get_width)(const obs_source_t* source) = nullptr;
static uint32_t(*p_obs_source_get_height)(const obs_source_t* source) = nullptr;
static void (*p_obs_source_add_active_child)(obs_source_t* parent, obs_source_t* child) = nullptr;
static void (*p_obs_source_remove_active_child)(obs_source_t* parent, obs_source_t* child) = nullptr;
static void (*p_obs_source_inc_showing)(obs_source_t* source) = nullptr;
static void (*p_obs_source_dec_showing)(obs_source_t* source) = nullptr;
static void (*p_obs_source_inc_active)(obs_source_t* source) = nullptr;
static void (*p_obs_source_dec_active)(obs_source_t* source) = nullptr;
static void (*p_obs_source_set_async_unbuffered)(obs_source_t* source, bool unbuffered) = nullptr;
static void (*p_obs_source_output_audio)(obs_source_t* source, const struct obs_source_audio_pkt* audio) = nullptr;
static void (*p_obs_source_set_monitoring_type)(obs_source_t* source, enum obs_monitoring_type type) = nullptr;
static void (*p_obs_source_set_muted)(obs_source_t* source, bool muted) = nullptr;
static uint64_t(*p_os_gettime_ns)(void) = nullptr;
static bool (*p_os_sleepto_ns)(uint64_t time_target) = nullptr;

static obs_data_t* (*p_obs_data_create)(void) = nullptr;
static void (*p_obs_data_release)(obs_data_t* data) = nullptr;
static void (*p_obs_data_set_string)(obs_data_t* data, const char* name, const char* val) = nullptr;
static void (*p_obs_data_set_int)(obs_data_t* data, const char* name, long long val) = nullptr;
static void (*p_obs_data_set_bool)(obs_data_t* data, const char* name, bool val) = nullptr;
static const char* (*p_obs_data_get_string)(obs_data_t* data, const char* name) = nullptr;
static long long (*p_obs_data_get_int)(obs_data_t* data, const char* name) = nullptr;
static void (*p_obs_data_set_default_string)(obs_data_t* data, const char* name, const char* val) = nullptr;
static void (*p_obs_data_set_default_int)(obs_data_t* data, const char* name, long long val) = nullptr;

static obs_properties_t* (*p_obs_properties_create)(void) = nullptr;
static obs_property_t* (*p_obs_properties_add_list)(obs_properties_t* props, const char* name, const char* desc,
    enum obs_combo_type type, enum obs_combo_format format) = nullptr;
static size_t(*p_obs_property_list_add_string)(obs_property_t* p, const char* name, const char* val) = nullptr;
static size_t(*p_obs_property_list_add_int)(obs_property_t* p, const char* name, long long val) = nullptr;
static obs_property_t* (*p_obs_properties_add_text)(obs_properties_t* props, const char* name, const char* desc,
    enum obs_text_type type) = nullptr;
static obs_property_t* (*p_obs_properties_add_int)(obs_properties_t* props, const char* name, const char* desc,
    int min, int max, int step) = nullptr;
static obs_property_t* (*p_obs_properties_add_button)(obs_properties_t* props, const char* name, const char* text,
    obs_property_clicked_t callback) = nullptr;
static void (*p_obs_property_set_modified_callback)(obs_property_t* p, obs_property_modified_t modified) = nullptr;

enum StreamMode {
    MODE_SRT_LISTENER = 0,
    MODE_SRT_CALLER = 1,
    MODE_RTSP_PULL = 2,
};

struct LumenSourceContext {
    uint32_t instance_id = 0;
    obs_source_t* self = nullptr;
    obs_source_t* ffmpeg_child = nullptr;
    int mode = MODE_SRT_CALLER;
    int srt_port = 10000;
    int http_port = 8080;
    int latency_ms = 150;
    std::string selected_dev = "auto";
    std::string bound_device_id;
    std::string bound_device_name;
    std::string phone_ip;
    std::string current_uri;
    bool is_active = false;
    bool is_showing = false;
    float scan_retry_timer = 0.0f;
    float tally_heartbeat_timer = 0.0f;
    bool was_stream_ready = false;
    uint64_t next_obs_audio_ts_ns = 0;
    bool logged_first_audio = false;
};

static std::atomic<uint32_t> g_next_instance_id{ 1 };
static std::mutex g_ctx_registry_mutex;
static std::vector<LumenSourceContext*> g_active_contexts;

static void RegisterLumenContext(LumenSourceContext* ctx) {
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
    if (std::find(g_active_contexts.begin(), g_active_contexts.end(), ctx) == g_active_contexts.end()) {
        g_active_contexts.push_back(ctx);
    }
}

static void UnregisterLumenContext(LumenSourceContext* ctx) {
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
    g_active_contexts.erase(
        std::remove(g_active_contexts.begin(), g_active_contexts.end(), ctx),
        g_active_contexts.end());
}

typedef int (*avcodec_open2_fn)(void* avctx, const void* codec, void** options);
typedef int (*avformat_find_stream_info_fn)(void* ic, void** options);
typedef int (*av_opt_set_fn)(void* obj, const char* name, const char* val, int search_flags);
typedef int (*av_dict_set_fn)(void** pm, const char* key, const char* value, int flags);
typedef void (*av_dict_free_fn)(void** pm);
typedef void (*obs_source_output_audio_fn)(obs_source_t* source, const struct obs_source_audio_pkt* audio);
typedef bool (*os_sleepto_ns_fn)(uint64_t time_target);

static avcodec_open2_fn Real_avcodec_open2 = nullptr;
static avformat_find_stream_info_fn Real_avformat_find_stream_info = nullptr;
static obs_source_output_audio_fn Real_obs_source_output_audio = nullptr;
static os_sleepto_ns_fn Real_os_sleepto_ns = nullptr;
static av_opt_set_fn p_av_opt_set = nullptr;
static av_dict_set_fn p_av_dict_set = nullptr;
static av_dict_free_fn p_av_dict_free = nullptr;
static std::atomic<bool> g_hooks_installed{ false };

// 钩子 1：强制 FFmpeg 解码器采用单线程零帧缓冲解码（移除 +fast 与 slice，保证完整去块滤波，彻底消除画面马赛克）
static int Hooked_avcodec_open2(void* avctx, const void* codec, void** options) {
    if (avctx && p_av_opt_set) {
        p_av_opt_set(avctx, "threads", "1", 0);
        p_av_opt_set(avctx, "flags", "+low_delay", 0);
    }

    if (options && p_av_dict_set) {
        p_av_dict_set(options, "threads", "1", 0);
        p_av_dict_set(options, "flags", "+low_delay", 0);
        int ret = Real_avcodec_open2(avctx, codec, options);
        if (p_blog) {
            p_blog(LOG_INFO, "[obs-lumen-source] Hooked avcodec_open2: forced threads=1, low_delay (ret=%d)", ret);
        }
        return ret;
    }
    else if (p_av_dict_set && p_av_dict_free) {
        void* local_opts = nullptr;
        p_av_dict_set(&local_opts, "threads", "1", 0);
        p_av_dict_set(&local_opts, "flags", "+low_delay", 0);
        int ret = Real_avcodec_open2(avctx, codec, &local_opts);
        p_av_dict_free(&local_opts);
        if (p_blog) {
            p_blog(LOG_INFO, "[obs-lumen-source] Hooked avcodec_open2 (null dict): forced threads=1, low_delay (ret=%d)", ret);
        }
        return ret;
    }

    return Real_avcodec_open2(avctx, codec, options);
}

// 钩子 2：在流信息探测期间保持 -nobuffer，确保首帧 IDR 与探测包完整保留在 packet_buffer 中，不在探测后篡改 ic->flags
static int Hooked_avformat_find_stream_info(void* ic, void** options) {
    if (ic && p_av_opt_set) {
        p_av_opt_set(ic, "fflags", "-nobuffer", 0);
        p_av_opt_set(ic, "probesize", "262144", 0);
        p_av_opt_set(ic, "analyzeduration", "100000", 0);
        p_av_opt_set(ic, "fpsprobesize", "0", 0);
    }
    int ret = Real_avformat_find_stream_info(ic, options);
    if (p_blog) {
        p_blog(LOG_INFO, "[obs-lumen-source] Hooked avformat_find_stream_info: instant probe completed (ret=%d)", ret);
    }
    return ret;
}

// 钩子 3：截断 obs-ffmpeg.dll 内部 mp_media_sleep 的时间戳休眠等待，让网络收到的帧即刻送显
static bool Hooked_os_sleepto_ns(uint64_t time_target) {
    if (p_os_gettime_ns && Real_os_sleepto_ns) {
        uint64_t now = p_os_gettime_ns();
        if (time_target > now + 1000000ULL) {
            return Real_os_sleepto_ns(now + 500000ULL);
        }
    }
    return Real_os_sleepto_ns ? Real_os_sleepto_ns(time_target) : true;
}

// 钩子 4：拦截 obs-ffmpeg.dll 向私有子源输出的解码音频，直接锚定到 libobs 混音窗口 (now - 50ms) 注入父源混音器音轨！
static void Hooked_obs_source_output_audio(obs_source_t* source, const struct obs_source_audio_pkt* audio) {
    if (source && audio && audio->frames > 0) {
        obs_source_t* parent_target = nullptr;
        uint64_t out_ts_ns = audio->timestamp;
        bool log_first_packet = false;

        {
            std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
            for (LumenSourceContext* ctx : g_active_contexts) {
                if (ctx && ctx->ffmpeg_child == source && ctx->self != nullptr) {
                    parent_target = ctx->self;
                    uint64_t now_ns = p_os_gettime_ns ? p_os_gettime_ns() : audio->timestamp;
                    uint32_t sr = (audio->samples_per_sec > 0) ? audio->samples_per_sec : 48000;
                    uint64_t step_ns = (static_cast<uint64_t>(audio->frames) * 1000000000ULL) / sr;

                    // 锚定到当前系统时钟前 50ms（恰好落在 libobs 音频混音线程的 [ts.start, ts.end] 窗口内），
                    // 触发 libobs using_direct_ts = true 零等待直接混音；若突发包或断流偏差超过 [-180ms, +40ms] 则自动重锚定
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
            if (log_first_packet && p_blog) {
                p_blog(LOG_INFO,
                    "[obs-lumen-source] First audio packet bridged to OBS mixer! sr=%u, frames=%u, speakers=%d, format=%d",
                    audio->samples_per_sec, audio->frames, static_cast<int>(audio->speakers), static_cast<int>(audio->format));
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

static bool PatchModuleIatForZeroLatencyAndAudio(HMODULE hModule) {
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
        HMODULE hImpDll = GetModuleHandleA(dll_name);

        if (hImpDll) {
            if (!p_av_opt_set) {
                p_av_opt_set = reinterpret_cast<av_opt_set_fn>(GetProcAddress(hImpDll, "av_opt_set"));
            }
            if (!p_av_dict_set) {
                p_av_dict_set = reinterpret_cast<av_dict_set_fn>(GetProcAddress(hImpDll, "av_dict_set"));
            }
            if (!p_av_dict_free) {
                p_av_dict_free = reinterpret_cast<av_dict_free_fn>(GetProcAddress(hImpDll, "av_dict_free"));
            }
        }

        if (!imp->OriginalFirstThunk || !imp->FirstThunk) continue;

        auto* orig_thunk = reinterpret_cast<PIMAGE_THUNK_DATA>(base + imp->OriginalFirstThunk);
        auto* iat_thunk = reinterpret_cast<PIMAGE_THUNK_DATA>(base + imp->FirstThunk);

        for (; orig_thunk->u1.AddressOfData != 0; ++orig_thunk, ++iat_thunk) {
            if (IMAGE_SNAP_BY_ORDINAL(orig_thunk->u1.Ordinal)) continue;

            auto* by_name = reinterpret_cast<PIMAGE_IMPORT_BY_NAME>(base + orig_thunk->u1.AddressOfData);
            const char* fn_name = reinterpret_cast<const char*>(by_name->Name);

            auto patch_slot = [&](void* hook_fn, void** orig_fn_out) {
                DWORD old_prot = 0;
                if (VirtualProtect(&iat_thunk->u1.Function, sizeof(ULONG_PTR), PAGE_EXECUTE_READWRITE, &old_prot)) {
                    uintptr_t cur_fn = static_cast<uintptr_t>(iat_thunk->u1.Function);
                    if (cur_fn != reinterpret_cast<uintptr_t>(hook_fn)) {
                        if (*orig_fn_out == nullptr) {
                            *orig_fn_out = reinterpret_cast<void*>(cur_fn);
                        }
                        iat_thunk->u1.Function = reinterpret_cast<ULONG_PTR>(hook_fn);
                    }
                    VirtualProtect(&iat_thunk->u1.Function, sizeof(ULONG_PTR), old_prot, &old_prot);
                    patched = true;
                }
            };

            if (strcmp(fn_name, "avcodec_open2") == 0) {
                patch_slot(reinterpret_cast<void*>(&Hooked_avcodec_open2),
                    reinterpret_cast<void**>(&Real_avcodec_open2));
            }
            else if (strcmp(fn_name, "avformat_find_stream_info") == 0) {
                patch_slot(reinterpret_cast<void*>(&Hooked_avformat_find_stream_info),
                    reinterpret_cast<void**>(&Real_avformat_find_stream_info));
            }
            else if (strcmp(fn_name, "os_sleepto_ns") == 0) {
                patch_slot(reinterpret_cast<void*>(&Hooked_os_sleepto_ns),
                    reinterpret_cast<void**>(&Real_os_sleepto_ns));
            }
            else if (strcmp(fn_name, "obs_source_output_audio") == 0) {
                patch_slot(reinterpret_cast<void*>(&Hooked_obs_source_output_audio),
                    reinterpret_cast<void**>(&Real_obs_source_output_audio));
            }
        }
    }
    return patched;
}

static void InstallLowLatencyFFmpegHook() {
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
                    HMODULE hAvFormat = GetModuleHandleA(dll_name);
                    if (hAvFormat) {
                        PatchModuleIatForZeroLatencyAndAudio(hAvFormat);
                    }
                }
            }
        }
    }

    if (PatchModuleIatForZeroLatencyAndAudio(hObsFfmpeg)) {
        g_hooks_installed.store(true);
        if (p_blog) {
            p_blog(LOG_INFO, "[obs-lumen-source] Installed zero-latency & audio-bridge IAT hooks on obs-ffmpeg.dll!");
        }
    }
}

static bool LoadObsFunctions() {
    HMODULE hObs = GetModuleHandleW(L"obs.dll");
    if (!hObs) hObs = GetModuleHandleW(L"libobs.dll");
    if (!hObs) hObs = LoadLibraryW(L"obs.dll");
    if (!hObs) return false;

#define BIND_OBS(fn)                                                       \
    p_##fn = reinterpret_cast<decltype(p_##fn)>(GetProcAddress(hObs, #fn)); \
    if (!p_##fn) return false;

    BIND_OBS(obs_get_version);
    BIND_OBS(obs_register_source_s);
    BIND_OBS(obs_source_create_private);
    BIND_OBS(obs_source_release);
    BIND_OBS(obs_source_update);
    BIND_OBS(obs_source_video_render);
    BIND_OBS(obs_source_get_width);
    BIND_OBS(obs_source_get_height);
    BIND_OBS(obs_source_add_active_child);
    BIND_OBS(obs_source_remove_active_child);
    BIND_OBS(obs_source_inc_showing);
    BIND_OBS(obs_source_dec_showing);
    BIND_OBS(obs_source_inc_active);
    BIND_OBS(obs_source_dec_active);
    BIND_OBS(obs_data_create);
    BIND_OBS(obs_data_release);
    BIND_OBS(obs_data_set_string);
    BIND_OBS(obs_data_set_int);
    BIND_OBS(obs_data_set_bool);
    BIND_OBS(obs_data_get_string);
    BIND_OBS(obs_data_get_int);
    BIND_OBS(obs_data_set_default_string);
    BIND_OBS(obs_data_set_default_int);
    BIND_OBS(obs_properties_create);
    BIND_OBS(obs_properties_add_list);
    BIND_OBS(obs_property_list_add_string);
    BIND_OBS(obs_property_list_add_int);
    BIND_OBS(obs_properties_add_text);
    BIND_OBS(obs_properties_add_int);
    BIND_OBS(obs_properties_add_button);
#undef BIND_OBS

    p_blog = reinterpret_cast<decltype(p_blog)>(GetProcAddress(hObs, "blog"));
    p_obs_source_get_settings = reinterpret_cast<decltype(p_obs_source_get_settings)>(
        GetProcAddress(hObs, "obs_source_get_settings"));
    p_obs_property_set_modified_callback = reinterpret_cast<decltype(p_obs_property_set_modified_callback)>(
        GetProcAddress(hObs, "obs_property_set_modified_callback"));
    p_obs_source_set_async_unbuffered = reinterpret_cast<decltype(p_obs_source_set_async_unbuffered)>(
        GetProcAddress(hObs, "obs_source_set_async_unbuffered"));
    p_obs_source_output_audio = reinterpret_cast<decltype(p_obs_source_output_audio)>(
        GetProcAddress(hObs, "obs_source_output_audio"));
    p_os_gettime_ns = reinterpret_cast<decltype(p_os_gettime_ns)>(
        GetProcAddress(hObs, "os_gettime_ns"));
    p_os_sleepto_ns = reinterpret_cast<decltype(p_os_sleepto_ns)>(
        GetProcAddress(hObs, "os_sleepto_ns"));
    p_obs_source_set_monitoring_type = reinterpret_cast<decltype(p_obs_source_set_monitoring_type)>(
        GetProcAddress(hObs, "obs_source_set_monitoring_type"));
    p_obs_source_set_muted = reinterpret_cast<decltype(p_obs_source_set_muted)>(
        GetProcAddress(hObs, "obs_source_set_muted"));

    if (!Real_obs_source_output_audio) {
        Real_obs_source_output_audio = p_obs_source_output_audio;
    }
    if (!Real_os_sleepto_ns) {
        Real_os_sleepto_ns = p_os_sleepto_ns;
    }

    return true;
}

// ============================================================================
// 3. 局域网广播包参数解析 + HTTP 8080 扫描兜底 + 多机位身份识别与去重分配
// ============================================================================
struct DiscoveredNodeInfo {
    std::string ip;
    std::string device_id;
    std::string device_name;
    std::string platform;
    int mode = 1; // 1 = MODE_SRT_CALLER
    int srt_port = 10000;
    int rtsp_port = 8554;
    int http_port = 8080;
    int latency_ms = 150;
};

static std::mutex g_devices_mutex;
static std::vector<DiscoveredNodeInfo> g_discovered_nodes;
static std::atomic<bool> g_is_scanning{ false };
static std::atomic<bool> g_beacon_listener_running{ false };

static int ExtractJsonInt(const char* json, const char* key, int default_val) {
    if (!json || !key) return default_val;
    std::string pattern = std::string("\"") + key + "\"";
    const char* pos = strstr(json, pattern.c_str());
    if (!pos) return default_val;
    pos += pattern.size();
    while (*pos == ' ' || *pos == '\t') ++pos;
    if (*pos != ':') return default_val;
    ++pos;
    while (*pos == ' ' || *pos == '\t') ++pos;
    int val = atoi(pos);
    return (val > 0) ? val : default_val;
}

static std::string ExtractJsonString(const char* json, const char* key) {
    if (!json || !key) return "";
    std::string pattern = std::string("\"") + key + "\"";
    const char* pos = strstr(json, pattern.c_str());
    if (!pos) return "";
    pos += pattern.size();
    while (*pos == ' ' || *pos == '\t') ++pos;
    if (*pos != ':') return "";
    ++pos;
    while (*pos == ' ' || *pos == '\t') ++pos;
    if (*pos != '"') return "";
    ++pos;

    std::string out;
    while (*pos && *pos != '"') {
        if (*pos == '\\' && *(pos + 1) != '\0') {
            ++pos;
        }
        out.push_back(*pos);
        ++pos;
    }
    return out;
}

static std::string GetNodeIdentityKey(const DiscoveredNodeInfo& node) {
    if (!node.device_id.empty()) {
        return "uuid:" + node.device_id;
    }
    return "ip:" + node.ip;
}

static std::string FormatNodeDisplayLabel(const DiscoveredNodeInfo& node) {
    std::string prefix;
    if (!node.platform.empty() && !node.device_name.empty()) {
        prefix = "[" + node.platform + "] " + node.device_name;
    }
    else if (!node.device_name.empty()) {
        prefix = node.device_name;
    }
    else if (!node.platform.empty()) {
        prefix = "[" + node.platform + "] Lumen Node";
    }
    else {
        prefix = "Lumen Node";
    }

    char label[256] = { 0 };
    if (!node.device_id.empty()) {
        std::string short_id = (node.device_id.size() > 6)
            ? node.device_id.substr(node.device_id.size() - 6)
            : node.device_id;
        snprintf(label, sizeof(label), "%s - %s:%d (#%s)",
            prefix.c_str(), node.ip.c_str(), node.srt_port, short_id.c_str());
    }
    else {
        snprintf(label, sizeof(label), "%s - %s:%d",
            prefix.c_str(), node.ip.c_str(), node.srt_port);
    }
    return std::string(label);
}

static void RegisterDiscoveredNode(const DiscoveredNodeInfo& info) {
    if (info.ip.empty() || info.ip == "0.0.0.0" || info.ip.find("127.") == 0) return;
    std::lock_guard<std::mutex> lk(g_devices_mutex);

    for (auto& existing : g_discovered_nodes) {
        bool same_uuid = (!info.device_id.empty() && !existing.device_id.empty() && existing.device_id == info.device_id);
        bool same_ip = (existing.ip == info.ip);
        if (same_uuid || same_ip) {
            existing.ip = info.ip;
            if (!info.device_id.empty()) existing.device_id = info.device_id;
            if (!info.device_name.empty()) existing.device_name = info.device_name;
            if (!info.platform.empty()) existing.platform = info.platform;
            if (info.srt_port > 0) existing.srt_port = info.srt_port;
            if (info.rtsp_port > 0) existing.rtsp_port = info.rtsp_port;
            if (info.http_port > 0) existing.http_port = info.http_port;
            if (info.latency_ms >= 20) existing.latency_ms = info.latency_ms;
            existing.mode = info.mode;
            return;
        }
    }

    // 尾部追加以保持多机位顺序稳定，防止新设备上电后打乱已有来源的索引
    g_discovered_nodes.push_back(info);
    if (p_blog) {
        p_blog(LOG_INFO,
            "[obs-lumen-source] Discovered Lumen Node: %s (key=%s, latency=%dms)",
            FormatNodeDisplayLabel(info).c_str(),
            GetNodeIdentityKey(info).c_str(),
            info.latency_ms);
    }
}

static bool FindDiscoveredNodeByKey(const std::string& key, DiscoveredNodeInfo& out_info) {
    if (key.empty() || key == "auto" || key == "manual") return false;
    std::lock_guard<std::mutex> lk(g_devices_mutex);

    if (key.rfind("uuid:", 0) == 0) {
        std::string target_id = key.substr(5);
        for (const auto& node : g_discovered_nodes) {
            if (!node.device_id.empty() && node.device_id == target_id) {
                out_info = node;
                return true;
            }
        }
        return false;
    }

    if (key.rfind("ip:", 0) == 0) {
        std::string target_ip = key.substr(3);
        for (const auto& node : g_discovered_nodes) {
            if (node.ip == target_ip) {
                out_info = node;
                return true;
            }
        }
        return false;
    }

    // 兼容旧版 OBS 场景保存的裸 IP 或裸 UUID
    for (const auto& node : g_discovered_nodes) {
        if ((!node.device_id.empty() && node.device_id == key) || node.ip == key) {
            out_info = node;
            return true;
        }
    }
    return false;
}

static bool GetUnassignedNodeForContext(const LumenSourceContext* requester, DiscoveredNodeInfo& out_info) {
    // 严格遵守锁顺序：先锁 g_ctx_registry_mutex 快照已占用设备，释放后再锁 g_devices_mutex，杜绝死锁
    std::vector<std::string> used_ips;
    std::vector<std::string> used_ids;
    std::string my_bound_id;
    std::string my_ip;
    {
        std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
        if (requester) {
            my_bound_id = requester->bound_device_id;
            my_ip = requester->phone_ip;
        }
        for (const LumenSourceContext* other : g_active_contexts) {
            if (!other || other == requester) continue;
            if (!other->phone_ip.empty()) {
                used_ips.push_back(other->phone_ip);
            }
            if (!other->bound_device_id.empty()) {
                used_ids.push_back(other->bound_device_id);
            }
        }
    }

    auto is_taken_by_other = [&](const DiscoveredNodeInfo& node) -> bool {
        if (!node.device_id.empty()) {
            for (const auto& uid : used_ids) {
                if (uid == node.device_id) return true;
            }
        }
        for (const auto& uip : used_ips) {
            if (uip == node.ip) return true;
        }
        return false;
    };

    std::lock_guard<std::mutex> lk(g_devices_mutex);

    // 1. 优先保持当前来源已绑定的同一台手机（即使 DHCP 更换了 IP 也可凭 device_id 稳定跟随）
    if (!my_bound_id.empty()) {
        for (const auto& node : g_discovered_nodes) {
            if (node.device_id == my_bound_id && !is_taken_by_other(node)) {
                out_info = node;
                return true;
            }
        }
    }
    if (!my_ip.empty()) {
        for (const auto& node : g_discovered_nodes) {
            if (node.ip == my_ip && !is_taken_by_other(node)) {
                out_info = node;
                return true;
            }
        }
    }

    // 2. 分配第一台尚未被其他 OBS 来源占用的空闲相机
    for (const auto& node : g_discovered_nodes) {
        if (!is_taken_by_other(node)) {
            out_info = node;
            return true;
        }
    }
    return false;
}

static void StartUdpBeaconListener() {
    if (g_beacon_listener_running.exchange(true)) return;

    std::thread([]() {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);

        SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock == INVALID_SOCKET) {
            g_beacon_listener_running.store(false);
            return;
        }

        BOOL reuse = TRUE;
        setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

        DWORD timeout_ms = 500;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

        sockaddr_in bind_addr{};
        bind_addr.sin_family = AF_INET;
        bind_addr.sin_port = htons(19800);
        bind_addr.sin_addr.s_addr = INADDR_ANY;

        if (bind(sock, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
            closesocket(sock);
            g_beacon_listener_running.store(false);
            return;
        }

        ip_mreq mreq{};
        inet_pton(AF_INET, "239.255.19.80", &mreq.imr_multiaddr);
        mreq.imr_interface.s_addr = INADDR_ANY;
        setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&mreq), sizeof(mreq));

        char buf[1024];
        while (g_beacon_listener_running.load()) {
            sockaddr_in sender_addr{};
            int sender_len = sizeof(sender_addr);
            int n = recvfrom(sock, buf, sizeof(buf) - 1, 0,
                reinterpret_cast<sockaddr*>(&sender_addr), &sender_len);
            if (n > 0) {
                buf[n] = '\0';
                if (strstr(buf, "LUMEN_NODE_V1") != nullptr) {
                    char ip_str[INET_ADDRSTRLEN] = { 0 };
                    inet_ntop(AF_INET, &sender_addr.sin_addr, ip_str, sizeof(ip_str));

                    DiscoveredNodeInfo info;
                    info.ip = ip_str;
                    info.device_id = ExtractJsonString(buf, "device_id");
                    info.device_name = ExtractJsonString(buf, "device_name");
                    info.platform = ExtractJsonString(buf, "platform");
                    info.mode = ExtractJsonInt(buf, "mode", 1);
                    info.srt_port = ExtractJsonInt(buf, "srt_port", 10000);
                    info.rtsp_port = ExtractJsonInt(buf, "rtsp_port", 8554);
                    info.http_port = ExtractJsonInt(buf, "http_port", 8080);
                    info.latency_ms = ExtractJsonInt(buf, "latency_ms", 150);
                    if (info.latency_ms < 20) info.latency_ms = 150;
                    RegisterDiscoveredNode(info);
                }
            }
        }
        closesocket(sock);
        }).detach();
}

static bool ProbeLumenNodeHttp(const std::string& ip, DiscoveredNodeInfo& out_info) {
    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) return false;

    u_long non_blocking = 1;
    ioctlsocket(sock, FIONBIO, &non_blocking);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(8080);
    inet_pton(AF_INET, ip.c_str(), &addr.sin_addr);

    connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));

    fd_set write_fds;
    FD_ZERO(&write_fds);
    FD_SET(sock, &write_fds);
    timeval tv{ 0, 120000 };

    bool found = false;
    if (select(0, nullptr, &write_fds, nullptr, &tv) > 0) {
        u_long blocking = 0;
        ioctlsocket(sock, FIONBIO, &blocking);
        DWORD timeout_ms = 200;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

        const char* req = "GET /api/state HTTP/1.1\r\nHost: lumen\r\nConnection: close\r\n\r\n";
        send(sock, req, static_cast<int>(strlen(req)), 0);

        std::string resp;
        resp.reserve(2048);
        char buf[1024];
        while (resp.size() < 4096) {
            int n = recv(sock, buf, sizeof(buf), 0);
            if (n <= 0) break;
            resp.append(buf, static_cast<size_t>(n));
        }

        if (resp.find("\"is_live\"") != std::string::npos || resp.find("\"tally\"") != std::string::npos) {
            out_info = DiscoveredNodeInfo{};
            out_info.ip = ip;
            out_info.device_id = ExtractJsonString(resp.c_str(), "device_id");
            out_info.device_name = ExtractJsonString(resp.c_str(), "device_name");
            out_info.platform = ExtractJsonString(resp.c_str(), "platform");
            found = true;
        }
    }
    closesocket(sock);
    return found;
}

static void ScanLanForLumenNodesAsync() {
    if (g_is_scanning.exchange(true)) return;

    std::thread([]() {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);

        std::vector<std::string> prefixes;
        char hostname[256] = { 0 };
        if (gethostname(hostname, sizeof(hostname)) == 0) {
            addrinfo hints{}, * res = nullptr;
            hints.ai_family = AF_INET;
            if (getaddrinfo(hostname, nullptr, &hints, &res) == 0) {
                for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
                    sockaddr_in* ipv4 = reinterpret_cast<sockaddr_in*>(p->ai_addr);
                    char ip_str[INET_ADDRSTRLEN] = { 0 };
                    inet_ntop(AF_INET, &ipv4->sin_addr, ip_str, sizeof(ip_str));
                    std::string s(ip_str);
                    if (s.find("127.") != 0 && s.find("169.254.") != 0) {
                        size_t last_dot = s.rfind('.');
                        if (last_dot != std::string::npos) {
                            prefixes.push_back(s.substr(0, last_dot + 1));
                        }
                    }
                }
                freeaddrinfo(res);
            }
        }

        for (const auto& prefix : prefixes) {
            for (int batch = 0; batch < 4; ++batch) {
                std::vector<std::thread> workers;
                for (int i = batch * 64 + 1; i <= (batch + 1) * 64 && i < 255; ++i) {
                    std::string target_ip = prefix + std::to_string(i);
                    workers.emplace_back([target_ip]() {
                        DiscoveredNodeInfo info;
                        if (ProbeLumenNodeHttp(target_ip, info)) {
                            RegisterDiscoveredNode(info);
                        }
                        });
                }
                for (auto& t : workers) {
                    if (t.joinable()) t.join();
                }
            }
        }

        g_is_scanning.store(false);
        }).detach();
}

static void SendTallyToPhoneAsync(const std::string& ip, int http_port, const std::string& tally_mode) {
    if (ip.empty() || ip == "0.0.0.0") return;
    int port = (http_port > 0 && http_port <= 65535) ? http_port : 8080;
    std::thread([ip, port, tally_mode]() {
        SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock == INVALID_SOCKET) return;

        DWORD timeout_ms = 300;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<u_short>(port));
        inet_pton(AF_INET, ip.c_str(), &addr.sin_addr);

        if (connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            char body[64];
            snprintf(body, sizeof(body), "{\"tally\":\"%s\"}", tally_mode.c_str());
            char req[256];
            snprintf(req, sizeof(req),
                "POST /api/tally HTTP/1.1\r\n"
                "Host: %s:%d\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: %zu\r\n"
                "Connection: close\r\n\r\n%s",
                ip.c_str(), port, strlen(body), body);
            send(sock, req, static_cast<int>(strlen(req)), 0);
        }
        closesocket(sock);
        }).detach();
}

// ============================================================================
// 4. OBS Source 生命周期：多机位独立绑定 + 自动分配空闲机位 + 零延迟音视频直通
// ============================================================================
static const char* lumen_source_get_name(void* type_data) {
    (void)type_data;
    return "Lumen Node Camera";
}

static void AutoFillSettingsFromNode(obs_data_t* settings, const DiscoveredNodeInfo& node) {
    if (!settings) return;
    p_obs_data_set_int(settings, "stream_mode", node.mode);
    p_obs_data_set_string(settings, "manual_ip", node.ip.c_str());
    int stream_port = (node.mode == MODE_RTSP_PULL) ? node.rtsp_port : node.srt_port;
    p_obs_data_set_int(settings, "srt_port", stream_port);
    p_obs_data_set_int(settings, "http_port", node.http_port);
    p_obs_data_set_int(settings, "latency_ms", node.latency_ms);
    if (!node.device_id.empty()) {
        p_obs_data_set_string(settings, "_bound_device_id", node.device_id.c_str());
    }
    if (!node.device_name.empty()) {
        p_obs_data_set_string(settings, "_bound_device_name", node.device_name.c_str());
    }
}

static void BindContextToNode(LumenSourceContext* ctx, const DiscoveredNodeInfo& node) {
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
    ctx->phone_ip = node.ip;
    ctx->bound_device_id = node.device_id;
    ctx->bound_device_name = node.device_name;
    ctx->mode = node.mode;
    ctx->srt_port = (node.mode == MODE_RTSP_PULL) ? node.rtsp_port : node.srt_port;
    ctx->http_port = node.http_port;
    ctx->latency_ms = node.latency_ms;
}

static void RebuildInternalMediaSource(LumenSourceContext* ctx) {
    if (!ctx) return;

    InstallLowLatencyFFmpegHook();

    char url_buf[512] = { 0 };
    // 使用三元运算符替代 std::max，避免与 <windows.h> 的 max(a,b) 宏冲突导致 C2589 编译错误
    int effective_latency_ms = (ctx->latency_ms > 150) ? ctx->latency_ms : 150;
    int latency_us = effective_latency_ms * 1000;

    if (ctx->mode == MODE_RTSP_PULL) {
        if (ctx->phone_ip.empty()) return;
        int rtsp_port = (ctx->srt_port == 10000) ? 8554 : ctx->srt_port;
        snprintf(url_buf, sizeof(url_buf), "rtsp://%s:%d/live", ctx->phone_ip.c_str(), rtsp_port);
    }
    else if (ctx->mode == MODE_SRT_CALLER) {
        if (ctx->phone_ip.empty()) return;
        // 采用 150ms SRT ARQ 重传窗口 + tlpktdrop=1（与手机端对齐，避免极端 Wi-Fi 抖动队头阻塞引发超时断流闪黑）+ 5s 读写超时
        snprintf(url_buf, sizeof(url_buf),
            "srt://%s:%d?mode=caller&latency=%d&rcvlatency=%d&peerlatency=%d&tlpktdrop=1&nakreport=1&maxbw=0&oheadbw=100&rcvbuf=8388608&timeout=5000000",
            ctx->phone_ip.c_str(), ctx->srt_port, latency_us, latency_us, latency_us);
    }
    else {
        snprintf(url_buf, sizeof(url_buf),
            "srt://0.0.0.0:%d?mode=listener&latency=%d&rcvlatency=%d&peerlatency=%d&tlpktdrop=1&nakreport=1&maxbw=0&oheadbw=100&rcvbuf=8388608&timeout=5000000",
            ctx->srt_port, latency_us, latency_us, latency_us);
    }

    if (ctx->ffmpeg_child && ctx->current_uri == url_buf) {
        return;
    }
    ctx->current_uri = url_buf;
    ctx->next_obs_audio_ts_ns = 0;

    if (p_blog) {
        p_blog(LOG_INFO, "[obs-lumen-source] [Cam#%u %s] Connecting internal stream to: %s",
            ctx->instance_id,
            ctx->bound_device_name.empty() ? "Auto" : ctx->bound_device_name.c_str(),
            url_buf);
    }

    obs_data_t* settings = p_obs_data_create();
    p_obs_data_set_string(settings, "input", url_buf);
    p_obs_data_set_bool(settings, "is_local_file", false);
    if (ctx->mode != MODE_RTSP_PULL) {
        p_obs_data_set_string(settings, "input_format", "mpegts");
    }
    else {
        p_obs_data_set_string(settings, "input_format", "");
    }

    p_obs_data_set_int(settings, "buffering_mb", 0);
    p_obs_data_set_bool(settings, "hw_decode", false);
    p_obs_data_set_int(settings, "reconnect_delay_sec", 1);
    p_obs_data_set_bool(settings, "restart_on_activate", false);
    p_obs_data_set_bool(settings, "clear_on_media_end", false);
    p_obs_data_set_bool(settings, "close_when_inactive", false);
    p_obs_data_set_int(settings, "speed_percent", 100);
    p_obs_data_set_string(
        settings, "ffmpeg_options",
        "probesize=262144 analyzeduration=100000 fpsprobesize=0 max_delay=0");

    if (!ctx->ffmpeg_child) {
        char child_name[64] = { 0 };
        snprintf(child_name, sizeof(child_name), "Lumen_Internal_FFmpeg_%u", ctx->instance_id);
        obs_source_t* created_child = p_obs_source_create_private("ffmpeg_source", child_name, settings);
        if (created_child) {
            {
                std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
                ctx->ffmpeg_child = created_child;
            }
            if (p_obs_source_set_async_unbuffered) {
                p_obs_source_set_async_unbuffered(created_child, true);
            }
            if (ctx->self) {
                p_obs_source_add_active_child(ctx->self, created_child);
                if (ctx->is_showing) p_obs_source_inc_showing(created_child);
                if (ctx->is_active) p_obs_source_inc_active(created_child);
            }
        }
    }
    else {
        p_obs_source_update(ctx->ffmpeg_child, settings);
        if (p_obs_source_set_async_unbuffered) {
            p_obs_source_set_async_unbuffered(ctx->ffmpeg_child, true);
        }
    }

    p_obs_data_release(settings);
}

static void lumen_source_update(void* data, obs_data_t* settings) {
    auto* ctx = static_cast<LumenSourceContext*>(data);
    if (!ctx || !settings) return;

    if (p_obs_source_set_monitoring_type && ctx->self) {
        p_obs_source_set_monitoring_type(ctx->self, OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT);
    }

    const char* selected_dev = p_obs_data_get_string(settings, "discovered_ip");
    const char* last_applied = p_obs_data_get_string(settings, "_last_applied_dev");
    const char* saved_bound_id = p_obs_data_get_string(settings, "_bound_device_id");
    const char* saved_bound_name = p_obs_data_get_string(settings, "_bound_device_name");
    ctx->selected_dev = (selected_dev && strlen(selected_dev) > 0) ? selected_dev : "auto";

    if (saved_bound_id && strlen(saved_bound_id) > 0 && ctx->bound_device_id.empty()) {
        std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
        ctx->bound_device_id = saved_bound_id;
        if (saved_bound_name && strlen(saved_bound_name) > 0) {
            ctx->bound_device_name = saved_bound_name;
        }
    }

    if (ctx->selected_dev != "auto" && ctx->selected_dev != "manual") {
        DiscoveredNodeInfo node;
        if (FindDiscoveredNodeByKey(ctx->selected_dev, node)) {
            bool dev_changed = (!last_applied || ctx->selected_dev != last_applied);
            bool ip_drifted = (ctx->selected_dev.rfind("uuid:", 0) == 0 && ctx->phone_ip != node.ip);
            if (dev_changed || ip_drifted) {
                AutoFillSettingsFromNode(settings, node);
                p_obs_data_set_string(settings, "_last_applied_dev", ctx->selected_dev.c_str());
            }
            BindContextToNode(ctx, node);
        }
    }
    else if (ctx->selected_dev == "auto") {
        const char* cur_ip = p_obs_data_get_string(settings, "manual_ip");
        if (!cur_ip || strlen(cur_ip) == 0) {
            DiscoveredNodeInfo free_node;
            if (GetUnassignedNodeForContext(ctx, free_node)) {
                std::string node_key = GetNodeIdentityKey(free_node);
                AutoFillSettingsFromNode(settings, free_node);
                p_obs_data_set_string(settings, "discovered_ip", node_key.c_str());
                p_obs_data_set_string(settings, "_last_applied_dev", node_key.c_str());
                ctx->selected_dev = node_key;
                BindContextToNode(ctx, free_node);
            }
        }
    }

    int next_mode = static_cast<int>(p_obs_data_get_int(settings, "stream_mode"));
    int next_srt_port = static_cast<int>(p_obs_data_get_int(settings, "srt_port"));
    int next_http_port = static_cast<int>(p_obs_data_get_int(settings, "http_port"));
    int next_latency = static_cast<int>(p_obs_data_get_int(settings, "latency_ms"));
    if (next_srt_port <= 0) next_srt_port = 10000;
    if (next_http_port <= 0) next_http_port = 8080;
    if (next_latency < 15) next_latency = 150;

    const char* manual_ip = p_obs_data_get_string(settings, "manual_ip");
    {
        std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
        ctx->mode = next_mode;
        ctx->srt_port = next_srt_port;
        ctx->http_port = next_http_port;
        ctx->latency_ms = next_latency;
        if (manual_ip && strlen(manual_ip) > 0) {
            ctx->phone_ip = manual_ip;
        }
        if (ctx->selected_dev == "manual") {
            ctx->bound_device_id.clear();
            ctx->bound_device_name.clear();
        }
    }

    RebuildInternalMediaSource(ctx);
}

static void* lumen_source_create(obs_data_t* settings, obs_source_t* source) {
    auto* ctx = new LumenSourceContext();
    ctx->instance_id = g_next_instance_id.fetch_add(1);
    ctx->self = source;
    RegisterLumenContext(ctx);
    if (source) {
        if (p_obs_source_set_async_unbuffered) {
            p_obs_source_set_async_unbuffered(source, true);
        }
        // 自动取消静音，并默认开启“监听并输出 (Monitor and Output)”，确保电脑音箱/耳机直接听到声音
        if (p_obs_source_set_muted) {
            p_obs_source_set_muted(source, false);
        }
        if (p_obs_source_set_monitoring_type) {
            p_obs_source_set_monitoring_type(source, OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT);
        }
    }
    StartUdpBeaconListener();
    ScanLanForLumenNodesAsync();
    lumen_source_update(ctx, settings);
    return ctx;
}

static void lumen_source_destroy(void* data) {
    auto* ctx = static_cast<LumenSourceContext*>(data);
    if (!ctx) return;

    UnregisterLumenContext(ctx);

    if (!ctx->phone_ip.empty()) {
        SendTallyToPhoneAsync(ctx->phone_ip, ctx->http_port, "off");
    }

    if (ctx->ffmpeg_child) {
        if (ctx->is_active) p_obs_source_dec_active(ctx->ffmpeg_child);
        if (ctx->is_showing) p_obs_source_dec_showing(ctx->ffmpeg_child);
        if (ctx->self) p_obs_source_remove_active_child(ctx->self, ctx->ffmpeg_child);
        p_obs_source_release(ctx->ffmpeg_child);
        ctx->ffmpeg_child = nullptr;
    }
    delete ctx;
}

static uint32_t lumen_source_get_width(void* data) {
    auto* ctx = static_cast<LumenSourceContext*>(data);
    return (ctx && ctx->ffmpeg_child) ? p_obs_source_get_width(ctx->ffmpeg_child) : 0;
}

static uint32_t lumen_source_get_height(void* data) {
    auto* ctx = static_cast<LumenSourceContext*>(data);
    return (ctx && ctx->ffmpeg_child) ? p_obs_source_get_height(ctx->ffmpeg_child) : 0;
}

static void lumen_source_video_tick(void* data, float seconds) {
    auto* ctx = static_cast<LumenSourceContext*>(data);
    if (!ctx) return;

    if (!g_hooks_installed.load()) {
        InstallLowLatencyFFmpegHook();
    }

    uint32_t w = (ctx->ffmpeg_child) ? p_obs_source_get_width(ctx->ffmpeg_child) : 0;
    if (w > 0) {
        ctx->scan_retry_timer = 0.0f;
        ctx->tally_heartbeat_timer += seconds;
        // 当视频流刚建立连接（或手机 App 重启重连）以及每 2.5 秒心跳时，主动向手机同步当前 Tally 状态
        if (!ctx->was_stream_ready || ctx->tally_heartbeat_timer >= 2.5f) {
            ctx->was_stream_ready = true;
            ctx->tally_heartbeat_timer = 0.0f;
            if (!ctx->phone_ip.empty()) {
                SendTallyToPhoneAsync(ctx->phone_ip, ctx->http_port,
                    ctx->is_active ? "program" : (ctx->is_showing ? "preview" : "off"));
            }
        }
        return;
    }

    ctx->was_stream_ready = false;

    // 1. 已按 UUID 绑定的来源若遇到手机 DHCP 漂移换了 IP，自动追踪新 IP 重连
    if (ctx->selected_dev.rfind("uuid:", 0) == 0) {
        DiscoveredNodeInfo matched;
        if (FindDiscoveredNodeByKey(ctx->selected_dev, matched)) {
            if (ctx->phone_ip != matched.ip || ctx->srt_port != matched.srt_port) {
                BindContextToNode(ctx, matched);
                if (p_obs_source_get_settings && ctx->self) {
                    obs_data_t* settings = p_obs_source_get_settings(ctx->self);
                    if (settings) {
                        AutoFillSettingsFromNode(settings, matched);
                        p_obs_data_release(settings);
                    }
                }
                RebuildInternalMediaSource(ctx);
                SendTallyToPhoneAsync(ctx->phone_ip, ctx->http_port,
                    ctx->is_active ? "program" : (ctx->is_showing ? "preview" : "off"));
                return;
            }
        }
    }
    // 2. [Auto] 模式自动认领一台尚未被其他 OBS 来源占用的空闲手机并自动锁定身份，避免双机位互相抢流
    else if (ctx->selected_dev == "auto") {
        DiscoveredNodeInfo free_node;
        if (GetUnassignedNodeForContext(ctx, free_node)) {
            if (ctx->phone_ip != free_node.ip || ctx->srt_port != free_node.srt_port) {
                std::string node_key = GetNodeIdentityKey(free_node);
                BindContextToNode(ctx, free_node);
                ctx->selected_dev = node_key;

                if (p_obs_source_get_settings && ctx->self) {
                    obs_data_t* settings = p_obs_source_get_settings(ctx->self);
                    if (settings) {
                        AutoFillSettingsFromNode(settings, free_node);
                        p_obs_data_set_string(settings, "discovered_ip", node_key.c_str());
                        p_obs_data_set_string(settings, "_last_applied_dev", node_key.c_str());
                        p_obs_data_release(settings);
                    }
                }

                RebuildInternalMediaSource(ctx);
                SendTallyToPhoneAsync(ctx->phone_ip, ctx->http_port,
                    ctx->is_active ? "program" : (ctx->is_showing ? "preview" : "off"));
                return;
            }
        }
    }

    ctx->scan_retry_timer += seconds;
    if (ctx->scan_retry_timer >= 4.0f) {
        ctx->scan_retry_timer = 0.0f;
        ScanLanForLumenNodesAsync();
    }
}

static void lumen_source_video_render(void* data, gs_effect_t* effect) {
    (void)effect;
    auto* ctx = static_cast<LumenSourceContext*>(data);
    if (ctx && ctx->ffmpeg_child) {
        p_obs_source_video_render(ctx->ffmpeg_child);
    }
}

static void lumen_source_enum_active_sources(void* data, obs_source_enum_proc_t enum_callback, void* param) {
    auto* ctx = static_cast<LumenSourceContext*>(data);
    if (ctx && ctx->ffmpeg_child) {
        enum_callback(ctx->self, ctx->ffmpeg_child, param);
    }
}

static void lumen_source_activate(void* data) {
    auto* ctx = static_cast<LumenSourceContext*>(data);
    if (!ctx) return;
    ctx->is_active = true;
    if (ctx->ffmpeg_child) p_obs_source_inc_active(ctx->ffmpeg_child);
    SendTallyToPhoneAsync(ctx->phone_ip, ctx->http_port, "program");
}

static void lumen_source_deactivate(void* data) {
    auto* ctx = static_cast<LumenSourceContext*>(data);
    if (!ctx) return;
    ctx->is_active = false;
    if (ctx->ffmpeg_child) p_obs_source_dec_active(ctx->ffmpeg_child);
    SendTallyToPhoneAsync(ctx->phone_ip, ctx->http_port, ctx->is_showing ? "preview" : "off");
}

static void lumen_source_show(void* data) {
    auto* ctx = static_cast<LumenSourceContext*>(data);
    if (!ctx) return;
    ctx->is_showing = true;
    if (ctx->ffmpeg_child) p_obs_source_inc_showing(ctx->ffmpeg_child);
    if (!ctx->is_active) {
        SendTallyToPhoneAsync(ctx->phone_ip, ctx->http_port, "preview");
    }
}

static void lumen_source_hide(void* data) {
    auto* ctx = static_cast<LumenSourceContext*>(data);
    if (!ctx) return;
    ctx->is_showing = false;
    if (ctx->ffmpeg_child) p_obs_source_dec_showing(ctx->ffmpeg_child);
    if (!ctx->is_active) {
        SendTallyToPhoneAsync(ctx->phone_ip, ctx->http_port, "off");
    }
}

static void lumen_source_get_defaults(obs_data_t* settings) {
    p_obs_data_set_default_string(settings, "discovered_ip", "auto");
    p_obs_data_set_default_int(settings, "stream_mode", MODE_SRT_CALLER);
    p_obs_data_set_default_int(settings, "srt_port", 10000);
    p_obs_data_set_default_int(settings, "http_port", 8080);
    p_obs_data_set_default_int(settings, "latency_ms", 150);
    // 保持 manual_ip 默认为空，由 lumen_source_create/update 为每个新来源自动分配一台尚未占用的空闲手机
    p_obs_data_set_default_string(settings, "manual_ip", "");
}

static bool OnDiscoveredDeviceModified(obs_properties_t* props, obs_property_t* property, obs_data_t* settings) {
    (void)props;
    (void)property;
    if (!settings) return false;

    const char* selected_dev = p_obs_data_get_string(settings, "discovered_ip");
    const char* last_applied = p_obs_data_get_string(settings, "_last_applied_dev");
    if (!selected_dev) return false;

    if (strcmp(selected_dev, "manual") == 0) {
        return false;
    }

    if (strcmp(selected_dev, "auto") == 0) {
        DiscoveredNodeInfo free_node;
        if (GetUnassignedNodeForContext(nullptr, free_node)) {
            const char* cur_ip = p_obs_data_get_string(settings, "manual_ip");
            if (!cur_ip || strlen(cur_ip) == 0) {
                AutoFillSettingsFromNode(settings, free_node);
                p_obs_data_set_string(settings, "_last_applied_dev", "auto");
                return true;
            }
        }
        return false;
    }

    if (!last_applied || strcmp(selected_dev, last_applied) != 0) {
        DiscoveredNodeInfo node;
        if (FindDiscoveredNodeByKey(selected_dev, node)) {
            AutoFillSettingsFromNode(settings, node);
            p_obs_data_set_string(settings, "_last_applied_dev", selected_dev);
            return true;
        }
    }
    return false;
}

static bool OnScanButtonClicked(obs_properties_t* props, obs_property_t* property, void* data) {
    (void)props;
    (void)property;
    ScanLanForLumenNodesAsync();

    auto* ctx = static_cast<LumenSourceContext*>(data);
    if (ctx && ctx->self && p_obs_source_get_settings) {
        if (ctx->selected_dev == "auto" && ctx->phone_ip.empty()) {
            DiscoveredNodeInfo free_node;
            if (GetUnassignedNodeForContext(ctx, free_node)) {
                obs_data_t* settings = p_obs_source_get_settings(ctx->self);
                if (settings) {
                    std::string node_key = GetNodeIdentityKey(free_node);
                    AutoFillSettingsFromNode(settings, free_node);
                    p_obs_data_set_string(settings, "discovered_ip", node_key.c_str());
                    p_obs_data_set_string(settings, "_last_applied_dev", node_key.c_str());
                    lumen_source_update(ctx, settings);
                    p_obs_data_release(settings);
                }
            }
        }
    }
    return true;
}

static bool OnOpenWebHudButtonClicked(obs_properties_t* props, obs_property_t* property, void* data) {
    (void)props;
    (void)property;
    auto* ctx = static_cast<LumenSourceContext*>(data);
    std::string target_ip;
    int http_port = 8080;

    if (ctx) {
        target_ip = ctx->phone_ip;
        if (ctx->http_port > 0 && ctx->http_port <= 65535) {
            http_port = ctx->http_port;
        }
        if (target_ip.empty() && ctx->self && p_obs_source_get_settings) {
            obs_data_t* settings = p_obs_source_get_settings(ctx->self);
            if (settings) {
                const char* manual_ip = p_obs_data_get_string(settings, "manual_ip");
                if (manual_ip && strlen(manual_ip) > 0) {
                    target_ip = manual_ip;
                }
                int cfg_port = static_cast<int>(p_obs_data_get_int(settings, "http_port"));
                if (cfg_port > 0 && cfg_port <= 65535) {
                    http_port = cfg_port;
                }
                p_obs_data_release(settings);
            }
        }
    }
    if (target_ip.empty()) {
        DiscoveredNodeInfo free_node;
        if (GetUnassignedNodeForContext(ctx, free_node)) {
            target_ip = free_node.ip;
            http_port = free_node.http_port;
        }
    }
    if (!target_ip.empty() && target_ip != "0.0.0.0") {
        char hud_url[256] = { 0 };
        snprintf(hud_url, sizeof(hud_url), "http://%s:%d", target_ip.c_str(), http_port);
        ShellExecuteA(nullptr, "open", hud_url, nullptr, nullptr, SW_SHOWNORMAL);
    }
    return false;
}

static obs_properties_t* lumen_source_get_properties(void* data) {
    auto* ctx = static_cast<LumenSourceContext*>(data);
    obs_properties_t* props = p_obs_properties_create();

    obs_property_t* dev_list = p_obs_properties_add_list(
        props, "discovered_ip", "Discovered Camera (Multi-Cam Binding)", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);

    p_obs_property_list_add_string(dev_list, "[Auto] Auto-Assign Next Free Camera", "auto");

    std::string current_selected_key = ctx ? ctx->selected_dev : "";
    bool current_key_present = (current_selected_key.empty() ||
        current_selected_key == "auto" ||
        current_selected_key == "manual");

    {
        std::lock_guard<std::mutex> lk(g_devices_mutex);
        for (const auto& node : g_discovered_nodes) {
            std::string key = GetNodeIdentityKey(node);
            std::string label = FormatNodeDisplayLabel(node);
            p_obs_property_list_add_string(dev_list, label.c_str(), key.c_str());
            if (key == current_selected_key) {
                current_key_present = true;
            }
        }
    }

    // 若已绑定的相机暂时离线，仍保留其下拉条目以免 OBS 重置用户配置
    if (!current_key_present && ctx) {
        char offline_label[256] = { 0 };
        snprintf(offline_label, sizeof(offline_label), "[Offline] %s - %s:%d",
            ctx->bound_device_name.empty() ? "Saved Camera" : ctx->bound_device_name.c_str(),
            ctx->phone_ip.empty() ? "0.0.0.0" : ctx->phone_ip.c_str(),
            ctx->srt_port);
        p_obs_property_list_add_string(dev_list, offline_label, current_selected_key.c_str());
    }

    p_obs_property_list_add_string(dev_list, "[Manual] Lock Custom IP / Port Settings", "manual");

    if (p_obs_property_set_modified_callback) {
        p_obs_property_set_modified_callback(dev_list, OnDiscoveredDeviceModified);
    }

    p_obs_properties_add_button(props, "scan_btn", "Scan LAN & Refresh Camera List", OnScanButtonClicked);
    p_obs_properties_add_button(props, "open_hud_btn", "Open Web Director's HUD (Browser)", OnOpenWebHudButtonClicked);

    obs_property_t* mode_list = p_obs_properties_add_list(
        props, "stream_mode", "Connection Mode", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    p_obs_property_list_add_int(mode_list, "SRT Caller (Recommended: Pull from Phone Listener)", MODE_SRT_CALLER);
    p_obs_property_list_add_int(mode_list, "SRT Listener (Wait for Phone to Push)", MODE_SRT_LISTENER);
    p_obs_property_list_add_int(mode_list, "RTSP Pull (rtsp://IP:Port/live)", MODE_RTSP_PULL);

    p_obs_properties_add_text(props, "manual_ip", "Target IP Address (Auto-filled / Editable)", OBS_TEXT_DEFAULT);
    p_obs_properties_add_int(props, "srt_port", "Stream Port (SRT: 10000 / RTSP: 8554)", 1024, 65535, 1);
    p_obs_properties_add_int(props, "http_port", "Tally & Control HTTP Port", 1024, 65535, 1);
    p_obs_properties_add_int(props, "latency_ms", "SRT Latency (ms)", 15, 500, 5);

    return props;
}

static struct obs_source_info g_lumen_source_info = {};

// ============================================================================
// 5. OBS 插件标准导出入口函数
// ============================================================================
static obs_module_t* g_obs_module_pointer = nullptr;

extern "C" __declspec(dllexport) void obs_module_set_pointer(obs_module_t * module) {
    g_obs_module_pointer = module;
}

extern "C" __declspec(dllexport) uint32_t obs_module_ver(void) {
    if (!p_obs_get_version) {
        LoadObsFunctions();
    }
    return p_obs_get_version ? p_obs_get_version() : ((30U << 24) | (0U << 16) | 0U);
}

extern "C" __declspec(dllexport) const char* obs_module_name(void) {
    return "lumen-node-obs";
}

extern "C" __declspec(dllexport) const char* obs_module_description(void) {
    return "Lumen Node Camera Source for OBS (Low-Latency Multi-Cam SRT)";
}

extern "C" __declspec(dllexport) bool obs_module_load(void) {
    if (!LoadObsFunctions()) {
        return false;
    }

    InstallLowLatencyFFmpegHook();
    StartUdpBeaconListener();
    ScanLanForLumenNodesAsync();

    memset(&g_lumen_source_info, 0, sizeof(g_lumen_source_info));
    g_lumen_source_info.id = "lumen_node_source";
    g_lumen_source_info.type = OBS_SOURCE_TYPE_INPUT;
    g_lumen_source_info.output_flags =
        OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CUSTOM_DRAW;
    g_lumen_source_info.get_name = lumen_source_get_name;
    g_lumen_source_info.create = lumen_source_create;
    g_lumen_source_info.destroy = lumen_source_destroy;
    g_lumen_source_info.get_width = lumen_source_get_width;
    g_lumen_source_info.get_height = lumen_source_get_height;
    g_lumen_source_info.get_defaults = lumen_source_get_defaults;
    g_lumen_source_info.get_properties = lumen_source_get_properties;
    g_lumen_source_info.update = lumen_source_update;
    g_lumen_source_info.activate = lumen_source_activate;
    g_lumen_source_info.deactivate = lumen_source_deactivate;
    g_lumen_source_info.show = lumen_source_show;
    g_lumen_source_info.hide = lumen_source_hide;
    g_lumen_source_info.video_tick = lumen_source_video_tick;
    g_lumen_source_info.video_render = lumen_source_video_render;
    g_lumen_source_info.enum_active_sources = lumen_source_enum_active_sources;
    g_lumen_source_info.enum_all_sources = lumen_source_enum_active_sources;

    p_obs_register_source_s(&g_lumen_source_info, sizeof(g_lumen_source_info));
    return true;
}

extern "C" __declspec(dllexport) void obs_module_unload(void) {
    g_beacon_listener_running.store(false);
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    (void)hModule;
    (void)ul_reason_for_call;
    (void)lpReserved;
    return TRUE;
}