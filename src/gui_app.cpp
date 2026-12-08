#define WIN32_LEAN_AND_MEAN
#include "gui_app.h"
#include "disk_analyzer.h"
#include "disk_scanner.h"
#include "history_store.h"

#include <windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <shellapi.h>

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include "implot.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace disk_chronicle {

namespace {

// DirectX 11 state
ID3D11Device* g_pd3dDevice = nullptr;
ID3D11DeviceContext* g_pd3dDeviceContext = nullptr;
IDXGISwapChain* g_pSwapChain = nullptr;
ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;
UINT g_resizeWidth = 0;
UINT g_resizeHeight = 0;
bool g_swapChainOccluded = false;
float g_windowDpiScale = 1.0f;

void CreateRenderTarget() {
    ID3D11Texture2D* pBackBuffer = nullptr;
    if (SUCCEEDED(g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer))) && pBackBuffer) {
        g_pd3dDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_mainRenderTargetView);
        pBackBuffer->Release();
    }
}

void CleanupRenderTarget() {
    if (g_mainRenderTargetView) {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

bool CreateDeviceD3D(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 0;
    sd.BufferDesc.Height = 0;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    UINT createDeviceFlags = 0;
    D3D_FEATURE_LEVEL featureLevel;
    const D3D_FEATURE_LEVEL featureLevelArray[2] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    HRESULT res = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, createDeviceFlags,
        featureLevelArray, 2, D3D11_SDK_VERSION, &sd,
        &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    if (FAILED(res)) {
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        res = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, createDeviceFlags,
            featureLevelArray, 2, D3D11_SDK_VERSION, &sd,
            &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    }
    if (res == DXGI_ERROR_UNSUPPORTED) {
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        res = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, createDeviceFlags,
            featureLevelArray, 2, D3D11_SDK_VERSION, &sd,
            &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    }
    if (FAILED(res)) return false;

    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) {
        return TRUE;
    }
    switch (msg) {
        case WM_GETMINMAXINFO: {
            MINMAXINFO* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            if (mmi) {
                LONG screenW = static_cast<LONG>(GetSystemMetrics(SM_CXSCREEN));
                LONG screenH = static_cast<LONG>(GetSystemMetrics(SM_CYSCREEN));
                LONG minW = static_cast<LONG>(840.0f * g_windowDpiScale);
                LONG minH = static_cast<LONG>(540.0f * g_windowDpiScale);
                if (screenW > 320 && minW > screenW - 32) minW = screenW - 32;
                if (screenH > 240 && minH > screenH - 32) minH = screenH - 32;
                mmi->ptMinTrackSize.x = minW;
                mmi->ptMinTrackSize.y = minH;
            }
            return 0;
        }
        case WM_SIZE:
            if (wParam == SIZE_MINIMIZED) return 0;
            g_resizeWidth = static_cast<UINT>(LOWORD(lParam));
            g_resizeHeight = static_cast<UINT>(HIWORD(lParam));
            return 0;
        case WM_SYSCOMMAND:
            if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
            break;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

void ApplyTitleBarTheme(HWND hWnd, bool darkMode) {
    BOOL val = darkMode ? TRUE : FALSE;
    // DWMWA_USE_IMMERSIVE_DARK_MODE = 20 (Win10 2004+ / Win11)
    DwmSetWindowAttribute(hWnd, 20, &val, sizeof(val));
}

struct ThemePalette {
    ImVec4 clearColor;
    ImVec4 cardBg;
    ImVec4 cardBorder;
    ImVec4 textMuted;
    ImVec4 ok;
    ImVec4 caution;
    ImVec4 abnormal;
    ImVec4 info;
    ImVec4 accent;
    ImVec4 markerA;
    ImVec4 markerB;
};

ThemePalette ApplyTheme(bool darkMode, float dpiScale) {
    ImGuiStyle& style = ImGui::GetStyle();
    style = ImGuiStyle();
    if (darkMode) {
        ImGui::StyleColorsDark();
    } else {
        ImGui::StyleColorsLight();
    }

    style.WindowRounding = 0.0f;
    style.ChildRounding = 6.0f;
    style.FrameRounding = 5.0f;
    style.GrabRounding = 4.0f;
    style.TabRounding = 5.0f;
    style.ScrollbarRounding = 6.0f;
    style.WindowPadding = ImVec2(12.0f, 10.0f);
    style.FramePadding = ImVec2(10.0f, 6.0f);
    style.ItemSpacing = ImVec2(8.0f, 7.0f);
    style.CellPadding = ImVec2(8.0f, 5.0f);
    style.FrameBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;

    ThemePalette p;
    if (darkMode) {
        ImVec4* c = style.Colors;
        c[ImGuiCol_WindowBg]        = ImVec4(0.09f, 0.10f, 0.12f, 1.00f);
        c[ImGuiCol_ChildBg]         = ImVec4(0.12f, 0.13f, 0.16f, 1.00f);
        c[ImGuiCol_PopupBg]         = ImVec4(0.14f, 0.15f, 0.19f, 0.98f);
        c[ImGuiCol_Border]          = ImVec4(0.24f, 0.27f, 0.33f, 0.85f);
        c[ImGuiCol_FrameBg]         = ImVec4(0.16f, 0.18f, 0.22f, 1.00f);
        c[ImGuiCol_FrameBgHovered]  = ImVec4(0.22f, 0.25f, 0.31f, 1.00f);
        c[ImGuiCol_FrameBgActive]   = ImVec4(0.25f, 0.30f, 0.38f, 1.00f);
        c[ImGuiCol_Button]          = ImVec4(0.19f, 0.23f, 0.30f, 1.00f);
        c[ImGuiCol_ButtonHovered]   = ImVec4(0.26f, 0.34f, 0.46f, 1.00f);
        c[ImGuiCol_ButtonActive]    = ImVec4(0.21f, 0.40f, 0.62f, 1.00f);
        c[ImGuiCol_Header]          = ImVec4(0.20f, 0.29f, 0.42f, 0.85f);
        c[ImGuiCol_HeaderHovered]   = ImVec4(0.25f, 0.36f, 0.52f, 0.95f);
        c[ImGuiCol_HeaderActive]    = ImVec4(0.28f, 0.42f, 0.60f, 1.00f);
        c[ImGuiCol_Tab]             = ImVec4(0.14f, 0.16f, 0.20f, 1.00f);
        c[ImGuiCol_TabHovered]      = ImVec4(0.24f, 0.34f, 0.49f, 1.00f);
        c[ImGuiCol_TabSelected]     = ImVec4(0.22f, 0.36f, 0.56f, 1.00f);
        c[ImGuiCol_TableHeaderBg]   = ImVec4(0.16f, 0.18f, 0.23f, 1.00f);
        c[ImGuiCol_TableRowBgAlt]   = ImVec4(1.00f, 1.00f, 1.00f, 0.03f);
        c[ImGuiCol_Text]            = ImVec4(0.92f, 0.94f, 0.97f, 1.00f);

        p.clearColor = ImVec4(0.09f, 0.10f, 0.12f, 1.00f);
        p.cardBg     = ImVec4(0.15f, 0.17f, 0.21f, 1.00f);
        p.cardBorder = ImVec4(0.25f, 0.29f, 0.36f, 1.00f);
        p.textMuted  = ImVec4(0.62f, 0.67f, 0.75f, 1.00f);
        p.ok         = ImVec4(0.25f, 0.80f, 0.48f, 1.00f);
        p.caution    = ImVec4(0.96f, 0.72f, 0.24f, 1.00f);
        p.abnormal   = ImVec4(0.95f, 0.34f, 0.34f, 1.00f);
        p.info       = ImVec4(0.42f, 0.72f, 0.98f, 1.00f);
        p.accent     = ImVec4(0.32f, 0.62f, 0.95f, 1.00f);
        p.markerA    = ImVec4(0.30f, 0.72f, 1.00f, 1.00f);
        p.markerB    = ImVec4(0.98f, 0.52f, 0.24f, 1.00f);

        ImPlot::StyleColorsDark();
    } else {
        ImVec4* c = style.Colors;
        c[ImGuiCol_WindowBg]        = ImVec4(0.95f, 0.96f, 0.98f, 1.00f);
        c[ImGuiCol_ChildBg]         = ImVec4(1.00f, 1.00f, 1.00f, 1.00f);
        c[ImGuiCol_Border]          = ImVec4(0.80f, 0.83f, 0.88f, 1.00f);
        c[ImGuiCol_FrameBg]         = ImVec4(0.94f, 0.95f, 0.97f, 1.00f);
        c[ImGuiCol_Button]          = ImVec4(0.90f, 0.92f, 0.96f, 1.00f);
        c[ImGuiCol_ButtonHovered]   = ImVec4(0.82f, 0.88f, 0.96f, 1.00f);
        c[ImGuiCol_ButtonActive]    = ImVec4(0.72f, 0.82f, 0.95f, 1.00f);
        c[ImGuiCol_Header]          = ImVec4(0.84f, 0.90f, 0.98f, 1.00f);
        c[ImGuiCol_HeaderHovered]   = ImVec4(0.76f, 0.85f, 0.97f, 1.00f);
        c[ImGuiCol_Tab]             = ImVec4(0.91f, 0.93f, 0.96f, 1.00f);
        c[ImGuiCol_TabSelected]     = ImVec4(0.78f, 0.87f, 0.98f, 1.00f);
        c[ImGuiCol_TableHeaderBg]   = ImVec4(0.92f, 0.94f, 0.97f, 1.00f);
        c[ImGuiCol_Text]            = ImVec4(0.11f, 0.13f, 0.17f, 1.00f);

        p.clearColor = ImVec4(0.95f, 0.96f, 0.98f, 1.00f);
        p.cardBg     = ImVec4(0.97f, 0.98f, 0.99f, 1.00f);
        p.cardBorder = ImVec4(0.82f, 0.85f, 0.90f, 1.00f);
        p.textMuted  = ImVec4(0.40f, 0.45f, 0.53f, 1.00f);
        p.ok         = ImVec4(0.10f, 0.58f, 0.30f, 1.00f);
        p.caution    = ImVec4(0.80f, 0.48f, 0.02f, 1.00f);
        p.abnormal   = ImVec4(0.82f, 0.16f, 0.16f, 1.00f);
        p.info       = ImVec4(0.12f, 0.45f, 0.82f, 1.00f);
        p.accent     = ImVec4(0.14f, 0.46f, 0.85f, 1.00f);
        p.markerA    = ImVec4(0.10f, 0.48f, 0.88f, 1.00f);
        p.markerB    = ImVec4(0.88f, 0.34f, 0.10f, 1.00f);

        ImPlot::StyleColorsLight();
    }

    style.ScaleAllSizes(dpiScale);
    ImPlotStyle& ps = ImPlot::GetStyle();
    ps.UseLocalTime = true;
    ps.UseISO8601 = true;
    ps.Use24HourClock = true;
    return p;
}

ImVec4 HealthColor(HealthLevel h, const ThemePalette& pal) {
    switch (h) {
        case HealthLevel::Normal: return pal.ok;
        case HealthLevel::Caution: return pal.caution;
        case HealthLevel::Abnormal: return pal.abnormal;
        case HealthLevel::Unreadable: return pal.textMuted;
    }
    return pal.textMuted;
}

ImVec4 SeverityColor(MetricSeverity s, const ThemePalette& pal) {
    switch (s) {
        case MetricSeverity::Normal: return pal.ok;
        case MetricSeverity::Caution: return pal.caution;
        case MetricSeverity::Abnormal: return pal.abnormal;
        case MetricSeverity::Info: return pal.info;
    }
    return pal.info;
}

const char* SeverityLabel(MetricSeverity s) {
    switch (s) {
        case MetricSeverity::Normal: return "正常";
        case MetricSeverity::Caution: return "注意";
        case MetricSeverity::Abnormal: return "异常";
        case MetricSeverity::Info: return "记录";
    }
    return "记录";
}

bool WriteUtf8File(const std::wstring& path, const std::string& content) {
    FILE* fp = _wfopen(path.c_str(), L"wb");
    if (!fp) return false;
    const unsigned char bom[3] = {0xEF, 0xBB, 0xBF};
    bool ok = (fwrite(bom, 1, 3, fp) == 3) &&
              (content.empty() || fwrite(content.data(), 1, content.size(), fp) == content.size());
    fclose(fp);
    return ok;
}

uint64_t GetFileSizeBytes(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    ULARGE_INTEGER uli = {};
    uli.LowPart = fad.nFileSizeLow;
    uli.HighPart = fad.nFileSizeHigh;
    return uli.QuadPart;
}

struct DiskSidebarItem {
    std::string diskUid;
    std::string model;
    std::string driveLetters;
    MediaType mediaType = MediaType::Unknown;
    HealthLevel health = HealthLevel::Unreadable;
    std::optional<int> temperatureC;
    bool online = false;
    int snapshotCount = 0;
    DiskSnapshot liveSnapshot;
};

struct AppState {
    HWND hwnd = nullptr;
    GuiLaunchOptions opts;
    HistoryStore store;
    bool cacheReady = false;
    std::string cacheError;

    bool darkMode = true;
    ThemePalette palette;
    float dpiScale = 1.0f;
    bool usingMiSans = false;
    std::string loadedFontLabel;
    bool openAboutModal = false;

    // Background scan coordination
    std::atomic<bool> scanning{false};
    std::mutex scanMutex;
    bool hasPendingScan = false;
    bool pendingSaveToCache = true;
    ScanReport pendingReport;
    std::thread scanThread;

    // Live + cached combined disk list
    std::vector<DiskSnapshot> liveDisks;
    std::vector<DiskRecord> cachedDisks;
    std::vector<DiskSidebarItem> sidebarItems;
    std::string selectedDiskUid;
    std::string lastScanTimeStr;

    // Selected disk history & comparison state
    std::vector<DiskSnapshot> diskHistory; // ascending by time
    int baseSnapIdx = -1;
    int targetSnapIdx = -1;
    std::string compareModeLabel;
    SnapshotDiff currentDiff;
    bool diffValid = false;

    // Chart & layout state
    std::vector<ChartMetricOption> chartOptions;
    std::string selectedChartKey;
    bool filterChartToCompareRange = false;
    bool autoFitChart = true;
    bool forceFitNextFrame = true;
    bool diffTableCollapsed = false;
    bool sidebarCollapsed = false;

    // Delete confirmation
    int64_t pendingDeleteSnapId = 0;
    std::string pendingDeleteTimeStr;
    bool openDeleteDiskModal = false;

    // Status message toast
    std::string statusMessage;
    bool statusIsError = false;
    double statusExpireTime = 0.0;

    ~AppState() {
        if (scanThread.joinable()) scanThread.join();
    }

    void SetStatus(const std::string& msg, bool isErr = false) {
        statusMessage = msg;
        statusIsError = isErr;
        statusExpireTime = ImGui::GetTime() + 6.0;
    }

    void RecomputeDiff() {
        diffValid = false;
        if (baseSnapIdx >= 0 && baseSnapIdx < static_cast<int>(diskHistory.size()) &&
            targetSnapIdx >= 0 && targetSnapIdx < static_cast<int>(diskHistory.size())) {
            currentDiff = ComputeSnapshotDiff(diskHistory[static_cast<size_t>(baseSnapIdx)],
                                              diskHistory[static_cast<size_t>(targetSnapIdx)]);
            diffValid = true;
        }
        forceFitNextFrame = true;
    }

    void LoadSelectedDiskHistory(bool resetComparePair) {
        diskHistory.clear();
        chartOptions.clear();
        diffValid = false;
        baseSnapIdx = -1;
        targetSnapIdx = -1;
        compareModeLabel.clear();

        if (selectedDiskUid.empty()) return;
        if (cacheReady) {
            diskHistory = store.LoadSnapshotsForDisk(selectedDiskUid);
        }

        // If selected disk is online but cache has no records yet (e.g. refresh without saving or read-only cache)
        if (diskHistory.empty()) {
            for (const auto& s : liveDisks) {
                if (s.diskUid == selectedDiskUid) {
                    diskHistory.push_back(s);
                    break;
                }
            }
        }

        chartOptions = GetAvailableChartMetrics(diskHistory);
        if (!chartOptions.empty()) {
            bool keepKey = false;
            for (const auto& o : chartOptions) {
                if (o.key == selectedChartKey) {
                    keepKey = true;
                    break;
                }
            }
            if (!keepKey) {
                selectedChartKey = chartOptions[0].key;
            }
        } else {
            selectedChartKey.clear();
        }

        if (resetComparePair && !diskHistory.empty()) {
            int64_t now = static_cast<int64_t>(std::time(nullptr));
            std::string today = GetOffsetDateString(now, 0);
            std::string yesterday = GetOffsetDateString(now, -1);
            if (FindDefaultComparisonPair(diskHistory, today, yesterday, baseSnapIdx, targetSnapIdx, compareModeLabel)) {
                RecomputeDiff();
            } else {
                targetSnapIdx = static_cast<int>(diskHistory.size()) - 1;
            }
        }
        forceFitNextFrame = true;
    }

    void RebuildSidebar() {
        cachedDisks = cacheReady ? store.ListDisks() : std::vector<DiskRecord>{};
        std::map<std::string, DiskRecord> recMap;
        for (const auto& r : cachedDisks) recMap[r.diskUid] = r;

        sidebarItems.clear();
        std::map<std::string, bool> added;

        // Online disks first
        for (const auto& s : liveDisks) {
            DiskSidebarItem item;
            item.diskUid = s.diskUid;
            item.model = s.model;
            item.driveLetters = s.driveLetters;
            item.mediaType = s.mediaType;
            item.health = s.health;
            item.temperatureC = s.temperatureC;
            item.online = true;
            item.liveSnapshot = s;
            if (auto it = recMap.find(s.diskUid); it != recMap.end()) {
                item.snapshotCount = it->second.snapshotCount;
            }
            sidebarItems.push_back(item);
            added[s.diskUid] = true;
        }

        // Offline disks that have cached history
        for (const auto& r : cachedDisks) {
            if (added[r.diskUid]) continue;
            if (r.snapshotCount <= 0) continue;
            DiskSidebarItem item;
            item.diskUid = r.diskUid;
            item.model = r.model;
            item.mediaType = r.mediaType;
            item.health = HealthLevel::Normal;
            item.online = false;
            item.snapshotCount = r.snapshotCount;
            auto snaps = store.LoadSnapshotsForDisk(r.diskUid);
            if (!snaps.empty()) {
                item.liveSnapshot = snaps.back();
                item.health = snaps.back().health;
                item.temperatureC = snaps.back().temperatureC;
                item.driveLetters = snaps.back().driveLetters;
            }
            sidebarItems.push_back(item);
        }

        // Preserve selection if still valid, else pick first
        bool found = false;
        for (const auto& item : sidebarItems) {
            if (item.diskUid == selectedDiskUid) {
                found = true;
                break;
            }
        }
        if (!found && !sidebarItems.empty()) {
            selectedDiskUid = sidebarItems[0].diskUid;
        }
    }

    void StartScanAsync(bool saveToCache) {
        if (scanning.load()) return;
        if (scanThread.joinable()) scanThread.join();
        scanning.store(true);
        HWND notifyHwnd = hwnd;
        scanThread = std::thread([this, saveToCache, notifyHwnd]() {
            ScanReport rep = ScanAllDisks();
            {
                std::lock_guard<std::mutex> lk(scanMutex);
                pendingReport = std::move(rep);
                pendingSaveToCache = saveToCache;
                hasPendingScan = true;
            }
            if (notifyHwnd) {
                PostMessageW(notifyHwnd, WM_NULL, 0, 0);
            }
        });
    }

    void ConsumePendingScan() {
        ScanReport rep;
        bool save = false;
        {
            std::lock_guard<std::mutex> lk(scanMutex);
            if (!hasPendingScan) return;
            rep = std::move(pendingReport);
            save = pendingSaveToCache;
            hasPendingScan = false;
        }
        scanning.store(false);

        opts.isAdmin = rep.isAdmin;
        lastScanTimeStr = rep.scanTimeStr;
        liveDisks = std::move(rep.disks);

        int savedCount = 0;
        int skippedUnreadable = 0;
        std::string lastErr;
        if (save && cacheReady) {
            for (auto& d : liveDisks) {
                if (!d.smartReadable) {
                    ++skippedUnreadable;
                    continue;
                }
                int64_t sid = 0;
                if (store.SaveSnapshot(d, &sid, lastErr)) {
                    d.snapshotId = sid;
                    ++savedCount;
                }
            }
        }

        RebuildSidebar();
        LoadSelectedDiskHistory(true);

        if (save) {
            if (!cacheReady) {
                SetStatus("扫描完成 (" + std::to_string(liveDisks.size()) + " 块盘)，但本地缓存不可写，未保存历史", true);
            } else if (!lastErr.empty()) {
                SetStatus("扫描完成，部分快照写入失败: " + lastErr, true);
            } else if (savedCount == 0 && skippedUnreadable > 0) {
                SetStatus("检测到 " + std::to_string(skippedUnreadable) + " 块磁盘均读取受限，未写入缓存（如需读取 SATA/USB 请提权运行）", true);
            } else if (skippedUnreadable > 0) {
                SetStatus("扫描完成：已保存 " + std::to_string(savedCount) + " 条有效快照（跳过 " +
                          std::to_string(skippedUnreadable) + " 块读取受限磁盘，不写入空记录）");
            } else {
                SetStatus("扫描完成：检测到 " + std::to_string(liveDisks.size()) + " 块磁盘，已保存 " + std::to_string(savedCount) + " 条历史快照");
            }
        } else {
            SetStatus("实时刷新完成：检测到 " + std::to_string(liveDisks.size()) + " 块磁盘（未写入历史缓存）");
        }
    }

    const DiskSidebarItem* GetSelectedSidebarItem() const {
        for (const auto& item : sidebarItems) {
            if (item.diskUid == selectedDiskUid) return &item;
        }
        return nullptr;
    }
};

void SameLineIfFits(float nextItemOuterWidth, float spacingOverride = -1.0f) {
    float spacing = (spacingOverride >= 0.0f) ? spacingOverride : ImGui::GetStyle().ItemSpacing.x;
    float prevRightX = ImGui::GetItemRectMax().x;
    float limitRightX = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    if (prevRightX + spacing + nextItemOuterWidth <= limitRightX + 0.5f) {
        ImGui::SameLine(0.0f, spacingOverride);
    }
}

float CalcButtonWidth(const char* label) {
    return ImGui::CalcTextSize(label, nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2.0f;
}

float CalcSmallButtonWidth(const char* label) {
    return ImGui::CalcTextSize(label, nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2.0f;
}

void TextColoredWrapped(const ImVec4& col, const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, col);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

void DrawSummaryCard(const char* title, const std::string& value, const std::string& sub,
                     const ImVec4& valueColor, const ThemePalette& pal, float width, float dpiScale) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, pal.cardBg);
    ImGui::PushStyleColor(ImGuiCol_Border, pal.cardBorder);
    ImGui::BeginChild(title, ImVec2(width, 92.0f * dpiScale), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar);
    float innerW = std::max(10.0f, ImGui::GetContentRegionAvail().x);
    bool clipped = (ImGui::CalcTextSize(title).x > innerW) ||
                   (ImGui::CalcTextSize(value.c_str()).x > innerW) ||
                   (!sub.empty() && ImGui::CalcTextSize(sub.c_str()).x > innerW);
    ImGui::TextColored(pal.textMuted, "%s", title);
    ImGui::PushStyleColor(ImGuiCol_Text, valueColor);
    ImGui::TextUnformatted(value.c_str());
    ImGui::PopStyleColor();
    if (!sub.empty()) {
        ImGui::TextColored(pal.textMuted, "%s", sub.c_str());
    }
    bool hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows);
    ImGui::EndChild();
    ImGui::PopStyleColor(2);
    if (clipped && hovered) {
        ImGui::BeginTooltip();
        ImGui::Text("%s: %s", title, value.c_str());
        if (!sub.empty()) {
            ImGui::TextColored(pal.textMuted, "%s", sub.c_str());
        }
        ImGui::EndTooltip();
    }
}

void DrawOverviewTab(const DiskSidebarItem& item, const ThemePalette& pal, float dpiScale) {
    const DiskSnapshot& s = item.liveSnapshot;

    if (!item.online) {
        std::string offlineMsg = "该磁盘当前未连接（已离线），下方展示其最近一次缓存快照：" + s.capturedAtStr;
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(pal.caution.x, pal.caution.y, pal.caution.z, 0.14f));
        ImGui::BeginChild("##offline_banner", ImVec2(-1, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        TextColoredWrapped(pal.caution, offlineMsg.c_str());
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::Spacing();
    }

    // Device identity header (auto-resizes height and wraps lines cleanly in narrow windows)
    ImGui::PushStyleColor(ImGuiCol_ChildBg, pal.cardBg);
    ImGui::BeginChild("##disk_header", ImVec2(-1, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    ImGui::TextUnformatted(s.model.c_str());
    std::string mediaBadge = std::string("[") + MediaTypeToString(s.mediaType) + "]";
    SameLineIfFits(ImGui::CalcTextSize(mediaBadge.c_str()).x + 8.0f * dpiScale);
    ImGui::TextColored(pal.info, "%s", mediaBadge.c_str());
    if (!s.driveLetters.empty()) {
        std::string letterBadge = "盘符: " + s.driveLetters;
        SameLineIfFits(ImGui::CalcTextSize(letterBadge.c_str()).x + 8.0f * dpiScale);
        ImGui::TextColored(pal.ok, "%s", letterBadge.c_str());
    }
    std::string timeBadge = "采集时间: " + s.capturedAtStr;
    SameLineIfFits(ImGui::CalcTextSize(timeBadge.c_str()).x + 8.0f * dpiScale);
    ImGui::TextColored(pal.textMuted, "%s", timeBadge.c_str());

    std::string identLine = "序列号: " + (s.serial.empty() ? std::string("未上报") : s.serial) +
                            (s.serialReliable ? "" : " (不可靠，依赖插槽匹配)") +
                            "   |   固件: " + (s.firmware.empty() ? std::string("-") : s.firmware) +
                            "   |   容量: " + (s.capacityBytes > 0 ? FormatBytesHuman(s.capacityBytes) : std::string("-"));
    TextColoredWrapped(pal.textMuted, identLine.c_str());

    std::string busLine = "接口总线: " + s.busType +
                          "   |   透传通道: " + BridgeProtocolToString(s.protocol) +
                          "   |   设备路径: " + s.devicePath;
    TextColoredWrapped(pal.textMuted, busLine.c_str());
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::Spacing();

    // Unreadable or Alert banners
    if (!s.smartReadable) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(pal.abnormal.x, pal.abnormal.y, pal.abnormal.z, 0.14f));
        ImGui::BeginChild("##unreadable_box", ImVec2(-1, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        ImGui::TextColored(pal.abnormal, "无法读取 SMART 原始数据");
        ImGui::TextWrapped("%s", s.readFailureReason.c_str());
        ImGui::EndChild();
        ImGui::PopStyleColor();
        return;
    }

    if (!s.abnormalReasons.empty() || !s.cautionReasons.empty()) {
        size_t totalAlerts = s.abnormalReasons.size() + s.cautionReasons.size();
        ImVec4 bgTint = !s.abnormalReasons.empty()
                            ? ImVec4(pal.abnormal.x, pal.abnormal.y, pal.abnormal.z, 0.14f)
                            : ImVec4(pal.caution.x, pal.caution.y, pal.caution.z, 0.14f);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, bgTint);
        if (totalAlerts <= 5) {
            ImGui::BeginChild("##alerts_box", ImVec2(-1, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        } else {
            ImGui::BeginChild("##alerts_box", ImVec2(-1, 140.0f * dpiScale), ImGuiChildFlags_Borders);
        }
        for (const auto& r : s.abnormalReasons) {
            std::string line = "[异常] " + r;
            TextColoredWrapped(pal.abnormal, line.c_str());
        }
        for (const auto& r : s.cautionReasons) {
            std::string line = "[注意] " + r;
            TextColoredWrapped(pal.caution, line.c_str());
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::Spacing();
    }

    // 7 Key Counter Summary Cards (guarantee minimum readable card width before packing 7 per row)
    float availW = ImGui::GetContentRegionAvail().x;
    float spacing = ImGui::GetStyle().ItemSpacing.x;
    float minCardW = 158.0f * dpiScale;
    int cardCols = 1;
    if (availW >= 7.0f * minCardW + 6.0f * spacing) cardCols = 7;
    else if (availW >= 4.0f * minCardW + 3.0f * spacing) cardCols = 4;
    else if (availW >= 3.0f * minCardW + 2.0f * spacing) cardCols = 3;
    else if (availW >= 2.0f * minCardW + spacing) cardCols = 2;
    float cardW = (availW - spacing * static_cast<float>(cardCols - 1)) / static_cast<float>(cardCols);

    std::string tempStr = s.temperatureC.has_value() ? (std::to_string(*s.temperatureC) + " °C") : "不支持";
    ImVec4 tempCol = s.temperatureC.has_value() ? pal.ok : pal.textMuted;
    for (const auto& m : s.metrics) {
        if (m.key == "temperature_c" && m.supported) {
            tempCol = (m.severity == MetricSeverity::Info) ? pal.ok : SeverityColor(m.severity, pal);
            break;
        }
    }

    std::string pohStr = s.powerOnHours.has_value() ? (std::to_string(*s.powerOnHours) + " 小时") : "不支持";
    std::string pohSub = s.powerOnHours.has_value()
                             ? ("约 " + std::to_string(*s.powerOnHours / 24) + " 天")
                             : "";

    std::string pwrStr = s.powerCycles.has_value() ? (std::to_string(*s.powerCycles) + " 次") : "不支持";
    std::string pwrSub = s.startStopCount.has_value()
                             ? ("启停(04): " + std::to_string(*s.startStopCount))
                             : "通电循环";

    std::string unsafeStr = s.unsafeShutdowns.has_value() ? (std::to_string(*s.unsafeShutdowns) + " 次") : "不支持";
    ImVec4 unsafeCol = s.unsafeShutdowns.has_value() ? pal.info : pal.textMuted;

    std::string warnStr = "未查询";
    std::string warnSub = "";
    ImVec4 warnCol = pal.textMuted;
    if (s.criticalWarning.has_value()) {
        if (*s.criticalWarning == 0) {
            warnStr = "0 (正常)";
            warnSub = "无警告标志";
            warnCol = pal.ok;
        } else {
            if (s.mediaType == MediaType::NvmeSsd) {
                char hb[16];
                std::snprintf(hb, sizeof(hb), "0x%02X 告警", *s.criticalWarning);
                warnStr = hb;
            } else {
                warnStr = "触发告警";
            }
            warnSub = "请检查下方详情";
            warnCol = pal.abnormal;
        }
    }

    std::string lifeOrWriteTitle = "剩余寿命 / 写入";
    std::string lifeOrWriteVal = "-";
    std::string lifeOrWriteSub = "";
    ImVec4 lifeCol = pal.info;
    if (s.lifeLeftPct.has_value()) {
        lifeOrWriteVal = "剩余 " + std::to_string(*s.lifeLeftPct) + "%";
        lifeCol = (*s.lifeLeftPct <= 10) ? pal.abnormal : ((*s.lifeLeftPct <= 20) ? pal.caution : pal.ok);
        if (s.writeBytes.has_value()) {
            lifeOrWriteSub = "写 " + FormatBytesHuman(*s.writeBytes);
        }
    } else if (s.loadUnloadCycles.has_value()) {
        lifeOrWriteTitle = "磁头加载/卸载";
        lifeOrWriteVal = std::to_string(*s.loadUnloadCycles) + " 次";
        lifeOrWriteSub = "属性 C1";
        lifeCol = (*s.loadUnloadCycles >= 600000) ? pal.abnormal : ((*s.loadUnloadCycles >= 300000) ? pal.caution : pal.ok);
    } else if (s.reallocatedSectors.has_value()) {
        lifeOrWriteTitle = "重映射扇区";
        lifeOrWriteVal = std::to_string(*s.reallocatedSectors) + " 个";
        lifeOrWriteSub = "属性 05";
        lifeCol = (*s.reallocatedSectors > 0) ? pal.abnormal : pal.ok;
    }

    struct CardDef {
        const char* title;
        std::string val;
        std::string sub;
        ImVec4 col;
    };
    CardDef cards[7] = {
        {"健康状态", HealthLevelToString(s.health), s.busType, HealthColor(s.health, pal)},
        {"当前温度", tempStr, (s.mediaType == MediaType::NvmeSsd) ? "复合温度" : "传感器", tempCol},
        {"通电时间", pohStr, pohSub, s.powerOnHours.has_value() ? pal.info : pal.textMuted},
        {"通电/启停", pwrStr, pwrSub, s.powerCycles.has_value() ? pal.info : pal.textMuted},
        {"不安全关机", unsafeStr, "异常断电计数", unsafeCol},
        {"严重警告标志", warnStr, warnSub, warnCol},
        {lifeOrWriteTitle.c_str(), lifeOrWriteVal, lifeOrWriteSub, lifeCol}
    };

    for (int i = 0; i < 7; ++i) {
        if (i > 0 && (i % cardCols) != 0) ImGui::SameLine();
        DrawSummaryCard(cards[i].title, cards[i].val, cards[i].sub, cards[i].col, pal, cardW, dpiScale);
    }

    ImGui::Spacing();

    // Detailed Metrics Table (wrap long names/values/notes so non-maximized windows show all content completely)
    ImGui::TextUnformatted("全部监控指标明细");
    ImGuiTableFlags tblFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                               ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp;
    bool showNormCol = (s.mediaType != MediaType::NvmeSsd);
    int numCols = showNormCol ? 6 : 5;
    if (ImGui::BeginTable("##metrics_table", numCols, tblFlags)) {
        ImGui::TableSetupColumn("代码", ImGuiTableColumnFlags_WidthFixed, 48.0f * dpiScale);
        ImGui::TableSetupColumn("指标名称", ImGuiTableColumnFlags_WidthStretch, 2.35f);
        ImGui::TableSetupColumn("当前数值", ImGuiTableColumnFlags_WidthStretch, 1.60f);
        if (showNormCol) {
            ImGui::TableSetupColumn("当前/最差/阈值", ImGuiTableColumnFlags_WidthFixed, 112.0f * dpiScale);
        }
        ImGui::TableSetupColumn("状态", ImGuiTableColumnFlags_WidthFixed, 54.0f * dpiScale);
        ImGui::TableSetupColumn("说明", ImGuiTableColumnFlags_WidthStretch, 2.25f);
        ImGui::TableHeadersRow();

        for (const auto& m : s.metrics) {
            ImGui::TableNextRow();
            int col = 0;
            ImGui::TableSetColumnIndex(col++);
            ImGui::TextColored(pal.textMuted, "[%s]", m.code.c_str());

            ImGui::TableSetColumnIndex(col++);
            ImGui::TextWrapped("%s", m.label.c_str());

            ImGui::TableSetColumnIndex(col++);
            if (!m.supported) {
                TextColoredWrapped(pal.textMuted, m.displayValue.c_str());
            } else if (m.severity == MetricSeverity::Abnormal || m.severity == MetricSeverity::Caution) {
                TextColoredWrapped(SeverityColor(m.severity, pal), m.displayValue.c_str());
            } else {
                ImGui::TextWrapped("%s", m.displayValue.c_str());
            }

            if (showNormCol) {
                ImGui::TableSetColumnIndex(col++);
                if (m.currentNorm >= 0) {
                    if (m.thresholdNorm >= 0) {
                        ImGui::Text("%d / %d / %d", m.currentNorm, m.worstNorm, m.thresholdNorm);
                    } else {
                        ImGui::Text("%d / %d / -", m.currentNorm, m.worstNorm);
                    }
                } else {
                    ImGui::TextColored(pal.textMuted, "-");
                }
            }

            ImGui::TableSetColumnIndex(col++);
            if (!m.supported) {
                ImGui::TextColored(pal.textMuted, "不支持");
            } else {
                ImGui::TextColored(SeverityColor(m.severity, pal), "%s", SeverityLabel(m.severity));
            }

            ImGui::TableSetColumnIndex(col++);
            TextColoredWrapped(pal.textMuted, m.note.c_str());
        }
        ImGui::EndTable();
    }

    // Collapsible Raw SMART table for ATA drives
    if (!s.rawAttrs.empty()) {
        ImGui::Spacing();
        if (ImGui::CollapsingHeader("查看原始 ATA SMART 属性表 (全部上报项)")) {
            if (ImGui::BeginTable("##raw_smart_table", 7, tblFlags)) {
                ImGui::TableSetupColumn("ID", ImGuiTableColumnFlags_WidthFixed, 42.0f * dpiScale);
                ImGui::TableSetupColumn("属性名称", ImGuiTableColumnFlags_WidthStretch, 2.35f);
                ImGui::TableSetupColumn("类型", ImGuiTableColumnFlags_WidthFixed, 72.0f * dpiScale);
                ImGui::TableSetupColumn("当前值", ImGuiTableColumnFlags_WidthFixed, 56.0f * dpiScale);
                ImGui::TableSetupColumn("最差值", ImGuiTableColumnFlags_WidthFixed, 56.0f * dpiScale);
                ImGui::TableSetupColumn("阈值", ImGuiTableColumnFlags_WidthFixed, 52.0f * dpiScale);
                ImGui::TableSetupColumn("原始值 (Hex / Dec)", ImGuiTableColumnFlags_WidthStretch, 1.85f);
                ImGui::TableHeadersRow();

                for (const auto& ra : s.rawAttrs) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::Text("%02X", static_cast<unsigned int>(ra.id));
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextWrapped("%s", ra.name.c_str());
                    ImGui::TableSetColumnIndex(2);
                    bool preFail = (ra.flags & 0x0001) != 0;
                    ImGui::TextColored(preFail ? pal.caution : pal.textMuted, "%s", preFail ? "Pre-Fail" : "Old-Age");
                    ImGui::TableSetColumnIndex(3);
                    bool breached = ra.hasThreshold && ra.threshold > 0 && ra.current <= ra.threshold;
                    if (breached) ImGui::TextColored(pal.abnormal, "%u", ra.current);
                    else ImGui::Text("%u", ra.current);
                    ImGui::TableSetColumnIndex(4);
                    ImGui::Text("%u", ra.worst);
                    ImGui::TableSetColumnIndex(5);
                    if (ra.hasThreshold) ImGui::Text("%u", ra.threshold);
                    else ImGui::TextColored(pal.textMuted, "-");
                    ImGui::TableSetColumnIndex(6);
                    char rawBuf[64];
                    std::snprintf(rawBuf, sizeof(rawBuf), "0x%012llX (%llu)",
                                  static_cast<unsigned long long>(ra.raw48),
                                  static_cast<unsigned long long>(ra.raw48));
                    ImGui::TextWrapped("%s", rawBuf);
                }
                ImGui::EndTable();
            }
        }
    }
}

void DrawCompareAndChartTab(AppState& app) {
    const ThemePalette& pal = app.palette;
    const float dpiScale = app.dpiScale;

    if (app.diskHistory.empty()) {
        ImGui::TextColored(pal.textMuted, "该磁盘暂无历史缓存记录，请先点击顶部【扫描并记录】。");
        return;
    }

    std::vector<int> readableIdx;
    readableIdx.reserve(app.diskHistory.size());
    for (int i = 0; i < static_cast<int>(app.diskHistory.size()); ++i) {
        if (app.diskHistory[static_cast<size_t>(i)].smartReadable) {
            readableIdx.push_back(i);
        }
    }

    // 1. Quick comparison preset bar (flow-wraps automatically in narrow windows)
    int64_t now = static_cast<int64_t>(std::time(nullptr));
    std::string today = GetOffsetDateString(now, 0);
    std::string yesterday = GetOffsetDateString(now, -1);

    if (ImGui::Button("今天 vs 昨天")) {
        int b = -1, t = -1;
        if (FindTodayVsYesterdayPair(app.diskHistory, today, yesterday, b, t)) {
            app.baseSnapIdx = b;
            app.targetSnapIdx = t;
            app.compareModeLabel = "今天 vs 昨天";
            app.RecomputeDiff();
        } else {
            app.SetStatus("缓存中缺少今天 (" + today + ") 或昨天 (" + yesterday + ") 的有效记录，请从下方下拉框手动选择任意两条历史快照", true);
        }
    }
    SameLineIfFits(CalcButtonWidth("最新 vs 上一检测日"));
    if (ImGui::Button("最新 vs 上一检测日")) {
        if (readableIdx.size() >= 2) {
            int latest = readableIdx.back();
            const std::string& lDate = app.diskHistory[static_cast<size_t>(latest)].captureDate;
            int prev = -1;
            for (int k = static_cast<int>(readableIdx.size()) - 2; k >= 0; --k) {
                int cand = readableIdx[static_cast<size_t>(k)];
                if (app.diskHistory[static_cast<size_t>(cand)].captureDate != lDate) {
                    prev = cand;
                    break;
                }
            }
            if (prev >= 0) {
                app.baseSnapIdx = prev;
                app.targetSnapIdx = latest;
                app.compareModeLabel = "最新 vs 上一检测日";
                app.RecomputeDiff();
            } else {
                app.SetStatus("所有有效历史快照都在同一天 (" + lDate + ")，无法跨日对比", true);
            }
        }
    }
    SameLineIfFits(CalcButtonWidth("最新 vs 上一次"));
    if (ImGui::Button("最新 vs 上一次")) {
        if (readableIdx.size() >= 2) {
            app.baseSnapIdx = readableIdx[readableIdx.size() - 2];
            app.targetSnapIdx = readableIdx.back();
            app.compareModeLabel = "最新 vs 上一次扫描";
            app.RecomputeDiff();
        }
    }
    SameLineIfFits(CalcButtonWidth("最早 vs 最新"));
    if (ImGui::Button("最早 vs 最新")) {
        if (readableIdx.size() >= 2) {
            app.baseSnapIdx = readableIdx.front();
            app.targetSnapIdx = readableIdx.back();
            app.compareModeLabel = "最早 vs 最新";
            app.RecomputeDiff();
        }
    }
    SameLineIfFits(CalcButtonWidth("交换 A / B"));
    if (ImGui::Button("交换 A / B")) {
        if (app.baseSnapIdx >= 0 && app.targetSnapIdx >= 0) {
            std::swap(app.baseSnapIdx, app.targetSnapIdx);
            app.compareModeLabel = "自定义对比";
            app.RecomputeDiff();
        }
    }

    if (!app.compareModeLabel.empty()) {
        std::string modeTxt = "当前模式: " + app.compareModeLabel;
        SameLineIfFits(ImGui::CalcTextSize(modeTxt.c_str()).x + 12.0f * dpiScale);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(pal.info, "%s", modeTxt.c_str());
    }

    // 2. Snapshot A & B dropdown selectors (side-by-side when wide, stacked cleanly when narrow)
    auto formatSnapLabel = [&](int idx) -> std::string {
        if (idx < 0 || idx >= static_cast<int>(app.diskHistory.size())) return "未选择";
        const auto& s = app.diskHistory[static_cast<size_t>(idx)];
        return "#" + std::to_string(s.snapshotId) + "  " + s.capturedAtStr + "  [" + HealthLevelToString(s.health) + "]";
    };

    float totalRowW = ImGui::GetContentRegionAvail().x;
    float spacingX = ImGui::GetStyle().ItemSpacing.x;
    float lblAW = ImGui::CalcTextSize("基线快照 A:").x;
    float lblBW = ImGui::CalcTextSize("目标快照 B:").x;
    bool sideBySideCombos = (totalRowW >= 690.0f * dpiScale);
    float comboWA = sideBySideCombos
                        ? std::max(180.0f * dpiScale, (totalRowW - lblAW - lblBW - spacingX * 4.0f) * 0.5f)
                        : std::max(180.0f * dpiScale, totalRowW - lblAW - spacingX);
    float comboWB = sideBySideCombos
                        ? comboWA
                        : std::max(180.0f * dpiScale, totalRowW - lblBW - spacingX);

    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(pal.markerA, "基线快照 A:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(comboWA);
    std::string labelA = formatSnapLabel(app.baseSnapIdx);
    if (ImGui::BeginCombo("##snapA", labelA.c_str())) {
        for (int i = static_cast<int>(app.diskHistory.size()) - 1; i >= 0; --i) {
            std::string opt = formatSnapLabel(i);
            bool selected = (i == app.baseSnapIdx);
            if (ImGui::Selectable(opt.c_str(), selected)) {
                app.baseSnapIdx = i;
                app.compareModeLabel = "自定义对比";
                app.RecomputeDiff();
            }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    if (sideBySideCombos) {
        ImGui::SameLine(0.0f, spacingX * 2.0f);
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(pal.markerB, "目标快照 B:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(comboWB);
    std::string labelB = formatSnapLabel(app.targetSnapIdx);
    if (ImGui::BeginCombo("##snapB", labelB.c_str())) {
        for (int i = static_cast<int>(app.diskHistory.size()) - 1; i >= 0; --i) {
            std::string opt = formatSnapLabel(i);
            bool selected = (i == app.targetSnapIdx);
            if (ImGui::Selectable(opt.c_str(), selected)) {
                app.targetSnapIdx = i;
                app.compareModeLabel = "自定义对比";
                app.RecomputeDiff();
            }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    if (app.diffValid) {
        double hrs = app.currentDiff.elapsedHours;
        char intervalBuf[192];
        std::snprintf(intervalBuf, sizeof(intervalBuf),
                      "对比间隔：%.2f 小时（约 %.2f 天）  |  该磁盘总历史记录：%zu 条",
                      hrs, hrs / 24.0, app.diskHistory.size());
        TextColoredWrapped(pal.textMuted, intervalBuf);
    } else if (app.diskHistory.size() < 2) {
        TextColoredWrapped(pal.caution, "当前仅有 1 条历史快照；再次扫描（例如明天或数小时后）即可生成双快照差值对比与多点趋势折线图。");
    }

    // Highlight changes summary
    if (app.diffValid && !app.currentDiff.highlights.empty()) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(pal.caution.x, pal.caution.y, pal.caution.z, 0.13f));
        if (app.currentDiff.highlights.size() <= 4) {
            ImGui::BeginChild("##diff_highlights", ImVec2(-1, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        } else {
            ImGui::BeginChild("##diff_highlights", ImVec2(-1, 100.0f * dpiScale), ImGuiChildFlags_Borders);
        }
        for (const auto& hl : app.currentDiff.highlights) {
            std::string line = "变化提示: " + hl;
            TextColoredWrapped(pal.caution, line.c_str());
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    ImGui::Spacing();

    // 3. Interactive Line Chart (ImPlot)
    if (!app.chartOptions.empty()) {
        const ChartMetricOption* activeOpt = nullptr;
        for (const auto& o : app.chartOptions) {
            if (o.key == app.selectedChartKey) {
                activeOpt = &o;
                break;
            }
        }
        if (!activeOpt) activeOpt = &app.chartOptions[0];

        int64_t rangeStart = 0, rangeEnd = 0;
        bool useRange = app.filterChartToCompareRange && app.diffValid;
        if (useRange) {
            rangeStart = app.currentDiff.baseTime;
            rangeEnd = app.currentDiff.targetTime;
        }
        auto pts = BuildTimeSeries(app.diskHistory, activeOpt->key, useRange, rangeStart, rangeEnd);

        std::vector<double> xs, ys;
        xs.reserve(pts.size());
        ys.reserve(pts.size());

        bool hasPointA = false, hasPointB = false;
        double ax = 0, ay = 0, bx = 0, by = 0;
        double yMin = 0.0, yMax = 0.0;
        for (size_t i = 0; i < pts.size(); ++i) {
            double x = static_cast<double>(pts[i].timestamp);
            double y = pts[i].value;
            xs.push_back(x);
            ys.push_back(y);
            if (i == 0) { yMin = yMax = y; }
            else { yMin = std::min(yMin, y); yMax = std::max(yMax, y); }

            if (app.diffValid) {
                if (pts[i].snapshotId == app.currentDiff.baseSnapshotId) {
                    hasPointA = true; ax = x; ay = y;
                }
                if (pts[i].snapshotId == app.currentDiff.targetSnapshotId) {
                    hasPointB = true; bx = x; by = y;
                }
            }
        }

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("趋势折线图指标:");
        ImGui::SameLine();
        float metricComboW = std::min(310.0f * dpiScale, std::max(170.0f * dpiScale, ImGui::GetContentRegionAvail().x));
        ImGui::SetNextItemWidth(metricComboW);
        if (ImGui::BeginCombo("##chart_metric", activeOpt->label.c_str())) {
            for (const auto& o : app.chartOptions) {
                bool sel = (o.key == activeOpt->key);
                if (ImGui::Selectable(o.label.c_str(), sel)) {
                    app.selectedChartKey = o.key;
                    app.forceFitNextFrame = true;
                }
                if (sel) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }

        float chkW = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x + ImGui::CalcTextSize("仅显示 A~B 区间").x;
        SameLineIfFits(chkW);
        if (ImGui::Checkbox("仅显示 A~B 区间", &app.filterChartToCompareRange)) {
            app.forceFitNextFrame = true;
        }
        SameLineIfFits(CalcButtonWidth("重置视图"));
        if (ImGui::Button("重置视图")) {
            app.forceFitNextFrame = true;
        }
        if (app.diffValid) {
            const char* toggleDiffLbl = app.diffTableCollapsed ? "展开对比明细" : "收起对比明细";
            SameLineIfFits(CalcButtonWidth(toggleDiffLbl));
            if (ImGui::Button(toggleDiffLbl)) {
                app.diffTableCollapsed = !app.diffTableCollapsed;
            }
        }
        if (hasPointA && hasPointB) {
            char deltaBadge[128];
            std::snprintf(deltaBadge, sizeof(deltaBadge), "A→B 差值: %+.2f %s", by - ay, activeOpt->unit.c_str());
            SameLineIfFits(ImGui::CalcTextSize(deltaBadge).x + 8.0f * dpiScale);
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(pal.info, "%s", deltaBadge);
        }

        // Quick metric buttons (flow-wrap across lines so narrow windows never clip buttons)
        int shownQuick = 0;
        for (const auto& o : app.chartOptions) {
            if (shownQuick >= 10) break;
            std::string shortLbl = o.label;
            size_t lp = shortLbl.find(" (");
            if (lp != std::string::npos) shortLbl = shortLbl.substr(0, lp);
            if (shownQuick > 0) {
                SameLineIfFits(CalcSmallButtonWidth(shortLbl.c_str()));
            }
            bool isSel = (o.key == activeOpt->key);
            if (isSel) {
                ImGui::PushStyleColor(ImGuiCol_Button, pal.accent);
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
            }
            if (ImGui::SmallButton(shortLbl.c_str())) {
                app.selectedChartKey = o.key;
                app.forceFitNextFrame = true;
            }
            if (isSel) ImGui::PopStyleColor(2);
            ++shownQuick;
        }

        float availY = ImGui::GetContentRegionAvail().y;
        float plotH = 230.0f * dpiScale;
        if (!app.diffValid) {
            plotH = std::max(210.0f * dpiScale, availY);
        } else if (app.diffTableCollapsed) {
            float collapsedBarH = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y * 2.0f + 4.0f * dpiScale;
            plotH = std::max(210.0f * dpiScale, availY - collapsedBarH);
        } else if (availY >= 360.0f * dpiScale) {
            plotH = availY * 0.46f;
        } else {
            plotH = 195.0f * dpiScale;
        }
        std::string yAxisLabel = activeOpt->unit.empty() ? "数值" : ("数值 (" + activeOpt->unit + ")");

        if (ImPlot::BeginPlot("##history_trend_plot", ImVec2(-1, plotH))) {
            ImPlot::SetupAxes("时间", yAxisLabel.c_str(), ImPlotAxisFlags_None, ImPlotAxisFlags_None);
            ImPlot::SetupAxisScale(ImAxis_X1, ImPlotScale_Time);
            ImPlot::SetupLegend(ImPlotLocation_North, ImPlotLegendFlags_Horizontal | ImPlotLegendFlags_Outside);

            // X 轴缩放与拖动边界：最小跨度 1 分钟，最大跨度 1 年（366 天），最多放到按年拖动，禁止无限缩放
            constexpr double kMinTimeZoomSec = 60.0;
            constexpr double kMaxTimeZoomSec = 366.0 * 86400.0;
            double anchorMinX = xs.empty() ? static_cast<double>(now) : xs.front();
            double anchorMaxX = xs.empty() ? static_cast<double>(now) : xs.back();
            double xLimitMin = std::max(0.0, anchorMinX - kMaxTimeZoomSec);
            double xLimitMax = std::min(32503680000.0, anchorMaxX + kMaxTimeZoomSec);
            ImPlot::SetupAxisLimitsConstraints(ImAxis_X1, xLimitMin, xLimitMax);
            ImPlot::SetupAxisZoomConstraints(ImAxis_X1, kMinTimeZoomSec, kMaxTimeZoomSec);

            // Y 轴同步限制缩放与拖动范围，防止滚轮缩放时纵轴无限发散
            double ySpan = yMax - yMin;
            double yPad = (ySpan < 1e-6) ? std::max(1.0, std::fabs(yMax) * 0.15) : ySpan * 0.15;
            double yFitLo = yMin - yPad;
            if (yMin >= 0.0 && yFitLo < 0.0) yFitLo = 0.0;
            double yFitHi = yMax + yPad;
            if (yFitHi <= yFitLo) yFitHi = yFitLo + 1.0;

            double baseYSpan = std::max(1.0, yFitHi - yFitLo);
            double minYZoom = std::max(0.2, baseYSpan * 0.05);
            double maxYZoom = std::max({baseYSpan * 6.0, std::fabs(yMax) * 2.0, 10.0});
            double yLimitMin = (yMin >= 0.0) ? (-maxYZoom * 0.15) : (yFitLo - maxYZoom);
            double yLimitMax = yFitHi + maxYZoom;
            ImPlot::SetupAxisLimitsConstraints(ImAxis_Y1, yLimitMin, yLimitMax);
            ImPlot::SetupAxisZoomConstraints(ImAxis_Y1, minYZoom, maxYZoom);

            if (app.forceFitNextFrame && !xs.empty()) {
                double xMin = xs.front();
                double xMax = xs.back();
                double rawXSpan = xMax - xMin;
                double xPad = (rawXSpan < 120.0) ? 3600.0 : rawXSpan * 0.08;
                double fitXMin = xMin - xPad;
                double fitXMax = xMax + xPad;
                if (fitXMax - fitXMin > kMaxTimeZoomSec) {
                    double focusRight = (hasPointA && hasPointB) ? std::max(ax, bx) : xMax;
                    fitXMax = std::min(xLimitMax, focusRight + std::min(xPad, 14.0 * 86400.0));
                    fitXMin = std::max(xLimitMin, fitXMax - kMaxTimeZoomSec);
                } else if (fitXMax - fitXMin < kMinTimeZoomSec) {
                    double mid = 0.5 * (fitXMin + fitXMax);
                    fitXMin = mid - 0.5 * kMinTimeZoomSec;
                    fitXMax = mid + 0.5 * kMinTimeZoomSec;
                }
                ImPlot::SetupAxisLimits(ImAxis_X1, fitXMin, fitXMax, ImGuiCond_Always);
                ImPlot::SetupAxisLimits(ImAxis_Y1, yFitLo, yFitHi, ImGuiCond_Always);
                app.forceFitNextFrame = false;
            }

            if (!xs.empty()) {
                ImPlotSpec lineSpec;
                lineSpec.LineColor = pal.accent;
                lineSpec.LineWeight = 2.4f;
                lineSpec.Marker = ImPlotMarker_Circle;
                lineSpec.MarkerSize = 4.5f;
                lineSpec.MarkerFillColor = pal.accent;
                lineSpec.MarkerLineColor = pal.accent;
                ImPlot::PlotLine(activeOpt->label.c_str(), xs.data(), ys.data(), static_cast<int>(xs.size()), lineSpec);

                if (hasPointA) {
                    ImPlotSpec infA;
                    infA.LineColor = pal.markerA;
                    infA.LineWeight = 1.5f;
                    infA.Flags = ImPlotItemFlags_NoLegend | ImPlotItemFlags_NoFit;
                    ImPlot::PlotInfLines("##lineA", &ax, 1, infA);

                    ImPlotSpec ptA;
                    ptA.Marker = ImPlotMarker_Diamond;
                    ptA.MarkerSize = 7.5f;
                    ptA.MarkerFillColor = pal.markerA;
                    ptA.MarkerLineColor = pal.markerA;
                    ptA.LineWeight = 2.0f;
                    ImPlot::PlotScatter("基线 A", &ax, &ay, 1, ptA);
                }
                if (hasPointB) {
                    ImPlotSpec infB;
                    infB.LineColor = pal.markerB;
                    infB.LineWeight = 1.5f;
                    infB.Flags = ImPlotItemFlags_NoLegend | ImPlotItemFlags_NoFit;
                    ImPlot::PlotInfLines("##lineB", &bx, 1, infB);

                    ImPlotSpec ptB;
                    ptB.Marker = ImPlotMarker_Square;
                    ptB.MarkerSize = 7.5f;
                    ptB.MarkerFillColor = pal.markerB;
                    ptB.MarkerLineColor = pal.markerB;
                    ptB.LineWeight = 2.0f;
                    ImPlot::PlotScatter("目标 B", &bx, &by, 1, ptB);
                }

                // Nearest-point hover tooltip
                if (ImPlot::IsPlotHovered()) {
                    ImPlotPoint mouse = ImPlot::GetPlotMousePos();
                    size_t bestIdx = 0;
                    double bestDist = std::fabs(xs[0] - mouse.x);
                    for (size_t i = 1; i < xs.size(); ++i) {
                        double d = std::fabs(xs[i] - mouse.x);
                        if (d < bestDist) {
                            bestDist = d;
                            bestIdx = i;
                        }
                    }
                    ImGui::BeginTooltip();
                    ImGui::Text("时间: %s", pts[bestIdx].timeStr.c_str());
                    ImGui::Text("数值: %.2f %s", pts[bestIdx].value, activeOpt->unit.c_str());
                    if (hasPointA && pts[bestIdx].snapshotId == app.currentDiff.baseSnapshotId) {
                        ImGui::TextColored(pal.markerA, "[当前基线快照 A]");
                    }
                    if (hasPointB && pts[bestIdx].snapshotId == app.currentDiff.targetSnapshotId) {
                        ImGui::TextColored(pal.markerB, "[当前目标快照 B]");
                    }
                    ImGui::EndTooltip();
                }
            }
            ImPlot::EndPlot();
        }
    }

    ImGui::Spacing();

    // 4. Collapsible Snapshot A vs B Diff Table
    if (app.diffValid) {
        std::string diffHdr = "双快照指标对比明细（A: " + app.currentDiff.baseTimeStr +
                              "  →  B: " + app.currentDiff.targetTimeStr +
                              "，共 " + std::to_string(app.currentDiff.items.size()) + " 项）###DiffDetailHeader";
        ImGui::SetNextItemOpen(!app.diffTableCollapsed, ImGuiCond_Always);
        bool diffOpen = ImGui::CollapsingHeader(diffHdr.c_str());
        app.diffTableCollapsed = !diffOpen;

        if (diffOpen) {
            float tblAvailW = ImGui::GetContentRegionAvail().x;
            float tblAvailY = std::max(175.0f * dpiScale, ImGui::GetContentRegionAvail().y);
            float minDiffW = 680.0f * dpiScale;
            bool needScrollX = (tblAvailW < minDiffW);
            ImGuiTableFlags tblFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                       ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
                                       ImGuiTableFlags_SizingStretchProp;
            if (needScrollX) {
                tblFlags |= ImGuiTableFlags_ScrollX;
            }
            if (ImGui::BeginTable("##diff_table", 7, tblFlags, ImVec2(-1.0f, tblAvailY), needScrollX ? minDiffW : 0.0f)) {
                ImGui::TableSetupScrollFreeze(needScrollX ? 1 : 0, 1);
                ImGui::TableSetupColumn("代码", ImGuiTableColumnFlags_WidthFixed, 48.0f * dpiScale);
                ImGui::TableSetupColumn("指标名称", ImGuiTableColumnFlags_WidthStretch, 2.05f);
                ImGui::TableSetupColumn("基线 A", ImGuiTableColumnFlags_WidthStretch, 1.30f);
                ImGui::TableSetupColumn("目标 B", ImGuiTableColumnFlags_WidthStretch, 1.30f);
                ImGui::TableSetupColumn("变化量 Δ", ImGuiTableColumnFlags_WidthStretch, 1.05f);
                ImGui::TableSetupColumn("折算日均", ImGuiTableColumnFlags_WidthStretch, 1.05f);
                ImGui::TableSetupColumn("变化判断", ImGuiTableColumnFlags_WidthStretch, 1.80f);
                ImGui::TableHeadersRow();

                for (const auto& d : app.currentDiff.items) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextColored(pal.textMuted, "[%s]", d.code.c_str());

                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextWrapped("%s", d.label.c_str());

                    ImGui::TableSetColumnIndex(2);
                    TextColoredWrapped(d.hasBase ? ImGui::GetStyleColorVec4(ImGuiCol_Text) : pal.textMuted,
                                       d.baseDisplay.c_str());

                    ImGui::TableSetColumnIndex(3);
                    TextColoredWrapped(d.hasTarget ? ImGui::GetStyleColorVec4(ImGuiCol_Text) : pal.textMuted,
                                       d.targetDisplay.c_str());

                    ImGui::TableSetColumnIndex(4);
                    ImVec4 deltaCol = pal.textMuted;
                    if (d.hasBase && d.hasTarget) {
                        if (d.changeSeverity == MetricSeverity::Abnormal) deltaCol = pal.abnormal;
                        else if (d.changeSeverity == MetricSeverity::Caution) deltaCol = pal.caution;
                        else if (std::fabs(d.delta) > 1e-9) deltaCol = pal.info;
                        else deltaCol = pal.ok;
                    }
                    TextColoredWrapped(deltaCol, d.deltaDisplay.c_str());

                    ImGui::TableSetColumnIndex(5);
                    TextColoredWrapped(pal.textMuted, d.dailyRateDisplay.c_str());

                    ImGui::TableSetColumnIndex(6);
                    TextColoredWrapped(SeverityColor(d.changeSeverity, pal), d.assessment.c_str());
                }
                ImGui::EndTable();
            }
        }
    }
}

void DrawCacheManagerTab(AppState& app) {
    const ThemePalette& pal = app.palette;
    const float dpiScale = app.dpiScale;

    std::string dbPathUtf8 = WideToUtf8(app.opts.cacheDbPath);
    uint64_t dbSize = GetFileSizeBytes(app.opts.cacheDbPath);
    ImGui::TextWrapped("缓存数据库路径: %s", dbPathUtf8.c_str());
    char cacheStatsBuf[256];
    std::snprintf(cacheStatsBuf, sizeof(cacheStatsBuf),
                  "文件大小: %s  |  已缓存磁盘数: %zu  |  当前磁盘快照数: %zu",
                  FormatBytesHuman(dbSize).c_str(), app.cachedDisks.size(), app.diskHistory.size());
    ImGui::TextColored(pal.textMuted, "%s", cacheStatsBuf);

    if (!app.cacheReady) {
        TextColoredWrapped(pal.abnormal, ("缓存状态异常: " + app.cacheError).c_str());
        return;
    }

    bool hasPersistedSnaps = false;
    for (const auto& s : app.diskHistory) {
        if (s.snapshotId > 0) {
            hasPersistedSnaps = true;
            break;
        }
    }
    if (!app.selectedDiskUid.empty() && hasPersistedSnaps) {
        SameLineIfFits(CalcSmallButtonWidth("清空当前磁盘全部历史"));
        if (ImGui::SmallButton("清空当前磁盘全部历史")) {
            app.openDeleteDiskModal = true;
        }
    }

    ImGui::Spacing();
    bool openDeleteModal = false;
    float tblAvailW = ImGui::GetContentRegionAvail().x;
    float minHistW = 980.0f * dpiScale;
    bool needScrollX = (tblAvailW < minHistW);
    ImGuiTableFlags tblFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                               ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
                               ImGuiTableFlags_SizingStretchProp;
    if (needScrollX) {
        tblFlags |= ImGuiTableFlags_ScrollX;
    }

    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(6.0f * dpiScale, 5.0f * dpiScale));
    if (ImGui::BeginTable("##history_list_table", 9, tblFlags, ImVec2(-1, -1), needScrollX ? minHistW : 0.0f)) {
        ImGui::TableSetupScrollFreeze(needScrollX ? 1 : 0, 1);
        ImGui::TableSetupColumn("ID", ImGuiTableColumnFlags_WidthFixed, 46.0f * dpiScale);
        ImGui::TableSetupColumn("采集时间", ImGuiTableColumnFlags_WidthFixed, 150.0f * dpiScale);
        ImGui::TableSetupColumn("健康状态", ImGuiTableColumnFlags_WidthFixed, 66.0f * dpiScale);
        ImGui::TableSetupColumn("温度", ImGuiTableColumnFlags_WidthFixed, 54.0f * dpiScale);
        ImGui::TableSetupColumn("通电时间", ImGuiTableColumnFlags_WidthFixed, 76.0f * dpiScale);
        ImGui::TableSetupColumn("通电次数", ImGuiTableColumnFlags_WidthFixed, 70.0f * dpiScale);
        ImGui::TableSetupColumn("不安全关机", ImGuiTableColumnFlags_WidthFixed, 82.0f * dpiScale);
        ImGui::TableSetupColumn("严重警告", ImGuiTableColumnFlags_WidthFixed, 68.0f * dpiScale);
        ImGui::TableSetupColumn("操作", ImGuiTableColumnFlags_WidthStretch, 1.5f);
        ImGui::TableHeadersRow();

        for (int i = static_cast<int>(app.diskHistory.size()) - 1; i >= 0; --i) {
            const auto& s = app.diskHistory[static_cast<size_t>(i)];
            ImGui::PushID(static_cast<int>(s.snapshotId));
            ImGui::TableNextRow();

            ImGui::TableSetColumnIndex(0);
            ImGui::Text("#%lld", static_cast<long long>(s.snapshotId));

            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(s.capturedAtStr.c_str());

            ImGui::TableSetColumnIndex(2);
            ImGui::TextColored(HealthColor(s.health, pal), "%s", HealthLevelToString(s.health));

            ImGui::TableSetColumnIndex(3);
            if (s.temperatureC.has_value()) ImGui::Text("%d °C", *s.temperatureC);
            else ImGui::TextColored(pal.textMuted, "-");

            ImGui::TableSetColumnIndex(4);
            if (s.powerOnHours.has_value()) ImGui::Text("%llu h", static_cast<unsigned long long>(*s.powerOnHours));
            else ImGui::TextColored(pal.textMuted, "-");

            ImGui::TableSetColumnIndex(5);
            if (s.powerCycles.has_value()) ImGui::Text("%llu", static_cast<unsigned long long>(*s.powerCycles));
            else ImGui::TextColored(pal.textMuted, "-");

            ImGui::TableSetColumnIndex(6);
            if (s.unsafeShutdowns.has_value()) ImGui::Text("%llu", static_cast<unsigned long long>(*s.unsafeShutdowns));
            else ImGui::TextColored(pal.textMuted, "-");

            ImGui::TableSetColumnIndex(7);
            if (s.criticalWarning.has_value()) {
                if (*s.criticalWarning != 0) ImGui::TextColored(pal.abnormal, "0x%02X", *s.criticalWarning);
                else ImGui::TextColored(pal.ok, "0");
            } else {
                ImGui::TextColored(pal.textMuted, "-");
            }

            ImGui::TableSetColumnIndex(8);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f * dpiScale, 2.0f * dpiScale));
            if (ImGui::SmallButton("设为基线A")) {
                app.baseSnapIdx = i;
                app.compareModeLabel = "自定义对比";
                app.RecomputeDiff();
                app.SetStatus("已将 #" + std::to_string(s.snapshotId) + " 设为对比基线 A");
            }
            SameLineIfFits(CalcSmallButtonWidth("设为目标B"));
            if (ImGui::SmallButton("设为目标B")) {
                app.targetSnapIdx = i;
                app.compareModeLabel = "自定义对比";
                app.RecomputeDiff();
                app.SetStatus("已将 #" + std::to_string(s.snapshotId) + " 设为对比目标 B");
            }
            if (s.snapshotId > 0) {
                SameLineIfFits(CalcSmallButtonWidth("删除"));
                if (ImGui::SmallButton("删除")) {
                    app.pendingDeleteSnapId = s.snapshotId;
                    app.pendingDeleteTimeStr = s.capturedAtStr;
                    openDeleteModal = true;
                }
            }
            ImGui::PopStyleVar();

            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::PopStyleVar();

    if (openDeleteModal) {
        ImGui::OpenPopup("确认删除快照");
    }
    if (ImGui::BeginPopupModal("确认删除快照", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("确认删除历史快照 #%lld (%s)？",
                    static_cast<long long>(app.pendingDeleteSnapId),
                    app.pendingDeleteTimeStr.c_str());
        ImGui::TextColored(pal.textMuted, "该操作仅删除本地缓存中的这一条记录，不可撤销。");
        ImGui::Spacing();
        if (ImGui::Button("确认删除", ImVec2(110.0f * dpiScale, 0))) {
            std::string err;
            if (app.store.DeleteSnapshot(app.pendingDeleteSnapId, err)) {
                app.SetStatus("已删除快照 #" + std::to_string(app.pendingDeleteSnapId));
                app.RebuildSidebar();
                app.LoadSelectedDiskHistory(true);
            } else {
                app.SetStatus("删除失败: " + err, true);
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("取消", ImVec2(90.0f * dpiScale, 0))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (app.openDeleteDiskModal) {
        ImGui::OpenPopup("确认清空磁盘历史");
        app.openDeleteDiskModal = false;
    }
    if (ImGui::BeginPopupModal("确认清空磁盘历史", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const DiskSidebarItem* sel = app.GetSelectedSidebarItem();
        std::string diskName = sel ? sel->model : app.selectedDiskUid;
        ImGui::Text("确认删除磁盘【%s】的全部本地历史快照？", diskName.c_str());
        ImGui::TextColored(pal.textMuted, "若该磁盘当前已拔除，清空后它将从左侧磁盘列表中移除；此操作不可撤销。");
        ImGui::Spacing();
        if (ImGui::Button("确认清空", ImVec2(110.0f * dpiScale, 0))) {
            std::string err;
            std::string targetUid = app.selectedDiskUid;
            if (app.store.DeleteDisk(targetUid, err)) {
                app.SetStatus("已清空磁盘历史记录: " + diskName);
                app.RebuildSidebar();
                app.LoadSelectedDiskHistory(true);
            } else {
                app.SetStatus("清空失败: " + err, true);
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("取消", ImVec2(90.0f * dpiScale, 0))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

constexpr int kResIdMiSansRegular = 101;

struct FontLoadResult {
    bool usingMiSans = false;
    std::string label;
};

bool LoadFontFromWideFile(ImGuiIO& io, const std::wstring& path, float fontSize,
                          const ImFontConfig& baseCfg, const ImWchar* glyphRanges) {
    FILE* fp = _wfopen(path.c_str(), L"rb");
    if (!fp) return false;
    if (std::fseek(fp, 0, SEEK_END) != 0) {
        std::fclose(fp);
        return false;
    }
    long fileSize = std::ftell(fp);
    if (fileSize <= 0 || fileSize > 64 * 1024 * 1024) {
        std::fclose(fp);
        return false;
    }
    std::rewind(fp);

    void* mem = IM_ALLOC(static_cast<size_t>(fileSize));
    if (!mem) {
        std::fclose(fp);
        return false;
    }
    size_t nRead = std::fread(mem, 1, static_cast<size_t>(fileSize), fp);
    std::fclose(fp);
    if (nRead != static_cast<size_t>(fileSize)) {
        IM_FREE(mem);
        return false;
    }

    ImFontConfig cfg = baseCfg;
    cfg.FontDataOwnedByAtlas = true; // Atlas takes ownership and frees via IM_FREE
    if (io.Fonts->AddFontFromMemoryTTF(mem, static_cast<int>(fileSize), fontSize, &cfg, glyphRanges) != nullptr) {
        return true;
    }
    // Note: AddFontFromMemoryTTF only frees on atlas destruction; if it returned nullptr, avoid double-free
    return false;
}

bool LoadFontFromEmbeddedResource(ImGuiIO& io, int resId, float fontSize,
                                  const ImFontConfig& baseCfg, const ImWchar* glyphRanges) {
    HMODULE hMod = GetModuleHandleW(nullptr);
    HRSRC hRes = FindResourceW(hMod, MAKEINTRESOURCEW(resId), RT_RCDATA);
    if (!hRes) return false;
    DWORD resSize = SizeofResource(hMod, hRes);
    if (resSize == 0) return false;
    HGLOBAL hData = LoadResource(hMod, hRes);
    if (!hData) return false;
    void* pData = LockResource(hData);
    if (!pData) return false;

    ImFontConfig cfg = baseCfg;
    cfg.FontDataOwnedByAtlas = false; // Read-only PE resource memory, never free()
    return io.Fonts->AddFontFromMemoryTTF(pData, static_cast<int>(resSize), fontSize, &cfg, glyphRanges) != nullptr;
}

FontLoadResult LoadUiFont(ImGuiIO& io, float dpiScale, const std::wstring& appDir, const std::wstring& cacheDbPath) {
    // Must persist for the lifetime of io.Fonts because ImGui keeps the raw pointer
    static ImVector<ImWchar> ranges;
    ranges.clear();

    ImFontGlyphRangesBuilder builder;
    builder.AddRanges(io.Fonts->GetGlyphRangesDefault());
    if (dpiScale <= 2.25f) {
        // Full ~21000 CJK Unified Ideographs so arbitrary user paths, names, and hardware strings never turn into '?'
        builder.AddRanges(io.Fonts->GetGlyphRangesChineseFull());
        io.Fonts->TexDesiredWidth = (dpiScale > 1.35f) ? 8192 : 4096;
    } else {
        // At extreme >225% DPI scaling, stay safely within D3D10 8192x8192 texture limits
        builder.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
        io.Fonts->TexDesiredWidth = 8192;
    }
    builder.AddText("°±·×÷Δ—•…←↑→↓≤≥、。《》【】（），：；？");
    builder.AddText(WideToUtf8(appDir).c_str());
    builder.AddText(WideToUtf8(cacheDbPath).c_str());
    builder.BuildRanges(&ranges);

    ImFontConfig cfg;
    cfg.OversampleH = 1;
    cfg.OversampleV = 1;
    cfg.PixelSnapH = true;

    float fontSize = std::round(17.5f * dpiScale);
    FontLoadResult res;

    // 1. Local app folder fonts\MiSans-*.ttf (user-supplied official font)
    const wchar_t* localMiSans[] = {
        L"\\fonts\\MiSans-Regular.ttf",
        L"\\fonts\\MiSans-Normal.ttf",
        L"\\fonts\\MiSans-Medium.ttf"
    };
    for (const wchar_t* rel : localMiSans) {
        std::wstring full = appDir + rel;
        if (LoadFontFromWideFile(io, full, fontSize, cfg, ranges.Data)) {
            io.Fonts->Build();
            res.usingMiSans = true;
            res.label = "MiSans (程序目录 fonts)";
            return res;
        }
    }

    // 2. Embedded unmodified official MiSans-Regular.ttf resource
    if (LoadFontFromEmbeddedResource(io, kResIdMiSansRegular, fontSize, cfg, ranges.Data)) {
        io.Fonts->Build();
        res.usingMiSans = true;
        res.label = "MiSans-Regular (内嵌官方字体)";
        return res;
    }

    // 3. System / User installed MiSans
    std::vector<std::wstring> sysMiSans = {
        L"C:\\Windows\\Fonts\\MiSans-Regular.ttf",
        L"C:\\Windows\\Fonts\\MiSans-Normal.ttf",
        L"C:\\Windows\\Fonts\\MiSans-Medium.ttf"
    };
    wchar_t localAppData[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) > 0) {
        std::wstring userFonts = std::wstring(localAppData) + L"\\Microsoft\\Windows\\Fonts\\";
        sysMiSans.push_back(userFonts + L"MiSans-Regular.ttf");
        sysMiSans.push_back(userFonts + L"MiSans-Normal.ttf");
    }
    for (const auto& p : sysMiSans) {
        if (LoadFontFromWideFile(io, p, fontSize, cfg, ranges.Data)) {
            io.Fonts->Build();
            res.usingMiSans = true;
            res.label = "MiSans-Regular (系统已安装)";
            return res;
        }
    }

    // 4. Fallback to system CJK fonts if MiSans is unavailable
    struct FallbackFont {
        const wchar_t* path;
        const char* label;
    };
    const FallbackFont fallbacks[] = {
        {L"C:\\Windows\\Fonts\\msyh.ttc", "微软雅黑 (回退字体)"},
        {L"C:\\Windows\\Fonts\\msyh.ttf", "微软雅黑 (回退字体)"},
        {L"C:\\Windows\\Fonts\\simhei.ttf", "黑体 (回退字体)"},
        {L"C:\\Windows\\Fonts\\simsun.ttc", "宋体 (回退字体)"}
    };
    for (const auto& fb : fallbacks) {
        if (LoadFontFromWideFile(io, fb.path, fontSize, cfg, ranges.Data)) {
            io.Fonts->Build();
            res.usingMiSans = false;
            res.label = fb.label;
            return res;
        }
    }

    io.Fonts->AddFontDefault();
    io.Fonts->Build();
    res.usingMiSans = false;
    res.label = "ImGui 默认字体 (无中文字库)";
    return res;
}

void DrawAboutLicenseModal(AppState& app, HWND hwnd) {
    const ThemePalette& pal = app.palette;
    if (app.openAboutModal) {
        ImGui::OpenPopup("关于与许可声明");
        app.openAboutModal = false;
    }

    ImGui::SetNextWindowSize(ImVec2(640.0f * app.dpiScale, 0.0f), ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("关于与许可声明", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("DiskChronicle - 硬盘健康检测与历史趋势对比工具");
        ImGui::TextColored(pal.textMuted, "单文件本地桌面版（Win32 + DirectX 11 + SQLite 同目录缓存）");
        ImGui::Separator();

        ImGui::TextColored(pal.info, "一、字体使用声明（MiSans）");
        ImGui::TextWrapped(
            "本软件界面使用了小米 MiSans 字体。MiSans 字体知识产权及版权归小米科技有限责任公司所有，"
            "依据《MiSans 字体知识产权许可协议》免费用于个人及商业软件界面。");
        ImGui::TextColored(pal.textMuted, "合规说明：");
        ImGui::BulletText("按协议要求在软件内明确注明使用了 MiSans 字体；");
        ImGui::BulletText("按原样使用官方字体文件，未对字体及其组件进行改编或二次开发；");
        ImGui::BulletText("不单独分发、转售或提供 MiSans 字体原文件下载。");
        ImGui::Text("当前实际加载字体：%s", app.loadedFontLabel.c_str());
        if (ImGui::SmallButton("打开小米 MiSans 官方页面 (hyperos.mi.com/font)")) {
            ShellExecuteW(hwnd, L"open", L"https://hyperos.mi.com/font", nullptr, nullptr, SW_SHOWNORMAL);
        }

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::TextColored(pal.info, "二、软件与第三方组件许可");
        ImGui::BulletText("本软件源代码：MIT License（详见项目 LICENSE 文件）");
        ImGui::BulletText("存储透传协议参考：CrystalDiskInfo（MIT License，hiyohiyo）");
        ImGui::BulletText("桌面界面与图表：Dear ImGui v1.91.9b（MIT）、ImPlot v1.1（MIT）");
        ImGui::BulletText("本地历史缓存：SQLite（Public Domain）");
        ImGui::TextColored(pal.textMuted, "当前缓存路径：%s（%s）",
                           WideToUtf8(app.opts.cacheDbPath).c_str(),
                           app.cacheReady ? "已就绪" : ("不可用: " + app.cacheError).c_str());

        ImGui::Spacing();
        if (ImGui::Button("关闭", ImVec2(100.0f * app.dpiScale, 0.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

} // namespace

int RunGuiApp(const GuiLaunchOptions& options) {
    ImGui_ImplWin32_EnableDpiAwareness();

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"DiskChronicleWndClass";
    RegisterClassExW(&wc);

    int initW = 1280;
    int initH = 820;
    HWND hwnd = CreateWindowW(
        wc.lpszClassName,
        L"DiskChronicle - 硬盘健康检测与历史趋势对比",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, initW, initH,
        nullptr, nullptr, wc.hInstance, nullptr);

    if (!hwnd) {
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    if (!CreateDeviceD3D(hwnd)) {
        CleanupDeviceD3D();
        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    float dpiScale = ImGui_ImplWin32_GetDpiScaleForHwnd(hwnd);
    if (dpiScale < 1.0f) dpiScale = 1.0f;
    g_windowDpiScale = dpiScale;

    RECT workRect = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workRect, 0);
    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (hMon) {
        MONITORINFO mi = {};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            workRect = mi.rcWork;
        }
    }
    int workW = std::max(640, static_cast<int>(workRect.right - workRect.left));
    int workH = std::max(480, static_cast<int>(workRect.bottom - workRect.top));
    int targetW = std::min(static_cast<int>(1320.0f * dpiScale), workW - 24);
    int targetH = std::min(static_cast<int>(820.0f * dpiScale), workH - 24);
    int posX = workRect.left + std::max(0, (workW - targetW) / 2);
    int posY = workRect.top + std::max(0, (workH - targetH) / 2);
    SetWindowPos(hwnd, nullptr, posX, posY, targetW, targetH, SWP_NOZORDER);

    ApplyTitleBarTheme(hwnd, true);
    ShowWindow(hwnd, SW_SHOWDEFAULT);
    UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr; // Do not pollute executable folder with imgui.ini

    FontLoadResult fontRes = LoadUiFont(io, dpiScale, options.appDir, options.cacheDbPath);

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    AppState app;
    app.hwnd = hwnd;
    app.opts = options;
    app.dpiScale = dpiScale;
    app.usingMiSans = fontRes.usingMiSans;
    app.loadedFontLabel = fontRes.label;
    app.openAboutModal = options.openAboutOnStart;
    app.palette = ApplyTheme(app.darkMode, dpiScale);

    std::wstring cacheDirPath = options.appDir + L"\\cache";
    {
        size_t slashPos = options.cacheDbPath.find_last_of(L"\\/");
        if (slashPos != std::wstring::npos && slashPos > 0) {
            cacheDirPath = options.cacheDbPath.substr(0, slashPos);
        }
    }

    app.cacheReady = app.store.Open(options.cacheDbPath, app.cacheError);
    if (!app.cacheReady && !app.cacheError.empty()) {
        app.SetStatus("本地缓存打开失败: " + app.cacheError, true);
    }
    app.RebuildSidebar();
    if (!app.sidebarItems.empty()) {
        app.LoadSelectedDiskHistory(true);
    }

    if (options.autoScanOnStart) {
        app.StartScanAsync(options.autoSaveOnStart);
    }

    bool applyInitialTab = (options.initialTab > 0);
    int renderedFrames = 0;
    int activeFrames = 10;
    bool done = false;
    while (!done) {
        if (!IsIconic(hwnd) && activeFrames <= 0 && !app.scanning.load()) {
            DWORD waitMs = (!app.statusMessage.empty() && ImGui::GetTime() < app.statusExpireTime) ? 100 : 250;
            MsgWaitForMultipleObjects(0, nullptr, FALSE, waitMs, QS_ALLINPUT);
        }

        MSG msg;
        bool sawInputOrWake = false;
        while (PeekMessageW(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) {
                done = true;
            } else if (msg.message != WM_TIMER) {
                sawInputOrWake = true;
            }
        }
        if (done) break;

        if (sawInputOrWake || app.scanning.load() || g_resizeWidth != 0) {
            activeFrames = 8;
        }

        app.ConsumePendingScan();

        // Only throttle when minimized; avoid freezing initial/updated frames when DXGI reports occluded
        if (IsIconic(hwnd)) {
            Sleep(32);
            continue;
        }
        if (g_swapChainOccluded && renderedFrames >= 5 && !app.scanning.load()) {
            Sleep(32);
        }
        g_swapChainOccluded = false;

        if (g_resizeWidth != 0 && g_resizeHeight != 0) {
            CleanupRenderTarget();
            g_pSwapChain->ResizeBuffers(0, g_resizeWidth, g_resizeHeight, DXGI_FORMAT_UNKNOWN, 0);
            g_resizeWidth = 0;
            g_resizeHeight = 0;
            CreateRenderTarget();
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        // Full-viewport root window
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGuiWindowFlags rootFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                                     ImGuiWindowFlags_NoBringToFrontOnFocus;
        ImGui::Begin("##MainRoot", nullptr, rootFlags);

        // ===== Top Action Bar (flow-wraps automatically in non-maximized windows) =====
        bool isScanning = app.scanning.load();
        if (app.sidebarCollapsed) {
            std::string expandLbl = "展开磁盘栏 (" + std::to_string(app.sidebarItems.size()) + ")";
            if (ImGui::Button(expandLbl.c_str())) {
                app.sidebarCollapsed = false;
            }
            if (!app.sidebarItems.empty()) {
                const DiskSidebarItem* curSel = app.GetSelectedSidebarItem();
                std::string curDiskLbl = curSel
                                             ? ((curSel->online ? "" : std::string("[离线] ")) + curSel->model)
                                             : std::string("选择磁盘");
                float diskComboW = std::min(240.0f * dpiScale, std::max(140.0f * dpiScale, ImGui::GetContentRegionAvail().x * 0.28f));
                SameLineIfFits(diskComboW);
                ImGui::SetNextItemWidth(diskComboW);
                if (ImGui::BeginCombo("##top_disk_combo", curDiskLbl.c_str())) {
                    for (const auto& item : app.sidebarItems) {
                        std::string opt = (item.online ? "" : std::string("[离线] ")) + item.model;
                        if (!item.driveLetters.empty()) opt += " (" + item.driveLetters + ")";
                        bool sel = (item.diskUid == app.selectedDiskUid);
                        if (ImGui::Selectable(opt.c_str(), sel)) {
                            if (app.selectedDiskUid != item.diskUid) {
                                app.selectedDiskUid = item.diskUid;
                                app.LoadSelectedDiskHistory(true);
                            }
                        }
                        if (sel) ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }
            }
            SameLineIfFits(CalcButtonWidth("扫描并记录"));
        }

        if (isScanning) ImGui::BeginDisabled();
        if (ImGui::Button("扫描并记录")) {
            app.StartScanAsync(true);
        }
        SameLineIfFits(CalcButtonWidth("仅刷新(不入库)"));
        if (ImGui::Button("仅刷新(不入库)")) {
            app.StartScanAsync(false);
        }
        if (isScanning) ImGui::EndDisabled();

        SameLineIfFits(CalcButtonWidth("导出文本报告"));
        if (ImGui::Button("导出文本报告")) {
            if (app.liveDisks.empty()) {
                app.SetStatus("当前无已扫描磁盘可导出", true);
            } else {
                int64_t nowTs = static_cast<int64_t>(std::time(nullptr));
                std::string dtStr, dStr;
                FormatLocalTimestamp(nowTs, dtStr, dStr);
                const std::string& reportTime = app.lastScanTimeStr.empty() ? dtStr : app.lastScanTimeStr;
                std::string report = FormatTextReport(app.liveDisks, reportTime);

                struct tm localTm = {};
                std::time_t tt = static_cast<std::time_t>(nowTs);
                char fileTag[32] = "report";
                if (localtime_s(&localTm, &tt) == 0) {
                    std::strftime(fileTag, sizeof(fileTag), "%Y%m%d_%H%M%S", &localTm);
                }
                std::wstring tsLog = app.opts.appDir + L"\\DiskChronicle_" + Utf8ToWide(fileTag) + L".log";
                std::wstring latestLog = app.opts.appDir + L"\\DiskChronicle.log";
                bool ok1 = WriteUtf8File(tsLog, report);
                bool ok2 = WriteUtf8File(latestLog, report);
                if (ok1 && ok2) {
                    app.SetStatus("报告已导出至同目录: DiskChronicle_" + std::string(fileTag) + ".log");
                } else {
                    app.SetStatus("报告写入失败，请检查程序所在目录是否可写", true);
                }
            }
        }

        SameLineIfFits(CalcButtonWidth("打开缓存目录"));
        if (ImGui::Button("打开缓存目录")) {
            CreateDirectoryW(cacheDirPath.c_str(), nullptr);
            ShellExecuteW(hwnd, L"open", cacheDirPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }

        const char* themeBtnLbl = app.darkMode ? "切换浅色" : "切换深色";
        SameLineIfFits(CalcButtonWidth(themeBtnLbl));
        if (ImGui::Button(themeBtnLbl)) {
            app.darkMode = !app.darkMode;
            app.palette = ApplyTheme(app.darkMode, app.dpiScale);
            ApplyTitleBarTheme(hwnd, app.darkMode);
        }

        SameLineIfFits(CalcButtonWidth("关于与许可"));
        if (ImGui::Button("关于与许可")) {
            app.openAboutModal = true;
        }

        if (isScanning) {
            const char* scanMsg = "正在扫描物理磁盘与桥接设备...";
            SameLineIfFits(ImGui::CalcTextSize(scanMsg).x + 12.0f * dpiScale);
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(app.palette.info, "%s", scanMsg);
        } else if (!app.opts.isAdmin) {
            const char* userBadge = "[普通用户权限]";
            SameLineIfFits(ImGui::CalcTextSize(userBadge).x + 12.0f * dpiScale);
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(app.palette.caution, "%s", userBadge);
            SameLineIfFits(CalcButtonWidth("以管理员身份重启"));
            if (ImGui::Button("以管理员身份重启")) {
                if (RelaunchAsAdmin(app.opts.relaunchArgs)) {
                    done = true;
                } else {
                    app.SetStatus("管理员提权请求被取消或失败", true);
                }
            }
        } else {
            const char* adminBadge = "[管理员权限]";
            SameLineIfFits(ImGui::CalcTextSize(adminBadge).x + 12.0f * dpiScale);
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(app.palette.ok, "%s", adminBadge);
        }

        if (!app.statusMessage.empty() && ImGui::GetTime() < app.statusExpireTime) {
            TextColoredWrapped(app.statusIsError ? app.palette.abnormal : app.palette.ok,
                               app.statusMessage.c_str());
        }
        ImGui::Separator();

        // ===== Main Split Area: Collapsible/Resizable Left Sidebar + Full-Height Right Workspace =====
        float totalAvailW = ImGui::GetContentRegionAvail().x;
        float mainAreaH = std::max(120.0f * dpiScale, ImGui::GetContentRegionAvail().y);

        if (!app.sidebarCollapsed) {
            float defaultSidebarW = std::clamp(totalAvailW * 0.21f, 215.0f * dpiScale, 285.0f * dpiScale);
            float maxSidebarW = std::max(230.0f * dpiScale, totalAvailW * 0.42f);
            ImGui::SetNextWindowSizeConstraints(ImVec2(185.0f * dpiScale, mainAreaH), ImVec2(maxSidebarW, mainAreaH));
            ImGui::BeginChild("##LeftDiskList", ImVec2(defaultSidebarW, mainAreaH),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeX);

            ImGui::Text("磁盘列表 (%zu)", app.sidebarItems.size());
            float collapseBtnW = CalcSmallButtonWidth("收起");
            SameLineIfFits(collapseBtnW);
            float rightOffset = ImGui::GetContentRegionAvail().x - collapseBtnW;
            if (rightOffset > 0.0f) {
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + rightOffset);
            }
            if (ImGui::SmallButton("收起")) {
                app.sidebarCollapsed = true;
            }
            ImGui::Separator();

            for (size_t i = 0; i < app.sidebarItems.size(); ++i) {
                const auto& item = app.sidebarItems[i];
                bool isSelected = (item.diskUid == app.selectedDiskUid);

                ImGui::PushID(static_cast<int>(i));
                ImVec4 hCol = HealthColor(item.health, app.palette);

                ImGui::PushStyleColor(ImGuiCol_Header, isSelected ? ImGui::GetStyleColorVec4(ImGuiCol_Header) : ImVec4(0, 0, 0, 0));
                std::string itemHeader = std::string(item.online ? "" : "[离线] ") + item.model;
                float selW = std::max(100.0f, ImGui::GetContentRegionAvail().x);
                if (ImGui::Selectable("##disk_sel", isSelected, 0, ImVec2(selW, 54.0f * dpiScale))) {
                    if (app.selectedDiskUid != item.diskUid) {
                        app.selectedDiskUid = item.diskUid;
                        app.LoadSelectedDiskHistory(true);
                    }
                }
                bool itemHovered = ImGui::IsItemHovered();
                ImGui::PopStyleColor();

                ImVec2 rectMin = ImGui::GetItemRectMin();
                ImVec2 rectMax = ImGui::GetItemRectMax();
                ImVec2 afterSelPos = ImGui::GetCursorScreenPos();
                ImDrawList* dl = ImGui::GetWindowDrawList();
                dl->PushClipRect(rectMin, rectMax, true);
                dl->AddCircleFilled(ImVec2(rectMin.x + 10.0f * dpiScale, rectMin.y + 14.0f * dpiScale),
                                    4.5f * dpiScale, ImGui::ColorConvertFloat4ToU32(hCol));
                dl->AddText(ImVec2(rectMin.x + 22.0f * dpiScale, rectMin.y + 4.0f * dpiScale),
                            ImGui::GetColorU32(ImGuiCol_Text), itemHeader.c_str());

                std::ostringstream sub;
                sub << MediaTypeToString(item.mediaType);
                if (!item.driveLetters.empty()) sub << " | " << item.driveLetters;
                if (item.temperatureC.has_value()) sub << " | " << *item.temperatureC << "°C";
                sub << " | " << item.snapshotCount << "条";
                std::string subStr = sub.str();
                dl->AddText(ImVec2(rectMin.x + 22.0f * dpiScale, rectMin.y + 26.0f * dpiScale),
                            ImGui::ColorConvertFloat4ToU32(app.palette.textMuted), subStr.c_str());
                dl->PopClipRect();

                bool headerClipped = (ImGui::CalcTextSize(itemHeader.c_str()).x + 26.0f * dpiScale > selW) ||
                                     (ImGui::CalcTextSize(subStr.c_str()).x + 26.0f * dpiScale > selW);
                if (itemHovered && headerClipped) {
                    ImGui::BeginTooltip();
                    ImGui::TextUnformatted(itemHeader.c_str());
                    ImGui::TextColored(app.palette.textMuted, "%s", subStr.c_str());
                    ImGui::EndTooltip();
                }

                ImGui::SetCursorScreenPos(afterSelPos);
                ImGui::Dummy(ImVec2(0.0f, 0.0f));
                ImGui::PopID();
            }
            ImGui::EndChild();

            ImGui::SameLine();
        }

        // Right Workspace
        ImGui::BeginChild("##RightWorkspace", ImVec2(-1, mainAreaH), ImGuiChildFlags_None);
        const DiskSidebarItem* selItem = app.GetSelectedSidebarItem();
        if (!selItem) {
            if (isScanning) {
                ImGui::TextColored(app.palette.info, "正在扫描磁盘，请稍候...");
            } else {
                ImGui::TextColored(app.palette.textMuted, "未检测到磁盘，点击左上角【扫描并记录】重新检测。");
            }
        } else {
            if (ImGui::BeginTabBar("##MainTabs")) {
                ImGuiTabItemFlags f0 = (applyInitialTab && options.initialTab == 0) ? ImGuiTabItemFlags_SetSelected : 0;
                ImGuiTabItemFlags f1 = (applyInitialTab && options.initialTab == 1) ? ImGuiTabItemFlags_SetSelected : 0;
                ImGuiTabItemFlags f2 = (applyInitialTab && options.initialTab == 2) ? ImGuiTabItemFlags_SetSelected : 0;
                applyInitialTab = false;

                if (ImGui::BeginTabItem("当前快照与全部计数", nullptr, f0)) {
                    ImGui::BeginChild("##OverviewScroll", ImVec2(-1, -1), ImGuiChildFlags_None);
                    DrawOverviewTab(*selItem, app.palette, dpiScale);
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("历史对比与折线图", nullptr, f1)) {
                    ImGui::BeginChild("##CompareScroll", ImVec2(-1, -1), ImGuiChildFlags_None);
                    DrawCompareAndChartTab(app);
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("历史缓存管理", nullptr, f2)) {
                    DrawCacheManagerTab(app);
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
            }
        }
        ImGui::EndChild();

        DrawAboutLicenseModal(app, hwnd);

        ImGui::End();

        // Render
        ImGui::Render();
        const float clearRGBA[4] = {
            app.palette.clearColor.x,
            app.palette.clearColor.y,
            app.palette.clearColor.z,
            app.palette.clearColor.w
        };
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clearRGBA);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        HRESULT hr = g_pSwapChain->Present(1, 0);
        g_swapChainOccluded = (hr == DXGI_STATUS_OCCLUDED);
        ++renderedFrames;
        if (activeFrames > 0) --activeFrames;
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImPlot::DestroyContext();
    ImGui::DestroyContext();

    CleanupDeviceD3D();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return 0;
}

} // namespace disk_chronicle
