// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include <string_view>

namespace wsl::windows::common::install {

// Installer/service contract: the service keeps this event signaled while any workload is active.
inline constexpr auto c_serviceBusyEventName = L"Global\\WslServiceBusyEvent";

// Best-effort snapshot; it does not prevent workloads from starting after the check.
// Throws if the status cannot be determined.
bool IsServiceBusy();

// Checks if the client performing this installation is from an explicit install command,
// such as "wsl --update" or "msiexec" (from CLI, or double-clicking the MSI).
// The client is the process that called MsiInstallProduct().
bool IsExplicitInstallClient(std::wstring_view clientProcessId);

// Checks that WslService owns the event and no other SID is granted write/control access.
bool IsServiceBusyEventTrusted(HANDLE handle);
bool IsServiceBusyEventTrusted(HANDLE handle, PSID serviceSid);
bool IsServiceBusyEventDescriptorTrusted(PSECURITY_DESCRIPTOR descriptor, PSID serviceSid);

} // namespace wsl::windows::common::install
