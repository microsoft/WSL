/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    WslCoreFilesystem.cpp

Abstract:

    This file contains filesystem helper function definitions.

--*/

#include "precomp.h"
#include "WslCoreFilesystem.h"
#include "WslSecurity.h"
#include "helpers.hpp"

namespace {

std::pair<SECURITY_DESCRIPTOR, wsl::windows::common::security::unique_acl> CreateVhdSecurityDescriptor(PSID userSid)
{
    using namespace wsl::windows::common::security;
    auto sd = CreateSecurityDescriptor(userSid);
    auto [administratorsSid, administratorsSidBuffer] = CreateSid(SECURITY_NT_AUTHORITY, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS);

    EXPLICIT_ACCESS access[2]{};
    access[0].grfAccessMode = SET_ACCESS;
    access[0].grfAccessPermissions = FILE_ALL_ACCESS;
    access[0].grfInheritance = NO_INHERITANCE;
    BuildTrusteeWithSid(&access[0].Trustee, userSid);

    // Older WSL versions open VHDs as SYSTEM, whose token includes Administrators.
    access[1].grfAccessMode = SET_ACCESS;
    access[1].grfAccessPermissions = FILE_ALL_ACCESS;
    access[1].grfInheritance = NO_INHERITANCE;
    BuildTrusteeWithSid(&access[1].Trustee, administratorsSid);

    unique_acl acl;
    THROW_IF_WIN32_ERROR(SetEntriesInAcl(ARRAYSIZE(access), access, nullptr, &acl));
    THROW_IF_WIN32_BOOL_FALSE(SetSecurityDescriptorDacl(&sd, true, acl.get(), false));
    THROW_IF_WIN32_BOOL_FALSE(SetSecurityDescriptorControl(&sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED));
    return {sd, std::move(acl)};
}

struct CopyVhdContext
{
    FILE_ID_INFO destinationId;
    wil::unique_hfile verifiedDestination;
    DWORD verificationError{ERROR_SUCCESS};
    bool destinationVerified{};
};

COPYFILE2_MESSAGE_ACTION CALLBACK VerifyCopyVhdDestination(_In_ const COPYFILE2_MESSAGE* message, _In_opt_ PVOID callbackContext) noexcept
{
    auto& context = *static_cast<CopyVhdContext*>(callbackContext);
    if (message->Type != COPYFILE2_CALLBACK_STREAM_STARTED || context.destinationVerified)
    {
        return COPYFILE2_PROGRESS_CONTINUE;
    }

    FILE_ID_INFO actualId{};
    if (!GetFileInformationByHandleEx(message->Info.StreamStarted.hDestinationFile, FileIdInfo, &actualId, sizeof(actualId)))
    {
        context.verificationError = GetLastError();
        return COPYFILE2_PROGRESS_CANCEL;
    }

    if (actualId.VolumeSerialNumber != context.destinationId.VolumeSerialNumber ||
        std::memcmp(&actualId.FileId, &context.destinationId.FileId, sizeof(actualId.FileId)) != 0)
    {
        context.verificationError = ERROR_FILE_INVALID;
        return COPYFILE2_PROGRESS_CANCEL;
    }

    HANDLE verifiedDestination{};
    if (!DuplicateHandle(GetCurrentProcess(), message->Info.StreamStarted.hDestinationFile, GetCurrentProcess(), &verifiedDestination, 0, FALSE, DUPLICATE_SAME_ACCESS))
    {
        context.verificationError = GetLastError();
        return COPYFILE2_PROGRESS_CANCEL;
    }

    context.verifiedDestination.reset(verifiedDestination);
    context.destinationVerified = true;
    return COPYFILE2_PROGRESS_CONTINUE;
}

} // namespace

wil::unique_hfile wsl::core::filesystem::CreateFile(
    _In_ LPCWSTR fileName, _In_ DWORD desiredAccess, _In_ DWORD shareMode, _In_ DWORD creationDisposition, _In_ DWORD flagsAndAttributes, _In_ PSID userSid)
{
    auto sd = windows::common::security::CreateSecurityDescriptor(userSid);
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), &sd, false};
    wil::unique_hfile file{CreateFileW(fileName, desiredAccess, shareMode, &sa, creationDisposition, flagsAndAttributes, nullptr)};
    THROW_LAST_ERROR_IF(!file);

    return file;
}

wil::unique_hfile wsl::core::filesystem::CreateVhdFile(_In_ LPCWSTR target, _In_ PSID userSid, _In_ DWORD desiredAccess, _In_ DWORD shareMode)
{
    auto [sd, acl] = CreateVhdSecurityDescriptor(userSid);
    SECURITY_ATTRIBUTES sa{sizeof(sa), &sd, false};
    wil::unique_hfile file{CreateFileW(target, desiredAccess, shareMode, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
    THROW_LAST_ERROR_IF(!file);
    return file;
}

wil::unique_hfile wsl::core::filesystem::CopyVhd(_In_ HANDLE source, _In_ LPCWSTR target, _In_ PSID userSid)
{
    std::wstring sourcePath;
    THROW_IF_FAILED(wil::GetFinalPathNameByHandleW(source, sourcePath));
    auto destination =
        CreateVhdFile(target, userSid, READ_CONTROL | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
    auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
        wil::unique_hfile file{ReOpenFile(destination.get(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0)};
        if (!file)
        {
            THROW_LAST_ERROR_IF(GetLastError() != ERROR_DELETE_PENDING);
            return;
        }

        FILE_DISPOSITION_INFO disposition{TRUE};
        THROW_IF_WIN32_BOOL_FALSE(SetFileInformationByHandle(file.get(), FileDispositionInfo, &disposition, sizeof(disposition)));
    });

    // CopyFile2 preserves streams and metadata without replacing the existing DACL. Verify the
    // destination identity before the first stream is written, then retain its non-delete-sharing
    // handle for the entire copy so the path cannot be replaced between streams.
    COPYFILE2_EXTENDED_PARAMETERS parameters{};
    parameters.dwSize = sizeof(parameters);
    CopyVhdContext context{};
    THROW_IF_WIN32_BOOL_FALSE(GetFileInformationByHandleEx(destination.get(), FileIdInfo, &context.destinationId, sizeof(context.destinationId)));
    parameters.pProgressRoutine = VerifyCopyVhdDestination;
    parameters.pvCallbackContext = &context;
    if (windows::common::helpers::GetWindowsVersion().BuildNumber >= windows::common::helpers::WindowsBuildNumbers::Nickel)
    {
        parameters.dwCopyFlags = COPY_FILE_ENABLE_SPARSE_COPY;
    }

    const auto result = CopyFile2(sourcePath.c_str(), target, &parameters);
    context.verifiedDestination.reset();
    THROW_WIN32_IF(context.verificationError, context.verificationError != ERROR_SUCCESS);
    THROW_IF_FAILED(result);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_FILE_INVALID), !context.destinationVerified);
    wil::unique_hfile file{ReOpenFile(destination.get(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, 0)};
    THROW_LAST_ERROR_IF(!file);
    THROW_IF_WIN32_BOOL_FALSE(FlushFileBuffers(file.get()));
    cleanup.release();
    return file;
}

void wsl::core::filesystem::CreateVhd(_In_ LPCWSTR target, _In_ ULONGLONG maximumSize, _In_ PSID userSid, _In_ BOOL sparse, _In_ BOOL fixed)
{
    THROW_HR_IF(
        E_INVALIDARG,
        !wsl::windows::common::string::IsPathComponentEqual(
            std::filesystem::path{target}.extension().native(), windows::common::wslutil::c_vhdxFileExtension));

    if (sparse)
    {
        EMIT_USER_WARNING(wsl::shared::Localization::MessageSparseVhdUnsafe());
    }

    VIRTUAL_STORAGE_TYPE storageType{};
    storageType.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_VHDX;
    storageType.VendorId = VIRTUAL_STORAGE_TYPE_VENDOR_MICROSOFT;

    // Create a VHDX with the specified maximum size.
    //
    // N.B. The block size was chosen based on the best practices for Linux VHDs:
    //      https://docs.microsoft.com/en-us/windows-server/virtualization/hyper-v/best-practices-for-running-linux-on-hyper-v
    CREATE_VIRTUAL_DISK_PARAMETERS createVhdParameters{};
    createVhdParameters.Version = CREATE_VIRTUAL_DISK_VERSION_2;
    createVhdParameters.Version2.BlockSizeInBytes = _1MB;
    createVhdParameters.Version2.MaximumSize = maximumSize;

    CREATE_VIRTUAL_DISK_FLAG flags = CREATE_VIRTUAL_DISK_FLAG_SUPPORT_COMPRESSED_VOLUMES;
    WI_SetFlagIf(flags, CREATE_VIRTUAL_DISK_FLAG_FULL_PHYSICAL_ALLOCATION, fixed);
    if (sparse)
    {
        WI_SetAllFlags(flags, CREATE_VIRTUAL_DISK_FLAG_SPARSE_FILE | CREATE_VIRTUAL_DISK_FLAG_SUPPORT_SPARSE_FILES_ANY_FS);
    }

    // Explicitly set the owner of the file so the default is not used.
    //
    // N.B. This ensures that HcsGrantVmAccess is able to add the required ACL
    //      to the VHD because the operation is done while impersonating the user.
    auto [sd, acl] = CreateVhdSecurityDescriptor(userSid);

    wil::unique_hfile vhd{};
    auto result = HRESULT_FROM_WIN32(
        ::CreateVirtualDisk(&storageType, target, VIRTUAL_DISK_ACCESS_NONE, &sd, flags, 0, &createVhdParameters, nullptr, &vhd));
    if (FAILED(result))
    {
        THROW_HR_WITH_USER_ERROR(
            result, shared::Localization::MessageFailedToCreateDisk(target, windows::common::wslutil::GetErrorString(result)));
    }
}

wil::unique_handle wsl::core::filesystem::OpenVhd(_In_ LPCWSTR Path, _In_ VIRTUAL_DISK_ACCESS_MASK Mask)
{
    WI_ASSERT(wsl::windows::common::wslutil::IsVhdFile(std::filesystem::path{Path}));

    // N.B. Specifying unknown for device and vendor means the system will determine the type of VHD.
    VIRTUAL_STORAGE_TYPE storageType{};
    storageType.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_UNKNOWN;
    storageType.VendorId = VIRTUAL_STORAGE_TYPE_VENDOR_UNKNOWN;

    // Older Windows versions reject the encrypted-file support flag even for unencrypted VHDs.
    auto flags = OPEN_VIRTUAL_DISK_FLAG_NONE;
    const auto windowsVersion = windows::common::helpers::GetWindowsVersion();
    if (windowsVersion.BuildNumber >= windows::common::helpers::WindowsBuildNumbers::Nickel_23H2)
    {
        flags = OPEN_VIRTUAL_DISK_FLAG_SUPPORT_ENCRYPTED_FILES;
    }

    wil::unique_handle disk;
    THROW_IF_WIN32_ERROR(OpenVirtualDisk(&storageType, Path, Mask, flags, nullptr, &disk));

    return disk;
}

void wsl::core::filesystem::CompactVhd(_In_ LPCWSTR Path)
{
    auto diskHandle = OpenVhd(Path, VIRTUAL_DISK_ACCESS_GET_INFO | VIRTUAL_DISK_ACCESS_METAOPS);

    COMPACT_VIRTUAL_DISK_PARAMETERS compact{};
    compact.Version = COMPACT_VIRTUAL_DISK_VERSION_1;

    THROW_IF_WIN32_ERROR(CompactVirtualDisk(diskHandle.get(), COMPACT_VIRTUAL_DISK_FLAG_NONE, &compact, nullptr));
}

void wsl::core::filesystem::ResizeExistingVhd(_In_ HANDLE diskHandle, _In_ ULONGLONG maximumSize, _In_ RESIZE_VIRTUAL_DISK_FLAG resizeFlag)
{
    RESIZE_VIRTUAL_DISK_PARAMETERS resize{};
    resize.Version1.NewSize = maximumSize;
    resize.Version = RESIZE_VIRTUAL_DISK_VERSION_1;
    THROW_IF_WIN32_ERROR(ResizeVirtualDisk(diskHandle, resizeFlag, &resize, nullptr));
}

ULONGLONG wsl::core::filesystem::GetDiskSize(_In_ HANDLE diskHandle)
{
    GET_VIRTUAL_DISK_INFO virtualDiskInfo{};
    virtualDiskInfo.Version = GET_VIRTUAL_DISK_INFO_SIZE;
    ULONG size = sizeof(virtualDiskInfo);

    THROW_IF_WIN32_ERROR(GetVirtualDiskInformation(diskHandle, &size, &virtualDiskInfo, nullptr));

    return virtualDiskInfo.Size.VirtualSize;
}
