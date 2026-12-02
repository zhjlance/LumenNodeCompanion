#pragma warning(disable : 4996)

#include "obs_abi.h"

#include <dwmapi.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <thread>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "dwmapi.lib")

namespace {

#define IDC_MGR_LIST_CAMS   2101
#define IDC_MGR_CHK_TILE    2102
#define IDC_MGR_BTN_REFRESH 2103
#define IDC_MGR_BTN_SELALL  2104
#define IDC_MGR_BTN_ADD     2105
#define IDT_MGR_REFRESH     2201
#define WM_MGR_SYNC_RESULT  (WM_APP + 10)
#define WM_MGR_SCENE_SYNCED (WM_APP + 11)

    struct ManagerRow {
        lumen_desktop::DiscoveredNodeInfo node;
        std::string key;
        bool checked = false;
        bool in_scene = false;
    };

    struct BatchAddRequest {
        std::vector<lumen_desktop::DiscoveredNodeInfo> nodes;
        bool auto_tile = true;
        bool skip_if_in_scene = false;
    };

    std::mutex g_mgr_mutex;
    HWND g_mgr_hwnd = nullptr;
    std::thread g_mgr_thread;

    std::mutex g_scene_keys_mutex;
    std::vector<std::string> g_current_scene_keys;

    std::vector<ManagerRow> g_rows;
    bool g_auto_tile = true;
    UINT g_dpi = 96;
    HWND g_hList = nullptr, g_hChkTile = nullptr, g_hBtnRefresh = nullptr;
    HWND g_hBtnSelAll = nullptr, g_hBtnAdd = nullptr, g_hTitle = nullptr, g_hHint = nullptr, g_hStatus = nullptr;
    HFONT g_fontNormal = nullptr, g_fontBold = nullptr, g_fontSmall = nullptr;
    HBRUSH g_brBg = nullptr, g_brList = nullptr;
    WNDPROC g_origListProc = nullptr;

    int S(int px) { return MulDiv(px, static_cast<int>(g_dpi), 96); }

    std::wstring ToWide(const std::string& str) {
        if (str.empty()) return L"";
        int len = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, nullptr, 0);
        std::wstring out(len > 0 ? len - 1 : 0, L'\0');
        if (len > 1) MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, &out[0], len);
        return out;
    }

    bool IsNodeInSceneKeys(const lumen_desktop::DiscoveredNodeInfo& n, const std::vector<std::string>& scene_keys) {
        std::string k = lumen_desktop::GetNodeIdentityKey(n);
        std::string ipk = "ip:" + n.ip;
        for (const auto& sk : scene_keys) {
            if (sk == k || sk == ipk || sk == n.ip || (!n.device_id.empty() && sk == n.device_id)) {
                return true;
            }
        }
        return false;
    }

    void DrawCheckBoxGlyph(HDC hdc, const RECT& rcBox, bool checked) {
        HBRUSH br = CreateSolidBrush(checked ? RGB(37, 99, 235) : RGB(18, 20, 26));
        HPEN pen = CreatePen(PS_SOLID, 1, checked ? RGB(96, 165, 250) : RGB(100, 116, 139));
        HGDIOBJ oB = SelectObject(hdc, br), oP = SelectObject(hdc, pen);
        RoundRect(hdc, rcBox.left, rcBox.top, rcBox.right, rcBox.bottom, S(4), S(4));
        SelectObject(hdc, oB); SelectObject(hdc, oP);
        DeleteObject(br); DeleteObject(pen);

        if (checked) {
            HPEN ck = CreatePen(PS_SOLID, std::max(2, S(2)), RGB(255, 255, 255));
            HGDIOBJ oC = SelectObject(hdc, ck);
            MoveToEx(hdc, rcBox.left + S(4), rcBox.top + S(9), nullptr);
            LineTo(hdc, rcBox.left + S(8), rcBox.bottom - S(4));
            LineTo(hdc, rcBox.right - S(3), rcBox.top + S(4));
            SelectObject(hdc, oC);
            DeleteObject(ck);
        }
    }

    void DrawPillBadge(HDC hdc, const RECT& rc, COLORREF bg, COLORREF border, COLORREF textCol, const wchar_t* text) {
        HBRUSH br = CreateSolidBrush(bg);
        HPEN pen = CreatePen(PS_SOLID, 1, border);
        HGDIOBJ oB = SelectObject(hdc, br), oP = SelectObject(hdc, pen);
        RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, S(4), S(4));
        SelectObject(hdc, oB); SelectObject(hdc, oP);
        DeleteObject(br); DeleteObject(pen);
        HGDIOBJ oF = SelectObject(hdc, g_fontSmall);
        SetTextColor(hdc, textCol);
        DrawTextW(hdc, text, -1, const_cast<RECT*>(&rc), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(hdc, oF);
    }

    bool EnumSceneKeysProc(obs_scene_t*, obs_sceneitem_t* item, void* param) {
        auto* keys = static_cast<std::vector<std::string>*>(param);
        if (!item || !g_obs.obs_sceneitem_get_source || !g_obs.obs_source_get_id || !g_obs.obs_source_get_settings) return true;
        obs_source_t* src = g_obs.obs_sceneitem_get_source(item);
        if (!src) return true;
        const char* id = g_obs.obs_source_get_id(src);
        if (id && strcmp(id, "lumen_node_source") == 0) {
            if (obs_data_t* s = g_obs.obs_source_get_settings(src)) {
                const char* dk = g_obs.obs_data_get_string(s, "discovered_ip");
                const char* ip = g_obs.obs_data_get_string(s, "manual_ip");
                const char* bid = g_obs.obs_data_get_string(s, "_bound_device_id");
                if (dk && strlen(dk) > 0) keys->push_back(dk);
                if (bid && strlen(bid) > 0) keys->push_back(std::string("uuid:") + bid);
                if (ip && strlen(ip) > 0) keys->push_back(std::string("ip:") + ip);
                g_obs.obs_data_release(s);
            }
        }
        return true;
    }

    void OnObsSnapshotSceneTask(void*) {
        std::vector<std::string> keys;
        if (g_obs.obs_frontend_get_current_scene && g_obs.obs_scene_from_source && g_obs.obs_scene_enum_items) {
            if (obs_source_t* scene_src = g_obs.obs_frontend_get_current_scene()) {
                if (obs_scene_t* scene = g_obs.obs_scene_from_source(scene_src)) {
                    g_obs.obs_scene_enum_items(scene, EnumSceneKeysProc, &keys);
                }
                g_obs.obs_source_release(scene_src);
            }
        }
        {
            std::lock_guard<std::mutex> lk(g_scene_keys_mutex);
            g_current_scene_keys = std::move(keys);
        }
        std::lock_guard<std::mutex> lk(g_mgr_mutex);
        if (g_mgr_hwnd && IsWindow(g_mgr_hwnd)) PostMessageW(g_mgr_hwnd, WM_MGR_SCENE_SYNCED, 0, 0);
    }

    bool EnumAllLumenItemsProc(obs_scene_t*, obs_sceneitem_t* item, void* param) {
        auto* items = static_cast<std::vector<obs_sceneitem_t*>*>(param);
        if (!item || !g_obs.obs_sceneitem_get_source || !g_obs.obs_source_get_id) return true;
        obs_source_t* src = g_obs.obs_sceneitem_get_source(item);
        if (src) {
            const char* id = g_obs.obs_source_get_id(src);
            if (id && strcmp(id, "lumen_node_source") == 0) items->push_back(item);
        }
        return true;
    }

    std::string AllocateUniqueSourceName(const lumen_desktop::DiscoveredNodeInfo& node) {
        std::string base = "Lumen - " + lumen_desktop::FormatNodeShortName(node);
        if (!g_obs.obs_get_source_by_name) return base;
        if (obs_source_t* ex = g_obs.obs_get_source_by_name(base.c_str())) {
            g_obs.obs_source_release(ex);
        }
        else {
            return base;
        }
        for (int i = 2; i <= 32; ++i) {
            std::string cand = base + " (" + std::to_string(i) + ")";
            if (obs_source_t* ex = g_obs.obs_get_source_by_name(cand.c_str())) {
                g_obs.obs_source_release(ex);
            }
            else {
                return cand;
            }
        }
        return base + " (" + node.ip + ")";
    }

    void OnObsBatchAddTask(void* param) {
        std::unique_ptr<BatchAddRequest> req(static_cast<BatchAddRequest*>(param));
        if (!req || req->nodes.empty()) return;

        int added_count = 0;
        if (g_obs.obs_frontend_get_current_scene && g_obs.obs_scene_from_source &&
            g_obs.obs_source_create && g_obs.obs_scene_add) {
            if (obs_source_t* scene_src = g_obs.obs_frontend_get_current_scene()) {
                if (obs_scene_t* scene = g_obs.obs_scene_from_source(scene_src)) {
                    std::vector<std::string> existing_keys;
                    if (req->skip_if_in_scene && g_obs.obs_scene_enum_items) {
                        g_obs.obs_scene_enum_items(scene, EnumSceneKeysProc, &existing_keys);
                    }

                    for (const auto& node : req->nodes) {
                        if (req->skip_if_in_scene && IsNodeInSceneKeys(node, existing_keys)) {
                            continue;
                        }

                        std::string src_name = AllocateUniqueSourceName(node);
                        std::string key = lumen_desktop::GetNodeIdentityKey(node);

                        obs_data_t* settings = g_obs.obs_data_create();
                        g_obs.obs_data_set_string(settings, "discovered_ip", key.c_str());
                        g_obs.obs_data_set_string(settings, "_last_applied_dev", key.c_str());
                        AutoFillSettingsFromNode(settings, node);

                        obs_source_t* src = g_obs.obs_source_create("lumen_node_source", src_name.c_str(), settings, nullptr);
                        g_obs.obs_data_release(settings);
                        if (src) {
                            if (g_obs.obs_scene_add(scene, src)) {
                                added_count++;
                                existing_keys.push_back(key);
                                existing_keys.push_back("ip:" + node.ip);
                            }
                            g_obs.obs_source_release(src);
                        }
                    }

                    if (req->auto_tile && added_count > 0 && g_obs.obs_scene_enum_items &&
                        g_obs.obs_sceneitem_set_pos && g_obs.obs_sceneitem_set_bounds_type && g_obs.obs_sceneitem_set_bounds) {
                        std::vector<obs_sceneitem_t*> items;
                        g_obs.obs_scene_enum_items(scene, EnumAllLumenItemsProc, &items);
                        size_t n = items.size();
                        if (n > 0) {
                            uint32_t cw = g_obs.obs_source_get_width(scene_src);
                            uint32_t ch = g_obs.obs_source_get_height(scene_src);
                            if (cw == 0 || ch == 0) { cw = 1920; ch = 1080; }

                            int cols = (n == 1) ? 1 : (n <= 4 ? 2 : static_cast<int>(std::ceil(std::sqrt(static_cast<double>(n)))));
                            int rows = static_cast<int>((n + static_cast<size_t>(cols) - 1) / static_cast<size_t>(cols));
                            float cell_w = static_cast<float>(cw) / static_cast<float>(cols);
                            float cell_h = static_cast<float>(ch) / static_cast<float>(rows);

                            for (size_t i = 0; i < n; ++i) {
                                obs_vec2 pos{ (static_cast<int>(i) % cols) * cell_w, (static_cast<int>(i) / cols) * cell_h };
                                obs_vec2 bounds{ cell_w, cell_h };
                                if (g_obs.obs_sceneitem_set_alignment) {
                                    g_obs.obs_sceneitem_set_alignment(items[i], OBS_ALIGN_TOP_ABI | OBS_ALIGN_LEFT_ABI);
                                }
                                g_obs.obs_sceneitem_set_bounds_type(items[i], OBS_BOUNDS_SCALE_INNER_ABI);
                                if (g_obs.obs_sceneitem_set_bounds_alignment) {
                                    g_obs.obs_sceneitem_set_bounds_alignment(items[i], OBS_ALIGN_CENTER_ABI);
                                }
                                g_obs.obs_sceneitem_set_bounds(items[i], &bounds);
                                g_obs.obs_sceneitem_set_pos(items[i], &pos);
                            }
                        }
                    }
                }
                g_obs.obs_source_release(scene_src);
            }
        }

        OnObsSnapshotSceneTask(nullptr);
        std::lock_guard<std::mutex> lk(g_mgr_mutex);
        if (g_mgr_hwnd && IsWindow(g_mgr_hwnd)) {
            PostMessageW(g_mgr_hwnd, WM_MGR_SYNC_RESULT, static_cast<WPARAM>(added_count), 0);
        }
    }

    void RequestSceneSnapshot() {
        if (g_obs.obs_queue_task) g_obs.obs_queue_task(OBS_TASK_UI_ABI, OnObsSnapshotSceneTask, nullptr, false);
    }

    void UpdateStatusText() {
        if (!g_hStatus || !IsWindow(g_hStatus)) return;
        int checked = 0;
        for (const auto& r : g_rows) if (r.checked) checked++;
        wchar_t buf[256] = { 0 };
        if (g_rows.empty()) {
            swprintf(buf, 255, L"No active Lumen Node phones found. Open Lumen Node on your phone(s).");
        }
        else {
            swprintf(buf, 255, L"%zu active camera(s) online | %d checked to add to current OBS scene.", g_rows.size(), checked);
        }
        SetWindowTextW(g_hStatus, buf);
    }

    void RefreshListBox(bool preserve_checks) {
        if (!g_hList || !IsWindow(g_hList)) return;

        auto nodes = lumen_desktop::GetActiveNodesSnapshot();
        std::vector<std::string> scene_keys;
        {
            std::lock_guard<std::mutex> lk(g_scene_keys_mutex);
            scene_keys = g_current_scene_keys;
        }

        auto prev = g_rows;
        g_rows.clear();
        for (const auto& n : nodes) {
            ManagerRow row;
            row.node = n;
            row.key = lumen_desktop::GetNodeIdentityKey(n);
            row.in_scene = IsNodeInSceneKeys(n, scene_keys);

            bool matched = false;
            if (preserve_checks) {
                for (const auto& pr : prev) {
                    if (pr.key == row.key || pr.node.ip == row.node.ip) {
                        row.checked = (!pr.in_scene && row.in_scene) ? false : pr.checked;
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched) row.checked = !row.in_scene;
            g_rows.push_back(std::move(row));
        }

        SendMessageW(g_hList, WM_SETREDRAW, FALSE, 0);
        SendMessageW(g_hList, LB_RESETCONTENT, 0, 0);
        if (g_rows.empty()) {
            SendMessageW(g_hList, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"No active Lumen Node cameras found on LAN (scanning...)"));
        }
        else {
            for (const auto& r : g_rows) {
                std::wstring lbl = ToWide(lumen_desktop::FormatNodeDisplayLabel(r.node, false));
                SendMessageW(g_hList, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(lbl.c_str()));
            }
        }
        SendMessageW(g_hList, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(g_hList, nullptr, TRUE);
        UpdateStatusText();
    }

    LRESULT CALLBACK ListSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) {
            LRESULT hit = SendMessageW(hwnd, LB_ITEMFROMPOINT, 0, lParam);
            int idx = LOWORD(hit);
            if (HIWORD(hit) == 0 && idx >= 0 && idx < static_cast<int>(g_rows.size())) {
                g_rows[idx].checked = !g_rows[idx].checked;
                SendMessageW(hwnd, LB_SETCURSEL, static_cast<WPARAM>(idx), 0);
                InvalidateRect(hwnd, nullptr, FALSE);
                UpdateStatusText();
                return 0;
            }
        }
        else if (msg == WM_KEYDOWN && wParam == VK_SPACE) {
            int idx = static_cast<int>(SendMessageW(hwnd, LB_GETCURSEL, 0, 0));
            if (idx >= 0 && idx < static_cast<int>(g_rows.size())) {
                g_rows[idx].checked = !g_rows[idx].checked;
                InvalidateRect(hwnd, nullptr, FALSE);
                UpdateStatusText();
                return 0;
            }
        }
        return CallWindowProcW(g_origListProc, hwnd, msg, wParam, lParam);
    }

    void LayoutManager(int w, int h) {
        if (!g_hList) return;
        int pad = S(18), cw = std::max(S(240), w - pad * 2);
        MoveWindow(g_hTitle, pad, S(14), cw, S(22), TRUE);
        MoveWindow(g_hHint, pad, S(38), cw, S(20), TRUE);

        int status_h = S(26), btn_h = S(38), chk_h = S(24), list_top = S(66);
        int status_y = h - S(14) - status_h;
        int btn_y = status_y - S(12) - btn_h;
        int chk_y = btn_y - S(12) - chk_h;
        int list_h = std::max(S(110), chk_y - S(10) - list_top);

        MoveWindow(g_hList, pad, list_top, cw, list_h, TRUE);
        MoveWindow(g_hChkTile, pad, chk_y, cw, chk_h, TRUE);

        int gap = S(10), w_ref = S(110), w_sel = S(130);
        int w_add = std::max(S(160), cw - w_ref - w_sel - gap * 2);
        MoveWindow(g_hBtnRefresh, pad, btn_y, w_ref, btn_h, TRUE);
        MoveWindow(g_hBtnSelAll, pad + w_ref + gap, btn_y, w_sel, btn_h, TRUE);
        MoveWindow(g_hBtnAdd, pad + w_ref + w_sel + gap * 2, btn_y, w_add, btn_h, TRUE);
        MoveWindow(g_hStatus, pad, status_y, cw, status_h, TRUE);
    }

    LRESULT CALLBACK ManagerWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
        case WM_CREATE: {
            g_brBg = CreateSolidBrush(RGB(18, 20, 24));
            g_brList = CreateSolidBrush(RGB(22, 25, 32));
            g_fontNormal = CreateFontW(-S(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            g_fontBold = CreateFontW(-S(13), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            g_fontSmall = CreateFontW(-S(11), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

            g_hTitle = CreateWindowW(L"STATIC", L"Lumen Node - Active Online Cameras", WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 0, 0, 10, 10, hwnd, nullptr, g_dll_hmodule, nullptr);
            g_hHint = CreateWindowW(L"STATIC", L"Check phones to batch-add to current OBS scene (closed apps disappear automatically):", WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 0, 0, 10, 10, hwnd, nullptr, g_dll_hmodule, nullptr);

            g_hList = CreateWindowExW(0, L"LISTBOX", L"",
                WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_BORDER | WS_TABSTOP | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_MGR_LIST_CAMS)), g_dll_hmodule, nullptr);
            SendMessageW(g_hList, LB_SETITEMHEIGHT, 0, static_cast<LPARAM>(S(36)));
            g_origListProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g_hList, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(ListSubclassProc)));

            g_hChkTile = CreateWindowW(L"BUTTON", L"Auto-tile all Lumen cameras in a clean grid (prevent overlapping)", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP, 0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_MGR_CHK_TILE)), g_dll_hmodule, nullptr);
            g_hBtnRefresh = CreateWindowW(L"BUTTON", L"Refresh", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP, 0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_MGR_BTN_REFRESH)), g_dll_hmodule, nullptr);
            g_hBtnSelAll = CreateWindowW(L"BUTTON", L"Select All New", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP, 0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_MGR_BTN_SELALL)), g_dll_hmodule, nullptr);
            g_hBtnAdd = CreateWindowW(L"BUTTON", L"Add Selected to OBS Scene", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP, 0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_MGR_BTN_ADD)), g_dll_hmodule, nullptr);
            g_hStatus = CreateWindowW(L"STATIC", L"Scanning LAN...", WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 0, 0, 10, 10, hwnd, nullptr, g_dll_hmodule, nullptr);

            SendMessageW(g_hTitle, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);
            SendMessageW(g_hHint, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontSmall), TRUE);
            SendMessageW(g_hList, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontNormal), TRUE);
            SendMessageW(g_hChkTile, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontNormal), TRUE);
            SendMessageW(g_hBtnRefresh, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);
            SendMessageW(g_hBtnSelAll, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);
            SendMessageW(g_hBtnAdd, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);
            SendMessageW(g_hStatus, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontNormal), TRUE);

            RequestSceneSnapshot();
            lumen_desktop::ScanLanAsync();
            RefreshListBox(false);
            SetTimer(hwnd, IDT_MGR_REFRESH, 1500, nullptr);
            return 0;
        }

        case WM_SIZE:
            LayoutManager(LOWORD(lParam), HIWORD(lParam));
            return 0;

        case WM_MEASUREITEM: {
            auto* mis = reinterpret_cast<LPMEASUREITEMSTRUCT>(lParam);
            if (mis && mis->CtlID == IDC_MGR_LIST_CAMS) { mis->itemHeight = static_cast<UINT>(S(36)); return TRUE; }
            break;
        }

        case WM_DRAWITEM: {
            auto* dis = reinterpret_cast<LPDRAWITEMSTRUCT>(lParam);
            if (!dis) return FALSE;
            HDC hdc = dis->hDC;
            RECT rc = dis->rcItem;
            SetBkMode(hdc, TRANSPARENT);

            if (dis->CtlID == IDC_MGR_LIST_CAMS) {
                if (dis->itemID == static_cast<UINT>(-1)) return TRUE;
                bool empty = g_rows.empty();
                bool sel = (dis->itemState & ODS_SELECTED) != 0;
                HBRUSH bg = CreateSolidBrush((!empty && sel) ? RGB(36, 44, 58) : RGB(22, 25, 32));
                FillRect(hdc, &rc, bg);
                DeleteObject(bg);

                HPEN div = CreatePen(PS_SOLID, 1, RGB(36, 41, 52));
                HGDIOBJ oP = SelectObject(hdc, div);
                MoveToEx(hdc, rc.left, rc.bottom - 1, nullptr); LineTo(hdc, rc.right, rc.bottom - 1);
                SelectObject(hdc, oP); DeleteObject(div);

                if (empty) {
                    HGDIOBJ oF = SelectObject(hdc, g_fontNormal);
                    SetTextColor(hdc, RGB(148, 163, 184));
                    RECT rt = { rc.left + S(14), rc.top, rc.right - S(10), rc.bottom };
                    DrawTextW(hdc, L"No active Lumen Node cameras found on LAN (scanning...)", -1, &rt, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                    SelectObject(hdc, oF);
                    return TRUE;
                }
                if (dis->itemID >= g_rows.size()) return TRUE;
                const ManagerRow& row = g_rows[dis->itemID];

                int bsz = S(18), by = rc.top + ((rc.bottom - rc.top) - bsz) / 2;
                RECT rcBox = { rc.left + S(12), by, rc.left + S(12) + bsz, by + bsz };
                DrawCheckBoxGlyph(hdc, rcBox, row.checked);

                int bh = S(20), bdy = rc.top + ((rc.bottom - rc.top) - bh) / 2;
                RECT rcBadge = { rcBox.right + S(10), bdy, rcBox.right + S(10) + S(66), bdy + bh };
                COLORREF bcol = row.node.is_live ? RGB(16, 185, 129) : RGB(217, 119, 6);
                DrawPillBadge(hdc, rcBadge, bcol, bcol, RGB(255, 255, 255), row.node.is_live ? L"LIVE" : L"STANDBY");

                int right_lim = rc.right - S(10);
                if (row.in_scene) {
                    RECT rcTag = { right_lim - S(74), bdy, right_lim, bdy + bh };
                    DrawPillBadge(hdc, rcTag, RGB(30, 58, 95), RGB(56, 189, 248), RGB(125, 211, 252), L"IN SCENE");
                    right_lim = rcTag.left - S(8);
                }

                std::string txt = (!row.node.platform.empty() ? ("[" + row.node.platform + "] ") : "") +
                    lumen_desktop::FormatNodeShortName(row.node) + " - " + row.node.ip + ":" + std::to_string(row.node.srt_port);
                if (!row.node.device_id.empty()) {
                    std::string tail = row.node.device_id.size() > 6 ? row.node.device_id.substr(row.node.device_id.size() - 6) : row.node.device_id;
                    txt += " (#" + tail + ")";
                }
                HGDIOBJ oF = SelectObject(hdc, g_fontNormal);
                SetTextColor(hdc, RGB(240, 244, 250));
                RECT rt = { rcBadge.right + S(10), rc.top, right_lim, rc.bottom };
                std::wstring wtxt = ToWide(txt);
                DrawTextW(hdc, wtxt.c_str(), -1, &rt, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                SelectObject(hdc, oF);
                return TRUE;
            }

            if (dis->CtlID == IDC_MGR_CHK_TILE) {
                FillRect(hdc, &rc, g_brBg);
                int bsz = S(18), by = rc.top + ((rc.bottom - rc.top) - bsz) / 2;
                RECT rcBox = { rc.left, by, rc.left + bsz, by + bsz };
                DrawCheckBoxGlyph(hdc, rcBox, g_auto_tile);
                wchar_t txt[128] = { 0 };
                GetWindowTextW(dis->hwndItem, txt, 127);
                HGDIOBJ oF = SelectObject(hdc, g_fontNormal);
                SetTextColor(hdc, RGB(226, 232, 240));
                RECT rt = { rcBox.right + S(10), rc.top, rc.right, rc.bottom };
                DrawTextW(hdc, txt, -1, &rt, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                SelectObject(hdc, oF);
                return TRUE;
            }

            if (dis->CtlID == IDC_MGR_BTN_REFRESH || dis->CtlID == IDC_MGR_BTN_SELALL || dis->CtlID == IDC_MGR_BTN_ADD) {
                FillRect(hdc, &rc, g_brBg);
                bool pressed = (dis->itemState & ODS_SELECTED) != 0;
                COLORREF bg = (dis->CtlID == IDC_MGR_BTN_ADD) ? (pressed ? RGB(29, 78, 216) : RGB(37, 99, 235)) : (pressed ? RGB(36, 42, 54) : RGB(48, 56, 72));
                COLORREF bd = (dis->CtlID == IDC_MGR_BTN_ADD) ? RGB(96, 165, 250) : RGB(90, 102, 124);
                HBRUSH br = CreateSolidBrush(bg); HPEN pen = CreatePen(PS_SOLID, 1, bd);
                HGDIOBJ oB = SelectObject(hdc, br), oP = SelectObject(hdc, pen);
                RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, S(8), S(8));
                SelectObject(hdc, oB); SelectObject(hdc, oP); DeleteObject(br); DeleteObject(pen);

                wchar_t txt[128] = { 0 };
                GetWindowTextW(dis->hwndItem, txt, 127);
                HGDIOBJ oF = SelectObject(hdc, g_fontBold);
                SetTextColor(hdc, RGB(255, 255, 255));
                RECT rt = rc; if (pressed) OffsetRect(&rt, 0, 1);
                DrawTextW(hdc, txt, -1, &rt, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                SelectObject(hdc, oF);
                return TRUE;
            }
            return FALSE;
        }

        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            HWND hCtrl = reinterpret_cast<HWND>(lParam);
            SetBkMode(hdc, TRANSPARENT); SetBkColor(hdc, RGB(18, 20, 24));
            SetTextColor(hdc, hCtrl == g_hTitle ? RGB(255, 255, 255) : (hCtrl == g_hStatus ? RGB(94, 234, 212) : RGB(165, 178, 198)));
            return reinterpret_cast<LRESULT>(g_brBg);
        }

        case WM_CTLCOLORLISTBOX: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetTextColor(hdc, RGB(240, 244, 250)); SetBkColor(hdc, RGB(22, 25, 32));
            return reinterpret_cast<LRESULT>(g_brList);
        }

        case WM_TIMER:
            if (wParam == IDT_MGR_REFRESH) { RequestSceneSnapshot(); RefreshListBox(true); }
            return 0;

        case WM_MGR_SCENE_SYNCED:
            RefreshListBox(true);
            return 0;

        case WM_MGR_SYNC_RESULT: {
            int added = static_cast<int>(wParam);
            RefreshListBox(true);
            if (g_hStatus) {
                wchar_t buf[256] = { 0 };
                swprintf(buf, 255, added > 0 ? L"Added %d camera(s) to current OBS scene!" : L"No cameras added (ensure an OBS scene is active).", added);
                SetWindowTextW(g_hStatus, buf);
            }
            return 0;
        }

        case WM_COMMAND: {
            int id = LOWORD(wParam);
            if (id == IDC_MGR_CHK_TILE) {
                g_auto_tile = !g_auto_tile;
                InvalidateRect(g_hChkTile, nullptr, FALSE);
            }
            else if (id == IDC_MGR_BTN_REFRESH) {
                if (g_hStatus) SetWindowTextW(g_hStatus, L"Probing online phones & removing inactive ones...");
                std::thread([]() {
                    lumen_desktop::RefreshAndPruneNowSync();
                    lumen_desktop::ScanLanAsync();
                    RequestSceneSnapshot();
                    }).detach();
            }
            else if (id == IDC_MGR_BTN_SELALL) {
                bool any_unchecked_new = false;
                for (const auto& r : g_rows) if (!r.in_scene && !r.checked) any_unchecked_new = true;
                for (auto& r : g_rows) r.checked = any_unchecked_new ? !r.in_scene : true;
                InvalidateRect(g_hList, nullptr, FALSE);
                UpdateStatusText();
            }
            else if (id == IDC_MGR_BTN_ADD) {
                auto* req = new BatchAddRequest();
                req->auto_tile = g_auto_tile;
                req->skip_if_in_scene = false;
                for (const auto& r : g_rows) if (r.checked) req->nodes.push_back(r.node);
                if (req->nodes.empty()) {
                    delete req;
                    if (g_hStatus) SetWindowTextW(g_hStatus, L"Please check at least one active camera above.");
                }
                else if (g_obs.obs_queue_task) {
                    if (g_hStatus) SetWindowTextW(g_hStatus, L"Adding selected cameras to current OBS scene...");
                    g_obs.obs_queue_task(OBS_TASK_UI_ABI, OnObsBatchAddTask, req, false);
                }
                else {
                    delete req;
                }
            }
            return 0;
        }

        case WM_DESTROY:
            KillTimer(hwnd, IDT_MGR_REFRESH);
            if (g_fontNormal) { DeleteObject(g_fontNormal); g_fontNormal = nullptr; }
            if (g_fontBold) { DeleteObject(g_fontBold); g_fontBold = nullptr; }
            if (g_fontSmall) { DeleteObject(g_fontSmall); g_fontSmall = nullptr; }
            if (g_brBg) { DeleteObject(g_brBg); g_brBg = nullptr; }
            if (g_brList) { DeleteObject(g_brList); g_brList = nullptr; }
            g_hList = nullptr; g_hStatus = nullptr;
            {
                std::lock_guard<std::mutex> lk(g_mgr_mutex);
                g_mgr_hwnd = nullptr;
            }
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

} // namespace

void QuickAddNodesToCurrentScene(const std::vector<lumen_desktop::DiscoveredNodeInfo>& nodes, bool auto_tile) {
    if (nodes.empty() || !g_obs.obs_queue_task) return;
    auto* req = new BatchAddRequest();
    req->nodes = nodes;
    req->auto_tile = auto_tile;
    req->skip_if_in_scene = true;
    g_obs.obs_queue_task(OBS_TASK_UI_ABI, OnObsBatchAddTask, req, false);
}

void NotifyMultiCamManagerNodesChanged() {
    std::lock_guard<std::mutex> lk(g_mgr_mutex);
    if (g_mgr_hwnd && IsWindow(g_mgr_hwnd)) {
        PostMessageW(g_mgr_hwnd, WM_MGR_SCENE_SYNCED, 0, 0);
    }
}

void OpenMultiCamManagerWindow() {
    {
        std::lock_guard<std::mutex> lk(g_mgr_mutex);
        if (g_mgr_hwnd && IsWindow(g_mgr_hwnd)) {
            ShowWindow(g_mgr_hwnd, SW_RESTORE);
            SetForegroundWindow(g_mgr_hwnd);
            PostMessageW(g_mgr_hwnd, WM_TIMER, IDT_MGR_REFRESH, 0);
            return;
        }
    }
    if (g_mgr_thread.joinable()) g_mgr_thread.join();

    g_mgr_thread = std::thread([]() {
        HDC hdc = GetDC(nullptr);
        g_dpi = hdc ? static_cast<UINT>(GetDeviceCaps(hdc, LOGPIXELSX)) : 96;
        if (hdc) ReleaseDC(nullptr, hdc);
        if (g_dpi == 0) g_dpi = 96;

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = ManagerWndProc;
        wc.hInstance = g_dll_hmodule ? g_dll_hmodule : GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = CreateSolidBrush(RGB(18, 20, 24));
        wc.lpszClassName = L"LumenObsMultiCamManagerClass";
        RegisterClassExW(&wc);

        int w = S(600), h = S(420);
        HWND hwnd = CreateWindowExW(
            WS_EX_TOPMOST, L"LumenObsMultiCamManagerClass",
            L"Lumen Node - Multi-Cam Manager (OBS)",
            WS_OVERLAPPEDWINDOW | WS_VISIBLE,
            (GetSystemMetrics(SM_CXSCREEN) - w) / 2, (GetSystemMetrics(SM_CYSCREEN) - h) / 2,
            w, h, nullptr, nullptr, wc.hInstance, nullptr);

        if (hwnd) {
            BOOL dark = TRUE;
            DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
            DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
            {
                std::lock_guard<std::mutex> lk(g_mgr_mutex);
                g_mgr_hwnd = hwnd;
            }
            MSG msg;
            while (GetMessageW(&msg, nullptr, 0, 0)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        UnregisterClassW(L"LumenObsMultiCamManagerClass", wc.hInstance);
        });
}

void CloseMultiCamManagerWindow() {
    {
        std::lock_guard<std::mutex> lk(g_mgr_mutex);
        if (g_mgr_hwnd && IsWindow(g_mgr_hwnd)) {
            PostMessageW(g_mgr_hwnd, WM_CLOSE, 0, 0);
        }
    }
    if (g_mgr_thread.joinable()) g_mgr_thread.join();
}