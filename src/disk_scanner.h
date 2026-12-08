#pragma once

#include "disk_types.h"
#include <string>
#include <vector>

namespace disk_chronicle {

struct ScanReport {
    bool isAdmin = false;
    int64_t scanTime = 0;
    std::string scanTimeStr;
    std::string scanDate;
    std::vector<DiskSnapshot> disks;
};

bool IsProcessElevated();
bool RelaunchAsAdmin(const std::wstring& extraArgs = L"");
std::wstring GetExecutableDirectory();
std::string WideToUtf8(const std::wstring& ws);
std::wstring Utf8ToWide(const std::string& s);
void FormatLocalTimestamp(int64_t epochSec, std::string& outDateTime, std::string& outDate);

// Scan all physical disks on the system (thread-safe; runs WMI in its own COM scope)
ScanReport ScanAllDisks();

} // namespace disk_chronicle
