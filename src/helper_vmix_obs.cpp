#pragma warning(disable : 4996)

#include "helper_vmix_obs.h"

#include <ws2tcpip.h>
#include <shlobj.h>
#include <objbase.h>
#include <oleauto.h>
#include <UIAutomation.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <thread>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

namespace lumen_helper {

    namespace {

        std::atomic<bool> g_tally_running{ false };
        std::thread g_tally_thread;

        int ScaleByDpi(int px, UINT dpi) {
            return MulDiv(px, static_cast<int>(dpi > 0 ? dpi : 96), 96);
        }

        // 通过 vMix TCP API (8099) 发送 XML 指令，精确统计非 Blank 真实输入数量（避开默认 2 个 Blank 槽位被覆写时总数不变的陷阱）
        int QueryVmixNonBlankInputCount() {
            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s == INVALID_SOCKET) return -1;

            u_long nb = 1;
            ioctlsocket(s, FIONBIO, &nb);
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(8099);
            inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
            connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));

            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(s, &wfds);
            timeval tv{ 0, 150000 };

            int non_blank_count = -1;
            if (select(0, nullptr, &wfds, nullptr, &tv) > 0) {
                int so_err = 0;
                int so_len = sizeof(so_err);
                if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &so_len) == 0 && so_err == 0) {
                    u_long blocking = 0;
                    ioctlsocket(s, FIONBIO, &blocking);
                    DWORD timeout = 250;
                    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
                    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));

                    const char* cmd = "XML\r\n";
                    send(s, cmd, static_cast<int>(strlen(cmd)), 0);

                    std::string resp;
                    resp.reserve(8192);
                    char buf[4096];
                    uint64_t deadline = GetTickCount64() + 800ULL;
                    while (GetTickCount64() < deadline && resp.size() < 262144) {
                        int n = recv(s, buf, sizeof(buf), 0);
                        if (n <= 0) break;
                        resp.append(buf, static_cast<size_t>(n));
                        if (resp.find("</inputs>") != std::string::npos ||
                            resp.find("<inputs/>") != std::string::npos ||
                            resp.find("<inputs />") != std::string::npos ||
                            resp.find("</vmix>") != std::string::npos) {
                            break;
                        }
                    }

                    if (resp.find("<inputs/>") != std::string::npos || resp.find("<inputs />") != std::string::npos) {
                        non_blank_count = 0;
                    }
                    else {
                        size_t start = resp.find("<inputs>");
                        size_t end = resp.find("</inputs>");
                        if (start != std::string::npos && end != std::string::npos && end > start) {
                            non_blank_count = 0;
                            size_t pos = start;
                            while (pos < end) {
                                size_t tag = resp.find("<input ", pos);
                                if (tag == std::string::npos || tag >= end) break;
                                size_t tag_end = resp.find('>', tag);
                                if (tag_end == std::string::npos || tag_end > end) break;

                                std::string tag_str = resp.substr(tag, tag_end - tag + 1);
                                std::transform(tag_str.begin(), tag_str.end(), tag_str.begin(),
                                    [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                                if (tag_str.find("type=\"blank\"") == std::string::npos) {
                                    ++non_blank_count;
                                }
                                pos = tag_end + 1;
                            }
                        }
                    }
                }
            }
            closesocket(s);
            return non_blank_count;
        }

        struct FindVmixWndCtx {
            HWND hMainVmix = nullptr;
            HWND hInputSelect = nullptr;
        };

        BOOL CALLBACK EnumVmixWindowsProc(HWND hwnd, LPARAM lParam) {
            if (!IsWindowVisible(hwnd)) return TRUE;
            wchar_t title[256] = { 0 };
            GetWindowTextW(hwnd, title, 255);
            if (wcslen(title) == 0) return TRUE;

            auto* ctx = reinterpret_cast<FindVmixWndCtx*>(lParam);
            if (wcsstr(title, L"Input Select") != nullptr || wcsstr(title, L"输入选择") != nullptr) {
                ctx->hInputSelect = hwnd;
            }
            else if (wcsncmp(title, L"vMix", 4) == 0 && wcsstr(title, L"Lumen") == nullptr) {
                ctx->hMainVmix = hwnd;
            }
            return TRUE;
        }

        void ClickScreenPoint(int x, int y) {
            SetCursorPos(x, y);
            mouse_event(MOUSEEVENTF_LEFTDOWN, 0, 0, 0, 0);
            Sleep(20);
            mouse_event(MOUSEEVENTF_LEFTUP, 0, 0, 0, 0);
        }

        void ClickScreenRectCenter(RECT rc) {
            ClickScreenPoint((rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2);
        }

        struct StreamTabControls {
            HWND hStreamTypeCombo = nullptr;
            RECT rcCombo{};
            std::vector<HWND> visibleEdits;
            HWND hOkButton = nullptr;
        };

        BOOL CALLBACK EnumInputSelectChildrenProc(HWND hwnd, LPARAM lParam) {
            if (!IsWindowVisible(hwnd)) return TRUE;
            auto* info = reinterpret_cast<StreamTabControls*>(lParam);
            char clsName[128] = { 0 };
            GetClassNameA(hwnd, clsName, sizeof(clsName) - 1);
            _strupr(clsName);

            if (strstr(clsName, "COMBOBOX") != nullptr) {
                LRESULT i1 = SendMessageA(hwnd, CB_FINDSTRING, static_cast<WPARAM>(-1), reinterpret_cast<LPARAM>("SRT (Caller)"));
                LRESULT i2 = SendMessageA(hwnd, CB_FINDSTRING, static_cast<WPARAM>(-1), reinterpret_cast<LPARAM>("RTSP over UDP"));
                if (i1 != CB_ERR || i2 != CB_ERR) {
                    info->hStreamTypeCombo = hwnd;
                    GetWindowRect(hwnd, &info->rcCombo);
                }
            }
            else if (strstr(clsName, "EDIT") != nullptr) {
                info->visibleEdits.push_back(hwnd);
            }
            else if (strstr(clsName, "BUTTON") != nullptr) {
                wchar_t btnText[64] = { 0 };
                GetWindowTextW(hwnd, btnText, 63);
                if (wcscmp(btnText, L"OK") == 0 || wcscmp(btnText, L"确定") == 0) info->hOkButton = hwnd;
            }
            return TRUE;
        }

        void SetWinFormsEditText(HWND hwndEdit, const std::string& text) {
            if (!hwndEdit) return;
            SendMessageA(hwndEdit, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(text.c_str()));
            if (HWND hParent = GetParent(hwndEdit)) {
                SendMessageW(hParent, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(hwndEdit), EN_CHANGE), reinterpret_cast<LPARAM>(hwndEdit));
                SendMessageW(hParent, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(hwndEdit), EN_UPDATE), reinterpret_cast<LPARAM>(hwndEdit));
            }
        }

        bool SelectSrtCallerInCombo(HWND hCombo) {
            if (!hCombo || !IsWindowVisible(hCombo)) return false;
            LRESULT idx = SendMessageA(hCombo, CB_FINDSTRING, static_cast<WPARAM>(-1), reinterpret_cast<LPARAM>("SRT (Caller)"));
            if (idx == CB_ERR) return false;
            if (SendMessageA(hCombo, CB_GETCURSEL, 0, 0) != idx) {
                SendMessageA(hCombo, CB_SETCURSEL, static_cast<WPARAM>(idx), 0);
                if (HWND hParent = GetParent(hCombo)) {
                    int ctrlId = GetDlgCtrlID(hCombo);
                    SendMessageW(hParent, WM_COMMAND, MAKEWPARAM(ctrlId, CBN_SELCHANGE), reinterpret_cast<LPARAM>(hCombo));
                    SendMessageW(hParent, WM_COMMAND, MAKEWPARAM(ctrlId, CBN_SELENDOK), reinterpret_cast<LPARAM>(hCombo));
                }
                Sleep(150);
            }
            return true;
        }

        void BringVmixWindowToFront(HWND helper_main_wnd, HWND hwndTarget) {
            if (!hwndTarget) return;
            if (helper_main_wnd) {
                SetWindowPos(helper_main_wnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            if (IsIconic(hwndTarget)) ShowWindow(hwndTarget, SW_RESTORE);
            SetWindowPos(hwndTarget, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
            SetForegroundWindow(hwndTarget);
            BringWindowToTop(hwndTarget);
            Sleep(80);
        }

        void ClickStreamSrtTabInDialog(HWND helper_main_wnd, IUIAutomation* uia, HWND hInputSelect) {
            BringVmixWindowToFront(helper_main_wnd, hInputSelect);
            bool clicked = false;
            IUIAutomationElement* dlgRoot = nullptr;
            if (uia && SUCCEEDED(uia->ElementFromHandle(hInputSelect, &dlgRoot)) && dlgRoot) {
                IUIAutomationCondition* trueCond = nullptr;
                uia->CreateTrueCondition(&trueCond);
                IUIAutomationElementArray* allElems = nullptr;
                if (SUCCEEDED(dlgRoot->FindAll(TreeScope_Descendants, trueCond, &allElems)) && allElems) {
                    int count = 0;
                    allElems->get_Length(&count);
                    for (int i = 0; i < count; ++i) {
                        IUIAutomationElement* el = nullptr;
                        allElems->GetElement(i, &el);
                        if (!el) continue;
                        BSTR name = nullptr;
                        el->get_CurrentName(&name);
                        if (name && (wcsstr(name, L"Stream / SRT") || wcsstr(name, L"Stream/SRT") || wcsstr(name, L"流 / SRT"))) {
                            IUIAutomationLegacyIAccessiblePattern* pat = nullptr;
                            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_LegacyIAccessiblePatternId, IID_PPV_ARGS(&pat))) && pat) {
                                pat->DoDefaultAction();
                                pat->Release();
                            }
                            RECT rc{};
                            if (SUCCEEDED(el->get_CurrentBoundingRectangle(&rc)) && (rc.right - rc.left) > 10) {
                                BringVmixWindowToFront(helper_main_wnd, hInputSelect);
                                ClickScreenRectCenter(rc);
                                clicked = true;
                            }
                            SysFreeString(name);
                            el->Release();
                            break;
                        }
                        if (name) SysFreeString(name);
                        el->Release();
                    }
                    allElems->Release();
                }
                if (trueCond) trueCond->Release();
                dlgRoot->Release();
            }
            if (!clicked) {
                BringVmixWindowToFront(helper_main_wnd, hInputSelect);
                RECT rc{};
                GetWindowRect(hInputSelect, &rc);
                ClickScreenPoint(rc.left + std::max(60, static_cast<int>((rc.right - rc.left) * 8 / 100)),
                    rc.top + std::max(200, static_cast<int>((rc.bottom - rc.top) * 43 / 100)));
            }
        }

    } // namespace

    std::wstring Utf8ToWide(const std::string& str) {
        if (str.empty()) return L"";
        int len = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, nullptr, 0);
        std::wstring wstr(len > 0 ? len - 1 : 0, L'\0');
        if (len > 1) MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, &wstr[0], len);
        return wstr;
    }

    bool InstallObsPlugin(std::wstring& out_error) {
        wchar_t exePath[MAX_PATH] = { 0 };
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        std::wstring exeDir = exePath;
        size_t pos = exeDir.find_last_of(L"\\/");
        if (pos != std::wstring::npos) exeDir = exeDir.substr(0, pos);

        std::wstring candidates[] = {
            exeDir + L"\\lumen-node-obs.dll",
            exeDir + L"\\obs-lumen-source.dll",
            exeDir + L"\\..\\lumen-node-obs.dll",
            exeDir + L"\\..\\..\\lumen-node-obs.dll"
        };

        std::wstring srcDll;
        for (const auto& cand : candidates) {
            if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) {
                srcDll = cand;
                break;
            }
        }
        if (srcDll.empty()) {
            out_error = L"OBS: lumen-node-obs.dll not found next to the program.\nLooked in: " + exeDir;
            return false;
        }

        wchar_t programData[MAX_PATH] = { 0 };
        SHGetFolderPathW(nullptr, CSIDL_COMMON_APPDATA, nullptr, 0, programData);
        std::wstring baseDir = std::wstring(programData) + L"\\obs-studio";
        std::wstring pluginsDir = baseDir + L"\\plugins";
        std::wstring modDir = pluginsDir + L"\\lumen-node-obs";
        std::wstring binDir = modDir + L"\\bin";
        std::wstring bitDir = binDir + L"\\64bit";
        std::wstring destDll = bitDir + L"\\lumen-node-obs.dll";

        CreateDirectoryW(baseDir.c_str(), nullptr);
        CreateDirectoryW(pluginsDir.c_str(), nullptr);
        CreateDirectoryW(modDir.c_str(), nullptr);
        CreateDirectoryW(binDir.c_str(), nullptr);
        CreateDirectoryW(bitDir.c_str(), nullptr);

        std::wstring legacyDll = modDir + L"\\lumen-node-obs.dll";
        if (GetFileAttributesW(legacyDll.c_str()) != INVALID_FILE_ATTRIBUTES) {
            SetFileAttributesW(legacyDll.c_str(), FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(legacyDll.c_str());
        }
        if (GetFileAttributesW(destDll.c_str()) != INVALID_FILE_ATTRIBUTES) {
            SetFileAttributesW(destDll.c_str(), FILE_ATTRIBUTE_NORMAL);
        }

        bool copiedOk = (CopyFileW(srcDll.c_str(), destDll.c_str(), FALSE) != FALSE);

        std::wstring pfDir = L"C:\\Program Files\\obs-studio\\obs-plugins\\64bit";
        if (GetFileAttributesW(pfDir.c_str()) != INVALID_FILE_ATTRIBUTES) {
            std::wstring pf1 = pfDir + L"\\lumen-node-obs.dll";
            std::wstring pf2 = pfDir + L"\\obs-lumen-source.dll";
            SetFileAttributesW(pf1.c_str(), FILE_ATTRIBUTE_NORMAL);
            CopyFileW(srcDll.c_str(), pf1.c_str(), FALSE);
            if (GetFileAttributesW(pf2.c_str()) != INVALID_FILE_ATTRIBUTES) {
                SetFileAttributesW(pf2.c_str(), FILE_ATTRIBUTE_NORMAL);
                CopyFileW(srcDll.c_str(), pf2.c_str(), FALSE);
            }
        }

        if (copiedOk) return true;
        DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED) out_error = L"OBS: Access denied. Please run as Administrator.";
        else if (err == ERROR_SHARING_VIOLATION) out_error = L"OBS: DLL is in use. Close OBS Studio completely and try again.";
        else out_error = L"OBS: Failed to copy DLL (error " + std::to_wstring(err) + L"). Close OBS and run as Administrator.";
        return false;
    }

    bool AutoFillVmixInputSelectForTarget(
        HWND helper_main_wnd, UINT dpi,
        const std::string& ip, int srt_port, int latency_ms,
        bool force_open_and_switch_tab, bool auto_click_ok,
        HWND& last_auto_filled_dialog, std::wstring& out_status) {

        if (ip.empty()) {
            out_status = L"Status: No active camera IP. Open Lumen Node on your phone or enter an IP above.";
            return false;
        }

        FindVmixWndCtx wndCtx;
        EnumWindows(EnumVmixWindowsProc, reinterpret_cast<LPARAM>(&wndCtx));

        // 自动监听模式去重守卫：弹窗关闭时清空记录；已填充过的同一个弹窗不再重复覆写
        if (!force_open_and_switch_tab) {
            if (!wndCtx.hInputSelect) {
                last_auto_filled_dialog = nullptr;
                return false;
            }
            if (wndCtx.hInputSelect == last_auto_filled_dialog) {
                return false;
            }
        }

        IUIAutomation* uia = nullptr;
        CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia));

        if (!wndCtx.hInputSelect && force_open_and_switch_tab) {
            if (!wndCtx.hMainVmix) {
                if (uia) uia->Release();
                out_status = L"Status: vMix is not running. Please launch vMix first.";
                return false;
            }
            BringVmixWindowToFront(helper_main_wnd, wndCtx.hMainVmix);

            bool clicked_add = false;
            IUIAutomationElement* rootMain = nullptr;
            if (uia && SUCCEEDED(uia->ElementFromHandle(wndCtx.hMainVmix, &rootMain)) && rootMain) {
                IUIAutomationCondition* cond = nullptr;
                uia->CreateTrueCondition(&cond);
                IUIAutomationElementArray* arr = nullptr;
                if (SUCCEEDED(rootMain->FindAll(TreeScope_Descendants, cond, &arr)) && arr) {
                    int len = 0; arr->get_Length(&len);
                    for (int i = 0; i < len; ++i) {
                        IUIAutomationElement* item = nullptr;
                        arr->GetElement(i, &item);
                        if (!item) continue;
                        BSTR name = nullptr;
                        item->get_CurrentName(&name);
                        if (name && (wcscmp(name, L"Add Input") == 0 || wcscmp(name, L"添加输入") == 0)) {
                            RECT rc{};
                            if (SUCCEEDED(item->get_CurrentBoundingRectangle(&rc)) && rc.right > rc.left) {
                                BringVmixWindowToFront(helper_main_wnd, wndCtx.hMainVmix);
                                ClickScreenRectCenter(rc);
                                clicked_add = true;
                            }
                            SysFreeString(name);
                            item->Release();
                            break;
                        }
                        if (name) SysFreeString(name);
                        item->Release();
                    }
                    arr->Release();
                }
                if (cond) cond->Release();
                rootMain->Release();
            }
            if (!clicked_add) {
                RECT mainRc{};
                GetWindowRect(wndCtx.hMainVmix, &mainRc);
                ClickScreenPoint(mainRc.left + ScaleByDpi(35, dpi), mainRc.bottom - ScaleByDpi(35, dpi));
            }

            for (int i = 0; i < 15; ++i) {
                Sleep(100);
                EnumWindows(EnumVmixWindowsProc, reinterpret_cast<LPARAM>(&wndCtx));
                if (wndCtx.hInputSelect) break;
            }
        }

        if (!wndCtx.hInputSelect) {
            if (uia) uia->Release();
            if (force_open_and_switch_tab) out_status = L"Status: Please click [Add Input] -> [Stream / SRT] in vMix.";
            return false;
        }

        if (force_open_and_switch_tab) BringVmixWindowToFront(helper_main_wnd, wndCtx.hInputSelect);

        StreamTabControls tabCtrl{};
        EnumChildWindows(wndCtx.hInputSelect, EnumInputSelectChildrenProc, reinterpret_cast<LPARAM>(&tabCtrl));

        if (!tabCtrl.hStreamTypeCombo) {
            if (!force_open_and_switch_tab) { if (uia) uia->Release(); return false; }
            for (int attempt = 0; attempt < 2 && !tabCtrl.hStreamTypeCombo; ++attempt) {
                ClickStreamSrtTabInDialog(helper_main_wnd, uia, wndCtx.hInputSelect);
                for (int r = 0; r < 10; ++r) {
                    Sleep(80);
                    tabCtrl = StreamTabControls{};
                    EnumChildWindows(wndCtx.hInputSelect, EnumInputSelectChildrenProc, reinterpret_cast<LPARAM>(&tabCtrl));
                    if (tabCtrl.hStreamTypeCombo) break;
                }
            }
        }

        if (!tabCtrl.hStreamTypeCombo) {
            if (uia) uia->Release();
            out_status = L"Status: Please click [Stream / SRT] on the left sidebar of vMix Input Select.";
            return false;
        }

        SelectSrtCallerInCombo(tabCtrl.hStreamTypeCombo);
        tabCtrl = StreamTabControls{};
        EnumChildWindows(wndCtx.hInputSelect, EnumInputSelectChildrenProc, reinterpret_cast<LPARAM>(&tabCtrl));
        if (!tabCtrl.hStreamTypeCombo) { if (uia) uia->Release(); return false; }

        RECT dlgRect{};
        GetWindowRect(wndCtx.hInputSelect, &dlgRect);

        struct SortedEdit { HWND hwnd; RECT rc; };
        std::vector<SortedEdit> srtEdits;
        for (HWND hEdit : tabCtrl.visibleEdits) {
            RECT rc{};
            GetWindowRect(hEdit, &rc);
            if ((rc.right - rc.left) > 25 && (rc.bottom - rc.top) > 12 &&
                rc.left > (dlgRect.left + 150) && rc.top >= (tabCtrl.rcCombo.bottom - 5)) {
                srtEdits.push_back({ hEdit, rc });
            }
        }
        std::sort(srtEdits.begin(), srtEdits.end(), [](const SortedEdit& a, const SortedEdit& b) {
            if (std::abs(static_cast<int>(a.rc.top - b.rc.top)) > 10) return a.rc.top < b.rc.top;
            return a.rc.left < b.rc.left;
            });

        if (srtEdits.size() < 2) {
            if (uia) uia->Release();
            out_status = L"Status: Waiting for SRT (Caller) fields (Hostname / Port) to appear...";
            return false;
        }

        std::string port_str = std::to_string(srt_port);
        std::string lat_str = std::to_string(latency_ms);
        SetWinFormsEditText(srtEdits[0].hwnd, ip);
        SetWinFormsEditText(srtEdits[1].hwnd, port_str);
        if (srtEdits.size() >= 3) SetWinFormsEditText(srtEdits[2].hwnd, lat_str);

        last_auto_filled_dialog = wndCtx.hInputSelect;

        if (auto_click_ok && tabCtrl.hOkButton) {
            Sleep(100);
            SendMessageW(tabCtrl.hOkButton, BM_CLICK, 0, 0);
            out_status = L"Status: Mounted SRT Caller (" + Utf8ToWide(ip) + L":" + Utf8ToWide(port_str) + L") into vMix!";
        }
        else {
            out_status = L"Status: Filled SRT Caller (" + Utf8ToWide(ip) + L":" + Utf8ToWide(port_str) +
                L", Latency " + Utf8ToWide(lat_str) + L"ms) for review.";
        }

        if (uia) uia->Release();
        return true;
    }

    int BatchAddNodesToVmix(
        HWND helper_main_wnd, UINT dpi,
        const std::vector<lumen_desktop::DiscoveredNodeInfo>& targets,
        std::wstring& out_status) {
        int ok_count = 0;
        HWND last_dlg = nullptr;
        for (size_t i = 0; i < targets.size(); ++i) {
            std::wstring step_status;
            if (AutoFillVmixInputSelectForTarget(
                helper_main_wnd, dpi, targets[i].ip, targets[i].srt_port, targets[i].latency_ms,
                true, true, last_dlg, step_status)) {
                ok_count++;
                if (i + 1 < targets.size()) {
                    for (int w = 0; w < 15; ++w) {
                        Sleep(100);
                        FindVmixWndCtx ctx;
                        EnumWindows(EnumVmixWindowsProc, reinterpret_cast<LPARAM>(&ctx));
                        if (!ctx.hInputSelect) break;
                    }
                    Sleep(250);
                }
            }
            else {
                out_status = step_status;
                break;
            }
        }
        if (ok_count > 0) {
            out_status = L"Status: Mounted " + std::to_wstring(ok_count) + L" / " +
                std::to_wstring(targets.size()) + L" checked camera(s) into vMix!";
        }
        return ok_count;
    }

    int BatchReviewFillNodesInVmix(
        HWND helper_main_wnd, UINT dpi,
        const std::vector<lumen_desktop::DiscoveredNodeInfo>& targets,
        const std::atomic<bool>& cancel_flag,
        HWND& last_auto_filled_dialog,
        std::function<void(const std::wstring&)> on_progress,
        std::wstring& out_status) {

        if (targets.empty()) {
            out_status = L"Status: No checked cameras to fill.";
            return 0;
        }

        int filled_count = 0;
        for (size_t i = 0; i < targets.size(); ++i) {
            if (cancel_flag.load()) {
                out_status = L"Status: Review fill stopped (" + std::to_wstring(filled_count) +
                    L" / " + std::to_wstring(targets.size()) + L" filled).";
                return filled_count;
            }

            int before_non_blank = QueryVmixNonBlankInputCount();
            std::wstring step_status;
            if (!AutoFillVmixInputSelectForTarget(
                helper_main_wnd, dpi, targets[i].ip, targets[i].srt_port, targets[i].latency_ms,
                true, false, last_auto_filled_dialog, step_status)) {
                out_status = step_status;
                return filled_count;
            }

            filled_count++;
            if (i + 1 >= targets.size()) {
                out_status = (targets.size() > 1)
                    ? (L"Status: Filled camera " + std::to_wstring(filled_count) + L"/" +
                        std::to_wstring(targets.size()) + L" (" + Utf8ToWide(targets[i].ip) +
                        L") - review & click OK in vMix to finish.")
                    : step_status;
                return filled_count;
            }

            if (on_progress) {
                std::wstring name = Utf8ToWide(lumen_desktop::FormatNodeShortName(targets[i]));
                std::wstring msg = L"Status: Review [" + std::to_wstring(i + 1) + L"/" +
                    std::to_wstring(targets.size()) + L"] " + name + L" (" + Utf8ToWide(targets[i].ip) +
                    L") - click OK in vMix to load next phone...";
                on_progress(msg);
            }

            // 等待用户在 vMix 审核并关闭当前 Input Select 对话框
            while (!cancel_flag.load()) {
                Sleep(150);
                FindVmixWndCtx ctx;
                EnumWindows(EnumVmixWindowsProc, reinterpret_cast<LPARAM>(&ctx));
                if (!ctx.hInputSelect) {
                    break;
                }
            }

            if (cancel_flag.load()) {
                out_status = L"Status: Review fill stopped (" + std::to_wstring(filled_count) +
                    L" / " + std::to_wstring(targets.size()) + L" filled).";
                return filled_count;
            }

            // 校验非 Blank 真实输入数量是否增加，区分 OK（继续弹下一台）与 Cancel（自动停止队列）
            if (before_non_blank >= 0) {
                bool input_added = false;
                for (int probe = 0; probe < 10 && !cancel_flag.load(); ++probe) {
                    Sleep(150);
                    int after_non_blank = QueryVmixNonBlankInputCount();
                    if (after_non_blank < 0 || after_non_blank > before_non_blank) {
                        input_added = true;
                        break;
                    }
                }
                if (!input_added) {
                    out_status = L"Status: Review stopped after camera " + std::to_wstring(i + 1) +
                        L" (vMix dialog was cancelled).";
                    return filled_count;
                }
            }
            else {
                Sleep(250);
            }
        }

        return filled_count;
    }

    void StartVmixTallyBridge(std::function<void(std::string& ip, int& http_port)> get_active_target) {
        if (g_tally_running.exchange(true)) return;
        g_tally_thread = std::thread([get_active_target]() {
            while (g_tally_running.load()) {
                std::string ip;
                int http_port = 8080;
                get_active_target(ip, http_port);
                if (ip.empty()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                    continue;
                }

                SOCKET tcp_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if (tcp_sock != INVALID_SOCKET) {
                    DWORD timeout = 1000;
                    setsockopt(tcp_sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
                    sockaddr_in vmix_addr{};
                    vmix_addr.sin_family = AF_INET;
                    vmix_addr.sin_port = htons(8099);
                    inet_pton(AF_INET, "127.0.0.1", &vmix_addr.sin_addr);

                    if (connect(tcp_sock, reinterpret_cast<sockaddr*>(&vmix_addr), sizeof(vmix_addr)) == 0) {
                        const char* sub = "SUBSCRIBE TALLY\r\n";
                        send(tcp_sock, sub, static_cast<int>(strlen(sub)), 0);
                        char buf[256];
                        while (g_tally_running.load()) {
                            int n = recv(tcp_sock, buf, sizeof(buf) - 1, 0);
                            if (n == 0) break;
                            if (n < 0) {
                                if (WSAGetLastError() == WSAETIMEDOUT) continue;
                                break;
                            }
                            buf[n] = '\0';
                            if (const char* p = strstr(buf, "TALLY OK ")) {
                                p += 9;
                                const char* state = strchr(p, '1') ? "program" : (strchr(p, '2') ? "preview" : "off");
                                std::string cur_ip;
                                int cur_http = 8080;
                                get_active_target(cur_ip, cur_http);
                                lumen_desktop::SendTallyToPhoneAsync(cur_ip, cur_http, state);
                            }
                        }
                    }
                    closesocket(tcp_sock);
                }
                for (int i = 0; i < 20 && g_tally_running.load(); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            }
            });
    }

    void StopVmixTallyBridge() {
        g_tally_running.store(false);
        if (g_tally_thread.joinable()) g_tally_thread.join();
    }

} // namespace lumen_helper