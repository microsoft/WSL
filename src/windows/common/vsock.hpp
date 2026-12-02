// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include <winsock2.h>
#include <afunix.h>
#include <filesystem>
#include <wil/resource.h>

namespace wsl::windows::common::vsock {

SOCKADDR_UN GetUnixSocketAddress(_In_ const std::filesystem::path& Path);

// Timeout bounds each wait for the bridge's response to CONNECT, which arrives once the guest accepts the connection.
wil::unique_socket Connect(_In_ const std::filesystem::path& VsockPath, _In_ unsigned long Port, _In_ gsl::span<const HANDLE> ExitHandles, _In_ DWORD Timeout);

} // namespace wsl::windows::common::vsock
