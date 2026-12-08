#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace disk_chronicle {

enum class MediaType {
    NvmeSsd = 1,
    SataSsd = 2,
    Hdd = 3,
    Unknown = 4
};

enum class HealthLevel {
    Normal = 0,
    Caution = 1,
    Abnormal = 2,
    Unreadable = 3
};

enum class MetricSeverity {
    Info = 0,
    Normal = 1,
    Caution = 2,
    Abnormal = 3
};

enum class BridgeProtocol {
    None = 0,
    NvmeStorageQuery,
    NvmeRealtek,
    NvmeJMicron,
    NvmeASMedia,
    Sat12,
    Sat16,
    AtaJMicron,
    AtaSunplus,
    AtaPassThrough,
    SmartRcvDriveData,
    WmiFallback
};

struct RawSmartAttr {
    uint8_t id = 0;
    uint16_t flags = 0;
    uint8_t current = 0;
    uint8_t worst = 0;
    uint8_t threshold = 0;
    bool hasThreshold = false;
    uint64_t raw48 = 0;
    uint8_t rawBytes[6] = {};
    std::string name;
};

struct DiskMetric {
    std::string key;
    std::string code;
    std::string label;
    bool supported = false;
    double numericValue = 0.0;
    uint64_t rawInteger = 0;
    bool isInteger = true;
    std::string displayValue;
    std::string unit;
    std::string note;
    MetricSeverity severity = MetricSeverity::Normal;
    bool higherIsWorse = false;
    bool lowerIsWorse = false;
    bool chartable = true;
    int currentNorm = -1;
    int worstNorm = -1;
    int thresholdNorm = -1;
};

struct DiskRecord {
    std::string diskUid;
    std::string model;
    std::string serial;
    std::string firmware;
    std::string busType;
    MediaType mediaType = MediaType::Unknown;
    uint64_t capacityBytes = 0;
    bool serialReliable = false;
    int64_t firstSeen = 0;
    int64_t lastSeen = 0;
    std::string firstSeenStr;
    std::string lastSeenStr;
    int snapshotCount = 0;
};

struct DiskSnapshot {
    int64_t snapshotId = 0;
    int64_t capturedAt = 0;
    std::string capturedAtStr;
    std::string captureDate;

    std::string diskUid;
    bool serialReliable = false;
    int driveIndex = -1;
    std::string devicePath;
    std::string driveLetters;
    std::string model;
    std::string serial;
    std::string firmware;
    uint64_t capacityBytes = 0;
    std::string busType;
    uint16_t usbVid = 0;
    uint16_t usbPid = 0;
    std::string pnpDeviceId;
    MediaType mediaType = MediaType::Unknown;
    BridgeProtocol protocol = BridgeProtocol::None;
    bool smartReadable = false;
    std::string readFailureReason;
    HealthLevel health = HealthLevel::Normal;
    std::vector<std::string> abnormalReasons;
    std::vector<std::string> cautionReasons;

    // Indexed core scalar metrics (nullopt = unsupported / unavailable)
    std::optional<int> temperatureC;
    std::optional<uint64_t> powerOnHours;
    std::optional<uint64_t> powerCycles;
    std::optional<uint64_t> startStopCount;
    std::optional<uint64_t> unsafeShutdowns;
    std::optional<uint32_t> criticalWarning;
    std::optional<bool> smartThresholdExceeded;
    std::optional<int> lifeUsedPct;
    std::optional<int> lifeLeftPct;
    std::optional<int> availableSparePct;
    std::optional<int> availableSpareThresholdPct;
    std::optional<uint64_t> readBytes;
    std::optional<uint64_t> writeBytes;
    std::optional<uint64_t> mediaErrors;
    std::optional<uint64_t> errorLogEntries;
    std::optional<uint64_t> reallocatedSectors;
    std::optional<uint64_t> pendingSectors;
    std::optional<uint64_t> uncorrectableSectors;
    std::optional<uint64_t> reallocationEvents;
    std::optional<uint64_t> reportedUncorrectable;
    std::optional<uint64_t> commandTimeout;
    std::optional<uint64_t> crcErrors;
    std::optional<uint64_t> spinRetryCount;
    std::optional<uint64_t> loadUnloadCycles;
    std::optional<uint64_t> gSenseErrors;
    std::optional<uint64_t> overtempWarningMin;
    std::optional<uint64_t> overtempCriticalMin;
    std::optional<uint64_t> controllerBusyMin;

    std::vector<DiskMetric> metrics;
    std::vector<RawSmartAttr> rawAttrs;
};

struct MetricDelta {
    std::string key;
    std::string code;
    std::string label;
    std::string unit;
    bool hasBase = false;
    bool hasTarget = false;
    double baseVal = 0.0;
    double targetVal = 0.0;
    double delta = 0.0;
    bool hasDailyRate = false;
    double dailyRate = 0.0;
    bool isInteger = true;
    std::string baseDisplay;
    std::string targetDisplay;
    std::string deltaDisplay;
    std::string dailyRateDisplay;
    MetricSeverity changeSeverity = MetricSeverity::Normal;
    std::string assessment;
};

struct SnapshotDiff {
    int64_t baseSnapshotId = 0;
    int64_t targetSnapshotId = 0;
    int64_t baseTime = 0;
    int64_t targetTime = 0;
    std::string baseTimeStr;
    std::string targetTimeStr;
    double elapsedHours = 0.0;
    std::vector<MetricDelta> items;
    std::vector<std::string> highlights;
};

struct TimeSeriesPoint {
    int64_t snapshotId = 0;
    int64_t timestamp = 0;
    std::string timeStr;
    double value = 0.0;
};

struct ChartMetricOption {
    std::string key;
    std::string label;
    std::string unit;
    bool higherIsWorse = false;
};

inline const char* MediaTypeToString(MediaType t) {
    switch (t) {
        case MediaType::NvmeSsd: return "NVMe 固态硬盘";
        case MediaType::SataSsd: return "SATA 固态硬盘";
        case MediaType::Hdd: return "机械硬盘 HDD";
        default: return "未知介质";
    }
}

inline const char* MediaTypeToCode(MediaType t) {
    switch (t) {
        case MediaType::NvmeSsd: return "NVME_SSD";
        case MediaType::SataSsd: return "SATA_SSD";
        case MediaType::Hdd: return "HDD";
        default: return "UNKNOWN";
    }
}

inline MediaType MediaTypeFromCode(const std::string& s) {
    if (s == "NVME_SSD") return MediaType::NvmeSsd;
    if (s == "SATA_SSD") return MediaType::SataSsd;
    if (s == "HDD") return MediaType::Hdd;
    return MediaType::Unknown;
}

inline const char* HealthLevelToString(HealthLevel h) {
    switch (h) {
        case HealthLevel::Normal: return "正常";
        case HealthLevel::Caution: return "注意";
        case HealthLevel::Abnormal: return "异常";
        case HealthLevel::Unreadable: return "读取受限";
    }
    return "未知";
}

inline const char* HealthLevelToCode(HealthLevel h) {
    switch (h) {
        case HealthLevel::Normal: return "NORMAL";
        case HealthLevel::Caution: return "CAUTION";
        case HealthLevel::Abnormal: return "ABNORMAL";
        case HealthLevel::Unreadable: return "UNREADABLE";
    }
    return "UNREADABLE";
}

inline HealthLevel HealthLevelFromCode(const std::string& s) {
    if (s == "NORMAL") return HealthLevel::Normal;
    if (s == "CAUTION") return HealthLevel::Caution;
    if (s == "ABNORMAL") return HealthLevel::Abnormal;
    return HealthLevel::Unreadable;
}

inline const char* BridgeProtocolToString(BridgeProtocol p) {
    switch (p) {
        case BridgeProtocol::NvmeStorageQuery: return "NVMe Native (StorageQuery)";
        case BridgeProtocol::NvmeRealtek: return "USB-NVMe (Realtek RTL9210)";
        case BridgeProtocol::NvmeJMicron: return "USB-NVMe (JMicron JMS583)";
        case BridgeProtocol::NvmeASMedia: return "USB-NVMe (ASMedia ASM2362)";
        case BridgeProtocol::Sat12: return "SAT-12 (SCSI 0xA1)";
        case BridgeProtocol::Sat16: return "SAT-16 (SCSI 0x85)";
        case BridgeProtocol::AtaJMicron: return "USB-SATA (JMicron 0xDF)";
        case BridgeProtocol::AtaSunplus: return "USB-SATA (Sunplus 0xF8)";
        case BridgeProtocol::AtaPassThrough: return "ATA Pass-Through";
        case BridgeProtocol::SmartRcvDriveData: return "SMART_RCV_DRIVE_DATA";
        case BridgeProtocol::WmiFallback: return "WMI Fallback";
        default: return "未识别/无通道";
    }
}

inline BridgeProtocol BridgeProtocolFromString(const std::string& s) {
    if (s == "NVMe Native (StorageQuery)") return BridgeProtocol::NvmeStorageQuery;
    if (s == "USB-NVMe (Realtek RTL9210)") return BridgeProtocol::NvmeRealtek;
    if (s == "USB-NVMe (JMicron JMS583)") return BridgeProtocol::NvmeJMicron;
    if (s == "USB-NVMe (ASMedia ASM2362)") return BridgeProtocol::NvmeASMedia;
    if (s == "SAT-12 (SCSI 0xA1)") return BridgeProtocol::Sat12;
    if (s == "SAT-16 (SCSI 0x85)") return BridgeProtocol::Sat16;
    if (s == "USB-SATA (JMicron 0xDF)") return BridgeProtocol::AtaJMicron;
    if (s == "USB-SATA (Sunplus 0xF8)") return BridgeProtocol::AtaSunplus;
    if (s == "ATA Pass-Through") return BridgeProtocol::AtaPassThrough;
    if (s == "SMART_RCV_DRIVE_DATA") return BridgeProtocol::SmartRcvDriveData;
    if (s == "WMI Fallback") return BridgeProtocol::WmiFallback;
    return BridgeProtocol::None;
}

} // namespace disk_chronicle
