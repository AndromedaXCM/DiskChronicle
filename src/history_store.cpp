#define WIN32_LEAN_AND_MEAN
#include "history_store.h"
#include "disk_analyzer.h"
#include "disk_scanner.h"

#include <windows.h>
#include <sqlite3.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>

namespace disk_chronicle {

namespace {

struct ScopedStmt {
    sqlite3_stmt* stmt = nullptr;
    ~ScopedStmt() {
        if (stmt) sqlite3_finalize(stmt);
    }
    ScopedStmt() = default;
    ScopedStmt(const ScopedStmt&) = delete;
    ScopedStmt& operator=(const ScopedStmt&) = delete;
};

bool EnsureParentDirectory(const std::wstring& filePath) {
    size_t pos = filePath.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return true;
    std::wstring dir = filePath.substr(0, pos);
    if (dir.empty()) return true;

    // Create intermediate directories if needed
    for (size_t i = 0; i < dir.size(); ++i) {
        if (dir[i] == L'\\' || dir[i] == L'/') {
            if (i > 0 && dir[i - 1] != L':') {
                std::wstring sub = dir.substr(0, i);
                CreateDirectoryW(sub.c_str(), nullptr);
            }
        }
    }
    if (!CreateDirectoryW(dir.c_str(), nullptr)) {
        DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS) {
            return false;
        }
    }
    return true;
}

bool ExecSql(sqlite3* db, const char* sql, std::string& outError) {
    char* errMsg = nullptr;
    int rc = sqlite3_exec(db, sql, nullptr, nullptr, &errMsg);
    if (rc != SQLITE_OK) {
        outError = errMsg ? errMsg : sqlite3_errmsg(db);
        if (errMsg) sqlite3_free(errMsg);
        return false;
    }
    return true;
}

std::string ColumnText(sqlite3_stmt* stmt, int col) {
    const unsigned char* txt = sqlite3_column_text(stmt, col);
    return txt ? reinterpret_cast<const char*>(txt) : "";
}

std::optional<int> ColumnOptInt(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) return std::nullopt;
    return sqlite3_column_int(stmt, col);
}

std::optional<uint64_t> ColumnOptU64(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) return std::nullopt;
    int64_t v = sqlite3_column_int64(stmt, col);
    return (v < 0) ? 0ULL : static_cast<uint64_t>(v);
}

std::optional<uint32_t> ColumnOptU32(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) return std::nullopt;
    int64_t v = sqlite3_column_int64(stmt, col);
    return (v < 0) ? 0u : static_cast<uint32_t>(v);
}

std::optional<bool> ColumnOptBool(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) return std::nullopt;
    return sqlite3_column_int(stmt, col) != 0;
}

void BindOptInt(sqlite3_stmt* stmt, int idx, const std::optional<int>& v) {
    if (v.has_value()) sqlite3_bind_int(stmt, idx, *v);
    else sqlite3_bind_null(stmt, idx);
}

void BindOptU64(sqlite3_stmt* stmt, int idx, const std::optional<uint64_t>& v) {
    if (v.has_value()) sqlite3_bind_int64(stmt, idx, static_cast<sqlite3_int64>(*v));
    else sqlite3_bind_null(stmt, idx);
}

void BindOptU32(sqlite3_stmt* stmt, int idx, const std::optional<uint32_t>& v) {
    if (v.has_value()) sqlite3_bind_int64(stmt, idx, static_cast<sqlite3_int64>(*v));
    else sqlite3_bind_null(stmt, idx);
}

void BindOptBool(sqlite3_stmt* stmt, int idx, const std::optional<bool>& v) {
    if (v.has_value()) sqlite3_bind_int(stmt, idx, *v ? 1 : 0);
    else sqlite3_bind_null(stmt, idx);
}

std::string JoinReasons(const std::vector<std::string>& items) {
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += "\n";
        out += items[i];
    }
    return out;
}

std::vector<std::string> SplitReasons(const std::string& joined) {
    std::vector<std::string> out;
    std::istringstream iss(joined);
    std::string line;
    while (std::getline(iss, line)) {
        std::string trimmed = TrimAscii(line);
        if (!trimmed.empty()) out.push_back(trimmed);
    }
    return out;
}

std::string FormatSignedDelta(double delta, bool isInteger, const std::string& unit) {
    std::ostringstream oss;
    if (std::fabs(delta) < 1e-9) {
        oss << "0";
    } else {
        if (delta > 0) oss << "+";
        if (isInteger) {
            oss << static_cast<int64_t>(std::llround(delta));
        } else {
            oss << std::fixed << std::setprecision(2) << delta;
        }
    }
    if (!unit.empty()) oss << " " << unit;
    return oss.str();
}

std::string FormatRate(double rate, bool isInteger, const std::string& unit) {
    std::ostringstream oss;
    if (std::fabs(rate) < 0.005) {
        return "0 /天";
    }
    if (rate > 0) oss << "+";
    if (isInteger && std::fabs(rate) >= 10.0) {
        oss << std::fixed << std::setprecision(1) << rate;
    } else {
        oss << std::fixed << std::setprecision(2) << rate;
    }
    if (!unit.empty()) oss << " " << unit;
    oss << "/天";
    return oss.str();
}

bool IsCriticalErrorKey(const std::string& key) {
    return key == "reallocated_sectors" ||
           key == "pending_sectors" ||
           key == "uncorrectable_sectors" ||
           key == "media_errors" ||
           key == "reported_uncorrectable" ||
           key == "program_fail" ||
           key == "erase_fail" ||
           key == "critical_warning" ||
           key == "overtemp_critical_min" ||
           key == "spin_retry_count";
}

bool IsAttentionErrorKey(const std::string& key) {
    return key == "crc_errors" ||
           key == "unsafe_shutdowns" ||
           key == "command_timeout" ||
           key == "reallocation_events" ||
           key == "g_sense_errors" ||
           key == "error_log_entries" ||
           key == "overtemp_warning_min";
}

DiskSnapshot ReadSnapshotRow(sqlite3_stmt* stmt) {
    DiskSnapshot s;
    s.snapshotId = sqlite3_column_int64(stmt, 0);
    s.diskUid = ColumnText(stmt, 1);
    s.capturedAt = sqlite3_column_int64(stmt, 2);
    s.capturedAtStr = ColumnText(stmt, 3);
    s.captureDate = ColumnText(stmt, 4);
    s.driveIndex = sqlite3_column_int(stmt, 5);
    s.devicePath = ColumnText(stmt, 6);
    s.driveLetters = ColumnText(stmt, 7);
    s.model = ColumnText(stmt, 8);
    s.serial = ColumnText(stmt, 9);
    s.firmware = ColumnText(stmt, 10);
    s.capacityBytes = static_cast<uint64_t>(std::max<int64_t>(0, sqlite3_column_int64(stmt, 11)));
    s.busType = ColumnText(stmt, 12);
    s.mediaType = MediaTypeFromCode(ColumnText(stmt, 13));
    s.protocol = BridgeProtocolFromString(ColumnText(stmt, 14));
    s.smartReadable = sqlite3_column_int(stmt, 15) != 0;
    s.readFailureReason = ColumnText(stmt, 16);
    s.health = HealthLevelFromCode(ColumnText(stmt, 17));
    s.abnormalReasons = SplitReasons(ColumnText(stmt, 18));
    s.cautionReasons = SplitReasons(ColumnText(stmt, 19));
    s.serialReliable = sqlite3_column_int(stmt, 20) != 0;
    s.temperatureC = ColumnOptInt(stmt, 21);
    s.powerOnHours = ColumnOptU64(stmt, 22);
    s.powerCycles = ColumnOptU64(stmt, 23);
    s.startStopCount = ColumnOptU64(stmt, 24);
    s.unsafeShutdowns = ColumnOptU64(stmt, 25);
    s.criticalWarning = ColumnOptU32(stmt, 26);
    s.smartThresholdExceeded = ColumnOptBool(stmt, 27);
    s.lifeUsedPct = ColumnOptInt(stmt, 28);
    s.lifeLeftPct = ColumnOptInt(stmt, 29);
    s.availableSparePct = ColumnOptInt(stmt, 30);
    s.readBytes = ColumnOptU64(stmt, 31);
    s.writeBytes = ColumnOptU64(stmt, 32);
    s.mediaErrors = ColumnOptU64(stmt, 33);
    s.errorLogEntries = ColumnOptU64(stmt, 34);
    s.reallocatedSectors = ColumnOptU64(stmt, 35);
    s.pendingSectors = ColumnOptU64(stmt, 36);
    s.uncorrectableSectors = ColumnOptU64(stmt, 37);
    s.crcErrors = ColumnOptU64(stmt, 38);
    s.loadUnloadCycles = ColumnOptU64(stmt, 39);
    s.usbVid = static_cast<uint16_t>(std::clamp(sqlite3_column_int(stmt, 40), 0, 0xFFFF));
    s.usbPid = static_cast<uint16_t>(std::clamp(sqlite3_column_int(stmt, 41), 0, 0xFFFF));
    s.pnpDeviceId = ColumnText(stmt, 42);
    s.availableSpareThresholdPct = ColumnOptInt(stmt, 43);
    s.reallocationEvents = ColumnOptU64(stmt, 44);
    s.reportedUncorrectable = ColumnOptU64(stmt, 45);
    s.commandTimeout = ColumnOptU64(stmt, 46);
    s.spinRetryCount = ColumnOptU64(stmt, 47);
    s.gSenseErrors = ColumnOptU64(stmt, 48);
    s.overtempWarningMin = ColumnOptU64(stmt, 49);
    s.overtempCriticalMin = ColumnOptU64(stmt, 50);
    s.controllerBusyMin = ColumnOptU64(stmt, 51);
    return s;
}

constexpr const char* kSnapshotSelectCols =
    "id, disk_uid, captured_at, captured_at_str, capture_date, "
    "drive_index, device_path, drive_letters, model, serial, firmware, "
    "capacity_bytes, bus_type, media_type, protocol, "
    "smart_readable, read_failure_reason, health_level, abnormal_reasons, caution_reasons, "
    "serial_reliable, temperature_c, power_on_hours, power_cycles, start_stop_count, "
    "unsafe_shutdowns, critical_warning, smart_threshold_exceeded, life_used_pct, "
    "life_left_pct, available_spare_pct, read_bytes, write_bytes, media_errors, "
    "error_log_entries, reallocated_sectors, pending_sectors, uncorrectable_sectors, "
    "crc_errors, load_unload_cycles, "
    "usb_vid, usb_pid, pnp_device_id, available_spare_threshold_pct, "
    "reallocation_events, reported_uncorrectable, command_timeout, spin_retry_count, "
    "g_sense_errors, overtemp_warning_min, overtemp_critical_min, controller_busy_min";

} // namespace

HistoryStore::~HistoryStore() {
    Close();
}

void HistoryStore::Close() {
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

bool HistoryStore::Open(const std::wstring& dbPath, std::string& outError) {
    Close();
    dbPath_ = dbPath;

    if (!EnsureParentDirectory(dbPath)) {
        outError = "无法创建同目录缓存文件夹，请检查当前目录写入权限。";
        return false;
    }

    std::string utf8Path = WideToUtf8(dbPath);
    int rc = sqlite3_open_v2(utf8Path.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    if (rc != SQLITE_OK) {
        outError = db_ ? sqlite3_errmsg(db_) : "无法打开 SQLite 缓存数据库";
        Close();
        return false;
    }

    if (!ExecSql(db_, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA busy_timeout=3000; PRAGMA foreign_keys=ON;", outError)) {
        Close();
        return false;
    }

    if (!InitSchema(outError)) {
        Close();
        return false;
    }
    return true;
}

bool HistoryStore::InitSchema(std::string& outError) {
    const char* ddl = R"SQL(
        CREATE TABLE IF NOT EXISTS disks (
            disk_uid TEXT PRIMARY KEY,
            model TEXT NOT NULL,
            serial TEXT NOT NULL,
            firmware TEXT NOT NULL,
            bus_type TEXT NOT NULL,
            media_type TEXT NOT NULL,
            capacity_bytes INTEGER NOT NULL,
            serial_reliable INTEGER NOT NULL,
            first_seen INTEGER NOT NULL,
            last_seen INTEGER NOT NULL,
            first_seen_str TEXT NOT NULL,
            last_seen_str TEXT NOT NULL
        );

        CREATE TABLE IF NOT EXISTS snapshots (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            disk_uid TEXT NOT NULL,
            captured_at INTEGER NOT NULL,
            captured_at_str TEXT NOT NULL,
            capture_date TEXT NOT NULL,
            drive_index INTEGER NOT NULL,
            device_path TEXT NOT NULL,
            drive_letters TEXT NOT NULL,
            model TEXT NOT NULL,
            serial TEXT NOT NULL,
            firmware TEXT NOT NULL,
            capacity_bytes INTEGER NOT NULL,
            bus_type TEXT NOT NULL,
            media_type TEXT NOT NULL,
            protocol TEXT NOT NULL,
            smart_readable INTEGER NOT NULL,
            read_failure_reason TEXT NOT NULL,
            health_level TEXT NOT NULL,
            abnormal_reasons TEXT NOT NULL,
            caution_reasons TEXT NOT NULL,
            serial_reliable INTEGER NOT NULL,
            temperature_c INTEGER,
            power_on_hours INTEGER,
            power_cycles INTEGER,
            start_stop_count INTEGER,
            unsafe_shutdowns INTEGER,
            critical_warning INTEGER,
            smart_threshold_exceeded INTEGER,
            life_used_pct INTEGER,
            life_left_pct INTEGER,
            available_spare_pct INTEGER,
            read_bytes INTEGER,
            write_bytes INTEGER,
            media_errors INTEGER,
            error_log_entries INTEGER,
            reallocated_sectors INTEGER,
            pending_sectors INTEGER,
            uncorrectable_sectors INTEGER,
            crc_errors INTEGER,
            load_unload_cycles INTEGER,
            usb_vid INTEGER NOT NULL DEFAULT 0,
            usb_pid INTEGER NOT NULL DEFAULT 0,
            pnp_device_id TEXT NOT NULL DEFAULT '',
            available_spare_threshold_pct INTEGER,
            reallocation_events INTEGER,
            reported_uncorrectable INTEGER,
            command_timeout INTEGER,
            spin_retry_count INTEGER,
            g_sense_errors INTEGER,
            overtemp_warning_min INTEGER,
            overtemp_critical_min INTEGER,
            controller_busy_min INTEGER,
            FOREIGN KEY(disk_uid) REFERENCES disks(disk_uid) ON DELETE CASCADE
        );

        CREATE TABLE IF NOT EXISTS snapshot_metrics (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            snapshot_id INTEGER NOT NULL,
            sort_order INTEGER NOT NULL,
            metric_key TEXT NOT NULL,
            code TEXT NOT NULL,
            label TEXT NOT NULL,
            supported INTEGER NOT NULL,
            numeric_value REAL NOT NULL,
            raw_integer INTEGER NOT NULL,
            is_integer INTEGER NOT NULL,
            display_value TEXT NOT NULL,
            unit TEXT NOT NULL,
            note TEXT NOT NULL,
            severity INTEGER NOT NULL,
            higher_is_worse INTEGER NOT NULL,
            lower_is_worse INTEGER NOT NULL,
            chartable INTEGER NOT NULL,
            current_norm INTEGER NOT NULL,
            worst_norm INTEGER NOT NULL,
            threshold_norm INTEGER NOT NULL,
            FOREIGN KEY(snapshot_id) REFERENCES snapshots(id) ON DELETE CASCADE
        );

        CREATE TABLE IF NOT EXISTS snapshot_raw_attrs (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            snapshot_id INTEGER NOT NULL,
            attr_id INTEGER NOT NULL,
            flags INTEGER NOT NULL,
            current_val INTEGER NOT NULL,
            worst_val INTEGER NOT NULL,
            threshold_val INTEGER NOT NULL,
            has_threshold INTEGER NOT NULL,
            raw48 INTEGER NOT NULL,
            name TEXT NOT NULL,
            FOREIGN KEY(snapshot_id) REFERENCES snapshots(id) ON DELETE CASCADE
        );

        CREATE INDEX IF NOT EXISTS idx_snapshots_disk_time ON snapshots(disk_uid, captured_at ASC);
        CREATE INDEX IF NOT EXISTS idx_snapshots_disk_date ON snapshots(disk_uid, capture_date);
        CREATE INDEX IF NOT EXISTS idx_metrics_snap ON snapshot_metrics(snapshot_id, sort_order ASC);
        CREATE INDEX IF NOT EXISTS idx_raw_snap ON snapshot_raw_attrs(snapshot_id);
    )SQL";

    if (!ExecSql(db_, ddl, outError)) {
        return false;
    }

    // Backward-compatible column migration for pre-existing cache databases
    std::set<std::string> existingCols;
    {
        ScopedStmt st;
        if (sqlite3_prepare_v2(db_, "PRAGMA table_info(snapshots);", -1, &st.stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(st.stmt) == SQLITE_ROW) {
                existingCols.insert(ColumnText(st.stmt, 1));
            }
        }
    }
    struct ColMigration {
        const char* name;
        const char* spec;
    };
    const ColMigration migrations[] = {
        {"usb_vid", "INTEGER NOT NULL DEFAULT 0"},
        {"usb_pid", "INTEGER NOT NULL DEFAULT 0"},
        {"pnp_device_id", "TEXT NOT NULL DEFAULT ''"},
        {"available_spare_threshold_pct", "INTEGER"},
        {"reallocation_events", "INTEGER"},
        {"reported_uncorrectable", "INTEGER"},
        {"command_timeout", "INTEGER"},
        {"spin_retry_count", "INTEGER"},
        {"g_sense_errors", "INTEGER"},
        {"overtemp_warning_min", "INTEGER"},
        {"overtemp_critical_min", "INTEGER"},
        {"controller_busy_min", "INTEGER"},
    };
    for (const auto& m : migrations) {
        if (existingCols.find(m.name) == existingCols.end()) {
            std::string alterSql = std::string("ALTER TABLE snapshots ADD COLUMN ") + m.name + " " + m.spec + ";";
            if (!ExecSql(db_, alterSql.c_str(), outError)) {
                return false;
            }
        }
    }
    return true;
}

bool HistoryStore::SaveSnapshot(const DiskSnapshot& snap, int64_t* outSnapshotId, std::string& outError) {
    if (!db_) {
        outError = "缓存数据库未打开";
        return false;
    }

    if (!ExecSql(db_, "BEGIN IMMEDIATE;", outError)) return false;

    auto rollback = [&]() {
        std::string ignored;
        ExecSql(db_, "ROLLBACK;", ignored);
    };

    // 1. Upsert disk record
    {
        const char* sql = R"SQL(
            INSERT INTO disks (
                disk_uid, model, serial, firmware, bus_type, media_type,
                capacity_bytes, serial_reliable, first_seen, last_seen, first_seen_str, last_seen_str
            ) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)
            ON CONFLICT(disk_uid) DO UPDATE SET
                model = CASE WHEN ?13 = 1 OR disks.model = '' THEN excluded.model ELSE disks.model END,
                serial = CASE WHEN excluded.serial <> '' THEN excluded.serial ELSE disks.serial END,
                firmware = CASE WHEN excluded.firmware <> '' THEN excluded.firmware ELSE disks.firmware END,
                bus_type = CASE WHEN ?13 = 1 OR disks.bus_type = '' THEN excluded.bus_type ELSE disks.bus_type END,
                media_type = CASE WHEN ?13 = 1 AND excluded.media_type <> 'UNKNOWN' THEN excluded.media_type ELSE disks.media_type END,
                capacity_bytes = CASE WHEN excluded.capacity_bytes > 0 THEN excluded.capacity_bytes ELSE disks.capacity_bytes END,
                serial_reliable = MAX(disks.serial_reliable, excluded.serial_reliable),
                first_seen = MIN(disks.first_seen, excluded.first_seen),
                last_seen = MAX(disks.last_seen, excluded.last_seen),
                first_seen_str = CASE WHEN excluded.first_seen < disks.first_seen THEN excluded.first_seen_str ELSE disks.first_seen_str END,
                last_seen_str = CASE WHEN excluded.last_seen >= disks.last_seen THEN excluded.last_seen_str ELSE disks.last_seen_str END;
        )SQL";
        ScopedStmt st;
        if (sqlite3_prepare_v2(db_, sql, -1, &st.stmt, nullptr) != SQLITE_OK) {
            outError = sqlite3_errmsg(db_);
            rollback();
            return false;
        }
        sqlite3_bind_text(st.stmt, 1, snap.diskUid.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 2, snap.model.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 3, snap.serial.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 4, snap.firmware.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 5, snap.busType.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 6, MediaTypeToCode(snap.mediaType), -1, SQLITE_STATIC);
        sqlite3_bind_int64(st.stmt, 7, static_cast<sqlite3_int64>(snap.capacityBytes));
        sqlite3_bind_int(st.stmt, 8, snap.serialReliable ? 1 : 0);
        sqlite3_bind_int64(st.stmt, 9, snap.capturedAt);
        sqlite3_bind_int64(st.stmt, 10, snap.capturedAt);
        sqlite3_bind_text(st.stmt, 11, snap.capturedAtStr.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 12, snap.capturedAtStr.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st.stmt, 13, snap.smartReadable ? 1 : 0);

        if (sqlite3_step(st.stmt) != SQLITE_DONE) {
            outError = sqlite3_errmsg(db_);
            rollback();
            return false;
        }
    }

    // 2. Insert snapshot row
    int64_t newSnapId = 0;
    {
        const char* sql = R"SQL(
            INSERT INTO snapshots (
                disk_uid, captured_at, captured_at_str, capture_date,
                drive_index, device_path, drive_letters, model, serial, firmware,
                capacity_bytes, bus_type, media_type, protocol,
                smart_readable, read_failure_reason, health_level, abnormal_reasons, caution_reasons,
                serial_reliable, temperature_c, power_on_hours, power_cycles, start_stop_count,
                unsafe_shutdowns, critical_warning, smart_threshold_exceeded, life_used_pct,
                life_left_pct, available_spare_pct, read_bytes, write_bytes, media_errors,
                error_log_entries, reallocated_sectors, pending_sectors, uncorrectable_sectors,
                crc_errors, load_unload_cycles,
                usb_vid, usb_pid, pnp_device_id, available_spare_threshold_pct,
                reallocation_events, reported_uncorrectable, command_timeout, spin_retry_count,
                g_sense_errors, overtemp_warning_min, overtemp_critical_min, controller_busy_min
            ) VALUES (
                ?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10,
                ?11, ?12, ?13, ?14, ?15, ?16, ?17, ?18, ?19, ?20,
                ?21, ?22, ?23, ?24, ?25, ?26, ?27, ?28, ?29, ?30,
                ?31, ?32, ?33, ?34, ?35, ?36, ?37, ?38, ?39,
                ?40, ?41, ?42, ?43, ?44, ?45, ?46, ?47, ?48, ?49, ?50, ?51
            );
        )SQL";
        ScopedStmt st;
        if (sqlite3_prepare_v2(db_, sql, -1, &st.stmt, nullptr) != SQLITE_OK) {
            outError = sqlite3_errmsg(db_);
            rollback();
            return false;
        }

        std::string abn = JoinReasons(snap.abnormalReasons);
        std::string cau = JoinReasons(snap.cautionReasons);
        std::string protoStr = BridgeProtocolToString(snap.protocol);

        sqlite3_bind_text(st.stmt, 1, snap.diskUid.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st.stmt, 2, snap.capturedAt);
        sqlite3_bind_text(st.stmt, 3, snap.capturedAtStr.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 4, snap.captureDate.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st.stmt, 5, snap.driveIndex);
        sqlite3_bind_text(st.stmt, 6, snap.devicePath.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 7, snap.driveLetters.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 8, snap.model.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 9, snap.serial.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 10, snap.firmware.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st.stmt, 11, static_cast<sqlite3_int64>(snap.capacityBytes));
        sqlite3_bind_text(st.stmt, 12, snap.busType.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 13, MediaTypeToCode(snap.mediaType), -1, SQLITE_STATIC);
        sqlite3_bind_text(st.stmt, 14, protoStr.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st.stmt, 15, snap.smartReadable ? 1 : 0);
        sqlite3_bind_text(st.stmt, 16, snap.readFailureReason.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 17, HealthLevelToCode(snap.health), -1, SQLITE_STATIC);
        sqlite3_bind_text(st.stmt, 18, abn.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 19, cau.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st.stmt, 20, snap.serialReliable ? 1 : 0);

        BindOptInt(st.stmt, 21, snap.temperatureC);
        BindOptU64(st.stmt, 22, snap.powerOnHours);
        BindOptU64(st.stmt, 23, snap.powerCycles);
        BindOptU64(st.stmt, 24, snap.startStopCount);
        BindOptU64(st.stmt, 25, snap.unsafeShutdowns);
        BindOptU32(st.stmt, 26, snap.criticalWarning);
        BindOptBool(st.stmt, 27, snap.smartThresholdExceeded);
        BindOptInt(st.stmt, 28, snap.lifeUsedPct);
        BindOptInt(st.stmt, 29, snap.lifeLeftPct);
        BindOptInt(st.stmt, 30, snap.availableSparePct);
        BindOptU64(st.stmt, 31, snap.readBytes);
        BindOptU64(st.stmt, 32, snap.writeBytes);
        BindOptU64(st.stmt, 33, snap.mediaErrors);
        BindOptU64(st.stmt, 34, snap.errorLogEntries);
        BindOptU64(st.stmt, 35, snap.reallocatedSectors);
        BindOptU64(st.stmt, 36, snap.pendingSectors);
        BindOptU64(st.stmt, 37, snap.uncorrectableSectors);
        BindOptU64(st.stmt, 38, snap.crcErrors);
        BindOptU64(st.stmt, 39, snap.loadUnloadCycles);
        sqlite3_bind_int(st.stmt, 40, static_cast<int>(snap.usbVid));
        sqlite3_bind_int(st.stmt, 41, static_cast<int>(snap.usbPid));
        sqlite3_bind_text(st.stmt, 42, snap.pnpDeviceId.c_str(), -1, SQLITE_TRANSIENT);
        BindOptInt(st.stmt, 43, snap.availableSpareThresholdPct);
        BindOptU64(st.stmt, 44, snap.reallocationEvents);
        BindOptU64(st.stmt, 45, snap.reportedUncorrectable);
        BindOptU64(st.stmt, 46, snap.commandTimeout);
        BindOptU64(st.stmt, 47, snap.spinRetryCount);
        BindOptU64(st.stmt, 48, snap.gSenseErrors);
        BindOptU64(st.stmt, 49, snap.overtempWarningMin);
        BindOptU64(st.stmt, 50, snap.overtempCriticalMin);
        BindOptU64(st.stmt, 51, snap.controllerBusyMin);

        if (sqlite3_step(st.stmt) != SQLITE_DONE) {
            outError = sqlite3_errmsg(db_);
            rollback();
            return false;
        }
        newSnapId = sqlite3_last_insert_rowid(db_);
    }

    // 3. Insert detailed metrics
    if (!snap.metrics.empty()) {
        const char* sql = R"SQL(
            INSERT INTO snapshot_metrics (
                snapshot_id, sort_order, metric_key, code, label, supported,
                numeric_value, raw_integer, is_integer, display_value, unit, note,
                severity, higher_is_worse, lower_is_worse, chartable,
                current_norm, worst_norm, threshold_norm
            ) VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19);
        )SQL";
        ScopedStmt st;
        if (sqlite3_prepare_v2(db_, sql, -1, &st.stmt, nullptr) != SQLITE_OK) {
            outError = sqlite3_errmsg(db_);
            rollback();
            return false;
        }
        for (size_t i = 0; i < snap.metrics.size(); ++i) {
            const auto& m = snap.metrics[i];
            sqlite3_reset(st.stmt);
            sqlite3_clear_bindings(st.stmt);
            sqlite3_bind_int64(st.stmt, 1, newSnapId);
            sqlite3_bind_int(st.stmt, 2, static_cast<int>(i));
            sqlite3_bind_text(st.stmt, 3, m.key.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st.stmt, 4, m.code.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st.stmt, 5, m.label.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st.stmt, 6, m.supported ? 1 : 0);
            sqlite3_bind_double(st.stmt, 7, m.numericValue);
            sqlite3_bind_int64(st.stmt, 8, static_cast<sqlite3_int64>(m.rawInteger));
            sqlite3_bind_int(st.stmt, 9, m.isInteger ? 1 : 0);
            sqlite3_bind_text(st.stmt, 10, m.displayValue.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st.stmt, 11, m.unit.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st.stmt, 12, m.note.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st.stmt, 13, static_cast<int>(m.severity));
            sqlite3_bind_int(st.stmt, 14, m.higherIsWorse ? 1 : 0);
            sqlite3_bind_int(st.stmt, 15, m.lowerIsWorse ? 1 : 0);
            sqlite3_bind_int(st.stmt, 16, m.chartable ? 1 : 0);
            sqlite3_bind_int(st.stmt, 17, m.currentNorm);
            sqlite3_bind_int(st.stmt, 18, m.worstNorm);
            sqlite3_bind_int(st.stmt, 19, m.thresholdNorm);
            if (sqlite3_step(st.stmt) != SQLITE_DONE) {
                outError = sqlite3_errmsg(db_);
                rollback();
                return false;
            }
        }
    }

    // 4. Insert raw SMART attributes (ATA drives)
    if (!snap.rawAttrs.empty()) {
        const char* sql = R"SQL(
            INSERT INTO snapshot_raw_attrs (
                snapshot_id, attr_id, flags, current_val, worst_val,
                threshold_val, has_threshold, raw48, name
            ) VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9);
        )SQL";
        ScopedStmt st;
        if (sqlite3_prepare_v2(db_, sql, -1, &st.stmt, nullptr) != SQLITE_OK) {
            outError = sqlite3_errmsg(db_);
            rollback();
            return false;
        }
        for (const auto& ra : snap.rawAttrs) {
            sqlite3_reset(st.stmt);
            sqlite3_clear_bindings(st.stmt);
            sqlite3_bind_int64(st.stmt, 1, newSnapId);
            sqlite3_bind_int(st.stmt, 2, ra.id);
            sqlite3_bind_int(st.stmt, 3, ra.flags);
            sqlite3_bind_int(st.stmt, 4, ra.current);
            sqlite3_bind_int(st.stmt, 5, ra.worst);
            sqlite3_bind_int(st.stmt, 6, ra.threshold);
            sqlite3_bind_int(st.stmt, 7, ra.hasThreshold ? 1 : 0);
            sqlite3_bind_int64(st.stmt, 8, static_cast<sqlite3_int64>(ra.raw48));
            sqlite3_bind_text(st.stmt, 9, ra.name.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st.stmt) != SQLITE_DONE) {
                outError = sqlite3_errmsg(db_);
                rollback();
                return false;
            }
        }
    }

    if (!ExecSql(db_, "COMMIT;", outError)) {
        rollback();
        return false;
    }

    if (outSnapshotId) *outSnapshotId = newSnapId;
    return true;
}

bool HistoryStore::DeleteSnapshot(int64_t snapshotId, std::string& outError) {
    if (!db_) {
        outError = "缓存数据库未打开";
        return false;
    }
    if (!ExecSql(db_, "BEGIN IMMEDIATE;", outError)) return false;
    auto rollback = [&]() {
        std::string ignored;
        ExecSql(db_, "ROLLBACK;", ignored);
    };

    std::string diskUid;
    {
        ScopedStmt st;
        if (sqlite3_prepare_v2(db_, "SELECT disk_uid FROM snapshots WHERE id = ?1;", -1, &st.stmt, nullptr) != SQLITE_OK) {
            outError = sqlite3_errmsg(db_);
            rollback();
            return false;
        }
        sqlite3_bind_int64(st.stmt, 1, snapshotId);
        if (sqlite3_step(st.stmt) == SQLITE_ROW) {
            diskUid = ColumnText(st.stmt, 0);
        }
    }

    {
        ScopedStmt st;
        if (sqlite3_prepare_v2(db_, "DELETE FROM snapshots WHERE id = ?1;", -1, &st.stmt, nullptr) != SQLITE_OK) {
            outError = sqlite3_errmsg(db_);
            rollback();
            return false;
        }
        sqlite3_bind_int64(st.stmt, 1, snapshotId);
        if (sqlite3_step(st.stmt) != SQLITE_DONE) {
            outError = sqlite3_errmsg(db_);
            rollback();
            return false;
        }
    }

    if (!diskUid.empty()) {
        bool hasRemaining = false;
        int64_t firstTs = 0, lastTs = 0;
        std::string firstStr, lastStr;

        {
            ScopedStmt stFirst;
            const char* sqlFirst = "SELECT captured_at, captured_at_str FROM snapshots WHERE disk_uid = ?1 ORDER BY captured_at ASC, id ASC LIMIT 1;";
            if (sqlite3_prepare_v2(db_, sqlFirst, -1, &stFirst.stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(stFirst.stmt, 1, diskUid.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(stFirst.stmt) == SQLITE_ROW) {
                    hasRemaining = true;
                    firstTs = sqlite3_column_int64(stFirst.stmt, 0);
                    firstStr = ColumnText(stFirst.stmt, 1);
                }
            }
        }

        if (!hasRemaining) {
            ScopedStmt stDelDisk;
            if (sqlite3_prepare_v2(db_, "DELETE FROM disks WHERE disk_uid = ?1;", -1, &stDelDisk.stmt, nullptr) != SQLITE_OK) {
                outError = sqlite3_errmsg(db_);
                rollback();
                return false;
            }
            sqlite3_bind_text(stDelDisk.stmt, 1, diskUid.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stDelDisk.stmt) != SQLITE_DONE) {
                outError = sqlite3_errmsg(db_);
                rollback();
                return false;
            }
        } else {
            {
                ScopedStmt stLast;
                const char* sqlLast = "SELECT captured_at, captured_at_str FROM snapshots WHERE disk_uid = ?1 ORDER BY captured_at DESC, id DESC LIMIT 1;";
                if (sqlite3_prepare_v2(db_, sqlLast, -1, &stLast.stmt, nullptr) == SQLITE_OK) {
                    sqlite3_bind_text(stLast.stmt, 1, diskUid.c_str(), -1, SQLITE_TRANSIENT);
                    if (sqlite3_step(stLast.stmt) == SQLITE_ROW) {
                        lastTs = sqlite3_column_int64(stLast.stmt, 0);
                        lastStr = ColumnText(stLast.stmt, 1);
                    }
                }
            }
            ScopedStmt stUpd;
            const char* sqlUpd = "UPDATE disks SET first_seen = ?1, first_seen_str = ?2, last_seen = ?3, last_seen_str = ?4 WHERE disk_uid = ?5;";
            if (sqlite3_prepare_v2(db_, sqlUpd, -1, &stUpd.stmt, nullptr) != SQLITE_OK) {
                outError = sqlite3_errmsg(db_);
                rollback();
                return false;
            }
            sqlite3_bind_int64(stUpd.stmt, 1, firstTs);
            sqlite3_bind_text(stUpd.stmt, 2, firstStr.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stUpd.stmt, 3, lastTs);
            sqlite3_bind_text(stUpd.stmt, 4, lastStr.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stUpd.stmt, 5, diskUid.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stUpd.stmt) != SQLITE_DONE) {
                outError = sqlite3_errmsg(db_);
                rollback();
                return false;
            }
        }
    }

    if (!ExecSql(db_, "COMMIT;", outError)) {
        rollback();
        return false;
    }
    return true;
}

bool HistoryStore::DeleteDisk(const std::string& diskUid, std::string& outError) {
    if (!db_) {
        outError = "缓存数据库未打开";
        return false;
    }
    ScopedStmt st;
    if (sqlite3_prepare_v2(db_, "DELETE FROM disks WHERE disk_uid = ?1;", -1, &st.stmt, nullptr) != SQLITE_OK) {
        outError = sqlite3_errmsg(db_);
        return false;
    }
    sqlite3_bind_text(st.stmt, 1, diskUid.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st.stmt) != SQLITE_DONE) {
        outError = sqlite3_errmsg(db_);
        return false;
    }
    return true;
}

std::vector<DiskRecord> HistoryStore::ListDisks() {
    std::vector<DiskRecord> out;
    if (!db_) return out;

    const char* sql = R"SQL(
        SELECT d.disk_uid, d.model, d.serial, d.firmware, d.bus_type, d.media_type,
               d.capacity_bytes, d.serial_reliable, d.first_seen, d.last_seen,
               d.first_seen_str, d.last_seen_str, COUNT(s.id) AS snap_cnt
        FROM disks d
        INNER JOIN snapshots s ON s.disk_uid = d.disk_uid
        GROUP BY d.disk_uid
        HAVING COUNT(s.id) > 0
        ORDER BY d.last_seen DESC;
    )SQL";
    ScopedStmt st;
    if (sqlite3_prepare_v2(db_, sql, -1, &st.stmt, nullptr) != SQLITE_OK) return out;
    while (sqlite3_step(st.stmt) == SQLITE_ROW) {
        DiskRecord r;
        r.diskUid = ColumnText(st.stmt, 0);
        r.model = ColumnText(st.stmt, 1);
        r.serial = ColumnText(st.stmt, 2);
        r.firmware = ColumnText(st.stmt, 3);
        r.busType = ColumnText(st.stmt, 4);
        r.mediaType = MediaTypeFromCode(ColumnText(st.stmt, 5));
        r.capacityBytes = static_cast<uint64_t>(std::max<int64_t>(0, sqlite3_column_int64(st.stmt, 6)));
        r.serialReliable = sqlite3_column_int(st.stmt, 7) != 0;
        r.firstSeen = sqlite3_column_int64(st.stmt, 8);
        r.lastSeen = sqlite3_column_int64(st.stmt, 9);
        r.firstSeenStr = ColumnText(st.stmt, 10);
        r.lastSeenStr = ColumnText(st.stmt, 11);
        r.snapshotCount = sqlite3_column_int(st.stmt, 12);
        out.push_back(r);
    }
    return out;
}

void HistoryStore::LoadMetricsForSnapshot(DiskSnapshot& snap) {
    snap.metrics.clear();
    if (!db_ || snap.snapshotId <= 0) return;

    const char* sql = R"SQL(
        SELECT metric_key, code, label, supported, numeric_value, raw_integer, is_integer,
               display_value, unit, note, severity, higher_is_worse, lower_is_worse, chartable,
               current_norm, worst_norm, threshold_norm
        FROM snapshot_metrics
        WHERE snapshot_id = ?1
        ORDER BY sort_order ASC;
    )SQL";
    ScopedStmt st;
    if (sqlite3_prepare_v2(db_, sql, -1, &st.stmt, nullptr) != SQLITE_OK) return;
    sqlite3_bind_int64(st.stmt, 1, snap.snapshotId);
    while (sqlite3_step(st.stmt) == SQLITE_ROW) {
        DiskMetric m;
        m.key = ColumnText(st.stmt, 0);
        m.code = ColumnText(st.stmt, 1);
        m.label = ColumnText(st.stmt, 2);
        m.supported = sqlite3_column_int(st.stmt, 3) != 0;
        m.numericValue = sqlite3_column_double(st.stmt, 4);
        m.rawInteger = static_cast<uint64_t>(std::max<int64_t>(0, sqlite3_column_int64(st.stmt, 5)));
        m.isInteger = sqlite3_column_int(st.stmt, 6) != 0;
        m.displayValue = ColumnText(st.stmt, 7);
        m.unit = ColumnText(st.stmt, 8);
        m.note = ColumnText(st.stmt, 9);
        m.severity = static_cast<MetricSeverity>(sqlite3_column_int(st.stmt, 10));
        m.higherIsWorse = sqlite3_column_int(st.stmt, 11) != 0;
        m.lowerIsWorse = sqlite3_column_int(st.stmt, 12) != 0;
        m.chartable = sqlite3_column_int(st.stmt, 13) != 0;
        m.currentNorm = sqlite3_column_int(st.stmt, 14);
        m.worstNorm = sqlite3_column_int(st.stmt, 15);
        m.thresholdNorm = sqlite3_column_int(st.stmt, 16);
        snap.metrics.push_back(m);
    }
}

void HistoryStore::LoadRawAttrsForSnapshot(DiskSnapshot& snap) {
    snap.rawAttrs.clear();
    if (!db_ || snap.snapshotId <= 0) return;

    const char* sql = R"SQL(
        SELECT attr_id, flags, current_val, worst_val, threshold_val, has_threshold, raw48, name
        FROM snapshot_raw_attrs
        WHERE snapshot_id = ?1
        ORDER BY attr_id ASC;
    )SQL";
    ScopedStmt st;
    if (sqlite3_prepare_v2(db_, sql, -1, &st.stmt, nullptr) != SQLITE_OK) return;
    sqlite3_bind_int64(st.stmt, 1, snap.snapshotId);
    while (sqlite3_step(st.stmt) == SQLITE_ROW) {
        RawSmartAttr ra;
        ra.id = static_cast<uint8_t>(sqlite3_column_int(st.stmt, 0));
        ra.flags = static_cast<uint16_t>(sqlite3_column_int(st.stmt, 1));
        ra.current = static_cast<uint8_t>(sqlite3_column_int(st.stmt, 2));
        ra.worst = static_cast<uint8_t>(sqlite3_column_int(st.stmt, 3));
        ra.threshold = static_cast<uint8_t>(sqlite3_column_int(st.stmt, 4));
        ra.hasThreshold = sqlite3_column_int(st.stmt, 5) != 0;
        ra.raw48 = static_cast<uint64_t>(std::max<int64_t>(0, sqlite3_column_int64(st.stmt, 6)));
        for (int b = 0; b < 6; ++b) {
            ra.rawBytes[b] = static_cast<uint8_t>((ra.raw48 >> (b * 8)) & 0xFF);
        }
        ra.name = ColumnText(st.stmt, 7);
        snap.rawAttrs.push_back(ra);
    }
}

std::vector<DiskSnapshot> HistoryStore::LoadSnapshotsForDisk(const std::string& diskUid) {
    std::vector<DiskSnapshot> out;
    if (!db_) return out;

    std::string sql = std::string("SELECT ") + kSnapshotSelectCols +
                      " FROM snapshots WHERE disk_uid = ?1 ORDER BY captured_at ASC, id ASC;";
    ScopedStmt st;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st.stmt, nullptr) != SQLITE_OK) return out;
    sqlite3_bind_text(st.stmt, 1, diskUid.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(st.stmt) == SQLITE_ROW) {
        out.push_back(ReadSnapshotRow(st.stmt));
    }
    for (auto& snap : out) {
        LoadMetricsForSnapshot(snap);
        LoadRawAttrsForSnapshot(snap);
    }
    return out;
}

std::optional<DiskSnapshot> HistoryStore::LoadSnapshotById(int64_t snapshotId) {
    if (!db_) return std::nullopt;
    std::string sql = std::string("SELECT ") + kSnapshotSelectCols + " FROM snapshots WHERE id = ?1;";
    ScopedStmt st;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st.stmt, nullptr) != SQLITE_OK) return std::nullopt;
    sqlite3_bind_int64(st.stmt, 1, snapshotId);
    if (sqlite3_step(st.stmt) != SQLITE_ROW) return std::nullopt;

    DiskSnapshot snap = ReadSnapshotRow(st.stmt);
    LoadMetricsForSnapshot(snap);
    LoadRawAttrsForSnapshot(snap);
    return snap;
}

// =========================================================================
// Pure History Comparison & Time-Series Functions
// =========================================================================

std::string GetOffsetDateString(int64_t baseEpochSec, int dayOffset) {
    std::time_t tt = static_cast<std::time_t>(baseEpochSec);
    struct tm localTm = {};
    if (localtime_s(&localTm, &tt) != 0) return "1970-01-01";
    localTm.tm_mday += dayOffset;
    localTm.tm_isdst = -1;
    std::mktime(&localTm);
    char buf[16] = {};
    std::strftime(buf, sizeof(buf), "%Y-%m-%d", &localTm);
    return buf;
}

bool FindTodayVsYesterdayPair(const std::vector<DiskSnapshot>& ascSnapshots,
                              const std::string& todayDate,
                              const std::string& yesterdayDate,
                              int& outBaseIdx,
                              int& outTargetIdx) {
    int todayIdx = -1;
    int yestIdx = -1;
    for (int i = static_cast<int>(ascSnapshots.size()) - 1; i >= 0; --i) {
        const auto& snap = ascSnapshots[static_cast<size_t>(i)];
        if (!snap.smartReadable) continue;
        if (todayIdx < 0 && snap.captureDate == todayDate) {
            todayIdx = i;
        }
        if (yestIdx < 0 && snap.captureDate == yesterdayDate) {
            yestIdx = i;
        }
        if (todayIdx >= 0 && yestIdx >= 0) break;
    }
    if (todayIdx >= 0 && yestIdx >= 0 && yestIdx != todayIdx) {
        outBaseIdx = yestIdx;
        outTargetIdx = todayIdx;
        return true;
    }
    return false;
}

bool FindDefaultComparisonPair(const std::vector<DiskSnapshot>& ascSnapshots,
                               const std::string& todayDate,
                               const std::string& yesterdayDate,
                               int& outBaseIdx,
                               int& outTargetIdx,
                               std::string& outModeLabel) {
    std::vector<int> readableIndices;
    readableIndices.reserve(ascSnapshots.size());
    for (int i = 0; i < static_cast<int>(ascSnapshots.size()); ++i) {
        if (ascSnapshots[static_cast<size_t>(i)].smartReadable) {
            readableIndices.push_back(i);
        }
    }

    if (readableIndices.size() < 2) {
        outBaseIdx = -1;
        if (!readableIndices.empty()) {
            outTargetIdx = readableIndices.back();
        } else {
            outTargetIdx = ascSnapshots.empty() ? -1 : static_cast<int>(ascSnapshots.size()) - 1;
        }
        outModeLabel = "有效历史快照不足两条";
        return false;
    }

    if (FindTodayVsYesterdayPair(ascSnapshots, todayDate, yesterdayDate, outBaseIdx, outTargetIdx)) {
        outModeLabel = "今天 vs 昨天";
        return true;
    }

    // Fallback 1: Latest readable snapshot vs latest readable snapshot on a previous calendar date
    int latestIdx = readableIndices.back();
    const std::string& latestDate = ascSnapshots[static_cast<size_t>(latestIdx)].captureDate;
    for (int k = static_cast<int>(readableIndices.size()) - 2; k >= 0; --k) {
        int idx = readableIndices[static_cast<size_t>(k)];
        if (ascSnapshots[static_cast<size_t>(idx)].captureDate != latestDate) {
            outBaseIdx = idx;
            outTargetIdx = latestIdx;
            outModeLabel = "最新 vs 上一检测日 (" + ascSnapshots[static_cast<size_t>(idx)].captureDate + ")";
            return true;
        }
    }

    // Fallback 2: Latest readable vs second-latest readable (same day)
    outBaseIdx = readableIndices[readableIndices.size() - 2];
    outTargetIdx = latestIdx;
    outModeLabel = "最新 vs 上一次扫描";
    return true;
}

SnapshotDiff ComputeSnapshotDiff(const DiskSnapshot& base, const DiskSnapshot& target) {
    SnapshotDiff diff;
    diff.baseSnapshotId = base.snapshotId;
    diff.targetSnapshotId = target.snapshotId;
    diff.baseTime = base.capturedAt;
    diff.targetTime = target.capturedAt;
    diff.baseTimeStr = base.capturedAtStr;
    diff.targetTimeStr = target.capturedAtStr;
    diff.elapsedHours = static_cast<double>(target.capturedAt - base.capturedAt) / 3600.0;

    std::map<std::string, const DiskMetric*> baseMap;
    std::map<std::string, const DiskMetric*> targetMap;
    std::vector<std::string> keyOrder;
    std::set<std::string> seenKeys;

    for (const auto& m : target.metrics) {
        targetMap[m.key] = &m;
        if (seenKeys.insert(m.key).second) keyOrder.push_back(m.key);
    }
    for (const auto& m : base.metrics) {
        baseMap[m.key] = &m;
        if (seenKeys.insert(m.key).second) keyOrder.push_back(m.key);
    }

    for (const auto& key : keyOrder) {
        const DiskMetric* bm = baseMap.count(key) ? baseMap[key] : nullptr;
        const DiskMetric* tm = targetMap.count(key) ? targetMap[key] : nullptr;
        const DiskMetric* ref = tm ? tm : bm;
        if (!ref) continue;

        MetricDelta item;
        item.key = key;
        item.code = ref->code;
        item.label = ref->label;
        item.unit = ref->unit;
        item.isInteger = ref->isInteger;
        item.hasBase = (bm != nullptr && bm->supported);
        item.hasTarget = (tm != nullptr && tm->supported);
        item.baseDisplay = item.hasBase ? bm->displayValue : "不支持/无数据";
        item.targetDisplay = item.hasTarget ? tm->displayValue : "不支持/无数据";

        if (item.hasBase && item.hasTarget) {
            item.baseVal = bm->numericValue;
            item.targetVal = tm->numericValue;
            item.delta = item.targetVal - item.baseVal;
            item.deltaDisplay = FormatSignedDelta(item.delta, item.isInteger, item.unit);

            if (diff.elapsedHours >= 1.0 && key != "temperature_c" && key != "critical_warning") {
                item.hasDailyRate = true;
                item.dailyRate = item.delta / (diff.elapsedHours / 24.0);
                item.dailyRateDisplay = FormatRate(item.dailyRate, item.isInteger, item.unit);
            } else {
                item.dailyRateDisplay = "-";
            }

            // Evaluate change severity & concise Chinese assessment
            if (IsCriticalErrorKey(key)) {
                if (item.delta > 0.0) {
                    item.changeSeverity = MetricSeverity::Abnormal;
                    item.assessment = "新增严重错误，需及时备份并排查";
                    diff.highlights.push_back("[" + item.code + "] " + item.label + " 新增 " + item.deltaDisplay);
                } else if (item.targetVal > 0.0) {
                    item.changeSeverity = MetricSeverity::Caution;
                    item.assessment = "较基线无新增，但存在历史错误";
                } else {
                    item.changeSeverity = MetricSeverity::Normal;
                    item.assessment = "稳定正常";
                }
            } else if (IsAttentionErrorKey(key)) {
                if (item.delta > 0.0) {
                    if (key == "crc_errors") {
                        item.changeSeverity = MetricSeverity::Abnormal;
                        item.assessment = "CRC 持续增长，建议检查/更换数据线";
                    } else if (key == "unsafe_shutdowns") {
                        item.changeSeverity = MetricSeverity::Caution;
                        item.assessment = "新增不安全关机，检查供电/蓝屏/热拔插";
                    } else {
                        item.changeSeverity = MetricSeverity::Caution;
                        item.assessment = "计数增长，建议关注";
                    }
                    diff.highlights.push_back("[" + item.code + "] " + item.label + " " + item.deltaDisplay);
                } else if (item.targetVal > 0.0) {
                    item.changeSeverity = MetricSeverity::Normal;
                    item.assessment = "无新增（历史残留）";
                } else {
                    item.changeSeverity = MetricSeverity::Normal;
                    item.assessment = "稳定正常";
                }
            } else if (key == "life_used_pct") {
                if (item.delta >= 2.0) {
                    item.changeSeverity = MetricSeverity::Caution;
                    item.assessment = "寿命消耗较快";
                    diff.highlights.push_back("[" + item.code + "] 寿命消耗上升 " + item.deltaDisplay);
                } else if (item.delta > 0.0) {
                    item.changeSeverity = MetricSeverity::Info;
                    item.assessment = "正常磨损增长";
                } else {
                    item.changeSeverity = MetricSeverity::Normal;
                    item.assessment = "无变化";
                }
            } else if (key == "life_left_pct" || key == "available_spare_pct") {
                if (item.delta < 0.0) {
                    item.changeSeverity = (key == "available_spare_pct" || item.delta <= -2.0)
                                              ? MetricSeverity::Caution
                                              : MetricSeverity::Info;
                    item.assessment = (key == "available_spare_pct") ? "备用空间下降" : "剩余寿命下降";
                    diff.highlights.push_back("[" + item.code + "] " + item.label + " " + item.deltaDisplay);
                } else {
                    item.changeSeverity = MetricSeverity::Normal;
                    item.assessment = "无变化";
                }
            } else if (key == "write_gb") {
                item.changeSeverity = MetricSeverity::Info;
                if (item.hasDailyRate && item.dailyRate >= 100.0) {
                    item.changeSeverity = MetricSeverity::Caution;
                    item.assessment = "日均写入偏高 (" + item.dailyRateDisplay + ")";
                    diff.highlights.push_back("写入量增幅较大：" + item.deltaDisplay + " (" + item.dailyRateDisplay + ")");
                } else if (item.delta > 0.0) {
                    item.assessment = "正常写入累积";
                } else {
                    item.assessment = "无变化";
                }
            } else if (key == "temperature_c") {
                item.changeSeverity = MetricSeverity::Info;
                if (item.delta >= 10.0) {
                    item.changeSeverity = MetricSeverity::Caution;
                    item.assessment = "温升明显";
                } else {
                    item.assessment = "瞬时温度对比";
                }
            } else {
                item.changeSeverity = MetricSeverity::Info;
                item.assessment = (std::fabs(item.delta) < 1e-9) ? "无变化" : "正常累积";
            }
        } else {
            item.deltaDisplay = "-";
            item.dailyRateDisplay = "-";
            item.changeSeverity = MetricSeverity::Info;
            item.assessment = "仅单侧存在数据";
        }

        diff.items.push_back(item);
    }

    return diff;
}

std::vector<ChartMetricOption> GetAvailableChartMetrics(const std::vector<DiskSnapshot>& ascSnapshots) {
    std::vector<ChartMetricOption> out;
    std::set<std::string> seen;

    // Preferred ordering for chart selector
    const char* preferredOrder[] = {
        "power_on_hours",
        "write_gb",
        "read_gb",
        "temperature_c",
        "unsafe_shutdowns",
        "power_cycles",
        "start_stop_count",
        "load_unload_cycles",
        "critical_warning",
        "life_used_pct",
        "life_left_pct",
        "available_spare_pct",
        "media_errors",
        "reallocated_sectors",
        "pending_sectors",
        "uncorrectable_sectors",
        "reported_uncorrectable",
        "crc_errors",
        "command_timeout",
        "spin_retry_count",
        "error_log_entries",
        "overtemp_warning_min",
        "overtemp_critical_min",
        "controller_busy_min",
        "host_writes_raw",
        "host_reads_raw",
        "nand_writes_raw"
    };

    std::map<std::string, ChartMetricOption> found;
    for (const auto& s : ascSnapshots) {
        for (const auto& m : s.metrics) {
            if (!m.supported || !m.chartable) continue;
            if (found.find(m.key) == found.end()) {
                ChartMetricOption opt;
                opt.key = m.key;
                opt.label = "[" + m.code + "] " + m.label;
                opt.unit = m.unit;
                opt.higherIsWorse = m.higherIsWorse;
                found[m.key] = opt;
            }
        }
    }

    for (const char* k : preferredOrder) {
        auto it = found.find(k);
        if (it != found.end() && seen.insert(k).second) {
            out.push_back(it->second);
        }
    }
    for (const auto& kv : found) {
        if (seen.insert(kv.first).second) {
            out.push_back(kv.second);
        }
    }
    return out;
}

std::vector<TimeSeriesPoint> BuildTimeSeries(const std::vector<DiskSnapshot>& ascSnapshots,
                                             const std::string& metricKey,
                                             bool filterToRange,
                                             int64_t rangeStart,
                                             int64_t rangeEnd) {
    std::vector<TimeSeriesPoint> pts;
    int64_t lo = std::min(rangeStart, rangeEnd);
    int64_t hi = std::max(rangeStart, rangeEnd);

    for (const auto& s : ascSnapshots) {
        if (filterToRange && (s.capturedAt < lo || s.capturedAt > hi)) {
            continue;
        }
        for (const auto& m : s.metrics) {
            if (m.key == metricKey && m.supported) {
                TimeSeriesPoint p;
                p.snapshotId = s.snapshotId;
                p.timestamp = s.capturedAt;
                p.timeStr = s.capturedAtStr;
                p.value = m.numericValue;
                pts.push_back(p);
                break;
            }
        }
    }
    return pts;
}

} // namespace disk_chronicle
