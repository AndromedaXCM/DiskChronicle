#include "disk_analyzer.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <sstream>

namespace disk_chronicle {

namespace {

void EscalateHealth(DiskSnapshot& snap, HealthLevel level) {
    if (snap.health == HealthLevel::Unreadable) {
        return;
    }
    if (static_cast<int>(level) > static_cast<int>(snap.health)) {
        snap.health = level;
    }
}

uint64_t ReadLe64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= (static_cast<uint64_t>(p[i]) << (i * 8));
    }
    return v;
}

uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t ReadLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

std::string ExtractAtaSwappedString(const uint8_t* buf, size_t wordStart, size_t wordCount) {
    std::string out;
    out.reserve(wordCount * 2);
    for (size_t w = 0; w < wordCount; ++w) {
        size_t off = (wordStart + w) * 2;
        uint8_t hi = buf[off + 1];
        uint8_t lo = buf[off];
        out.push_back((hi >= 0x20 && hi < 0x7F) ? static_cast<char>(hi) : ' ');
        out.push_back((lo >= 0x20 && lo < 0x7F) ? static_cast<char>(lo) : ' ');
    }
    return TrimAscii(out);
}

std::string ExtractNvmeAsciiString(const uint8_t* buf, size_t offset, size_t len) {
    std::string out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        uint8_t ch = buf[offset + i];
        if (ch == 0) break;
        out.push_back((ch >= 0x20 && ch < 0x7F) ? static_cast<char>(ch) : ' ');
    }
    return TrimAscii(out);
}

std::string NormalizeIdToken(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool prevSpace = false;
    for (char c : s) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc) || uc == '-' || uc == '_' || uc == '.') {
            out.push_back(static_cast<char>(std::toupper(uc)));
            prevSpace = false;
        } else if (std::isspace(uc)) {
            if (!out.empty() && !prevSpace) {
                out.push_back('_');
                prevSpace = true;
            }
        }
    }
    while (!out.empty() && out.back() == '_') {
        out.pop_back();
    }
    return out;
}

uint64_t Fnv1a64(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (char c : s) {
        h ^= static_cast<uint8_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

DiskMetric MakeUnsupportedMetric(const std::string& key, const std::string& code,
                                 const std::string& label, const std::string& unit,
                                 bool higherIsWorse, bool lowerIsWorse) {
    DiskMetric m;
    m.key = key;
    m.code = code;
    m.label = label;
    m.supported = false;
    m.displayValue = "不支持";
    m.unit = unit;
    m.note = "设备未上报该属性";
    m.severity = MetricSeverity::Info;
    m.higherIsWorse = higherIsWorse;
    m.lowerIsWorse = lowerIsWorse;
    m.chartable = false;
    return m;
}

std::string FormatIntWithUnit(uint64_t v, const std::string& unit) {
    if (unit.empty()) return std::to_string(v);
    return std::to_string(v) + " " + unit;
}

std::string FormatFixed(double v, int precision) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(precision) << v;
    return oss.str();
}

} // namespace

std::string TrimAscii(const std::string& s) {
    size_t first = 0;
    while (first < s.size() && std::isspace(static_cast<unsigned char>(s[first]))) {
        ++first;
    }
    if (first == s.size()) return "";
    size_t last = s.size() - 1;
    while (last > first && std::isspace(static_cast<unsigned char>(s[last]))) {
        --last;
    }
    return s.substr(first, last - first + 1);
}

std::string ToUpperAscii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string FormatBytesHuman(uint64_t bytes) {
    if (bytes == 0) return "0 B";
    constexpr double KB = 1000.0;
    constexpr double MB = 1000.0 * 1000.0;
    constexpr double GB = 1000.0 * 1000.0 * 1000.0;
    constexpr double TB = 1000.0 * 1000.0 * 1000.0 * 1000.0;
    double b = static_cast<double>(bytes);
    if (b >= TB) return FormatFixed(b / TB, 2) + " TB";
    if (b >= GB) return FormatFixed(b / GB, 1) + " GB";
    if (b >= MB) return FormatFixed(b / MB, 1) + " MB";
    if (b >= KB) return FormatFixed(b / KB, 1) + " KB";
    return std::to_string(bytes) + " B";
}

std::string FormatBytesDual(uint64_t bytes) {
    constexpr double GB_DEC = 1000.0 * 1000.0 * 1000.0;
    constexpr double TB_DEC = 1000.0 * 1000.0 * 1000.0 * 1000.0;
    constexpr double GIB_BIN = 1024.0 * 1024.0 * 1024.0;
    constexpr double TIB_BIN = 1024.0 * 1024.0 * 1024.0 * 1024.0;
    double b = static_cast<double>(bytes);
    if (b >= TB_DEC) {
        return FormatFixed(b / TB_DEC, 2) + " TB (" + FormatFixed(b / TIB_BIN, 2) + " TiB)";
    }
    return FormatFixed(b / GB_DEC, 2) + " GB (" + FormatFixed(b / GIB_BIN, 2) + " GiB)";
}

std::string DecodeNvmeCriticalWarning(uint8_t bits) {
    if (bits == 0) return "正常 (无警告位)";
    std::vector<std::string> parts;
    if (bits & 0x01) parts.push_back("Bit0: 可用备用空间低于阈值");
    if (bits & 0x02) parts.push_back("Bit1: 温度超出临界阈值");
    if (bits & 0x04) parts.push_back("Bit2: 介质/子系统可靠性严重下降");
    if (bits & 0x08) parts.push_back("Bit3: 介质已进入只读模式");
    if (bits & 0x10) parts.push_back("Bit4: 易失性内存备份设备失效");
    if (bits & 0x20) parts.push_back("Bit5: 持久内存区域只读或不可靠");
    if (bits & 0xC0) parts.push_back("保留位非零");
    std::ostringstream oss;
    oss << "0x" << std::hex << std::uppercase << std::setw(2) << std::setfill('0') << static_cast<int>(bits) << ": ";
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) oss << "; ";
        oss << parts[i];
    }
    return oss.str();
}

const char* GetAtaAttributeName(uint8_t id, MediaType mediaType) {
    switch (id) {
        case 0x01: return "读取错误率 (Read Error Rate)";
        case 0x02: return "吞吐性能 (Throughput Performance)";
        case 0x03: return "起转时间 (Spin-Up Time)";
        case 0x04: return "主轴启停次数 (Start/Stop Count)";
        case 0x05: return (mediaType == MediaType::SataSsd) ? "重映射闪存块 (Reallocated Block Count)" : "重新分配扇区数 (Reallocated Sectors)";
        case 0x07: return "寻道错误率 (Seek Error Rate)";
        case 0x08: return "寻道时间性能 (Seek Time Performance)";
        case 0x09: return "通电时间 (Power-On Hours)";
        case 0x0A: return "起转重试次数 (Spin Retry Count)";
        case 0x0B: return "校准重试次数 (Calibration Retry Count)";
        case 0x0C: return "通电次数 (Power Cycle Count)";
        case 0xA8: return "SATA PHY 错误计数 (PHY Error Count)";
        case 0xA9: return "剩余寿命 (Remaining Life)";
        case 0xAA: return "可用预留块 (Available Reserved Space)";
        case 0xAB: return "编程失败次数 (Program Fail Count)";
        case 0xAC: return "擦除失败次数 (Erase Fail Count)";
        case 0xAD: return "磨损均衡/平均擦写次数 (Wear Leveling / Avg Erase)";
        case 0xAE: return "异常断电次数 (Unexpected Power Loss)";
        case 0xB1: return "闪存磨损均衡计数 (Wear Leveling Count)";
        case 0xB5: return "编程失败总计 (Program Fail Total)";
        case 0xB6: return "擦除失败总计 (Erase Fail Total)";
        case 0xB7: return "SATA 降速计数 (Runtime Bad Block / Downshift)";
        case 0xB8: return "端到端错误 (End-to-End Error)";
        case 0xBB: return "报告的不可纠正错误 (Reported Uncorrectable)";
        case 0xBC: return "命令超时次数 (Command Timeout)";
        case 0xBD: return "高飞写入计数 (High Fly Writes)";
        case 0xBE: return "气流温度 (Airflow Temperature)";
        case 0xBF: return "机械冲击计数 (G-Sense Error Rate)";
        case 0xC0: return "断电磁头收回/不安全关机 (Power-Off Retract / Unsafe Shutdown)";
        case 0xC1: return "磁头加载/卸载循环 (Load/Unload Cycle Count)";
        case 0xC2: return "温度 (Temperature)";
        case 0xC3: return "硬件 ECC 恢复 (Hardware ECC Recovered)";
        case 0xC4: return "重映射事件计数 (Reallocation Event Count)";
        case 0xC5: return "当前待映射扇区数 (Current Pending Sector)";
        case 0xC6: return "无法修复扇区数 (Uncorrectable Sector)";
        case 0xC7: return "接口 CRC 错误计数 (UltraDMA CRC Error)";
        case 0xC8: return "写入错误率 (Write Error Rate)";
        case 0xCA: return "已消耗寿命比例 (Percentage of Life Used)";
        case 0xE6: return "闪存磨损指示 (Media Wearout Indicator)";
        case 0xE7: return "SSD 剩余寿命/温度 (SSD Life Left / Temp)";
        case 0xE8: return "可用备用空间 (Available Reserved Space)";
        case 0xE9: return "NAND 累计写入量 (Media Wearout / NAND Writes)";
        case 0xF0: return "磁头飞行时间 (Head Flying Hours)";
        case 0xF1: return "主机累计写入量 (Total Host Writes)";
        case 0xF2: return "主机累计读取量 (Total Host Reads)";
        case 0xF5: return "NAND 累计写入量 (Total NAND Writes)";
        case 0xF9: return "NAND 累计写入量 (Total NAND Writes)";
        default: return "厂商自定义属性 (Vendor Specific)";
    }
}

uint64_t DecodeRaw48(const uint8_t raw[6]) {
    uint64_t val = 0;
    for (int i = 0; i < 6; ++i) {
        val |= (static_cast<uint64_t>(raw[i]) << (i * 8));
    }
    return val;
}

uint32_t DecodeRaw32(const uint8_t raw[6]) {
    return static_cast<uint32_t>(raw[0]) |
           (static_cast<uint32_t>(raw[1]) << 8) |
           (static_cast<uint32_t>(raw[2]) << 16) |
           (static_cast<uint32_t>(raw[3]) << 24);
}

uint16_t DecodeRaw16(const uint8_t raw[6]) {
    return static_cast<uint16_t>(raw[0]) | (static_cast<uint16_t>(raw[1]) << 8);
}

std::optional<int> DecodeAtaTemperatureC(uint8_t attrId, const uint8_t raw[6], uint8_t currentNorm) {
    int lowByte = static_cast<int>(static_cast<int8_t>(raw[0]));
    bool upperBytesZero = (raw[2] == 0 && raw[3] == 0 && raw[4] == 0 && raw[5] == 0);
    bool signExtendedNeg = (raw[1] == 0xFF && raw[2] == 0xFF && raw[3] == 0xFF && raw[4] == 0xFF && raw[5] == 0xFF);
    bool normMatchesLowByte =
        (lowByte >= 1 && lowByte <= 120) &&
        (static_cast<int>(currentNorm) == lowByte ||
         static_cast<int>(currentNorm) == (100 - lowByte) ||
         static_cast<int>(currentNorm) == (200 - lowByte));

    // Only treat raw16 as Kelvin when upper bytes are zero, lowByte is not already confirmed Celsius,
    // and currentNorm corroborates the converted Celsius value (avoids misreading raw[1]==1 flags as Kelvin).
    uint16_t raw16 = DecodeRaw16(raw);
    if (upperBytesZero && !normMatchesLowByte && raw16 >= 253 && raw16 <= 393) {
        int kTempC = static_cast<int>(raw16) - 273;
        bool normMatchesKelvin =
            (kTempC >= 1 && kTempC <= 120) &&
            (static_cast<int>(currentNorm) == kTempC ||
             static_cast<int>(currentNorm) == (100 - kTempC));
        if (normMatchesKelvin) {
            return kTempC;
        }
    }

    // Standard: low byte is signed Celsius (high bytes often store min/max temperatures or status flags)
    if (lowByte >= 1 && lowByte <= 120) {
        return lowByte;
    }
    if (lowByte >= -20 && lowByte < 0 && (upperBytesZero || signExtendedNeg)) {
        return lowByte;
    }

    // Fallback for Airflow Temperature (0xBE): normalized = 100 - tempC
    if (attrId == 0xBE && currentNorm >= 1 && currentNorm <= 99) {
        int c = 100 - static_cast<int>(currentNorm);
        if (c >= 1 && c <= 100) return c;
    }
    return std::nullopt;
}

bool ValidateAtaSmartBuffer(const uint8_t buf[512]) {
    if (!buf) return false;
    bool allSame = true;
    for (int i = 1; i < 512; ++i) {
        if (buf[i] != buf[0]) {
            allSame = false;
            break;
        }
    }
    if (allSame) return false;

    AtaSmartValues vals = {};
    std::memcpy(&vals, buf, 512);

    int validCount = 0;
    bool seen[256] = {};
    int dupCount = 0;
    for (int i = 0; i < 30; ++i) {
        const auto& a = vals.attrs[i];
        if (a.id == 0x00 || a.id == 0xFF) continue;
        if (a.current > 253) return false; // Invalid ATA normalized value (>253)
        if (seen[a.id]) {
            ++dupCount;
        } else {
            seen[a.id] = true;
            ++validCount;
        }
    }
    if (validCount < 1) return false;
    if (dupCount > 4) return false; // Likely non-SMART garbage data
    return true;
}

bool ValidateAtaThresholdBuffer(const uint8_t buf[512]) {
    if (!buf) return false;
    bool allZero = true;
    for (int i = 0; i < 512; ++i) {
        if (buf[i] != 0) {
            allZero = false;
            break;
        }
    }
    if (allZero) return false;

    AtaSmartThresholds thresh = {};
    std::memcpy(&thresh, buf, 512);
    int validCount = 0;
    for (int i = 0; i < 30; ++i) {
        if (thresh.entries[i].id != 0x00 && thresh.entries[i].id != 0xFF) {
            if (thresh.entries[i].threshold > 253) return false;
            ++validCount;
        }
    }
    return validCount >= 1;
}

bool ValidateNvmeSmartBuffer(const uint8_t buf[512]) {
    if (!buf) return false;
    bool allZero = true;
    for (int i = 0; i < 512; ++i) {
        if (buf[i] != 0) {
            allZero = false;
            break;
        }
    }
    if (allZero) return false;

    uint16_t tempK = ReadLe16(&buf[1]);
    uint8_t availSpare = buf[3];
    uint8_t availThresh = buf[4];

    if (availSpare > 100 || availThresh > 100) return false;
    if (tempK != 0 && (tempK < 200 || tempK > 500)) return false;

    uint64_t dataRead = ReadLe64(&buf[32]);
    uint64_t dataWritten = ReadLe64(&buf[48]);
    uint64_t powerCycles = ReadLe64(&buf[112]);
    uint64_t powerHours = ReadLe64(&buf[128]);
    if (tempK == 0 && availSpare == 0 && dataRead == 0 && dataWritten == 0 && powerCycles == 0 && powerHours == 0) {
        return false;
    }
    return true;
}

AtaIdentifyInfo ParseAtaIdentify(const uint8_t buf[512]) {
    AtaIdentifyInfo info;
    if (!buf) return info;
    bool allSame = true;
    for (int i = 1; i < 512; ++i) {
        if (buf[i] != buf[0]) {
            allSame = false;
            break;
        }
    }
    if (allSame) return info;

    info.serial = ExtractAtaSwappedString(buf, 10, 10);
    info.firmware = ExtractAtaSwappedString(buf, 23, 4);
    info.model = ExtractAtaSwappedString(buf, 27, 20);
    info.rotationRate = ReadLe16(&buf[434]); // Word 217

    uint16_t cmdSet83 = ReadLe16(&buf[83 * 2]);
    if ((cmdSet83 & (1u << 10)) != 0) {
        uint64_t lba48 = ReadLe64(&buf[100 * 2]);
        info.capacityBytes = lba48 * 512ULL;
    } else {
        uint32_t lba28 = ReadLe32(&buf[60 * 2]);
        info.capacityBytes = static_cast<uint64_t>(lba28) * 512ULL;
    }

    info.valid = !info.model.empty() || !info.serial.empty() || info.rotationRate != 0;
    return info;
}

NvmeIdentifyInfo ParseNvmeIdentifyController(const uint8_t buf[4096]) {
    NvmeIdentifyInfo info;
    if (!buf) return info;
    bool allZero = true;
    for (int i = 0; i < 128; ++i) {
        if (buf[i] != 0) {
            allZero = false;
            break;
        }
    }
    if (allZero) return info;

    info.pciVendorId = ReadLe16(&buf[0]);
    info.serial = ExtractNvmeAsciiString(buf, 4, 20);
    info.model = ExtractNvmeAsciiString(buf, 24, 40);
    info.firmware = ExtractNvmeAsciiString(buf, 64, 8);
    info.valid = !info.model.empty() || !info.serial.empty();
    return info;
}

bool IsSerialReliable(const std::string& serial) {
    std::string norm = NormalizeIdToken(serial);
    if (norm.size() < 4) return false;
    if (norm == "UNKNOWN" || norm == "NONE" || norm == "DEFAULT" || norm == "SERIAL") return false;
    bool allZeroOrSep = true;
    bool allFOrSep = true;
    for (char c : norm) {
        if (c != '0' && c != '_' && c != '-') allZeroOrSep = false;
        if (c != 'F' && c != '_' && c != '-') allFOrSep = false;
    }
    if (allZeroOrSep || allFOrSep) return false;
    return true;
}

std::string BuildDiskUid(const std::string& model, const std::string& serial,
                         const std::string& pnpFallback, bool* outSerialReliable) {
    std::string normModel = NormalizeIdToken(model);
    if (normModel.empty()) normModel = "DISK";

    bool reliable = IsSerialReliable(serial);
    if (outSerialReliable) *outSerialReliable = reliable;

    if (reliable) {
        return normModel + "::" + NormalizeIdToken(serial);
    }

    std::string fb = pnpFallback.empty() ? normModel : pnpFallback;
    std::ostringstream oss;
    oss << normModel << "::FALLBACK_" << std::hex << std::uppercase << std::setw(16) << std::setfill('0') << Fnv1a64(fb);
    return oss.str();
}

const AtaAttrEntry* FindAtaAttr(const AtaSmartValues& vals, uint8_t id) {
    for (int i = 0; i < 30; ++i) {
        if (vals.attrs[i].id == id) return &vals.attrs[i];
    }
    return nullptr;
}

const AtaThreshEntry* FindAtaThresh(const AtaSmartThresholds& thresh, uint8_t id) {
    for (int i = 0; i < 30; ++i) {
        if (thresh.entries[i].id == id) return &thresh.entries[i];
    }
    return nullptr;
}

MediaType ClassifyAtaMedia(uint16_t rotationRate,
                           bool hasSeekPenaltyKnown,
                           bool hasSeekPenalty,
                           const AtaSmartValues* smartValues,
                           const std::string& model) {
    // Priority 1: ATA8-ACS IDENTIFY Word 217
    if (rotationRate == 0x0001) return MediaType::SataSsd;
    if (rotationRate >= 0x0401 && rotationRate <= 0xFFFE) return MediaType::Hdd;

    // Priority 2: SMART attribute signatures
    if (smartValues) {
        bool hasSpinOrHeadAttr =
            FindAtaAttr(*smartValues, 0x0A) != nullptr ||
            FindAtaAttr(*smartValues, 0x0B) != nullptr ||
            FindAtaAttr(*smartValues, 0xC1) != nullptr;
        const AtaAttrEntry* a03 = FindAtaAttr(*smartValues, 0x03);
        if (a03 && DecodeRaw32(a03->raw) > 0) {
            hasSpinOrHeadAttr = true;
        }

        bool hasSsdAttr =
            FindAtaAttr(*smartValues, 0xCA) != nullptr ||
            FindAtaAttr(*smartValues, 0xA9) != nullptr ||
            FindAtaAttr(*smartValues, 0xB1) != nullptr ||
            FindAtaAttr(*smartValues, 0xAD) != nullptr ||
            FindAtaAttr(*smartValues, 0xE6) != nullptr ||
            FindAtaAttr(*smartValues, 0xE7) != nullptr ||
            FindAtaAttr(*smartValues, 0xE8) != nullptr ||
            FindAtaAttr(*smartValues, 0xAB) != nullptr ||
            FindAtaAttr(*smartValues, 0xAC) != nullptr;

        if (hasSsdAttr && !hasSpinOrHeadAttr) return MediaType::SataSsd;
        if (hasSpinOrHeadAttr && !hasSsdAttr) return MediaType::Hdd;
    }

    // Priority 3: OS Seek Penalty query
    if (hasSeekPenaltyKnown) {
        return hasSeekPenalty ? MediaType::Hdd : MediaType::SataSsd;
    }

    // Priority 4: Specific model keywords (check SSD models before HDD models; avoid bare WD/ST/TOSHIBA)
    std::string up = ToUpperAscii(model);
    if (up.find("SSD") != std::string::npos ||
        up.find("SOLID") != std::string::npos ||
        up.find("FLASH") != std::string::npos ||
        up.rfind("WDS", 0) == 0 ||
        up.find("SA400") != std::string::npos ||
        up.find("SA500") != std::string::npos ||
        up.find("MX500") != std::string::npos ||
        up.find("BX500") != std::string::npos ||
        up.find("860 EVO") != std::string::npos ||
        up.find("870 EVO") != std::string::npos ||
        up.find("870 QVO") != std::string::npos ||
        up.find("TR200") != std::string::npos ||
        up.find("Q300") != std::string::npos ||
        up.find("SU650") != std::string::npos ||
        up.find("SU800") != std::string::npos ||
        up.find("KC600") != std::string::npos ||
        up.find("UV500") != std::string::npos) {
        return MediaType::SataSsd;
    }

    if (up.find("HDD") != std::string::npos ||
        up.find("ELEMENTS") != std::string::npos ||
        up.find("EXPANSION") != std::string::npos ||
        up.find("BACKUP PLUS") != std::string::npos ||
        up.find("SEAGATE BASIC") != std::string::npos ||
        up.find("MY PASSPORT") != std::string::npos ||
        up.find("EZEX") != std::string::npos ||
        up.find("EZAZ") != std::string::npos ||
        up.find("PURX") != std::string::npos ||
        up.find("DM00") != std::string::npos ||
        up.find("LM0") != std::string::npos ||
        up.find("VN0") != std::string::npos ||
        up.find("NM0") != std::string::npos ||
        up.find("MQ01") != std::string::npos ||
        up.find("MQ04") != std::string::npos ||
        up.find("DT01") != std::string::npos ||
        up.find("HDWD") != std::string::npos ||
        up.find("HGST") != std::string::npos ||
        up.find("HITACHI") != std::string::npos) {
        return MediaType::Hdd;
    }

    return MediaType::Hdd;
}

void AnalyzeNvmeSmart(const uint8_t buf[512], DiskSnapshot& snap) {
    snap.mediaType = MediaType::NvmeSsd;
    snap.smartReadable = true;
    snap.health = HealthLevel::Normal;
    snap.metrics.clear();
    snap.abnormalReasons.clear();
    snap.cautionReasons.clear();

    // [01] Critical Warning (Byte 0)
    uint8_t critWarn = buf[0];
    snap.criticalWarning = critWarn;
    {
        DiskMetric m;
        m.key = "critical_warning";
        m.code = "01";
        m.label = "严重警告标志 (Critical Warning)";
        m.supported = true;
        m.numericValue = static_cast<double>(critWarn);
        m.rawInteger = critWarn;
        m.isInteger = true;
        m.higherIsWorse = true;
        std::ostringstream oss;
        oss << "0x" << std::hex << std::uppercase << std::setw(2) << std::setfill('0') << static_cast<int>(critWarn);
        m.displayValue = oss.str();
        m.note = DecodeNvmeCriticalWarning(critWarn);
        if (critWarn != 0) {
            m.severity = MetricSeverity::Abnormal;
            EscalateHealth(snap, HealthLevel::Abnormal);
            snap.abnormalReasons.push_back("01 严重警告非零 (" + m.note + ")");
        } else {
            m.severity = MetricSeverity::Normal;
        }
        snap.metrics.push_back(m);
    }

    // [02] Composite Temperature (Bytes 1..2, Kelvin)
    uint16_t tempK = ReadLe16(&buf[1]);
    if (tempK >= 200 && tempK <= 500) {
        int tempC = static_cast<int>(tempK) - 273;
        snap.temperatureC = tempC;
        DiskMetric m;
        m.key = "temperature_c";
        m.code = "02";
        m.label = "复合温度 (Composite Temperature)";
        m.supported = true;
        m.numericValue = static_cast<double>(tempC);
        m.rawInteger = static_cast<uint64_t>(tempC < 0 ? 0 : tempC);
        m.isInteger = true;
        m.unit = "°C";
        m.displayValue = std::to_string(tempC) + " °C";
        m.higherIsWorse = true;
        if (tempC >= 80) {
            m.severity = MetricSeverity::Abnormal;
            m.note = "温度过高 (>= 80°C)";
            EscalateHealth(snap, HealthLevel::Abnormal);
            snap.abnormalReasons.push_back("02 温度过高 (" + std::to_string(tempC) + " °C)");
        } else if (tempC >= 70) {
            m.severity = MetricSeverity::Caution;
            m.note = "温度偏高 (>= 70°C)";
            EscalateHealth(snap, HealthLevel::Caution);
            snap.cautionReasons.push_back("02 温度偏高 (" + std::to_string(tempC) + " °C)");
        } else {
            m.severity = MetricSeverity::Normal;
            m.note = "正常";
        }
        snap.metrics.push_back(m);
    } else {
        snap.metrics.push_back(MakeUnsupportedMetric("temperature_c", "02", "复合温度 (Composite Temperature)", "°C", true, false));
    }

    // [03] Available Spare & [04] Available Spare Threshold
    uint8_t availSpare = buf[3];
    uint8_t availThresh = buf[4];
    snap.availableSparePct = availSpare;
    snap.availableSpareThresholdPct = availThresh;
    {
        DiskMetric m;
        m.key = "available_spare_pct";
        m.code = "03";
        m.label = "可用备用空间 (Available Spare)";
        m.supported = true;
        m.numericValue = static_cast<double>(availSpare);
        m.rawInteger = availSpare;
        m.unit = "%";
        m.displayValue = std::to_string(availSpare) + "%";
        m.lowerIsWorse = true;
        if (availSpare < availThresh) {
            m.severity = MetricSeverity::Abnormal;
            m.note = "低于阈值 " + std::to_string(availThresh) + "%";
            EscalateHealth(snap, HealthLevel::Abnormal);
            snap.abnormalReasons.push_back("03 可用备用空间低于阈值 (" + std::to_string(availSpare) + "% < " + std::to_string(availThresh) + "%)");
        } else {
            m.severity = MetricSeverity::Normal;
            m.note = "阈值 " + std::to_string(availThresh) + "%，正常";
        }
        snap.metrics.push_back(m);
    }

    // [05] Percentage Used
    uint8_t pctUsed = buf[5];
    snap.lifeUsedPct = pctUsed;
    snap.lifeLeftPct = (pctUsed >= 100) ? 0 : (100 - static_cast<int>(pctUsed));
    {
        DiskMetric m;
        m.key = "life_used_pct";
        m.code = "05";
        m.label = "寿命消耗比例 (Percentage Used)";
        m.supported = true;
        m.numericValue = static_cast<double>(pctUsed);
        m.rawInteger = pctUsed;
        m.unit = "%";
        m.displayValue = std::to_string(pctUsed) + "% (剩余 " + std::to_string(*snap.lifeLeftPct) + "%)";
        m.higherIsWorse = true;
        if (pctUsed >= 100) {
            m.severity = MetricSeverity::Abnormal;
            m.note = "已达到或超过设计寿命";
            EscalateHealth(snap, HealthLevel::Abnormal);
            snap.abnormalReasons.push_back("05 寿命消耗 >= 100%");
        } else if (pctUsed >= 90) {
            m.severity = MetricSeverity::Caution;
            m.note = "剩余寿命不足 10%";
            EscalateHealth(snap, HealthLevel::Caution);
            snap.cautionReasons.push_back("05 寿命消耗 >= 90%");
        } else {
            m.severity = MetricSeverity::Normal;
            m.note = "正常";
        }
        snap.metrics.push_back(m);
    }

    // [06] Data Units Read (16-byte LE, unit = 1000 * 512 bytes)
    uint64_t dataReadLo = ReadLe64(&buf[32]);
    uint64_t readBytes = (dataReadLo > UINT64_MAX / 512000ULL) ? UINT64_MAX : (dataReadLo * 512000ULL);
    snap.readBytes = readBytes;
    {
        DiskMetric m;
        m.key = "read_gb";
        m.code = "06";
        m.label = "累计读取量 (Data Units Read)";
        m.supported = true;
        m.numericValue = static_cast<double>(readBytes) / 1e9;
        m.rawInteger = dataReadLo;
        m.isInteger = false;
        m.unit = "GB";
        m.displayValue = FormatBytesDual(readBytes);
        m.note = "原始计数 " + std::to_string(dataReadLo);
        m.severity = MetricSeverity::Info;
        snap.metrics.push_back(m);
    }

    // [07] Data Units Written (16-byte LE, unit = 1000 * 512 bytes)
    uint64_t dataWrittenLo = ReadLe64(&buf[48]);
    uint64_t writeBytes = (dataWrittenLo > UINT64_MAX / 512000ULL) ? UINT64_MAX : (dataWrittenLo * 512000ULL);
    snap.writeBytes = writeBytes;
    {
        DiskMetric m;
        m.key = "write_gb";
        m.code = "07";
        m.label = "累计写入量 (Data Units Written)";
        m.supported = true;
        m.numericValue = static_cast<double>(writeBytes) / 1e9;
        m.rawInteger = dataWrittenLo;
        m.isInteger = false;
        m.unit = "GB";
        m.displayValue = FormatBytesDual(writeBytes);
        m.note = "原始计数 " + std::to_string(dataWrittenLo);
        m.severity = MetricSeverity::Info;
        snap.metrics.push_back(m);
    }

    // [0A] Controller Busy Time (Bytes 96..111, minutes)
    uint64_t busyMin = ReadLe64(&buf[96]);
    snap.controllerBusyMin = busyMin;
    {
        DiskMetric m;
        m.key = "controller_busy_min";
        m.code = "0A";
        m.label = "控制器忙碌时间 (Controller Busy Time)";
        m.supported = true;
        m.numericValue = static_cast<double>(busyMin);
        m.rawInteger = busyMin;
        m.unit = "分钟";
        m.displayValue = std::to_string(busyMin) + " 分钟 (" + FormatFixed(static_cast<double>(busyMin) / 60.0, 1) + " 小时)";
        m.note = "I/O 活动累计时长";
        m.severity = MetricSeverity::Info;
        snap.metrics.push_back(m);
    }

    // [0B] Power Cycles (Bytes 112..127)
    uint64_t powerCycles = ReadLe64(&buf[112]);
    snap.powerCycles = powerCycles;
    {
        DiskMetric m;
        m.key = "power_cycles";
        m.code = "0B";
        m.label = "通电次数 (Power Cycles)";
        m.supported = true;
        m.numericValue = static_cast<double>(powerCycles);
        m.rawInteger = powerCycles;
        m.unit = "次";
        m.displayValue = FormatIntWithUnit(powerCycles, "次");
        m.note = "通电/断电循环计数";
        m.severity = MetricSeverity::Info;
        snap.metrics.push_back(m);
    }

    // [0C] Power On Hours (Bytes 128..143)
    uint64_t powerHours = ReadLe64(&buf[128]);
    snap.powerOnHours = powerHours;
    {
        DiskMetric m;
        m.key = "power_on_hours";
        m.code = "0C";
        m.label = "通电时间 (Power On Hours)";
        m.supported = true;
        m.numericValue = static_cast<double>(powerHours);
        m.rawInteger = powerHours;
        m.unit = "小时";
        m.displayValue = std::to_string(powerHours) + " 小时 (约 " + FormatFixed(static_cast<double>(powerHours) / 24.0, 1) + " 天)";
        m.note = "累计运行时间";
        m.severity = MetricSeverity::Info;
        snap.metrics.push_back(m);
    }

    // [0D] Unsafe Shutdowns (Bytes 144..159)
    uint64_t unsafeShutdowns = ReadLe64(&buf[144]);
    snap.unsafeShutdowns = unsafeShutdowns;
    {
        DiskMetric m;
        m.key = "unsafe_shutdowns";
        m.code = "0D";
        m.label = "不安全关机次数 (Unsafe Shutdowns)";
        m.supported = true;
        m.numericValue = static_cast<double>(unsafeShutdowns);
        m.rawInteger = unsafeShutdowns;
        m.unit = "次";
        m.displayValue = FormatIntWithUnit(unsafeShutdowns, "次");
        m.higherIsWorse = true;
        m.note = "异常断电/强制关机计数，关注历史增量";
        m.severity = MetricSeverity::Info;
        snap.metrics.push_back(m);
    }

    // [0E] Media and Data Integrity Errors (Bytes 160..175)
    uint64_t mediaErrors = ReadLe64(&buf[160]);
    snap.mediaErrors = mediaErrors;
    {
        DiskMetric m;
        m.key = "media_errors";
        m.code = "0E";
        m.label = "介质与数据完整性错误 (Media Errors)";
        m.supported = true;
        m.numericValue = static_cast<double>(mediaErrors);
        m.rawInteger = mediaErrors;
        m.unit = "次";
        m.displayValue = std::to_string(mediaErrors);
        m.higherIsWorse = true;
        if (mediaErrors > 0) {
            m.severity = MetricSeverity::Abnormal;
            m.note = "检测到未恢复的介质或数据校验错误";
            EscalateHealth(snap, HealthLevel::Abnormal);
            snap.abnormalReasons.push_back("0E 介质与数据完整性错误 > 0 (" + std::to_string(mediaErrors) + ")");
        } else {
            m.severity = MetricSeverity::Normal;
            m.note = "正常";
        }
        snap.metrics.push_back(m);
    }

    // [0F] Error Information Log Entries (Bytes 176..191) - tracked for delta, not static >1 alarm
    uint64_t errorLogs = ReadLe64(&buf[176]);
    snap.errorLogEntries = errorLogs;
    {
        DiskMetric m;
        m.key = "error_log_entries";
        m.code = "0F";
        m.label = "错误日志条目数 (Error Log Entries)";
        m.supported = true;
        m.numericValue = static_cast<double>(errorLogs);
        m.rawInteger = errorLogs;
        m.unit = "条";
        m.displayValue = std::to_string(errorLogs);
        m.higherIsWorse = true;
        m.severity = MetricSeverity::Info;
        m.note = "含驱动/工具探测不支持命令的记录，以历史增量为准";
        snap.metrics.push_back(m);
    }

    // [10] Warning Composite Temperature Time (Bytes 192..195, minutes)
    uint32_t warnTempMin = ReadLe32(&buf[192]);
    snap.overtempWarningMin = warnTempMin;
    {
        DiskMetric m;
        m.key = "overtemp_warning_min";
        m.code = "10";
        m.label = "过温警告累计时长 (Warning Temp Time)";
        m.supported = true;
        m.numericValue = static_cast<double>(warnTempMin);
        m.rawInteger = warnTempMin;
        m.unit = "分钟";
        m.displayValue = FormatIntWithUnit(warnTempMin, "分钟");
        m.higherIsWorse = true;
        if (warnTempMin > 0) {
            m.severity = MetricSeverity::Caution;
            m.note = "曾达到过温警告阈值";
            EscalateHealth(snap, HealthLevel::Caution);
            snap.cautionReasons.push_back("10 曾出现过温警告 (" + std::to_string(warnTempMin) + " 分钟)");
        } else {
            m.severity = MetricSeverity::Normal;
            m.note = "正常";
        }
        snap.metrics.push_back(m);
    }

    // [11] Critical Composite Temperature Time (Bytes 196..199, minutes)
    uint32_t critTempMin = ReadLe32(&buf[196]);
    snap.overtempCriticalMin = critTempMin;
    {
        DiskMetric m;
        m.key = "overtemp_critical_min";
        m.code = "11";
        m.label = "严重过温累计时长 (Critical Temp Time)";
        m.supported = true;
        m.numericValue = static_cast<double>(critTempMin);
        m.rawInteger = critTempMin;
        m.unit = "分钟";
        m.displayValue = FormatIntWithUnit(critTempMin, "分钟");
        m.higherIsWorse = true;
        if (critTempMin > 0) {
            m.severity = MetricSeverity::Abnormal;
            m.note = "曾达到严重过温阈值";
            EscalateHealth(snap, HealthLevel::Abnormal);
            snap.abnormalReasons.push_back("11 曾出现严重过温 (" + std::to_string(critTempMin) + " 分钟)");
        } else {
            m.severity = MetricSeverity::Normal;
            m.note = "正常";
        }
        snap.metrics.push_back(m);
    }

    // [12]/[13] Thermal Management T1/T2 Transition Counts (NVMe 1.3+, Bytes 216..223)
    uint32_t t1Count = ReadLe32(&buf[216]);
    uint32_t t2Count = ReadLe32(&buf[220]);
    uint64_t totalThrottle = static_cast<uint64_t>(t1Count) + static_cast<uint64_t>(t2Count);
    if (totalThrottle > 0) {
        DiskMetric m;
        m.key = "thermal_throttle_count";
        m.code = "12";
        m.label = "温控降频触发次数 (Thermal Transitions T1+T2)";
        m.supported = true;
        m.numericValue = static_cast<double>(totalThrottle);
        m.rawInteger = totalThrottle;
        m.unit = "次";
        m.displayValue = std::to_string(totalThrottle) + " 次 (T1:" + std::to_string(t1Count) + " / T2:" + std::to_string(t2Count) + ")";
        m.higherIsWorse = true;
        m.severity = MetricSeverity::Info;
        m.note = "温控降频累计次数";
        snap.metrics.push_back(m);
    }
}

void AnalyzeAtaSmart(const AtaSmartValues& vals,
                     const AtaSmartThresholds* thresh,
                     bool smartStatusKnown,
                     bool smartStatusExceeded,
                     MediaType mediaType,
                     DiskSnapshot& snap) {
    snap.mediaType = mediaType;
    snap.smartReadable = true;
    snap.health = HealthLevel::Normal;
    snap.metrics.clear();
    snap.rawAttrs.clear();
    snap.abnormalReasons.clear();
    snap.cautionReasons.clear();

    // Populate raw attribute list & evaluate threshold violations (0xD1)
    int preFailBreaches = 0;
    int advisoryBreaches = 0;
    for (int i = 0; i < 30; ++i) {
        const auto& a = vals.attrs[i];
        if (a.id == 0x00 || a.id == 0xFF) continue;

        RawSmartAttr ra;
        ra.id = a.id;
        ra.flags = a.flags;
        ra.current = a.current;
        ra.worst = a.worst;
        ra.raw48 = DecodeRaw48(a.raw);
        std::memcpy(ra.rawBytes, a.raw, 6);
        ra.name = GetAtaAttributeName(a.id, mediaType);
        if (thresh) {
            const AtaThreshEntry* te = FindAtaThresh(*thresh, a.id);
            if (te) {
                ra.threshold = te->threshold;
                ra.hasThreshold = true;
                if (ra.threshold > 0 && ra.current <= ra.threshold) {
                    std::ostringstream idHex;
                    idHex << std::hex << std::uppercase << std::setw(2) << std::setfill('0') << static_cast<int>(ra.id);
                    if ((ra.flags & 0x0001) != 0) {
                        ++preFailBreaches;
                        EscalateHealth(snap, HealthLevel::Abnormal);
                        snap.abnormalReasons.push_back(
                            "Pre-Fail 属性 [" + idHex.str() + "] 当前值(" + std::to_string(ra.current) +
                            ") <= 阈值(" + std::to_string(ra.threshold) + ")");
                    } else {
                        ++advisoryBreaches;
                        EscalateHealth(snap, HealthLevel::Caution);
                        snap.cautionReasons.push_back(
                            "属性 [" + idHex.str() + "] 当前值(" + std::to_string(ra.current) +
                            ") <= 阈值(" + std::to_string(ra.threshold) + ")");
                    }
                }
            }
        }
        snap.rawAttrs.push_back(ra);
    }

    auto fillNorm = [&](DiskMetric& m, const AtaAttrEntry* a) {
        if (!a) return;
        m.currentNorm = a->current;
        m.worstNorm = a->worst;
        if (thresh) {
            const AtaThreshEntry* te = FindAtaThresh(*thresh, a->id);
            if (te) m.thresholdNorm = te->threshold;
        }
    };

    // Global SMART Return Status (0xDA) + Threshold breach summary (equivalent to NVMe Critical Warning)
    {
        bool anyWarning = (smartStatusKnown && smartStatusExceeded) || preFailBreaches > 0;
        snap.smartThresholdExceeded = anyWarning;
        snap.criticalWarning = anyWarning ? 1u : 0u;
        DiskMetric m;
        m.key = "critical_warning";
        m.code = "DA";
        m.label = "SMART 全局告警标志 (Status / Threshold)";
        m.supported = smartStatusKnown || (thresh != nullptr);
        m.numericValue = anyWarning ? 1.0 : 0.0;
        m.rawInteger = anyWarning ? 1ULL : 0ULL;
        m.higherIsWorse = true;
        if (!m.supported) {
            m.displayValue = "未查询到阈值表";
            m.severity = MetricSeverity::Info;
            m.note = "控制器未返回 0xDA/0xD1 状态";
            m.chartable = false;
        } else if (anyWarning) {
            m.displayValue = "触发告警";
            m.severity = MetricSeverity::Abnormal;
            std::ostringstream note;
            if (smartStatusKnown && smartStatusExceeded) note << "SMART 0xDA 报告阈值超限; ";
            if (preFailBreaches > 0) note << preFailBreaches << " 项 Pre-Fail 属性触达阈值";
            m.note = note.str();
            EscalateHealth(snap, HealthLevel::Abnormal);
            if (smartStatusKnown && smartStatusExceeded) {
                snap.abnormalReasons.push_back("SMART Return Status (0xDA) 报告阈值超限");
            }
        } else if (advisoryBreaches > 0) {
            m.displayValue = "常规项触达阈值";
            m.severity = MetricSeverity::Caution;
            m.note = std::to_string(advisoryBreaches) + " 项非 Pre-Fail 属性触达阈值";
        } else {
            m.displayValue = "0 (正常)";
            m.severity = MetricSeverity::Normal;
            m.note = "SMART 全局状态与阈值检查正常";
        }
        snap.metrics.push_back(m);
    }

    // Temperature: prefer C2, fallback BE
    const AtaAttrEntry* aTemp = FindAtaAttr(vals, 0xC2);
    uint8_t tempId = 0xC2;
    if (!aTemp) {
        aTemp = FindAtaAttr(vals, 0xBE);
        tempId = 0xBE;
    }
    if (aTemp) {
        auto tempC = DecodeAtaTemperatureC(tempId, aTemp->raw, aTemp->current);
        if (tempC.has_value()) {
            snap.temperatureC = *tempC;
            DiskMetric m;
            m.key = "temperature_c";
            m.code = (tempId == 0xC2) ? "C2" : "BE";
            m.label = "当前温度 (Temperature)";
            m.supported = true;
            m.numericValue = static_cast<double>(*tempC);
            m.rawInteger = static_cast<uint64_t>(*tempC < 0 ? 0 : *tempC);
            m.unit = "°C";
            m.displayValue = std::to_string(*tempC) + " °C";
            m.higherIsWorse = true;
            fillNorm(m, aTemp);
            int warnT = (mediaType == MediaType::Hdd) ? 50 : 65;
            int critT = (mediaType == MediaType::Hdd) ? 60 : 75;
            if (*tempC >= critT) {
                m.severity = MetricSeverity::Abnormal;
                m.note = "温度过高 (>= " + std::to_string(critT) + "°C)";
                EscalateHealth(snap, HealthLevel::Abnormal);
                snap.abnormalReasons.push_back(m.code + " 温度过高 (" + std::to_string(*tempC) + " °C)");
            } else if (*tempC >= warnT) {
                m.severity = MetricSeverity::Caution;
                m.note = "温度偏高 (>= " + std::to_string(warnT) + "°C)";
                EscalateHealth(snap, HealthLevel::Caution);
                snap.cautionReasons.push_back(m.code + " 温度偏高 (" + std::to_string(*tempC) + " °C)");
            } else {
                m.severity = MetricSeverity::Normal;
                m.note = "正常";
            }
            snap.metrics.push_back(m);
        } else {
            snap.metrics.push_back(MakeUnsupportedMetric("temperature_c", "C2", "当前温度 (Temperature)", "°C", true, false));
        }
    } else {
        snap.metrics.push_back(MakeUnsupportedMetric("temperature_c", "C2", "当前温度 (Temperature)", "°C", true, false));
    }

    // [09] Power-On Hours (both HDD & SATA SSD)
    if (const AtaAttrEntry* a09 = FindAtaAttr(vals, 0x09)) {
        uint64_t hours = DecodeRaw32(a09->raw);
        snap.powerOnHours = hours;
        DiskMetric m;
        m.key = "power_on_hours";
        m.code = "09";
        m.label = "通电时间 (Power-On Hours)";
        m.supported = true;
        m.numericValue = static_cast<double>(hours);
        m.rawInteger = hours;
        m.unit = "小时";
        m.displayValue = std::to_string(hours) + " 小时 (约 " + FormatFixed(static_cast<double>(hours) / 24.0, 1) + " 天)";
        m.note = "累计运行时间";
        m.severity = MetricSeverity::Info;
        fillNorm(m, a09);
        snap.metrics.push_back(m);
    } else {
        snap.metrics.push_back(MakeUnsupportedMetric("power_on_hours", "09", "通电时间 (Power-On Hours)", "小时", false, false));
    }

    // [0C] Power Cycle Count (both HDD & SATA SSD)
    if (const AtaAttrEntry* a0C = FindAtaAttr(vals, 0x0C)) {
        uint64_t cycles = DecodeRaw32(a0C->raw);
        snap.powerCycles = cycles;
        DiskMetric m;
        m.key = "power_cycles";
        m.code = "0C";
        m.label = "通电次数 (Power Cycle Count)";
        m.supported = true;
        m.numericValue = static_cast<double>(cycles);
        m.rawInteger = cycles;
        m.unit = "次";
        m.displayValue = FormatIntWithUnit(cycles, "次");
        m.note = "整盘通电/断电循环计数";
        m.severity = MetricSeverity::Info;
        fillNorm(m, a0C);
        snap.metrics.push_back(m);
    } else {
        snap.metrics.push_back(MakeUnsupportedMetric("power_cycles", "0C", "通电次数 (Power Cycle Count)", "次", false, false));
    }

    // [04] Start/Stop Count (HDD)
    if (mediaType == MediaType::Hdd) {
        if (const AtaAttrEntry* a04 = FindAtaAttr(vals, 0x04)) {
            uint64_t startStop = DecodeRaw32(a04->raw);
            snap.startStopCount = startStop;
            DiskMetric m;
            m.key = "start_stop_count";
            m.code = "04";
            m.label = "主轴启停次数 (Start/Stop Count)";
            m.supported = true;
            m.numericValue = static_cast<double>(startStop);
            m.rawInteger = startStop;
            m.unit = "次";
            m.displayValue = FormatIntWithUnit(startStop, "次");
            m.note = "含节能休眠启停，建议与 0C 对比观察";
            m.severity = MetricSeverity::Info;
            fillNorm(m, a04);
            snap.metrics.push_back(m);
        } else {
            snap.metrics.push_back(MakeUnsupportedMetric("start_stop_count", "04", "主轴启停次数 (Start/Stop Count)", "次", false, false));
        }
    }

    // [C0] or [AE] Unsafe Shutdowns / Power-Off Retract Count
    const AtaAttrEntry* aUnsafe = FindAtaAttr(vals, 0xC0);
    std::string unsafeCode = "C0";
    if (!aUnsafe && mediaType == MediaType::SataSsd) {
        aUnsafe = FindAtaAttr(vals, 0xAE);
        unsafeCode = "AE";
    }
    if (aUnsafe) {
        uint64_t unsafeCnt = DecodeRaw32(aUnsafe->raw);
        snap.unsafeShutdowns = unsafeCnt;
        DiskMetric m;
        m.key = "unsafe_shutdowns";
        m.code = unsafeCode;
        m.label = (mediaType == MediaType::Hdd)
                      ? "不安全关机/断电磁头收回 (Power-Off Retract)"
                      : "不安全关机/异常断电次数 (Unsafe Shutdowns)";
        m.supported = true;
        m.numericValue = static_cast<double>(unsafeCnt);
        m.rawInteger = unsafeCnt;
        m.unit = "次";
        m.displayValue = FormatIntWithUnit(unsafeCnt, "次");
        m.higherIsWorse = true;
        m.note = "关注历史增量 Δ，新增表明发生异常断电或强拔";
        m.severity = MetricSeverity::Info;
        fillNorm(m, aUnsafe);
        snap.metrics.push_back(m);
    } else {
        snap.metrics.push_back(MakeUnsupportedMetric(
            "unsafe_shutdowns", "C0",
            (mediaType == MediaType::Hdd) ? "不安全关机/断电磁头收回 (Power-Off Retract)" : "不安全关机/异常断电次数 (Unsafe Shutdowns)",
            "次", true, false));
    }

    // [05] Reallocated Sectors / Blocks
    if (const AtaAttrEntry* a05 = FindAtaAttr(vals, 0x05)) {
        uint64_t v05 = DecodeRaw32(a05->raw);
        snap.reallocatedSectors = v05;
        DiskMetric m;
        m.key = "reallocated_sectors";
        m.code = "05";
        m.label = (mediaType == MediaType::SataSsd) ? "重映射闪存块 (Reallocated Blocks)" : "重新分配扇区数 (Reallocated Sectors)";
        m.supported = true;
        m.numericValue = static_cast<double>(v05);
        m.rawInteger = v05;
        m.unit = "个";
        m.displayValue = std::to_string(v05);
        m.higherIsWorse = true;
        fillNorm(m, a05);
        if (v05 > 0) {
            m.severity = MetricSeverity::Abnormal;
            m.note = "存在已替换的坏扇区/坏块";
            EscalateHealth(snap, HealthLevel::Abnormal);
            snap.abnormalReasons.push_back("05 重映射计数 > 0 (" + std::to_string(v05) + ")");
        } else {
            m.severity = MetricSeverity::Normal;
            m.note = "正常";
        }
        snap.metrics.push_back(m);
    } else if (mediaType == MediaType::Hdd) {
        snap.metrics.push_back(MakeUnsupportedMetric("reallocated_sectors", "05", "重新分配扇区数 (Reallocated Sectors)", "个", true, false));
    }

    // [C5] Current Pending Sector Count
    if (const AtaAttrEntry* aC5 = FindAtaAttr(vals, 0xC5)) {
        uint64_t vC5 = DecodeRaw32(aC5->raw);
        snap.pendingSectors = vC5;
        DiskMetric m;
        m.key = "pending_sectors";
        m.code = "C5";
        m.label = "当前待映射扇区数 (Current Pending Sector)";
        m.supported = true;
        m.numericValue = static_cast<double>(vC5);
        m.rawInteger = vC5;
        m.unit = "个";
        m.displayValue = std::to_string(vC5);
        m.higherIsWorse = true;
        fillNorm(m, aC5);
        if (vC5 > 0) {
            m.severity = MetricSeverity::Abnormal;
            m.note = "存在不稳定待映射扇区";
            EscalateHealth(snap, HealthLevel::Abnormal);
            snap.abnormalReasons.push_back("C5 待映射扇区数 > 0 (" + std::to_string(vC5) + ")");
        } else {
            m.severity = MetricSeverity::Normal;
            m.note = "正常";
        }
        snap.metrics.push_back(m);
    } else if (mediaType == MediaType::Hdd) {
        snap.metrics.push_back(MakeUnsupportedMetric("pending_sectors", "C5", "当前待映射扇区数 (Current Pending Sector)", "个", true, false));
    }

    // [C6] Uncorrectable Sector Count
    if (const AtaAttrEntry* aC6 = FindAtaAttr(vals, 0xC6)) {
        uint64_t vC6 = DecodeRaw32(aC6->raw);
        snap.uncorrectableSectors = vC6;
        DiskMetric m;
        m.key = "uncorrectable_sectors";
        m.code = "C6";
        m.label = "无法修复扇区数 (Uncorrectable Sector)";
        m.supported = true;
        m.numericValue = static_cast<double>(vC6);
        m.rawInteger = vC6;
        m.unit = "个";
        m.displayValue = std::to_string(vC6);
        m.higherIsWorse = true;
        fillNorm(m, aC6);
        if (vC6 > 0) {
            m.severity = MetricSeverity::Abnormal;
            m.note = "存在不可纠错坏扇区";
            EscalateHealth(snap, HealthLevel::Abnormal);
            snap.abnormalReasons.push_back("C6 无法修复扇区数 > 0 (" + std::to_string(vC6) + ")");
        } else {
            m.severity = MetricSeverity::Normal;
            m.note = "正常";
        }
        snap.metrics.push_back(m);
    } else if (mediaType == MediaType::Hdd) {
        snap.metrics.push_back(MakeUnsupportedMetric("uncorrectable_sectors", "C6", "无法修复扇区数 (Uncorrectable Sector)", "个", true, false));
    }

    // [BB] Reported Uncorrectable Errors (important for both HDD e.g. Seagate and SATA SSD)
    if (const AtaAttrEntry* aBB = FindAtaAttr(vals, 0xBB)) {
        uint64_t vBB = DecodeRaw32(aBB->raw);
        snap.reportedUncorrectable = vBB;
        DiskMetric m;
        m.key = "reported_uncorrectable";
        m.code = "BB";
        m.label = "报告的不可纠正错误 (Reported Uncorrectable)";
        m.supported = true;
        m.numericValue = static_cast<double>(vBB);
        m.rawInteger = vBB;
        m.unit = "次";
        m.displayValue = std::to_string(vBB) + " (当前值 " + std::to_string(aBB->current) + ")";
        m.higherIsWorse = true;
        fillNorm(m, aBB);
        bool bbThreshBreach = (m.thresholdNorm > 0 && static_cast<int>(aBB->current) <= m.thresholdNorm);
        bool bbHddNormDrop = (mediaType == MediaType::Hdd && aBB->current > 0 && aBB->current <= 50);
        if (vBB > 0 || bbThreshBreach || bbHddNormDrop) {
            m.severity = MetricSeverity::Abnormal;
            m.note = "存在不可纠正读取错误（请结合数据备份及时处理）";
            EscalateHealth(snap, HealthLevel::Abnormal);
            snap.abnormalReasons.push_back("BB 报告的不可纠正错误异常 (原始值 " + std::to_string(vBB) + ", 当前值 " + std::to_string(aBB->current) + ")");
        } else {
            m.severity = MetricSeverity::Normal;
            m.note = "正常";
        }
        snap.metrics.push_back(m);
    }

    // [C7] UltraDMA CRC Error Count (both HDD & SATA SSD)
    if (const AtaAttrEntry* aC7 = FindAtaAttr(vals, 0xC7)) {
        uint64_t vC7 = DecodeRaw32(aC7->raw);
        snap.crcErrors = vC7;
        DiskMetric m;
        m.key = "crc_errors";
        m.code = "C7";
        m.label = "接口 CRC 传输错误 (UltraDMA CRC Error)";
        m.supported = true;
        m.numericValue = static_cast<double>(vC7);
        m.rawInteger = vC7;
        m.unit = "次";
        m.displayValue = std::to_string(vC7);
        m.higherIsWorse = true;
        fillNorm(m, aC7);
        if (vC7 > 10) {
            m.severity = MetricSeverity::Caution;
            m.note = "历史值 > 10，请检查 SATA 数据线/接口并关注历史增量 Δ";
            EscalateHealth(snap, HealthLevel::Caution);
            snap.cautionReasons.push_back("C7 接口 CRC 错误 (" + std::to_string(vC7) + ")，需观察是否继续增长");
        } else if (vC7 > 0) {
            m.severity = MetricSeverity::Caution;
            m.note = "曾有线缆/接口传输错误，观察增量是否为 0";
            EscalateHealth(snap, HealthLevel::Caution);
        } else {
            m.severity = MetricSeverity::Normal;
            m.note = "正常";
        }
        snap.metrics.push_back(m);
    } else {
        snap.metrics.push_back(MakeUnsupportedMetric("crc_errors", "C7", "接口 CRC 传输错误 (UltraDMA CRC Error)", "次", true, false));
    }

    if (mediaType == MediaType::Hdd) {
        // [0A] Spin Retry Count
        if (const AtaAttrEntry* a0A = FindAtaAttr(vals, 0x0A)) {
            uint64_t v0A = DecodeRaw32(a0A->raw);
            snap.spinRetryCount = v0A;
            DiskMetric m;
            m.key = "spin_retry_count";
            m.code = "0A";
            m.label = "电机起转重试次数 (Spin Retry Count)";
            m.supported = true;
            m.numericValue = static_cast<double>(v0A);
            m.rawInteger = v0A;
            m.unit = "次";
            m.displayValue = std::to_string(v0A);
            m.higherIsWorse = true;
            fillNorm(m, a0A);
            if (v0A > 0) {
                m.severity = MetricSeverity::Abnormal;
                m.note = "电机起转异常，排查供电或机械故障";
                EscalateHealth(snap, HealthLevel::Abnormal);
                snap.abnormalReasons.push_back("0A 起转重试次数 > 0 (" + std::to_string(v0A) + ")");
            } else {
                m.severity = MetricSeverity::Normal;
                m.note = "正常";
            }
            snap.metrics.push_back(m);
        } else {
            snap.metrics.push_back(MakeUnsupportedMetric("spin_retry_count", "0A", "电机起转重试次数 (Spin Retry Count)", "次", true, false));
        }

        // [C4] Reallocation Event Count
        if (const AtaAttrEntry* aC4 = FindAtaAttr(vals, 0xC4)) {
            uint64_t vC4 = DecodeRaw32(aC4->raw);
            snap.reallocationEvents = vC4;
            DiskMetric m;
            m.key = "reallocation_events";
            m.code = "C4";
            m.label = "重映射事件计数 (Reallocation Event)";
            m.supported = true;
            m.numericValue = static_cast<double>(vC4);
            m.rawInteger = vC4;
            m.unit = "次";
            m.displayValue = std::to_string(vC4);
            m.higherIsWorse = true;
            fillNorm(m, aC4);
            if (vC4 > 0) {
                m.severity = MetricSeverity::Caution;
                m.note = "发生过扇区重映射尝试";
                EscalateHealth(snap, HealthLevel::Caution);
                snap.cautionReasons.push_back("C4 重映射事件计数 > 0 (" + std::to_string(vC4) + ")");
            } else {
                m.severity = MetricSeverity::Normal;
                m.note = "正常";
            }
            snap.metrics.push_back(m);
        }

        // [BC] Command Timeout (low 16-bit safe decode for Seagate packed counters)
        if (const AtaAttrEntry* aBC = FindAtaAttr(vals, 0xBC)) {
            uint64_t vBC = DecodeRaw16(aBC->raw);
            snap.commandTimeout = vBC;
            DiskMetric m;
            m.key = "command_timeout";
            m.code = "BC";
            m.label = "命令超时次数 (Command Timeout)";
            m.supported = true;
            m.numericValue = static_cast<double>(vBC);
            m.rawInteger = vBC;
            m.unit = "次";
            m.displayValue = std::to_string(vBC);
            m.higherIsWorse = true;
            fillNorm(m, aBC);
            if (vBC > 10) {
                m.severity = MetricSeverity::Abnormal;
                m.note = "命令超时偏多，排查供电、数据线或盘体响应卡顿";
                EscalateHealth(snap, HealthLevel::Abnormal);
                snap.abnormalReasons.push_back("BC 命令超时 > 10 (" + std::to_string(vBC) + ")");
            } else if (vBC > 0) {
                m.severity = MetricSeverity::Caution;
                m.note = "存在历史命令超时，观察是否增长";
                EscalateHealth(snap, HealthLevel::Caution);
            } else {
                m.severity = MetricSeverity::Normal;
                m.note = "正常";
            }
            snap.metrics.push_back(m);
        }

        // [C1] Load/Unload Cycle Count (ONLY when present; never fabricated as 0)
        if (const AtaAttrEntry* aC1 = FindAtaAttr(vals, 0xC1)) {
            uint64_t vC1 = DecodeRaw32(aC1->raw);
            snap.loadUnloadCycles = vC1;
            DiskMetric m;
            m.key = "load_unload_cycles";
            m.code = "C1";
            m.label = "磁头加载/卸载循环 (Load/Unload Cycle)";
            m.supported = true;
            m.numericValue = static_cast<double>(vC1);
            m.rawInteger = vC1;
            m.unit = "次";
            m.displayValue = FormatIntWithUnit(vC1, "次");
            m.higherIsWorse = true;
            fillNorm(m, aC1);
            if (vC1 >= 600000ULL) {
                m.severity = MetricSeverity::Abnormal;
                m.note = "已超过 60 万次参考上限（注：不同型号设计寿命约 30~60 万次）";
                EscalateHealth(snap, HealthLevel::Abnormal);
                snap.abnormalReasons.push_back("C1 磁头加载/卸载 >= 600,000 次");
            } else if (vC1 >= 300000ULL) {
                m.severity = MetricSeverity::Caution;
                m.note = "已超过 30 万次（常见消费盘参考值，企业盘通常 60 万次）";
                EscalateHealth(snap, HealthLevel::Caution);
                snap.cautionReasons.push_back("C1 磁头加载/卸载 >= 300,000 次");
            } else {
                m.severity = MetricSeverity::Normal;
                m.note = "参考范围正常（常见型号设计值 30~60 万次）";
            }
            snap.metrics.push_back(m);
        } else {
            snap.metrics.push_back(MakeUnsupportedMetric("load_unload_cycles", "C1", "磁头加载/卸载循环 (Load/Unload Cycle)", "次", true, false));
        }

        // [BF] G-Sense Error Rate
        if (const AtaAttrEntry* aBF = FindAtaAttr(vals, 0xBF)) {
            uint64_t vBF = DecodeRaw32(aBF->raw);
            snap.gSenseErrors = vBF;
            DiskMetric m;
            m.key = "g_sense_errors";
            m.code = "BF";
            m.label = "机械冲击计数 (G-Sense Error Rate)";
            m.supported = true;
            m.numericValue = static_cast<double>(vBF);
            m.rawInteger = vBF;
            m.unit = "次";
            m.displayValue = std::to_string(vBF);
            m.higherIsWorse = true;
            fillNorm(m, aBF);
            m.severity = (vBF > 0) ? MetricSeverity::Info : MetricSeverity::Normal;
            m.note = (vBF > 0) ? "记录到外力震动/磕碰事件，关注增量" : "正常";
            snap.metrics.push_back(m);
        }
    } else if (mediaType == MediaType::SataSsd) {
        // Life / wear metrics with disambiguation
        bool lifePopulated = false;

        // [CA] Percentage of Drive Life Used (Crucial/Micron/etc.)
        if (const AtaAttrEntry* aCA = FindAtaAttr(vals, 0xCA)) {
            uint64_t vCA = DecodeRaw32(aCA->raw);
            if (vCA <= 255) {
                snap.lifeUsedPct = static_cast<int>(vCA);
                snap.lifeLeftPct = (vCA >= 100) ? 0 : static_cast<int>(100 - vCA);
                lifePopulated = true;
                DiskMetric m;
                m.key = "life_used_pct";
                m.code = "CA";
                m.label = "寿命消耗比例 (Percentage of Life Used)";
                m.supported = true;
                m.numericValue = static_cast<double>(vCA);
                m.rawInteger = vCA;
                m.unit = "%";
                m.displayValue = std::to_string(vCA) + "% (剩余 " + std::to_string(*snap.lifeLeftPct) + "%)";
                m.higherIsWorse = true;
                fillNorm(m, aCA);
                if (vCA >= 100) {
                    m.severity = MetricSeverity::Abnormal;
                    m.note = "寿命消耗 >= 100%";
                    EscalateHealth(snap, HealthLevel::Abnormal);
                    snap.abnormalReasons.push_back("CA 寿命消耗 >= 100%");
                } else if (vCA >= 90) {
                    m.severity = MetricSeverity::Caution;
                    m.note = "寿命消耗 >= 90%";
                    EscalateHealth(snap, HealthLevel::Caution);
                    snap.cautionReasons.push_back("CA 寿命消耗 >= 90%");
                } else {
                    m.severity = MetricSeverity::Normal;
                    m.note = "正常";
                }
                snap.metrics.push_back(m);
            }
        }

        // [E7] SSD Life Left (skip if raw[0] matches C2 temperature indicating vendor uses E7 as temp)
        if (const AtaAttrEntry* aE7 = FindAtaAttr(vals, 0xE7)) {
            bool looksLikeTemp = false;
            if (snap.temperatureC.has_value()) {
                int rawLow = static_cast<int>(aE7->raw[0]);
                if (rawLow == *snap.temperatureC && aE7->current == static_cast<uint8_t>(100 - *snap.temperatureC)) {
                    looksLikeTemp = true;
                }
            }
            if (!looksLikeTemp && aE7->current <= 100) {
                if (!lifePopulated) {
                    snap.lifeLeftPct = static_cast<int>(aE7->current);
                    snap.lifeUsedPct = 100 - static_cast<int>(aE7->current);
                    lifePopulated = true;
                }
                DiskMetric m;
                m.key = "life_left_pct";
                m.code = "E7";
                m.label = "剩余寿命 (SSD Life Left)";
                m.supported = true;
                m.numericValue = static_cast<double>(aE7->current);
                m.rawInteger = aE7->current;
                m.unit = "%";
                m.displayValue = std::to_string(aE7->current) + "%";
                m.lowerIsWorse = true;
                fillNorm(m, aE7);
                if (aE7->current <= 10) {
                    m.severity = MetricSeverity::Abnormal;
                    m.note = "剩余寿命 <= 10%";
                    EscalateHealth(snap, HealthLevel::Abnormal);
                    snap.abnormalReasons.push_back("E7 剩余寿命 <= 10% (" + std::to_string(aE7->current) + "%)");
                } else if (aE7->current <= 20) {
                    m.severity = MetricSeverity::Caution;
                    m.note = "剩余寿命 <= 20%";
                    EscalateHealth(snap, HealthLevel::Caution);
                    snap.cautionReasons.push_back("E7 剩余寿命 <= 20%");
                } else {
                    m.severity = MetricSeverity::Normal;
                    m.note = "正常";
                }
                snap.metrics.push_back(m);
            }
        }

        // [A9] Remaining Life (Phison/Maxio/Realtek SATA SSD)
        if (!lifePopulated) {
            if (const AtaAttrEntry* aA9 = FindAtaAttr(vals, 0xA9)) {
                if (aA9->current <= 100) {
                    snap.lifeLeftPct = static_cast<int>(aA9->current);
                    snap.lifeUsedPct = 100 - static_cast<int>(aA9->current);
                    lifePopulated = true;
                    DiskMetric m;
                    m.key = "life_left_pct";
                    m.code = "A9";
                    m.label = "剩余寿命 (Remaining Life)";
                    m.supported = true;
                    m.numericValue = static_cast<double>(aA9->current);
                    m.rawInteger = aA9->current;
                    m.unit = "%";
                    m.displayValue = std::to_string(aA9->current) + "%";
                    m.lowerIsWorse = true;
                    fillNorm(m, aA9);
                    if (aA9->current <= 10) {
                        m.severity = MetricSeverity::Abnormal;
                        m.note = "剩余寿命 <= 10%";
                        EscalateHealth(snap, HealthLevel::Abnormal);
                        snap.abnormalReasons.push_back("A9 剩余寿命 <= 10%");
                    } else {
                        m.severity = MetricSeverity::Normal;
                        m.note = "正常";
                    }
                    snap.metrics.push_back(m);
                }
            }
        }

        // [E8] Available Reserved Space
        if (const AtaAttrEntry* aE8 = FindAtaAttr(vals, 0xE8)) {
            snap.availableSparePct = static_cast<int>(aE8->current);
            DiskMetric m;
            m.key = "available_spare_pct";
            m.code = "E8";
            m.label = "剩余备用空间 (Available Reserved Space)";
            m.supported = true;
            m.numericValue = static_cast<double>(aE8->current);
            m.rawInteger = aE8->current;
            m.unit = "%";
            m.displayValue = std::to_string(aE8->current) + "%";
            m.lowerIsWorse = true;
            fillNorm(m, aE8);
            if (aE8->current <= 10) {
                m.severity = MetricSeverity::Abnormal;
                m.note = "备用空间不足 (<= 10%)";
                EscalateHealth(snap, HealthLevel::Abnormal);
                snap.abnormalReasons.push_back("E8 可用备用空间 <= 10%");
            } else {
                m.severity = MetricSeverity::Normal;
                m.note = "正常";
            }
            snap.metrics.push_back(m);
        }

        // [B1] / [AD] Wear Leveling Count
        const AtaAttrEntry* aWear = FindAtaAttr(vals, 0xB1);
        std::string wearCode = "B1";
        if (!aWear) {
            aWear = FindAtaAttr(vals, 0xAD);
            wearCode = "AD";
        }
        if (aWear) {
            uint64_t vWear = DecodeRaw32(aWear->raw);
            DiskMetric m;
            m.key = "wear_leveling_count";
            m.code = wearCode;
            m.label = "闪存磨损均衡/平均擦写 (Wear Leveling)";
            m.supported = true;
            m.numericValue = static_cast<double>(vWear);
            m.rawInteger = vWear;
            m.unit = "次";
            m.displayValue = std::to_string(vWear) + " (当前值 " + std::to_string(aWear->current) + ")";
            m.higherIsWorse = true;
            m.severity = MetricSeverity::Info;
            fillNorm(m, aWear);
            snap.metrics.push_back(m);
        }

        // [AB] Program Fail Count
        if (const AtaAttrEntry* aAB = FindAtaAttr(vals, 0xAB)) {
            uint64_t vAB = DecodeRaw32(aAB->raw);
            DiskMetric m;
            m.key = "program_fail";
            m.code = "AB";
            m.label = "编程失败次数 (Program Fail Count)";
            m.supported = true;
            m.numericValue = static_cast<double>(vAB);
            m.rawInteger = vAB;
            m.unit = "次";
            m.displayValue = std::to_string(vAB);
            m.higherIsWorse = true;
            fillNorm(m, aAB);
            if (vAB > 0) {
                m.severity = MetricSeverity::Abnormal;
                m.note = "闪存编程失败";
                EscalateHealth(snap, HealthLevel::Abnormal);
                snap.abnormalReasons.push_back("AB 编程失败 > 0 (" + std::to_string(vAB) + ")");
            } else {
                m.severity = MetricSeverity::Normal;
                m.note = "正常";
            }
            snap.metrics.push_back(m);
        }

        // [AC] Erase Fail Count
        if (const AtaAttrEntry* aAC = FindAtaAttr(vals, 0xAC)) {
            uint64_t vAC = DecodeRaw32(aAC->raw);
            DiskMetric m;
            m.key = "erase_fail";
            m.code = "AC";
            m.label = "擦除失败次数 (Erase Fail Count)";
            m.supported = true;
            m.numericValue = static_cast<double>(vAC);
            m.rawInteger = vAC;
            m.unit = "次";
            m.displayValue = std::to_string(vAC);
            m.higherIsWorse = true;
            fillNorm(m, aAC);
            if (vAC > 0) {
                m.severity = MetricSeverity::Abnormal;
                m.note = "闪存块擦除失败";
                EscalateHealth(snap, HealthLevel::Abnormal);
                snap.abnormalReasons.push_back("AC 擦除失败 > 0 (" + std::to_string(vAC) + ")");
            } else {
                m.severity = MetricSeverity::Normal;
                m.note = "正常";
            }
            snap.metrics.push_back(m);
        }

        // [F1] Total Host Writes (raw unit varies by vendor, keep raw for accurate delta comparison)
        if (const AtaAttrEntry* aF1 = FindAtaAttr(vals, 0xF1)) {
            uint64_t vF1 = DecodeRaw48(aF1->raw);
            DiskMetric m;
            m.key = "host_writes_raw";
            m.code = "F1";
            m.label = "主机累计写入计数 (Total Host Writes Raw)";
            m.supported = true;
            m.numericValue = static_cast<double>(vF1);
            m.rawInteger = vF1;
            m.unit = "厂商单位";
            m.displayValue = std::to_string(vF1);
            m.note = "不同 SATA 厂商单位不同(LBA/32MB/GB)，适合同盘历史对比";
            m.severity = MetricSeverity::Info;
            fillNorm(m, aF1);
            snap.metrics.push_back(m);
        }

        // [F2] Total Host Reads
        if (const AtaAttrEntry* aF2 = FindAtaAttr(vals, 0xF2)) {
            uint64_t vF2 = DecodeRaw48(aF2->raw);
            DiskMetric m;
            m.key = "host_reads_raw";
            m.code = "F2";
            m.label = "主机累计读取计数 (Total Host Reads Raw)";
            m.supported = true;
            m.numericValue = static_cast<double>(vF2);
            m.rawInteger = vF2;
            m.unit = "厂商单位";
            m.displayValue = std::to_string(vF2);
            m.note = "同盘历史增量参考";
            m.severity = MetricSeverity::Info;
            fillNorm(m, aF2);
            snap.metrics.push_back(m);
        }

        // [E9] / [F5] / [F9] NAND Writes
        const AtaAttrEntry* aNand = FindAtaAttr(vals, 0xE9);
        std::string nandCode = "E9";
        if (!aNand) { aNand = FindAtaAttr(vals, 0xF5); nandCode = "F5"; }
        if (!aNand) { aNand = FindAtaAttr(vals, 0xF9); nandCode = "F9"; }
        if (aNand) {
            uint64_t vNand = DecodeRaw48(aNand->raw);
            DiskMetric m;
            m.key = "nand_writes_raw";
            m.code = nandCode;
            m.label = "NAND 累计写入计数 (NAND Writes Raw)";
            m.supported = true;
            m.numericValue = static_cast<double>(vNand);
            m.rawInteger = vNand;
            m.unit = "厂商单位";
            m.displayValue = std::to_string(vNand);
            m.note = "闪存实际写入参考计数";
            m.severity = MetricSeverity::Info;
            fillNorm(m, aNand);
            snap.metrics.push_back(m);
        }
    }
}

std::string FormatTextReport(const std::vector<DiskSnapshot>& snapshots, const std::string& scanTimeStr) {
    std::ostringstream oss;
    oss << "================================================================\n";
    oss << "DiskChronicle - 硬盘健康状态检测报告\n";
    oss << "检测时间：" << scanTimeStr << "\n";
    oss << "检测磁盘总数：" << snapshots.size() << " 块\n";
    oss << "================================================================\n\n";

    for (const auto& s : snapshots) {
        oss << "硬盘名称：" << s.model << " (" << MediaTypeToString(s.mediaType) << ")\n";
        oss << "设备标识：" << s.devicePath;
        if (!s.driveLetters.empty()) oss << " [" << s.driveLetters << "]";
        if (s.capacityBytes > 0) oss << " | 容量：" << FormatBytesHuman(s.capacityBytes);
        oss << "\n";
        oss << "序列号：" << (s.serial.empty() ? "未提供" : s.serial);
        if (!s.firmware.empty()) oss << " | 固件：" << s.firmware;
        oss << " | 接口/通道：" << s.busType << " / " << BridgeProtocolToString(s.protocol) << "\n";

        if (!s.smartReadable) {
            oss << "读取状态：受限 (" << s.readFailureReason << ")\n";
        } else {
            oss << "相关指标：\n";
            for (const auto& m : s.metrics) {
                oss << "  [" << m.code << "] " << m.label << ": " << m.displayValue;
                if (!m.note.empty()) oss << " (" << m.note << ")";
                oss << "\n";
            }
        }

        oss << "健康状态：" << HealthLevelToString(s.health) << "\n";
        if (!s.abnormalReasons.empty()) {
            oss << "异常原因：";
            for (size_t i = 0; i < s.abnormalReasons.size(); ++i) {
                if (i > 0) oss << "; ";
                oss << s.abnormalReasons[i];
            }
            oss << "\n";
        }
        if (!s.cautionReasons.empty()) {
            oss << "注意项：";
            for (size_t i = 0; i < s.cautionReasons.size(); ++i) {
                if (i > 0) oss << "; ";
                oss << s.cautionReasons[i];
            }
            oss << "\n";
        }
        oss << "----------------------------------------------------------------\n\n";
    }
    return oss.str();
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string FormatSnapshotsJson(const std::vector<DiskSnapshot>& snapshots, bool isAdmin) {
    std::ostringstream oss;
    oss << "{\n";
    oss << "  \"is_admin\": " << (isAdmin ? "true" : "false") << ",\n";
    oss << "  \"disk_count\": " << snapshots.size() << ",\n";
    oss << "  \"disks\": [\n";
    for (size_t i = 0; i < snapshots.size(); ++i) {
        const auto& s = snapshots[i];
        oss << "    {\n";
        oss << "      \"disk_uid\": \"" << JsonEscape(s.diskUid) << "\",\n";
        oss << "      \"serial_reliable\": " << (s.serialReliable ? "true" : "false") << ",\n";
        oss << "      \"drive_index\": " << s.driveIndex << ",\n";
        oss << "      \"device_path\": \"" << JsonEscape(s.devicePath) << "\",\n";
        oss << "      \"drive_letters\": \"" << JsonEscape(s.driveLetters) << "\",\n";
        oss << "      \"model\": \"" << JsonEscape(s.model) << "\",\n";
        oss << "      \"serial\": \"" << JsonEscape(s.serial) << "\",\n";
        oss << "      \"firmware\": \"" << JsonEscape(s.firmware) << "\",\n";
        oss << "      \"capacity_bytes\": " << s.capacityBytes << ",\n";
        oss << "      \"bus_type\": \"" << JsonEscape(s.busType) << "\",\n";
        oss << "      \"media_type\": \"" << MediaTypeToCode(s.mediaType) << "\",\n";
        oss << "      \"protocol\": \"" << JsonEscape(BridgeProtocolToString(s.protocol)) << "\",\n";
        oss << "      \"smart_readable\": " << (s.smartReadable ? "true" : "false") << ",\n";
        oss << "      \"read_failure_reason\": \"" << JsonEscape(s.readFailureReason) << "\",\n";
        oss << "      \"health\": \"" << HealthLevelToCode(s.health) << "\",\n";
        oss << "      \"abnormal_reasons\": [";
        for (size_t r = 0; r < s.abnormalReasons.size(); ++r) {
            if (r > 0) oss << ", ";
            oss << "\"" << JsonEscape(s.abnormalReasons[r]) << "\"";
        }
        oss << "],\n";
        oss << "      \"caution_reasons\": [";
        for (size_t r = 0; r < s.cautionReasons.size(); ++r) {
            if (r > 0) oss << ", ";
            oss << "\"" << JsonEscape(s.cautionReasons[r]) << "\"";
        }
        oss << "],\n";
        oss << "      \"captured_at\": " << s.capturedAt << ",\n";
        oss << "      \"captured_at_str\": \"" << JsonEscape(s.capturedAtStr) << "\",\n";
        oss << "      \"metrics\": [\n";
        for (size_t j = 0; j < s.metrics.size(); ++j) {
            const auto& m = s.metrics[j];
            std::string valJson = "null";
            if (m.supported) {
                if (m.isInteger) {
                    if (m.numericValue < 0.0) {
                        valJson = std::to_string(static_cast<int64_t>(std::llround(m.numericValue)));
                    } else {
                        valJson = std::to_string(m.rawInteger);
                    }
                } else if (std::isfinite(m.numericValue)) {
                    valJson = FormatFixed(m.numericValue, 2);
                }
            }
            oss << "        {\"key\":\"" << JsonEscape(m.key)
                << "\",\"code\":\"" << JsonEscape(m.code)
                << "\",\"label\":\"" << JsonEscape(m.label)
                << "\",\"supported\":" << (m.supported ? "true" : "false")
                << ",\"value\":" << valJson
                << ",\"display\":\"" << JsonEscape(m.displayValue)
                << "\",\"unit\":\"" << JsonEscape(m.unit)
                << "\",\"note\":\"" << JsonEscape(m.note)
                << "\",\"severity\":" << static_cast<int>(m.severity) << "}";
            if (j + 1 < s.metrics.size()) oss << ",";
            oss << "\n";
        }
        oss << "      ]\n";
        oss << "    }";
        if (i + 1 < snapshots.size()) oss << ",";
        oss << "\n";
    }
    oss << "  ]\n";
    oss << "}\n";
    return oss.str();
}

} // namespace disk_chronicle
