/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    interop.hpp

Abstract:

    This file contains interop function declarations.

--*/

#pragma once

#include <gsl/gsl>
#include <string>
#include <string_view>
#include <winsock2.h>

namespace wsl::windows::common::interop {

// Prototype provenance only: a same-user Windows process can forge this environment variable.
inline constexpr auto c_vmInteropVmIdEnvironmentVariable = L"WSL_VM_INTEROP_VM_ID";

bool IsMstscExecutable(std::wstring_view applicationName);
std::wstring BuildEnvironment(gsl::span<gsl::byte> environmentData, const GUID* vmId = nullptr);

void WorkerThread(_In_ wil::unique_handle&& ServerPortHandle);

DWORD VmModeWorkerThread(_In_ wsl::shared::SocketChannel& channel, _In_ const GUID& VmId, _In_ bool IgnoreExit = false);

} // namespace wsl::windows::common::interop
