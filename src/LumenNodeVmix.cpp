#pragma warning(disable : 4996)

#ifndef NOMINMAX
#define NOMINMAX
#endif

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

#include "helper_vmix_obs.h"

#include <dwmapi.h>
#include <objbase.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace {

#define IDC_LIST_DEVICES    1001
#define IDC_EDIT_IP         1002
#define IDC_EDIT_SRT_PORT   1003
#define IDC_EDIT_HTTP_PORT  1004
#define IDC_EDIT_LATENCY    1005
#define IDC_CHK_AUTO_FILL   1006
#define IDC_BTN_FILL_ONLY   1007
#define IDC_BTN_FILL_AND_OK 1008
#define IDC_BTN_INSTALL_OBS 1009
#define IDC_BTN_REFRESH     1010

#define WM_NODE_DISCOVERED  (WM_USER + 101)
#define WM_VMIX_STATUS      (WM_USER + 102)
#define WM_VMIX_REVIEW_UI   (WM_USER + 103)
#define IDT_WATCH_VMIX      2001

    struct HelperListRow {
        lumen_desktop::DiscoveredNodeInfo node;
        std::string key;
        bool checked = true;
    };

    std::mutex g_state_mutex;
    std::vector<HelperListRow> g_rows;
    std::string g_active_ip;
    int g_active_srt_port = 10000;
    int g_active_http_port = 8080;
    int g_active_latency_ms = 150;
    std::atomic<bool> g_auto_watch_vmix{ true };
    std::atomic<bool> g_vmix_busy{ false };
    std::atomic<bool> g_vmix_review_active{ false };
    std::atomic<bool> g_vmix_review_cancel{ false };
    HWND g_last_auto_filled_dlg = nullptr;

    HWND g_hMainWnd = nullptr;
    HWND g_hGrpParams = nullptr, g_hLblDevice = nullptr, g_hBtnRefresh = nullptr, g_hListDevices = nullptr;
    HWND g_hLblIp = nullptr, g_hEditIp = nullptr, g_hLblSrtPort = nullptr, g_hEditSrtPort = nullptr;
    HWND g_hLblHttpPort = nullptr, g_hEditHttpPort = nullptr, g_hLblLatency = nullptr, g_hEditLatency = nullptr;
    HWND g_hGrpActions = nullptr, g_hChkAutoFill = nullptr, g_hBtnFillOnly = nullptr, g_hBtnFillAndOk = nullptr;
    HWND g_hNoteFillOnly = nullptr, g_hNoteFillAndOk = nullptr;
    HWND g_hGrpObs = nullptr, g_hBtnInstallObs = nullptr, g_hLblObsStatus = nullptr, g_hLblStatus = nullptr;
    WNDPROC g_origListProc = nullptr;

    UINT g_dpi = 96;
    HFONT g_fontNormal = nullptr, g_fontGroup = nullptr, g_fontSmall = nullptr;
    HBRUSH g_brBg = nullptr, g_brCard = nullptr, g_brEdit = nullptr;
    RECT g_rcCardNodes{}, g_rcCardVmix{}, g_rcCardObs{}, g_rcCardStatus{};

    int S(int px) { return MulDiv(px, static_cast<int>(g_dpi), 96); }

    bool IsRunAsAdmin() {
        BOOL isAdmin = FALSE;
        PSID adminGroup = nullptr;
        SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
        if (AllocateAndInitializeSid(&ntAuth, 2, SECURITY_BUILTIN_DOMAIN_RID,
            DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &adminGroup)) {
            CheckTokenMembership(nullptr, adminGroup, &isAdmin);
            FreeSid(adminGroup);
        }
        return isAdmin == TRUE;
    }

    void RelaunchAsAdmin() {
        wchar_t exePath[MAX_PATH] = { 0 };
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        SHELLEXECUTEINFOW sei = { sizeof(sei) };
        sei.lpVerb = L"runas";
        sei.lpFile = exePath;
        sei.nShow = SW_SHOWNORMAL;
        if (ShellExecuteExW(&sei)) ExitProcess(0);
    }

    void EnablePerMonitorDpiAwareness() {
        if (HMODULE hUser32 = GetModuleHandleW(L"user32.dll")) {
            typedef BOOL(WINAPI* SetDpiCtxFn)(DPI_AWARENESS_CONTEXT);
            if (auto fn = reinterpret_cast<SetDpiCtxFn>(GetProcAddress(hUser32, "SetProcessDpiAwarenessContext"))) {
                if (fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) return;
                fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE);
                return;
            }
            typedef BOOL(WINAPI* SetDpiAwareFn)(void);
            if (auto fn = reinterpret_cast<SetDpiAwareFn>(GetProcAddress(hUser32, "SetProcessDPIAware"))) fn();
        }
    }

    UINT QueryWindowDpi(HWND hwnd) {
        if (HMODULE hUser32 = GetModuleHandleW(L"user32.dll")) {
            typedef UINT(WINAPI* GetDpiFn)(HWND);
            if (auto fn = reinterpret_cast<GetDpiFn>(GetProcAddress(hUser32, "GetDpiForWindow"))) {
                UINT d = hwnd ? fn(hwnd) : 0;
                if (d > 0) return d;
            }
        }
        HDC hdc = GetDC(hwnd);
        UINT d = hdc ? static_cast<UINT>(GetDeviceCaps(hdc, LOGPIXELSX)) : 96;
        if (hdc) ReleaseDC(hwnd, hdc);
        return d > 0 ? d : 96;
    }

    std::string GetEditString(HWND hEdit) {
        char buf[128] = { 0 };
        GetWindowTextA(hEdit, buf, sizeof(buf) - 1);
        return std::string(buf);
    }

    void SyncGuiEditsToState() {
        std::string ip = GetEditString(g_hEditIp);
        int srt = atoi(GetEditString(g_hEditSrtPort).c_str());
        int http = atoi(GetEditString(g_hEditHttpPort).c_str());
        int lat = atoi(GetEditString(g_hEditLatency).c_str());
        std::lock_guard<std::mutex> lk(g_state_mutex);
        if (!ip.empty()) g_active_ip = ip;
        if (srt > 0 && srt <= 65535) g_active_srt_port = srt;
        if (http > 0 && http <= 65535) g_active_http_port = http;
        if (lat >= 5 && lat <= 1000) g_active_latency_ms = lat;
    }

    std::vector<lumen_desktop::DiscoveredNodeInfo> CollectCheckedVmixTargets() {
        SyncGuiEditsToState();
        int edited_latency = 150;
        std::string fallback_ip;
        int fallback_port = 10000;
        {
            std::lock_guard<std::mutex> lk(g_state_mutex);
            edited_latency = g_active_latency_ms;
            fallback_ip = g_active_ip;
            fallback_port = g_active_srt_port;
        }

        std::vector<lumen_desktop::DiscoveredNodeInfo> targets;
        for (const auto& r : g_rows) {
            if (r.checked) {
                auto node = r.node;
                if (edited_latency >= 15 && edited_latency <= 1000) {
                    node.latency_ms = edited_latency;
                }
                targets.push_back(node);
            }
        }
        if (targets.empty() && !fallback_ip.empty()) {
            lumen_desktop::DiscoveredNodeInfo manual{};
            manual.ip = fallback_ip;
            manual.srt_port = fallback_port;
            manual.latency_ms = edited_latency;
            targets.push_back(manual);
        }
        return targets;
    }

    void ApplyNodeToEditBoxes(const lumen_desktop::DiscoveredNodeInfo& n) {
        {
            std::lock_guard<std::mutex> lk(g_state_mutex);
            g_active_ip = n.ip;
            g_active_srt_port = n.srt_port;
            g_active_http_port = n.http_port;
            g_active_latency_ms = n.latency_ms;
        }
        SetWindowTextA(g_hEditIp, n.ip.c_str());
        SetWindowTextA(g_hEditSrtPort, std::to_string(n.srt_port).c_str());
        SetWindowTextA(g_hEditHttpPort, std::to_string(n.http_port).c_str());
        SetWindowTextA(g_hEditLatency, std::to_string(n.latency_ms).c_str());
    }

    void UpdateStatusSummary() {
        if (!g_hLblStatus) return;
        int checked = 0;
        for (const auto& r : g_rows) if (r.checked) checked++;
        if (g_rows.empty()) {
            SetWindowTextW(g_hLblStatus, L"Status: Scanning LAN... Open Lumen Node on your phone(s).");
        }
        else {
            wchar_t buf[256] = { 0 };
            swprintf(buf, 255, L"Status: %zu active phone(s) online | %d checked for vMix batch mount.", g_rows.size(), checked);
            SetWindowTextW(g_hLblStatus, buf);
        }
    }

    void RefreshDeviceList() {
        if (!g_hListDevices) return;
        auto nodes = lumen_desktop::GetActiveNodesSnapshot();
        auto prev = g_rows;
        g_rows.clear();

        for (const auto& n : nodes) {
            HelperListRow row;
            row.node = n;
            row.key = lumen_desktop::GetNodeIdentityKey(n);
            row.checked = true;
            for (const auto& pr : prev) {
                if (pr.key == row.key || pr.node.ip == row.node.ip) {
                    row.checked = pr.checked;
                    break;
                }
            }
            g_rows.push_back(std::move(row));
        }

        int sel_idx = -1;
        std::string cur_ip;
        {
            std::lock_guard<std::mutex> lk(g_state_mutex);
            cur_ip = g_active_ip;
        }

        SendMessageW(g_hListDevices, WM_SETREDRAW, FALSE, 0);
        SendMessageW(g_hListDevices, LB_RESETCONTENT, 0, 0);
        if (g_rows.empty()) {
            SendMessageW(g_hListDevices, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"No active Lumen Node cameras found on LAN..."));
            {
                std::lock_guard<std::mutex> lk(g_state_mutex);
                g_active_ip.clear();
            }
            SetWindowTextA(g_hEditIp, "");
        }
        else {
            for (size_t i = 0; i < g_rows.size(); ++i) {
                std::wstring lbl = lumen_helper::Utf8ToWide(lumen_desktop::FormatNodeDisplayLabel(g_rows[i].node));
                SendMessageW(g_hListDevices, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(lbl.c_str()));
                if (g_rows[i].node.ip == cur_ip) sel_idx = static_cast<int>(i);
            }
            if (sel_idx < 0) {
                sel_idx = 0;
                ApplyNodeToEditBoxes(g_rows[0].node);
            }
            else {
                ApplyNodeToEditBoxes(g_rows[sel_idx].node);
            }
            SendMessageW(g_hListDevices, LB_SETCURSEL, static_cast<WPARAM>(sel_idx), 0);
        }
        SendMessageW(g_hListDevices, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(g_hListDevices, nullptr, TRUE);
        UpdateStatusSummary();
    }

    LRESULT CALLBACK ListSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) {
            LRESULT hit = SendMessageW(hwnd, LB_ITEMFROMPOINT, 0, lParam);
            int idx = LOWORD(hit);
            if (HIWORD(hit) == 0 && idx >= 0 && idx < static_cast<int>(g_rows.size())) {
                g_rows[idx].checked = !g_rows[idx].checked;
                SendMessageW(hwnd, LB_SETCURSEL, static_cast<WPARAM>(idx), 0);
                ApplyNodeToEditBoxes(g_rows[idx].node);
                g_last_auto_filled_dlg = nullptr;
                InvalidateRect(hwnd, nullptr, FALSE);
                UpdateStatusSummary();
                return 0;
            }
        }
        else if (msg == WM_KEYDOWN && wParam == VK_SPACE) {
            int idx = static_cast<int>(SendMessageW(hwnd, LB_GETCURSEL, 0, 0));
            if (idx >= 0 && idx < static_cast<int>(g_rows.size())) {
                g_rows[idx].checked = !g_rows[idx].checked;
                InvalidateRect(hwnd, nullptr, FALSE);
                UpdateStatusSummary();
                return 0;
            }
        }
        return CallWindowProcW(g_origListProc, hwnd, msg, wParam, lParam);
    }

    void RebuildFonts() {
        if (g_fontNormal) DeleteObject(g_fontNormal);
        if (g_fontGroup) DeleteObject(g_fontGroup);
        if (g_fontSmall) DeleteObject(g_fontSmall);
        g_fontNormal = CreateFontW(-S(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        g_fontGroup = CreateFontW(-S(13), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        g_fontSmall = CreateFontW(-S(11), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

        HWND norm[] = { g_hLblDevice, g_hListDevices, g_hLblIp, g_hEditIp, g_hLblSrtPort, g_hEditSrtPort,
                        g_hLblHttpPort, g_hEditHttpPort, g_hLblLatency, g_hEditLatency, g_hChkAutoFill, g_hLblStatus, g_hLblObsStatus };
        for (HWND h : norm) if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontNormal), TRUE);
        HWND bold[] = { g_hGrpParams, g_hGrpActions, g_hGrpObs, g_hBtnFillOnly, g_hBtnFillAndOk, g_hBtnInstallObs, g_hBtnRefresh };
        for (HWND h : bold) if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontGroup), TRUE);
        HWND sml[] = { g_hNoteFillOnly, g_hNoteFillAndOk };
        for (HWND h : sml) if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontSmall), TRUE);
        if (g_hListDevices) SendMessageW(g_hListDevices, LB_SETITEMHEIGHT, 0, static_cast<LPARAM>(S(32)));
    }

    void LayoutControls(int clientW, int) {
        if (!g_hGrpParams) return;
        int margin = S(16), pad = S(18);
        int cardW = std::max(S(420), clientW - margin * 2);
        int leftX = margin + pad, rightEdge = margin + cardW - pad, cw = rightEdge - leftX;
        int rowH = S(24);

        // 卡片 1: 在线活跃相机复选列表 + 网络参数
        int c1Top = S(14), listH = S(104), c1H = S(266);
        g_rcCardNodes = { margin, c1Top, margin + cardW, c1Top + c1H };
        MoveWindow(g_hGrpParams, leftX + S(8), c1Top + S(12), cw - S(8), S(20), TRUE);

        int hdrY = c1Top + S(44), refW = S(86);
        MoveWindow(g_hLblDevice, leftX, hdrY + S(2), cw - refW - S(10), rowH, TRUE);
        MoveWindow(g_hBtnRefresh, rightEdge - refW, hdrY, refW, S(24), TRUE);

        int listY = hdrY + S(28);
        MoveWindow(g_hListDevices, leftX, listY, cw, listH, TRUE);

        int colGap = S(20), halfW = (cw - colGap) / 2, lblW = S(115);
        int c1EditW = std::max(S(80), halfW - lblW);
        int c2X = leftX + halfW + colGap, c2EditX = c2X + lblW, c2EditW = std::max(S(70), rightEdge - c2EditX);

        int y2 = listY + listH + S(12);
        MoveWindow(g_hLblIp, leftX, y2 + S(3), lblW, rowH, TRUE);
        MoveWindow(g_hEditIp, leftX + lblW, y2, c1EditW, rowH, TRUE);
        MoveWindow(g_hLblLatency, c2X, y2 + S(3), lblW, rowH, TRUE);
        MoveWindow(g_hEditLatency, c2EditX, y2, c2EditW, rowH, TRUE);

        int y3 = y2 + S(34);
        MoveWindow(g_hLblSrtPort, leftX, y3 + S(3), lblW, rowH, TRUE);
        MoveWindow(g_hEditSrtPort, leftX + lblW, y3, c1EditW, rowH, TRUE);
        MoveWindow(g_hLblHttpPort, c2X, y3 + S(3), lblW, rowH, TRUE);
        MoveWindow(g_hEditHttpPort, c2EditX, y3, c2EditW, rowH, TRUE);

        // 卡片 2: vMix
        int c2Top = g_rcCardNodes.bottom + S(14);
        g_rcCardVmix = { margin, c2Top, margin + cardW, c2Top + S(190) };
        MoveWindow(g_hGrpActions, leftX + S(8), c2Top + S(12), cw - S(8), S(20), TRUE);
        MoveWindow(g_hChkAutoFill, leftX, c2Top + S(44), cw, S(24), TRUE);

        int btnY = c2Top + S(76), btnH = S(38), btnGap = S(16), btnW = (cw - btnGap) / 2;
        MoveWindow(g_hBtnFillOnly, leftX, btnY, btnW, btnH, TRUE);
        MoveWindow(g_hBtnFillAndOk, leftX + btnW + btnGap, btnY, btnW, btnH, TRUE);
        MoveWindow(g_hNoteFillOnly, leftX + S(2), btnY + btnH + S(8), btnW - S(4), S(46), TRUE);
        MoveWindow(g_hNoteFillAndOk, leftX + btnW + btnGap + S(2), btnY + btnH + S(8), btnW - S(4), S(46), TRUE);

        // 卡片 3: OBS Studio
        int c3Top = g_rcCardVmix.bottom + S(14);
        g_rcCardObs = { margin, c3Top, margin + cardW, c3Top + S(124) };
        MoveWindow(g_hGrpObs, leftX + S(8), c3Top + S(12), cw - S(8), S(20), TRUE);
        int obsBtnW = S(190);
        MoveWindow(g_hBtnInstallObs, leftX, c3Top + S(50), obsBtnW, S(40), TRUE);
        MoveWindow(g_hLblObsStatus, leftX + obsBtnW + S(16), c3Top + S(44), rightEdge - (leftX + obsBtnW + S(16)), S(68), TRUE);

        // 卡片 4: 状态栏
        int c4Top = g_rcCardObs.bottom + S(14);
        g_rcCardStatus = { margin, c4Top, margin + cardW, c4Top + S(40) };
        MoveWindow(g_hLblStatus, leftX + S(12), c4Top + S(10), cw - S(16), S(22), TRUE);

        InvalidateRect(g_hMainWnd, nullptr, TRUE);
    }

    void DrawCard(HDC hdc, const RECT& rc, COLORREF accent, bool divider) {
        HBRUSH br = CreateSolidBrush(RGB(28, 31, 38));
        HPEN pen = CreatePen(PS_SOLID, 1, RGB(54, 61, 76));
        HGDIOBJ oB = SelectObject(hdc, br), oP = SelectObject(hdc, pen);
        RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, S(10), S(10));
        SelectObject(hdc, oB); SelectObject(hdc, oP);
        DeleteObject(br); DeleteObject(pen);

        RECT rcAcc = { rc.left + S(14), rc.top + S(13), rc.left + S(18), rc.top + S(29) };
        HBRUSH acc = CreateSolidBrush(accent);
        FillRect(hdc, &rcAcc, acc);
        DeleteObject(acc);

        if (divider) {
            HPEN lp = CreatePen(PS_SOLID, 1, RGB(44, 50, 62));
            HGDIOBJ oL = SelectObject(hdc, lp);
            MoveToEx(hdc, rc.left + S(14), rc.top + S(36), nullptr);
            LineTo(hdc, rc.right - S(14), rc.top + S(36));
            SelectObject(hdc, oL);
            DeleteObject(lp);
        }
    }

    void DrawCheckBox(HDC hdc, const RECT& rcBox, bool checked) {
        HBRUSH br = CreateSolidBrush(checked ? RGB(37, 99, 235) : RGB(20, 22, 28));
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
            SelectObject(hdc, oC); DeleteObject(ck);
        }
    }

    void PostVmixStatus(const std::wstring& msg) {
        if (g_hMainWnd && IsWindow(g_hMainWnd)) {
            PostMessageW(g_hMainWnd, WM_VMIX_STATUS, 0, reinterpret_cast<LPARAM>(new std::wstring(msg)));
        }
    }

    LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
        case WM_CREATE: {
            g_dpi = QueryWindowDpi(hwnd);
            g_brBg = CreateSolidBrush(RGB(18, 20, 24));
            g_brCard = CreateSolidBrush(RGB(28, 31, 38));
            g_brEdit = CreateSolidBrush(RGB(20, 22, 28));

            auto Lbl = [&](const wchar_t* t) {
                return CreateWindowW(L"STATIC", t, WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 0, 0, 10, 10, hwnd, nullptr, nullptr, nullptr);
            };
            auto Edt = [&](const wchar_t* t, DWORD st, int id) {
                return CreateWindowExW(0, L"EDIT", t, WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | st, 0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
            };
            auto Btn = [&](const wchar_t* t, int id) {
                return CreateWindowW(L"BUTTON", t, WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP, 0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
            };

            g_hGrpParams = Lbl(L"Lumen Nodes - Active Online Cameras (Checklist)");
            g_hLblDevice = Lbl(L"Check phones to mount (closed apps disappear automatically):");
            g_hBtnRefresh = Btn(L"Refresh", IDC_BTN_REFRESH);
            g_hListDevices = CreateWindowExW(0, L"LISTBOX", L"",
                WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_BORDER | WS_TABSTOP | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LIST_DEVICES)), nullptr, nullptr);
            g_origListProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g_hListDevices, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(ListSubclassProc)));

            g_hLblIp = Lbl(L"Target IP Address:");
            g_hEditIp = Edt(L"", ES_AUTOHSCROLL, IDC_EDIT_IP);
            g_hLblLatency = Lbl(L"SRT Latency (ms):");
            g_hEditLatency = Edt(L"150", ES_NUMBER, IDC_EDIT_LATENCY);
            g_hLblSrtPort = Lbl(L"SRT Stream Port:");
            g_hEditSrtPort = Edt(L"10000", ES_NUMBER, IDC_EDIT_SRT_PORT);
            g_hLblHttpPort = Lbl(L"Tally HTTP Port:");
            g_hEditHttpPort = Edt(L"8080", ES_NUMBER, IDC_EDIT_HTTP_PORT);

            g_hGrpActions = Lbl(L"vMix - SRT Caller Auto-Mount & Tally Sync");
            g_hChkAutoFill = Btn(L"Auto-fill when Stream / SRT tab is opened", IDC_CHK_AUTO_FILL);
            g_hBtnFillOnly = Btn(L"Review & Fill Checked", IDC_BTN_FILL_ONLY);
            g_hBtnFillAndOk = Btn(L"Add Checked to vMix", IDC_BTN_FILL_AND_OK);
            g_hNoteFillOnly = Lbl(L"Fills checked phones one-by-one into vMix \"Stream / SRT\" so you can review each before OK.");
            g_hNoteFillAndOk = Lbl(L"Batch-mounts ALL checked phones above into vMix automatically, one by one.");

            g_hGrpObs = Lbl(L"OBS Studio - Native Multi-Cam Source Plugin");
            g_hBtnInstallObs = Btn(L"Install OBS Plugin", IDC_BTN_INSTALL_OBS);
            g_hLblObsStatus = Lbl(L"Installs the plugin DLL once (supports unlimited phones).\nIn OBS: Tools -> 'Lumen Node - Multi-Cam Manager...' to check & batch-add phones!");

            g_hLblStatus = Lbl(L"Status: Scanning LAN for active Lumen Node cameras...");

            if (HICON hIcon = static_cast<HICON>(LoadImageW(nullptr, L"lumen.ico", IMAGE_ICON, 0, 0, LR_LOADFROMFILE | LR_DEFAULTSIZE))) {
                SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hIcon));
                SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hIcon));
            }

            RebuildFonts();
            RefreshDeviceList();
            SetTimer(hwnd, IDT_WATCH_VMIX, 500, nullptr);
            return 0;
        }

        case WM_SIZE:
            LayoutControls(LOWORD(lParam), HIWORD(lParam));
            return 0;

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = S(580);
            mmi->ptMinTrackSize.y = S(700);
            return 0;
        }

        case WM_DPICHANGED: {
            g_dpi = HIWORD(wParam);
            RebuildFonts();
            auto* rc = reinterpret_cast<RECT*>(lParam);
            SetWindowPos(hwnd, nullptr, rc->left, rc->top, rc->right - rc->left, rc->bottom - rc->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }

        case WM_MEASUREITEM: {
            auto* mis = reinterpret_cast<LPMEASUREITEMSTRUCT>(lParam);
            if (mis && mis->CtlID == IDC_LIST_DEVICES) { mis->itemHeight = static_cast<UINT>(S(32)); return TRUE; }
            break;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            DrawCard(hdc, g_rcCardNodes, RGB(56, 189, 248), true);
            DrawCard(hdc, g_rcCardVmix, RGB(59, 130, 246), true);
            DrawCard(hdc, g_rcCardObs, RGB(16, 185, 129), true);
            DrawCard(hdc, g_rcCardStatus, RGB(45, 212, 191), false);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_DRAWITEM: {
            auto* dis = reinterpret_cast<LPDRAWITEMSTRUCT>(lParam);
            if (!dis) return FALSE;
            HDC hdc = dis->hDC;
            RECT rc = dis->rcItem;
            SetBkMode(hdc, TRANSPARENT);

            if (dis->CtlID == IDC_LIST_DEVICES) {
                if (dis->itemID == static_cast<UINT>(-1)) return TRUE;
                bool empty = g_rows.empty();
                bool sel = (dis->itemState & ODS_SELECTED) != 0;
                HBRUSH bg = CreateSolidBrush((!empty && sel) ? RGB(36, 44, 58) : RGB(20, 22, 28));
                FillRect(hdc, &rc, bg); DeleteObject(bg);

                HPEN div = CreatePen(PS_SOLID, 1, RGB(34, 39, 50));
                HGDIOBJ oP = SelectObject(hdc, div);
                MoveToEx(hdc, rc.left, rc.bottom - 1, nullptr); LineTo(hdc, rc.right, rc.bottom - 1);
                SelectObject(hdc, oP); DeleteObject(div);

                if (empty) {
                    HGDIOBJ oF = SelectObject(hdc, g_fontNormal);
                    SetTextColor(hdc, RGB(148, 163, 184));
                    RECT rt = { rc.left + S(12), rc.top, rc.right - S(8), rc.bottom };
                    DrawTextW(hdc, L"No active Lumen Node cameras found on LAN (scanning...)", -1, &rt, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                    SelectObject(hdc, oF);
                    return TRUE;
                }
                if (dis->itemID >= g_rows.size()) return TRUE;
                const HelperListRow& row = g_rows[dis->itemID];

                int bsz = S(16), by = rc.top + ((rc.bottom - rc.top) - bsz) / 2;
                RECT rcBox = { rc.left + S(10), by, rc.left + S(10) + bsz, by + bsz };
                DrawCheckBox(hdc, rcBox, row.checked);

                int bh = S(18), bdy = rc.top + ((rc.bottom - rc.top) - bh) / 2;
                RECT rcBd = { rcBox.right + S(8), bdy, rcBox.right + S(8) + S(62), bdy + bh };
                COLORREF bcol = row.node.is_live ? RGB(16, 185, 129) : RGB(217, 119, 6);
                HBRUSH bbr = CreateSolidBrush(bcol); HPEN bpn = CreatePen(PS_SOLID, 1, bcol);
                HGDIOBJ oB = SelectObject(hdc, bbr), oBp = SelectObject(hdc, bpn);
                RoundRect(hdc, rcBd.left, rcBd.top, rcBd.right, rcBd.bottom, S(4), S(4));
                SelectObject(hdc, oB); SelectObject(hdc, oBp); DeleteObject(bbr); DeleteObject(bpn);

                HGDIOBJ oF = SelectObject(hdc, g_fontSmall);
                SetTextColor(hdc, RGB(255, 255, 255));
                DrawTextW(hdc, row.node.is_live ? L"LIVE" : L"STANDBY", -1, &rcBd, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                std::string txt = (!row.node.platform.empty() ? ("[" + row.node.platform + "] ") : "") +
                    lumen_desktop::FormatNodeShortName(row.node) + " - " + row.node.ip + ":" + std::to_string(row.node.srt_port);
                if (!row.node.device_id.empty()) {
                    std::string tail = row.node.device_id.size() > 6 ? row.node.device_id.substr(row.node.device_id.size() - 6) : row.node.device_id;
                    txt += " (#" + tail + ")";
                }
                SelectObject(hdc, g_fontNormal);
                SetTextColor(hdc, RGB(240, 244, 250));
                RECT rt = { rcBd.right + S(10), rc.top, rc.right - S(8), rc.bottom };
                std::wstring wtxt = lumen_helper::Utf8ToWide(txt);
                DrawTextW(hdc, wtxt.c_str(), -1, &rt, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                SelectObject(hdc, oF);
                return TRUE;
            }

            if (dis->CtlID == IDC_CHK_AUTO_FILL) {
                FillRect(hdc, &rc, g_brCard);
                int bsz = S(18), by = rc.top + ((rc.bottom - rc.top) - bsz) / 2;
                RECT rcBox = { rc.left, by, rc.left + bsz, by + bsz };
                DrawCheckBox(hdc, rcBox, g_auto_watch_vmix.load());
                wchar_t txt[128] = { 0 }; GetWindowTextW(dis->hwndItem, txt, 127);
                HGDIOBJ oF = SelectObject(hdc, g_fontNormal);
                SetTextColor(hdc, RGB(240, 244, 250));
                RECT rt = { rcBox.right + S(10), rc.top, rc.right, rc.bottom };
                DrawTextW(hdc, txt, -1, &rt, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                SelectObject(hdc, oF);
                return TRUE;
            }

            if (dis->CtlID == IDC_BTN_FILL_ONLY || dis->CtlID == IDC_BTN_FILL_AND_OK ||
                dis->CtlID == IDC_BTN_INSTALL_OBS || dis->CtlID == IDC_BTN_REFRESH) {
                FillRect(hdc, &rc, g_brCard);
                bool pressed = (dis->itemState & ODS_SELECTED) != 0;
                COLORREF bg = pressed ? RGB(36, 42, 54) : RGB(48, 56, 72), bd = RGB(90, 102, 124);
                if (dis->CtlID == IDC_BTN_FILL_ONLY && g_vmix_review_active.load()) {
                    bg = pressed ? RGB(185, 28, 28) : RGB(220, 38, 38);
                    bd = RGB(248, 113, 113);
                }
                else if (dis->CtlID == IDC_BTN_FILL_AND_OK) {
                    bg = pressed ? RGB(29, 78, 216) : RGB(37, 99, 235);
                    bd = RGB(96, 165, 250);
                }
                else if (dis->CtlID == IDC_BTN_INSTALL_OBS) {
                    bg = pressed ? RGB(5, 150, 105) : RGB(16, 185, 129);
                    bd = RGB(52, 211, 153);
                }

                HBRUSH br = CreateSolidBrush(bg); HPEN pen = CreatePen(PS_SOLID, 1, bd);
                HGDIOBJ oB = SelectObject(hdc, br), oP = SelectObject(hdc, pen);
                RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, S(8), S(8));
                SelectObject(hdc, oB); SelectObject(hdc, oP); DeleteObject(br); DeleteObject(pen);

                wchar_t txt[128] = { 0 }; GetWindowTextW(dis->hwndItem, txt, 127);
                HGDIOBJ oF = SelectObject(hdc, dis->CtlID == IDC_BTN_REFRESH ? g_fontNormal : g_fontGroup);
                SetTextColor(hdc, RGB(255, 255, 255));
                RECT rt = rc; if (pressed) OffsetRect(&rt, 0, 1);
                DrawTextW(hdc, txt, -1, &rt, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                SelectObject(hdc, oF);
                return TRUE;
            }
            return FALSE;
        }

        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetTextColor(hdc, RGB(242, 246, 252)); SetBkColor(hdc, RGB(20, 22, 28));
            return reinterpret_cast<LRESULT>(g_brEdit);
        }

        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            HWND h = reinterpret_cast<HWND>(lParam);
            SetBkMode(hdc, TRANSPARENT); SetBkColor(hdc, RGB(28, 31, 38));
            if (h == g_hGrpParams || h == g_hGrpActions || h == g_hGrpObs) SetTextColor(hdc, RGB(255, 255, 255));
            else if (h == g_hLblStatus) SetTextColor(hdc, RGB(94, 234, 212));
            else if (h == g_hLblObsStatus) SetTextColor(hdc, RGB(203, 213, 225));
            else if (h == g_hNoteFillOnly || h == g_hNoteFillAndOk) SetTextColor(hdc, RGB(165, 178, 198));
            else SetTextColor(hdc, RGB(230, 236, 245));
            return reinterpret_cast<LRESULT>(g_brCard);
        }

        case WM_NODE_DISCOVERED:
            g_last_auto_filled_dlg = nullptr;
            RefreshDeviceList();
            return 0;

        case WM_VMIX_STATUS: {
            auto* pMsg = reinterpret_cast<std::wstring*>(lParam);
            if (pMsg) {
                SetWindowTextW(g_hLblStatus, pMsg->c_str());
                delete pMsg;
            }
            return 0;
        }

        case WM_VMIX_REVIEW_UI: {
            bool active = (wParam != 0);
            SetWindowTextW(g_hBtnFillOnly, active ? L"Stop Review" : L"Review & Fill Checked");
            InvalidateRect(g_hBtnFillOnly, nullptr, FALSE);
            return 0;
        }

        case WM_TIMER:
            if (wParam == IDT_WATCH_VMIX && g_auto_watch_vmix.load() && !g_vmix_busy.load()) {
                std::string ip; int port = 10000, lat = 150;
                {
                    std::lock_guard<std::mutex> lk(g_state_mutex);
                    ip = g_active_ip; port = g_active_srt_port; lat = g_active_latency_ms;
                }
                if (!ip.empty()) {
                    std::wstring st;
                    if (lumen_helper::AutoFillVmixInputSelectForTarget(
                        hwnd, g_dpi, ip, port, lat, false, false, g_last_auto_filled_dlg, st)) {
                        SetWindowTextW(g_hLblStatus, st.c_str());
                    }
                }
            }
            return 0;

        case WM_COMMAND: {
            int id = LOWORD(wParam);
            if (id == IDC_BTN_REFRESH) {
                SetWindowTextW(g_hLblStatus, L"Status: Probing online phones & removing closed ones...");
                std::thread([]() {
                    lumen_desktop::RefreshAndPruneNowSync();
                    lumen_desktop::ScanLanAsync();
                    if (g_hMainWnd && IsWindow(g_hMainWnd)) PostMessageW(g_hMainWnd, WM_NODE_DISCOVERED, 0, 0);
                    }).detach();
            }
            else if (id == IDC_CHK_AUTO_FILL) {
                g_auto_watch_vmix.store(!g_auto_watch_vmix.load());
                InvalidateRect(g_hChkAutoFill, nullptr, FALSE);
            }
            else if (id == IDC_BTN_FILL_ONLY) {
                if (g_vmix_review_active.load()) {
                    g_vmix_review_cancel.store(true);
                    SetWindowTextW(g_hLblStatus, L"Status: Stopping review fill...");
                    return 0;
                }
                if (g_vmix_busy.exchange(true)) return 0;

                auto targets = CollectCheckedVmixTargets();
                g_last_auto_filled_dlg = nullptr;
                g_vmix_review_cancel.store(false);
                g_vmix_review_active.store(true);
                PostMessageW(hwnd, WM_VMIX_REVIEW_UI, 1, 0);

                UINT dpi_copy = g_dpi;
                SetWindowTextW(g_hLblStatus, L"Status: Opening vMix Stream / SRT dialog for review...");
                std::thread([hwnd, dpi_copy, targets]() {
                    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                    std::wstring st;
                    lumen_helper::BatchReviewFillNodesInVmix(
                        hwnd, dpi_copy, targets, g_vmix_review_cancel, g_last_auto_filled_dlg,
                        [](const std::wstring& progress) { PostVmixStatus(progress); },
                        st);
                    PostVmixStatus(st);
                    CoUninitialize();
                    g_vmix_review_active.store(false);
                    g_vmix_busy.store(false);
                    if (g_hMainWnd && IsWindow(g_hMainWnd)) PostMessageW(g_hMainWnd, WM_VMIX_REVIEW_UI, 0, 0);
                    }).detach();
            }
            else if (id == IDC_BTN_FILL_AND_OK) {
                if (g_vmix_busy.exchange(true)) return 0;
                auto targets = CollectCheckedVmixTargets();
                UINT dpi_copy = g_dpi;
                SetWindowTextW(g_hLblStatus, L"Status: Mounting checked camera(s) into vMix...");
                std::thread([hwnd, dpi_copy, targets]() {
                    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                    std::wstring st;
                    lumen_helper::BatchAddNodesToVmix(hwnd, dpi_copy, targets, st);
                    PostVmixStatus(st);
                    CoUninitialize();
                    g_vmix_busy.store(false);
                    }).detach();
            }
            else if (id == IDC_BTN_INSTALL_OBS) {
                std::wstring err;
                if (lumen_helper::InstallObsPlugin(err)) {
                    SetWindowTextW(g_hLblObsStatus, L"Plugin DLL installed! Restart OBS ->\nTools -> 'Lumen Node - Multi-Cam Manager...' to batch-add multiple phones.");
                    SetWindowTextW(g_hBtnInstallObs, L"OBS Plugin Installed");
                    InvalidateRect(g_hBtnInstallObs, nullptr, FALSE);
                    MessageBoxW(hwnd,
                        L"OBS plugin installed successfully!\n\nTo add multiple phones at once in OBS:\n1. Restart OBS Studio\n2. Open top menu: Tools -> 'Lumen Node - Multi-Cam Manager...'\n3. Check all phones you want and click 'Add Selected to OBS Scene'.",
                        L"Lumen Node Helper", MB_OK | MB_ICONINFORMATION);
                }
                else {
                    SetWindowTextW(g_hLblObsStatus, err.c_str());
                    MessageBoxW(hwnd, err.c_str(), L"Lumen Node Helper", MB_OK | MB_ICONWARNING);
                }
            }
            return 0;
        }

        case WM_DESTROY:
            KillTimer(hwnd, IDT_WATCH_VMIX);
            g_vmix_review_cancel.store(true);
            lumen_helper::StopVmixTallyBridge();
            lumen_desktop::StopDiscoveryService();
            if (g_fontNormal) DeleteObject(g_fontNormal);
            if (g_fontGroup) DeleteObject(g_fontGroup);
            if (g_fontSmall) DeleteObject(g_fontSmall);
            if (g_brBg) DeleteObject(g_brBg);
            if (g_brCard) DeleteObject(g_brCard);
            if (g_brEdit) DeleteObject(g_brEdit);
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

} // namespace

int main() {
    if (!IsRunAsAdmin()) { RelaunchAsAdmin(); return 0; }
    EnablePerMonitorDpiAwareness();
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    if (HWND hConsole = GetConsoleWindow()) ShowWindow(hConsole, SW_HIDE);
    g_dpi = QueryWindowDpi(nullptr);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(18, 20, 24));
    wc.lpszClassName = L"LumenVmixBridgeGuiClass";
    RegisterClassExW(&wc);

    g_hMainWnd = CreateWindowExW(
        WS_EX_TOPMOST, L"LumenVmixBridgeGuiClass", L"Lumen Node Helper",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT, S(620), S(715),
        nullptr, nullptr, wc.hInstance, nullptr);

    BOOL dark = TRUE;
    DwmSetWindowAttribute(g_hMainWnd, 20, &dark, sizeof(dark));
    DwmSetWindowAttribute(g_hMainWnd, 19, &dark, sizeof(dark));

    lumen_desktop::SetDiscoveryCallbacks(nullptr, []() {
        if (g_hMainWnd && IsWindow(g_hMainWnd)) PostMessageW(g_hMainWnd, WM_NODE_DISCOVERED, 0, 0);
        });
    lumen_desktop::StartDiscoveryService();
    lumen_desktop::ScanLanAsync();

    lumen_helper::StartVmixTallyBridge([](std::string& ip, int& http_port) {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        ip = g_active_ip;
        http_port = g_active_http_port;
        });

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if (!IsDialogMessageW(g_hMainWnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    CoUninitialize();
    return 0;
}