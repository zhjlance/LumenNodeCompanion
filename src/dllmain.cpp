#pragma warning(disable : 4996)

#include "obs_abi.h"

#include <shellapi.h>
#include <stdio.h>
#include <string.h>

#pragma comment(lib, "shell32.lib")

namespace {

    std::atomic<uint32_t> g_next_instance_id{ 1 };
    struct obs_source_info g_lumen_source_info = {};
    obs_module_t* g_obs_module_pointer = nullptr;

    const char* lumen_source_get_name(void*) {
        return "Lumen Node Camera";
    }

    void BindContextToNode(LumenSourceContext* ctx, const lumen_desktop::DiscoveredNodeInfo& node) {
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

    std::vector<lumen_desktop::DiscoveredNodeInfo> CollectUnassignedOtherNodes(const LumenSourceContext* ctx) {
        std::string self_id, self_ip;
        if (ctx) {
            std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
            self_id = ctx->bound_device_id;
            self_ip = ctx->phone_ip;
        }

        std::vector<lumen_desktop::DiscoveredNodeInfo> others;
        for (const auto& node : lumen_desktop::GetActiveNodesSnapshot()) {
            bool is_self = (!node.device_id.empty() && !self_id.empty() && node.device_id == self_id) ||
                (!self_ip.empty() && node.ip == self_ip);
            if (!is_self && !IsNodeUsedByAnotherContext(ctx, node)) {
                others.push_back(node);
            }
        }
        return others;
    }

    void RebuildInternalMediaSource(LumenSourceContext* ctx) {
        if (!ctx) return;
        InstallLowLatencyFFmpegHook();

        char url_buf[512] = { 0 };
        int effective_latency_ms = (ctx->latency_ms > 150) ? ctx->latency_ms : 150;
        int latency_us = effective_latency_ms * 1000;

        if (ctx->mode == MODE_RTSP_PULL) {
            if (ctx->phone_ip.empty()) return;
            int rtsp_port = (ctx->srt_port == 10000) ? 8554 : ctx->srt_port;
            snprintf(url_buf, sizeof(url_buf), "rtsp://%s:%d/live", ctx->phone_ip.c_str(), rtsp_port);
        }
        else if (ctx->mode == MODE_SRT_CALLER) {
            if (ctx->phone_ip.empty()) return;
            snprintf(url_buf, sizeof(url_buf),
                "srt://%s:%d?mode=caller&latency=%d&rcvlatency=%d&peerlatency=%d&tlpktdrop=1&nakreport=1&maxbw=0&oheadbw=100&rcvbuf=8388608&timeout=5000000",
                ctx->phone_ip.c_str(), ctx->srt_port, latency_us, latency_us, latency_us);
        }
        else {
            snprintf(url_buf, sizeof(url_buf),
                "srt://0.0.0.0:%d?mode=listener&latency=%d&rcvlatency=%d&peerlatency=%d&tlpktdrop=1&nakreport=1&maxbw=0&oheadbw=100&rcvbuf=8388608&timeout=5000000",
                ctx->srt_port, latency_us, latency_us, latency_us);
        }

        if (ctx->ffmpeg_child && ctx->current_uri == url_buf) return;
        ctx->current_uri = url_buf;
        ctx->next_obs_audio_ts_ns = 0;

        if (g_obs.blog) {
            g_obs.blog(LOG_INFO, "[obs-lumen-source] [Cam#%u %s] Connecting to: %s",
                ctx->instance_id, ctx->bound_device_name.empty() ? "Auto" : ctx->bound_device_name.c_str(), url_buf);
        }

        obs_data_t* settings = g_obs.obs_data_create();
        g_obs.obs_data_set_string(settings, "input", url_buf);
        g_obs.obs_data_set_bool(settings, "is_local_file", false);
        g_obs.obs_data_set_string(settings, "input_format", ctx->mode != MODE_RTSP_PULL ? "mpegts" : "");
        g_obs.obs_data_set_int(settings, "buffering_mb", 0);
        g_obs.obs_data_set_bool(settings, "hw_decode", false);
        g_obs.obs_data_set_int(settings, "reconnect_delay_sec", 1);
        g_obs.obs_data_set_bool(settings, "restart_on_activate", false);
        g_obs.obs_data_set_bool(settings, "clear_on_media_end", false);
        g_obs.obs_data_set_bool(settings, "close_when_inactive", false);
        g_obs.obs_data_set_int(settings, "speed_percent", 100);
        g_obs.obs_data_set_string(settings, "ffmpeg_options", "probesize=262144 analyzeduration=100000 fpsprobesize=0 max_delay=0");

        if (!ctx->ffmpeg_child) {
            char child_name[64] = { 0 };
            snprintf(child_name, sizeof(child_name), "Lumen_Internal_FFmpeg_%u", ctx->instance_id);
            obs_source_t* child = g_obs.obs_source_create_private("ffmpeg_source", child_name, settings);
            if (child) {
                {
                    std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
                    ctx->ffmpeg_child = child;
                }
                if (g_obs.obs_source_set_async_unbuffered) g_obs.obs_source_set_async_unbuffered(child, true);
                if (ctx->self) {
                    g_obs.obs_source_add_active_child(ctx->self, child);
                    if (ctx->is_showing) g_obs.obs_source_inc_showing(child);
                    if (ctx->is_active) g_obs.obs_source_inc_active(child);
                }
            }
        }
        else {
            g_obs.obs_source_update(ctx->ffmpeg_child, settings);
            if (g_obs.obs_source_set_async_unbuffered) g_obs.obs_source_set_async_unbuffered(ctx->ffmpeg_child, true);
        }
        g_obs.obs_data_release(settings);
    }

    void lumen_source_update(void* data, obs_data_t* settings) {
        auto* ctx = static_cast<LumenSourceContext*>(data);
        if (!ctx || !settings) return;

        if (g_obs.obs_source_set_monitoring_type && ctx->self) {
            g_obs.obs_source_set_monitoring_type(ctx->self, OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT);
        }

        const char* selected_dev = g_obs.obs_data_get_string(settings, "discovered_ip");
        const char* last_applied = g_obs.obs_data_get_string(settings, "_last_applied_dev");
        const char* saved_bid = g_obs.obs_data_get_string(settings, "_bound_device_id");
        const char* saved_bname = g_obs.obs_data_get_string(settings, "_bound_device_name");
        ctx->selected_dev = (selected_dev && strlen(selected_dev) > 0) ? selected_dev : "auto";

        if (saved_bid && strlen(saved_bid) > 0 && ctx->bound_device_id.empty()) {
            std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
            ctx->bound_device_id = saved_bid;
            if (saved_bname && strlen(saved_bname) > 0) ctx->bound_device_name = saved_bname;
        }

        if (ctx->selected_dev != "auto" && ctx->selected_dev != "manual") {
            lumen_desktop::DiscoveredNodeInfo node;
            if (lumen_desktop::FindActiveNodeByKey(ctx->selected_dev, node)) {
                bool dev_changed = (!last_applied || ctx->selected_dev != last_applied);
                bool ip_drifted = (ctx->selected_dev.rfind("uuid:", 0) == 0 && ctx->phone_ip != node.ip);
                if (dev_changed || ip_drifted) {
                    AutoFillSettingsFromNode(settings, node);
                    g_obs.obs_data_set_string(settings, "_last_applied_dev", ctx->selected_dev.c_str());
                }
                BindContextToNode(ctx, node);
            }
        }
        else if (ctx->selected_dev == "auto") {
            const char* cur_ip = g_obs.obs_data_get_string(settings, "manual_ip");
            if (!cur_ip || strlen(cur_ip) == 0) {
                lumen_desktop::DiscoveredNodeInfo free_node;
                if (GetUnassignedNodeForContext(ctx, free_node)) {
                    std::string key = lumen_desktop::GetNodeIdentityKey(free_node);
                    AutoFillSettingsFromNode(settings, free_node);
                    g_obs.obs_data_set_string(settings, "discovered_ip", key.c_str());
                    g_obs.obs_data_set_string(settings, "_last_applied_dev", key.c_str());
                    ctx->selected_dev = key;
                    BindContextToNode(ctx, free_node);
                }
            }
        }

        int next_mode = static_cast<int>(g_obs.obs_data_get_int(settings, "stream_mode"));
        int next_srt = static_cast<int>(g_obs.obs_data_get_int(settings, "srt_port"));
        int next_http = static_cast<int>(g_obs.obs_data_get_int(settings, "http_port"));
        int next_lat = static_cast<int>(g_obs.obs_data_get_int(settings, "latency_ms"));
        if (next_srt <= 0) next_srt = 10000;
        if (next_http <= 0) next_http = 8080;
        if (next_lat < 15) next_lat = 150;

        const char* manual_ip = g_obs.obs_data_get_string(settings, "manual_ip");
        {
            std::lock_guard<std::mutex> lk(g_ctx_registry_mutex);
            ctx->mode = next_mode;
            ctx->srt_port = next_srt;
            ctx->http_port = next_http;
            ctx->latency_ms = next_lat;
            if (manual_ip && strlen(manual_ip) > 0) ctx->phone_ip = manual_ip;
            if (ctx->selected_dev == "manual") {
                ctx->bound_device_id.clear();
                ctx->bound_device_name.clear();
            }
        }

        RebuildInternalMediaSource(ctx);
    }

    void* lumen_source_create(obs_data_t* settings, obs_source_t* source) {
        auto* ctx = new LumenSourceContext();
        ctx->instance_id = g_next_instance_id.fetch_add(1);
        ctx->self = source;
        RegisterLumenContext(ctx);
        if (source) {
            if (g_obs.obs_source_set_async_unbuffered) g_obs.obs_source_set_async_unbuffered(source, true);
            if (g_obs.obs_source_set_muted) g_obs.obs_source_set_muted(source, false);
            if (g_obs.obs_source_set_monitoring_type) g_obs.obs_source_set_monitoring_type(source, OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT);
        }
        lumen_desktop::StartDiscoveryService();
        lumen_desktop::ScanLanAsync();
        lumen_source_update(ctx, settings);
        return ctx;
    }

    void lumen_source_destroy(void* data) {
        auto* ctx = static_cast<LumenSourceContext*>(data);
        if (!ctx) return;
        UnregisterLumenContext(ctx);
        if (!ctx->phone_ip.empty()) lumen_desktop::SendTallyToPhoneAsync(ctx->phone_ip, ctx->http_port, "off");

        if (ctx->ffmpeg_child) {
            if (ctx->is_active) g_obs.obs_source_dec_active(ctx->ffmpeg_child);
            if (ctx->is_showing) g_obs.obs_source_dec_showing(ctx->ffmpeg_child);
            if (ctx->self) g_obs.obs_source_remove_active_child(ctx->self, ctx->ffmpeg_child);
            g_obs.obs_source_release(ctx->ffmpeg_child);
            ctx->ffmpeg_child = nullptr;
        }
        delete ctx;
    }

    uint32_t lumen_source_get_width(void* data) {
        auto* ctx = static_cast<LumenSourceContext*>(data);
        return (ctx && ctx->ffmpeg_child) ? g_obs.obs_source_get_width(ctx->ffmpeg_child) : 0;
    }

    uint32_t lumen_source_get_height(void* data) {
        auto* ctx = static_cast<LumenSourceContext*>(data);
        return (ctx && ctx->ffmpeg_child) ? g_obs.obs_source_get_height(ctx->ffmpeg_child) : 0;
    }

    void lumen_source_video_tick(void* data, float seconds) {
        auto* ctx = static_cast<LumenSourceContext*>(data);
        if (!ctx) return;
        if (!g_hooks_installed.load()) InstallLowLatencyFFmpegHook();

        uint32_t w = ctx->ffmpeg_child ? g_obs.obs_source_get_width(ctx->ffmpeg_child) : 0;
        if (w > 0) {
            ctx->scan_retry_timer = 0.0f;
            ctx->tally_heartbeat_timer += seconds;
            if (!ctx->was_stream_ready || ctx->tally_heartbeat_timer >= 2.5f) {
                ctx->was_stream_ready = true;
                ctx->tally_heartbeat_timer = 0.0f;
                if (!ctx->phone_ip.empty()) {
                    lumen_desktop::SendTallyToPhoneAsync(ctx->phone_ip, ctx->http_port,
                        ctx->is_active ? "program" : (ctx->is_showing ? "preview" : "off"));
                }
            }
            return;
        }
        ctx->was_stream_ready = false;

        if (ctx->selected_dev.rfind("uuid:", 0) == 0) {
            lumen_desktop::DiscoveredNodeInfo matched;
            if (lumen_desktop::FindActiveNodeByKey(ctx->selected_dev, matched)) {
                if (ctx->phone_ip != matched.ip || ctx->srt_port != matched.srt_port) {
                    BindContextToNode(ctx, matched);
                    if (g_obs.obs_source_get_settings && ctx->self) {
                        if (obs_data_t* s = g_obs.obs_source_get_settings(ctx->self)) {
                            AutoFillSettingsFromNode(s, matched);
                            g_obs.obs_data_release(s);
                        }
                    }
                    RebuildInternalMediaSource(ctx);
                    return;
                }
            }
        }
        else if (ctx->selected_dev == "auto") {
            lumen_desktop::DiscoveredNodeInfo free_node;
            if (GetUnassignedNodeForContext(ctx, free_node)) {
                if (ctx->phone_ip != free_node.ip || ctx->srt_port != free_node.srt_port) {
                    std::string key = lumen_desktop::GetNodeIdentityKey(free_node);
                    BindContextToNode(ctx, free_node);
                    ctx->selected_dev = key;
                    if (g_obs.obs_source_get_settings && ctx->self) {
                        if (obs_data_t* s = g_obs.obs_source_get_settings(ctx->self)) {
                            AutoFillSettingsFromNode(s, free_node);
                            g_obs.obs_data_set_string(s, "discovered_ip", key.c_str());
                            g_obs.obs_data_set_string(s, "_last_applied_dev", key.c_str());
                            g_obs.obs_data_release(s);
                        }
                    }
                    RebuildInternalMediaSource(ctx);
                    return;
                }
            }
        }

        ctx->scan_retry_timer += seconds;
        if (ctx->scan_retry_timer >= 4.0f) {
            ctx->scan_retry_timer = 0.0f;
            lumen_desktop::ScanLanAsync();
        }
    }

    void lumen_source_video_render(void* data, gs_effect_t*) {
        auto* ctx = static_cast<LumenSourceContext*>(data);
        if (ctx && ctx->ffmpeg_child) g_obs.obs_source_video_render(ctx->ffmpeg_child);
    }

    void lumen_source_enum_active(void* data, obs_source_enum_proc_t cb, void* param) {
        auto* ctx = static_cast<LumenSourceContext*>(data);
        if (ctx && ctx->ffmpeg_child) cb(ctx->self, ctx->ffmpeg_child, param);
    }

    void lumen_source_activate(void* data) {
        auto* ctx = static_cast<LumenSourceContext*>(data);
        if (!ctx) return;
        ctx->is_active = true;
        if (ctx->ffmpeg_child) g_obs.obs_source_inc_active(ctx->ffmpeg_child);
        lumen_desktop::SendTallyToPhoneAsync(ctx->phone_ip, ctx->http_port, "program");
    }

    void lumen_source_deactivate(void* data) {
        auto* ctx = static_cast<LumenSourceContext*>(data);
        if (!ctx) return;
        ctx->is_active = false;
        if (ctx->ffmpeg_child) g_obs.obs_source_dec_active(ctx->ffmpeg_child);
        lumen_desktop::SendTallyToPhoneAsync(ctx->phone_ip, ctx->http_port, ctx->is_showing ? "preview" : "off");
    }

    void lumen_source_show(void* data) {
        auto* ctx = static_cast<LumenSourceContext*>(data);
        if (!ctx) return;
        ctx->is_showing = true;
        if (ctx->ffmpeg_child) g_obs.obs_source_inc_showing(ctx->ffmpeg_child);
        if (!ctx->is_active) lumen_desktop::SendTallyToPhoneAsync(ctx->phone_ip, ctx->http_port, "preview");
    }

    void lumen_source_hide(void* data) {
        auto* ctx = static_cast<LumenSourceContext*>(data);
        if (!ctx) return;
        ctx->is_showing = false;
        if (ctx->ffmpeg_child) g_obs.obs_source_dec_showing(ctx->ffmpeg_child);
        if (!ctx->is_active) lumen_desktop::SendTallyToPhoneAsync(ctx->phone_ip, ctx->http_port, "off");
    }

    void lumen_source_get_defaults(obs_data_t* settings) {
        g_obs.obs_data_set_default_string(settings, "discovered_ip", "auto");
        g_obs.obs_data_set_default_int(settings, "stream_mode", MODE_SRT_CALLER);
        g_obs.obs_data_set_default_int(settings, "srt_port", 10000);
        g_obs.obs_data_set_default_int(settings, "http_port", 8080);
        g_obs.obs_data_set_default_int(settings, "latency_ms", 150);
        g_obs.obs_data_set_default_string(settings, "manual_ip", "");
    }

    bool OnDiscoveredDeviceModified(obs_properties_t*, obs_property_t*, obs_data_t* settings) {
        if (!settings) return false;
        const char* sel = g_obs.obs_data_get_string(settings, "discovered_ip");
        const char* last = g_obs.obs_data_get_string(settings, "_last_applied_dev");
        if (!sel || strcmp(sel, "manual") == 0) return false;

        if (strcmp(sel, "auto") == 0) {
            lumen_desktop::DiscoveredNodeInfo free_node;
            const char* cur_ip = g_obs.obs_data_get_string(settings, "manual_ip");
            if ((!cur_ip || strlen(cur_ip) == 0) && GetUnassignedNodeForContext(nullptr, free_node)) {
                AutoFillSettingsFromNode(settings, free_node);
                g_obs.obs_data_set_string(settings, "_last_applied_dev", "auto");
                return true;
            }
            return false;
        }

        if (!last || strcmp(sel, last) != 0) {
            lumen_desktop::DiscoveredNodeInfo node;
            if (lumen_desktop::FindActiveNodeByKey(sel, node)) {
                AutoFillSettingsFromNode(settings, node);
                g_obs.obs_data_set_string(settings, "_last_applied_dev", sel);
                return true;
            }
        }
        return false;
    }

    bool OnOpenMgrClicked(obs_properties_t*, obs_property_t*, void*) {
        OpenMultiCamManagerWindow();
        return false;
    }

    bool OnQuickAddOthersClicked(obs_properties_t*, obs_property_t*, void* data) {
        auto* ctx = static_cast<LumenSourceContext*>(data);
        auto others = CollectUnassignedOtherNodes(ctx);
        if (!others.empty()) {
            QuickAddNodesToCurrentScene(others, true);
        }
        return true;
    }

    bool OnScanClicked(obs_properties_t*, obs_property_t*, void* data) {
        lumen_desktop::RefreshAndPruneNowSync();
        lumen_desktop::ScanLanAsync();

        auto* ctx = static_cast<LumenSourceContext*>(data);
        if (ctx && ctx->self && g_obs.obs_source_get_settings && ctx->selected_dev == "auto" && ctx->phone_ip.empty()) {
            lumen_desktop::DiscoveredNodeInfo free_node;
            if (GetUnassignedNodeForContext(ctx, free_node)) {
                if (obs_data_t* s = g_obs.obs_source_get_settings(ctx->self)) {
                    std::string key = lumen_desktop::GetNodeIdentityKey(free_node);
                    AutoFillSettingsFromNode(s, free_node);
                    g_obs.obs_data_set_string(s, "discovered_ip", key.c_str());
                    g_obs.obs_data_set_string(s, "_last_applied_dev", key.c_str());
                    lumen_source_update(ctx, s);
                    g_obs.obs_data_release(s);
                }
            }
        }
        return true;
    }

    bool OnOpenHudClicked(obs_properties_t*, obs_property_t*, void* data) {
        auto* ctx = static_cast<LumenSourceContext*>(data);
        std::string ip = ctx ? ctx->phone_ip : "";
        int port = (ctx && ctx->http_port > 0) ? ctx->http_port : 8080;
        if (ip.empty()) {
            lumen_desktop::DiscoveredNodeInfo node;
            if (GetUnassignedNodeForContext(ctx, node)) { ip = node.ip; port = node.http_port; }
        }
        if (!ip.empty() && ip != "0.0.0.0") {
            char url[256] = { 0 };
            snprintf(url, sizeof(url), "http://%s:%d", ip.c_str(), port);
            ShellExecuteA(nullptr, "open", url, nullptr, nullptr, SW_SHOWNORMAL);
        }
        return false;
    }

    obs_properties_t* lumen_source_get_properties(void* data) {
        auto* ctx = static_cast<LumenSourceContext*>(data);
        obs_properties_t* props = g_obs.obs_properties_create();

        g_obs.obs_properties_add_button(props, "open_multicam_mgr_btn",
            "Multi-Cam Checklist (Add Multiple Phones)...", OnOpenMgrClicked);

        auto other_free = CollectUnassignedOtherNodes(ctx);
        if (!other_free.empty()) {
            char quick_label[128] = { 0 };
            snprintf(quick_label, sizeof(quick_label),
                "Add All Other Online Phones (+%zu) & Auto-Tile", other_free.size());
            g_obs.obs_properties_add_button(props, "quick_add_others_btn", quick_label, OnQuickAddOthersClicked);
        }

        obs_property_t* dev_list = g_obs.obs_properties_add_list(
            props, "discovered_ip", "Active Camera (Online Only)", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
        g_obs.obs_property_list_add_string(dev_list, "[Auto] Auto-Assign Next Free Camera", "auto");

        std::string cur_key = ctx ? ctx->selected_dev : "";
        bool cur_present = (cur_key.empty() || cur_key == "auto" || cur_key == "manual");

        for (const auto& node : lumen_desktop::GetActiveNodesSnapshot()) {
            std::string key = lumen_desktop::GetNodeIdentityKey(node);
            std::string label = lumen_desktop::FormatNodeDisplayLabel(node, IsNodeUsedByAnotherContext(ctx, node));
            g_obs.obs_property_list_add_string(dev_list, label.c_str(), key.c_str());
            if (key == cur_key) cur_present = true;
        }

        if (!cur_present && ctx) {
            char offline_label[256] = { 0 };
            snprintf(offline_label, sizeof(offline_label), "[Offline] %s - %s:%d",
                ctx->bound_device_name.empty() ? "Saved Camera" : ctx->bound_device_name.c_str(),
                ctx->phone_ip.empty() ? "0.0.0.0" : ctx->phone_ip.c_str(), ctx->srt_port);
            g_obs.obs_property_list_add_string(dev_list, offline_label, cur_key.c_str());
        }

        g_obs.obs_property_list_add_string(dev_list, "[Manual] Lock Custom IP / Port Settings", "manual");
        if (g_obs.obs_property_set_modified_callback) {
            g_obs.obs_property_set_modified_callback(dev_list, OnDiscoveredDeviceModified);
        }

        g_obs.obs_properties_add_button(props, "scan_btn", "Refresh Active Cameras (Remove Offline)", OnScanClicked);
        g_obs.obs_properties_add_button(props, "open_hud_btn", "Open Web Director's HUD (Browser)", OnOpenHudClicked);

        obs_property_t* mode_list = g_obs.obs_properties_add_list(
            props, "stream_mode", "Connection Mode", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
        g_obs.obs_property_list_add_int(mode_list, "SRT Caller (Recommended: Pull from Phone Listener)", MODE_SRT_CALLER);
        g_obs.obs_property_list_add_int(mode_list, "SRT Listener (Wait for Phone to Push)", MODE_SRT_LISTENER);
        g_obs.obs_property_list_add_int(mode_list, "RTSP Pull (rtsp://IP:Port/live)", MODE_RTSP_PULL);

        g_obs.obs_properties_add_text(props, "manual_ip", "Target IP Address (Auto-filled / Editable)", OBS_TEXT_DEFAULT);
        g_obs.obs_properties_add_int(props, "srt_port", "Stream Port (SRT: 10000 / RTSP: 8554)", 1024, 65535, 1);
        g_obs.obs_properties_add_int(props, "http_port", "Tally & Control HTTP Port", 1024, 65535, 1);
        g_obs.obs_properties_add_int(props, "latency_ms", "SRT Latency (ms)", 15, 500, 5);
        return props;
    }

    void OnToolsMenuClicked(void*) {
        OpenMultiCamManagerWindow();
    }

} // namespace

void AutoFillSettingsFromNode(obs_data_t* settings, const lumen_desktop::DiscoveredNodeInfo& node) {
    if (!settings) return;
    g_obs.obs_data_set_int(settings, "stream_mode", node.mode);
    g_obs.obs_data_set_string(settings, "manual_ip", node.ip.c_str());
    g_obs.obs_data_set_int(settings, "srt_port", (node.mode == MODE_RTSP_PULL) ? node.rtsp_port : node.srt_port);
    g_obs.obs_data_set_int(settings, "http_port", node.http_port);
    g_obs.obs_data_set_int(settings, "latency_ms", node.latency_ms);
    if (!node.device_id.empty()) g_obs.obs_data_set_string(settings, "_bound_device_id", node.device_id.c_str());
    if (!node.device_name.empty()) g_obs.obs_data_set_string(settings, "_bound_device_name", node.device_name.c_str());
}

extern "C" __declspec(dllexport) void obs_module_set_pointer(obs_module_t * module) {
    g_obs_module_pointer = module;
}

extern "C" __declspec(dllexport) uint32_t obs_module_ver(void) {
    if (!g_obs.obs_get_version) LoadObsFunctions();
    return g_obs.obs_get_version ? g_obs.obs_get_version() : ((30U << 24) | (0U << 16) | 0U);
}

extern "C" __declspec(dllexport) const char* obs_module_name(void) {
    return "lumen-node-obs";
}

extern "C" __declspec(dllexport) const char* obs_module_description(void) {
    return "Lumen Node Camera Source for OBS (Low-Latency Multi-Cam SRT & Batch Manager)";
}

extern "C" __declspec(dllexport) bool obs_module_load(void) {
    if (!LoadObsFunctions()) return false;

    lumen_desktop::SetDiscoveryCallbacks(
        [](const char* msg) { if (g_obs.blog) g_obs.blog(LOG_INFO, "[obs-lumen-source] %s", msg); },
        []() { NotifyMultiCamManagerNodesChanged(); });

    InstallLowLatencyFFmpegHook();
    lumen_desktop::StartDiscoveryService();
    lumen_desktop::ScanLanAsync();

    memset(&g_lumen_source_info, 0, sizeof(g_lumen_source_info));
    g_lumen_source_info.id = "lumen_node_source";
    g_lumen_source_info.type = OBS_SOURCE_TYPE_INPUT;
    g_lumen_source_info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CUSTOM_DRAW;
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
    g_lumen_source_info.enum_active_sources = lumen_source_enum_active;
    g_lumen_source_info.enum_all_sources = lumen_source_enum_active;

    g_obs.obs_register_source_s(&g_lumen_source_info, sizeof(g_lumen_source_info));

    if (g_obs.obs_frontend_add_tools_menu_item) {
        g_obs.obs_frontend_add_tools_menu_item("Lumen Node - Multi-Cam Manager...", OnToolsMenuClicked, nullptr);
    }
    return true;
}

extern "C" __declspec(dllexport) void obs_module_unload(void) {
    CloseMultiCamManagerWindow();
    lumen_desktop::StopDiscoveryService();
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) g_dll_hmodule = hModule;
    return TRUE;
}