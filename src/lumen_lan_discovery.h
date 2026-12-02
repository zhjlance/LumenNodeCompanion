#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <stdint.h>
#include <functional>
#include <string>
#include <vector>

namespace lumen_desktop {

struct DiscoveredNodeInfo {
    std::string ip;
    std::string device_id;
    std::string device_name;
    std::string platform;
    int mode = 1; // 1 = SRT Caller
    int srt_port = 10000;
    int rtsp_port = 8554;
    int http_port = 8080;
    int latency_ms = 150;
    bool is_live = false;
    uint64_t last_seen_ms = 0;
};

int ExtractJsonInt(const char* json, const char* key, int default_val);
bool ExtractJsonBool(const char* json, const char* key, bool default_val);
std::string ExtractJsonString(const char* json, const char* key);

std::string GetNodeIdentityKey(const DiscoveredNodeInfo& node);
std::string FormatNodeShortName(const DiscoveredNodeInfo& node);
std::string FormatNodeDisplayLabel(const DiscoveredNodeInfo& node, bool in_use_by_other = false);

void SetDiscoveryCallbacks(std::function<void(const char*)> log_cb,
                           std::function<void()> on_changed_cb);

void StartDiscoveryService();
void StopDiscoveryService();
void ScanLanAsync();

// 立即并发探活当前已发现列表，立刻清除已关闭软件/离线手机（用于 Refresh 按钮）
void RefreshAndPruneNowSync();

// 返回按 LIVE 优先排序后的当前在线活跃设备快照
std::vector<DiscoveredNodeInfo> GetActiveNodesSnapshot();
bool FindActiveNodeByKey(const std::string& key, DiscoveredNodeInfo& out_info);

void SendTallyToPhoneAsync(const std::string& ip, int http_port, const std::string& tally_mode);

} // namespace lumen_desktop