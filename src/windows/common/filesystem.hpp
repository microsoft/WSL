/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    filesystem.hpp

Abstract:

    This file contains file system function declarations.

--*/

#pragma once

#include <functional>
#include <optional>

#include "wslservice.h"

#define LXSS_FS_TYPE_DRVFS "drvfs"
#define LXSS_FS_TYPE_LXFS "lxfs"
#define LXSS_FS_TYPE_SHAREFS "sharefs"
#define LXSS_FS_TYPE_TMPFS "tmpfs"
#define LXSS_FS_TYPE_WSLFS "wslfs"

namespace wsl::windows::common::filesystem {

enum class TempFileFlags
{
    None = 0x0,
    DeleteOnClose = 0x1,
    InheritHandle = 0x2
};

DEFINE_ENUM_FLAG_OPERATORS(TempFileFlags);

// Used only in unit tests.
constexpr ULONG c_case_sensitive_folders_only = 0x100;

// Make sure that the above flag doesn't conflict with create instance flags
static_assert((LXSS_CREATE_INSTANCE_FLAGS_ALL & c_case_sensitive_folders_only) == 0);

struct TempFile
{
    std::filesystem::path Path;
    wil::unique_hfile Handle;
    TempFileFlags Flags = TempFileFlags::None;

    TempFile(
        _In_ DWORD DesiredAccess,
        _In_ DWORD ShareMode,
        _In_ DWORD CreationDisposition,
        _In_ TempFileFlags Flags = TempFileFlags::None,
        _In_opt_ std::wstring_view Extension = {});

    ~TempFile();

    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;

    TempFile(TempFile&& other) noexcept
    {
        *this = std::move(other);
    }

    TempFile& operator=(TempFile&& other) noexcept
    {
        std::swap(Path, other.Path);
        std::swap(Handle, other.Handle);
        std::swap(Flags, other.Flags);
        return *this;
    }
};

inline void FreeLXSS_ADDMOUNT(_Inout_opt_ PLX_KMAPPATHS_ADDMOUNT pMount)
{
    if (pMount)
    {
        if (pMount->Source)
        {
            CoTaskMemFree((LPVOID)pMount->Source);
        }

        if (pMount->Target)
        {
            CoTaskMemFree((LPVOID)pMount->Target);
        }

        if (pMount->FsType)
        {
            CoTaskMemFree((LPVOID)pMount->FsType);
        }

        if (pMount->WindowsDataRoot && (pMount->WindowsDataRoot != INVALID_HANDLE_VALUE))
        {
            CloseHandle(pMount->WindowsDataRoot);
        }
    }
}

using unique_lxss_addmount = wil::unique_struct<LX_KMAPPATHS_ADDMOUNT, decltype(&FreeLXSS_ADDMOUNT), FreeLXSS_ADDMOUNT>;

/// <summary>
/// Creates a mount for instance creation.
/// </summary>
unique_lxss_addmount CreateMount(
    _In_ PCWSTR NtPath, _In_ PCWSTR Source, _In_opt_ LPCSTR Target, _In_ LPCSTR FsType, _In_ ULONG Mode, _In_ bool forWrite = true);

/// <summary>
/// Creates a directory for the root file system.
/// </summary>
void CreateRootFs(_In_ PCWSTR Path, _In_ ULONG Version);

void DeviceIoControl(_In_ HANDLE handle, _In_ ULONG code, _In_ gsl::span<const gsl::byte> input = {});

NTSTATUS
DeviceIoControlNoThrow(_In_ HANDLE handle, _In_ ULONG code, _In_ gsl::span<const gsl::byte> input = {});

std::pair<ULONG, ULONG> EnumerateFixedDrives(HANDLE Token = nullptr);

/// <summary>
/// Creates a directory with the given path if it does not exist. Throws if creating the directory
/// failed.
/// </summary>
bool EnsureDirectory(_In_ LPCWSTR pPath);

/// <summary>
/// Marks every directory in a tree case-sensitive.
/// </summary>
void EnsureCaseSensitiveDirectory(_In_ PCWSTR Path, _In_ ULONG Flags);

/// <summary>
/// Creates a directory with the given path if it does not exist, and applies
/// the specified attributes if the directory doesn't have any. Throws if
/// creating the directory or applying the attributes failed.
/// </summary>
void EnsureDirectoryWithAttributes(_In_ PCWSTR Path, _In_ ULONG Mode, _In_ ULONG Uid, _In_ ULONG Gid, _In_ ULONG Flags, _In_ ULONG DistroVersion);

bool FileExists(_In_ LPCWSTR Path);

/// <summary>
/// Resolves Path to an absolute, canonical form. The path is made absolute against the current
/// directory first because std::filesystem::weakly_canonical does not reliably resolve a relative
/// path on its own. '..' components are collapsed and symlinks are resolved for the portion of the
/// path that exists, so a path naming a file that does not exist yet still succeeds.
/// Throws on failure.
/// </summary>
std::filesystem::path GetCanonicalPath(const std::filesystem::path& Path);

/// <summary>
/// Non-throwing overload of GetCanonicalPath. On failure Error is set and an empty path is
/// returned; on success Error is cleared.
/// </summary>
std::filesystem::path GetCanonicalPath(const std::filesystem::path& Path, std::error_code& Error);

std::filesystem::path GetFullPath(_In_ LPCWSTR Path);

std::pair<std::string, std::string> GetHostAndDomainNames();

std::string GetLinuxHostName();

/// <summary>
/// Gets the base path for legacy installs.
/// </summary>
std::filesystem::path GetLegacyBasePath(_In_ HANDLE UserToken);

std::filesystem::path GetLocalAppDataPath(_In_ HANDLE userToken);

std::filesystem::path GetKnownFolderPath(const KNOWNFOLDERID& id, DWORD flags, HANDLE token = nullptr);

std::filesystem::path GetTempFilename();

std::filesystem::path GetTempFolderPath(_In_ HANDLE userToken);

std::string GetWindowsHosts(const std::filesystem::path& Path);

/// <summary>
/// True when Name can be created on Windows unchanged: no invalid characters, no trailing space or dot,
/// and not a reserved device name. An empty name is accepted.
/// </summary>
bool IsRepresentableFileName(std::wstring_view Name);

/// <summary>
/// Creates a uniquely named staging directory under Parent and returns its path. The name is
/// derived from a fresh GUID so concurrent callers never collide. Throws if the directory cannot
/// be created.
/// </summary>
std::filesystem::path MakeStagingDirectory(const std::filesystem::path& Parent);

/// <summary>
/// A staging directory that is removed, with everything under it, once it goes out of scope.
/// </summary>
class StagingDirectory
{
public:
    explicit StagingDirectory(const std::filesystem::path& Parent);
    ~StagingDirectory();

    NON_COPYABLE(StagingDirectory);
    NON_MOVABLE(StagingDirectory);

    const std::filesystem::path& Path() const noexcept;

private:
    std::filesystem::path m_path;
};

/// <summary>
/// Returns Path without trailing separators, for quoting on a tar.exe command line where a trailing '\'
/// would escape the closing quote. A root keeps its separator, doubled.
/// </summary>
std::wstring StripTrailingSeparators(const std::filesystem::path& Path);

/// <summary>
/// Runs the System32 tar.exe with Arguments and the given standard handles, and returns its exit code.
/// </summary>
DWORD RunTar(std::wstring_view Arguments, HANDLE Stdin, HANDLE Stdout);

/// <summary>
/// Extracts the tar stream written by WriteArchive into Destination through a staging directory. A set
/// RebaseName renames a single archive root, or gathers several roots under a directory of that name; an
/// empty name merges entries under their own names. Entries under an archive symlink are rejected, and
/// existing destination links are replaced, not followed.
/// </summary>
void ExtractArchiveInto(const std::filesystem::path& Destination, const std::optional<std::wstring>& RebaseName, const std::function<void(HANDLE)>& WriteArchive);

/// <summary>
/// Extracts a tar stream holding exactly one file to DestinationFile, creating the parent directory if
/// needed. Empty, multi-member and directory archives are rejected before anything is moved.
/// </summary>
void ExtractSingleFileAs(const std::filesystem::path& DestinationFile, const std::function<void(HANDLE)>& WriteArchive);

/// <summary>
/// Copies the tree at Resolved to LinkName under StagingRoot and returns the copied path. Links inside the
/// tree are kept as links, so only the one that was named is dereferenced.
/// </summary>
std::filesystem::path StageDereferencedTree(
    const std::filesystem::path& StagingRoot, const std::filesystem::path& LinkName, const std::filesystem::path& Resolved);

/// <summary>
/// Opens a directory handle with read/execute, optionally also write, & full sharing. The path
/// must exist and be a directory. Throws if the directory cannot be opened.
/// </summary>
wil::unique_hfile OpenDirectoryHandle(_In_ LPCWSTR pPath, _In_ bool forWrite);

/// <summary>
/// Opens a directory handle with read/execute, optionally also write, & full sharing. The path
/// must exist and be a directory.
/// </summary>
wil::unique_hfile OpenDirectoryHandleNoThrow(_In_ LPCWSTR pPath, _In_ bool forWrite);

/// <summary>
/// Opens the null device.
/// </summary>
wil::unique_hfile OpenNulDevice(_In_ DWORD DesiredAccess);

wil::unique_hfile OpenRelativeFile(
    _In_opt_ HANDLE Parent,
    _In_ PUNICODE_STRING RelativePath,
    _In_ ACCESS_MASK DesiredAccess,
    _In_ ULONG Disposition,
    _In_ ULONG CreateOptions,
    _In_opt_ PVOID EaBuffer = nullptr,
    _In_ ULONG EaSize = 0);

std::pair<NTSTATUS, wil::unique_hfile> OpenRelativeFileNoThrow(
    _In_opt_ HANDLE Parent,
    _In_ PUNICODE_STRING RelativePath,
    _In_ ACCESS_MASK DesiredAccess,
    _In_ ULONG Disposition,
    _In_ ULONG CreateOptions,
    _In_opt_ PVOID EaBuffer = nullptr,
    _In_ ULONG EaSize = 0);

/// <summary>
/// Container paths are POSIX. Returns the last path component, ignoring trailing separators.
/// Dot components and the root carry no name of their own and yield an empty string. The result is
/// a POSIX name, which may hold characters that no Windows file name can, so a caller building a
/// Windows path from it has to validate it first.
/// </summary>
std::string PosixBaseName(std::string_view Path);

wil::unique_hfile ReopenFile(_In_ HANDLE Handle, _In_ ACCESS_MASK DesiredAccess, _In_ ULONG CreateOptions);

void QueryInformationFile(_In_ HANDLE Handle, _Out_writes_bytes_(Length) PVOID Buffer, _In_ ULONG Length, _In_ FILE_INFORMATION_CLASS FileInformationClass);

template <typename T>
void QueryInformationFile(_In_ HANDLE Handle, _Out_ T& Buffer, _In_ FILE_INFORMATION_CLASS FileInformationClass)
{
    QueryInformationFile(Handle, &Buffer, sizeof(Buffer), FileInformationClass);
}

VOID QuerySingleEaFile(_In_ HANDLE Handle, _Out_ PIO_STATUS_BLOCK IoStatus, _In_ std::string_view EaName, _Out_writes_bytes_(Length) PVOID Buffer, _In_ ULONG Length);

std::vector<CHAR> QuerySingleEaFile(_In_ HANDLE Handle, _In_ std::string_view EaName);

NTSTATUS
QuerySingleEaFileNoThrow(
    _In_ HANDLE Handle, _Out_ PIO_STATUS_BLOCK IoStatus, _In_ std::string_view EaName, _Out_writes_bytes_(Length) PVOID Buffer, _In_ ULONG Length);

void SetInformationFile(_In_ HANDLE Handle, _In_reads_bytes_(Length) PVOID Buffer, _In_ ULONG Length, _In_ FILE_INFORMATION_CLASS FileInformationClass);

template <typename T>
void SetInformationFile(_In_ HANDLE Handle, _In_ T& Buffer, _In_ FILE_INFORMATION_CLASS FileInformationClass)
{
    SetInformationFile(Handle, &Buffer, sizeof(Buffer), FileInformationClass);
}

std::optional<std::filesystem::path> TryGetPathFromFileUrl(const std::wstring& Url);

struct HostVolumeDiskSpaceInfo
{
    std::wstring VolumePath;
    ULONGLONG FreeBytesAvailable = 0;
};

constexpr ULONGLONG c_lowHostDiskSpaceThresholdBytes = 64ull * 1024 * 1024;

/// <summary>
/// Best-effort query for the host volume path and available free bytes for the given filesystem path.
/// Returns std::nullopt if the volume or free space cannot be determined.
/// </summary>
std::optional<HostVolumeDiskSpaceInfo> TryGetHostVolumeDiskSpace(_In_opt_ PCWSTR Path) noexcept;

/// <summary>
/// Builds a localized diagnostic hint when a disk operation fails due to ERROR_DISK_FULL or
/// when the host volume containing DiskPath has less than c_lowHostDiskSpaceThresholdBytes free.
/// </summary>
std::optional<std::wstring> TryBuildLowHostDiskSpaceHint(_In_opt_ PCWSTR DiskPath, _In_ HRESULT FailureResult) noexcept;
std::optional<std::wstring> TryBuildLowHostDiskSpaceHint(_In_ PCWSTR DiskPath, _In_ HRESULT FailureResult, _In_ const HostVolumeDiskSpaceInfo& DiskSpace) noexcept;

std::wstring UnquotePath(_In_ LPCWSTR Path);

/// <summary>
/// Updates the init binary.
/// </summary>
void UpdateInit(_In_ PCWSTR BasePath, _In_ ULONG DistroVersion);

/// <summary>
/// Wipes out the directory with the given path if it exists, then creates it again and returns
/// an open directory handle onto it.
/// </summary>
wil::unique_hfile WipeAndOpenDirectory(_In_ LPCWSTR pPath);

} // namespace wsl::windows::common::filesystem
