#pragma once

#include "disk_types.h"
#include <cstdint>
#include <string>
#include <vector>

struct sqlite3;

namespace disk_chronicle {

class HistoryStore {
public:
    HistoryStore() = default;
    ~HistoryStore();

    HistoryStore(const HistoryStore&) = delete;
    HistoryStore& operator=(const HistoryStore&) = delete;

    // Open or create SQLite database at dbPath (UTF-8 path, creates parent directory if needed)
    bool Open(const std::wstring& dbPath, std::string& outError);
    void Close();
    bool IsOpen() const { return db_ != nullptr; }
    std::wstring DbPath() const { return dbPath_; }

    bool SaveSnapshot(const DiskSnapshot& snap, int64_t* outSnapshotId, std::string& outError);
    bool DeleteSnapshot(int64_t snapshotId, std::string& outError);
    bool DeleteDisk(const std::string& diskUid, std::string& outError);

    std::vector<DiskRecord> ListDisks();
    std::vector<DiskSnapshot> LoadSnapshotsForDisk(const std::string& diskUid);
    std::optional<DiskSnapshot> LoadSnapshotById(int64_t snapshotId);

private:
    bool InitSchema(std::string& outError);
    void LoadMetricsForSnapshot(DiskSnapshot& snap);
    void LoadRawAttrsForSnapshot(DiskSnapshot& snap);

    sqlite3* db_ = nullptr;
    std::wstring dbPath_;
};

// Pure analytics / history comparison functions
std::string GetOffsetDateString(int64_t baseEpochSec, int dayOffset);

bool FindTodayVsYesterdayPair(const std::vector<DiskSnapshot>& ascSnapshots,
                              const std::string& todayDate,
                              const std::string& yesterdayDate,
                              int& outBaseIdx,
                              int& outTargetIdx);

bool FindDefaultComparisonPair(const std::vector<DiskSnapshot>& ascSnapshots,
                               const std::string& todayDate,
                               const std::string& yesterdayDate,
                               int& outBaseIdx,
                               int& outTargetIdx,
                               std::string& outModeLabel);

SnapshotDiff ComputeSnapshotDiff(const DiskSnapshot& base, const DiskSnapshot& target);

std::vector<ChartMetricOption> GetAvailableChartMetrics(const std::vector<DiskSnapshot>& ascSnapshots);

std::vector<TimeSeriesPoint> BuildTimeSeries(const std::vector<DiskSnapshot>& ascSnapshots,
                                             const std::string& metricKey,
                                             bool filterToRange,
                                             int64_t rangeStart,
                                             int64_t rangeEnd);

} // namespace disk_chronicle
