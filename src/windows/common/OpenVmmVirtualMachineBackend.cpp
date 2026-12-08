/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    OpenVmmVirtualMachineBackend.cpp

Abstract:

    Implementation of IVirtualMachineBackend - represents a single OpenVMM-based VM instance.

--*/

#include "precomp.h"
#include "OpenVmmVirtualMachineBackend.h"
#include <afunix.h>
#include <bitset>
#include <ctime>
#include "GuestDeviceManager.h"
#include "GuestConnector.h"
#include "HandleIO.h"
#include "Localization.h"
#include "SubProcess.h"
#include "vsock.hpp"
#include "wslopenvmm.h"

using wsl::windows::common::Context;
using wsl::windows::common::ExecutionContext;
using wsl::windows::common::vm::c_maximumDisks;
using wsl::windows::common::vm::c_mib;
using wsl::windows::common::vm::c_notSupported;

namespace validation = wsl::windows::common::vm::validation;

namespace {

constexpr UINT32 c_rpcTimeoutMs = 30000;
constexpr std::wstring_view c_savedStatePrefix = L"saved-state-";
constexpr std::wstring_view c_savedStateExtension = L".vmrs";
// Hybrid vsock embeds the AF_VSOCK port in the first field of this AF_HYPERV service ID.
constexpr std::wstring_view c_vsockServiceIdSuffix = L"-facb-11e6-bd58-64006a7986d3";

using validation::ValidateResourceId;

void DestroyConfig(WslOpenVmmConfig* Config) noexcept
{
    WslOpenVmmDestroyConfig(&Config);
}

using UniqueConfig = wil::unique_any<WslOpenVmmConfig*, decltype(&DestroyConfig), DestroyConfig>;

class OpenVmmTerminationTarget final : public VmTerminationHandle::Target
{
public:
    explicit OpenVmmTerminationTarget(wil::unique_handle Job) : m_job(std::move(Job))
    {
    }

    void ForceTerminate() override
    {
        THROW_IF_WIN32_BOOL_FALSE(TerminateJobObject(m_job.get(), 1));
    }

private:
    wil::unique_handle m_job;
};

template <typename Fn>
decltype(auto) RunAsToken(HANDLE Token, Fn&& Operation)
{
    const auto runAsToken = wil::impersonate_token(Token);
    return std::forward<Fn>(Operation)();
}

void CreateDirectoryWithSddl(const std::filesystem::path& Path, const std::wstring& Sddl, HANDLE Token = nullptr)
{
    wil::unique_hlocal_security_descriptor security;
    THROW_IF_WIN32_BOOL_FALSE(ConvertStringSecurityDescriptorToSecurityDescriptorW(Sddl.c_str(), SDDL_REVISION_1, &security, nullptr));
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), security.get(), FALSE};
    wil::unique_token_reverter runAsToken;
    if (Token)
    {
        runAsToken = wil::impersonate_token(Token);
    }

    THROW_IF_WIN32_BOOL_FALSE(CreateDirectoryW(Path.c_str(), &attributes));
}

void DeleteOwnedFile(const std::filesystem::path& Path, HANDLE Token) noexcept
{
    if (Path.empty() || !Token)
    {
        return;
    }

    // Impersonate the OpenVMM process token so SYSTEM never deletes a path inside a user-writable socket directory.
    wil::unique_token_reverter runAsToken;
    if (FAILED(LOG_IF_FAILED(wil::impersonate_token_nothrow(Token, runAsToken))))
    {
        return;
    }

    if (!DeleteFileW(Path.c_str()))
    {
        const auto error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
        {
            LOG_WIN32(error);
        }
    }
}

void RemoveSocketDirectory(const std::filesystem::path& Path, HANDLE Token) noexcept
{
    if (Path.empty() || !Token)
    {
        return;
    }

    bool contentsCleared = false;
    {
        wil::unique_token_reverter runAsToken;
        if (SUCCEEDED(LOG_IF_FAILED(wil::impersonate_token_nothrow(Token, runAsToken))))
        {
            LOG_IF_FAILED(wil::RemoveDirectoryRecursiveNoThrow(Path.c_str(), wil::RemoveDirectoryOptions::KeepRootDirectory));
            contentsCleared = true;
        }
    }

    // Remove the root directory itself from SystemTemp as SYSTEM; RemoveDirectoryW is non-recursive and
    // SystemTemp prevents the owner from replacing the root directory with a junction.
    if (contentsCleared)
    {
        LOG_IF_WIN32_BOOL_FALSE(RemoveDirectoryW(Path.c_str()));
    }
}

std::filesystem::path PrepareCrashDumpPath(const VmCrashCaptureRequest& Request, const VmInstanceId& Identity)
{
    auto runAsUser = wil::impersonate_token(Identity.UserToken.get());
    wsl::windows::common::filesystem::EnsureDirectory(Request.SavedStateFolder->c_str());
    const auto vmId = wsl::shared::string::GuidToString<wchar_t>(Identity.VmId, wsl::shared::string::GuidToStringFlags::None);
    return Request.SavedStateFolder.value() / std::format(L"{}{}-{}{}", c_savedStatePrefix, std::time(nullptr), vmId, c_savedStateExtension);
}

// Returns a temp directory where users can't modify other accounts' entries. SystemTemp, which only SYSTEM and
// administrators can modify, is used when the system has it.
std::filesystem::path GetServiceTempPath()
{
    const std::filesystem::path windowsDirectory = wil::GetWindowsDirectoryW<std::wstring>();
    auto tempPath = windowsDirectory / L"SystemTemp";
    if (!wsl::windows::common::filesystem::FileExists(tempPath.c_str()))
    {
        tempPath = windowsDirectory / L"Temp";
    }

    return tempPath;
}

// Creates a directory for OpenVMM to write saved state to when it runs elevated for an unelevated VM owner. Only SYSTEM
// and administrators can modify it, so the owner can't redirect OpenVMM's write to a location that only an administrator
// can write.
std::filesystem::path CreateCrashDumpStagingDirectory()
{
    GUID directoryId{};
    THROW_IF_FAILED(CoCreateGuid(&directoryId));
    auto directory =
        GetServiceTempPath() /
        (L"wsl-openvmm-" + wsl::shared::string::GuidToString<wchar_t>(directoryId, wsl::shared::string::GuidToStringFlags::None));

    wil::unique_hlocal_security_descriptor security;
    THROW_IF_WIN32_BOOL_FALSE(ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)", SDDL_REVISION_1, &security, nullptr));
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), security.get(), FALSE};
    THROW_IF_WIN32_BOOL_FALSE(CreateDirectoryW(directory.c_str(), &attributes));
    return directory;
}

// Copies saved state that OpenVMM wrote to its staging directory into the VM owner's folder. The copy is created as the
// owner, so the owner's access to the folder applies.
void CopyStagedCrashDump(const std::filesystem::path& StagedPath, const std::filesystem::path& DumpPath, HANDLE UserToken)
{
    const wil::unique_hfile staged{
        CreateFileW(StagedPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (!staged)
    {
        const auto error = GetLastError();
        THROW_WIN32_IF(error, error != ERROR_FILE_NOT_FOUND);
        return;
    }

    wil::unique_hfile dump;
    {
        const auto runAsUser = wil::impersonate_token(UserToken);
        dump.reset(CreateFileW(DumpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        THROW_LAST_ERROR_IF(!dump);
    }

    wsl::windows::common::relay::InterruptableRelay(staged.get(), dump.get());
}

std::filesystem::path GetVsockListenerPath(const std::filesystem::path& VsockPath, GuestServicePort Port)
{
    return std::format(L"{}_{:08x}{}", VsockPath.native(), Port.Value, c_vsockServiceIdSuffix);
}

// Returns the primary token that OpenVMM runs with. OpenVMM serves virtio-fs shares by impersonating each share's token,
// which Windows allows only for a token at no higher integrity level than its own. So that a VM started by an
// administrator's unelevated session can also serve the administrator's elevated sessions, OpenVMM runs as the
// elevated token linked to that session's token. Other users only have unelevated sessions, so OpenVMM runs as them.
wil::unique_handle CreateProcessToken(HANDLE UserToken)
{
    std::optional<wil::unique_token_linked_token> linkedToken;
    if (wil::get_token_information<TOKEN_ELEVATION_TYPE>(UserToken) == TokenElevationTypeLimited)
    {
        linkedToken = wil::get_linked_token_information(UserToken);
    }

    wil::unique_handle processToken;
    THROW_IF_WIN32_BOOL_FALSE(DuplicateTokenEx(
        linkedToken ? linkedToken->LinkedToken : UserToken, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenPrimary, &processToken));

    return processToken;
}

// OpenVMM serves a virtio-fs share by impersonating the share's token. Windows lets it impersonate only a token for the
// same user at no higher integrity level than its own; anything else would hand the VM process access that it does not
// have.
void ValidateFileSystemToken(HANDLE Token, HANDLE ProcessToken)
{
    // Each user session owns its own VM, so a share token always belongs to the VM owner.
    WI_ASSERT(EqualSid(
        wil::get_token_information<TOKEN_USER>(Token)->User.Sid, wil::get_token_information<TOKEN_USER>(ProcessToken)->User.Sid));

    THROW_HR_IF_MSG(
        E_ACCESSDENIED,
        wsl::windows::common::security::GetUserBasicIntegrityLevel(Token) > wsl::windows::common::security::GetUserBasicIntegrityLevel(ProcessToken),
        "OpenVMM cannot serve virtio-fs at a higher integrity level than its own");
}

// Opens a VHD or VHDX as Token and attaches it for raw access, which lets OpenVMM access the image through the
// returned handle with Token's rights rather than its own.
wil::unique_handle OpenVirtualDiskForRawAccess(const std::filesystem::path& Path, bool ReadOnly, HANDLE Token)
{
    // N.B. Specifying unknown for device and vendor means the system will determine the type of VHD.
    VIRTUAL_STORAGE_TYPE storageType{VIRTUAL_STORAGE_TYPE_DEVICE_UNKNOWN, VIRTUAL_STORAGE_TYPE_VENDOR_UNKNOWN};
    OPEN_VIRTUAL_DISK_PARAMETERS parameters{};
    parameters.Version = OPEN_VIRTUAL_DISK_VERSION_2;
    parameters.Version2.ReadOnly = ReadOnly;
    // A unique resiliency GUID keeps VHDMP from sharing the virtual disk with another open of the same image. Cached I/O
    // matches how OpenVMM opens disks by path.
    THROW_IF_FAILED(CoCreateGuid(&parameters.Version2.ResiliencyGuid));
    auto flags = OPEN_VIRTUAL_DISK_FLAG_CACHED_IO;
    if (wsl::windows::common::helpers::GetWindowsVersion().BuildNumber >= wsl::windows::common::helpers::WindowsBuildNumbers::Nickel_23H2)
    {
        WI_SetFlag(flags, OPEN_VIRTUAL_DISK_FLAG_SUPPORT_ENCRYPTED_FILES);
    }

    wil::unique_handle disk;
    {
        auto runAsUser = wil::impersonate_token(Token);
        THROW_IF_WIN32_ERROR(OpenVirtualDisk(&storageType, Path.c_str(), VIRTUAL_DISK_ACCESS_NONE, flags, &parameters, &disk));
    }

    auto attachFlags = ATTACH_VIRTUAL_DISK_FLAG_NO_LOCAL_HOST;
    WI_SetFlagIf(attachFlags, ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY, ReadOnly);
    THROW_IF_WIN32_ERROR(AttachVirtualDisk(disk.get(), nullptr, attachFlags, 0, nullptr, nullptr));
    return disk;
}

// Returns a scope guard that closes Handle, a handle value that was duplicated into Process.
auto CloseRemoteHandleOnExit(HANDLE Process, HANDLE Handle)
{
    return wil::scope_exit([Process, Handle] {
        LOG_IF_WIN32_BOOL_FALSE(DuplicateHandle(Process, Handle, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE));
    });
}

// Returns whether OpenVMM may still use the value of a handle that was duplicated into it for a call that failed.
//
// N.B. wslopenvmm registers the handle with OpenVMM before it sends the call's request. OpenVMM reads the value only while
//      processing the registration, and makes its own duplicate. A call that timed out may have stopped waiting before
//      OpenVMM processed the registration, so the handle is then left open until OpenVMM exits, so that its value can't
//      be reused for another handle first.
bool OpenVmmMayStillUseHandle(HRESULT Result)
{
    return Result == HRESULT_FROM_WIN32(WAIT_TIMEOUT);
}

// Fails unless Token may open the image of an attached disk for the access the disk needs, so that another requester
// can reuse the attachment. The image is already open for raw access and can't be opened again, so this checks its
// security descriptor instead, including the mandatory integrity label so that an unelevated requester can't write an
// image labeled at a higher integrity level.
void CheckAttachedDiskAccess(const std::filesystem::path& Path, bool ReadOnly, HANDLE Token)
{
    wil::unique_hlocal_security_descriptor securityDescriptor;
    THROW_IF_WIN32_ERROR(GetNamedSecurityInfoW(
        Path.c_str(),
        SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        wil::out_param_ptr<PSECURITY_DESCRIPTOR*>(securityDescriptor)));

    wil::unique_handle identificationToken;
    THROW_IF_WIN32_BOOL_FALSE(DuplicateToken(Token, SecurityIdentification, &identificationToken));

    GENERIC_MAPPING mapping{FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
    const DWORD desiredAccess = FILE_GENERIC_READ | (ReadOnly ? 0 : FILE_GENERIC_WRITE);
    PRIVILEGE_SET privileges{};
    DWORD privilegesLength = sizeof(privileges);
    DWORD grantedAccess{};
    BOOL accessStatus{};
    THROW_IF_WIN32_BOOL_FALSE(AccessCheck(
        securityDescriptor.get(), identificationToken.get(), desiredAccess, &mapping, &privileges, &privilegesLength, &grantedAccess, &accessStatus));
    THROW_HR_IF(E_ACCESSDENIED, !accessStatus);
}

// Fails unless Token can open Path for the access a persistent memory device needs. OpenVMM opens the file by path as the
// VM owner, so the file is first opened as the requester, which applies every access check Windows makes on an open.
void CheckFileOpenAccess(const std::filesystem::path& Path, bool ReadOnly, HANDLE Token)
{
    auto runAsUser = wil::impersonate_token(Token);
    const wil::unique_hfile file{CreateFileW(
        Path.c_str(),
        FILE_GENERIC_READ | (ReadOnly ? 0 : FILE_GENERIC_WRITE),
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr)};
    THROW_LAST_ERROR_IF(!file);
}

// OpenVMM attaches every disk as its own virtio-blk device.
std::uint32_t GetVirtioBlkSlot(const VmDiskAttachment& Disk)
{
    return std::get<VmVirtioBlkAddress>(Disk.GuestAddress).Slot;
}

const VmVirtioBlkAddress* GetVirtioBlkPlacement(const std::optional<VmDiskPlacement>& Placement)
{
    if (!Placement)
    {
        return nullptr;
    }

    const auto* address = std::get_if<VmVirtioBlkAddress>(&Placement->Address);
    THROW_HR_IF_MSG(c_notSupported, address == nullptr, "OpenVMM attaches disks only over virtio-blk");
    THROW_HR_IF(E_BOUNDS, address->Slot >= c_maximumDisks);
    return address;
}

} // namespace

void wsl::windows::common::vm::openvmm::ApplyCrashDumpRetention(const std::filesystem::path& DumpPath, std::uint32_t MaxCount, HANDLE UserToken)
{
    static wil::srwlock lock;
    auto guard = lock.lock_exclusive();
    auto runAsUser = wil::impersonate_token(UserToken);
    if (!std::filesystem::exists(DumpPath) || std::filesystem::file_size(DumpPath) == 0)
    {
        return;
    }

    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> dumps;
    for (const auto& entry : std::filesystem::directory_iterator{DumpPath.parent_path()})
    {
        const auto attributes = GetFileAttributesW(entry.path().c_str());
        if (entry.is_regular_file() && entry.path().extension() == c_savedStateExtension &&
            entry.path().filename().wstring().starts_with(c_savedStatePrefix) && attributes != INVALID_FILE_ATTRIBUTES &&
            WI_IsFlagClear(attributes, FILE_ATTRIBUTE_TEMPORARY) && entry.file_size() > 0)
        {
            dumps.emplace_back(entry.last_write_time(), entry.path());
        }
    }

    std::sort(dumps.begin(), dumps.end());
    for (size_t index = 0; index < dumps.size() && dumps.size() - index > MaxCount; ++index)
    {
        LOG_IF_WIN32_BOOL_FALSE(DeleteFileW(dumps[index].second.c_str()));
    }
}

VmDescription wsl::windows::common::vm::openvmm::ValidateCreateRequest(const VmCreateRequest& Request)
{
    THROW_HR_IF(E_INVALIDARG, IsEqualGUID(Request.Identity.VmId, GUID_NULL));
    THROW_HR_IF_MSG(c_notSupported, wsl::shared::Arm64, "OpenVMM direct boot is currently supported only on x64");
    THROW_HR_IF(c_notSupported, Request.Boot.Method == VmBootMethod::Uefi);
    THROW_HR_IF(c_notSupported, Request.Boot.Method != VmBootMethod::Automatic && Request.Boot.Method != VmBootMethod::LinuxDirect);

    VmDescription description;
    description.Identity = Request.Identity;
    description.Backend = BackendKind::OpenVmm;
    description.Processor.Count = Request.Processor.Count;

    // Nested virtualization isn't available: WHP provides no SynIC, which the VMBus devices require.
    THROW_HR_WITH_USER_ERROR_IF(
        c_notSupported,
        wsl::shared::Localization::MessageOpenVmmNestedVirtualizationConflict(),
        Request.Processor.NestedVirtualization != VmFeatureRequest::Disabled);
    description.Processor.NestedVirtualization = false;

    THROW_HR_IF_MSG(
        c_notSupported,
        Request.Processor.PerfmonPmu != VmFeatureRequest::Disabled || Request.Processor.PerfmonLbr != VmFeatureRequest::Disabled,
        "OpenVMM does not support hardware performance counters");

    description.Memory.SizeBytes = (Request.Memory.SizeBytes / c_mib) * c_mib;
    validation::ValidateFeature(Request.Memory.AllowOvercommit, L"memory overcommit");
    validation::ValidateFeature(Request.Memory.DeferredCommit, L"deferred memory commit");
    validation::ValidateFeature(Request.Memory.ColdDiscard, L"cold discard");
    validation::ValidateFeature(Request.Memory.SmallPageBacking, L"small-page memory");
    THROW_HR_IF(
        c_notSupported,
        Request.Memory.FaultClusterSizeShift.has_value() || Request.Memory.DirectMapFaultClusterSizeShift.has_value() ||
            Request.Memory.PageReportingOrder.has_value() || Request.Memory.HostingProcessNameSuffix.has_value());

    THROW_HR_IF(E_INVALIDARG, (Request.Mmio.HighWindowSizeBytes % c_mib) != 0);
    // OpenVMM places the high MMIO gap directly above guest RAM and checks that the whole layout fits the address width
    // the guest reports, so a maximum address width, which positions the window for backends that place it at the top
    // of the address space, doesn't apply.
    THROW_HR_IF(
        E_INVALIDARG,
        Request.Mmio.MaximumGuestAddressBits &&
            ((*Request.Mmio.MaximumGuestAddressBits == 0) || (*Request.Mmio.MaximumGuestAddressBits >= 64)));

    if (Request.CrashCapture && Request.CrashCapture->SavedStateFolder)
    {
        THROW_HR_IF(E_INVALIDARG, Request.CrashCapture->SavedStateFolder->empty());
    }

    description.Boot.Method = VmBootMethod::LinuxDirect;
    description.Boot.KernelCommandLine = Request.Boot.KernelCommandLine;

    std::uint32_t nextVirtioConsolePort = 0;
    for (const auto& console : Request.Consoles)
    {
        if (!std::holds_alternative<VmSerialConsole>(console.Device))
        {
            const auto& virtio = std::get<VmVirtioConsole>(console.Device);
            THROW_HR_IF(c_notSupported, virtio.Port != nextVirtioConsolePort || virtio.GuestName != std::format(L"hvc{}", nextVirtioConsolePort));
            ++nextVirtioConsolePort;
        }
        description.Boot.Consoles.push_back(console);
    }

    std::bitset<c_maximumDisks> allocated;
    for (const auto& disk : Request.BootDisks)
    {
        THROW_HR_IF(E_INVALIDARG, disk.Key.empty() || description.BootDisks.contains(disk.Key));
        description.BootDisks.emplace(disk.Key, VmDiskAttachment{});
        validation::ValidateDiskRequest(disk.Disk);
        if (const auto* placement = GetVirtioBlkPlacement(disk.Disk.Placement))
        {
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), allocated.test(placement->Slot));
            allocated.set(placement->Slot);
        }
    }

    std::uint64_t nextId = 1;
    for (const auto& disk : Request.BootDisks)
    {
        std::uint32_t slot = 0;
        if (disk.Disk.Placement)
        {
            slot = std::get<VmVirtioBlkAddress>(disk.Disk.Placement->Address).Slot;
        }
        else
        {
            while (slot < c_maximumDisks && allocated.test(slot))
            {
                ++slot;
            }
            THROW_HR_IF(WSL_E_TOO_MANY_DISKS_ATTACHED, slot == c_maximumDisks);
            allocated.set(slot);
        }
        description.BootDisks.at(disk.Key) = {
            {description.Identity, nextId++},
            VmVirtioBlkAddress{slot},
            disk.Disk.ReadOnly,
            disk.Disk.UserDisk,
            std::get<VmVirtualDiskSource>(disk.Disk.Source).Path.native(),
            false};
    }

    for (const auto& adapter : Request.NetworkAdapters)
    {
        THROW_HR_IF_MSG(
            E_INVALIDARG,
            adapter.Tag.empty() || description.NetworkAdapters.contains(adapter.Tag),
            "Invalid or duplicate network adapter tag");
        // OpenVMM serves its NIC with a built-in user-mode NAT and has no host network stack to
        // attach an endpoint created on the host to.
        THROW_HR_IF_MSG(
            c_notSupported,
            !std::holds_alternative<VmUserModeNatNetwork>(adapter.Configuration),
            "OpenVMM only supports user-mode NAT networks");

        GUID nicId{};
        THROW_IF_FAILED(CoCreateGuid(&nicId));
        description.NetworkAdapters.emplace(
            adapter.Tag, VmNetworkAttachment{{description.Identity, nextId++}, adapter.Tag, nicId, adapter.Configuration});
    }

    return description;
}

void OpenVmmVirtualMachineBackend::DestroyVm(WslOpenVmmVm* Vm) noexcept
{
    WslOpenVmmDestroyVm(&Vm);
}

OpenVmmVirtualMachineBackend::OpenVmmVirtualMachineBackend() = default;

OpenVmmVirtualMachineBackend::~OpenVmmVirtualMachineBackend() noexcept
{
    const auto startTimeMs = GetTickCount64();
    WSL_LOG("OpenVmmDestroyVmBegin", TraceLoggingValue(m_description.Identity.VmId, "vmId"));
    Terminate();
    // Terminate waits for exit publication, not callback completion. Drain the callback before destroying its context.
    if (m_processExitWait)
    {
        SetThreadpoolWait(m_processExitWait.get(), nullptr, nullptr);
        WaitForThreadpoolWaitCallbacks(m_processExitWait.get(), FALSE);
        m_processExitWait.reset();
    }

    if (m_processLogThread.joinable())
    {
        m_processLogThread.join();
    }

    m_vm.reset();
    m_job.reset();
    for (const auto& [id, socket] : m_hostSockets)
    {
        DeleteOwnedFile(socket.Path, m_processImpersonationToken.get());
    }
    if (m_fileSystemResources.DirectoryCreated)
    {
        RemoveSocketDirectory(m_fileSystemResources.SocketDirectory, m_processImpersonationToken.get());
    }
    if (m_crashDumpStagingDirectory)
    {
        LOG_IF_FAILED(wil::RemoveDirectoryRecursiveNoThrow(m_crashDumpStagingDirectory->c_str()));
    }
    WSL_LOG(
        "OpenVmmDestroyVmEnd",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(GetTickCount64() - startTimeMs, "durationMs"));
}

std::unique_ptr<OpenVmmVirtualMachineBackend> OpenVmmVirtualMachineBackend::Create(const VmCreateRequest& Request)
{
    ExecutionContext context(Context::OpenVmm);
    const auto startTimeMs = GetTickCount64();
    WSL_LOG(
        "OpenVmmCreateVmBegin",
        TraceLoggingValue(Request.Identity.VmId, "vmId"),
        TraceLoggingValue(Request.Processor.Count, "processorCount"),
        TraceLoggingValue(Request.Memory.SizeBytes, "memoryBytes"),
        TraceLoggingValue(Request.BootDisks.size(), "bootDiskCount"),
        TraceLoggingValue(Request.Consoles.size(), "consoleCount"));

    std::unique_ptr<OpenVmmVirtualMachineBackend> backend;
    try
    {
        auto description = wsl::windows::common::vm::openvmm::ValidateCreateRequest(Request);

        // OpenVMM needs the Windows Hypervisor Platform as it is in Windows 11, which 'wsl --install' doesn't enable because
        // OpenVMM is opt-in. Check both here, since OpenVMM's own failures don't reliably identify the cause.
        THROW_HR_WITH_USER_ERROR_IF(
            WSL_E_OPENVMM_REQUIRES_WINDOWS_11,
            wsl::shared::Localization::MessageOpenVmmRequiresWindows11(),
            !wsl::windows::common::helpers::IsWindows11OrAbove());
        THROW_HR_WITH_USER_ERROR_IF(
            WSL_E_HYPERVISOR_PLATFORM_NOT_INSTALLED,
            wsl::shared::Localization::MessageOpenVmmHypervisorPlatformNotInstalled(),
            !wsl::windows::common::wslutil::IsHypervisorPlatformInstalled());

        backend.reset(new OpenVmmVirtualMachineBackend{});
        backend->m_description = std::move(description);
        backend->Initialize(Request);
        WSL_LOG(
            "OpenVmmCreateVmEnd",
            TraceLoggingValue(Request.Identity.VmId, "vmId"),
            TraceLoggingValue(GetTickCount64() - startTimeMs, "durationMs"));
    }
    catch (...)
    {
        const auto result = wil::ResultFromCaughtException();
        WSL_LOG(
            "OpenVmmCreateVmFailed",
            TraceLoggingValue(Request.Identity.VmId, "vmId"),
            TraceLoggingHResult(result, "result"),
            TraceLoggingValue(GetTickCount64() - startTimeMs, "durationMs"));
        throw;
    }

    return backend;
}

void OpenVmmVirtualMachineBackend::Initialize(const VmCreateRequest& Request)
{
    using namespace wsl::windows::common;
    const auto executable = wslutil::GetBasePath() / L"openvmm.exe";

    m_processToken = CreateProcessToken(Request.Identity.UserToken.get());
    THROW_IF_WIN32_BOOL_FALSE(DuplicateTokenEx(
        m_processToken.get(), MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenImpersonation, &m_processImpersonationToken));
    const bool processElevated = security::IsTokenElevated(m_processToken.get());
    const bool elevatedForOwner = processElevated && !security::IsTokenElevated(Request.Identity.UserToken.get());

    auto id = wsl::shared::string::GuidToString<wchar_t>(Request.Identity.VmId, wsl::shared::string::GuidToStringFlags::None);
    std::erase(id, L'-');
    // The service and OpenVMM create and delete sockets in this directory, so it's created in the service's temp
    // directory, which the VM owner can't modify. Otherwise the owner could replace the directory with a junction and
    // redirect those operations. The owner reaches the sockets through the traverse checking bypass that every user has.
    // An exclusive directory creation prevents shortened path IDs from aliasing another VM.
    m_fileSystemResources.SocketDirectory = GetServiceTempPath() / (L"ov-" + id.substr(0, 16));
    m_fileSystemResources.RpcSocketPath = m_fileSystemResources.SocketDirectory / L"m" / L"r";
    m_fileSystemResources.VsockPath = m_fileSystemResources.SocketDirectory / L"v";
    constexpr size_t c_guidStringLength = 38;
    constexpr size_t c_guestSocketSuffixLength = 1 + c_guidStringLength;
    const auto vsockPath = wsl::shared::string::WideToMultiByte(m_fileSystemResources.VsockPath.native());
    SOCKADDR_UN address{};
    THROW_HR_IF_MSG(
        E_INVALIDARG,
        vsockPath.size() + c_guestSocketSuffixLength >= sizeof(address.sun_path),
        "OpenVMM guest socket path exceeds the AF_UNIX limit: %hs",
        vsockPath.c_str());

    // TODO: Explore alternatives to requiring ACLs to protect crash dumps and socket files (for example, passing
    // pre-opened handles/socket pairs to OpenVMM).
    //
    // OpenVMM creates sockets in the directory, as an administrator when it runs elevated and as the owner
    // otherwise. The owner connects to the guest's sockets, which needs read and write access to the socket files.
    const auto tokenUser = wil::get_token_information<TOKEN_USER>(Request.Identity.UserToken.get());
    const auto sid = wslutil::SidToString(tokenUser->User.Sid);
    for (const auto& disk : Request.BootDisks)
    {
        const auto& attachment = m_description.BootDisks.at(disk.Key);
        GUID instanceId{};
        THROW_IF_FAILED(CoCreateGuid(&instanceId));
        m_attachedDisks.emplace(attachment.Id.Value, AttachedDisk{attachment, instanceId});
    }
    m_nextDiskId = Request.BootDisks.size() + 1;
    CreateDirectoryWithSddl(
        m_fileSystemResources.SocketDirectory,
        processElevated ? std::format(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OIIO;GRGW;;;{})", sid.get())
                        : std::format(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;{})", sid.get()));
    m_fileSystemResources.DirectoryCreated = true;

    // The management socket accepts any request for the VM. When OpenVMM runs elevated, only SYSTEM and administrators
    // can reach it, so that an unelevated process can't bypass the service's checks of the requester's token.
    CreateDirectoryWithSddl(
        m_fileSystemResources.RpcSocketPath.parent_path(),
        processElevated ? std::wstring{L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)"}
                        : std::format(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;{})", sid.get()),
        m_processImpersonationToken.get());

    UniqueConfig config;
    THROW_IF_FAILED(WslOpenVmmCreateConfig(config.put()));
    THROW_IF_FAILED(WslOpenVmmConfigSetExitOnGuestPowerEvents(config.get()));
    THROW_IF_FAILED(WslOpenVmmConfigSetKernelPath(config.get(), Request.Boot.KernelPath.c_str()));
    THROW_IF_FAILED(WslOpenVmmConfigSetInitrdPath(config.get(), Request.Boot.InitrdPath.c_str()));
    THROW_IF_FAILED(WslOpenVmmConfigSetKernelCmdLine(config.get(), m_description.Boot.KernelCommandLine.c_str()));
    THROW_IF_FAILED(WslOpenVmmConfigSetMemoryMb(config.get(), m_description.Memory.SizeBytes / (1024 * 1024)));
    THROW_IF_FAILED(WslOpenVmmConfigSetHighMmioGapMb(config.get(), Request.Mmio.HighWindowSizeBytes / (1024 * 1024)));
    THROW_IF_FAILED(WslOpenVmmConfigSetProcessorCount(config.get(), Request.Processor.Count));
    THROW_IF_FAILED(WslOpenVmmConfigSetNestedVirt(config.get(), m_description.Processor.NestedVirtualization));
    THROW_IF_FAILED(WslOpenVmmConfigSetHvSocketPath(config.get(), m_fileSystemResources.VsockPath.c_str()));
    if (Request.CrashCapture && Request.CrashCapture->SavedStateFolder)
    {
        m_crashDumpPath = PrepareCrashDumpPath(Request.CrashCapture.value(), Request.Identity);
        m_maxSavedStateCount = Request.CrashCapture->MaxSavedStateCount;
        // OpenVMM writes saved state itself, so when it runs elevated for an unelevated owner, it writes to a staging
        // directory, and the saved state is copied to the owner's folder as the owner when the VM exits.
        auto writePath = m_crashDumpPath.value();
        if (elevatedForOwner)
        {
            m_crashDumpStagingDirectory = CreateCrashDumpStagingDirectory();
            writePath = m_crashDumpStagingDirectory.value() / m_crashDumpPath->filename();
        }

        THROW_IF_FAILED(WslOpenVmmConfigSetCrashDumpPath(config.get(), writePath.c_str()));
    }
    for (const auto& [tag, attachment] : m_description.NetworkAdapters)
    {
        const auto nicId =
            wsl::shared::string::GuidToString<wchar_t>(attachment.GuestInstanceId.value(), wsl::shared::string::GuidToStringFlags::None);
        const auto& configuration = std::get<VmUserModeNatNetwork>(attachment.EffectiveConfiguration);
        const auto macAddress = wsl::shared::string::FormatMacAddress(configuration.ClientMacAddress(), L'-');
        THROW_IF_FAILED(WslOpenVmmConfigSetConsommeNic(
            config.get(),
            nicId.c_str(),
            macAddress.c_str(),
            L"",
            configuration.InternalDns,
            configuration.ClientIp.c_str(),
            configuration.GatewayIp.c_str(),
            configuration.NetMask.c_str(),
            configuration.ClientIpv6.c_str(),
            configuration.AllowHostLocalAccess));
        m_networkAdapters.emplace(attachment.Id.Value, NetworkAdapter{attachment, {nicId}});
    }
    m_nextDeviceId = Request.BootDisks.size() + Request.NetworkAdapters.size() + 1;
    for (const auto& console : Request.Consoles)
    {
        if (const auto* serial = std::get_if<VmSerialConsole>(&console.Device))
        {
            THROW_IF_FAILED(WslOpenVmmConfigAddSerialPort(config.get(), serial->Port, serial->NamedPipe.c_str()));
        }
        else
        {
            const auto& virtio = std::get<VmVirtioConsole>(console.Device);
            // The debug shell pipe has no host-side server, so OpenVMM listens on it (as the HCS VM does).
            // The other consoles are served by the host before the VM is created.
            if (console.Role == VmConsoleRole::DebugShell)
            {
                THROW_IF_FAILED(WslOpenVmmConfigAddVirtioConsoleListener(config.get(), virtio.NamedPipe.c_str()));
            }
            else
            {
                THROW_IF_FAILED(WslOpenVmmConfigAddVirtioConsolePath(config.get(), virtio.NamedPipe.c_str()));
            }
        }
    }

    m_job = helpers::CreateKillOnCloseJob();
    m_terminationHandle = Request.TerminationHandle;
    if (m_terminationHandle)
    {
        wil::unique_handle terminationJob;
        THROW_IF_WIN32_BOOL_FALSE(
            DuplicateHandle(GetCurrentProcess(), m_job.get(), GetCurrentProcess(), &terminationJob, JOB_OBJECT_TERMINATE, FALSE, 0));
        THROW_HR_IF(E_ABORT, !m_terminationHandle.Attach(std::make_shared<OpenVmmTerminationTarget>(std::move(terminationJob))));
    }
    const auto commandLine =
        std::format(L"\"{}\" --rpc \"path={},transport=grpc\"", executable.native(), m_fileSystemResources.RpcSocketPath.native());

    // Allow the in-process virtio-fs server to create NT symlinks.
    //
    // N.B. This has no effect for standard users, however symlink creation will
    //      succeed even without this privilege if developer mode is enabled.
    wsl::windows::common::security::EnableTokenPrivilege(m_processToken.get(), SE_CREATE_SYMBOLIC_LINK_NAME);

    helpers::unique_environment_block environment{nullptr};
    THROW_LAST_ERROR_IF(!CreateEnvironmentBlock(&environment, m_processToken.get(), false));

    SubProcess process{executable.c_str(), commandLine.c_str()};
    process.SetFlags(CREATE_NO_WINDOW);
    process.SetToken(m_processToken.get());
    process.SetEnvironment(environment.get());
    process.SetJobObject(m_job.get());
    SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
    auto input = wsl::windows::common::filesystem::OpenNulDevice(GENERIC_READ);
    helpers::SetHandleInheritable(input.get());
    wil::unique_hfile output{CreateFileW(
        L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    THROW_LAST_ERROR_IF(!output);
    auto [logPipeRead, logPipeWrite] = wslutil::OpenAnonymousPipe(0, true, false);
    THROW_IF_WIN32_BOOL_FALSE(SetHandleInformation(logPipeWrite.get(), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT));
    process.SetStdHandles(input.get(), output.get(), logPipeWrite.get());
    m_process = process.Start();
    if (m_terminationHandle.IsTerminated())
    {
        THROW_HR(E_ABORT);
    }
    logPipeWrite.reset();
    m_processLogThread = std::thread(&OpenVmmVirtualMachineBackend::ReadProcessLog, this, std::move(logPipeRead));
    m_processExitWait.reset(CreateThreadpoolWait(&OpenVmmVirtualMachineBackend::OnProcessSignaled, this, nullptr));
    THROW_LAST_ERROR_IF(!m_processExitWait);
    SetThreadpoolWait(m_processExitWait.get(), m_process.get(), nullptr);
    WSL_LOG(
        "OpenVmmProcessStarted",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(GetProcessId(m_process.get()), "processId"),
        TraceLoggingValue(m_fileSystemResources.SocketDirectory.c_str(), "socketDirectory"));
    const auto startTimeMs = GetTickCount64();
    const auto createResult = RunAsToken(m_processImpersonationToken.get(), [&] {
        return WslOpenVmmCreateVm(config.addressof(), m_fileSystemResources.RpcSocketPath.c_str(), c_rpcTimeoutMs, m_vm.put());
    });
    WSL_LOG(
        "OpenVmmCreateVmRpc",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingHResult(createResult, "result"),
        TraceLoggingValue(GetTickCount64() - startTimeMs, "durationMs"));
    const auto result = WaitForSingleObject(m_process.get(), 0);
    THROW_LAST_ERROR_IF(result == WAIT_FAILED);
    if (result == WAIT_OBJECT_0)
    {
        DWORD exitCode = 0;
        LOG_IF_WIN32_BOOL_FALSE(GetExitCodeProcess(m_process.get(), &exitCode));
        WSL_LOG(
            "OpenVmmProcessExitedDuringCreate",
            TraceLoggingValue(m_description.Identity.VmId, "vmId"),
            TraceLoggingHexUInt32(exitCode, "exitCode"));
        THROW_HR_WITH_USER_ERROR(WSL_E_VM_CRASHED, wsl::shared::Localization::MessageWSL2Crashed());
    }

    // The platform can still report no hypervisor, for instance when virtualization is turned off in firmware.
    THROW_HR_WITH_USER_ERROR_IF(
        createResult, wsl::shared::Localization::MessageOpenVmmHypervisorNotPresent(), createResult == HRESULT_FROM_WIN32(ERROR_HV_NOT_PRESENT));
    THROW_IF_FAILED_MSG(createResult, "Failed to create OpenVMM VM");
    for (const auto& disk : Request.BootDisks)
    {
        auto lock = m_lock.lock_exclusive();
        const auto& attachment = m_attachedDisks.at(m_description.BootDisks.at(disk.Key).Id.Value);
        const auto token = disk.Disk.UserToken ? disk.Disk.UserToken->get() : m_description.Identity.UserToken.get();
        THROW_IF_FAILED(AttachVirtioBlkLocked(attachment.Backend, GetVirtioBlkSlot(attachment), attachment.Path, attachment.ReadOnly, token));
    }
    {
        auto lock = m_lock.lock_exclusive();
        THROW_HR_WITH_USER_ERROR_IF(WSL_E_VM_CRASHED, wsl::shared::Localization::MessageWSL2Crashed(), m_state == VmState::Stopped);
        m_state = VmState::Created;
    }
}

void OpenVmmVirtualMachineBackend::ReadProcessLog(wil::unique_hfile Pipe) noexcept
try
{
    wsl::windows::common::io::MultiHandleWait io;
    io.AddHandle(std::make_unique<wsl::windows::common::io::LineBasedReadHandle>(
        std::move(Pipe),
        [this](const gsl::span<char>& Line) {
            const std::string entry{Line.begin(), Line.end()};
            WSL_LOG(
                "OpenVmmLog", TraceLoggingGuid(m_description.Identity.VmId, "VmId"), TraceLoggingValue(entry.c_str(), "Content"));
        },
        false));
    io.AddHandle(
        std::make_unique<wsl::windows::common::io::EventHandle>(m_process.get(), []() {}),
        wsl::windows::common::io::MultiHandleWait::Flags::CancelOnCompleted);
    io.Run(std::nullopt);
}
CATCH_LOG()

void CALLBACK OpenVmmVirtualMachineBackend::OnProcessSignaled(PTP_CALLBACK_INSTANCE, void* Context, PTP_WAIT, TP_WAIT_RESULT) noexcept
try
{
    const auto backend = static_cast<OpenVmmVirtualMachineBackend*>(Context);
    DWORD exitCode = 0;
    const bool gotExitCode = GetExitCodeProcess(backend->m_process.get(), &exitCode);
    LOG_LAST_ERROR_IF(!gotExitCode);
    backend->OnProcessExit(gotExitCode ? std::optional<DWORD>{exitCode} : std::nullopt);
}
CATCH_LOG()

void OpenVmmVirtualMachineBackend::OnProcessExit(std::optional<DWORD> ExitCode) noexcept
{
    WSL_LOG(
        "OpenVmmProcessExited",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(ExitCode.value_or(STILL_ACTIVE), "exitCode"));
    if (m_crashDumpPath)
    {
        LOG_IF_FAILED(wil::ResultFromException([&] {
            if (m_crashDumpStagingDirectory)
            {
                CopyStagedCrashDump(
                    m_crashDumpStagingDirectory.value() / m_crashDumpPath->filename(),
                    *m_crashDumpPath,
                    m_description.Identity.UserToken.get());
            }

            wsl::windows::common::vm::openvmm::ApplyCrashDumpRetention(
                *m_crashDumpPath, m_maxSavedStateCount, m_description.Identity.UserToken.get());
        }));
    }
    {
        auto lock = m_lock.lock_exclusive();
        m_state = VmState::Stopped;
        m_terminationInformation.Reason = !ExitCode                    ? VmTerminationReason::Unknown
                                          : *ExitCode == ERROR_SUCCESS ? VmTerminationReason::Shutdown
                                                                       : VmTerminationReason::Crashed;
        m_terminationInformation.Details = ExitCode ? std::format(L"OpenVMM process exited with code {}", *ExitCode)
                                                    : L"Failed to query OpenVMM process exit code";
    }
    if (ExitCode && *ExitCode != ERROR_SUCCESS)
    {
        m_crashEvent.SetEvent();
    }
    m_exitEvent.SetEvent();
    NotifyTerminated(m_description.Identity);
}

VmPlatformCapabilities OpenVmmVirtualMachineBackend::QueryCapabilities()
{
    VmPlatformCapabilities capabilities;
    capabilities.Backend = BackendKind::OpenVmm;
    capabilities.DiskTransport = VmDiskTransport::VirtioBlk;
    for (const auto feature :
         {VmFeature::SerialConsole,
          VmFeature::VirtioConsole,
          VmFeature::SavedStateOnCrash,
          VmFeature::SavedStateWrittenOnCrash,
          VmFeature::VirtioFsFileBacked,
          VmFeature::UserModeNatNetwork,
          VmFeature::TcpPortBinding,
          VmFeature::UdpPortBinding,
          VmFeature::Ipv6PortBinding,
          VmFeature::ScopedIpv6PortBinding})
    {
        capabilities.Features.set(static_cast<size_t>(feature));
    }
    return capabilities;
}

VmPlatformCapabilities OpenVmmVirtualMachineBackend::GetCapabilities() const
{
    return QueryCapabilities();
}

VmDescription OpenVmmVirtualMachineBackend::GetDescription() const
{
    return m_description;
}

VmState OpenVmmVirtualMachineBackend::GetState() const
{
    auto lock = m_lock.lock_shared();
    return m_state;
}

VmTerminationInformation OpenVmmVirtualMachineBackend::GetTerminationReason() const
{
    ExecutionContext context(Context::OpenVmm);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_exitEvent.is_signaled());
    auto lock = m_lock.lock_shared();
    return m_terminationInformation;
}

wil::shared_event OpenVmmVirtualMachineBackend::GetTerminationEvent() const
{
    return m_exitEvent;
}

wil::shared_event OpenVmmVirtualMachineBackend::GetCrashEvent() const
{
    return m_crashEvent;
}

std::optional<std::filesystem::path> OpenVmmVirtualMachineBackend::GetCrashLogPath() const
{
    return std::nullopt;
}

void OpenVmmVirtualMachineBackend::Start()
{
    ExecutionContext context(Context::OpenVmm);
    const auto startTimeMs = GetTickCount64();
    WSL_LOG("OpenVmmStartVmBegin", TraceLoggingValue(m_description.Identity.VmId, "vmId"));
    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm || m_state == VmState::Stopped);
    const auto result = WslOpenVmmVmResume(m_vm.get());
    WSL_LOG(
        "OpenVmmStartVmEnd",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingHResult(result, "result"),
        TraceLoggingValue(GetTickCount64() - startTimeMs, "durationMs"));
    THROW_IF_FAILED(result);
    m_state = VmState::Running;
}

void OpenVmmVirtualMachineBackend::Terminate() noexcept
{
    // Termination callbacks may re-enter this method.
    if (m_exitEvent.is_signaled())
    {
        return;
    }

    const auto startTimeMs = GetTickCount64();
    WSL_LOG("OpenVmmTerminateVmBegin", TraceLoggingValue(m_description.Identity.VmId, "vmId"));
    {
        auto terminationLock = m_terminationLock.lock_exclusive();
        UniqueVm vm;
        {
            auto lock = m_lock.lock_exclusive();
            vm = std::move(m_vm);
        }

        DWORD waitResult = WAIT_FAILED;
        if (vm && m_process)
        {
            waitResult = WaitForSingleObject(m_process.get(), 0);
            LOG_LAST_ERROR_IF(waitResult == WAIT_FAILED);
            if (waitResult == WAIT_TIMEOUT)
            {
                LOG_IF_FAILED(WslOpenVmmVmTeardown(vm.get()));
                LOG_IF_FAILED(WslOpenVmmVmQuit(vm.get()));
                waitResult = WaitForSingleObject(m_process.get(), c_rpcTimeoutMs);
                LOG_LAST_ERROR_IF(waitResult == WAIT_FAILED);
                LOG_HR_IF(HRESULT_FROM_WIN32(WAIT_TIMEOUT), waitResult == WAIT_TIMEOUT);
            }
        }

        // Explicitly terminate the job before closing it in case a termination target holds a duplicate handle.
        if (m_job && waitResult != WAIT_OBJECT_0)
        {
            LOG_IF_WIN32_BOOL_FALSE(TerminateJobObject(m_job.get(), 1));
        }

        m_terminationHandle.Detach();
        // The kill-on-close job handles partial initialization and failed or timed-out graceful shutdown.
        m_job.reset();
        if (m_processExitWait)
        {
            // The process handle signals before the observer records exit information. The observer signals this
            // event before invoking the callback, so a reentrant Terminate returns without taking m_terminationLock.
            LOG_LAST_ERROR_IF(WaitForSingleObject(m_exitEvent.get(), INFINITE) == WAIT_FAILED);
        }
        else if (m_process && waitResult != WAIT_OBJECT_0)
        {
            // Initialization can fail before the observer is registered; still wait for the process to exit.
            LOG_LAST_ERROR_IF(WaitForSingleObject(m_process.get(), INFINITE) == WAIT_FAILED);
        }
        vm.reset();
    }

    WSL_LOG(
        "OpenVmmTerminateVmEnd",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(GetTickCount64() - startTimeMs, "durationMs"));
}

VmGuestListener OpenVmmVirtualMachineBackend::CreateGuestListener(GuestServicePort Port)
{
    ExecutionContext context(Context::OpenVmm);
    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm || m_state == VmState::Stopped);
    WSL_LOG(
        "OpenVmmCreateGuestListenerBegin",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Port.Value, "port"));

    const auto path = GetVsockListenerPath(m_fileSystemResources.VsockPath, Port);
    auto listener = RunAsToken(m_processImpersonationToken.get(), [&] {
        VmGuestListener result;
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES);

        result.Socket.reset(::socket(AF_UNIX, SOCK_STREAM, 0));
        THROW_WIN32_IF(static_cast<DWORD>(WSAGetLastError()), !result.Socket);

        const auto address = wsl::windows::common::vsock::GetUnixSocketAddress(path);

        THROW_WIN32_IF(
            static_cast<DWORD>(WSAGetLastError()),
            bind(result.Socket.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR);
        auto bindCleanup = wil::scope_exit([&] {
            result.Socket.reset();
            DeleteOwnedFile(path, m_processImpersonationToken.get());
        });
        result.SocketFile.reset(CreateFileW(
            path.c_str(),
            DELETE | GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OPEN_REPARSE_POINT,
            nullptr));
        THROW_LAST_ERROR_IF(!result.SocketFile);
        bindCleanup.release();
        THROW_WIN32_IF(static_cast<DWORD>(WSAGetLastError()), listen(result.Socket.get(), SOMAXCONN) == SOCKET_ERROR);
        return result;
    });

    WSL_LOG(
        "OpenVmmCreateGuestListenerEnd",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Port.Value, "port"));
    return listener;
}

wil::unique_socket OpenVmmVirtualMachineBackend::ConnectGuest(GuestServicePort Port, _In_opt_ HANDLE ExitHandle)
{
    ExecutionContext context(Context::OpenVmm);
    const auto startTimeMs = GetTickCount64();
    WSL_LOG(
        "OpenVmmConnectGuestBegin", TraceLoggingValue(m_description.Identity.VmId, "vmId"), TraceLoggingValue(Port.Value, "port"));
    {
        auto lock = m_lock.lock_shared();
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm);
        THROW_HR_IF(E_ABORT, m_exitEvent.is_signaled());
        THROW_HR_IF(E_ABORT, ExitHandle && WaitForSingleObject(ExitHandle, 0) == WAIT_OBJECT_0);
    }

    const auto cancellationEvent = ExitHandle ? ExitHandle : m_exitEvent.get();
    auto socket =
        RunAsToken(m_processImpersonationToken.get(), [&] { return GetGuestConnector().Connect(Port.Value, cancellationEvent); });

    WSL_LOG(
        "OpenVmmConnectGuestEnd",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Port.Value, "port"),
        TraceLoggingValue(GetTickCount64() - startTimeMs, "durationMs"));
    return socket;
}

std::optional<VmHostSocket> OpenVmmVirtualMachineBackend::CreateHostSocket(GuestServicePort Port)
{
    ExecutionContext context(Context::OpenVmm);
    WSL_LOG(
        "OpenVmmCreateHostSocketBegin",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Port.Value, "port"));

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm);
    THROW_HR_IF(E_BOUNDS, m_nextHostSocketId == UINT64_MAX);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), std::ranges::any_of(m_hostSockets, [&](const auto& entry) {
                    return entry.second.Port.Value == Port.Value;
                }));

    VmHostSocket socket{
        {m_description.Identity, m_nextHostSocketId}, Port, m_fileSystemResources.SocketDirectory / std::format(L"h{:08x}", Port.Value)};

    // OpenVMM creates the socket file when it binds the listener, and fails if the file already exists.
    DeleteOwnedFile(socket.Path, m_processImpersonationToken.get());
    auto deleteFile = wil::scope_exit([&] { DeleteOwnedFile(socket.Path, m_processImpersonationToken.get()); });
    const auto result = WslOpenVmmVmAddHvSocketListener(m_vm.get(), socket.Path.c_str(), Port.Value);
    WSL_LOG(
        "OpenVmmCreateHostSocketEnd",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(socket.Id.Value, "socketId"),
        TraceLoggingValue(Port.Value, "port"),
        TraceLoggingHResult(result, "result"));
    THROW_IF_FAILED(result);

    m_hostSockets.emplace(socket.Id.Value, socket);
    ++m_nextHostSocketId;
    deleteFile.release();
    return socket;
}

void OpenVmmVirtualMachineBackend::CloseHostSocket(VmHostSocketId Socket)
{
    ExecutionContext context(Context::OpenVmm);
    WSL_LOG(
        "OpenVmmCloseHostSocketBegin",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Socket.Value, "socketId"));
    ValidateResourceId(Socket, m_description.Identity);
    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm);
    const auto socket = m_hostSockets.find(Socket.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), socket == m_hostSockets.end());

    const auto result = WslOpenVmmVmRemoveHvSocketListener(m_vm.get(), socket->second.Port.Value);
    WSL_LOG(
        "OpenVmmCloseHostSocketEnd",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Socket.Value, "socketId"),
        TraceLoggingValue(socket->second.Port.Value, "port"),
        TraceLoggingHResult(result, "result"));
    THROW_IF_FAILED(result);
    DeleteOwnedFile(socket->second.Path, m_processImpersonationToken.get());
    m_hostSockets.erase(socket);
}

VmDiskAttachment OpenVmmVirtualMachineBackend::AttachDisk(const VmDiskRequest& Request)
{
    ExecutionContext context(Context::OpenVmm);
    const auto& path = validation::ValidateDiskSource(Request);
    THROW_HR_IF_MSG(
        c_notSupported,
        std::holds_alternative<VmPhysicalDiskSource>(Request.Source),
        "OpenVMM physical-disk support is not available");

    // As with HCS, which grants the VM access as the requester, the disk is opened with the requester's rights.
    const auto token = Request.UserToken ? Request.UserToken->get() : m_description.Identity.UserToken.get();
    THROW_HR_IF_MSG(E_UNEXPECTED, !token, "UserToken not set for the disk request");

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm);

    // WSL attaches a distribution's VHD every time an instance is created and only detaches it when the
    // disk is ejected, so the same path can be attached while a previous attachment is still present. HCS
    // tolerates this because it shares the underlying virtual disk object between attachments, but each
    // OpenVMM attachment opens the image for raw access and a second open fails with a sharing violation.
    // Reuse the existing attachment so the guest keeps a single block device for the disk, once the
    // requester is shown to have access to it.
    auto existing = m_attachedDisks.end();
    for (auto disk = m_attachedDisks.begin(); disk != m_attachedDisks.end(); ++disk)
    {
        if (!wsl::windows::common::string::IsPathComponentEqual(disk->second.Path, path))
        {
            continue;
        }

        THROW_HR_WITH_USER_ERROR_IF(
            WSL_E_DISK_ALREADY_ATTACHED,
            wsl::shared::Localization::MessageDiskAlreadyAttached(path.c_str()),
            Request.UserDisk && !disk->second.UserDisk);
        THROW_HR_IF(WSL_E_USER_VHD_ALREADY_ATTACHED, disk->second.UserDisk);
        if (disk->second.ReadOnly == Request.ReadOnly)
        {
            existing = disk;
        }
    }
    if (!Request.Placement && existing != m_attachedDisks.end())
    {
        CheckAttachedDiskAccess(path, Request.ReadOnly, token);
        WSL_LOG(
            "OpenVmmAttachDiskReused",
            TraceLoggingValue(m_description.Identity.VmId, "vmId"),
            TraceLoggingValue(existing->second.Id.Value, "diskId"),
            TraceLoggingValue(GetVirtioBlkSlot(existing->second), "slot"));
        return existing->second;
    }

    const auto slotInUse = [this](std::uint32_t Slot) {
        for (const auto& entry : m_attachedDisks)
        {
            if (GetVirtioBlkSlot(entry.second) == Slot)
            {
                return true;
            }
        }
        return false;
    };

    std::uint32_t slot = 0;
    if (const auto* address = GetVirtioBlkPlacement(Request.Placement))
    {
        slot = address->Slot;
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), slotInUse(slot));
    }
    else
    {
        while (slot < c_maximumDisks && slotInUse(slot))
        {
            ++slot;
        }
        THROW_HR_IF(WSL_E_TOO_MANY_DISKS_ATTACHED, slot == c_maximumDisks);
    }

    THROW_HR_IF(E_BOUNDS, m_nextDiskId == UINT64_MAX);
    const VmDiskAttachment attachment{
        {m_description.Identity, m_nextDiskId}, VmVirtioBlkAddress{slot}, Request.ReadOnly, Request.UserDisk, path, false};

    GUID instanceId{};
    THROW_IF_FAILED(CoCreateGuid(&instanceId));
    const auto [disk, inserted] = m_attachedDisks.emplace(attachment.Id.Value, AttachedDisk{attachment, instanceId});
    WI_ASSERT(inserted);
    auto rollback = wil::scope_exit([&] { m_attachedDisks.erase(disk); });
    const auto result = AttachVirtioBlkLocked(instanceId, slot, path, Request.ReadOnly, token);
    WSL_LOG(
        "OpenVmmAttachDiskEnd",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(attachment.Id.Value, "diskId"),
        TraceLoggingValue(slot, "slot"),
        TraceLoggingValue(Request.ReadOnly, "readOnly"),
        TraceLoggingHResult(result, "result"));
    THROW_IF_FAILED(result);
    rollback.release();
    ++m_nextDiskId;
    return attachment;
}

std::vector<VmDiskAttachment> OpenVmmVirtualMachineBackend::GetAttachedDisks() const
{
    auto lock = m_lock.lock_shared();
    std::vector<VmDiskAttachment> disks;
    disks.reserve(m_attachedDisks.size());
    for (const auto& entry : m_attachedDisks)
    {
        disks.push_back(entry.second);
    }
    return disks;
}

void OpenVmmVirtualMachineBackend::DetachDisk(VmDiskId Disk)
{
    ExecutionContext context(Context::OpenVmm);
    WSL_LOG(
        "OpenVmmDetachDiskBegin", TraceLoggingValue(m_description.Identity.VmId, "vmId"), TraceLoggingValue(Disk.Value, "diskId"));
    ValidateResourceId(Disk, m_description.Identity);
    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm);
    const auto disk = m_attachedDisks.find(Disk.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), disk == m_attachedDisks.end());
    const auto instanceId = wsl::shared::string::GuidToString<wchar_t>(disk->second.Backend, wsl::shared::string::GuidToStringFlags::None);
    THROW_IF_FAILED(WslOpenVmmVmDetachVpciDevice(m_vm.get(), instanceId.c_str()));
    WSL_LOG(
        "OpenVmmDetachDiskEnd",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Disk.Value, "diskId"),
        TraceLoggingValue(GetVirtioBlkSlot(disk->second), "slot"));
    m_attachedDisks.erase(disk);
}

VmPersistentMemoryDevice OpenVmmVirtualMachineBackend::AddPersistentMemory(const VmPersistentMemoryRequest& Request)
{
    ExecutionContext context(Context::OpenVmm);
    // OpenVMM opens persistent memory by path, so check that the VM owner can open the file, as HCS does by opening it
    // in a device host running as the VM owner.
    const auto token = m_description.Identity.UserToken.get();
    THROW_HR_IF_MSG(E_UNEXPECTED, !token, "UserToken not set for the VM");
    // OpenVMM reopens the file after this check. When it runs elevated for an unelevated owner, the owner could replace
    // the file in between so that OpenVMM maps a file that only an administrator can access.
    // TODO: Pass the checked file handle to OpenVMM once it accepts one for persistent memory.
    THROW_HR_IF_MSG(
        c_notSupported,
        wsl::windows::common::security::IsTokenElevated(m_processToken.get()) && !wsl::windows::common::security::IsTokenElevated(token),
        "OpenVMM can't add persistent memory while it runs elevated for an unelevated VM owner");
    CheckFileOpenAccess(Request.Path, Request.ReadOnly, token);

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm || m_state == VmState::Stopped);
    THROW_HR_IF(E_BOUNDS, m_nextDeviceId == UINT64_MAX);
    THROW_HR_IF(E_BOUNDS, m_nextPersistentMemoryIndex == UINT32_MAX);
    VmPersistentMemoryDevice device{};
    THROW_IF_FAILED(CoCreateGuid(&device.GuestInstanceId));
    device.Id = {m_description.Identity, m_nextDeviceId};
    device.Index = m_nextPersistentMemoryIndex;
    device.EffectiveHostPath = Request.Path;
    device.ReadOnly = Request.ReadOnly;

    const auto instanceId =
        wsl::shared::string::GuidToString<wchar_t>(device.GuestInstanceId, wsl::shared::string::GuidToStringFlags::None);
    const auto result = WslOpenVmmVmAddPmem(m_vm.get(), instanceId.c_str(), Request.Path.c_str(), Request.ReadOnly);
    WSL_LOG(
        "OpenVmmAddPersistentMemory",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(device.Id.Value, "deviceId"),
        TraceLoggingValue(device.Index, "index"),
        TraceLoggingValue(Request.ReadOnly, "readOnly"),
        TraceLoggingHResult(result, "result"));
    THROW_IF_FAILED(result);

    const auto [entry, inserted] = m_persistentMemoryDevices.emplace(device.Id.Value, device);
    WI_ASSERT(inserted);
    ++m_nextDeviceId;
    ++m_nextPersistentMemoryIndex;

    return device;
}

VmGpuAttachment OpenVmmVirtualMachineBackend::AddGpu(const VmGpuRequest&)
{
    ExecutionContext context(Context::OpenVmm);
    THROW_HR_MSG(c_notSupported, "OpenVMM does not support GPU assignment");
}

VmFileSystemDevice OpenVmmVirtualMachineBackend::CreateFileSystemDevice(const VmFileSystemDeviceRequest& Request)
{
    ExecutionContext context(Context::OpenVmm);
    const auto* transport = std::get_if<VmVirtioFsDevice>(&Request.Transport);
    WSL_LOG(
        "OpenVmmCreateFileSystemDeviceBegin",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(transport ? transport->Tag.c_str() : L"", "tag"));
    THROW_HR_IF(c_notSupported, !transport);
    THROW_HR_IF_MSG(
        c_notSupported,
        transport->Layout != VmVirtioFsLayout::SingleShare,
        "OpenVMM currently supports only single-share virtio-fs devices");
    // A single-share device is created from the share that it serves, so device options would never reach the guest.
    THROW_HR_IF_MSG(
        E_INVALIDARG,
        !transport->Options.MountOptions.empty() || !!transport->Options.UserToken,
        "A single-share virtio-fs device takes its options from the share that it serves");
    const auto userToken = Request.UserToken.value_or(m_description.Identity.UserToken);
    THROW_HR_IF_MSG(E_UNEXPECTED, !userToken, "UserToken not set for the file system device request");
    ValidateFileSystemToken(userToken.get(), m_processToken.get());

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm);
    THROW_HR_IF(E_BOUNDS, m_nextDeviceId == UINT64_MAX);
    for (const auto& entry : m_fileSystemDevices)
    {
        THROW_HR_IF(
            HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS),
            wsl::shared::string::IsEqual(std::get<VmVirtioFsDevice>(entry.second.Transport).Tag, transport->Tag, false));
    }

    VmFileSystemDevice device{
        {m_description.Identity, m_nextDeviceId},
        VmFileSystemDeviceState::Prepared,
        {},
        Request.Transport,
        wsl::windows::common::security::IsTokenElevated(userToken.get())};
    const auto inserted = m_fileSystemDevices.emplace(device.Id.Value, FileSystemDevice{device, {{}, userToken}}).second;
    WI_ASSERT(inserted);
    ++m_nextDeviceId;
    WSL_LOG(
        "OpenVmmCreateFileSystemDeviceEnd",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(device.Id.Value, "deviceId"),
        TraceLoggingValue(transport->Tag.c_str(), "tag"));
    return device;
}

std::optional<VmFileSystemDevice> OpenVmmVirtualMachineBackend::GetFileSystemDevice(const VmFileSystemDevicePredicate& Predicate) const
{
    auto lock = m_lock.lock_shared();
    for (const auto& entry : m_fileSystemDevices)
    {
        if (Predicate(entry.second))
        {
            return entry.second;
        }
    }
    return {};
}

VmFileSystemDevice OpenVmmVirtualMachineBackend::GetFileSystemDeviceStatus(VmDeviceId Device)
{
    ExecutionContext context(Context::OpenVmm);
    validation::ValidateResourceId(Device, m_description.Identity);
    auto lock = m_lock.lock_shared();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm);
    const auto device = m_fileSystemDevices.find(Device.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), device == m_fileSystemDevices.end());
    return device->second;
}

VmFileSystemShare OpenVmmVirtualMachineBackend::AddFileSystemShare(VmDeviceId Device, const VmFileSystemShareRequest& Request)
{
    ExecutionContext context(Context::OpenVmm);
    WSL_LOG(
        "OpenVmmAddFileSystemShareBegin",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"),
        TraceLoggingValue(Request.ReadOnly, "readOnly"));
    ValidateResourceId(Device, m_description.Identity);
    THROW_HR_IF_MSG(
        E_INVALIDARG, !Request.Name.empty(), "A single-share OpenVMM virtio-fs device does not accept a child share name");
    const auto* options = std::get_if<VmVirtioFsShareOptions>(&Request.Options);
    THROW_HR_IF_MSG(c_notSupported, !options, "OpenVMM supports only virtio-fs share options");
    wil::shared_handle userToken = options->UserToken ? options->UserToken : Request.UserToken.value_or(wil::shared_handle{});
    if (!userToken)
    {
        auto lock = m_lock.lock_shared();
        const auto device = m_fileSystemDevices.find(Device.Value);
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), device == m_fileSystemDevices.end());
        userToken = device->second.Backend.UserToken;
    }

    THROW_HR_IF_MSG(E_UNEXPECTED, !userToken, "UserToken not set for the file system share");
    ValidateFileSystemToken(userToken.get(), m_processToken.get());
    std::filesystem::path hostPath;
    {
        const auto runAsUser = wil::impersonate_token(userToken.get());
        hostPath = wsl::windows::common::filesystem::GetCanonicalPath(Request.HostPath);
        const auto attributes = GetFileAttributesW(hostPath.c_str());
        THROW_LAST_ERROR_IF(attributes == INVALID_FILE_ATTRIBUTES);
        THROW_HR_IF_MSG(
            E_INVALIDARG, WI_IsFlagClear(attributes, FILE_ATTRIBUTE_DIRECTORY), "The virtio-fs host path must be a directory");
    }

    // Enable the symlink privilege for OpenVMM, as for the VM process, on a copy so the caller's token is unchanged.
    //
    // N.B. This has no effect for unelevated users, however symlink creation will
    //      succeed even without this privilege if developer mode is enabled.
    wil::unique_handle shareToken;
    THROW_IF_WIN32_BOOL_FALSE(DuplicateTokenEx(userToken.get(), MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenImpersonation, &shareToken));
    wsl::windows::common::security::EnableTokenPrivilege(shareToken.get(), SE_CREATE_SYMBOLIC_LINK_NAME);

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm);
    const auto device = m_fileSystemDevices.find(Device.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), device == m_fileSystemDevices.end());
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), device->second.Backend.Share.has_value());
    THROW_HR_IF(E_BOUNDS, m_nextShareId == UINT64_MAX);

    VmFileSystemShare share{
        {m_description.Identity, m_nextShareId},
        Device,
        VmVirtioFsShareAddress{std::get<VmVirtioFsDevice>(device->second.Transport).Tag, {}},
        hostPath,
        Request.ReadOnly,
        options->MountOptions,
        wsl::windows::common::security::IsTokenElevated(userToken.get())};
    AddFileSystemShareLocked(share, wil::shared_handle{shareToken.release()});
    ++m_nextShareId;
    return share;
}

_Requires_lock_held_(m_lock)
HRESULT OpenVmmVirtualMachineBackend::AttachVirtioBlkLocked(
    const GUID& InstanceId, std::uint32_t Slot, const std::filesystem::path& Path, bool ReadOnly, HANDLE Token)
try
{
    const auto disk = OpenVirtualDiskForRawAccess(Path, ReadOnly, Token);
    HANDLE remoteDisk = nullptr;
    THROW_IF_WIN32_BOOL_FALSE(DuplicateHandle(GetCurrentProcess(), disk.get(), m_process.get(), &remoteDisk, 0, FALSE, DUPLICATE_SAME_ACCESS));

    // OpenVMM duplicates the handle while attaching the disk, and its duplicate keeps the image attached, so this handle
    // is closed once the call completes.
    auto closeRemoteDisk = CloseRemoteHandleOnExit(m_process.get(), remoteDisk);
    const auto instanceId = wsl::shared::string::GuidToString<wchar_t>(InstanceId, wsl::shared::string::GuidToStringFlags::None);
    const auto result = RunAsToken(m_processImpersonationToken.get(), [&] {
        return WslOpenVmmVmAttachVirtioBlkHandle(
            m_vm.get(), instanceId.c_str(), Slot, static_cast<UINT64>(reinterpret_cast<ULONG_PTR>(remoteDisk)), ReadOnly);
    });

    if (OpenVmmMayStillUseHandle(result))
    {
        closeRemoteDisk.release();
    }

    RETURN_IF_FAILED(result);
    return S_OK;
}
CATCH_RETURN()

_Requires_lock_held_(m_lock)
void OpenVmmVirtualMachineBackend::AddFileSystemShareLocked(const VmFileSystemShare& Share, const wil::shared_handle& Token)
{
    const auto device = m_fileSystemDevices.find(Share.Device.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), device == m_fileSystemDevices.end());
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), device->second.Backend.Share.has_value());
    const auto& guestAddress = std::get<VmVirtioFsShareAddress>(Share.GuestAddress);
    const auto [entry, inserted] = m_fileSystemShares.emplace(Share.Id.Value, Share);
    WI_ASSERT(inserted);
    device->second.Backend.Share = Share.Id.Value;
    device->second.State = VmFileSystemDeviceState::Serving;
    auto rollback = wil::scope_exit([this, &device, &entry] {
        device->second.Backend.Share.reset();
        device->second.State = VmFileSystemDeviceState::Prepared;
        m_fileSystemShares.erase(entry);
    });
    const auto mountOptions = FormatVirtioFsMountOptions(Share.MountOptions);
    HANDLE remoteToken = nullptr;
    THROW_IF_WIN32_BOOL_FALSE(
        DuplicateHandle(GetCurrentProcess(), Token.get(), m_process.get(), &remoteToken, TOKEN_DUPLICATE | TOKEN_QUERY, FALSE, 0));

    // OpenVMM duplicates the token while adding the share, so this handle is closed once the call completes.
    auto closeRemoteToken = CloseRemoteHandleOnExit(m_process.get(), remoteToken);
    const auto result = RunAsToken(m_processImpersonationToken.get(), [&] {
        return WslOpenVmmVmAddShare(
            m_vm.get(),
            guestAddress.Tag.c_str(),
            Share.EffectiveHostPath.c_str(),
            Share.ReadOnly,
            mountOptions.c_str(),
            FALSE,
            static_cast<UINT64>(reinterpret_cast<ULONG_PTR>(remoteToken)));
    });
    WSL_LOG(
        "OpenVmmAddFileSystemShareEnd",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Share.Device.Value, "deviceId"),
        TraceLoggingValue(Share.Id.Value, "shareId"),
        TraceLoggingValue(guestAddress.Tag.c_str(), "tag"),
        TraceLoggingHResult(result, "result"));

    if (OpenVmmMayStillUseHandle(result))
    {
        closeRemoteToken.release();
    }

    THROW_IF_FAILED(result);
    rollback.release();
}

std::optional<VmFileSystemShare> OpenVmmVirtualMachineBackend::GetFileSystemShare(const VmFileSystemSharePredicate& Predicate) const
{
    auto lock = m_lock.lock_shared();
    for (const auto& entry : m_fileSystemShares)
    {
        if (Predicate(entry.second))
        {
            return entry.second;
        }
    }
    return {};
}

void OpenVmmVirtualMachineBackend::RemoveFileSystemShare(VmShareId Share)
{
    ExecutionContext context(Context::OpenVmm);
    WSL_LOG(
        "OpenVmmRemoveFileSystemShareBegin",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Share.Value, "shareId"));
    ValidateResourceId(Share, m_description.Identity);
    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm);
    RemoveFileSystemShareLocked(Share);
}

_Requires_lock_held_(m_lock)
void OpenVmmVirtualMachineBackend::RemoveFileSystemShareLocked(VmShareId Share)
{
    const auto share = m_fileSystemShares.find(Share.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), share == m_fileSystemShares.end());
    const auto device = m_fileSystemDevices.find(share->second.Device.Value);
    THROW_HR_IF(E_UNEXPECTED, device == m_fileSystemDevices.end() || device->second.Backend.Share != Share.Value);

    const auto& guestAddress = std::get<VmVirtioFsShareAddress>(share->second.GuestAddress);
    const auto result = WslOpenVmmVmRemoveShare(m_vm.get(), guestAddress.Tag.c_str());
    WSL_LOG(
        "OpenVmmRemoveFileSystemShareEnd",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Share.Value, "shareId"),
        TraceLoggingValue(device->second.Id.Value, "deviceId"),
        TraceLoggingValue(guestAddress.Tag.c_str(), "tag"),
        TraceLoggingHResult(result, "result"));
    THROW_IF_FAILED(result);
    device->second.Backend.Share.reset();
    device->second.State = VmFileSystemDeviceState::Prepared;
    m_fileSystemShares.erase(share);
}

VmSharedMemoryDevice OpenVmmVirtualMachineBackend::AddSharedMemory(const VmSharedMemoryRequest&)
{
    ExecutionContext context(Context::OpenVmm);
    THROW_HR_MSG(c_notSupported, "OpenVMM does not support section-backed shared memory");
}

void OpenVmmVirtualMachineBackend::ConfigureGuestDma(const VmGuestDmaRequest&)
{
    ExecutionContext context(Context::OpenVmm);
    THROW_HR_MSG(c_notSupported, "OpenVMM does not support configuring a guest DMA window");
}

void OpenVmmVirtualMachineBackend::RemoveDevice(VmDeviceId Device)
{
    ExecutionContext context(Context::OpenVmm);
    validation::ValidateResourceId(Device, m_description.Identity);
    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm);
    const auto device = m_fileSystemDevices.find(Device.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), device == m_fileSystemDevices.end());
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_BUSY), device->second.Backend.Share.has_value());
    m_fileSystemDevices.erase(device);
}

VmNetworkAttachment OpenVmmVirtualMachineBackend::AddNetworkAdapter(const VmNetworkAdapterRequest& Request)
{
    ExecutionContext context(Context::OpenVmm);
    THROW_HR_MSG(c_notSupported, "OpenVMM network adapter '%ls' must be configured at VM creation time", Request.Tag.c_str());
}

void OpenVmmVirtualMachineBackend::UpdateNetworkAdapter(VmDeviceId Device, const VmNetworkConfiguration&)
{
    ExecutionContext context(Context::OpenVmm);
    validation::ValidateResourceId(Device, m_description.Identity);
    THROW_HR_MSG(c_notSupported, "OpenVMM network adapters cannot be updated after VM creation");
}

void OpenVmmVirtualMachineBackend::RemoveNetworkAdapter(VmDeviceId Device)
{
    ExecutionContext context(Context::OpenVmm);
    validation::ValidateResourceId(Device, m_description.Identity);
    THROW_HR_MSG(c_notSupported, "OpenVMM network adapters cannot be removed after VM creation");
}

VmPortBinding OpenVmmVirtualMachineBackend::BindPort(VmDeviceId Device, const VmPortBindingRequest& Request)
{
    ExecutionContext context(Context::OpenVmm);
    WSL_LOG(
        "OpenVmmBindPortBegin",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"),
        TraceLoggingValue(static_cast<UINT32>(Request.Protocol), "protocol"),
        TraceLoggingValue(Request.HostPort, "hostPort"),
        TraceLoggingValue(Request.GuestPort, "guestPort"));
    ValidateResourceId(Device, m_description.Identity);
    THROW_HR_IF(E_INVALIDARG, Request.ListenAddress.family != IpAddressFamily_V4 && Request.ListenAddress.family != IpAddressFamily_V6);
    THROW_HR_IF_MSG(
        c_notSupported, Request.HostPort == 0, "OpenVMM cannot report the allocated port for a dynamic host port binding");
    THROW_HR_IF(E_INVALIDARG, Request.GuestPort == 0);
    const auto hostAddress = wsl::windows::common::string::IpAddressToWstring(Request.ListenAddress, Request.ListenScopeId);
    bool tcp = false;
    switch (Request.Protocol)
    {
    case TransportProtocol_Tcp:
        tcp = true;
        break;
    case TransportProtocol_Udp:
        break;
    default:
        THROW_HR(E_INVALIDARG);
    }

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm);
    const auto adapter = m_networkAdapters.find(Device.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), adapter == m_networkAdapters.end());
    THROW_HR_IF(E_BOUNDS, m_nextPortBindingId == UINT64_MAX);

    VmPortBinding binding{
        {m_description.Identity, m_nextPortBindingId},
        Device,
        Request.Protocol,
        Request.ListenAddress,
        Request.ListenScopeId,
        Request.HostPort,
        Request.GuestPort};
    const auto [entry, inserted] =
        m_portBindings.emplace(binding.Id.Value, PortBinding{binding, {adapter->second.Backend.NicId, hostAddress}});
    WI_ASSERT(inserted);
    auto rollback = wil::scope_exit([this, &entry] { m_portBindings.erase(entry); });
    const auto result = WslOpenVmmVmBindPort(
        m_vm.get(), adapter->second.Backend.NicId.c_str(), Request.HostPort, Request.GuestPort, tcp, hostAddress.c_str());
    WSL_LOG(
        "OpenVmmBindPortEnd",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"),
        TraceLoggingValue(binding.Id.Value, "bindingId"),
        TraceLoggingHResult(result, "result"));
    THROW_IF_FAILED(result);
    ++m_nextPortBindingId;
    rollback.release();
    return binding;
}

void OpenVmmVirtualMachineBackend::UnbindPort(VmPortBindingId Binding)
{
    ExecutionContext context(Context::OpenVmm);
    WSL_LOG(
        "OpenVmmUnbindPortBegin",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Binding.Value, "bindingId"));
    ValidateResourceId(Binding, m_description.Identity);
    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm);
    const auto binding = m_portBindings.find(Binding.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), binding == m_portBindings.end());

    const auto result = WslOpenVmmVmUnbindPort(
        m_vm.get(),
        binding->second.Backend.NicId.c_str(),
        binding->second.EffectiveHostPort,
        binding->second.GuestPort,
        binding->second.Protocol == TransportProtocol_Tcp,
        binding->second.Backend.HostAddress.c_str());
    WSL_LOG(
        "OpenVmmUnbindPortEnd",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Binding.Value, "bindingId"),
        TraceLoggingValue(binding->second.Device.Value, "deviceId"),
        TraceLoggingHResult(result, "result"));
    THROW_IF_FAILED(result);
    m_portBindings.erase(binding);
}

IpAddress OpenVmmVirtualMachineBackend::CreateVirtualAddress(VmDeviceId Device, const IpAddress& Destination)
{
    ExecutionContext context(Context::OpenVmm);
    validation::ValidateResourceId(Device, m_description.Identity);
    THROW_HR_IF(E_INVALIDARG, Destination.family != IpAddressFamily_V4 && Destination.family != IpAddressFamily_V6);
    const auto destination = wsl::windows::common::string::IpAddressToWstring(Destination);
    WSL_LOG(
        "OpenVmmCreateVirtualAddressBegin",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"),
        TraceLoggingValue(destination.c_str(), "destination"));

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm);
    const auto adapter = m_networkAdapters.find(Device.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), adapter == m_networkAdapters.end());

    // INET6_ADDRSTRLEN is the documented minimum buffer size of the export.
    wchar_t virtualAddress[INET6_ADDRSTRLEN]{};
    const auto result = WslOpenVmmVmCreateVirtualAddress(
        m_vm.get(), adapter->second.Backend.NicId.c_str(), destination.c_str(), virtualAddress, ARRAYSIZE(virtualAddress));
    WSL_LOG(
        "OpenVmmCreateVirtualAddressEnd",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"),
        TraceLoggingValue(virtualAddress, "virtualAddress"),
        TraceLoggingHResult(result, "result"));
    THROW_IF_FAILED(result);

    const auto address = wsl::windows::common::string::StringToSockAddrInet(virtualAddress);
    IpAddress converted{};
    if (address.si_family == AF_INET)
    {
        converted.family = IpAddressFamily_V4;
        std::memcpy(converted.bytes, &address.Ipv4.sin_addr, sizeof(address.Ipv4.sin_addr));
    }
    else
    {
        THROW_HR_IF(E_UNEXPECTED, address.si_family != AF_INET6);
        converted.family = IpAddressFamily_V6;
        std::memcpy(converted.bytes, &address.Ipv6.sin6_addr, sizeof(address.Ipv6.sin6_addr));
    }

    return converted;
}

void OpenVmmVirtualMachineBackend::CreateDnsRecord(VmDeviceId Device, const VmDnsRecord& Record)
{
    ExecutionContext context(Context::OpenVmm);
    validation::ValidateResourceId(Device, m_description.Identity);
    THROW_HR_IF_MSG(E_INVALIDARG, Record.Name.empty(), "A DNS record requires a name");
    THROW_HR_IF_MSG(c_notSupported, Record.Type != DnsRecordType_A, "Only A records are supported");
    THROW_HR_IF(E_INVALIDARG, Record.Address.family != IpAddressFamily_V4);
    const auto name = wsl::shared::string::MultiByteToWide(Record.Name);
    const auto address = wsl::windows::common::string::IpAddressToWstring(Record.Address);
    WSL_LOG(
        "OpenVmmCreateDnsRecordBegin",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"),
        TraceLoggingValue(Record.Name.c_str(), "name"),
        TraceLoggingValue(address.c_str(), "address"));

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vm);
    const auto adapter = m_networkAdapters.find(Device.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), adapter == m_networkAdapters.end());

    const auto result = WslOpenVmmVmAddDnsRecord(m_vm.get(), adapter->second.Backend.NicId.c_str(), name.c_str(), address.c_str());
    WSL_LOG(
        "OpenVmmCreateDnsRecordEnd",
        TraceLoggingValue(m_description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"),
        TraceLoggingValue(Record.Name.c_str(), "name"),
        TraceLoggingHResult(result, "result"));
    THROW_IF_FAILED(result);
}
