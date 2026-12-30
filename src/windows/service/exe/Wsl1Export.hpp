// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include <functional>
#include <span>

namespace wsl::windows::service {

class Wsl1Export
{
public:
    // The caller must stop the distribution and prevent it from restarting for the duration of the export.
    static void ExportRootfs(
        const std::filesystem::path& Rootfs, ULONG DistroVersion, const std::function<void(std::span<const std::byte>)>& Write, HANDLE CancelHandle = nullptr);
};

} // namespace wsl::windows::service
