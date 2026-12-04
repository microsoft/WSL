// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "InstallGuard.h"
#include <charconv>

bool wsl::windows::common::install::IsServiceBusy()
{
    wil::unique_event event;
    if (!event.try_open(c_serviceBusyEventName, SYNCHRONIZE | READ_CONTROL))
    {
        THROW_LAST_ERROR_IF(GetLastError() != ERROR_FILE_NOT_FOUND);
        return false;
    }

    THROW_HR_IF(E_ACCESSDENIED, !IsServiceBusyEventTrusted(event.get()));

    // The event is signaled while the service is busy.
    const auto result = WaitForSingleObject(event.get(), 0);
    THROW_LAST_ERROR_IF(result == WAIT_FAILED);
    THROW_HR_IF(E_UNEXPECTED, result != WAIT_OBJECT_0 && result != WAIT_TIMEOUT);
    return result == WAIT_OBJECT_0;
}

bool wsl::windows::common::install::IsExplicitInstallClient(std::wstring_view clientProcessId)
{
    // Parse the PID and find the client process
    const auto pidString = wsl::windows::common::string::WideToMultiByte(clientProcessId);
    DWORD pid{};
    const auto result = std::from_chars(pidString.data(), pidString.data() + pidString.size(), pid);
    THROW_HR_IF(E_INVALIDARG, result.ec != std::errc{} || result.ptr != pidString.data() + pidString.size() || pid == 0);

    const wil::unique_process_handle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
    THROW_LAST_ERROR_IF_NULL(process.get());

    // Check if the process is one of the allowed processes:
    // * Double-click on the MSI -> msiexec.exe
    // * 'wsl --update' -> wsl.exe
    // * MSIX install -> wslinstaller.exe
    // TODO: Consider if we need additional validation. For example, checking for a MS signature,
    // a specific location, or the original file name.
    std::wstring path;
    THROW_IF_FAILED(wil::QueryFullProcessImageNameW(process.get(), 0, path));
    const auto name = std::filesystem::path(path).filename().wstring();
    return _wcsicmp(name.c_str(), L"msiexec.exe") == 0 || _wcsicmp(name.c_str(), L"wsl.exe") == 0 ||
           _wcsicmp(name.c_str(), L"wslinstaller.exe") == 0;
}

bool wsl::windows::common::install::IsServiceBusyEventTrusted(HANDLE handle)
{
    auto [serviceSid, serviceSidBuffer] = wsl::windows::common::security::GetWslServiceSid();
    return IsServiceBusyEventTrusted(handle, serviceSid);
}

bool wsl::windows::common::install::IsServiceBusyEventTrusted(HANDLE handle, PSID serviceSid)
{
    wil::unique_hlocal_security_descriptor descriptor;
    THROW_IF_WIN32_ERROR(GetSecurityInfo(
        handle, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, nullptr, &descriptor));
    return IsServiceBusyEventDescriptorTrusted(descriptor.get(), serviceSid);
}

bool wsl::windows::common::install::IsServiceBusyEventDescriptorTrusted(PSECURITY_DESCRIPTOR descriptor, PSID serviceSid)
{
    // Must be owned by the service
    PSID owner{};
    BOOL defaulted{};
    THROW_IF_WIN32_BOOL_FALSE(GetSecurityDescriptorOwner(descriptor, &owner, &defaulted));
    if (!owner || !EqualSid(owner, serviceSid))
    {
        return false;
    }

    // Must have a DACL to be able to limit signaling to the service
    BOOL present{};
    PACL dacl{};
    THROW_IF_WIN32_BOOL_FALSE(GetSecurityDescriptorDacl(descriptor, &present, &dacl, &defaulted));
    if (!present || !dacl)
    {
        return false;
    }

    for (DWORD index = 0; index < dacl->AceCount; ++index)
    {
        void* ace{};
        THROW_IF_WIN32_BOOL_FALSE(GetAce(dacl, index, &ace));
        const auto* header = static_cast<ACE_HEADER*>(ace);
        if (WI_IsFlagSet(header->AceFlags, INHERIT_ONLY_ACE) || header->AceType == ACCESS_DENIED_ACE_TYPE)
        {
            // This ACE does not allow signaling so we look at the next one
            continue;
        }

        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE)
        {
            return false;
        }

        const auto allowed = static_cast<ACCESS_ALLOWED_ACE*>(ace);
        constexpr ACCESS_MASK writeAccess = EVENT_MODIFY_STATE | WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL;
        if (WI_IsAnyFlagSet(allowed->Mask, writeAccess))
        {
            // If the ACE allows signaling, it must be for the service or the creator owner (which is the service).
            if (!EqualSid(&allowed->SidStart, serviceSid) && !IsWellKnownSid(&allowed->SidStart, WinCreatorOwnerRightsSid))
            {
                return false;
            }
        }
    }

    return true;
}
