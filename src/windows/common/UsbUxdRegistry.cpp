// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "UsbUxdRegistry.h"
#include "stringshared.h"
#include <cstddef>
#include <setupapi.h>

namespace wsl::windows::common::usb::uxd {

namespace {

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

} // namespace wsl::windows::common::usb::uxd