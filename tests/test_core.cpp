#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "disk_analyzer.h"
#include "disk_scanner.h"
#include "history_store.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " #cond << "\n"; \
        return 1; \
    } \
} while (0)

using namespace disk_chronicle;

namespace {

void WriteLe16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

void WriteLe32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFF);
}

void WriteLe64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFF);
}

void WriteRaw48(uint8_t p[6], uint64_t v) {
    for (int i = 0; i < 6; ++i) p[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFF);
}

void WriteAtaSwapped(uint8_t* buf, size_t wordStart, size_t wordCount, const std::string& text) {
    for (size_t w = 0; w < wordCount; ++w) {
        char c1 = (w * 2 < text.size()) ? text[w * 2] : ' ';
        char c2 = (w * 2 + 1 < text.size()) ? text[w * 2 + 1] : ' ';
        buf[(wordStart + w) * 2 + 1] = static_cast<uint8_t>(c1);
        buf[(wordStart + w) * 2] = static_cast<uint8_t>(c2);
    }
}

const DiskMetric* FindMetric(const DiskSnapshot& s, const std::string& key) {
    for (const auto& m : s.metrics) {
        if (m.key == key) return &m;
    }
    return nullptr;
}

int TestBufferValidation() {
    uint8_t zeros[512] = {};
    CHECK(!ValidateAtaSmartBuffer(zeros));
    CHECK(!ValidateAtaThresholdBuffer(zeros));
    CHECK(!ValidateNvmeSmartBuffer(zeros));

    uint8_t allFF[512];
    std::memset(allFF, 0xFF, sizeof(allFF));
    CHECK(!ValidateAtaSmartBuffer(allFF));
    CHECK(!ValidateNvmeSmartBuffer(allFF));

    // Invalid normalized value > 253
    AtaSmartValues bad = {};
    bad.version = 10;
    bad.attrs[0].id = 0x05;
    bad.attrs[0].current = 254;
    CHECK(!ValidateAtaSmartBuffer(reinterpret_cast<const uint8_t*>(&bad)));

    // Valid ATA buffer
    bad.attrs[0].current = 100;
    CHECK(ValidateAtaSmartBuffer(reinterpret_cast<const uint8_t*>(&bad)));
    return 0;
}

int TestSeagateHddParsingAndNoFakeC1() {
    AtaSmartValues vals = {};
    vals.version = 10;
    int idx = 0;
    auto addAttr = [&](uint8_t id, uint16_t flags, uint8_t cur, uint8_t worst, uint64_t raw48) {
        vals.attrs[idx].id = id;
        vals.attrs[idx].flags = flags;
        vals.attrs[idx].current = cur;
        vals.attrs[idx].worst = worst;
        WriteRaw48(vals.attrs[idx].raw, raw48);
        ++idx;
    };

    // Mimic Seagate HDD profile: no C1, Seagate packed 01/07/BC, high-byte packed 09, packed min/max in C2, BB normalized=1
    addAttr(0x01, 0x000F, 115, 99, 0x000005432100ULL); // Huge Seagate read error raw -> should NOT alarm
    addAttr(0x04, 0x0032, 97, 97, 3000);               // Start/Stop Count
    addAttr(0x05, 0x0033, 100, 100, 0);                // Reallocated = 0
    addAttr(0x07, 0x000F, 83, 60, 0x000009876543ULL);  // Huge Seagate seek error raw -> should NOT alarm
    addAttr(0x09, 0x0032, 95, 95, 0x002A00001388ULL);  // High 16 bits packed flags + low 32 bits = 5000 hours
    addAttr(0x0A, 0x0013, 100, 100, 0);                // Spin Retry = 0
    addAttr(0x0C, 0x0032, 98, 98, 2800);               // Power Cycles = 2800
    addAttr(0xBB, 0x0032, 1, 1, 0);                    // Reported Uncorrectable normalized dropped to 1!
    addAttr(0xBC, 0x0032, 100, 100, 0x000200010003ULL);// Seagate packed BC: low 16 bits = 3
    addAttr(0xC0, 0x0032, 100, 100, 10);               // Unsafe shutdowns = 10
    addAttr(0xC2, 0x0022, 29, 45, 0x0012002D001DULL);  // Temp low byte = 0x1D (29 C), min/max in upper bytes
    addAttr(0xC5, 0x0012, 100, 100, 0);
    addAttr(0xC6, 0x0010, 100, 100, 0);
    addAttr(0xC7, 0x003E, 200, 200, 0);

    AtaSmartThresholds thresh = {};
    thresh.version = 10;
    thresh.entries[0] = {0x05, 36, {}};
    thresh.entries[1] = {0x0A, 97, {}};

    DiskSnapshot snap;
    AnalyzeAtaSmart(vals, &thresh, true, false, MediaType::Hdd, snap);

    CHECK(snap.temperatureC.has_value() && *snap.temperatureC == 29);
    CHECK(snap.powerOnHours.has_value() && *snap.powerOnHours == 5000);
    CHECK(snap.powerCycles.has_value() && *snap.powerCycles == 2800);
    CHECK(snap.startStopCount.has_value() && *snap.startStopCount == 3000);
    CHECK(snap.unsafeShutdowns.has_value() && *snap.unsafeShutdowns == 10);
    CHECK(snap.commandTimeout.has_value() && *snap.commandTimeout == 3);

    // Crucial: C1 is absent -> must NOT be fabricated as 0!
    CHECK(!snap.loadUnloadCycles.has_value());
    const DiskMetric* mC1 = FindMetric(snap, "load_unload_cycles");
    CHECK(mC1 != nullptr && !mC1->supported);

    // BB normalized=1 must trigger Abnormal
    CHECK(snap.health == HealthLevel::Abnormal);
    CHECK(!snap.abnormalReasons.empty());

    // Pre-Fail threshold breach check (including current == 0 boundary!)
    vals.attrs[2].current = 0; // 05 current 0 <= threshold 36 (flags bit 0 set -> Pre-Fail)
    DiskSnapshot snapBreach;
    AnalyzeAtaSmart(vals, &thresh, true, true, MediaType::Hdd, snapBreach);
    CHECK(snapBreach.criticalWarning.has_value() && *snapBreach.criticalWarning == 1);
    CHECK(snapBreach.health == HealthLevel::Abnormal);
    return 0;
}

int TestTemperatureFlagDisambiguationAndJsonPrecision() {
    // 1. raw[0]=35 C, raw[1]=0x01 (flag byte -> raw16=291 looks like 291K=18C if naive!), current=65 (100-35)
    uint8_t rawFlagged[6] = {35, 1, 0, 0, 0, 0};
    auto t1 = DecodeAtaTemperatureC(0xC2, rawFlagged, 65);
    CHECK(t1.has_value() && *t1 == 35);

    // 2. Genuine Kelvin SSD reporting 310K (37 C) with current=63 (100-37) and upper bytes 0
    uint8_t rawKelvin[6] = {static_cast<uint8_t>(310 & 0xFF), static_cast<uint8_t>((310 >> 8) & 0xFF), 0, 0, 0, 0};
    auto t2 = DecodeAtaTemperatureC(0xC2, rawKelvin, 63);
    CHECK(t2.has_value() && *t2 == 37);

    // 3. SATA SSD with dummy BB normalized=1, threshold=0, raw=0 must NOT false-alarm as Abnormal
    AtaSmartValues ssdVals = {};
    ssdVals.version = 10;
    ssdVals.attrs[0].id = 0x09;
    ssdVals.attrs[0].current = 100;
    ssdVals.attrs[0].worst = 100;
    WriteRaw48(ssdVals.attrs[0].raw, 120);
    ssdVals.attrs[1].id = 0xBB;
    ssdVals.attrs[1].current = 1;
    ssdVals.attrs[1].worst = 1;
    WriteRaw48(ssdVals.attrs[1].raw, 0);
    ssdVals.attrs[2].id = 0xF1;
    ssdVals.attrs[2].current = 100;
    ssdVals.attrs[2].worst = 100;
    WriteRaw48(ssdVals.attrs[2].raw, 123456789012ULL); // Large integer > 1e6 must not be scientific notation in JSON

    DiskSnapshot ssdSnap;
    ssdSnap.diskUid = "TEST_SSD::123456";
    ssdSnap.serialReliable = true;
    ssdSnap.model = "Test SATA SSD";
    ssdSnap.serial = "123456";
    AnalyzeAtaSmart(ssdVals, nullptr, false, false, MediaType::SataSsd, ssdSnap);
    CHECK(ssdSnap.health == HealthLevel::Normal);

    std::string json = FormatSnapshotsJson({ssdSnap}, true);
    CHECK(json.find("123456789012") != std::string::npos);
    CHECK(json.find("e+") == std::string::npos);
    CHECK(json.find("\"read_failure_reason\"") != std::string::npos);
    CHECK(json.find("\"abnormal_reasons\"") != std::string::npos);
    return 0;
}

int TestSataSsdParsingAndE7Disambiguation() {
    AtaSmartValues vals = {};
    vals.version = 10;
    int idx = 0;
    auto addAttr = [&](uint8_t id, uint16_t flags, uint8_t cur, uint8_t worst, uint64_t raw48) {
        vals.attrs[idx].id = id;
        vals.attrs[idx].flags = flags;
        vals.attrs[idx].current = cur;
        vals.attrs[idx].worst = worst;
        WriteRaw48(vals.attrs[idx].raw, raw48);
        ++idx;
    };

    addAttr(0x05, 0x0033, 100, 100, 0);
    addAttr(0x09, 0x0032, 100, 100, 1234); // Power-On Hours
    addAttr(0x0C, 0x0032, 100, 100, 456);  // Power Cycles
    addAttr(0xAE, 0x0032, 100, 100, 12);   // Unexpected Power Loss (no C0)
    addAttr(0xC2, 0x0022, 62, 50, 38);     // Temp 38 C
    addAttr(0xCA, 0x0032, 95, 95, 5);      // 5% used
    addAttr(0xE7, 0x0022, 62, 50, 38);     // Vendor uses E7 for temperature (raw=38, cur=100-38=62)
    addAttr(0xF1, 0x0032, 100, 100, 99999);
    addAttr(0xF2, 0x0032, 100, 100, 88888);

    DiskSnapshot snap;
    AnalyzeAtaSmart(vals, nullptr, false, false, MediaType::SataSsd, snap);

    CHECK(snap.health == HealthLevel::Normal);
    CHECK(snap.powerOnHours.has_value() && *snap.powerOnHours == 1234);
    CHECK(snap.powerCycles.has_value() && *snap.powerCycles == 456);
    CHECK(snap.unsafeShutdowns.has_value() && *snap.unsafeShutdowns == 12);
    CHECK(snap.temperatureC.has_value() && *snap.temperatureC == 38);
    CHECK(snap.lifeUsedPct.has_value() && *snap.lifeUsedPct == 5);
    CHECK(snap.lifeLeftPct.has_value() && *snap.lifeLeftPct == 95);
    // E7 must have been skipped as temperature
    CHECK(FindMetric(snap, "life_left_pct") == nullptr);
    return 0;
}

int TestNvmeSmartParsing() {
    uint8_t buf[512] = {};
    buf[0] = 0x00;                     // Critical Warning = 0
    WriteLe16(&buf[1], 313);           // 313 K = 40 C
    buf[3] = 100;                      // Available Spare = 100%
    buf[4] = 10;                       // Threshold = 10%
    buf[5] = 2;                        // Percentage Used = 2%
    WriteLe64(&buf[32], 25000000ULL);  // Data Units Read (synthetic)
    WriteLe64(&buf[48], 15000000ULL);  // Data Units Written (synthetic)
    WriteLe64(&buf[96], 500ULL);       // Controller Busy = 500 min
    WriteLe64(&buf[112], 300ULL);      // Power Cycles
    WriteLe64(&buf[128], 2400ULL);     // Power On Hours
    WriteLe64(&buf[144], 15ULL);       // Unsafe Shutdowns
    WriteLe64(&buf[160], 0ULL);        // Media Errors = 0
    WriteLe64(&buf[176], 25ULL);       // Error Log Entries = 25 (must NOT false-alarm!)
    WriteLe32(&buf[192], 0u);          // Overtemp warning min
    WriteLe32(&buf[196], 0u);          // Overtemp critical min

    CHECK(ValidateNvmeSmartBuffer(buf));

    DiskSnapshot snap;
    AnalyzeNvmeSmart(buf, snap);
    CHECK(snap.health == HealthLevel::Normal); // 0F=25 must NOT trigger Abnormal
    CHECK(snap.temperatureC.has_value() && *snap.temperatureC == 40);
    CHECK(snap.powerOnHours.has_value() && *snap.powerOnHours == 2400);
    CHECK(snap.powerCycles.has_value() && *snap.powerCycles == 300);
    CHECK(snap.unsafeShutdowns.has_value() && *snap.unsafeShutdowns == 15);
    CHECK(snap.lifeUsedPct.has_value() && *snap.lifeUsedPct == 2);
    CHECK(snap.lifeLeftPct.has_value() && *snap.lifeLeftPct == 98);
    CHECK(snap.controllerBusyMin.has_value() && *snap.controllerBusyMin == 500);

    // Check dual TB/TiB formatting (25000000 * 512000 = 12.80 TB / 11.64 TiB)
    const DiskMetric* mRead = FindMetric(snap, "read_gb");
    CHECK(mRead != nullptr);
    CHECK(mRead->displayValue.find("12.80 TB") != std::string::npos);
    CHECK(mRead->displayValue.find("11.64 TiB") != std::string::npos);

    // Test Critical Warning bitflags & critical overtemp
    buf[0] = 0x0D; // Bit0 + Bit2 + Bit3
    WriteLe32(&buf[196], 3u);
    DiskSnapshot snapWarn;
    AnalyzeNvmeSmart(buf, snapWarn);
    CHECK(snapWarn.health == HealthLevel::Abnormal);
    std::string cw = DecodeNvmeCriticalWarning(0x0D);
    CHECK(cw.find("Bit0") != std::string::npos);
    CHECK(cw.find("Bit2") != std::string::npos);
    CHECK(cw.find("Bit3") != std::string::npos);
    return 0;
}

int TestIdentifyAndMediaClassificationAndUid() {
    uint8_t idBuf[512] = {};
    WriteAtaSwapped(idBuf, 10, 10, "SNTEST01");
    WriteAtaSwapped(idBuf, 23, 4, "FW01");
    WriteAtaSwapped(idBuf, 27, 20, "ST500DM002-1BD142");
    WriteLe16(&idBuf[434], 7200); // Word 217 = 7200 RPM
    WriteLe16(&idBuf[83 * 2], 1u << 10);
    WriteLe64(&idBuf[100 * 2], 976773168ULL);

    AtaIdentifyInfo id = ParseAtaIdentify(idBuf);
    CHECK(id.valid);
    CHECK(id.serial == "SNTEST01");
    CHECK(id.firmware == "FW01");
    CHECK(id.model == "ST500DM002-1BD142");
    CHECK(id.rotationRate == 7200);
    CHECK(id.capacityBytes == 976773168ULL * 512ULL);

    CHECK(ClassifyAtaMedia(7200, false, false, nullptr, id.model) == MediaType::Hdd);
    CHECK(ClassifyAtaMedia(0x0001, false, false, nullptr, "Generic Drive") == MediaType::SataSsd);
    // Regression: WD SATA SSD model without "SSD" in name must NOT be classified as HDD
    CHECK(ClassifyAtaMedia(0, false, false, nullptr, "WDS500G2B0A-00SM50") == MediaType::SataSsd);

    bool rel1 = false, rel2 = false, rel3 = false;
    std::string uid1 = BuildDiskUid("Generic NVMe SSD", "SN_TEST_NVME_0001", "PNP1", &rel1);
    std::string uid2 = BuildDiskUid("Generic NVMe SSD", "SN_TEST_NVME_0002", "PNP2", &rel2);
    std::string uid3 = BuildDiskUid("USB Box", "000000000000", "USB\\VID_152D", &rel3);
    CHECK(rel1 && rel2 && !rel3);
    CHECK(uid1 != uid2);
    return 0;
}

int TestSqliteHistoryAndComparison() {
    wchar_t tmpDir[MAX_PATH] = {};
    DWORD tmpLen = GetTempPathW(MAX_PATH, tmpDir);
    CHECK(tmpLen > 0 && tmpLen < MAX_PATH);
    std::wstring dbPath = std::wstring(tmpDir) + L"disk_chronicle_unit_test_" + std::to_wstring(GetCurrentProcessId()) + L".db";
    DeleteFileW(dbPath.c_str());
    DeleteFileW((dbPath + L"-wal").c_str());
    DeleteFileW((dbPath + L"-shm").c_str());

    HistoryStore store;
    std::string err;
    CHECK(store.Open(dbPath, err));

    auto makeNvmeSnap = [&](const std::string& serial, int64_t ts, const std::string& dt, const std::string& d,
                            uint64_t poh, uint64_t cycles, uint64_t unsafe, uint64_t writeUnits,
                            uint64_t mediaErr, uint16_t tempK) {
        uint8_t buf[512] = {};
        WriteLe16(&buf[1], tempK);
        buf[3] = 100;
        buf[4] = 10;
        buf[5] = 3;
        WriteLe64(&buf[32], 20000000ULL);
        WriteLe64(&buf[48], writeUnits);
        WriteLe64(&buf[112], cycles);
        WriteLe64(&buf[128], poh);
        WriteLe64(&buf[144], unsafe);
        WriteLe64(&buf[160], mediaErr);

        DiskSnapshot s;
        s.capturedAt = ts;
        s.capturedAtStr = dt;
        s.captureDate = d;
        s.model = "Generic NVMe SSD";
        s.serial = serial;
        s.busType = "NVMe";
        s.protocol = BridgeProtocol::NvmeStorageQuery;
        s.diskUid = BuildDiskUid(s.model, s.serial, "PNP", &s.serialReliable);
        AnalyzeNvmeSmart(buf, s);
        return s;
    };

    // 3 days of snapshots for Disk A + 1 snapshot for Disk B (same model, different serial)
    int64_t tDay2 = 1796457600; // 2026-12-05
    int64_t tYest = 1796544000; // 2026-12-06
    int64_t tToday = 1796630400; // 2026-12-07

    auto s1 = makeNvmeSnap("SER_A", tDay2, "2026-12-05 16:00:00", "2026-12-05", 1000, 200, 10, 10000000ULL, 0, 310);
    auto s2 = makeNvmeSnap("SER_A", tYest, "2026-12-06 16:00:00", "2026-12-06", 1024, 201, 10, 10100000ULL, 0, 312);
    auto s3 = makeNvmeSnap("SER_A", tToday, "2026-12-07 16:00:00", "2026-12-07", 1048, 203, 11, 10300000ULL, 1, 315);
    s3.usbVid = 0x0BDA;
    s3.usbPid = 0x9210;
    s3.controllerBusyMin = 888;
    auto sOther = makeNvmeSnap("SER_B", tToday, "2026-12-07 16:00:00", "2026-12-07", 500, 80, 2, 5000000ULL, 0, 308);

    int64_t id1 = 0, id2 = 0, id3 = 0, idOther = 0;
    CHECK(store.SaveSnapshot(s1, &id1, err));
    CHECK(store.SaveSnapshot(s2, &id2, err));
    CHECK(store.SaveSnapshot(s3, &id3, err));
    CHECK(store.SaveSnapshot(sOther, &idOther, err));

    auto disks = store.ListDisks();
    CHECK(disks.size() == 2);

    auto histA = store.LoadSnapshotsForDisk(s1.diskUid);
    CHECK(histA.size() == 3);
    CHECK(histA[0].snapshotId == id1 && histA[2].snapshotId == id3);
    // Verify extended scalar columns persisted and reloaded accurately
    CHECK(histA[2].usbVid == 0x0BDA && histA[2].usbPid == 0x9210);
    CHECK(histA[2].controllerBusyMin.has_value() && *histA[2].controllerBusyMin == 888);
    CHECK(histA[2].availableSpareThresholdPct.has_value() && *histA[2].availableSpareThresholdPct == 10);

    // Unreadable snapshot at the tail must NOT hijack Today vs Yesterday or Default comparison pair
    auto histWithUnreadable = histA;
    DiskSnapshot badSnap;
    badSnap.snapshotId = 999;
    badSnap.diskUid = s1.diskUid;
    badSnap.capturedAt = tToday + 3600;
    badSnap.capturedAtStr = "2026-12-07 17:00:00";
    badSnap.captureDate = "2026-12-07";
    badSnap.smartReadable = false;
    badSnap.health = HealthLevel::Unreadable;
    histWithUnreadable.push_back(badSnap);

    int baseIdx = -1, targetIdx = -1;
    std::string modeLabel;
    CHECK(FindDefaultComparisonPair(histWithUnreadable, "2026-12-07", "2026-12-06", baseIdx, targetIdx, modeLabel));
    CHECK(baseIdx == 1 && targetIdx == 2);
    CHECK(modeLabel == "今天 vs 昨天");

    SnapshotDiff diff = ComputeSnapshotDiff(histA[1], histA[2]);
    CHECK(std::fabs(diff.elapsedHours - 24.0) < 0.01);
    CHECK(!diff.highlights.empty());

    bool foundPoh = false, foundUnsafe = false, foundMedia = false;
    for (const auto& d : diff.items) {
        if (d.key == "power_on_hours") {
            foundPoh = true;
            CHECK(std::fabs(d.delta - 24.0) < 0.01);
        } else if (d.key == "unsafe_shutdowns") {
            foundUnsafe = true;
            CHECK(std::fabs(d.delta - 1.0) < 0.01);
            CHECK(d.changeSeverity == MetricSeverity::Caution);
        } else if (d.key == "media_errors") {
            foundMedia = true;
            CHECK(std::fabs(d.delta - 1.0) < 0.01);
            CHECK(d.changeSeverity == MetricSeverity::Abnormal);
        }
    }
    CHECK(foundPoh && foundUnsafe && foundMedia);

    auto fullSeries = BuildTimeSeries(histA, "power_on_hours", false, 0, 0);
    CHECK(fullSeries.size() == 3);
    auto rangeSeries = BuildTimeSeries(histA, "power_on_hours", true, histA[1].capturedAt, histA[2].capturedAt);
    CHECK(rangeSeries.size() == 2);

    CHECK(store.DeleteSnapshot(id1, err));
    CHECK(store.LoadSnapshotsForDisk(s1.diskUid).size() == 2);

    // Deleting the only snapshot of Disk B must automatically purge Disk B's orphan row from disks table
    CHECK(store.DeleteSnapshot(idOther, err));
    auto disksAfterDel = store.ListDisks();
    CHECK(disksAfterDel.size() == 1);
    CHECK(disksAfterDel[0].diskUid == s1.diskUid);
    CHECK(disksAfterDel[0].firstSeen == tYest);

    // DeleteDisk must cascade-delete Disk A and its remaining snapshots
    CHECK(store.DeleteDisk(s1.diskUid, err));
    CHECK(store.ListDisks().empty());
    CHECK(store.LoadSnapshotsForDisk(s1.diskUid).empty());

    store.Close();
    DeleteFileW(dbPath.c_str());
    DeleteFileW((dbPath + L"-wal").c_str());
    DeleteFileW((dbPath + L"-shm").c_str());
    return 0;
}

} // namespace

int main() {
    if (TestBufferValidation() != 0) return 1;
    if (TestSeagateHddParsingAndNoFakeC1() != 0) return 1;
    if (TestTemperatureFlagDisambiguationAndJsonPrecision() != 0) return 1;
    if (TestSataSsdParsingAndE7Disambiguation() != 0) return 1;
    if (TestNvmeSmartParsing() != 0) return 1;
    if (TestIdentifyAndMediaClassificationAndUid() != 0) return 1;
    if (TestSqliteHistoryAndComparison() != 0) return 1;
    std::cout << "[PASS] All 7 core unit test suites passed.\n";
    return 0;
}
