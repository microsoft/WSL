/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    WslCoreFilesystem.h

Abstract:

    This file contains WSL Core filesystem helper function declarations.

--*/

#pragma once
#include "precomp.h"

#define MAX_VHD_COUNT 254

// Each virtiofs device uses the DAX cache, which is controlled by wslcore's caller, plus a couple
// of extra pages for configuration. MMIO space needs to be large page aligned (2MB), so request an
// additional 2MB to cover the couple of extra pages needed.
#define EXTRA_MMIO_SIZE_PER_VIRTIOFS_DEVICE_IN_MB 2

namespace wsl::core::filesystem {

/// <summary>
/// Create an empty import target with the same protected permissions as CreateVhd.
/// </summary>
wil::unique_hfile CreateVhdFile(_In_ LPCWSTR fileName, _In_ PSID userSid, _In_ DWORD desiredAccess = GENERIC_WRITE);

/// <summary>
/// Copy through synchronous handles, preserving streams but not source permissions.
/// The caller must prevent source writes/deletion and retain the result until committing the move.
/// </summary>
wil::unique_hfile CopyVhd(_In_ HANDLE source, _In_ LPCWSTR target, _In_ PSID userSid);

void DeleteVhdFile(_In_ HANDLE file);

/// <summary>
/// Create a VHD of the specified size, granting full access only to the specified user and BUILTIN\Administrators.
/// Administrator access preserves compatibility with older WSL versions; inherited access is disabled.
/// </summary>
void CreateVhd(_In_ LPCWSTR target, _In_ ULONGLONG maximumSize, _In_ PSID userSid, _In_ BOOL sparse, _In_ BOOL fixed);

wil::unique_handle OpenVhd(_In_ LPCWSTR Path, _In_ VIRTUAL_DISK_ACCESS_MASK Mask);

void CompactVhd(_In_ LPCWSTR Path);

void ResizeExistingVhd(_In_ HANDLE diskHandle, _In_ ULONGLONG maximumSize, _In_ RESIZE_VIRTUAL_DISK_FLAG resizeFlag);

ULONGLONG GetDiskSize(_In_ HANDLE diskHandle);

} // namespace wsl::core::filesystem
