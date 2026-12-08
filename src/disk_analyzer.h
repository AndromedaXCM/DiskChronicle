#pragma once

#include "disk_types.h"
#include <cstdint>
#include <string>

namespace disk_chronicle {

#pragma pack(push, 1)
struct AtaAttrEntry {
    uint8_t id;
    uint16_t flags;
    uint8_t current;
    uint8_t worst;
    uint8_t raw[6];
    uint8_t reserved;
};

struct AtaSmartValues {
    uint16_t version;
    AtaAttrEntry attrs[30];
    uint8_t reserved[150];
};

struct AtaThreshEntry {
    uint8_t id;
    uint8_t threshold;
    uint8_t reserved[10];
};

struct AtaSmartThresholds {
    uint16_t version;
    AtaThreshEntry entries[30];
    uint8_t reserved[150];
};
#pragma pack(pop)

static_assert(sizeof(AtaAttrEntry) == 12, "AtaAttrEntry must be 12 bytes");
static_assert(sizeof(AtaSmartValues) == 512, "AtaSmartValues must be 512 bytes");
static_assert(sizeof(AtaThreshEntry) == 12, "AtaThreshEntry must be 12 bytes");
static_assert(sizeof(AtaSmartThresholds) == 512, "AtaSmartThresholds must be 512 bytes");

struct AtaIdentifyInfo {
    bool valid = false;
    std::string serial;
    std::string firmware;
    std::string model;
    uint16_t rotationRate = 0;
    uint64_t capacityBytes = 0;
};

struct NvmeIdentifyInfo {
    bool valid = false;
    uint16_t pciVendorId = 0;
    std::string serial;
    std::string model;
    std::string firmware;
};

std::string TrimAscii(const std::string& s);
std::string ToUpperAscii(const std::string& s);
std::string FormatBytesHuman(uint64_t bytes);
std::string FormatBytesDual(uint64_t bytes);
std::string DecodeNvmeCriticalWarning(uint8_t bits);
const char* GetAtaAttributeName(uint8_t id, MediaType mediaType);

uint64_t DecodeRaw48(const uint8_t raw[6]);
uint32_t DecodeRaw32(const uint8_t raw[6]);
uint16_t DecodeRaw16(const uint8_t raw[6]);
std::optional<int> DecodeAtaTemperatureC(uint8_t attrId, const uint8_t raw[6], uint8_t currentNorm);

bool ValidateAtaSmartBuffer(const uint8_t buf[512]);
bool ValidateAtaThresholdBuffer(const uint8_t buf[512]);
bool ValidateNvmeSmartBuffer(const uint8_t buf[512]);

AtaIdentifyInfo ParseAtaIdentify(const uint8_t buf[512]);
NvmeIdentifyInfo ParseNvmeIdentifyController(const uint8_t buf[4096]);

bool IsSerialReliable(const std::string& serial);
std::string BuildDiskUid(const std::string& model, const std::string& serial,
                         const std::string& pnpFallback, bool* outSerialReliable);

MediaType ClassifyAtaMedia(uint16_t rotationRate,
                           bool hasSeekPenaltyKnown,
                           bool hasSeekPenalty,
                           const AtaSmartValues* smartValues,
                           const std::string& model);

const AtaAttrEntry* FindAtaAttr(const AtaSmartValues& vals, uint8_t id);
const AtaThreshEntry* FindAtaThresh(const AtaSmartThresholds& thresh, uint8_t id);

void AnalyzeNvmeSmart(const uint8_t smart512[512], DiskSnapshot& snap);

void AnalyzeAtaSmart(const AtaSmartValues& vals,
                     const AtaSmartThresholds* thresh,
                     bool smartStatusKnown,
                     bool smartStatusExceeded,
                     MediaType mediaType,
                     DiskSnapshot& snap);

// Format human-readable text report for a batch of snapshots
std::string FormatTextReport(const std::vector<DiskSnapshot>& snapshots, const std::string& scanTimeStr);

// Export JSON for a batch of snapshots (CLI --json mode)
std::string FormatSnapshotsJson(const std::vector<DiskSnapshot>& snapshots, bool isAdmin);

// JSON escaping helper shared across modules
std::string JsonEscape(const std::string& s);

} // namespace disk_chronicle
