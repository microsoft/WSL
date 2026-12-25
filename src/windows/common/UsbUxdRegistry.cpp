// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "UsbUxdRegistry.h"
#include "helpers.hpp"
#include "registry.hpp"
#include "stringshared.h"
#include <cfgmgr32.h>
#include <cstddef>
#include <ktmw32.h>
#include <set>
#include <setupapi.h>
#include <string_view>
#include <type_traits>

namespace wsl::windows::common::usb::uxd {

namespace {

    constexpr wchar_t c_policyPath[] = L"SYSTEM\\CurrentControlSet\\Services\\UsbHub\\uxd_control\\policy";
    constexpr wchar_t c_mappingPath[] = L"SYSTEM\\CurrentControlSet\\Services\\UsbHub\\uxd_control\\pnp";
    constexpr wchar_t c_enumPath[] = L"SYSTEM\\CurrentControlSet\\Enum\\";
    constexpr wchar_t c_portKey[] = L"Device Parameters\\uxd";
    constexpr std::wstring_view c_portValuePrefix = L"uxd_port_";
    constexpr uint32_t c_reservationVersion = 1;

    static_assert(std::is_standard_layout_v<Reservation> && std::is_trivially_copyable_v<Reservation>);
    static_assert(alignof(Reservation) == 4 && sizeof(Reservation) == 68);
    static_assert(offsetof(Reservation, Version) == 0);
    static_assert(offsetof(Reservation, PnpGuid) == 4);
    static_assert(offsetof(Reservation, OwnerGuid) == 20);
    static_assert(offsetof(Reservation, DeleteOnShutdown) == 36);
    static_assert(offsetof(Reservation, DeleteOnReload) == 40);
    static_assert(offsetof(Reservation, DeleteOnDisconnect) == 44);
    static_assert(offsetof(Reservation, Reserved) == 48);

    std::wstring GetReservationRegistryPath(const std::wstring& HubInstanceId)
    {
        constexpr std::wstring_view c_prefix = L"USB\\";
        const auto separator = HubInstanceId.find(L'\\', c_prefix.size());
        THROW_HR_IF(
            E_INVALIDARG,
            !wsl::shared::string::StartsWith(HubInstanceId, c_prefix, true) || separator == std::wstring::npos ||
                separator == c_prefix.size() || separator + 1 == HubInstanceId.size() ||
                HubInstanceId.find(L'\\', separator + 1) != std::wstring::npos ||
                HubInstanceId.find(L'\0') != std::wstring::npos || HubInstanceId.size() >= MAX_DEVICE_ID_LEN);
        return std::format(L"{}{}\\{}", c_enumPath, HubInstanceId, c_portKey);
    }

    std::wstring GetUxdPortRegistryValueName(uint32_t Port)
    {
        THROW_HR_IF(E_INVALIDARG, Port == 0 || Port > 999);
        return std::format(L"{}{:03}", c_portValuePrefix, Port);
    }

    wil::unique_handle CreateRegistryTransaction()
    {
        const auto handle = CreateTransaction(nullptr, nullptr, 0, 0, 0, 0, nullptr);
        THROW_LAST_ERROR_IF(handle == INVALID_HANDLE_VALUE);
        return wil::unique_handle(handle);
    }

    wil::unique_hkey OpenRegistryKeyIfExists(HKEY Root, const std::wstring& Path, REGSAM Access = KEY_READ)
    {
        auto [key, result] = registry::OpenKeyNoThrow(Root, Path.c_str(), Access);
        if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || result == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND))
        {
            return {};
        }
        THROW_IF_FAILED(result);
        return std::move(key);
    }

    bool RegistryValueExists(HKEY Key, const std::wstring& Name)
    {
        const auto error = RegQueryValueExW(Key, Name.c_str(), nullptr, nullptr, nullptr, nullptr);
        if (error == ERROR_FILE_NOT_FOUND)
        {
            return false;
        }
        THROW_IF_WIN32_ERROR(error);
        return true;
    }

    void DeleteRegistryValueIfExists(HKEY Key, const std::wstring& Name)
    {
        const auto error = RegDeleteValueW(Key, Name.c_str());
        if (error != ERROR_FILE_NOT_FOUND)
        {
            THROW_IF_WIN32_ERROR(error);
        }
    }

    std::optional<Reservation> ReadReservationRegistryValue(HKEY Key, const std::wstring& Name)
    {
        Reservation entry{};
        DWORD size = sizeof(entry);
        DWORD type = 0;
        const auto error = RegQueryValueExW(Key, Name.c_str(), nullptr, &type, reinterpret_cast<BYTE*>(&entry), &size);
        if (error == ERROR_FILE_NOT_FOUND)
        {
            return {};
        }

        THROW_IF_WIN32_ERROR(error);
        THROW_WIN32_IF(ERROR_INVALID_DATA, type != REG_BINARY || size != sizeof(entry) || entry.Version != c_reservationVersion);
        return entry;
    }

    bool IsWinUsbMapping(HKEY Key, const std::wstring& Name)
    {
        wchar_t text[ARRAYSIZE(c_winusbHardwareId)]{};
        DWORD size = sizeof(text);
        DWORD type = 0;
        const auto error = RegQueryValueExW(Key, Name.c_str(), nullptr, &type, reinterpret_cast<BYTE*>(text), &size);
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_MORE_DATA)
        {
            return false;
        }

        THROW_IF_WIN32_ERROR(error);
        return type == REG_SZ && size == sizeof(text) && text[ARRAYSIZE(text) - 1] == L'\0' &&
               wsl::shared::string::IsEqual(text, c_winusbHardwareId, true);
    }

    void ForEachReservation(const auto& Callback)
    {
        const auto root = OpenRegistryKeyIfExists(HKEY_LOCAL_MACHINE, std::wstring(c_enumPath) + L"USB");
        if (!root)
        {
            return;
        }

        for (const auto& [hardwareName, hardware] : registry::EnumKeys(root.get(), KEY_READ))
        {
            for (const auto& [instanceName, instance] : registry::EnumKeys(hardware.get(), KEY_READ))
            {
                const auto key = OpenRegistryKeyIfExists(instance.get(), c_portKey);
                if (!key)
                {
                    continue;
                }

                for (const auto& [name, type] : registry::EnumValues(key.get()))
                {
                    if (type != REG_BINARY || !wsl::shared::string::StartsWith(name, c_portValuePrefix, true))
                    {
                        continue;
                    }

                    std::optional<Reservation> entry;
                    try
                    {
                        entry = ReadReservationRegistryValue(key.get(), name);
                    }
                    catch (...)
                    {
                        const auto error = wil::ResultFromCaughtException();
                        THROW_HR_IF(error, error != HRESULT_FROM_WIN32(ERROR_INVALID_DATA) && error != HRESULT_FROM_WIN32(ERROR_MORE_DATA));
                    }

                    if (entry && Callback(*entry, hardwareName, instanceName, name))
                    {
                        return;
                    }
                }
            }
        }
    }

    HRESULT QuerySupport() noexcept
    try
    {
        const auto infPath = wil::GetWindowsDirectoryW<std::wstring>() + L"\\INF\\winusb.inf";
        const auto rawInf = SetupOpenInfFileW(infPath.c_str(), nullptr, INF_STYLE_WIN4, nullptr);
        THROW_LAST_ERROR_IF(rawInf == INVALID_HANDLE_VALUE);
        wil::unique_any<HINF, decltype(&SetupCloseInfFile), SetupCloseInfFile> inf(rawInf);

        const auto rawDevices = SetupDiCreateDeviceInfoList(nullptr, nullptr);
        THROW_LAST_ERROR_IF(rawDevices == INVALID_HANDLE_VALUE);
        wil::unique_any<HDEVINFO, decltype(&SetupDiDestroyDeviceInfoList), SetupDiDestroyDeviceInfoList> devices(rawDevices);

        SP_DEVINSTALL_PARAMS_W parameters{sizeof(parameters)};
        THROW_IF_WIN32_BOOL_FALSE(SetupDiGetDeviceInstallParamsW(devices.get(), nullptr, &parameters));
        WI_SetFlag(parameters.Flags, DI_ENUMSINGLEINF);
        WI_SetFlag(parameters.FlagsEx, DI_FLAGSEX_ALLOWEXCLUDEDDRVS);
        THROW_IF_FAILED(StringCchCopyW(parameters.DriverPath, ARRAYSIZE(parameters.DriverPath), infPath.c_str()));
        THROW_IF_WIN32_BOOL_FALSE(SetupDiSetDeviceInstallParamsW(devices.get(), nullptr, &parameters));
        THROW_IF_WIN32_BOOL_FALSE(SetupDiBuildDriverInfoList(devices.get(), nullptr, SPDIT_CLASSDRIVER));

        for (DWORD index = 0;; ++index)
        {
            SP_DRVINFO_DATA_W driver{sizeof(driver)};
            if (!SetupDiEnumDriverInfoW(devices.get(), nullptr, SPDIT_CLASSDRIVER, index, &driver))
            {
                const auto error = GetLastError();
                THROW_WIN32_IF(error, error != ERROR_NO_MORE_ITEMS);
                return S_FALSE;
            }

            DWORD size = 0;
            if (!SetupDiGetDriverInfoDetailW(devices.get(), nullptr, &driver, nullptr, 0, &size))
            {
                const auto error = GetLastError();
                THROW_WIN32_IF(error, error != ERROR_INSUFFICIENT_BUFFER);
            }
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), size < sizeof(SP_DRVINFO_DETAIL_DATA_W));
            std::vector<BYTE> buffer(size);
            auto* details = reinterpret_cast<SP_DRVINFO_DETAIL_DATA_W*>(buffer.data());
            details->cbSize = sizeof(*details);
            THROW_IF_WIN32_BOOL_FALSE(SetupDiGetDriverInfoDetailW(devices.get(), nullptr, &driver, details, size, nullptr));

            const auto capacity = (buffer.size() - offsetof(SP_DRVINFO_DETAIL_DATA_W, HardwareID)) / sizeof(wchar_t);
            THROW_HR_IF(
                HRESULT_FROM_WIN32(ERROR_INVALID_DATA),
                details->CompatIDsOffset > capacity || details->CompatIDsLength > capacity - details->CompatIDsOffset);
            const std::wstring_view ids(details->HardwareID, static_cast<size_t>(details->CompatIDsOffset) + details->CompatIDsLength);
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), !ids.empty() && ids.back() != L'\0');
            if (!std::ranges::any_of(ids | std::views::split(L'\0'), [](const auto& id) {
                    return wsl::shared::string::IsEqual(std::wstring_view(id.begin(), id.end()), c_winusbHardwareId, true);
                }))
            {
                continue;
            }

            wchar_t section[LINE_LEN]{};
            THROW_IF_WIN32_BOOL_FALSE(
                SetupDiGetActualSectionToInstallW(inf.get(), details->SectionName, section, ARRAYSIZE(section), nullptr, nullptr));
            if (SetupGetLineCountW(inf.get(), section) >= 0)
            {
                return S_OK;
            }
            const auto error = GetLastError();
            THROW_WIN32_IF(error, error != ERROR_SECTION_NOT_FOUND);
        }
    }
    CATCH_RETURN()

} // namespace

bool IsSupported()
{
    static const bool supported = QuerySupport() == S_OK;
    return supported;
}

bool HasReservation(const PortLocation& Location)
{
    const auto key = OpenRegistryKeyIfExists(HKEY_LOCAL_MACHINE, GetReservationRegistryPath(Location.HubInstanceId));
    return key && RegistryValueExists(key.get(), GetUxdPortRegistryValueName(Location.PortNumber));
}

std::optional<Reservation> ReadReservation(const PortLocation& Location)
{
    const auto key = OpenRegistryKeyIfExists(HKEY_LOCAL_MACHINE, GetReservationRegistryPath(Location.HubInstanceId));
    if (!key)
    {
        return {};
    }
    return ReadReservationRegistryValue(key.get(), GetUxdPortRegistryValueName(Location.PortNumber));
}

bool OwnsReservation(const GUID& Owner, const Reservation& Value) noexcept
{
    return IsEqualGUID(Owner, Value.PnpGuid) && IsEqualGUID(Owner, Value.OwnerGuid);
}

std::vector<std::pair<PortLocation, Reservation>> FindReservations(const std::vector<GUID>& ReservationIds)
{
    if (ReservationIds.empty())
    {
        return {};
    }

    std::set<GUID, helpers::GuidLess> pending(ReservationIds.begin(), ReservationIds.end());
    std::vector<std::pair<PortLocation, Reservation>> reservations;
    reservations.reserve(pending.size());
    ForEachReservation([&](const Reservation& entry, const auto& hardware, const auto& instance, const auto& name) {
        const auto match = pending.find(entry.PnpGuid);
        if (match == pending.end() || !OwnsReservation(*match, entry))
        {
            return false;
        }

        try
        {
            const auto port = gsl::narrow_cast<uint32_t>(wsl::shared::string::ToUInt64(name.c_str() + c_portValuePrefix.size()));
            THROW_WIN32_IF(ERROR_INVALID_DATA, !wsl::shared::string::IsEqual(name, GetUxdPortRegistryValueName(port), true));
            reservations.emplace_back(PortLocation{std::format(L"USB\\{}\\{}", hardware, instance), port}, entry);
            pending.erase(match);
        }
        CATCH_LOG_MSG("Reading USB reservation '%ls' on '%ls\\%ls'", name.c_str(), hardware.c_str(), instance.c_str())
        return pending.empty();
    });
    return reservations;
}

void CreateMapping(const GUID& Id)
{
    const auto policy = registry::CreateKey(HKEY_LOCAL_MACHINE, c_policyPath);
    if (registry::ReadDword(policy.get(), nullptr, L"UxdGlobalEnable", 0) != 1)
    {
        registry::WriteDword(policy.get(), nullptr, L"UxdGlobalEnable", 1);
    }

    const auto key = registry::CreateKey(HKEY_LOCAL_MACHINE, c_mappingPath);
    const auto name = wsl::shared::string::GuidToString<wchar_t>(Id);
    THROW_WIN32_IF(ERROR_ALREADY_EXISTS, RegistryValueExists(key.get(), name));
    registry::WriteString(key.get(), nullptr, name.c_str(), c_winusbHardwareId);
}

bool IsMappingValid(const GUID& Id)
{
    const auto key = OpenRegistryKeyIfExists(HKEY_LOCAL_MACHINE, c_mappingPath);
    return key && IsWinUsbMapping(key.get(), wsl::shared::string::GuidToString<wchar_t>(Id));
}

void PublishReservation(const PortLocation& Location, const GUID& Id)
{
    const auto transaction = CreateRegistryTransaction();
    wil::unique_hkey key;
    THROW_IF_WIN32_ERROR(RegCreateKeyTransactedW(
        HKEY_LOCAL_MACHINE,
        GetReservationRegistryPath(Location.HubInstanceId).c_str(),
        0,
        nullptr,
        REG_OPTION_NON_VOLATILE,
        KEY_READ | KEY_WRITE,
        nullptr,
        key.put(),
        nullptr,
        transaction.get(),
        nullptr));

    const auto name = GetUxdPortRegistryValueName(Location.PortNumber);
    THROW_WIN32_IF(ERROR_BUSY, RegistryValueExists(key.get(), name));
    const Reservation entry{
        .Version = c_reservationVersion, .PnpGuid = Id, .OwnerGuid = Id, .DeleteOnShutdown = 1, .DeleteOnReload = 1, .DeleteOnDisconnect = 1};
    THROW_IF_WIN32_ERROR(RegSetValueExW(key.get(), name.c_str(), 0, REG_BINARY, reinterpret_cast<const BYTE*>(&entry), sizeof(entry)));
    THROW_IF_WIN32_BOOL_FALSE(CommitTransaction(transaction.get()));
}

bool RemoveReservationIfIdMatches(const PortLocation& Location, const GUID& Id)
{
    const auto transaction = CreateRegistryTransaction();
    wil::unique_hkey key;
    const auto error = RegOpenKeyTransactedW(
        HKEY_LOCAL_MACHINE,
        GetReservationRegistryPath(Location.HubInstanceId).c_str(),
        0,
        KEY_READ | KEY_WRITE,
        key.put(),
        transaction.get(),
        nullptr);
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
    {
        return false;
    }
    THROW_IF_WIN32_ERROR(error);

    const auto name = GetUxdPortRegistryValueName(Location.PortNumber);
    const auto entry = ReadReservationRegistryValue(key.get(), name);
    if (!entry || !OwnsReservation(Id, *entry))
    {
        return false;
    }

    DeleteRegistryValueIfExists(key.get(), name);
    THROW_IF_WIN32_BOOL_FALSE(CommitTransaction(transaction.get()));
    return true;
}

void RemoveMapping(const GUID& Id)
{
    const auto key = OpenRegistryKeyIfExists(HKEY_LOCAL_MACHINE, c_mappingPath, KEY_SET_VALUE);
    if (key)
    {
        DeleteRegistryValueIfExists(key.get(), wsl::shared::string::GuidToString<wchar_t>(Id));
    }

    const auto systemKey = registry::OpenKey(HKEY_LOCAL_MACHINE, L"SYSTEM", KEY_QUERY_VALUE);
    THROW_IF_WIN32_ERROR(RegFlushKey(systemKey.get()));
}

} // namespace wsl::windows::common::usb::uxd