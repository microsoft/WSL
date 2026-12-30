// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "ServiceBusyToken.h"
#include "InstallGuard.h"
#include "registry.hpp"

namespace wsl::windows::service {

void ServiceBusyToken::Initialize() noexcept
try
{
    auto lock = s_lock.lock_exclusive();
    CreateEventIfNeeded();
    if (s_busyEvent)
    {
        // An existing, abandoned event may need to be reset
        s_busyEvent.ResetEvent();
    }
}
CATCH_LOG()

// Reporting that the service is busy is not strictly necessary.
// If anything fails here, we proceed normally.
void ServiceBusyToken::CreateEventIfNeeded()
{
    if (s_busyEvent)
    {
        return;
    }

    auto [serviceSid, serviceSidBuffer] = wsl::windows::common::security::GetWslServiceSid();
    wil::unique_hlocal_string serviceSidString;
    THROW_IF_WIN32_BOOL_FALSE(ConvertSidToStringSidW(serviceSid, &serviceSidString));

    const auto sddl = std::format(
        // Owner: WslService
        L"O:{0}"
        // DACL is protected
        L"D:P"
        // 0x100000 = Synchronize, 0x020000 = Read control, 0x000002 = Modify state
        // Allow WslService synchronize, read-control, and modify-state
        L"(A;;0x120002;;;{0})"
        // Allow Builtin Administrators synchronize and read-control
        L"(A;;0x120000;;;BA)",
        serviceSidString.get());
    wil::unique_hlocal_security_descriptor descriptor;
    THROW_IF_WIN32_BOOL_FALSE(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr));

    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor.get(), FALSE};
    auto flags = CREATE_EVENT_MANUAL_RESET | (s_activity.IsBusy() ? CREATE_EVENT_INITIAL_SET : 0);
    auto access = SYNCHRONIZE | READ_CONTROL | EVENT_MODIFY_STATE;
    wil::unique_event event;
    event.reset(CreateEventExW(&attributes, wsl::windows::common::install::c_serviceBusyEventName, flags, access));
    THROW_LAST_ERROR_IF(!event);

    THROW_HR_IF_MSG(
        E_ACCESSDENIED,
        !wsl::windows::common::install::IsServiceBusyEventTrusted(event.get(), serviceSid),
        "%ls must be owned by and writable only by the WSL service",
        wsl::windows::common::install::c_serviceBusyEventName);

    s_busyEvent = std::move(event);
}

void ServiceBusyToken::UpdateEventStateForCurrentCount()
{
    CreateEventIfNeeded();

    if (s_activity.IsBusy())
    {
        s_busyEvent.SetEvent();
    }
    else
    {
        s_busyEvent.ResetEvent();
    }
}

#ifndef WSL_OFFICIAL_BUILD
void ServiceBusyToken::SignalOnExitForTest() noexcept
try
{
    if (wsl::windows::common::registry::ReadDword(
            HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Lxss\\Test", L"SignalBusyEventOnExit", 0) == 0)
    {
        return;
    }

    auto lock = s_lock.lock_exclusive();
    THROW_HR_IF_MSG(E_UNEXPECTED, !s_busyEvent, "Service busy event is unavailable for shutdown test");

    s_busyEvent.SetEvent();
    s_busyEvent.reset();
}
CATCH_LOG()
#endif

ServiceBusyToken::ServiceBusyToken(ServiceActivity::Access access)
{
    auto lock = s_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_BUSY), !s_activity.TryAcquire(access));

    try
    {
        UpdateEventStateForCurrentCount();
    }
    CATCH_LOG()
}

ServiceBusyToken::~ServiceBusyToken()
{
    try
    {
        auto lock = s_lock.lock_exclusive();
        s_activity.Release();
        UpdateEventStateForCurrentCount();
    }
    CATCH_LOG()
}

} // namespace wsl::windows::service
