#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "lumen_lan_discovery.h"

typedef struct obs_module obs_module_t;
typedef struct obs_source obs_source_t;
typedef struct obs_scene obs_scene_t;
typedef struct obs_scene_item obs_sceneitem_t;
typedef struct obs_data obs_data_t;
typedef struct obs_properties obs_properties_t;
typedef struct obs_property obs_property_t;
typedef struct gs_effect gs_effect_t;

struct obs_vec2 {
    float x;
    float y;
};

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

enum obs_task_type_abi {
    OBS_TASK_UI_ABI = 0,
    OBS_TASK_GRAPHICS_ABI = 1,
    OBS_TASK_AUDIO_ABI = 2,
    OBS_TASK_DESTROY_ABI = 3,
};

enum obs_bounds_type_abi {
    OBS_BOUNDS_NONE_ABI = 0,
    OBS_BOUNDS_STRETCH_ABI = 1,
    OBS_BOUNDS_SCALE_INNER_ABI = 2,
};

#define OBS_ALIGN_CENTER_ABI 0U
#define OBS_ALIGN_LEFT_ABI   (1U << 0)
#define OBS_ALIGN_TOP_ABI    (1U << 2)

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
typedef bool (*obs_scene_enum_cb_t)(obs_scene_t* scene, obs_sceneitem_t* item, void* param);
typedef void (*obs_task_cb_t)(void* param);
typedef void (*obs_frontend_cb_t)(void* private_data);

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

struct ObsApiTable {
    uint32_t(*obs_get_version)(void) = nullptr;
    void (*blog)(int log_level, const char* format, ...) = nullptr;
    void (*obs_register_source_s)(const struct obs_source_info* info, size_t size) = nullptr;
    obs_source_t* (*obs_source_create)(const char* id, const char* name, obs_data_t* settings, obs_data_t* hotkey_data) = nullptr;
    obs_source_t* (*obs_source_create_private)(const char* id, const char* name, obs_data_t* settings) = nullptr;
    obs_source_t* (*obs_get_source_by_name)(const char* name) = nullptr;
    void (*obs_source_release)(obs_source_t* source) = nullptr;
    void (*obs_source_update)(obs_source_t* source, obs_data_t* settings) = nullptr;
    obs_data_t* (*obs_source_get_settings)(const obs_source_t* source) = nullptr;
    const char* (*obs_source_get_id)(const obs_source_t* source) = nullptr;
    void (*obs_source_video_render)(obs_source_t* source) = nullptr;
    uint32_t(*obs_source_get_width)(const obs_source_t* source) = nullptr;
    uint32_t(*obs_source_get_height)(const obs_source_t* source) = nullptr;
    void (*obs_source_add_active_child)(obs_source_t* parent, obs_source_t* child) = nullptr;
    void (*obs_source_remove_active_child)(obs_source_t* parent, obs_source_t* child) = nullptr;
    void (*obs_source_inc_showing)(obs_source_t* source) = nullptr;
    void (*obs_source_dec_showing)(obs_source_t* source) = nullptr;
    void (*obs_source_inc_active)(obs_source_t* source) = nullptr;
    void (*obs_source_dec_active)(obs_source_t* source) = nullptr;
    void (*obs_source_set_async_unbuffered)(obs_source_t* source, bool unbuffered) = nullptr;
    void (*obs_source_output_audio)(obs_source_t* source, const struct obs_source_audio_pkt* audio) = nullptr;
    void (*obs_source_set_monitoring_type)(obs_source_t* source, enum obs_monitoring_type type) = nullptr;
    void (*obs_source_set_muted)(obs_source_t* source, bool muted) = nullptr;
    uint64_t(*os_gettime_ns)(void) = nullptr;
    bool (*os_sleepto_ns)(uint64_t time_target) = nullptr;
    void (*obs_queue_task)(int type, obs_task_cb_t task, void* param, bool wait) = nullptr;

    obs_scene_t* (*obs_scene_from_source)(const obs_source_t* source) = nullptr;
    obs_sceneitem_t* (*obs_scene_add)(obs_scene_t* scene, obs_source_t* source) = nullptr;
    void (*obs_scene_enum_items)(obs_scene_t* scene, obs_scene_enum_cb_t callback, void* param) = nullptr;
    obs_source_t* (*obs_sceneitem_get_source)(const obs_sceneitem_t* item) = nullptr;
    void (*obs_sceneitem_set_pos)(obs_sceneitem_t* item, const struct obs_vec2* pos) = nullptr;
    void (*obs_sceneitem_set_alignment)(obs_sceneitem_t* item, uint32_t alignment) = nullptr;
    void (*obs_sceneitem_set_bounds_type)(obs_sceneitem_t* item, int type) = nullptr;
    void (*obs_sceneitem_set_bounds)(obs_sceneitem_t* item, const struct obs_vec2* bounds) = nullptr;
    void (*obs_sceneitem_set_bounds_alignment)(obs_sceneitem_t* item, uint32_t alignment) = nullptr;

    void (*obs_frontend_add_tools_menu_item)(const char* name, obs_frontend_cb_t callback, void* private_data) = nullptr;
    obs_source_t* (*obs_frontend_get_current_scene)(void) = nullptr;

    obs_data_t* (*obs_data_create)(void) = nullptr;
    void (*obs_data_release)(obs_data_t* data) = nullptr;
    void (*obs_data_set_string)(obs_data_t* data, const char* name, const char* val) = nullptr;
    void (*obs_data_set_int)(obs_data_t* data, const char* name, long long val) = nullptr;
    void (*obs_data_set_bool)(obs_data_t* data, const char* name, bool val) = nullptr;
    const char* (*obs_data_get_string)(obs_data_t* data, const char* name) = nullptr;
    long long (*obs_data_get_int)(obs_data_t* data, const char* name) = nullptr;
    void (*obs_data_set_default_string)(obs_data_t* data, const char* name, const char* val) = nullptr;
    void (*obs_data_set_default_int)(obs_data_t* data, const char* name, long long val) = nullptr;

    obs_properties_t* (*obs_properties_create)(void) = nullptr;
    obs_property_t* (*obs_properties_add_list)(obs_properties_t* props, const char* name, const char* desc,
        enum obs_combo_type type, enum obs_combo_format format) = nullptr;
    size_t(*obs_property_list_add_string)(obs_property_t* p, const char* name, const char* val) = nullptr;
    size_t(*obs_property_list_add_int)(obs_property_t* p, const char* name, long long val) = nullptr;
    obs_property_t* (*obs_properties_add_text)(obs_properties_t* props, const char* name, const char* desc,
        enum obs_text_type type) = nullptr;
    obs_property_t* (*obs_properties_add_int)(obs_properties_t* props, const char* name, const char* desc,
        int min, int max, int step) = nullptr;
    obs_property_t* (*obs_properties_add_button)(obs_properties_t* props, const char* name, const char* text,
        obs_property_clicked_t callback) = nullptr;
    void (*obs_property_set_modified_callback)(obs_property_t* p, obs_property_modified_t modified) = nullptr;
};

extern ObsApiTable g_obs;
extern HMODULE g_dll_hmodule;
extern std::mutex g_ctx_registry_mutex;
extern std::atomic<bool> g_hooks_installed;

bool LoadObsFunctions();
void InstallLowLatencyFFmpegHook();
void RegisterLumenContext(LumenSourceContext* ctx);
void UnregisterLumenContext(LumenSourceContext* ctx);
bool IsNodeUsedByAnotherContext(const LumenSourceContext* requester, const lumen_desktop::DiscoveredNodeInfo& node);
bool GetUnassignedNodeForContext(const LumenSourceContext* requester, lumen_desktop::DiscoveredNodeInfo& out_info);

void AutoFillSettingsFromNode(obs_data_t* settings, const lumen_desktop::DiscoveredNodeInfo& node);
void OpenMultiCamManagerWindow();
void CloseMultiCamManagerWindow();
void NotifyMultiCamManagerNodesChanged();
void QuickAddNodesToCurrentScene(const std::vector<lumen_desktop::DiscoveredNodeInfo>& nodes, bool auto_tile);