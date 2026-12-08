#pragma once

#include <string>

namespace disk_chronicle {

struct GuiLaunchOptions {
    bool isAdmin = false;
    bool autoScanOnStart = true;
    bool autoSaveOnStart = true;
    int initialTab = 0; // 0=Overview, 1=Compare & Chart, 2=Cache Manager
    bool openAboutOnStart = false;
    std::wstring cacheDbPath;
    std::wstring appDir;
    std::wstring relaunchArgs;
};

// Run the Win32 + DX11 + Dear ImGui + ImPlot desktop application
int RunGuiApp(const GuiLaunchOptions& options);

} // namespace disk_chronicle
