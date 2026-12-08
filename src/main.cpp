#define WIN32_LEAN_AND_MEAN
#include "disk_analyzer.h"
#include "disk_scanner.h"
#include "gui_app.h"
#include "history_store.h"

#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <cstring>
#include <ctime>
#include <iostream>
#include <string>
#include <vector>

namespace {

void AttachConsoleIfNeeded() {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD ftype = (hOut && hOut != INVALID_HANDLE_VALUE) ? GetFileType(hOut) : FILE_TYPE_UNKNOWN;
    if (ftype == FILE_TYPE_UNKNOWN) {
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            FILE* fpOut = nullptr;
            FILE* fpErr = nullptr;
            freopen_s(&fpOut, "CONOUT$", "w", stdout);
            freopen_s(&fpErr, "CONOUT$", "w", stderr);
        }
    }
    SetConsoleOutputCP(CP_UTF8);
}

void WriteStdoutUtf8(const std::string& text) {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut && hOut != INVALID_HANDLE_VALUE && GetFileType(hOut) != FILE_TYPE_UNKNOWN) {
        DWORD written = 0;
        WriteFile(hOut, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    } else {
        std::fwrite(text.data(), 1, text.size(), stdout);
        std::fflush(stdout);
    }
}

void WriteStderrUtf8(const std::string& text) {
    HANDLE hErr = GetStdHandle(STD_ERROR_HANDLE);
    if (hErr && hErr != INVALID_HANDLE_VALUE && GetFileType(hErr) != FILE_TYPE_UNKNOWN) {
        DWORD written = 0;
        WriteFile(hErr, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    } else {
        std::fwrite(text.data(), 1, text.size(), stderr);
        std::fflush(stderr);
    }
}

bool WriteUtf8TextFile(const std::wstring& path, const std::string& content) {
    FILE* fp = _wfopen(path.c_str(), L"wb");
    if (!fp) return false;
    const unsigned char bom[3] = {0xEF, 0xBB, 0xBF};
    bool ok = (std::fwrite(bom, 1, 3, fp) == 3) &&
              (content.empty() || std::fwrite(content.data(), 1, content.size(), fp) == content.size());
    std::fclose(fp);
    return ok;
}

std::wstring QuoteArg(const std::wstring& arg) {
    if (arg.find_first_of(L" \t\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    for (wchar_t c : arg) {
        if (c == L'"') out += L"\\\"";
        else out.push_back(c);
    }
    out += L"\"";
    return out;
}

int RunHeadlessMode(bool jsonOut, bool saveCache, bool exportLog,
                    const std::wstring& appDir, const std::wstring& cacheDbPath) {
    AttachConsoleIfNeeded();

    disk_chronicle::ScanReport rep = disk_chronicle::ScanAllDisks();

    int exitCode = 0;
    int savedCount = 0;
    int skippedUnreadable = 0;
    std::string cacheErr;
    if (saveCache) {
        disk_chronicle::HistoryStore store;
        if (store.Open(cacheDbPath, cacheErr)) {
            for (auto& d : rep.disks) {
                if (!d.smartReadable) {
                    ++skippedUnreadable;
                    continue;
                }
                int64_t sid = 0;
                std::string err;
                if (store.SaveSnapshot(d, &sid, err)) {
                    d.snapshotId = sid;
                    ++savedCount;
                } else {
                    cacheErr = err;
                }
            }
        }
        if (!cacheErr.empty()) {
            exitCode = 2;
        } else if (savedCount == 0) {
            exitCode = 3;
        }
    }

    bool logWriteFailed = false;
    if (exportLog) {
        std::string reportText = disk_chronicle::FormatTextReport(rep.disks, rep.scanTimeStr);
        std::time_t tt = static_cast<std::time_t>(rep.scanTime);
        struct tm localTm = {};
        char tag[32] = "report";
        if (localtime_s(&localTm, &tt) == 0) {
            std::strftime(tag, sizeof(tag), "%Y%m%d_%H%M%S", &localTm);
        }
        std::wstring tsLog = appDir + L"\\DiskChronicle_" + disk_chronicle::Utf8ToWide(tag) + L".log";
        std::wstring latestLog = appDir + L"\\DiskChronicle.log";
        if (!WriteUtf8TextFile(tsLog, reportText) || !WriteUtf8TextFile(latestLog, reportText)) {
            logWriteFailed = true;
            if (exitCode == 0) exitCode = 2;
        }
    }

    if (jsonOut) {
        WriteStdoutUtf8(disk_chronicle::FormatSnapshotsJson(rep.disks, rep.isAdmin));
        if (!cacheErr.empty()) {
            WriteStderrUtf8("[ERROR] 本地缓存写入失败: " + cacheErr + "\n");
        } else if (saveCache && savedCount == 0) {
            WriteStderrUtf8("[WARN] 本次扫描无可读 SMART 快照写入缓存。\n");
        }
        if (logWriteFailed) {
            WriteStderrUtf8("[ERROR] 导出日志文件写入失败。\n");
        }
    } else {
        std::string out = disk_chronicle::FormatTextReport(rep.disks, rep.scanTimeStr);
        if (!rep.isAdmin) {
            out += "[提示] 当前为普通用户权限，部分 SATA/USB 透传读取可能受限。\n";
        }
        if (saveCache) {
            if (!cacheErr.empty()) {
                out += "[ERROR] 本地缓存写入失败: " + cacheErr + "\n";
            } else if (savedCount == 0) {
                out += "[WARN] 未保存任何快照（所有磁盘均读取受限或未检测到物理盘）。\n";
            } else if (skippedUnreadable > 0) {
                out += "[OK] 已保存 " + std::to_string(savedCount) + " 条有效快照至: " +
                       disk_chronicle::WideToUtf8(cacheDbPath) + "（已跳过 " + std::to_string(skippedUnreadable) + " 块读取受限磁盘）\n";
            } else {
                out += "[OK] 已保存 " + std::to_string(savedCount) + " 条快照至本地缓存: " + disk_chronicle::WideToUtf8(cacheDbPath) + "\n";
            }
        }
        if (logWriteFailed) {
            out += "[ERROR] 导出日志文件失败，请检查目录写入权限。\n";
        }
        WriteStdoutUtf8(out);
    }
    return exitCode;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    bool modeCli = false;
    bool modeJson = false;
    bool modeSnapshot = false;
    bool exportLog = false;
    bool noElevate = false;
    bool noAutoSave = false;
    bool showHelp = false;
    bool openAbout = false;
    int initialTab = 0;
    std::wstring customDbPath;
    std::wstring forwardedArgs;
    std::wstring relaunchArgs;

    auto appendArg = [](std::wstring& dst, const std::wstring& token) {
        if (!dst.empty()) dst += L" ";
        dst += QuoteArg(token);
    };

    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        appendArg(forwardedArgs, a);
        if (a != L"--no-elevate") {
            appendArg(relaunchArgs, a);
        }

        if (a == L"--cli") modeCli = true;
        else if (a == L"--json") { modeCli = true; modeJson = true; }
        else if (a == L"--snapshot") { modeCli = true; modeSnapshot = true; }
        else if (a == L"--export-log") { exportLog = true; }
        else if (a == L"--no-elevate") { noElevate = true; }
        else if (a == L"--no-auto-save") { noAutoSave = true; }
        else if (a == L"--about") { openAbout = true; }
        else if (a == L"--help" || a == L"-h") { showHelp = true; }
        else if (a == L"--db" && i + 1 < argc) {
            customDbPath = argv[++i];
            appendArg(forwardedArgs, customDbPath);
            appendArg(relaunchArgs, customDbPath);
        }
        else if (a == L"--tab" && i + 1 < argc) {
            std::wstring tv = argv[++i];
            appendArg(forwardedArgs, tv);
            appendArg(relaunchArgs, tv);
            initialTab = _wtoi(tv.c_str());
        }
    }
    if (argv) LocalFree(argv);

    if (showHelp) {
        AttachConsoleIfNeeded();
        WriteStdoutUtf8(
            "DiskChronicle - 硬盘健康检测与历史趋势对比工具\n"
            "用法:\n"
            "  DiskChronicle.exe                 启动图形界面（默认自动扫描并写入同目录缓存）\n"
            "  DiskChronicle.exe --no-elevate    不弹出 UAC 提权提示，直接以当前权限启动\n"
            "  DiskChronicle.exe --no-auto-save  启动界面但不自动写入本次快照\n"
            "  DiskChronicle.exe --snapshot      无界面静默扫描并将有效快照保存到 cache\\history.db\n"
            "  DiskChronicle.exe --json          无界面只读扫描并以 JSON 格式输出到标准输出\n"
            "  DiskChronicle.exe --cli           无界面只读扫描并输出中文文本报告（不写缓存）\n"
            "  DiskChronicle.exe --export-log    同时导出 DiskChronicle_*.log 与 DiskChronicle.log\n"
            "  DiskChronicle.exe --db <path>     指定自定义 SQLite 缓存文件路径\n");
        return 0;
    }

    std::wstring appDir = disk_chronicle::GetExecutableDirectory();
    std::wstring dbPath = customDbPath.empty() ? (appDir + L"\\cache\\history.db") : customDbPath;

    if (modeCli) {
        bool saveCache = modeSnapshot && !noAutoSave;
        return RunHeadlessMode(modeJson, saveCache, exportLog, appDir, dbPath);
    }

    // GUI Mode: try UAC elevation once unless --no-elevate is specified
    bool isAdmin = disk_chronicle::IsProcessElevated();
    if (!isAdmin && !noElevate) {
        if (disk_chronicle::RelaunchAsAdmin(forwardedArgs)) {
            return 0;
        }
        // User declined UAC: continue gracefully in unprivileged mode with clear UI prompt
    }

    disk_chronicle::GuiLaunchOptions opts;
    opts.isAdmin = disk_chronicle::IsProcessElevated();
    opts.autoScanOnStart = true;
    opts.autoSaveOnStart = !noAutoSave;
    opts.initialTab = initialTab;
    opts.openAboutOnStart = openAbout;
    opts.appDir = appDir;
    opts.cacheDbPath = dbPath;
    opts.relaunchArgs = relaunchArgs;
    return disk_chronicle::RunGuiApp(opts);
}
