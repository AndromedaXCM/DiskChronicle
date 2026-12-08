#define _WIN32_DCOM
#define WIN32_LEAN_AND_MEAN
#include "disk_scanner.h"
#include "disk_analyzer.h"

#include <windows.h>
#include <winioctl.h>
#include <ntddscsi.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <wbemidl.h>
#include <shellapi.h>
#include <initguid.h>
#include <devguid.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <set>
#include <sstream>

#ifndef FILE_DEVICE_CONTROLLER
#define FILE_DEVICE_CONTROLLER 0x00000004
#endif

#ifndef IOCTL_SCSI_PASS_THROUGH
#define IOCTL_SCSI_PASS_THROUGH CTL_CODE(FILE_DEVICE_CONTROLLER, 0x0401, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#endif

#ifndef IOCTL_ATA_PASS_THROUGH
#define IOCTL_ATA_PASS_THROUGH CTL_CODE(FILE_DEVICE_CONTROLLER, 0x040b, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#endif

#ifndef SMART_RCV_DRIVE_DATA
#define SMART_RCV_DRIVE_DATA CTL_CODE(IOCTL_DISK_BASE, 0x0022, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#endif

#ifndef ATA_FLAGS_DRDY_REQUIRED
#define ATA_FLAGS_DRDY_REQUIRED 0x01
#endif

#ifndef ATA_FLAGS_DATA_IN
#define ATA_FLAGS_DATA_IN 0x02
#endif

#ifndef ATA_FLAGS_DATA_OUT
#define ATA_FLAGS_DATA_OUT 0x04
#endif

// GUID_DEVINTERFACE_DISK = {53F56307-B6BF-11D0-94F2-00A0C91EFB8B}
static const GUID kGuidDevInterfaceDisk = {
    0x53f56307, 0xb6bf, 0x11d0, {0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}
};

namespace disk_chronicle {

namespace {

// Properly aligned structures (no #pragma pack(1) wrapping kernel structs!)
struct alignas(8) SptWithBuffers {
    SCSI_PASS_THROUGH Spt;
    alignas(8) uint8_t SenseBuf[32];
    alignas(8) uint8_t DataBuf[4096];
};

struct alignas(8) AptWithBuffers {
    ATA_PASS_THROUGH_EX Apt;
    alignas(8) uint8_t DataBuf[512];
};

// NVMe Storage Query buffer matching Windows STORAGE_PROPERTY_QUERY (offset 8)
// and STORAGE_PROTOCOL_DATA_DESCRIPTOR (offset 8)
struct alignas(8) NvmeStorageQueryBuf {
    DWORD PropertyOrVersion;
    DWORD QueryTypeOrSize;
    STORAGE_PROTOCOL_SPECIFIC_DATA ProtocolSpecific;
    alignas(8) uint8_t Buffer[4096];
};

static_assert(offsetof(NvmeStorageQueryBuf, ProtocolSpecific) == 8,
              "ProtocolSpecific must sit at offset 8 to match STORAGE_PROPERTY_QUERY and STORAGE_PROTOCOL_DATA_DESCRIPTOR");
static_assert(offsetof(SptWithBuffers, DataBuf) % 8 == 0, "SptWithBuffers::DataBuf must be 8-byte aligned");
static_assert(offsetof(AptWithBuffers, DataBuf) % 8 == 0, "AptWithBuffers::DataBuf must be 8-byte aligned");

struct ScopedBstr {
    BSTR value = nullptr;
    explicit ScopedBstr(const wchar_t* s) : value(SysAllocString(s)) {}
    ~ScopedBstr() {
        if (value) SysFreeString(value);
    }
    ScopedBstr(const ScopedBstr&) = delete;
    ScopedBstr& operator=(const ScopedBstr&) = delete;
};

template <typename T>
struct ComPtr {
    T* ptr = nullptr;
    ~ComPtr() { Reset(); }
    void Reset() {
        if (ptr) {
            ptr->Release();
            ptr = nullptr;
        }
    }
    T** Put() {
        Reset();
        return &ptr;
    }
    T* operator->() const { return ptr; }
    explicit operator bool() const { return ptr != nullptr; }
};

struct ScopedHandle {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit ScopedHandle(HANDLE handle = INVALID_HANDLE_VALUE) : h(handle) {}
    ~ScopedHandle() {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    bool Valid() const { return h != nullptr && h != INVALID_HANDLE_VALUE; }
};

struct ScopedNamedMutex {
    HANDLE h = nullptr;
    bool locked = false;
    ScopedNamedMutex(const wchar_t* globalName, const wchar_t* localFallbackName, DWORD timeoutMs = 2500) {
        if (globalName) {
            h = CreateMutexW(nullptr, FALSE, globalName);
        }
        if (!h && localFallbackName) {
            h = CreateMutexW(nullptr, FALSE, localFallbackName);
        }
        if (h) {
            DWORD r = WaitForSingleObject(h, timeoutMs);
            locked = (r == WAIT_OBJECT_0 || r == WAIT_ABANDONED);
        }
    }
    ~ScopedNamedMutex() {
        if (h) {
            if (locked) ReleaseMutex(h);
            CloseHandle(h);
        }
    }
    ScopedNamedMutex(const ScopedNamedMutex&) = delete;
    ScopedNamedMutex& operator=(const ScopedNamedMutex&) = delete;
};

struct DiskPnpInfo {
    int driveIndex = -1;
    std::string pnpDeviceId;
    uint16_t usbVid = 0;
    uint16_t usbPid = 0;
};

bool ParseHex4(const std::wstring& s, size_t pos, uint16_t& out) {
    if (pos + 4 > s.size()) return false;
    uint16_t val = 0;
    for (size_t i = 0; i < 4; ++i) {
        wchar_t c = s[pos + i];
        uint16_t nibble = 0;
        if (c >= L'0' && c <= L'9') nibble = static_cast<uint16_t>(c - L'0');
        else if (c >= L'A' && c <= L'F') nibble = static_cast<uint16_t>(c - L'A' + 10);
        else if (c >= L'a' && c <= L'f') nibble = static_cast<uint16_t>(c - L'a' + 10);
        else return false;
        val = static_cast<uint16_t>((val << 4) | nibble);
    }
    out = val;
    return true;
}

bool ExtractUsbVidPid(const std::wstring& devId, uint16_t& outVid, uint16_t& outPid) {
    std::wstring up = devId;
    for (wchar_t& c : up) {
        if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
    }
    size_t vPos = up.find(L"VID_");
    size_t pPos = up.find(L"PID_");
    if (vPos == std::wstring::npos || pPos == std::wstring::npos) return false;
    uint16_t vid = 0, pid = 0;
    if (ParseHex4(up, vPos + 4, vid) && ParseHex4(up, pPos + 4, pid)) {
        outVid = vid;
        outPid = pid;
        return true;
    }
    return false;
}

std::map<int, DiskPnpInfo> EnumerateDiskPnpInfo() {
    std::map<int, DiskPnpInfo> result;
    HDEVINFO hDevInfo = SetupDiGetClassDevsW(&kGuidDevInterfaceDisk, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hDevInfo == INVALID_HANDLE_VALUE) return result;

    SP_DEVICE_INTERFACE_DATA ifData = {};
    ifData.cbSize = sizeof(ifData);

    for (DWORD idx = 0; SetupDiEnumDeviceInterfaces(hDevInfo, nullptr, &kGuidDevInterfaceDisk, idx, &ifData); ++idx) {
        DWORD reqSize = 0;
        SetupDiGetDeviceInterfaceDetailW(hDevInfo, &ifData, nullptr, 0, &reqSize, nullptr);
        if (reqSize == 0 || reqSize > 16384) continue;

        std::vector<uint8_t> detailBuf(reqSize, 0);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detailBuf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

        SP_DEVINFO_DATA devInfo = {};
        devInfo.cbSize = sizeof(devInfo);
        if (!SetupDiGetDeviceInterfaceDetailW(hDevInfo, &ifData, detail, reqSize, nullptr, &devInfo)) {
            continue;
        }

        ScopedHandle hDev(CreateFileW(detail->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      nullptr, OPEN_EXISTING, 0, nullptr));
        if (!hDev.Valid()) continue;

        STORAGE_DEVICE_NUMBER sdn = {};
        DWORD returned = 0;
        if (!DeviceIoControl(hDev.h, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0,
                             &sdn, sizeof(sdn), &returned, nullptr)) {
            continue;
        }
        if (sdn.DeviceType != FILE_DEVICE_DISK) continue;

        DiskPnpInfo info;
        info.driveIndex = static_cast<int>(sdn.DeviceNumber);

        wchar_t idBuf[512] = {};
        if (CM_Get_Device_IDW(devInfo.DevInst, idBuf, static_cast<ULONG>(std::size(idBuf)), 0) == CR_SUCCESS) {
            info.pnpDeviceId = WideToUtf8(idBuf);
        }

        // Walk up parent devnodes to locate USB VID/PID if attached via USB bridge
        DEVINST cur = devInfo.DevInst;
        for (int depth = 0; depth < 5; ++depth) {
            wchar_t curId[512] = {};
            if (CM_Get_Device_IDW(cur, curId, static_cast<ULONG>(std::size(curId)), 0) == CR_SUCCESS) {
                uint16_t vid = 0, pid = 0;
                if (ExtractUsbVidPid(curId, vid, pid)) {
                    info.usbVid = vid;
                    info.usbPid = pid;
                    break;
                }
            }
            DEVINST parent = 0;
            if (CM_Get_Parent(&parent, cur, 0) != CR_SUCCESS) break;
            cur = parent;
        }

        result[info.driveIndex] = info;
    }

    SetupDiDestroyDeviceInfoList(hDevInfo);
    return result;
}

std::map<int, std::string> EnumerateDriveLettersByDisk() {
    std::map<int, std::vector<std::string>> mapVec;
    char drivesBuf[512] = {};
    DWORD len = GetLogicalDriveStringsA(static_cast<DWORD>(sizeof(drivesBuf) - 1), drivesBuf);
    for (DWORD i = 0; i < len; ) {
        const char* root = drivesBuf + i;
        size_t slen = std::strlen(root);
        if (slen >= 2) {
            UINT dtype = GetDriveTypeA(root);
            if (dtype == DRIVE_FIXED || dtype == DRIVE_REMOVABLE) {
                char volPath[16] = {};
                std::snprintf(volPath, sizeof(volPath), "\\\\.\\%c:", root[0]);
                ScopedHandle hVol(CreateFileA(volPath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                              nullptr, OPEN_EXISTING, 0, nullptr));
                if (hVol.Valid()) {
                    uint8_t extBuf[512] = {};
                    DWORD ret = 0;
                    if (DeviceIoControl(hVol.h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0,
                                        extBuf, sizeof(extBuf), &ret, nullptr) &&
                        ret >= sizeof(VOLUME_DISK_EXTENTS)) {
                        const auto* extents = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(extBuf);
                        DWORD maxCount = (ret - offsetof(VOLUME_DISK_EXTENTS, Extents)) / sizeof(DISK_EXTENT);
                        DWORD count = std::min(extents->NumberOfDiskExtents, maxCount);
                        for (DWORD e = 0; e < count; ++e) {
                            int diskNum = static_cast<int>(extents->Extents[e].DiskNumber);
                            std::string letter;
                            letter.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(root[0]))));
                            letter.push_back(':');
                            auto& vec = mapVec[diskNum];
                            if (std::find(vec.begin(), vec.end(), letter) == vec.end()) {
                                vec.push_back(letter);
                            }
                        }
                    }
                }
            }
        }
        i += static_cast<DWORD>(slen + 1);
    }

    std::map<int, std::string> out;
    for (auto& kv : mapVec) {
        std::sort(kv.second.begin(), kv.second.end());
        std::string joined;
        for (size_t k = 0; k < kv.second.size(); ++k) {
            if (k > 0) joined += ", ";
            joined += kv.second[k];
        }
        out[kv.first] = joined;
    }
    return out;
}

std::string ReadSafeDescriptorString(const uint8_t* buf, DWORD bufLen, DWORD offset) {
    if (offset == 0 || offset == 0xFFFFFFFFu || offset >= bufLen) return "";
    size_t maxLen = static_cast<size_t>(bufLen - offset);
    const char* start = reinterpret_cast<const char*>(buf + offset);
    size_t actualLen = 0;
    while (actualLen < maxLen && start[actualLen] != '\0') {
        ++actualLen;
    }
    return TrimAscii(std::string(start, actualLen));
}

const char* BusTypeToString(STORAGE_BUS_TYPE busType) {
    switch (busType) {
        case BusTypeScsi: return "SCSI";
        case BusTypeAtapi: return "ATAPI";
        case BusTypeAta: return "ATA";
        case BusType1394: return "IEEE 1394";
        case BusTypeSsa: return "SSA";
        case BusTypeFibre: return "Fibre Channel";
        case BusTypeUsb: return "USB";
        case BusTypeRAID: return "RAID";
        case BusTypeiScsi: return "iSCSI";
        case BusTypeSas: return "SAS";
        case BusTypeSata: return "SATA";
        case BusTypeSd: return "SD";
        case BusTypeMmc: return "MMC";
        case BusTypeVirtual: return "Virtual";
        case BusTypeFileBackedVirtual: return "File Virtual";
        case BusTypeSpaces: return "Storage Spaces";
        case BusTypeNvme: return "NVMe";
        case BusTypeSCM: return "SCM";
        case BusTypeUfs: return "UFS";
        default: return "Unknown";
    }
}

// =========================================================================
// Native NVMe via Windows IOCTL_STORAGE_QUERY_PROPERTY (fixed layout & validation)
// =========================================================================

bool QueryNvmeProtocolData(HANDLE hDisk, DWORD propId, DWORD dataType,
                           DWORD reqVal, DWORD reqSubVal, DWORD reqLen,
                           uint8_t* outBuf, DWORD outBufSize) {
    if (reqLen > 4096 || reqLen > outBufSize) return false;
    NvmeStorageQueryBuf q = {};
    q.PropertyOrVersion = propId;
    q.QueryTypeOrSize = PropertyStandardQuery;
    q.ProtocolSpecific.ProtocolType = ProtocolTypeNvme;
    q.ProtocolSpecific.DataType = dataType;
    q.ProtocolSpecific.ProtocolDataRequestValue = reqVal;
    q.ProtocolSpecific.ProtocolDataRequestSubValue = reqSubVal;
    q.ProtocolSpecific.ProtocolDataOffset = sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA);
    q.ProtocolSpecific.ProtocolDataLength = reqLen;

    DWORD returned = 0;
    DWORD ioSize = static_cast<DWORD>(offsetof(NvmeStorageQueryBuf, Buffer) + reqLen);
    if (!DeviceIoControl(hDisk, IOCTL_STORAGE_QUERY_PROPERTY,
                         &q, ioSize, &q, ioSize, &returned, nullptr)) {
        return false;
    }

    constexpr DWORD kHeaderSize = static_cast<DWORD>(offsetof(NvmeStorageQueryBuf, Buffer));
    if (returned < kHeaderSize) return false;
    if (q.ProtocolSpecific.ProtocolDataLength < outBufSize) return false;

    DWORD dataAbsOffset = static_cast<DWORD>(offsetof(NvmeStorageQueryBuf, ProtocolSpecific)) +
                          q.ProtocolSpecific.ProtocolDataOffset;
    if (dataAbsOffset < kHeaderSize) return false;
    if (dataAbsOffset + outBufSize > sizeof(NvmeStorageQueryBuf)) return false;
    if (returned < dataAbsOffset + outBufSize) return false;

    const uint8_t* basePtr = reinterpret_cast<const uint8_t*>(&q);
    std::memcpy(outBuf, basePtr + dataAbsOffset, outBufSize);
    return true;
}

bool ReadNvmeSmartNative(HANDLE hDisk, uint8_t out512[512]) {
    struct Attempt {
        DWORD propId;
        DWORD subVal;
        DWORD reqLen;
    };
    const Attempt attempts[] = {
        {StorageAdapterProtocolSpecificProperty, 0x00000000u, 512},
        {StorageAdapterProtocolSpecificProperty, 0xFFFFFFFFu, 512},
        {StorageDeviceProtocolSpecificProperty,  0x00000000u, 512},
        {StorageDeviceProtocolSpecificProperty,  0xFFFFFFFFu, 512},
        {StorageAdapterProtocolSpecificProperty, 0x00000000u, 4096},
        {StorageAdapterProtocolSpecificProperty, 0xFFFFFFFFu, 4096},
    };
    for (const auto& a : attempts) {
        uint8_t tmp[512] = {};
        if (QueryNvmeProtocolData(hDisk, a.propId, NVMeDataTypeLogPage, 2, a.subVal, a.reqLen, tmp, 512)) {
            if (ValidateNvmeSmartBuffer(tmp)) {
                std::memcpy(out512, tmp, 512);
                return true;
            }
        }
    }
    return false;
}

bool ReadNvmeIdentifyNative(HANDLE hDisk, uint8_t out4096[4096]) {
    const DWORD props[] = {StorageAdapterProtocolSpecificProperty, StorageDeviceProtocolSpecificProperty};
    for (DWORD p : props) {
        uint8_t tmp[4096] = {};
        if (QueryNvmeProtocolData(hDisk, p, NVMeDataTypeIdentify, 1 /*CNS_CONTROLLER*/, 0, 4096, tmp, 4096)) {
            NvmeIdentifyInfo check = ParseNvmeIdentifyController(tmp);
            if (check.valid) {
                std::memcpy(out4096, tmp, 4096);
                return true;
            }
        }
    }
    return false;
}

uint64_t ReadNvmeNamespaceCapacityNative(HANDLE hDisk) {
    const DWORD props[] = {StorageAdapterProtocolSpecificProperty, StorageDeviceProtocolSpecificProperty};
    for (DWORD p : props) {
        uint8_t tmp[4096] = {};
        if (QueryNvmeProtocolData(hDisk, p, NVMeDataTypeIdentify, 0 /*CNS_NAMESPACE*/, 1 /*NSID 1*/, 4096, tmp, 4096)) {
            uint64_t nsze = 0;
            for (int i = 0; i < 8; ++i) nsze |= (static_cast<uint64_t>(tmp[i]) << (i * 8));
            uint8_t flbas = tmp[26] & 0x0F;
            uint8_t lbads = tmp[128 + static_cast<size_t>(flbas) * 4 + 2];
            if (nsze > 0 && lbads >= 9 && lbads <= 16) {
                return nsze * (1ULL << lbads);
            }
        }
    }
    return 0;
}

// =========================================================================
// USB-to-NVMe Bridge Passthrough: Realtek (RTL9210), JMicron (JMS583), ASMedia (ASM2362)
// CDB layouts verified against CrystalDiskInfo (MIT)
// =========================================================================

bool ReadNvmeIdentifyRealtek(HANDLE hDisk, uint8_t out4096[4096]) {
    SptWithBuffers spt = {};
    spt.Spt.Length = sizeof(SCSI_PASS_THROUGH);
    spt.Spt.CdbLength = 16;
    spt.Spt.SenseInfoLength = 32;
    spt.Spt.DataIn = SCSI_IOCTL_DATA_IN;
    spt.Spt.DataTransferLength = 4096;
    spt.Spt.TimeOutValue = 3;
    spt.Spt.DataBufferOffset = offsetof(SptWithBuffers, DataBuf);
    spt.Spt.SenseInfoOffset = offsetof(SptWithBuffers, SenseBuf);

    spt.Spt.Cdb[0] = 0xE4; // Realtek NVMe Read
    spt.Spt.Cdb[1] = static_cast<UCHAR>(4096 & 0xFF);
    spt.Spt.Cdb[2] = static_cast<UCHAR>((4096 >> 8) & 0xFF);
    spt.Spt.Cdb[3] = 0x06; // IDENTIFY
    spt.Spt.Cdb[4] = 0x01; // Controller

    DWORD len = static_cast<DWORD>(offsetof(SptWithBuffers, DataBuf) + spt.Spt.DataTransferLength);
    DWORD ret = 0;
    if (!DeviceIoControl(hDisk, IOCTL_SCSI_PASS_THROUGH, &spt, len, &spt, len, &ret, nullptr)) {
        return false;
    }
    if (spt.Spt.ScsiStatus != 0 || spt.Spt.DataTransferLength < 512) return false;
    if (!ParseNvmeIdentifyController(spt.DataBuf).valid) return false;
    std::memcpy(out4096, spt.DataBuf, 4096);
    return true;
}

bool ReadNvmeSmartRealtek(HANDLE hDisk, uint8_t out512[512]) {
    SptWithBuffers spt = {};
    spt.Spt.Length = sizeof(SCSI_PASS_THROUGH);
    spt.Spt.CdbLength = 16;
    spt.Spt.SenseInfoLength = 32;
    spt.Spt.DataIn = SCSI_IOCTL_DATA_IN;
    spt.Spt.DataTransferLength = 512;
    spt.Spt.TimeOutValue = 3;
    spt.Spt.DataBufferOffset = offsetof(SptWithBuffers, DataBuf);
    spt.Spt.SenseInfoOffset = offsetof(SptWithBuffers, SenseBuf);

    spt.Spt.Cdb[0] = 0xE4; // Realtek NVMe Read
    spt.Spt.Cdb[1] = static_cast<UCHAR>(512 & 0xFF);
    spt.Spt.Cdb[2] = static_cast<UCHAR>((512 >> 8) & 0xFF);
    spt.Spt.Cdb[3] = 0x02; // GetLogPage SMART (0x02)

    DWORD len = static_cast<DWORD>(offsetof(SptWithBuffers, DataBuf) + spt.Spt.DataTransferLength);
    DWORD ret = 0;
    if (!DeviceIoControl(hDisk, IOCTL_SCSI_PASS_THROUGH, &spt, len, &spt, len, &ret, nullptr)) {
        return false;
    }
    if (spt.Spt.ScsiStatus != 0 || spt.Spt.DataTransferLength < 512) return false;
    if (!ValidateNvmeSmartBuffer(spt.DataBuf)) return false;
    std::memcpy(out512, spt.DataBuf, 512);
    return true;
}

bool ReadNvmeIdentifyJMicron(HANDLE hDisk, uint8_t out4096[4096]) {
    ScopedNamedMutex smartGuard(L"Global\\Access_SMART", L"Local\\Access_SMART");
    ScopedNamedMutex jmGuard(L"Global\\DiskChronicle_JMicron_NVMe", L"Local\\DiskChronicle_JMicron_NVMe");
    if (!smartGuard.locked || !jmGuard.locked) {
        return false;
    }

    // Phase 1: Send NVMe Admin command payload (DATA_OUT)
    SptWithBuffers spt = {};
    spt.Spt.Length = sizeof(SCSI_PASS_THROUGH);
    spt.Spt.CdbLength = 12;
    spt.Spt.SenseInfoLength = 24;
    spt.Spt.DataIn = SCSI_IOCTL_DATA_OUT;
    spt.Spt.DataTransferLength = 512;
    spt.Spt.TimeOutValue = 3;
    spt.Spt.DataBufferOffset = offsetof(SptWithBuffers, DataBuf);
    spt.Spt.SenseInfoOffset = offsetof(SptWithBuffers, SenseBuf);

    spt.Spt.Cdb[0] = 0xA1; // JMicron NVMe Pass-Through
    spt.Spt.Cdb[1] = 0x80; // Admin command write
    spt.Spt.Cdb[4] = 0x02; // 512 bytes
    spt.DataBuf[0] = 'N';
    spt.DataBuf[1] = 'V';
    spt.DataBuf[2] = 'M';
    spt.DataBuf[3] = 'E';
    spt.DataBuf[8] = 0x06;    // Identify
    spt.DataBuf[0x30] = 0x01; // CNS = 1 (Controller)

    DWORD lenOut = static_cast<DWORD>(offsetof(SptWithBuffers, DataBuf) + 512);
    DWORD ret = 0;
    if (!DeviceIoControl(hDisk, IOCTL_SCSI_PASS_THROUGH, &spt, lenOut, &spt, lenOut, &ret, nullptr)) {
        return false;
    }
    if (spt.Spt.ScsiStatus != 0) return false;

    // Phase 2: Read 4096-byte response (DATA_IN)
    spt = {};
    spt.Spt.Length = sizeof(SCSI_PASS_THROUGH);
    spt.Spt.CdbLength = 12;
    spt.Spt.SenseInfoLength = 24;
    spt.Spt.DataIn = SCSI_IOCTL_DATA_IN;
    spt.Spt.DataTransferLength = 4096;
    spt.Spt.TimeOutValue = 3;
    spt.Spt.DataBufferOffset = offsetof(SptWithBuffers, DataBuf);
    spt.Spt.SenseInfoOffset = offsetof(SptWithBuffers, SenseBuf);

    spt.Spt.Cdb[0] = 0xA1;
    spt.Spt.Cdb[1] = 0x82; // Admin + DMA-IN
    spt.Spt.Cdb[4] = 0x10; // 4096 bytes

    DWORD lenIn = static_cast<DWORD>(offsetof(SptWithBuffers, DataBuf) + 4096);
    if (!DeviceIoControl(hDisk, IOCTL_SCSI_PASS_THROUGH, &spt, lenIn, &spt, lenIn, &ret, nullptr)) {
        return false;
    }
    if (spt.Spt.ScsiStatus != 0 || spt.Spt.DataTransferLength < 512) return false;

    // Filter known JMicron dummy response checksum (317)
    uint32_t sum = 0;
    for (int i = 0; i < 512; ++i) sum += spt.DataBuf[i];
    if (sum == 0 || sum == 317) return false;

    if (!ParseNvmeIdentifyController(spt.DataBuf).valid) return false;
    std::memcpy(out4096, spt.DataBuf, 4096);
    return true;
}

bool ReadNvmeSmartJMicron(HANDLE hDisk, uint8_t out512[512]) {
    ScopedNamedMutex smartGuard(L"Global\\Access_SMART", L"Local\\Access_SMART");
    ScopedNamedMutex jmGuard(L"Global\\DiskChronicle_JMicron_NVMe", L"Local\\DiskChronicle_JMicron_NVMe");
    if (!smartGuard.locked || !jmGuard.locked) {
        return false;
    }

    SptWithBuffers spt = {};
    spt.Spt.Length = sizeof(SCSI_PASS_THROUGH);
    spt.Spt.CdbLength = 12;
    spt.Spt.SenseInfoLength = 24;
    spt.Spt.DataIn = SCSI_IOCTL_DATA_OUT;
    spt.Spt.DataTransferLength = 512;
    spt.Spt.TimeOutValue = 3;
    spt.Spt.DataBufferOffset = offsetof(SptWithBuffers, DataBuf);
    spt.Spt.SenseInfoOffset = offsetof(SptWithBuffers, SenseBuf);

    spt.Spt.Cdb[0] = 0xA1;
    spt.Spt.Cdb[1] = 0x80;
    spt.Spt.Cdb[4] = 0x02;
    spt.DataBuf[0] = 'N';
    spt.DataBuf[1] = 'V';
    spt.DataBuf[2] = 'M';
    spt.DataBuf[3] = 'E';
    spt.DataBuf[8] = 0x02;  // Get Log Page
    spt.DataBuf[10] = 0x56;
    spt.DataBuf[12] = 0xFF;
    spt.DataBuf[13] = 0xFF;
    spt.DataBuf[14] = 0xFF;
    spt.DataBuf[15] = 0xFF;
    spt.DataBuf[0x21] = 0x40;
    spt.DataBuf[0x22] = 0x7A;
    spt.DataBuf[0x30] = 0x02; // Log ID = 0x02 (SMART)
    spt.DataBuf[0x32] = 0x7F; // NUMDL = 127 (512 bytes)

    DWORD len = static_cast<DWORD>(offsetof(SptWithBuffers, DataBuf) + 512);
    DWORD ret = 0;
    if (!DeviceIoControl(hDisk, IOCTL_SCSI_PASS_THROUGH, &spt, len, &spt, len, &ret, nullptr)) {
        return false;
    }
    if (spt.Spt.ScsiStatus != 0) return false;

    spt = {};
    spt.Spt.Length = sizeof(SCSI_PASS_THROUGH);
    spt.Spt.CdbLength = 12;
    spt.Spt.SenseInfoLength = 24;
    spt.Spt.DataIn = SCSI_IOCTL_DATA_IN;
    spt.Spt.DataTransferLength = 512;
    spt.Spt.TimeOutValue = 3;
    spt.Spt.DataBufferOffset = offsetof(SptWithBuffers, DataBuf);
    spt.Spt.SenseInfoOffset = offsetof(SptWithBuffers, SenseBuf);

    spt.Spt.Cdb[0] = 0xA1;
    spt.Spt.Cdb[1] = 0x82;
    spt.Spt.Cdb[4] = 0x02;

    if (!DeviceIoControl(hDisk, IOCTL_SCSI_PASS_THROUGH, &spt, len, &spt, len, &ret, nullptr)) {
        return false;
    }
    if (spt.Spt.ScsiStatus != 0 || spt.Spt.DataTransferLength < 512) return false;
    if (!ValidateNvmeSmartBuffer(spt.DataBuf)) return false;
    std::memcpy(out512, spt.DataBuf, 512);
    return true;
}

bool ReadNvmeIdentifyASMedia(HANDLE hDisk, uint8_t out4096[4096]) {
    SptWithBuffers spt = {};
    spt.Spt.Length = sizeof(SCSI_PASS_THROUGH);
    spt.Spt.CdbLength = 16;
    spt.Spt.SenseInfoLength = 24;
    spt.Spt.DataIn = SCSI_IOCTL_DATA_IN;
    spt.Spt.DataTransferLength = 4096;
    spt.Spt.TimeOutValue = 3;
    spt.Spt.DataBufferOffset = offsetof(SptWithBuffers, DataBuf);
    spt.Spt.SenseInfoOffset = offsetof(SptWithBuffers, SenseBuf);

    spt.Spt.Cdb[0] = 0xE6; // ASMedia NVMe Pass-Through
    spt.Spt.Cdb[1] = 0x06; // IDENTIFY
    spt.Spt.Cdb[3] = 0x01; // Controller

    DWORD len = static_cast<DWORD>(offsetof(SptWithBuffers, DataBuf) + 4096);
    DWORD ret = 0;
    if (!DeviceIoControl(hDisk, IOCTL_SCSI_PASS_THROUGH, &spt, len, &spt, len, &ret, nullptr)) {
        return false;
    }
    if (spt.Spt.ScsiStatus != 0 || spt.Spt.DataTransferLength < 512) return false;
    if (!ParseNvmeIdentifyController(spt.DataBuf).valid) return false;
    std::memcpy(out4096, spt.DataBuf, 4096);
    return true;
}

bool ReadNvmeSmartASMedia(HANDLE hDisk, uint8_t out512[512]) {
    SptWithBuffers spt = {};
    spt.Spt.Length = sizeof(SCSI_PASS_THROUGH);
    spt.Spt.CdbLength = 16;
    spt.Spt.SenseInfoLength = 24;
    spt.Spt.DataIn = SCSI_IOCTL_DATA_IN;
    spt.Spt.DataTransferLength = 512;
    spt.Spt.TimeOutValue = 3;
    spt.Spt.DataBufferOffset = offsetof(SptWithBuffers, DataBuf);
    spt.Spt.SenseInfoOffset = offsetof(SptWithBuffers, SenseBuf);

    spt.Spt.Cdb[0] = 0xE6; // ASMedia NVMe Pass-Through
    spt.Spt.Cdb[1] = 0x02; // GetLogPage
    spt.Spt.Cdb[3] = 0x02; // SMART
    spt.Spt.Cdb[7] = 0x7F; // NUMDL = 127 (512 bytes)

    DWORD len = static_cast<DWORD>(offsetof(SptWithBuffers, DataBuf) + 512);
    DWORD ret = 0;
    if (!DeviceIoControl(hDisk, IOCTL_SCSI_PASS_THROUGH, &spt, len, &spt, len, &ret, nullptr)) {
        return false;
    }
    if (spt.Spt.ScsiStatus != 0 || spt.Spt.DataTransferLength < 512) return false;
    if (!ValidateNvmeSmartBuffer(spt.DataBuf)) return false;
    std::memcpy(out512, spt.DataBuf, 512);
    return true;
}

// =========================================================================
// ATA / SAT / Vendor USB-SATA Passthrough (aligned + validated)
// =========================================================================

bool SendSat12DataIn(HANDLE hDisk, uint8_t command, uint8_t features, uint8_t target, uint8_t out512[512]) {
    SptWithBuffers spt = {};
    spt.Spt.Length = sizeof(SCSI_PASS_THROUGH);
    spt.Spt.CdbLength = 12;
    spt.Spt.DataIn = SCSI_IOCTL_DATA_IN;
    spt.Spt.DataTransferLength = 512;
    spt.Spt.TimeOutValue = 3;
    spt.Spt.SenseInfoLength = 32;
    spt.Spt.DataBufferOffset = offsetof(SptWithBuffers, DataBuf);
    spt.Spt.SenseInfoOffset = offsetof(SptWithBuffers, SenseBuf);

    spt.Spt.Cdb[0] = 0xA1; // ATA PASS-THROUGH (12)
    spt.Spt.Cdb[1] = (4 << 1); // PIO Data-In
    spt.Spt.Cdb[2] = 0x0E; // T_DIR=1, BYTE_BLOCK=1, T_LENGTH=2
    spt.Spt.Cdb[3] = features;
    spt.Spt.Cdb[4] = 1; // Sector count
    spt.Spt.Cdb[5] = 0; // LBA Low
    spt.Spt.Cdb[6] = (command == 0xB0) ? 0x4F : 0x00;
    spt.Spt.Cdb[7] = (command == 0xB0) ? 0xC2 : 0x00;
    spt.Spt.Cdb[8] = target;
    spt.Spt.Cdb[9] = command;

    DWORD outLen = static_cast<DWORD>(offsetof(SptWithBuffers, DataBuf) + 512);
    DWORD ret = 0;
    if (!DeviceIoControl(hDisk, IOCTL_SCSI_PASS_THROUGH, &spt, outLen, &spt, outLen, &ret, nullptr)) {
        return false;
    }
    if (spt.Spt.ScsiStatus != 0 || spt.Spt.DataTransferLength < 512) return false;
    if (ret < offsetof(SptWithBuffers, DataBuf) + 512) return false;
    std::memcpy(out512, spt.DataBuf, 512);
    return true;
}

bool SendSat16DataIn(HANDLE hDisk, uint8_t command, uint8_t features, uint8_t target, uint8_t out512[512]) {
    SptWithBuffers spt = {};
    spt.Spt.Length = sizeof(SCSI_PASS_THROUGH);
    spt.Spt.CdbLength = 16;
    spt.Spt.DataIn = SCSI_IOCTL_DATA_IN;
    spt.Spt.DataTransferLength = 512;
    spt.Spt.TimeOutValue = 3;
    spt.Spt.SenseInfoLength = 32;
    spt.Spt.DataBufferOffset = offsetof(SptWithBuffers, DataBuf);
    spt.Spt.SenseInfoOffset = offsetof(SptWithBuffers, SenseBuf);

    spt.Spt.Cdb[0] = 0x85; // ATA PASS-THROUGH (16)
    spt.Spt.Cdb[1] = (4 << 1); // PIO Data-In
    spt.Spt.Cdb[2] = 0x0E;
    spt.Spt.Cdb[4] = features;
    spt.Spt.Cdb[6] = 1;
    spt.Spt.Cdb[10] = (command == 0xB0) ? 0x4F : 0x00;
    spt.Spt.Cdb[12] = (command == 0xB0) ? 0xC2 : 0x00;
    spt.Spt.Cdb[13] = target;
    spt.Spt.Cdb[14] = command;

    DWORD outLen = static_cast<DWORD>(offsetof(SptWithBuffers, DataBuf) + 512);
    DWORD ret = 0;
    if (!DeviceIoControl(hDisk, IOCTL_SCSI_PASS_THROUGH, &spt, outLen, &spt, outLen, &ret, nullptr)) {
        return false;
    }
    if (spt.Spt.ScsiStatus != 0 || spt.Spt.DataTransferLength < 512) return false;
    if (ret < offsetof(SptWithBuffers, DataBuf) + 512) return false;
    std::memcpy(out512, spt.DataBuf, 512);
    return true;
}

bool SendJMicronAtaDataIn(HANDLE hDisk, uint8_t command, uint8_t features, uint8_t target, uint8_t out512[512]) {
    SptWithBuffers spt = {};
    spt.Spt.Length = sizeof(SCSI_PASS_THROUGH);
    spt.Spt.CdbLength = 12;
    spt.Spt.DataIn = SCSI_IOCTL_DATA_IN;
    spt.Spt.DataTransferLength = 512;
    spt.Spt.TimeOutValue = 3;
    spt.Spt.SenseInfoLength = 32;
    spt.Spt.DataBufferOffset = offsetof(SptWithBuffers, DataBuf);
    spt.Spt.SenseInfoOffset = offsetof(SptWithBuffers, SenseBuf);

    spt.Spt.Cdb[0] = 0xDF;
    spt.Spt.Cdb[1] = 0x10;
    spt.Spt.Cdb[2] = 0x00;
    spt.Spt.Cdb[3] = (command == 0xEC) ? 0x00 : 0x02;
    spt.Spt.Cdb[4] = 0x00;
    spt.Spt.Cdb[5] = features;
    spt.Spt.Cdb[6] = 0x01;
    spt.Spt.Cdb[7] = 0x01;
    spt.Spt.Cdb[8] = (command == 0xB0) ? 0x4F : 0x00;
    spt.Spt.Cdb[9] = (command == 0xB0) ? 0xC2 : 0x00;
    spt.Spt.Cdb[10] = target;
    spt.Spt.Cdb[11] = command;

    DWORD outLen = static_cast<DWORD>(offsetof(SptWithBuffers, DataBuf) + 512);
    DWORD ret = 0;
    if (!DeviceIoControl(hDisk, IOCTL_SCSI_PASS_THROUGH, &spt, outLen, &spt, outLen, &ret, nullptr)) {
        return false;
    }
    if (spt.Spt.ScsiStatus != 0 || spt.Spt.DataTransferLength < 512) return false;
    if (ret < offsetof(SptWithBuffers, DataBuf) + 512) return false;
    std::memcpy(out512, spt.DataBuf, 512);
    return true;
}

bool SendSunplusAtaDataIn(HANDLE hDisk, uint8_t command, uint8_t features, uint8_t target, uint8_t out512[512]) {
    SptWithBuffers spt = {};
    spt.Spt.Length = sizeof(SCSI_PASS_THROUGH);
    spt.Spt.CdbLength = 12;
    spt.Spt.DataIn = SCSI_IOCTL_DATA_IN;
    spt.Spt.DataTransferLength = 512;
    spt.Spt.TimeOutValue = 3;
    spt.Spt.SenseInfoLength = 32;
    spt.Spt.DataBufferOffset = offsetof(SptWithBuffers, DataBuf);
    spt.Spt.SenseInfoOffset = offsetof(SptWithBuffers, SenseBuf);

    spt.Spt.Cdb[0] = 0xF8;
    spt.Spt.Cdb[1] = 0x00;
    spt.Spt.Cdb[2] = 0x22;
    spt.Spt.Cdb[3] = 0x10;
    spt.Spt.Cdb[4] = 0x01;
    spt.Spt.Cdb[5] = features;
    spt.Spt.Cdb[6] = 0x01;
    spt.Spt.Cdb[7] = 0x00;
    spt.Spt.Cdb[8] = (command == 0xB0) ? 0x4F : 0x00;
    spt.Spt.Cdb[9] = (command == 0xB0) ? 0xC2 : 0x00;
    spt.Spt.Cdb[10] = target;
    spt.Spt.Cdb[11] = command;

    DWORD outLen = static_cast<DWORD>(offsetof(SptWithBuffers, DataBuf) + 512);
    DWORD ret = 0;
    if (!DeviceIoControl(hDisk, IOCTL_SCSI_PASS_THROUGH, &spt, outLen, &spt, outLen, &ret, nullptr)) {
        return false;
    }
    if (spt.Spt.ScsiStatus != 0 || spt.Spt.DataTransferLength < 512) return false;
    if (ret < offsetof(SptWithBuffers, DataBuf) + 512) return false;
    std::memcpy(out512, spt.DataBuf, 512);
    return true;
}

bool SendAtaPassThroughDataIn(HANDLE hDisk, uint8_t command, uint8_t features, uint8_t target, uint8_t out512[512]) {
    AptWithBuffers apt = {};
    apt.Apt.Length = sizeof(ATA_PASS_THROUGH_EX);
    apt.Apt.AtaFlags = ATA_FLAGS_DATA_IN | ATA_FLAGS_DRDY_REQUIRED;
    apt.Apt.DataTransferLength = 512;
    apt.Apt.TimeOutValue = 3;
    apt.Apt.DataBufferOffset = offsetof(AptWithBuffers, DataBuf);
    apt.Apt.CurrentTaskFile[0] = features;
    apt.Apt.CurrentTaskFile[1] = 1;
    apt.Apt.CurrentTaskFile[2] = 0;
    apt.Apt.CurrentTaskFile[3] = (command == 0xB0) ? 0x4F : 0x00;
    apt.Apt.CurrentTaskFile[4] = (command == 0xB0) ? 0xC2 : 0x00;
    apt.Apt.CurrentTaskFile[5] = target;
    apt.Apt.CurrentTaskFile[6] = command;

    DWORD ret = 0;
    if (!DeviceIoControl(hDisk, IOCTL_ATA_PASS_THROUGH, &apt, sizeof(apt), &apt, sizeof(apt), &ret, nullptr)) {
        return false;
    }
    // Check ATA Status ERR bit (bit 0) and returned transfer length
    if ((apt.Apt.CurrentTaskFile[6] & 0x01) != 0) return false;
    if (apt.Apt.DataTransferLength < 512) return false;
    std::memcpy(out512, apt.DataBuf, 512);
    return true;
}

bool SendSmartRcvDriveDataCmd(HANDLE hDisk, int driveIndex, uint8_t features, uint8_t out512[512]) {
    SENDCMDINPARAMS scip = {};
    scip.cBufferSize = 512;
    scip.irDriveRegs.bFeaturesReg = features;
    scip.irDriveRegs.bSectorCountReg = 1;
    scip.irDriveRegs.bSectorNumberReg = 1;
    scip.irDriveRegs.bCylLowReg = 0x4F;
    scip.irDriveRegs.bCylHighReg = 0xC2;
    scip.irDriveRegs.bDriveHeadReg = static_cast<BYTE>(0xA0 | ((driveIndex & 1) << 4));
    scip.irDriveRegs.bCommandReg = 0xB0;
    scip.bDriveNumber = static_cast<BYTE>(driveIndex);

    uint8_t outBuf[sizeof(SENDCMDOUTPARAMS) + 512] = {};
    DWORD ret = 0;
    if (!DeviceIoControl(hDisk, SMART_RCV_DRIVE_DATA, &scip, sizeof(SENDCMDINPARAMS) - 1,
                         outBuf, sizeof(outBuf), &ret, nullptr)) {
        return false;
    }
    const auto* pOut = reinterpret_cast<const SENDCMDOUTPARAMS*>(outBuf);
    if (pOut->DriverStatus.bDriverError != 0) return false;
    if (pOut->cBufferSize < 512) return false;
    std::memcpy(out512, pOut->bBuffer, 512);
    return true;
}

bool ParseSatAtaReturnSense(const uint8_t* sense, size_t senseBufCap, uint8_t senseLen, bool& outExceeded) {
    if (!sense || senseLen < 22) return false;
    uint8_t respCode = sense[0] & 0x7F;
    if (respCode != 0x72 && respCode != 0x73) return false;

    size_t totalLen = std::min<size_t>(senseBufCap, std::min<size_t>(senseLen, 8u + static_cast<size_t>(sense[7])));
    size_t off = 8;
    while (off + 2 <= totalLen) {
        uint8_t descCode = sense[off];
        uint8_t descLen = sense[off + 1];
        if (off + 2 + descLen > totalLen) break;
        if (descCode == 0x09 && descLen >= 12 && off + 14 <= totalLen) {
            uint8_t ataStatus = sense[off + 13];
            if ((ataStatus & 0x01) != 0) return false; // ATA ERR bit set
            uint8_t lbaMid = sense[off + 9];
            uint8_t lbaHigh = sense[off + 11];
            if (lbaMid == 0xF4 && lbaHigh == 0x2C) {
                outExceeded = true;
                return true;
            }
            if (lbaMid == 0x4F && lbaHigh == 0xC2) {
                outExceeded = false;
                return true;
            }
        }
        off += 2 + static_cast<size_t>(descLen);
    }
    return false;
}

bool SendSatReturnStatusCmd(HANDLE hDisk, bool useSat16, uint8_t target, bool& outExceeded) {
    SptWithBuffers spt = {};
    spt.Spt.Length = sizeof(SCSI_PASS_THROUGH);
    spt.Spt.CdbLength = useSat16 ? 16 : 12;
    spt.Spt.DataIn = SCSI_IOCTL_DATA_UNSPECIFIED;
    spt.Spt.DataTransferLength = 0;
    spt.Spt.TimeOutValue = 3;
    spt.Spt.SenseInfoLength = 32;
    spt.Spt.DataBufferOffset = offsetof(SptWithBuffers, DataBuf);
    spt.Spt.SenseInfoOffset = offsetof(SptWithBuffers, SenseBuf);

    if (useSat16) {
        spt.Spt.Cdb[0] = 0x85;     // ATA PASS-THROUGH (16)
        spt.Spt.Cdb[1] = (3 << 1); // Non-data protocol
        spt.Spt.Cdb[2] = 0x20;     // CK_COND = 1
        spt.Spt.Cdb[4] = 0xDA;     // SMART RETURN STATUS
        spt.Spt.Cdb[10] = 0x4F;
        spt.Spt.Cdb[12] = 0xC2;
        spt.Spt.Cdb[13] = target;
        spt.Spt.Cdb[14] = 0xB0;
    } else {
        spt.Spt.Cdb[0] = 0xA1;     // ATA PASS-THROUGH (12)
        spt.Spt.Cdb[1] = (3 << 1); // Non-data protocol
        spt.Spt.Cdb[2] = 0x20;     // CK_COND = 1
        spt.Spt.Cdb[3] = 0xDA;     // SMART RETURN STATUS
        spt.Spt.Cdb[6] = 0x4F;
        spt.Spt.Cdb[7] = 0xC2;
        spt.Spt.Cdb[8] = target;
        spt.Spt.Cdb[9] = 0xB0;
    }

    DWORD ioLen = static_cast<DWORD>(offsetof(SptWithBuffers, DataBuf));
    DWORD ret = 0;
    if (!DeviceIoControl(hDisk, IOCTL_SCSI_PASS_THROUGH, &spt, ioLen, &spt, ioLen, &ret, nullptr)) {
        return false;
    }
    return ParseSatAtaReturnSense(spt.SenseBuf, sizeof(spt.SenseBuf), spt.Spt.SenseInfoLength, outExceeded);
}

// SMART RETURN STATUS (0xB0 / 0xDA): checks LBA Mid/High for 0xF4/0x2C (threshold exceeded)
bool QueryAtaSmartReturnStatus(HANDLE hDisk, BridgeProtocol proto, uint8_t target, bool& outExceeded) {
    outExceeded = false;
    if (proto == BridgeProtocol::AtaPassThrough || proto == BridgeProtocol::SmartRcvDriveData) {
        AptWithBuffers apt = {};
        apt.Apt.Length = sizeof(ATA_PASS_THROUGH_EX);
        apt.Apt.AtaFlags = ATA_FLAGS_DRDY_REQUIRED;
        apt.Apt.DataTransferLength = 0;
        apt.Apt.TimeOutValue = 3;
        apt.Apt.DataBufferOffset = offsetof(AptWithBuffers, DataBuf);
        apt.Apt.CurrentTaskFile[0] = 0xDA; // SMART RETURN STATUS
        apt.Apt.CurrentTaskFile[3] = 0x4F;
        apt.Apt.CurrentTaskFile[4] = 0xC2;
        apt.Apt.CurrentTaskFile[5] = target;
        apt.Apt.CurrentTaskFile[6] = 0xB0;

        DWORD ret = 0;
        if (DeviceIoControl(hDisk, IOCTL_ATA_PASS_THROUGH, &apt, sizeof(ATA_PASS_THROUGH_EX),
                            &apt, sizeof(ATA_PASS_THROUGH_EX), &ret, nullptr)) {
            if ((apt.Apt.CurrentTaskFile[6] & 0x01) == 0) {
                uint8_t lbaMid = apt.Apt.CurrentTaskFile[3];
                uint8_t lbaHigh = apt.Apt.CurrentTaskFile[4];
                if (lbaMid == 0xF4 && lbaHigh == 0x2C) {
                    outExceeded = true;
                    return true;
                }
                if (lbaMid == 0x4F && lbaHigh == 0xC2) {
                    outExceeded = false;
                    return true;
                }
            }
        }
    }

    if (proto == BridgeProtocol::Sat12) {
        if (SendSatReturnStatusCmd(hDisk, false, target, outExceeded)) return true;
        if (SendSatReturnStatusCmd(hDisk, true, target, outExceeded)) return true;
    } else if (proto == BridgeProtocol::Sat16) {
        if (SendSatReturnStatusCmd(hDisk, true, target, outExceeded)) return true;
    }

    return false;
}

// =========================================================================
// Fixed WMI Fallback (zero COM/BSTR leaks, PnP InstanceName matching, bounds-checked SafeArray)
// =========================================================================

bool ReadSmartFromWmi(const std::string& pnpDeviceId, const std::string& model,
                      uint8_t out512[512], bool* outPredictFailureKnown, bool* outPredictFailure) {
    if (outPredictFailureKnown) *outPredictFailureKnown = false;
    if (outPredictFailure) *outPredictFailure = false;

    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool shouldUninit = (hrInit == S_OK || hrInit == S_FALSE);
    if (FAILED(hrInit) && hrInit != RPC_E_CHANGED_MODE) {
        return false;
    }

    bool success = false;
    {
        ComPtr<IWbemLocator> loc;
        if (SUCCEEDED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_IWbemLocator, reinterpret_cast<void**>(loc.Put())))) {
            ScopedBstr ns(L"ROOT\\WMI");
            ComPtr<IWbemServices> svc;
            if (ns.value && SUCCEEDED(loc->ConnectServer(ns.value, nullptr, nullptr, nullptr, 0L, nullptr, nullptr, svc.Put()))) {
                CoSetProxyBlanket(svc.ptr, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                                  RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);

                std::string upperPnp = ToUpperAscii(pnpDeviceId);
                std::string upperModel = ToUpperAscii(model);
                std::string matchedInstance;

                ScopedBstr wql(L"WQL");
                ScopedBstr qData(L"SELECT InstanceName, VendorSpecific FROM MSStorageDriver_FailurePredictData");
                ComPtr<IEnumWbemClassObject> enumerator;
                if (wql.value && qData.value &&
                    SUCCEEDED(svc->ExecQuery(wql.value, qData.value,
                                             WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                                             nullptr, enumerator.Put()))) {
                    while (true) {
                        ComPtr<IWbemClassObject> obj;
                        ULONG uReturn = 0;
                        if (FAILED(enumerator->Next(WBEM_INFINITE, 1, obj.Put(), &uReturn)) || uReturn == 0) {
                            break;
                        }

                        VARIANT vtName;
                        VARIANT vtData;
                        VariantInit(&vtName);
                        VariantInit(&vtData);

                        bool match = false;
                        std::string instUpper;
                        if (SUCCEEDED(obj->Get(L"InstanceName", 0, &vtName, nullptr, nullptr)) &&
                            vtName.vt == VT_BSTR && vtName.bstrVal != nullptr) {
                            instUpper = ToUpperAscii(WideToUtf8(vtName.bstrVal));
                            if (!upperPnp.empty() && instUpper.find(upperPnp) != std::string::npos) {
                                match = true;
                            } else if (upperPnp.empty() && upperModel.size() >= 6 &&
                                       instUpper.find(upperModel.substr(0, std::min<size_t>(upperModel.size(), 12))) != std::string::npos) {
                                match = true;
                            }
                        }

                        if (match &&
                            SUCCEEDED(obj->Get(L"VendorSpecific", 0, &vtData, nullptr, nullptr)) &&
                            (vtData.vt & VT_ARRAY) != 0 && vtData.parray != nullptr) {
                            SAFEARRAY* psa = vtData.parray;
                            if (SafeArrayGetDim(psa) == 1 && SafeArrayGetElemsize(psa) == 1) {
                                LONG lBound = 0, uBound = -1;
                                if (SUCCEEDED(SafeArrayGetLBound(psa, 1, &lBound)) &&
                                    SUCCEEDED(SafeArrayGetUBound(psa, 1, &uBound)) &&
                                    uBound >= lBound) {
                                    size_t count = static_cast<size_t>(uBound - lBound + 1);
                                    uint8_t* pBytes = nullptr;
                                    if (SUCCEEDED(SafeArrayAccessData(psa, reinterpret_cast<void**>(&pBytes))) && pBytes) {
                                        uint8_t tmp[512] = {};
                                        size_t toCopy = std::min<size_t>(count, 512);
                                        std::memcpy(tmp, pBytes, toCopy);
                                        SafeArrayUnaccessData(psa);
                                        if (ValidateAtaSmartBuffer(tmp)) {
                                            std::memcpy(out512, tmp, 512);
                                            matchedInstance = instUpper;
                                            success = true;
                                        }
                                    }
                                }
                            }
                        }

                        VariantClear(&vtName);
                        VariantClear(&vtData);
                        if (success) break;
                    }
                }

                // Query MSStorageDriver_FailurePredictStatus for global health status
                if (success && !matchedInstance.empty()) {
                    ScopedBstr qStatus(L"SELECT InstanceName, PredictFailure FROM MSStorageDriver_FailurePredictStatus");
                    ComPtr<IEnumWbemClassObject> enumSt;
                    if (qStatus.value &&
                        SUCCEEDED(svc->ExecQuery(wql.value, qStatus.value,
                                                 WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                                                 nullptr, enumSt.Put()))) {
                        while (true) {
                            ComPtr<IWbemClassObject> obj;
                            ULONG uReturn = 0;
                            if (FAILED(enumSt->Next(WBEM_INFINITE, 1, obj.Put(), &uReturn)) || uReturn == 0) {
                                break;
                            }
                            VARIANT vtName, vtPred;
                            VariantInit(&vtName);
                            VariantInit(&vtPred);
                            if (SUCCEEDED(obj->Get(L"InstanceName", 0, &vtName, nullptr, nullptr)) &&
                                vtName.vt == VT_BSTR && vtName.bstrVal != nullptr) {
                                if (ToUpperAscii(WideToUtf8(vtName.bstrVal)) == matchedInstance) {
                                    if (SUCCEEDED(obj->Get(L"PredictFailure", 0, &vtPred, nullptr, nullptr)) &&
                                        vtPred.vt == VT_BOOL) {
                                        if (outPredictFailureKnown) *outPredictFailureKnown = true;
                                        if (outPredictFailure) *outPredictFailure = (vtPred.boolVal != VARIANT_FALSE);
                                    }
                                    VariantClear(&vtName);
                                    VariantClear(&vtPred);
                                    break;
                                }
                            }
                            VariantClear(&vtName);
                            VariantClear(&vtPred);
                        }
                    }
                }
            }
        }
    }

    if (shouldUninit) {
        CoUninitialize();
    }
    return success;
}

bool DispatchAtaCmd(HANDLE hDisk, int driveIndex, BridgeProtocol proto,
                    uint8_t cmd, uint8_t features, uint8_t target, uint8_t out512[512]) {
    switch (proto) {
        case BridgeProtocol::Sat12:
            return SendSat12DataIn(hDisk, cmd, features, target, out512);
        case BridgeProtocol::Sat16:
            return SendSat16DataIn(hDisk, cmd, features, target, out512);
        case BridgeProtocol::AtaJMicron:
            return SendJMicronAtaDataIn(hDisk, cmd, features, target, out512);
        case BridgeProtocol::AtaSunplus:
            return SendSunplusAtaDataIn(hDisk, cmd, features, target, out512);
        case BridgeProtocol::AtaPassThrough:
            return SendAtaPassThroughDataIn(hDisk, cmd, features, target, out512);
        case BridgeProtocol::SmartRcvDriveData:
            if (cmd == 0xB0) return SendSmartRcvDriveDataCmd(hDisk, driveIndex, features, out512);
            return false;
        default:
            return false;
    }
}

struct AtaReadOutcome {
    bool smartOk = false;
    bool threshOk = false;
    bool identifyOk = false;
    bool statusKnown = false;
    bool statusExceeded = false;
    BridgeProtocol proto = BridgeProtocol::None;
    uint8_t target = 0xA0;
    AtaSmartValues smart = {};
    AtaSmartThresholds thresh = {};
    AtaIdentifyInfo identify = {};
};

AtaReadOutcome ReadAtaFull(HANDLE hDisk, int driveIndex, uint16_t usbVid, uint16_t usbPid,
                           const std::string& pnpDeviceId, const std::string& model) {
    AtaReadOutcome res;

    // Build safe candidate channel list based on bus/VID (never blast vendor opcodes to unrelated devices!)
    std::vector<std::pair<BridgeProtocol, uint8_t>> candidates;
    candidates.push_back({BridgeProtocol::Sat12, 0xA0});
    candidates.push_back({BridgeProtocol::Sat12, 0xB0});
    candidates.push_back({BridgeProtocol::Sat16, 0xA0});
    candidates.push_back({BridgeProtocol::Sat16, 0xB0});

    if (usbVid == 0x152D || (usbVid == 0x04BB && usbPid == 0x0122)) {
        candidates.push_back({BridgeProtocol::AtaJMicron, 0xA0});
        candidates.push_back({BridgeProtocol::AtaJMicron, 0xB0});
    }
    if (usbVid == 0x04FC) {
        candidates.push_back({BridgeProtocol::AtaSunplus, 0xA0});
        candidates.push_back({BridgeProtocol::AtaSunplus, 0xB0});
    }

    candidates.push_back({BridgeProtocol::AtaPassThrough, 0xA0});
    candidates.push_back({BridgeProtocol::AtaPassThrough, 0xB0});
    candidates.push_back({BridgeProtocol::SmartRcvDriveData, 0xA0});

    uint8_t buf[512] = {};
    for (const auto& c : candidates) {
        std::memset(buf, 0, sizeof(buf));
        if (DispatchAtaCmd(hDisk, driveIndex, c.first, 0xB0, 0xD0, c.second, buf) &&
            ValidateAtaSmartBuffer(buf)) {
            std::memcpy(&res.smart, buf, 512);
            res.smartOk = true;
            res.proto = c.first;
            res.target = c.second;
            break;
        }
    }

    // Try IDENTIFY DEVICE (0xEC) using winning channel (or safe channels if SMART failed)
    if (res.smartOk) {
        std::memset(buf, 0, sizeof(buf));
        if (DispatchAtaCmd(hDisk, driveIndex, res.proto, 0xEC, 0x00, res.target, buf)) {
            res.identify = ParseAtaIdentify(buf);
            res.identifyOk = res.identify.valid;
        }
        // Read SMART Thresholds (0xD1)
        std::memset(buf, 0, sizeof(buf));
        if (DispatchAtaCmd(hDisk, driveIndex, res.proto, 0xB0, 0xD1, res.target, buf) &&
            ValidateAtaThresholdBuffer(buf)) {
            std::memcpy(&res.thresh, buf, 512);
            res.threshOk = true;
        }
        // Read SMART Return Status (0xDA)
        bool exceeded = false;
        if (QueryAtaSmartReturnStatus(hDisk, res.proto, res.target, exceeded)) {
            res.statusKnown = true;
            res.statusExceeded = exceeded;
        }
    } else {
        // WMI fallback
        std::memset(buf, 0, sizeof(buf));
        bool predKnown = false, predFail = false;
        if (ReadSmartFromWmi(pnpDeviceId, model, buf, &predKnown, &predFail)) {
            std::memcpy(&res.smart, buf, 512);
            res.smartOk = true;
            res.proto = BridgeProtocol::WmiFallback;
            res.statusKnown = predKnown;
            res.statusExceeded = predFail;
        }
    }

    // If IDENTIFY wasn't obtained via winning SMART channel, try standard IDENTIFY channels
    if (!res.identifyOk) {
        for (const auto& c : candidates) {
            if (c.first == BridgeProtocol::SmartRcvDriveData) continue;
            std::memset(buf, 0, sizeof(buf));
            if (DispatchAtaCmd(hDisk, driveIndex, c.first, 0xEC, 0x00, c.second, buf)) {
                AtaIdentifyInfo id = ParseAtaIdentify(buf);
                if (id.valid) {
                    res.identify = id;
                    res.identifyOk = true;
                    break;
                }
            }
        }
    }

    return res;
}

bool IsBlacklistedUsbDevice(uint16_t vid, uint16_t pid) {
    if (vid == 0x05E3 && pid == 0x0702) return true; // Genesys card reader
    if (vid == 0x0789 && pid == 0x00D9) return true; // Logitec incompatible bridge
    return false;
}

bool IsLikelyOemUsbNvme(uint16_t vid, const std::string& model, const std::string& pnpId, bool removable, uint64_t capacityBytes) {
    // Known OEM USB-NVMe vendors (ASUS ROG Arion, Samsung T7/T9/X5, SanDisk Extreme, WD My Passport SSD, Crucial X8/X9/X10, Kingston XS, Lexar, Sabrent/VIA)
    switch (vid) {
        case 0x0B05: // ASUS (RTL9210 / ASM2362)
        case 0x04E8: // Samsung Portable SSD
        case 0x0781: // SanDisk
        case 0x1058: // WD
        case 0x0634: // Micron / Crucial
        case 0x0951: // Kingston
        case 0x05DC: // Lexar
        case 0x2109: // VIA / Sabrent
        case 0x13FD: // Initio / OEM
        case 0x1F75: // Innostor / OEM
            return !removable || capacityBytes >= 100ULL * 1000 * 1000 * 1000;
        default:
            break;
    }
    if (removable && capacityBytes < 100ULL * 1000 * 1000 * 1000) return false;
    std::string up = ToUpperAscii(model + " " + pnpId);
    return up.find("NVME") != std::string::npos ||
           up.find("RTL921") != std::string::npos ||
           up.find("JMS58") != std::string::npos ||
           up.find("ASM236") != std::string::npos ||
           up.find("ASM246") != std::string::npos;
}

bool TryUsbNvmeBridge(HANDLE hDisk, uint16_t usbVid, const std::string& model,
                      const std::string& pnpId, bool removable, uint64_t capacityBytes,
                      bool forceAfterSatFail,
                      uint8_t outSmart512[512], NvmeIdentifyInfo& outIdentify, BridgeProtocol& outProto) {
    auto tryRealtek = [&]() -> bool {
        uint8_t id4096[4096] = {};
        bool idOk = ReadNvmeIdentifyRealtek(hDisk, id4096);
        if (ReadNvmeSmartRealtek(hDisk, outSmart512)) {
            if (idOk) outIdentify = ParseNvmeIdentifyController(id4096);
            outProto = BridgeProtocol::NvmeRealtek;
            return true;
        }
        return false;
    };
    auto tryASMedia = [&]() -> bool {
        uint8_t id4096[4096] = {};
        bool idOk = ReadNvmeIdentifyASMedia(hDisk, id4096);
        if (ReadNvmeSmartASMedia(hDisk, outSmart512)) {
            if (idOk) outIdentify = ParseNvmeIdentifyController(id4096);
            outProto = BridgeProtocol::NvmeASMedia;
            return true;
        }
        return false;
    };
    auto tryJMicron = [&]() -> bool {
        uint8_t id4096[4096] = {};
        bool idOk = ReadNvmeIdentifyJMicron(hDisk, id4096);
        if (ReadNvmeSmartJMicron(hDisk, outSmart512)) {
            if (idOk) outIdentify = ParseNvmeIdentifyController(id4096);
            outProto = BridgeProtocol::NvmeJMicron;
            return true;
        }
        return false;
    };

    if (!forceAfterSatFail) {
        if (usbVid == 0x0BDA) return tryRealtek();
        if (usbVid == 0x174C) return tryASMedia();
        if (usbVid == 0x152D) return tryJMicron();
        return false;
    }

    // Post-SAT fallback for OEM rebranded NVMe enclosures (only safe non-flash devices)
    if (IsLikelyOemUsbNvme(usbVid, model, pnpId, removable, capacityBytes)) {
        if (tryRealtek()) return true;
        if (tryASMedia()) return true;
        if (tryJMicron()) return true;
    }
    return false;
}

} // namespace

bool IsProcessElevated() {
    BOOL isAdmin = FALSE;
    PSID adminGroup = nullptr;
    SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
    if (AllocateAndInitializeSid(&ntAuth, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                 DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &adminGroup)) {
        CheckTokenMembership(nullptr, adminGroup, &isAdmin);
        FreeSid(adminGroup);
    }
    return isAdmin != FALSE;
}

bool RelaunchAsAdmin(const std::wstring& extraArgs) {
    std::vector<wchar_t> pathBuf(32768, L'\0');
    DWORD len = GetModuleFileNameW(nullptr, pathBuf.data(), static_cast<DWORD>(pathBuf.size()));
    if (len == 0 || len >= pathBuf.size()) return false;

    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.lpVerb = L"runas";
    sei.lpFile = pathBuf.data();
    sei.lpParameters = extraArgs.empty() ? nullptr : extraArgs.c_str();
    sei.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&sei) != FALSE;
}

std::wstring GetExecutableDirectory() {
    std::vector<wchar_t> pathBuf(32768, L'\0');
    DWORD len = GetModuleFileNameW(nullptr, pathBuf.data(), static_cast<DWORD>(pathBuf.size()));
    if (len == 0 || len >= pathBuf.size()) return L".";
    std::wstring path(pathBuf.data(), len);
    size_t pos = path.find_last_of(L"\\/");
    return (pos != std::wstring::npos) ? path.substr(0, pos) : L".";
}

std::string WideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return "";
    int needed = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                                     nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return "";
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                        out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return L"";
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

void FormatLocalTimestamp(int64_t epochSec, std::string& outDateTime, std::string& outDate) {
    std::time_t tt = static_cast<std::time_t>(epochSec);
    struct tm localTm = {};
    if (localtime_s(&localTm, &tt) == 0) {
        char dtBuf[32] = {};
        char dBuf[16] = {};
        std::strftime(dtBuf, sizeof(dtBuf), "%Y-%m-%d %H:%M:%S", &localTm);
        std::strftime(dBuf, sizeof(dBuf), "%Y-%m-%d", &localTm);
        outDateTime = dtBuf;
        outDate = dBuf;
    } else {
        outDateTime = "1970-01-01 00:00:00";
        outDate = "1970-01-01";
    }
}

ScanReport ScanAllDisks() {
    ScanReport report;
    report.isAdmin = IsProcessElevated();
    report.scanTime = static_cast<int64_t>(std::time(nullptr));
    FormatLocalTimestamp(report.scanTime, report.scanTimeStr, report.scanDate);

    auto pnpMap = EnumerateDiskPnpInfo();
    auto letterMap = EnumerateDriveLettersByDisk();

    // Collect disk indices from SetupAPI + fallback 0..31 probe
    std::set<int> driveIndices;
    for (const auto& kv : pnpMap) driveIndices.insert(kv.first);
    for (int i = 0; i < 32; ++i) driveIndices.insert(i);

    for (int drive : driveIndices) {
        char path[64] = {};
        std::snprintf(path, sizeof(path), "\\\\.\\PhysicalDrive%d", drive);

        bool hasRwAccess = true;
        ScopedHandle h(CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
        if (!h.Valid()) {
            hasRwAccess = false;
            h.h = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        }
        if (!h.Valid()) continue;

        DiskSnapshot snap;
        snap.capturedAt = report.scanTime;
        snap.capturedAtStr = report.scanTimeStr;
        snap.captureDate = report.scanDate;
        snap.driveIndex = drive;
        snap.devicePath = path;

        if (auto itL = letterMap.find(drive); itL != letterMap.end()) {
            snap.driveLetters = itL->second;
        }
        if (auto itP = pnpMap.find(drive); itP != pnpMap.end()) {
            snap.pnpDeviceId = itP->second.pnpDeviceId;
            snap.usbVid = itP->second.usbVid;
            snap.usbPid = itP->second.usbPid;
        }

        // 1. Storage Device Property (with strict offset bounds check)
        STORAGE_PROPERTY_QUERY propQuery = {};
        propQuery.PropertyId = StorageDeviceProperty;
        propQuery.QueryType = PropertyStandardQuery;
        uint8_t descBuf[2048] = {};
        DWORD returned = 0;
        STORAGE_BUS_TYPE busType = BusTypeUnknown;
        bool removable = false;
        std::string descModel;
        std::string descSerial;
        std::string descRev;

        if (DeviceIoControl(h.h, IOCTL_STORAGE_QUERY_PROPERTY, &propQuery, sizeof(propQuery),
                            descBuf, sizeof(descBuf), &returned, nullptr) &&
            returned >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
            const auto* desc = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(descBuf);
            busType = desc->BusType;
            removable = (desc->RemovableMedia != FALSE);
            std::string vend = ReadSafeDescriptorString(descBuf, returned, desc->VendorIdOffset);
            std::string prod = ReadSafeDescriptorString(descBuf, returned, desc->ProductIdOffset);
            descRev = ReadSafeDescriptorString(descBuf, returned, desc->ProductRevisionOffset);
            descSerial = ReadSafeDescriptorString(descBuf, returned, desc->SerialNumberOffset);
            if (!vend.empty() && prod.find(vend) == std::string::npos) {
                descModel = TrimAscii(vend + " " + prod);
            } else if (!prod.empty()) {
                descModel = prod;
            } else {
                descModel = vend;
            }
        }
        if (descModel.empty()) {
            descModel = "PhysicalDrive" + std::to_string(drive);
        }
        snap.model = descModel;
        snap.serial = descSerial;
        snap.firmware = descRev;
        snap.busType = BusTypeToString(busType);

        // Skip virtual / file-backed virtual disks unless real hardware
        if (busType == BusTypeVirtual || busType == BusTypeFileBackedVirtual) {
            continue;
        }

        // 2. Capacity (IOCTL_DISK_GET_LENGTH_INFO, fallback IOCTL_DISK_GET_DRIVE_GEOMETRY_EX)
        GET_LENGTH_INFORMATION lenInfo = {};
        if (DeviceIoControl(h.h, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0,
                            &lenInfo, sizeof(lenInfo), &returned, nullptr)) {
            if (lenInfo.Length.QuadPart > 0) {
                snap.capacityBytes = static_cast<uint64_t>(lenInfo.Length.QuadPart);
            }
        }
        if (snap.capacityBytes == 0) {
            DISK_GEOMETRY_EX geomEx = {};
            if (DeviceIoControl(h.h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, nullptr, 0,
                                &geomEx, sizeof(geomEx), &returned, nullptr) &&
                geomEx.DiskSize.QuadPart > 0) {
                snap.capacityBytes = static_cast<uint64_t>(geomEx.DiskSize.QuadPart);
            }
        }

        // 3. Seek penalty
        propQuery.PropertyId = StorageDeviceSeekPenaltyProperty;
        DEVICE_SEEK_PENALTY_DESCRIPTOR seekDesc = {};
        bool hasSeekPenaltyKnown = false;
        bool hasSeekPenalty = false;
        if (DeviceIoControl(h.h, IOCTL_STORAGE_QUERY_PROPERTY, &propQuery, sizeof(propQuery),
                            &seekDesc, sizeof(seekDesc), &returned, nullptr) &&
            returned >= sizeof(DEVICE_SEEK_PENALTY_DESCRIPTOR)) {
            hasSeekPenaltyKnown = true;
            hasSeekPenalty = (seekDesc.IncursSeekPenalty != FALSE);
        }

        // 4. Protocol selection & SMART retrieval
        bool handled = false;
        const bool isUsb = (busType == BusTypeUsb) || (snap.usbVid != 0);

        if (isUsb && IsBlacklistedUsbDevice(snap.usbVid, snap.usbPid)) {
            snap.smartReadable = false;
            snap.health = HealthLevel::Unreadable;
            snap.readFailureReason = "已跳过不兼容的 USB 桥接/读卡器设备";
            snap.diskUid = BuildDiskUid(snap.model, snap.serial, snap.pnpDeviceId.empty() ? snap.devicePath : snap.pnpDeviceId, &snap.serialReliable);
            report.disks.push_back(snap);
            continue;
        }

        // 4a. Native NVMe (BusTypeNvme or RAID/Spaces NVMe passthrough via StorageQuery)
        if (busType == BusTypeNvme || (!isUsb && busType != BusTypeSata && busType != BusTypeAta)) {
            uint8_t nvmeSmart[512] = {};
            if (ReadNvmeSmartNative(h.h, nvmeSmart)) {
                uint8_t nvmeIdBuf[4096] = {};
                if (ReadNvmeIdentifyNative(h.h, nvmeIdBuf)) {
                    NvmeIdentifyInfo idInfo = ParseNvmeIdentifyController(nvmeIdBuf);
                    if (!idInfo.model.empty()) snap.model = idInfo.model;
                    if (!idInfo.serial.empty()) snap.serial = idInfo.serial;
                    if (!idInfo.firmware.empty()) snap.firmware = idInfo.firmware;
                }
                if (snap.capacityBytes == 0) {
                    snap.capacityBytes = ReadNvmeNamespaceCapacityNative(h.h);
                }
                snap.protocol = BridgeProtocol::NvmeStorageQuery;
                AnalyzeNvmeSmart(nvmeSmart, snap);
                handled = true;
            }
        }

        // 4b. Direct USB-NVMe bridges (Realtek 0x0BDA / ASMedia 0x174C / JMicron 0x152D)
        if (!handled && isUsb && hasRwAccess) {
            uint8_t nvmeSmart[512] = {};
            NvmeIdentifyInfo nvmeId;
            BridgeProtocol bridgeProto = BridgeProtocol::None;
            if (TryUsbNvmeBridge(h.h, snap.usbVid, snap.model, snap.pnpDeviceId, removable, snap.capacityBytes,
                                 false, nvmeSmart, nvmeId, bridgeProto)) {
                if (nvmeId.valid) {
                    if (!nvmeId.model.empty()) snap.model = nvmeId.model;
                    if (!nvmeId.serial.empty()) snap.serial = nvmeId.serial;
                    if (!nvmeId.firmware.empty()) snap.firmware = nvmeId.firmware;
                }
                snap.protocol = bridgeProto;
                AnalyzeNvmeSmart(nvmeSmart, snap);
                handled = true;
            }
        }

        // 4c. ATA / SATA / USB-SATA (SAT-12, SAT-16, VID-gated JMicron/Sunplus, ATA PassThrough, WMI)
        if (!handled) {
            AtaReadOutcome ata = ReadAtaFull(h.h, drive, snap.usbVid, snap.usbPid, snap.pnpDeviceId, snap.model);
            if (ata.identifyOk) {
                if (!ata.identify.model.empty()) snap.model = ata.identify.model;
                if (!ata.identify.serial.empty()) snap.serial = ata.identify.serial;
                if (!ata.identify.firmware.empty()) snap.firmware = ata.identify.firmware;
                if (snap.capacityBytes == 0 && ata.identify.capacityBytes > 0) {
                    snap.capacityBytes = ata.identify.capacityBytes;
                }
            }

            if (ata.smartOk) {
                MediaType mt = ClassifyAtaMedia(ata.identify.rotationRate,
                                                hasSeekPenaltyKnown, hasSeekPenalty,
                                                &ata.smart, snap.model);
                snap.protocol = ata.proto;
                AnalyzeAtaSmart(ata.smart,
                                ata.threshOk ? &ata.thresh : nullptr,
                                ata.statusKnown, ata.statusExceeded,
                                mt, snap);
                handled = true;
            } else if (isUsb && hasRwAccess) {
                // 4d. OEM rebranded USB-NVMe fallback (after SAT fails)
                uint8_t nvmeSmart[512] = {};
                NvmeIdentifyInfo nvmeId;
                BridgeProtocol bridgeProto = BridgeProtocol::None;
                if (TryUsbNvmeBridge(h.h, snap.usbVid, snap.model, snap.pnpDeviceId, removable, snap.capacityBytes,
                                     true, nvmeSmart, nvmeId, bridgeProto)) {
                    if (nvmeId.valid) {
                        if (!nvmeId.model.empty()) snap.model = nvmeId.model;
                        if (!nvmeId.serial.empty()) snap.serial = nvmeId.serial;
                        if (!nvmeId.firmware.empty()) snap.firmware = nvmeId.firmware;
                    }
                    snap.protocol = bridgeProto;
                    AnalyzeNvmeSmart(nvmeSmart, snap);
                    handled = true;
                }
            }

            if (!handled) {
                snap.mediaType = ClassifyAtaMedia(ata.identify.rotationRate,
                                                  hasSeekPenaltyKnown, hasSeekPenalty,
                                                  nullptr, snap.model);
                snap.smartReadable = false;
                snap.health = HealthLevel::Unreadable;
                if (!report.isAdmin || !hasRwAccess) {
                    snap.readFailureReason = "当前未具备管理员读写权限，无法发送底层 SMART/透传指令";
                } else if (isUsb) {
                    char vidBuf[32] = {};
                    std::snprintf(vidBuf, sizeof(vidBuf), "VID:0x%04X PID:0x%04X", snap.usbVid, snap.usbPid);
                    snap.readFailureReason = std::string("USB 桥接芯片限制或不支持 SMART 透传 (") + vidBuf + ")";
                } else {
                    snap.readFailureReason = "控制器或驱动限制了直接读取 SMART 原始数据";
                }
            }
        }

        // Build stable hardware UID after final model/serial resolution
        snap.diskUid = BuildDiskUid(snap.model, snap.serial,
                                    snap.pnpDeviceId.empty() ? snap.devicePath : snap.pnpDeviceId,
                                    &snap.serialReliable);
        report.disks.push_back(snap);
    }

    return report;
}

} // namespace disk_chronicle
