#pragma warning(disable : 4996)

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "lumen_lan_discovery.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>

#pragma comment(lib, "ws2_32.lib")

namespace lumen_desktop {

namespace {

constexpr uint64_t kProbeIntervalMs = 3000ULL;
constexpr uint64_t kOfflineExpireMs = 6000ULL;

std::mutex g_cb_mutex;
std::function<void(const char*)> g_log_cb;
std::function<void()> g_on_changed_cb;

std::mutex g_nodes_mutex;
std::vector<DiscoveredNodeInfo> g_nodes;

std::atomic<bool> g_running{ false };
std::atomic<bool> g_scanning{ false };
std::thread g_beacon_thread;

void EmitLog(const char* msg) {
    std::function<void(const char*)> cb;
    {
        std::lock_guard<std::mutex> lk(g_cb_mutex);
        cb = g_log_cb;
    }
    if (cb && msg) cb(msg);
}

void NotifyChanged() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lk(g_cb_mutex);
        cb = g_on_changed_cb;
    }
    if (cb) cb();
}

void EnsureWsaInit() {
    static std::once_flag once;
    std::call_once(once, []() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    });
}

bool ProbeNodeHttp(const std::string& ip, int http_port, DiscoveredNodeInfo& out_info) {
    EnsureWsaInit();
    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) return false;

    u_long non_blocking = 1;
    ioctlsocket(sock, FIONBIO, &non_blocking);

    int safe_port = (http_port > 0 && http_port <= 65535) ? http_port : 8080;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(safe_port));
    inet_pton(AF_INET, ip.c_str(), &addr.sin_addr);
    connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));

    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(sock, &wfds);
    timeval tv{ 0, 150000 };

    bool found = false;
    if (select(0, nullptr, &wfds, nullptr, &tv) > 0) {
        int so_err = 0;
        int so_len = sizeof(so_err);
        if (getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &so_len) == 0 && so_err == 0) {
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
                out_info.http_port = safe_port;
                out_info.device_id = ExtractJsonString(resp.c_str(), "device_id");
                out_info.device_name = ExtractJsonString(resp.c_str(), "device_name");
                out_info.platform = ExtractJsonString(resp.c_str(), "platform");
                out_info.is_live = ExtractJsonBool(resp.c_str(), "is_live", false);
                out_info.last_seen_ms = GetTickCount64();
                found = true;
            }
        }
    }
    closesocket(sock);
    return found;
}

bool UpsertNode(const DiscoveredNodeInfo& info) {
    if (info.ip.empty() || info.ip == "0.0.0.0" || info.ip.find("127.") == 0) return false;
    uint64_t now_ms = GetTickCount64();
    bool changed = false;

    {
        std::lock_guard<std::mutex> lk(g_nodes_mutex);
        for (auto& existing : g_nodes) {
            bool same_uuid = (!info.device_id.empty() && !existing.device_id.empty() && existing.device_id == info.device_id);
            if (same_uuid || existing.ip == info.ip) {
                if (existing.ip != info.ip ||
                    existing.device_name != info.device_name ||
                    existing.platform != info.platform ||
                    existing.srt_port != info.srt_port ||
                    existing.is_live != info.is_live) {
                    changed = true;
                }
                existing.ip = info.ip;
                if (!info.device_id.empty()) existing.device_id = info.device_id;
                if (!info.device_name.empty()) existing.device_name = info.device_name;
                if (!info.platform.empty()) existing.platform = info.platform;
                if (info.srt_port > 0) existing.srt_port = info.srt_port;
                if (info.rtsp_port > 0) existing.rtsp_port = info.rtsp_port;
                if (info.http_port > 0) existing.http_port = info.http_port;
                if (info.latency_ms >= 20) existing.latency_ms = info.latency_ms;
                existing.mode = info.mode;
                existing.is_live = info.is_live;
                existing.last_seen_ms = now_ms;
                return changed;
            }
        }

        DiscoveredNodeInfo copy = info;
        copy.last_seen_ms = now_ms;
        g_nodes.push_back(copy);
        changed = true;

        char log_buf[384];
        snprintf(log_buf, sizeof(log_buf), "Discovered active node: %s (key=%s)",
            FormatNodeDisplayLabel(copy).c_str(), GetNodeIdentityKey(copy).c_str());
        EmitLog(log_buf);
    }
    return changed;
}

void PruneNodesInternal(bool force_immediate_probe) {
    uint64_t now_ms = GetTickCount64();
    struct ProbeItem {
        std::string ip;
        int http_port;
    };
    std::vector<ProbeItem> to_probe;

    {
        std::lock_guard<std::mutex> lk(g_nodes_mutex);
        for (const auto& n : g_nodes) {
            bool stale = (now_ms > n.last_seen_ms) && ((now_ms - n.last_seen_ms) >= kProbeIntervalMs);
            if (force_immediate_probe || stale) {
                to_probe.push_back({ n.ip, n.http_port });
            }
        }
    }

    std::atomic<bool> changed{ false };
    std::mutex dead_mutex;
    std::vector<std::string> dead_ips;

    if (!to_probe.empty()) {
        std::vector<std::thread> workers;
        for (const auto& item : to_probe) {
            workers.emplace_back([item, force_immediate_probe, &changed, &dead_mutex, &dead_ips]() {
                DiscoveredNodeInfo refreshed;
                if (ProbeNodeHttp(item.ip, item.http_port, refreshed)) {
                    if (UpsertNode(refreshed)) changed.store(true);
                }
                else if (force_immediate_probe) {
                    std::lock_guard<std::mutex> lk(dead_mutex);
                    dead_ips.push_back(item.ip);
                }
            });
        }
        for (auto& w : workers) {
            if (w.joinable()) w.join();
        }
    }

    now_ms = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(g_nodes_mutex);
        size_t before = g_nodes.size();
        g_nodes.erase(
            std::remove_if(g_nodes.begin(), g_nodes.end(), [&](const DiscoveredNodeInfo& node) {
                bool dead_now = force_immediate_probe &&
                    (std::find(dead_ips.begin(), dead_ips.end(), node.ip) != dead_ips.end());
                bool expired = (now_ms > node.last_seen_ms) && ((now_ms - node.last_seen_ms) > kOfflineExpireMs);
                if (dead_now || expired) {
                    char log_buf[256];
                    snprintf(log_buf, sizeof(log_buf), "Pruned inactive/closed node: %s (%s)",
                        FormatNodeShortName(node).c_str(), node.ip.c_str());
                    EmitLog(log_buf);
                    return true;
                }
                return false;
            }),
            g_nodes.end());
        if (g_nodes.size() != before) changed.store(true);
    }

    if (changed.load()) {
        NotifyChanged();
    }
}

} // namespace

int ExtractJsonInt(const char* json, const char* key, int default_val) {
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

bool ExtractJsonBool(const char* json, const char* key, bool default_val) {
    if (!json || !key) return default_val;
    std::string pattern = std::string("\"") + key + "\"";
    const char* pos = strstr(json, pattern.c_str());
    if (!pos) return default_val;
    pos += pattern.size();
    while (*pos == ' ' || *pos == '\t') ++pos;
    if (*pos != ':') return default_val;
    ++pos;
    while (*pos == ' ' || *pos == '\t') ++pos;
    if (_strnicmp(pos, "true", 4) == 0 || *pos == '1') return true;
    if (_strnicmp(pos, "false", 5) == 0 || *pos == '0') return false;
    return default_val;
}

std::string ExtractJsonString(const char* json, const char* key) {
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
        if (*pos == '\\' && *(pos + 1) != '\0') ++pos;
        out.push_back(*pos++);
    }
    return out;
}

std::string GetNodeIdentityKey(const DiscoveredNodeInfo& node) {
    return !node.device_id.empty() ? ("uuid:" + node.device_id) : ("ip:" + node.ip);
}

std::string FormatNodeShortName(const DiscoveredNodeInfo& node) {
    if (!node.device_name.empty()) return node.device_name;
    if (!node.platform.empty()) return node.platform + " Camera";
    return node.ip;
}

std::string FormatNodeDisplayLabel(const DiscoveredNodeInfo& node, bool in_use_by_other) {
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

    const char* live_tag = node.is_live ? "[LIVE]" : "[Standby]";
    const char* use_tag = in_use_by_other ? " [In Use]" : "";
    char label[320] = { 0 };
    if (!node.device_id.empty()) {
        std::string short_id = (node.device_id.size() > 6)
            ? node.device_id.substr(node.device_id.size() - 6)
            : node.device_id;
        snprintf(label, sizeof(label), "%s %s - %s:%d (#%s)%s",
            live_tag, prefix.c_str(), node.ip.c_str(), node.srt_port, short_id.c_str(), use_tag);
    }
    else {
        snprintf(label, sizeof(label), "%s %s - %s:%d%s",
            live_tag, prefix.c_str(), node.ip.c_str(), node.srt_port, use_tag);
    }
    return std::string(label);
}

void SetDiscoveryCallbacks(std::function<void(const char*)> log_cb,
                           std::function<void()> on_changed_cb) {
    std::lock_guard<std::mutex> lk(g_cb_mutex);
    g_log_cb = std::move(log_cb);
    g_on_changed_cb = std::move(on_changed_cb);
}

void StartDiscoveryService() {
    if (g_running.exchange(true)) return;
    EnsureWsaInit();

    g_beacon_thread = std::thread([]() {
        SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock == INVALID_SOCKET) {
            g_running.store(false);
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
            g_running.store(false);
            return;
        }

        ip_mreq mreq{};
        inet_pton(AF_INET, "239.255.19.80", &mreq.imr_multiaddr);
        mreq.imr_interface.s_addr = INADDR_ANY;
        setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&mreq), sizeof(mreq));

        char buf[1024];
        uint64_t last_prune_ms = GetTickCount64();

        while (g_running.load()) {
            sockaddr_in sender{};
            int sender_len = sizeof(sender);
            int n = recvfrom(sock, buf, sizeof(buf) - 1, 0,
                reinterpret_cast<sockaddr*>(&sender), &sender_len);
            if (n > 0) {
                buf[n] = '\0';
                if (strstr(buf, "LUMEN_NODE_V1") != nullptr) {
                    char ip_str[INET_ADDRSTRLEN] = { 0 };
                    inet_ntop(AF_INET, &sender.sin_addr, ip_str, sizeof(ip_str));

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
                    info.is_live = true;
                    if (UpsertNode(info)) {
                        NotifyChanged();
                    }
                }
            }

            uint64_t now_ms = GetTickCount64();
            if (now_ms - last_prune_ms >= 2500ULL) {
                last_prune_ms = now_ms;
                PruneNodesInternal(false);
            }
        }
        closesocket(sock);
    });
}

void StopDiscoveryService() {
    g_running.store(false);
    if (g_beacon_thread.joinable()) {
        g_beacon_thread.join();
    }
}

void ScanLanAsync() {
    if (g_scanning.exchange(true)) return;
    EnsureWsaInit();

    std::thread([]() {
        std::vector<std::string> prefixes;
        char hostname[256] = { 0 };
        if (gethostname(hostname, sizeof(hostname)) == 0) {
            addrinfo hints{}, * res = nullptr;
            hints.ai_family = AF_INET;
            if (getaddrinfo(hostname, nullptr, &hints, &res) == 0) {
                for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
                    auto* ipv4 = reinterpret_cast<sockaddr_in*>(p->ai_addr);
                    char ip_str[INET_ADDRSTRLEN] = { 0 };
                    inet_ntop(AF_INET, &ipv4->sin_addr, ip_str, sizeof(ip_str));
                    std::string s(ip_str);
                    if (s.find("127.") != 0 && s.find("169.254.") != 0) {
                        size_t dot = s.rfind('.');
                        if (dot != std::string::npos) {
                            std::string pfx = s.substr(0, dot + 1);
                            if (std::find(prefixes.begin(), prefixes.end(), pfx) == prefixes.end()) {
                                prefixes.push_back(pfx);
                            }
                        }
                    }
                }
                freeaddrinfo(res);
            }
        }

        std::atomic<bool> changed{ false };
        for (const auto& prefix : prefixes) {
            for (int batch = 0; batch < 4; ++batch) {
                std::vector<std::thread> workers;
                for (int i = batch * 64 + 1; i <= (batch + 1) * 64 && i < 255; ++i) {
                    std::string target_ip = prefix + std::to_string(i);
                    workers.emplace_back([target_ip, &changed]() {
                        DiscoveredNodeInfo info;
                        if (ProbeNodeHttp(target_ip, 8080, info)) {
                            if (UpsertNode(info)) changed.store(true);
                        }
                    });
                }
                for (auto& t : workers) {
                    if (t.joinable()) t.join();
                }
            }
        }

        if (changed.load()) NotifyChanged();
        g_scanning.store(false);
    }).detach();
}

void RefreshAndPruneNowSync() {
    PruneNodesInternal(true);
}

std::vector<DiscoveredNodeInfo> GetActiveNodesSnapshot() {
    std::vector<DiscoveredNodeInfo> copy;
    {
        std::lock_guard<std::mutex> lk(g_nodes_mutex);
        copy = g_nodes;
    }
    std::stable_sort(copy.begin(), copy.end(), [](const DiscoveredNodeInfo& a, const DiscoveredNodeInfo& b) {
        return a.is_live && !b.is_live;
    });
    return copy;
}

bool FindActiveNodeByKey(const std::string& key, DiscoveredNodeInfo& out_info) {
    if (key.empty() || key == "auto" || key == "manual") return false;
    std::lock_guard<std::mutex> lk(g_nodes_mutex);

    if (key.rfind("uuid:", 0) == 0) {
        std::string target_id = key.substr(5);
        for (const auto& node : g_nodes) {
            if (!node.device_id.empty() && node.device_id == target_id) {
                out_info = node;
                return true;
            }
        }
        return false;
    }
    if (key.rfind("ip:", 0) == 0) {
        std::string target_ip = key.substr(3);
        for (const auto& node : g_nodes) {
            if (node.ip == target_ip) {
                out_info = node;
                return true;
            }
        }
        return false;
    }
    for (const auto& node : g_nodes) {
        if ((!node.device_id.empty() && node.device_id == key) || node.ip == key) {
            out_info = node;
            return true;
        }
    }
    return false;
}

void SendTallyToPhoneAsync(const std::string& ip, int http_port, const std::string& tally_mode) {
    if (ip.empty() || ip == "0.0.0.0") return;
    int port = (http_port > 0 && http_port <= 65535) ? http_port : 8080;
    std::thread([ip, port, tally_mode]() {
        EnsureWsaInit();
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

} // namespace lumen_desktop