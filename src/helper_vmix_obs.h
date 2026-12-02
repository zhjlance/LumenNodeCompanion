#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <windows.h>
#include <atomic>
#include <functional>
#include <string>
#include <vector>

#include "lumen_lan_discovery.h"

namespace lumen_helper {

    std::wstring Utf8ToWide(const std::string& str);
    bool InstallObsPlugin(std::wstring& out_error);

    bool AutoFillVmixInputSelectForTarget(
        HWND helper_main_wnd,
        UINT dpi,
        const std::string& ip,
        int srt_port,
        int latency_ms,
        bool force_open_and_switch_tab,
        bool auto_click_ok,
        HWND& last_auto_filled_dialog,
        std::wstring& out_status);

    int BatchAddNodesToVmix(
        HWND helper_main_wnd,
        UINT dpi,
        const std::vector<lumen_desktop::DiscoveredNodeInfo>& targets,
        std::wstring& out_status);

    int BatchReviewFillNodesInVmix(
        HWND helper_main_wnd,
        UINT dpi,
        const std::vector<lumen_desktop::DiscoveredNodeInfo>& targets,
        const std::atomic<bool>& cancel_flag,
        HWND& last_auto_filled_dialog,
        std::function<void(const std::wstring&)> on_progress,
        std::wstring& out_status);

    void StartVmixTallyBridge(std::function<void(std::string& ip, int& http_port)> get_active_target);
    void StopVmixTallyBridge();

} // namespace lumen_helper