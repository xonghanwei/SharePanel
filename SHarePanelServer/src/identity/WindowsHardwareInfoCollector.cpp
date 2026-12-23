#include "SharePanel/Identity/ClientId.h"

#if defined(_WIN32)

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include <combaseapi.h>
#include <guiddef.h>
#include <initguid.h>
#include <objbase.h>
#include <rpc.h>
#include <wbemidl.h>
#include <winioctl.h>
#include <windows.h>

#if defined(_MSC_VER)
DEFINE_GUID(CLSID_WbemLocator,
            0x4590F811, 0x1D3A, 0x11D0, 0x89, 0x1F, 0x00, 0xAA, 0x00, 0x4B, 0x2E, 0x24);
DEFINE_GUID(IID_IWbemLocator,
            0xDC12A687, 0x737F, 0x11CF, 0x88, 0x4D, 0x00, 0xAA, 0x00, 0x4B, 0x2E, 0x24);
#endif

#ifndef RPC_C_IMPERSONATION_LEVEL_IDENTIFY
#define RPC_C_IMPERSONATION_LEVEL_IDENTIFY 1
#endif
#ifndef RPC_C_IMPERSONATION_LEVEL_IMPERSONATE
#define RPC_C_IMPERSONATION_LEVEL_IMPERSONATE 2
#endif

namespace sc::identity {
namespace {

std::string wideToUtf8(const std::wstring& value) {
    if (value.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                         static_cast<int>(value.size()),
                                         nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                        out.data(), size, nullptr, nullptr);
    return out;
}

std::string trimCopy(const std::string& value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::vector<std::string> queryWmiStrings(const wchar_t* wql,
                                         const wchar_t* property) {
    std::vector<std::string> result;

    const HRESULT coInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool ownsCom = coInit == S_OK || coInit == S_FALSE;
    if (!ownsCom && coInit != RPC_E_CHANGED_MODE) {
        return result;
    }

    CoInitializeSecurity(nullptr, -1, nullptr, nullptr,
                         RPC_C_AUTHN_LEVEL_DEFAULT,
                         RPC_C_IMPERSONATION_LEVEL_IDENTIFY,
                         nullptr, EOAC_NONE, nullptr);

    IWbemLocator* locator = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_WbemLocator, nullptr,
                                  CLSCTX_INPROC_SERVER,
                                  IID_IWbemLocator,
                                  reinterpret_cast<void**>(&locator));
    if (FAILED(hr)) {
        if (ownsCom) {
            CoUninitialize();
        }
        return result;
    }

    IWbemServices* services = nullptr;
    hr = locator->ConnectServer(L"ROOT\\CIMV2", nullptr, nullptr, nullptr,
                                0, 0, 0, &services);
    locator->Release();
    if (FAILED(hr)) {
        if (ownsCom) {
            CoUninitialize();
        }
        return result;
    }

    CoSetProxyBlanket(services, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                      RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMPERSONATION_LEVEL_IMPERSONATE,
                      nullptr, EOAC_NONE);

    IEnumWbemClassObject* enumerator = nullptr;
    hr = services->ExecQuery(L"WQL", const_cast<wchar_t*>(wql),
                             WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                             nullptr, &enumerator);
    if (FAILED(hr)) {
        services->Release();
        if (ownsCom) {
            CoUninitialize();
        }
        return result;
    }

    while (true) {
        IWbemClassObject* object = nullptr;
        ULONG returned = 0;
        hr = enumerator->Next(WBEM_INFINITE, 1, &object, &returned);
        if (FAILED(hr) || returned == 0) {
            break;
        }

        VARIANT value;
        VariantInit(&value);
        if (SUCCEEDED(object->Get(property, 0, &value, nullptr, nullptr)) &&
            value.vt == VT_BSTR && value.bstrVal != nullptr) {
            const auto item = trimCopy(wideToUtf8(value.bstrVal));
            if (!item.empty()) {
                result.push_back(item);
            }
        }
        VariantClear(&value);
        object->Release();
    }

    enumerator->Release();
    services->Release();
    if (ownsCom) {
        CoUninitialize();
    }
    return result;
}

bool readRegistryString(HKEY root, const wchar_t* path,
                        const wchar_t* name, std::string& value) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, path, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return false;
    }

    DWORD size = 0;
    if (RegQueryValueExW(key, name, nullptr, nullptr, nullptr, &size) != ERROR_SUCCESS ||
        size == 0) {
        RegCloseKey(key);
        return false;
    }

    std::wstring buffer(size / sizeof(wchar_t), L'\0');
    const LONG status = RegQueryValueExW(
        key, name, nullptr, nullptr,
        reinterpret_cast<LPBYTE>(buffer.data()), &size);
    RegCloseKey(key);
    if (status != ERROR_SUCCESS) {
        return false;
    }

    value = trimCopy(wideToUtf8(buffer));
    return !value.empty();
}

std::string readFirstPhysicalDriveSerial() {
    HANDLE handle = CreateFileW(L"\\\\.\\PhysicalDrive0",
                                GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr,
                                OPEN_EXISTING,
                                0,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return {};
    }

    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageDeviceProperty;
    query.QueryType = PropertyStandardQuery;

    STORAGE_DESCRIPTOR_HEADER header{};
    DWORD bytes = 0;
    if (!DeviceIoControl(handle, IOCTL_STORAGE_QUERY_PROPERTY,
                         &query, sizeof(query),
                         &header, sizeof(header), &bytes, nullptr) ||
        header.Size == 0) {
        CloseHandle(handle);
        return {};
    }

    std::vector<std::uint8_t> buffer(header.Size, 0);
    if (!DeviceIoControl(handle, IOCTL_STORAGE_QUERY_PROPERTY,
                         &query, sizeof(query),
                         buffer.data(), static_cast<DWORD>(buffer.size()),
                         &bytes, nullptr)) {
        CloseHandle(handle);
        return {};
    }
    CloseHandle(handle);

    const auto* descriptor =
        reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(buffer.data());
    if (descriptor->SerialNumberOffset == 0 ||
        descriptor->SerialNumberOffset >= buffer.size()) {
        return {};
    }

    const char* serial =
        reinterpret_cast<const char*>(buffer.data() + descriptor->SerialNumberOffset);
    return trimCopy(serial);
}

void uniqueSorted(std::vector<std::string>& values) {
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
}

} // namespace

ClientIdError WindowsHardwareInfoCollector::collect(HardwareIdentity& identity) const {
    identity = HardwareIdentity{};

    identity.cpuIds = queryWmiStrings(L"SELECT ProcessorId FROM Win32_Processor",
                                      L"ProcessorId");
    auto cpuNames = queryWmiStrings(L"SELECT Name FROM Win32_Processor", L"Name");
    identity.cpuIds.insert(identity.cpuIds.end(), cpuNames.begin(), cpuNames.end());
    if (identity.cpuIds.empty()) {
        std::string cpu;
        if (readRegistryString(HKEY_LOCAL_MACHINE,
                               L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                               L"Identifier", cpu)) {
            identity.cpuIds.push_back(cpu);
        }
        if (readRegistryString(HKEY_LOCAL_MACHINE,
                               L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                               L"ProcessorNameString", cpu)) {
            identity.cpuIds.push_back(cpu);
        }
    }

    identity.gpuIds = queryWmiStrings(L"SELECT DeviceID FROM Win32_VideoController",
                                      L"DeviceID");
    auto gpuNames = queryWmiStrings(L"SELECT Name FROM Win32_VideoController", L"Name");
    identity.gpuIds.insert(identity.gpuIds.end(), gpuNames.begin(), gpuNames.end());

    identity.memorySerials = queryWmiStrings(L"SELECT SerialNumber FROM Win32_PhysicalMemory",
                                             L"SerialNumber");
    auto capacities = queryWmiStrings(L"SELECT Capacity FROM Win32_PhysicalMemory",
                                      L"Capacity");
    for (const auto& capacity : capacities) {
        try {
            identity.memoryBytes += std::stoull(capacity);
        } catch (...) {
        }
    }
    if (identity.memoryBytes == 0) {
        MEMORYSTATUSEX status{};
        status.dwLength = sizeof(status);
        if (GlobalMemoryStatusEx(&status)) {
            identity.memoryBytes = status.ullTotalPhys;
        }
    }

    identity.diskSerials = queryWmiStrings(L"SELECT SerialNumber FROM Win32_DiskDrive",
                                           L"SerialNumber");
    const auto physicalDriveSerial = readFirstPhysicalDriveSerial();
    if (!physicalDriveSerial.empty()) {
        identity.diskSerials.push_back(physicalDriveSerial);
    }

    identity.boardIds = queryWmiStrings(L"SELECT UUID FROM Win32_ComputerSystemProduct",
                                        L"UUID");
    auto boardSerials = queryWmiStrings(L"SELECT SerialNumber FROM Win32_BaseBoard",
                                        L"SerialNumber");
    identity.boardIds.insert(identity.boardIds.end(),
                             boardSerials.begin(), boardSerials.end());
    std::string biosSerial;
    if (readRegistryString(HKEY_LOCAL_MACHINE,
                           L"HARDWARE\\DESCRIPTION\\System\\BIOS",
                           L"SystemSerialNumber", biosSerial)) {
        identity.boardIds.push_back(biosSerial);
    }

    uniqueSorted(identity.cpuIds);
    uniqueSorted(identity.gpuIds);
    uniqueSorted(identity.memorySerials);
    uniqueSorted(identity.diskSerials);
    uniqueSorted(identity.boardIds);
    return ClientIdError::Ok;
}

} // namespace sc::identity

#endif
