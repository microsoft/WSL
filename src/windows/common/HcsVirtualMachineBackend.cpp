/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    HcsVirtualMachineBackend.cpp

Abstract:

    Implementation of IVirtualMachineBackend - represents a single HCS-based VM instance.

--*/

#include "precomp.h"
#include "ExecutionContext.h"
#include "HcsVirtualMachineBackend.h"
#include "WslCoreNetworkEndpointSettings.h"
#include "hvsocket.hpp"

using wsl::windows::common::Context;
using wsl::windows::common::ExecutionContext;
using wsl::windows::common::vm::c_maximumDisks;
using wsl::windows::common::vm::c_mib;
using wsl::windows::common::vm::c_notSupported;

namespace validation = wsl::windows::common::vm::validation;

namespace {

namespace schema = wsl::windows::common::hcs;

constexpr DWORD c_vmTerminateTimeout = 30 * 1000;

class HcsTerminationTarget final : public VmTerminationHandle::Target
{
public:
    explicit HcsTerminationTarget(wsl::windows::common::hcs::shared_hcs_system System) : m_system(std::move(System))
    {
    }

    void ForceTerminate() override
    {
        schema::TerminateComputeSystem(m_system.get());
    }

private:
    wsl::windows::common::hcs::shared_hcs_system m_system;
};

template <typename... Visitors>
struct Overloaded : Visitors...
{
    using Visitors::operator()...;
};

template <typename... Visitors>
Overloaded(Visitors...) -> Overloaded<Visitors...>;

// Virtio-fs and Plan9 virtio devices are addressed by tag; Plan9 socket devices have none.
std::wstring GetFileSystemDeviceTag(const VmFileSystemDeviceTransport& Transport)
{
    return std::visit(
        Overloaded{
            [](const VmVirtioFsDevice& transport) { return transport.Tag; },
            [](const VmPlan9VirtioDevice& transport) { return transport.Tag; },
            [](const VmPlan9SocketDevice&) { return std::wstring{}; },
            [](const VmPlan9HostedDevice&) { return std::wstring{}; }},
        Transport);
}

// Plan9 socket devices are addressed by the port their server listens on.
std::optional<std::uint32_t> GetPlan9SocketPort(const VmFileSystemDeviceTransport& Transport)
{
    return std::visit(
        Overloaded{
            [](const VmPlan9SocketDevice& transport) { return std::optional<std::uint32_t>{transport.Port.Value}; },
            [](const VmPlan9HostedDevice& transport) { return std::optional<std::uint32_t>{transport.Port.Value}; },
            [](const VmVirtioFsDevice&) { return std::optional<std::uint32_t>{}; },
            [](const VmPlan9VirtioDevice&) { return std::optional<std::uint32_t>{}; }},
        Transport);
}

// A share whose name the caller left unspecified is named after a new GUID, which is short enough to
// also be usable as a virtio-fs tag.
std::wstring GenerateShareName()
{
    GUID name{};
    THROW_IF_FAILED(CoCreateGuid(&name));

    return wsl::shared::string::GuidToString<wchar_t>(name, wsl::shared::string::GuidToStringFlags::None);
}

schema::Plan9ShareFlags GetPlan9ShareFlags(const VmFileSystemShareRequest& Request)
{
    const auto* options = std::get_if<VmPlan9ShareOptions>(&Request.Options);
    THROW_HR_IF_MSG(E_INVALIDARG, !options, "A Plan 9 device requires Plan 9 share options");

    auto flags = schema::Plan9ShareFlags::None;
    WI_SetFlagIf(flags, schema::Plan9ShareFlags::ReadOnly, Request.ReadOnly);
    WI_SetFlagIf(flags, schema::Plan9ShareFlags::LinuxMetadata, options->LinuxMetadata);
    WI_SetFlagIf(flags, schema::Plan9ShareFlags::CaseSensitive, options->CaseSensitive);
    WI_SetFlagIf(flags, schema::Plan9ShareFlags::UseShareRootIdentity, options->UseShareRootIdentity);
    WI_SetFlagIf(flags, schema::Plan9ShareFlags::AllowOptions, options->AllowOptions);
    WI_SetFlagIf(flags, schema::Plan9ShareFlags::AllowSubPaths, options->AllowSubPaths);
    return flags;
}

bool AreSameTokens(HANDLE First, HANDLE Second)
{
    if (First == Second)
    {
        return true;
    }

    const auto first = wil::get_token_information<TOKEN_STATISTICS>(First);
    const auto second = wil::get_token_information<TOKEN_STATISTICS>(Second);
    return first.TokenId.HighPart == second.TokenId.HighPart && first.TokenId.LowPart == second.TokenId.LowPart;
}

VmEffectiveProcessor ConfigureProcessor(const VmProcessorRequest& Request, schema::Processor& Settings)
{
    VmEffectiveProcessor processor{};
    processor.Count = Request.Count;
    Settings.Count = processor.Count;

    bool nestedVirtualizationSupported = false;
    if (Request.NestedVirtualization != VmFeatureRequest::Disabled)
    {
        try
        {
            nestedVirtualizationSupported = schema::IsNestedVirtualizationSupported();
            if (!nestedVirtualizationSupported && Request.NestedVirtualization == VmFeatureRequest::Preferred)
            {
                EMIT_USER_WARNING(wsl::shared::Localization::MessageNestedVirtualizationNotSupported());
            }
        }
        catch (...)
        {
            if (Request.NestedVirtualization != VmFeatureRequest::Preferred)
            {
                throw;
            }

            LOG_CAUGHT_EXCEPTION();
            EMIT_USER_WARNING(wsl::shared::Localization::MessageNestedVirtualizationDetectionFailed(
                wsl::windows::common::wslutil::ErrorCodeToString(wil::ResultFromCaughtException())));
        }
    }

    processor.NestedVirtualization =
        validation::ValidateFeature(Request.NestedVirtualization, L"nested virtualization", nestedVirtualizationSupported);
    Settings.ExposeVirtualizationExtensions = processor.NestedVirtualization;

    const auto [perfmonPmuSupported, perfmonLbrSupported] =
        Request.PerfmonPmu == VmFeatureRequest::Disabled && Request.PerfmonLbr == VmFeatureRequest::Disabled
            ? std::pair<bool, bool>{}
            : schema::GetPerfmonCapabilities();
    processor.PerfmonPmu = validation::ValidateFeature(Request.PerfmonPmu, L"PMU", perfmonPmuSupported);
    processor.PerfmonLbr = validation::ValidateFeature(Request.PerfmonLbr, L"LBR", perfmonLbrSupported);
    Settings.EnablePerfmonPmu = processor.PerfmonPmu;
    Settings.EnablePerfmonLbr = processor.PerfmonLbr;

    return processor;
}

VmEffectiveMemory ConfigureMemory(const VmMemoryRequest& Request, const VmMmioRequest& Mmio, schema::Memory& Settings)
{
    VmEffectiveMemory memory{};
    memory.SizeBytes = (Request.SizeBytes / c_mib) * c_mib;
    memory.AllowOvercommit = validation::ValidateFeature(Request.AllowOvercommit, L"memory overcommit", true);
    memory.DeferredCommit = validation::ValidateFeature(Request.DeferredCommit, L"deferred memory commit", true);
    memory.ColdDiscard = validation::ValidateFeature(Request.ColdDiscard, L"cold discard", true);
    memory.SmallPageBacking =
        validation::ValidateFeature(Request.SmallPageBacking, L"small-page memory", schema::IsSmallPageMemorySupported());
    THROW_HR_IF(
        E_INVALIDARG,
        (memory.SmallPageBacking || Request.FaultClusterSizeShift.has_value() || Request.DirectMapFaultClusterSizeShift.has_value()) &&
            !memory.AllowOvercommit);
    memory.FaultClusterSizeShift = Request.FaultClusterSizeShift;
    memory.DirectMapFaultClusterSizeShift = Request.DirectMapFaultClusterSizeShift;
    memory.PageReportingOrder = Request.PageReportingOrder;
    if (wsl::windows::common::helpers::IsVmemmSuffixSupported())
    {
        memory.HostingProcessNameSuffix = Request.HostingProcessNameSuffix;
    }
    Settings.SizeInMB = memory.SizeBytes / c_mib;
    Settings.AllowOvercommit = memory.AllowOvercommit;
    Settings.EnableDeferredCommit = memory.DeferredCommit;
    Settings.EnableColdDiscardHint = memory.ColdDiscard;
    if (memory.SmallPageBacking)
    {
        Settings.BackingPageSize = schema::MemoryBackingPageSize::Small;
    }
    Settings.FaultClusterSizeShift = memory.FaultClusterSizeShift;
    Settings.DirectMapFaultClusterSizeShift = memory.DirectMapFaultClusterSizeShift;
    Settings.HostingProcessNameSuffix = memory.HostingProcessNameSuffix;

    if (Mmio.HighWindowSizeBytes != 0)
    {
        THROW_HR_IF(E_INVALIDARG, (Mmio.HighWindowSizeBytes % c_mib) != 0);
        Settings.HighMmioGapInMB = Mmio.HighWindowSizeBytes / c_mib;
        memory.HighMmioSizeBytes = Mmio.HighWindowSizeBytes;
        if (Mmio.MaximumGuestAddressBits)
        {
            THROW_HR_IF(
                E_INVALIDARG,
                Mmio.MaximumGuestAddressBits.value() >= 64 ||
                    Mmio.HighWindowSizeBytes > (UINT64{1} << Mmio.MaximumGuestAddressBits.value()));
            memory.HighMmioBaseBytes = (UINT64{1} << Mmio.MaximumGuestAddressBits.value()) - Mmio.HighWindowSizeBytes;
            THROW_HR_IF(E_INVALIDARG, (memory.HighMmioBaseBytes.value() % c_mib) != 0);
            Settings.HighMmioBaseInMB = memory.HighMmioBaseBytes.value() / c_mib;
        }
    }
    else
    {
        THROW_HR_IF(E_INVALIDARG, Mmio.MaximumGuestAddressBits.has_value());
    }

    return memory;
}

// Maps console requests onto the HCS devices that serve them. A serial console is served by a COM
// port and a virtio console by a port on the virtio-serial controller.
//
// N.B. The ordering of virtio ports is significant because it determines the order the guest
//      enumerates them as /dev/hvc devices, so ports are addressed by the caller-supplied index.
void ConfigureConsoles(const std::vector<VmConsoleRequest>& Requests, schema::Devices& Settings)
{
    for (const auto& request : Requests)
    {
        std::visit(
            Overloaded{
                [&](const VmSerialConsole& console) {
                    THROW_HR_IF(E_INVALIDARG, console.NamedPipe.empty());
                    const auto port = std::to_string(console.Port);
                    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), Settings.ComPorts.contains(port));
                    Settings.ComPorts[port] = schema::ComPort{console.NamedPipe.native()};
                },
                [&](const VmVirtioConsole& console) {
                    THROW_HR_IF(E_INVALIDARG, console.NamedPipe.empty() || console.GuestName.empty());
                    if (!Settings.VirtioSerial.has_value())
                    {
                        Settings.VirtioSerial.emplace();
                    }

                    const auto port = std::to_string(console.Port);
                    auto& ports = Settings.VirtioSerial->Ports;
                    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), ports.contains(port));

                    // The guest addresses a virtio console by name, so names must be unique.
                    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), std::any_of(ports.begin(), ports.end(), [&](const auto& entry) {
                                    return entry.second.Name == console.GuestName;
                                }));

                    ports[port] = schema::VirtioSerialPort{console.GuestName, console.NamedPipe.native(), true};
                }},
            request.Device);
    }
}

VmEffectiveBoot ConfigureBoot(const VmLinuxBootRequest& Request, schema::Chipset& Settings)
{
    VmEffectiveBoot boot{};
    boot.Method = Request.Method;
    switch (boot.Method)
    {
    case VmBootMethod::Automatic:
        if constexpr (wsl::shared::Arm64)
        {
            boot.Method = VmBootMethod::Uefi;
        }
        else
        {
            boot.Method = VmBootMethod::LinuxDirect;
        }
        break;
    case VmBootMethod::LinuxDirect:
    case VmBootMethod::Uefi:
        break;
    default:
        break;
    }

    boot.KernelCommandLine = Request.KernelCommandLine;
    Settings.UseUtc = true;
    switch (boot.Method)
    {
    case VmBootMethod::LinuxDirect:
        THROW_HR_IF_MSG(c_notSupported, wsl::shared::Arm64, "HCS Linux direct boot is currently supported only on x64");
        Settings.LinuxKernelDirect =
            schema::LinuxKernelDirect{Request.KernelPath.native(), Request.InitrdPath.native(), boot.KernelCommandLine};
        break;
    case VmBootMethod::Uefi:
    {
        THROW_HR_IF_MSG(c_notSupported, !Request.InitrdPath.empty(), "HCS UEFI boot does not support an initrd");
        const auto kernelName = Request.KernelPath.filename().native();
        Settings.Uefi = schema::Uefi{
            {schema::UefiBootDevice::VmbFs, Request.KernelPath.parent_path().native(), L"\\" + kernelName, boot.KernelCommandLine}};
        break;
    }
    default:
        break;
    }

    return boot;
}

// HCS attaches every disk to the SCSI controller.
const VmScsiAddress& GetScsiAddress(const VmDiskAttachment& Disk)
{
    return std::get<VmScsiAddress>(Disk.GuestAddress);
}

const VmScsiAddress* GetScsiPlacement(const std::optional<VmDiskPlacement>& Placement)
{
    if (!Placement)
    {
        return nullptr;
    }

    const auto* address = std::get_if<VmScsiAddress>(&Placement->Address);
    THROW_HR_IF_MSG(c_notSupported, address == nullptr, "HCS attaches disks only over SCSI");
    THROW_HR_IF(c_notSupported, address->Controller != 0);
    return address;
}

} // namespace

HcsVirtualMachineBackend::VmConfiguration HcsVirtualMachineBackend::BuildConfiguration(const VmCreateRequest& Request)
{
    auto signalEarlyTermination = wil::scope_exit([&] { m_terminatingEvent.SetEvent(); });

    THROW_HR_IF(E_INVALIDARG, IsEqualGUID(Request.Identity.VmId, GUID_NULL));

    VmConfiguration configuration{};
    configuration.Settings.Owner = Request.Owner;
    configuration.Settings.ShouldTerminateOnLastHandleClosed = true;
    configuration.Settings.SchemaVersion.Major = 2;
    configuration.Settings.SchemaVersion.Minor = wsl::windows::common::helpers::IsWindows11OrAbove() ? 7 : 3;
    configuration.Settings.VirtualMachine.StopOnReset = true;
    auto& description = configuration.Description;
    description.Identity = Request.Identity;
    description.Backend = BackendKind::Hcs;
    description.Processor = ConfigureProcessor(Request.Processor, configuration.Settings.VirtualMachine.ComputeTopology.Processor);
    if (wsl::windows::common::helpers::GetWindowsVersion().BuildNumber >= wsl::windows::common::helpers::WindowsBuildNumbers::Germanium)
    {
        // Let HCS derive a virtual NUMA topology from the requested resources and the host topology.
        configuration.Settings.VirtualMachine.ComputeTopology.Numa.emplace();
    }

    description.Memory = ConfigureMemory(Request.Memory, Request.Mmio, configuration.Settings.VirtualMachine.ComputeTopology.Memory);
    description.Boot = ConfigureBoot(Request.Boot, configuration.Settings.VirtualMachine.Chipset);
    description.Boot.Consoles = Request.Consoles;
    ConfigureConsoles(Request.Consoles, configuration.Settings.VirtualMachine.Devices);
    auto& scsi = configuration.Settings.VirtualMachine.Devices.Scsi["0"];
    scsi = {};

    // Attach the disks the VM boots from up front so that the guest can reach them without waiting
    // for a hot add. Their LUNs are reported so that the caller can name them in the guest.
    const auto vmIdString = wsl::shared::string::GuidToString<wchar_t>(Request.Identity.VmId, wsl::shared::string::GuidToStringFlags::None);
    const auto userToken = Request.Identity.UserToken.get();
    auto cleanupBootDiskAccess = wil::scope_exit([&] {
        for (const auto& entry : configuration.BootDisks)
        {
            const auto& disk = entry.second;
            if (WI_IsFlagSet(disk.Backend.Flags, wsl::windows::common::disk::DiskStateFlags::AccessGranted))
            {
                LOG_IF_FAILED(
                    wil::ResultFromException([&] { schema::RevokeVmAccess(vmIdString.c_str(), disk.Path.c_str(), userToken); }));
            }
        }
    });
    const auto lunInUse = [&scsi](std::uint32_t Lun) { return scsi.Attachments.contains(std::to_string(Lun)); };
    for (const auto& bootDisk : Request.BootDisks)
    {
        THROW_HR_IF(E_INVALIDARG, bootDisk.Key.empty());
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), description.BootDisks.contains(bootDisk.Key));
        THROW_HR_IF_MSG(
            c_notSupported,
            !std::holds_alternative<VmVirtualDiskSource>(bootDisk.Disk.Source),
            "HCS boot disks must be virtual disks");

        const auto& path = validation::ValidateDiskSource(bootDisk.Disk);
        std::uint32_t lun = 0;
        if (const auto* placement = GetScsiPlacement(bootDisk.Disk.Placement))
        {
            lun = placement->Lun;
            THROW_HR_IF(E_BOUNDS, lun >= c_maximumDisks);
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), lunInUse(lun));
        }
        else
        {
            while (lun < c_maximumDisks && lunInUse(lun))
            {
                ++lun;
            }
            THROW_HR_IF(WSL_E_TOO_MANY_DISKS_ATTACHED, lun == c_maximumDisks);
        }

        auto backingFile = wsl::windows::common::disk::OpenVhdBackingFile(path.c_str(), bootDisk.GrantHostAccess ? userToken : nullptr);

        // Best effort: failures (for instance no WRITE_DAC on a SYSTEM-owned VHD) are swallowed
        // since the VM worker process may already have access via inherited ACLs; otherwise
        // starting the VM surfaces E_ACCESSDENIED.
        wsl::windows::common::disk::DiskStateFlags diskFlags{};
        if (bootDisk.GrantHostAccess)
        {
            try
            {
                auto runAsUser = wil::impersonate_token(userToken);
                schema::GrantVmAccess(vmIdString.c_str(), path.c_str());
                WI_SetFlag(diskFlags, wsl::windows::common::disk::DiskStateFlags::AccessGranted);
            }
            CATCH_LOG()
        }

        auto revokeDiskAccess = wil::scope_exit([&] {
            if (WI_IsFlagSet(diskFlags, wsl::windows::common::disk::DiskStateFlags::AccessGranted))
            {
                LOG_IF_FAILED(wil::ResultFromException([&] { schema::RevokeVmAccess(vmIdString.c_str(), path.c_str(), userToken); }));
            }
        });

        schema::Attachment attachment{};
        attachment.Type = schema::AttachmentType::VirtualDisk;
        attachment.Path = path;
        attachment.ReadOnly = bootDisk.Disk.ReadOnly;
        attachment.SupportCompressedVolumes = true;
        attachment.AlwaysAllowSparseFiles = true;
        attachment.SupportEncryptedFiles = true;
        scsi.Attachments[std::to_string(lun)] = std::move(attachment);

        const VmDiskAttachment diskAttachment{
            {Request.Identity, configuration.NextDiskId}, VmScsiAddress{0, lun}, bootDisk.Disk.ReadOnly, bootDisk.Disk.UserDisk, path, false};
        description.BootDisks.emplace(bootDisk.Key, diskAttachment);
        configuration.BootDisks.emplace(
            diskAttachment.Id.Value,
            AttachedDisk{
                diskAttachment,
                {diskFlags, bootDisk.Disk.DeviceTimeout, bootDisk.GrantHostAccess ? Request.Identity.UserToken : wil::shared_handle{}, std::move(backingFile)}});
        revokeDiskAccess.release();

        ++configuration.NextDiskId;
    }

    if (Request.CrashCapture && Request.CrashCapture->SavedStateFolder)
    {
        THROW_HR_IF(E_INVALIDARG, Request.CrashCapture->SavedStateFolder->empty());

        // Saved-state capture is configured through the DebugOptions of schema 2.7, so it is left
        // unconfigured on Windows 10 just as WslCoreVm does.
        if (wsl::windows::common::helpers::IsWindows11OrAbove())
        {
            const auto savedStatePath = schema::CreateVmSavedStateFile(
                Request.CrashCapture->SavedStateFolder.value(), Request.Identity.VmId, Request.Identity.UserToken.get());
            configuration.Settings.VirtualMachine.DebugOptions.BugcheckSavedStateFileName = savedStatePath.native();
            m_vmSavedStateFile = savedStatePath;
        }
        else
        {
            THROW_HR_IF_MSG(
                c_notSupported,
                Request.CrashCapture->Policy == VmSelectionPolicy::Required,
                "Saved-state crash capture requires Windows 11 or above");
        }
    }

    // Permit the VM identity and SYSTEM to bind and connect Hyper-V sockets. Plan 9 socket
    // transports initialize their listener while impersonating the VM identity.
    const auto tokenUser = wil::get_token_information<TOKEN_USER>(Request.Identity.UserToken.get());
    wil::unique_hlocal_string userSid;
    THROW_LAST_ERROR_IF(!ConvertSidToStringSidW(tokenUser->User.Sid, &userSid));
    const auto securityDescriptor = std::format(L"D:P(A;;FA;;;SY)(A;;FA;;;{})", userSid.get());
    auto& hvSocket = configuration.Settings.VirtualMachine.Devices.HvSocket.HvSocketConfig;
    hvSocket.DefaultBindSecurityDescriptor = securityDescriptor;
    hvSocket.DefaultConnectSecurityDescriptor = securityDescriptor;

    signalEarlyTermination.release();
    cleanupBootDiskAccess.release();
    return configuration;
}

HcsVirtualMachineBackend::HcsVirtualMachineBackend() = default;

HcsVirtualMachineBackend::~HcsVirtualMachineBackend() noexcept
{
    LOG_IF_FAILED(wil::ResultFromException([&] { Shutdown(); }));

    try
    {
        auto runAsUser = wil::impersonate_token(m_configuration.Description.Identity.UserToken.get());
        if (m_vmSavedStateFile && std::filesystem::exists(m_vmSavedStateFile.value()) &&
            std::filesystem::is_empty(m_vmSavedStateFile.value()))
        {
            std::filesystem::remove(m_vmSavedStateFile.value());
        }
    }
    CATCH_LOG()

    auto terminationInformationLock = m_terminationInformationLock.lock_shared();
    WSL_LOG(
        "HcsVirtualMachineBackendDestroyed",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(m_exitEvent.is_signaled(), "exitEventSignaled"),
        TraceLoggingValue(m_terminationInformation.Details.c_str(), "exitDetails"));
}

std::unique_ptr<HcsVirtualMachineBackend> HcsVirtualMachineBackend::Create(const VmCreateRequest& Request)
{
    auto newInstance = std::unique_ptr<HcsVirtualMachineBackend>{new HcsVirtualMachineBackend{}};
    try
    {
        newInstance->m_configuration.Description.Identity = Request.Identity;
        newInstance->m_configuration.Description.Backend = BackendKind::Hcs;
        if (Request.CrashCapture)
        {
            newInstance->m_crashCapture = Request.CrashCapture;
            if (!Request.CrashCapture->Path.empty())
            {
                newInstance->m_vmCrashLogFile = schema::GenerateVmCrashLogPath(Request.CrashCapture->Path, Request.Identity.VmId);
            }
        }

        const auto startTimeMs = GetTickCount64();
        WSL_LOG_TELEMETRY("CreateVmBegin", PDT_ProductAndServicePerformance, TraceLoggingValue(Request.Identity.VmId, "vmId"));

        newInstance->Initialize(Request);

        WSL_LOG_TELEMETRY(
            "CreateVmEnd",
            PDT_ProductAndServicePerformance,
            TraceLoggingValue(Request.Identity.VmId, "vmId"),
            TraceLoggingValue(GetTickCount64() - startTimeMs, "timeToCreateVmMs"));
    }
    catch (...)
    {
        const auto hr = wil::ResultFromCaughtException();

        if (hr == HRESULT_FROM_WIN32(WSAENOTCONN) || hr == HRESULT_FROM_WIN32(WSAECONNRESET) || hr == HRESULT_FROM_WIN32(WSAETIMEDOUT))
        {
            // A kernel panic can cause an hvsocket error. Wait for an HCS notification to provide a better error for the user.
            if (newInstance->m_vmCrashEvent.wait(1000))
            {
                const auto crashLogPath = newInstance->GetCrashLogPath();
                if (crashLogPath.has_value())
                {
                    THROW_HR_WITH_USER_ERROR(
                        WSL_E_VM_CRASHED,
                        wsl::shared::Localization::MessageWSL2Crashed() + L"\r\n" +
                            wsl::shared::Localization::MessageWSL2CrashedStackTrace(crashLogPath.value()));
                }
                else
                {
                    THROW_HR_WITH_USER_ERROR(WSL_E_VM_CRASHED, wsl::shared::Localization::MessageWSL2Crashed());
                }
            }
        }

        WSL_LOG_TELEMETRY(
            "FailedToStartVm",
            PDT_ProductAndServicePerformance,
            TraceLoggingValue(Request.Identity.VmId, "vmId"),
            TraceLoggingValue(hr, "error"));
        throw;
    }
    return newInstance;
}

void HcsVirtualMachineBackend::Initialize(const VmCreateRequest& Request)
{
    auto configuration = BuildConfiguration(Request);
    const auto id = wsl::shared::string::GuidToString<wchar_t>(Request.Identity.VmId, wsl::shared::string::GuidToStringFlags::None);
    const auto settings = wsl::shared::ToJsonW(configuration.Settings);
    auto bootDisks = std::move(configuration.BootDisks);
    const auto nextDiskId = configuration.NextDiskId;
    m_configuration = std::move(configuration);
    m_vmIdString = id;
    auto shutdownLock = m_shutdownLock.lock_exclusive();
    auto lock = m_lock.lock_exclusive();

    // Track the boot disks before the compute system is created so that the host state changes made
    // to attach them are undone even if creation fails.
    m_attachedDisks = std::move(bootDisks);
    m_nextDiskId = nextDiskId;
    m_terminationHandle = Request.TerminationHandle;
    if (m_terminationHandle && m_terminationHandle.IsTerminated())
    {
        THROW_HR(E_ABORT);
    }

    auto [system, createOperation] = schema::BeginCreateComputeSystem(id.c_str(), settings.c_str());
    m_terminationSystem = std::move(system);
    if (m_terminationHandle)
    {
        THROW_HR_IF(E_ABORT, !m_terminationHandle.Attach(std::make_shared<HcsTerminationTarget>(m_terminationSystem)));
    }
    schema::WaitForCreateComputeSystem(createOperation.get(), id.c_str(), settings.c_str());
    if (m_terminationHandle.IsTerminated())
    {
        THROW_HR(E_ABORT);
    }
    m_system = schema::OpenComputeSystem(id.c_str(), GENERIC_ALL);
    m_state = VmState::Created;
    m_runtimeId = wsl::windows::common::hcs::GetRuntimeId(m_system.get());
    m_guestDeviceManager = std::make_shared<GuestDeviceManager>(id, m_runtimeId, Request.EnableTelemetry);
    m_pendingNetworkAdapters = Request.NetworkAdapters;
    schema::RegisterCallback(m_system.get(), OnSystemEvent, this);
}

VmPlatformCapabilities HcsVirtualMachineBackend::GetCapabilities() const
{
    return QueryCapabilities();
}

HCS_SYSTEM HcsVirtualMachineBackend::GetComputeSystemHandle() const
{
    auto lock = m_lock.lock_shared();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system);
    return m_system.get();
}

std::shared_ptr<GuestDeviceManager> HcsVirtualMachineBackend::GetGuestDeviceManager() const
{
    auto lock = m_lock.lock_shared();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system || !m_guestDeviceManager || m_state == VmState::Stopped);
    return m_guestDeviceManager;
}

VmPlatformCapabilities HcsVirtualMachineBackend::QueryCapabilities()
{
    VmPlatformCapabilities capabilities{};
    capabilities.Backend = BackendKind::Hcs;
    capabilities.DiskTransport = VmDiskTransport::Scsi;
    for (const auto feature :
         {VmFeature::NestedVirtualization,
          VmFeature::MemoryOvercommit,
          VmFeature::DeferredMemoryCommit,
          VmFeature::ColdDiscard,
          VmFeature::SmallPageMemory,
          VmFeature::SerialConsole,
          VmFeature::PhysicalDisk,
          VmFeature::GuestDmaWindow,
          VmFeature::VirtioFsFileBacked,
          VmFeature::UserModeNatNetwork,
          VmFeature::TcpPortBinding,
          VmFeature::UdpPortBinding,
          VmFeature::Ipv6PortBinding,
          VmFeature::NetworkAdapterHotAdd,
          VmFeature::Plan9FileSystem,
          VmFeature::VirtioFsAggregateDevice})
    {
        capabilities.Features.set(static_cast<size_t>(feature));
    }

    capabilities.Features.set(static_cast<size_t>(VmFeature::VirtioConsole), wsl::windows::common::helpers::IsVirtioSerialConsoleSupported());

    try
    {
        capabilities.Features.set(static_cast<size_t>(VmFeature::NestedVirtualization), schema::IsNestedVirtualizationSupported());
    }
    CATCH_LOG()

    capabilities.Features.set(static_cast<size_t>(VmFeature::SmallPageMemory), schema::IsSmallPageMemorySupported());
    capabilities.Features.set(static_cast<size_t>(VmFeature::HostingProcessNameSuffix), wsl::windows::common::helpers::IsVmemmSuffixSupported());
    capabilities.Features.set(static_cast<size_t>(VmFeature::SavedStateOnCrash), wsl::windows::common::helpers::IsWindows11OrAbove());
    const auto [perfmonPmuSupported, perfmonLbrSupported] = schema::GetPerfmonCapabilities();
    capabilities.Features.set(static_cast<size_t>(VmFeature::PerfmonPmu), perfmonPmuSupported);
    capabilities.Features.set(static_cast<size_t>(VmFeature::PerfmonLbr), perfmonLbrSupported);
    return capabilities;
}

VmDescription HcsVirtualMachineBackend::GetDescription() const
{
    auto lock = m_lock.lock_shared();
    return m_configuration.Description;
}

wsl::windows::common::GuestConnector HcsVirtualMachineBackend::GetGuestConnector() const
{
    return wsl::windows::common::GuestConnector::CreateHcs(GetDescription().Identity.VmId);
}

VmState HcsVirtualMachineBackend::GetState() const
{
    auto lock = m_lock.lock_shared();
    return m_state;
}

VmTerminationInformation HcsVirtualMachineBackend::GetTerminationReason() const
{
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_exitEvent.is_signaled());
    auto lock = m_terminationInformationLock.lock_shared();
    return m_terminationInformation;
}

wil::shared_event HcsVirtualMachineBackend::GetTerminationEvent() const
{
    return m_exitEvent;
}

wil::shared_event HcsVirtualMachineBackend::GetCrashEvent() const
{
    return m_vmCrashEvent;
}

std::optional<std::filesystem::path> HcsVirtualMachineBackend::GetCrashLogPath() const
{
    return m_vmCrashLogCaptured ? m_vmCrashLogFile : std::nullopt;
}

void HcsVirtualMachineBackend::Start()
{
    std::vector<VmNetworkAdapterRequest> networkAdapters;
    {
        auto lock = m_lock.lock_exclusive();
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system);
        const auto settings = wsl::shared::ToJsonW(m_configuration.Settings);
        schema::StartComputeSystem(m_system.get(), settings.c_str());
        m_started = true;
        m_state = VmState::Running;
        networkAdapters = std::move(m_pendingNetworkAdapters);
    }

    for (const auto& adapter : networkAdapters)
    {
        AddNetworkAdapter(adapter);
    }
}

void HcsVirtualMachineBackend::Terminate()
{
    // An exit callback may re-enter Terminate. Leave resource cleanup to the owner/destructor once
    // HCS has reported that the system is already gone.
    if (m_exitEvent.is_signaled())
    {
        return;
    }

    Shutdown();
}

void HcsVirtualMachineBackend::Shutdown()
{
    auto shutdownLock = m_shutdownLock.lock_exclusive();
    m_terminatingEvent.SetEvent();

    // Device-host operations can hold m_lock until HCS exits. Stop the VM before waiting for them.
    if (m_terminationSystem && !m_exitEvent.is_signaled())
    {
        try
        {
            schema::TerminateComputeSystem(m_terminationSystem.get());
        }
        CATCH_LOG()

        // A failed start may not produce an exit callback. For a started VM, the HCS
        // operation can complete before OnExit has cached the exit reason.
        if (m_started)
        {
            m_exitEvent.wait(c_vmTerminateTimeout);
        }
    }

    std::shared_ptr<GuestDeviceManager> guestDeviceManager;
    schema::unique_hcs_system system;
    std::map<std::uint64_t, AttachedDisk> attachedDisks;
    {
        auto lock = m_lock.lock_exclusive();
        if (m_cleanupStarted)
        {
            return;
        }

        m_cleanupStarted = true;
        m_state = VmState::Stopped;
        CloseNetworkAdaptersLocked();
        guestDeviceManager = std::move(m_guestDeviceManager);
        CloseGuestDevicesLocked();
        system = std::move(m_system);
        attachedDisks = std::move(m_attachedDisks);
    }

    // Finish any persistent-memory addition before closing the compute-system handles.
    {
        auto persistentMemoryLock = m_persistentMemoryLock.lock_exclusive();
    }

    guestDeviceManager.reset();

    system.reset();
    m_terminationSystem.reset();
    m_terminationHandle.Detach();

    // Closing the system drains exit callbacks. If none arrived, publish completion with
    // the default Unknown reason rather than leaving termination waiters blocked.
    m_exitEvent.SetEvent();
    CleanupAttachedDisks(std::move(attachedDisks));
    NotifyTerminated(m_configuration.Description.Identity);
}

VmGuestListener HcsVirtualMachineBackend::CreateGuestListener(GuestServicePort Port)
{
    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system || m_state == VmState::Stopped);
    return VmGuestListener{wsl::windows::common::hvsocket::Listen(m_configuration.Description.Identity.VmId, Port.Value)};
}

wil::unique_socket HcsVirtualMachineBackend::ConnectGuest(GuestServicePort Port, _In_opt_ HANDLE ExitHandle)
{
    auto lock = m_lock.lock_shared();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system || m_state == VmState::Stopped);
    return wsl::windows::common::GuestConnector::CreateHcs(m_configuration.Description.Identity.VmId).Connect(Port.Value, ExitHandle);
}

std::optional<VmHostSocket> HcsVirtualMachineBackend::CreateHostSocket(GuestServicePort)
{
    // Host components connect to HCS guests directly over AF_HYPERV.
    return std::nullopt;
}

void HcsVirtualMachineBackend::CloseHostSocket(VmHostSocketId Socket)
{
    validation::ValidateResourceId(Socket, m_configuration.Description.Identity);
    THROW_HR(HRESULT_FROM_WIN32(ERROR_NOT_FOUND));
}

std::uint32_t HcsVirtualMachineBackend::ReserveLunLocked(const std::optional<VmDiskPlacement>& Placement) const
{
    const auto lunInUse = [this](std::uint32_t Lun) {
        for (const auto& entry : m_attachedDisks)
        {
            if (GetScsiAddress(entry.second).Lun == Lun)
            {
                return true;
            }
        }
        return false;
    };

    std::uint32_t lun = 0;
    if (const auto* address = GetScsiPlacement(Placement))
    {
        THROW_HR_IF(E_BOUNDS, address->Lun >= c_maximumDisks);
        lun = address->Lun;
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), lunInUse(lun));
    }
    else
    {
        while (lun < c_maximumDisks && lunInUse(lun))
        {
            ++lun;
        }
        THROW_HR_IF(WSL_E_TOO_MANY_DISKS_ATTACHED, lun == c_maximumDisks);
    }

    return lun;
}

std::map<std::uint64_t, HcsVirtualMachineBackend::AttachedDisk>::iterator HcsVirtualMachineBackend::FindAttachedDiskLocked(
    bool PassThrough, const std::wstring& Path)
{
    return std::find_if(m_attachedDisks.begin(), m_attachedDisks.end(), [&](const auto& entry) {
        return entry.second.PassThrough == PassThrough && wsl::windows::common::string::IsPathComponentEqual(entry.second.Path, Path);
    });
}

void HcsVirtualMachineBackend::CleanupAttachedDisks(std::map<std::uint64_t, AttachedDisk>&& Disks) noexcept
{
    for (const auto& entry : Disks)
    {
        const auto& disk = entry.second;
        if (WI_IsFlagSet(disk.Backend.Flags, wsl::windows::common::disk::DiskStateFlags::AccessGranted))
        {
            try
            {
                schema::RevokeVmAccess(
                    m_vmIdString.c_str(), disk.Path.c_str(), disk.PassThrough ? nullptr : disk.Backend.UserToken.get());
            }
            CATCH_LOG()
        }

        if (WI_IsFlagSet(disk.Backend.Flags, wsl::windows::common::disk::DiskStateFlags::Online))
        {
            try
            {
                wsl::windows::common::disk::BringOnline(disk.Path.c_str(), static_cast<size_t>(disk.Backend.DeviceTimeout.count()));
            }
            CATCH_LOG()
        }
    }
}

VmDiskAttachment HcsVirtualMachineBackend::AttachDisk(const VmDiskRequest& Request)
{
    const auto& path = validation::ValidateDiskSource(Request);
    const bool passThrough = std::holds_alternative<VmPhysicalDiskSource>(Request.Source);
    const auto timeoutMs = static_cast<size_t>(Request.DeviceTimeout.count());
    const auto userToken = Request.UserToken.value_or(m_configuration.Description.Identity.UserToken);
    THROW_HR_IF_MSG(E_UNEXPECTED, !userToken, "UserToken not set for the disk request");

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system);
    THROW_HR_IF(E_BOUNDS, m_nextDiskId == UINT64_MAX);

    // Set scope exit variables to perform cleanup if attaching the disk fails.
    wsl::windows::common::disk::DiskStateFlags diskFlags{};
    wil::unique_hfile backingFile;
    std::optional<VmDiskAttachment> existingAttachment;
    auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] {
        if (WI_IsFlagSet(diskFlags, wsl::windows::common::disk::DiskStateFlags::AccessGranted))
        {
            schema::RevokeVmAccess(m_vmIdString.c_str(), path.c_str(), passThrough ? nullptr : userToken.get());
        }

        if (WI_IsFlagSet(diskFlags, wsl::windows::common::disk::DiskStateFlags::Online))
        {
            wsl::windows::common::disk::BringOnline(path.c_str(), timeoutMs);
        }
    });

    // Failures are reported with the same user-facing message as WslCoreVm::AttachDiskLockHeld.
    const auto wrapAttachFailure = [&](auto&& Routine) {
        try
        {
            Routine();
        }
        catch (...)
        {
            const auto result = wil::ResultFromCaughtException();
            THROW_HR_WITH_USER_ERROR(
                result, wsl::shared::Localization::MessageFailedToAttachDisk(path.c_str(), wsl::windows::common::wslutil::GetSystemErrorString(result)));
        }
    };

    // Check if the disk is already attached.
    //
    // N.B. This runs before reserving a LUN so that a request targeting the LUN of the disk being
    //      reattached is reported as a duplicate, and so that a stale attachment frees its LUN.
    wrapAttachFailure([&] {
        const auto found = FindAttachedDiskLocked(passThrough, path);
        if (found == m_attachedDisks.end())
        {
            return;
        }

        // A user attach must not reuse a VM-managed disk: its LUN may be used for formatting,
        // and detaching it would remove a disk the VM still needs.
        if (passThrough || (Request.UserDisk && !found->second.UserDisk))
        {
            THROW_HR_WITH_USER_ERROR(WSL_E_DISK_ALREADY_ATTACHED, wsl::shared::Localization::MessageDiskAlreadyAttached(path.c_str()));
        }

        // Prevent user from launching a distro vhd after manually mounting it; otherwise, return the attachment of the mounted disk.
        THROW_HR_IF(WSL_E_USER_VHD_ALREADY_ATTACHED, found->second.UserDisk);

        // Check if the attachment is still valid. It could be stale if the backing volume is reattached.
        if (wsl::windows::common::disk::IsBackingVolumeMounted(found->second.Backend.BackingFile.get()))
        {
            existingAttachment = found->second;
            return;
        }

        const auto cleanupResult = schema::RemoveDiskWithAccess(
            m_system.get(),
            m_vmIdString.c_str(),
            found->second.Path.c_str(),
            GetScsiAddress(found->second).Lun,
            found->second.PassThrough ? nullptr : found->second.Backend.UserToken.get(),
            found->second.Backend.Flags,
            static_cast<size_t>(found->second.Backend.DeviceTimeout.count()));

        m_attachedDisks.erase(found);
        THROW_IF_FAILED(cleanupResult);
    });

    if (existingAttachment.has_value())
    {
        cleanup.release();
        return existingAttachment.value();
    }

    const auto lun = ReserveLunLocked(Request.Placement);

    wrapAttachFailure([&] {
        if (passThrough)
        {
            // Grant the VM access to the disk.
            schema::GrantVmWorkerProcessAccessToDisk(m_vmIdString.c_str(), path.c_str(), Request.UserToken ? Request.UserToken->get() : nullptr);
            WI_SetFlag(diskFlags, wsl::windows::common::disk::DiskStateFlags::AccessGranted);

            // Set the disk offline if needed.
            //
            // N.B. The disk handle must be closed prior to adding the disk to the VM.
            if (wsl::windows::common::disk::TakeOffline(path.c_str(), timeoutMs))
            {
                WI_SetFlag(diskFlags, wsl::windows::common::disk::DiskStateFlags::Online);
            }

            // Add the disk to the VM.
            schema::AddPassThroughDiskWithRetry(m_system.get(), path.c_str(), lun, Request.ReadOnly, timeoutMs);
        }
        else
        {
            backingFile = wsl::windows::common::disk::OpenVhdBackingFile(path.c_str(), userToken.get());

            schema::AddVhdWithAccess(m_system.get(), m_vmIdString.c_str(), path.c_str(), lun, Request.ReadOnly, userToken.get(), diskFlags);
        }
    });

    const VmDiskAttachment attachment{
        {m_configuration.Description.Identity, m_nextDiskId}, VmScsiAddress{0, lun}, Request.ReadOnly, Request.UserDisk, path, passThrough};
    m_attachedDisks.emplace(
        attachment.Id.Value,
        AttachedDisk{attachment, {diskFlags, Request.DeviceTimeout, passThrough ? wil::shared_handle{} : userToken, std::move(backingFile)}});
    ++m_nextDiskId;
    cleanup.release();

    WSL_LOG(
        "HcsAttachDiskEnd",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(attachment.Id.Value, "diskId"),
        TraceLoggingValue(GetScsiAddress(attachment).Controller, "controller"),
        TraceLoggingValue(GetScsiAddress(attachment).Lun, "lun"),
        TraceLoggingValue(passThrough, "passThrough"),
        TraceLoggingValue(Request.ReadOnly, "readOnly"));

    return attachment;
}

std::vector<VmDiskAttachment> HcsVirtualMachineBackend::GetAttachedDisks() const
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

void HcsVirtualMachineBackend::DetachDisk(VmDiskId Disk)
{
    WSL_LOG(
        "HcsDetachDiskBegin",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Disk.Value, "diskId"));

    validation::ValidateResourceId(Disk, m_configuration.Description.Identity);

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system);

    // N.B. Unknown disks are reported with the same error as WslCoreVm::DetachDisk.
    const auto disk = m_attachedDisks.find(Disk.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND), disk == m_attachedDisks.end());

    // Detach the disk from the VM and undo the host state changes that were performed to attach it.
    //
    // N.B. Volumes that the guest mounted from this disk must be unmounted by the caller before the
    //      disk is detached, since the guest protocol is not part of the backend.
    auto runAsSelf = wil::run_as_self();
    const auto cleanupResult = schema::RemoveDiskWithAccess(
        m_system.get(),
        m_vmIdString.c_str(),
        disk->second.Path.c_str(),
        GetScsiAddress(disk->second).Lun,
        disk->second.PassThrough ? nullptr : disk->second.Backend.UserToken.get(),
        disk->second.Backend.Flags,
        static_cast<size_t>(disk->second.Backend.DeviceTimeout.count()));

    WSL_LOG(
        "HcsDetachDiskEnd",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Disk.Value, "diskId"),
        TraceLoggingValue(GetScsiAddress(disk->second).Controller, "controller"),
        TraceLoggingValue(GetScsiAddress(disk->second).Lun, "lun"),
        TraceLoggingValue(disk->second.PassThrough, "passThrough"));

    m_attachedDisks.erase(disk);
    THROW_IF_FAILED(cleanupResult);
}

_Requires_lock_held_(m_lock)
void HcsVirtualMachineBackend::CloseGuestDevicesLocked() noexcept
{
    for (const auto& entry : m_fileSystemDevices)
    {
        if (entry.second.Backend.Plan9Server)
        {
            LOG_IF_FAILED(entry.second.Backend.Plan9Server->Teardown());
        }
    }

    // The caller retains the device manager until HCS has finished with its hosts.
    m_fileSystemShares.clear();
    m_fileSystemDevices.clear();
    m_persistentMemoryDevices.clear();
    m_sharedMemoryDevices.clear();
}

VmPersistentMemoryDevice HcsVirtualMachineBackend::AddPersistentMemory(const VmPersistentMemoryRequest& Request)
{
    THROW_HR_IF(E_INVALIDARG, Request.Path.empty());

    // Serialize additions so that the guest enumerates persistent memory devices in the order they
    // were added. The guest names a device after that order (/dev/pmem<index>).
    auto persistentMemoryLock = m_persistentMemoryLock.lock_exclusive();

    std::shared_ptr<GuestDeviceManager> guestDeviceManager;
    HCS_SYSTEM system{};
    HANDLE userToken{};
    VmPersistentMemoryDevice device{};
    {
        auto lock = m_lock.lock_exclusive();
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system || !m_guestDeviceManager || m_state == VmState::Stopped);
        THROW_HR_IF(E_BOUNDS, m_nextDeviceId == UINT64_MAX);
        system = m_system.get();
        guestDeviceManager = m_guestDeviceManager;
        userToken = m_configuration.Description.Identity.UserToken.get();
        THROW_HR_IF_MSG(E_UNEXPECTED, !userToken, "UserToken not set for the VM");

        device.Id = {m_configuration.Description.Identity, m_nextDeviceId++};
        device.Index = m_nextPersistentMemoryIndex;
        device.EffectiveHostPath = Request.Path;
        device.ReadOnly = Request.ReadOnly;
    }

    WSL_LOG(
        "HcsAddPersistentMemoryBegin",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(device.Id.Value, "deviceId"),
        TraceLoggingValue(device.Index, "index"),
        TraceLoggingValue(Request.Path.c_str(), "path"),
        TraceLoggingValue(Request.ReadOnly, "readOnly"));

    // N.B. If this succeeds, the device would need to be removed if a later step fails. HCS does not
    //      support removing persistent memory devices, so a failure leaves the device in place; all
    //      persistent memory devices are added during VM creation, so any failure terminates the VM.
    device.GuestInstanceId = guestDeviceManager->AddVirtioPmemDevice(Request.Path.c_str(), Request.ReadOnly, userToken);

    // The device is now attached, so record it and consume its index before anything that can fail.
    // Otherwise a failure below would leave an attached but untracked device and let the next
    // addition reuse this device's guest name.
    {
        auto lock = m_lock.lock_exclusive();
        THROW_HR_IF(
            HRESULT_FROM_WIN32(ERROR_INVALID_STATE),
            !m_system || m_system.get() != system || m_guestDeviceManager != guestDeviceManager || m_state == VmState::Stopped);
        const auto inserted = m_persistentMemoryDevices.emplace(device.Id.Value, device).second;
        WI_ASSERT(inserted);
    }

    ++m_nextPersistentMemoryIndex;

    WSL_LOG(
        "HcsAddPersistentMemoryEnd",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(device.Id.Value, "deviceId"),
        TraceLoggingValue(device.Index, "index"),
        TraceLoggingValue(device.GuestInstanceId, "instanceId"));

    return device;
}

VmGpuAttachment HcsVirtualMachineBackend::AddGpu(const VmGpuRequest& Request)
{
    THROW_HR_IF(c_notSupported, Request.AssignmentMode != VmGpuAssignmentMode::Mirror);

    const auto disableVgpuSettingsSupported = schema::IsDisableVgpuSettingsSupported();
    VmGpuAttachment attachment{};
    attachment.AssignmentMode = Request.AssignmentMode;
    attachment.VendorExtension = validation::ValidateFeature(Request.VendorExtension, L"GPU vendor extension", true);
    attachment.GdiAccelerationDisabled =
        validation::ValidateFeature(Request.DisableGdiAcceleration, L"GPU GDI acceleration", disableVgpuSettingsSupported);
    attachment.PresentationDisabled =
        validation::ValidateFeature(Request.DisablePresentation, L"GPU presentation", disableVgpuSettingsSupported);

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), m_gpu.has_value());
    THROW_HR_IF(E_BOUNDS, m_nextDeviceId == UINT64_MAX);

    schema::AddMirroredGpu(m_system.get(), attachment.VendorExtension, attachment.GdiAccelerationDisabled, attachment.PresentationDisabled);

    attachment.Id = {m_configuration.Description.Identity, m_nextDeviceId++};
    m_gpu = attachment;

    WSL_LOG(
        "HcsAddGpu",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(attachment.Id.Value, "deviceId"),
        TraceLoggingValue(attachment.VendorExtension, "vendorExtension"),
        TraceLoggingValue(attachment.GdiAccelerationDisabled, "gdiAccelerationDisabled"),
        TraceLoggingValue(attachment.PresentationDisabled, "presentationDisabled"));

    return attachment;
}

VmFileSystemDevice HcsVirtualMachineBackend::CreateFileSystemDevice(const VmFileSystemDeviceRequest& Request)
{
    const auto tag = GetFileSystemDeviceTag(Request.Transport);
    WSL_LOG(
        "HcsCreateFileSystemDeviceBegin",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(tag.c_str(), "tag"));

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system || !m_guestDeviceManager);
    THROW_HR_IF(E_BOUNDS, m_nextDeviceId == UINT64_MAX);
    const auto userToken = Request.UserToken.value_or(m_configuration.Description.Identity.UserToken);
    THROW_HR_IF_MSG(E_UNEXPECTED, !userToken, "UserToken not set for the file system device request");
    auto servingUserToken = userToken;
    if (const auto* transport = std::get_if<VmVirtioFsDevice>(&Request.Transport); transport && transport->Layout == VmVirtioFsLayout::Aggregate)
    {
        servingUserToken = ResolveUserToken({transport->Options.UserToken, userToken});
    }
    // Two devices conflict when the guest would reach them the same way: the same Plan9 socket port,
    // or the same tag. A socket device never conflicts with a tagged one.
    //
    // N.B. This compares the two transports through their addresses rather than visiting both
    //      variants at once, which would require a lambda for every pair of alternatives.
    const auto requestedPort = GetPlan9SocketPort(Request.Transport);
    for (const auto& entry : m_fileSystemDevices)
    {
        const auto existingPort = GetPlan9SocketPort(entry.second.Transport);
        const bool duplicate = requestedPort.has_value() || existingPort.has_value()
                                   ? requestedPort == existingPort
                                   : wsl::shared::string::IsEqual(tag, GetFileSystemDeviceTag(entry.second.Transport), false);
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), duplicate);
    }

    VmFileSystemDevice device{
        {m_configuration.Description.Identity, m_nextDeviceId},
        VmFileSystemDeviceState::Prepared,
        {},
        Request.Transport,
        wsl::windows::common::security::IsTokenElevated(servingUserToken.get())};
    std::wstring mountOptions;
    wil::com_ptr<IPlan9FileSystem> plan9Server;
    std::optional<GUID> guestInstanceId;
    std::optional<GUID> registeredFileSystemClassId;
    auto removeOnFailure = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] {
        if (guestInstanceId.has_value())
        {
            m_guestDeviceManager->RemoveGuestDevice(guestInstanceId.value());
        }
        if (registeredFileSystemClassId.has_value())
        {
            m_guestDeviceManager->RemoveRemoteFileSystem(registeredFileSystemClassId.value(), tag);
        }
        if (plan9Server)
        {
            LOG_IF_FAILED(plan9Server->Teardown());
        }
    });

    std::visit(
        Overloaded{
            [&](const VmVirtioFsDevice& transport) {
                // A single-share device is created from the share that it serves, so device options
                // would never reach the guest.
                THROW_HR_IF_MSG(
                    E_INVALIDARG,
                    transport.Layout == VmVirtioFsLayout::SingleShare &&
                        (!transport.Options.MountOptions.empty() || !!transport.Options.UserToken),
                    "A single-share virtio-fs device takes its options from the share that it serves");

                mountOptions = FormatVirtioFsMountOptions(transport.Options.MountOptions);
                if (transport.Layout == VmVirtioFsLayout::Aggregate)
                {
                    const VirtioFsShareOptions options{.Kind = VirtiofsShareKind_Aggregate};
                    guestInstanceId = m_guestDeviceManager->AddVirtiofsDevice(
                        transport.Tag.c_str(),
                        mountOptions.c_str(),
                        L"",
                        ResolveUserToken({transport.Options.UserToken, userToken}).get(),
                        options);
                    device.State = VmFileSystemDeviceState::Serving;
                }
            },
            [&](const VmPlan9VirtioDevice& transport) {
                THROW_HR_IF(E_INVALIDARG, !transport.ServerFactory);
                plan9Server = transport.ServerFactory(userToken.get());
                THROW_HR_IF(E_UNEXPECTED, !plan9Server);

                m_guestDeviceManager->AddRemoteFileSystem(transport.FileSystemClassId, transport.Tag.c_str(), plan9Server);
                registeredFileSystemClassId = transport.FileSystemClassId;
                guestInstanceId = m_guestDeviceManager->AddNewDevice(transport.DeviceType, plan9Server, transport.Tag.c_str());
                device.State = VmFileSystemDeviceState::Serving;
            },
            [&](const VmPlan9SocketDevice& transport) {
                THROW_HR_IF(E_INVALIDARG, !transport.ServerFactory);
                THROW_HR_IF(E_INVALIDARG, transport.Port.Value == 0);
                plan9Server = transport.ServerFactory(userToken.get());
                THROW_HR_IF(E_UNEXPECTED, !plan9Server);

                auto runAsUser = wil::impersonate_token(userToken.get());
                THROW_IF_FAILED(plan9Server->Init(&m_runtimeId, transport.Port.Value));
                THROW_IF_FAILED(plan9Server->Resume());
                device.State = VmFileSystemDeviceState::Serving;
            },
            [&](const VmPlan9HostedDevice& transport) {
                THROW_HR_IF(E_INVALIDARG, transport.Port.Value == 0);
                device.State = VmFileSystemDeviceState::Serving;
            }},
        Request.Transport);

    device.GuestInstanceId = guestInstanceId;
    const auto inserted =
        m_fileSystemDevices
            .emplace(device.Id.Value, FileSystemDevice{device, {userToken, std::move(mountOptions), std::move(plan9Server)}})
            .second;
    WI_ASSERT(inserted);
    ++m_nextDeviceId;
    removeOnFailure.release();

    WSL_LOG(
        "HcsCreateFileSystemDeviceEnd",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(device.Id.Value, "deviceId"),
        TraceLoggingValue(tag.c_str(), "tag"),
        TraceLoggingValue(device.GuestInstanceId.has_value(), "created"));

    return device;
}

std::optional<VmFileSystemDevice> HcsVirtualMachineBackend::GetFileSystemDevice(const VmFileSystemDevicePredicate& Predicate) const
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

VmFileSystemDevice HcsVirtualMachineBackend::GetFileSystemDeviceStatus(VmDeviceId Device)
{
    validation::ValidateResourceId(Device, m_configuration.Description.Identity);
    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system);
    const auto device = FindFileSystemDeviceLocked(Device);
    if (device->second.Backend.Plan9Server && device->second.Backend.Plan9Server->IsRunning() != S_OK)
    {
        device->second.State = VmFileSystemDeviceState::Unavailable;
    }
    else if (device->second.Backend.Plan9Server)
    {
        device->second.State = VmFileSystemDeviceState::Serving;
    }
    return device->second;
}

HcsVirtualMachineBackend::FileSystemDeviceMap::iterator HcsVirtualMachineBackend::FindFileSystemDeviceLocked(VmDeviceId Device)
{
    const auto device = m_fileSystemDevices.find(Device.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), device == m_fileSystemDevices.end());

    return device;
}

const HcsVirtualMachineBackend::FileSystemShare* HcsVirtualMachineBackend::FindFileSystemShareLocked(
    VmDeviceId Device, const std::wstring& HostPath, const std::wstring& MountOptions, const VmFileSystemShareRequest& Request, HANDLE UserToken) const
{
    for (const auto& entry : m_fileSystemShares)
    {
        const auto& share = entry.second;
        if (share.Device.Value != Device.Value)
        {
            continue;
        }

        const auto& address = std::get<VmVirtioFsShareAddress>(share.GuestAddress);
        const bool nameMatches = Request.Name.empty() || address.ChildName == Request.Name;
        const bool equivalent = nameMatches && share.EffectiveHostPath.native() == HostPath &&
                                share.Backend.MountOptions == MountOptions && share.ReadOnly == Request.ReadOnly &&
                                AreSameTokens(ResolveUserToken({share.Backend.UserToken}).get(), UserToken);
        if (!Request.Name.empty() && address.ChildName == Request.Name)
        {
            THROW_HR_IF_MSG(
                HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS),
                !equivalent,
                "A file system share with this name already exists with a different request");
        }

        if (equivalent)
        {
            return &share;
        }
    }

    return nullptr;
}

std::optional<VmFileSystemShare> HcsVirtualMachineBackend::FindPlan9ShareByNameLocked(
    VmDeviceId Device, const VmFileSystemShareRequest& Request, HANDLE UserToken) const
{
    const auto flags = GetPlan9ShareFlags(Request);
    if (Request.Name.empty())
    {
        return std::nullopt;
    }

    for (const auto& entry : m_fileSystemShares)
    {
        if (entry.second.Device.Value != Device.Value)
        {
            continue;
        }

        const bool match = std::visit(
            Overloaded{
                [](const VmVirtioFsShareAddress&) { return false; },
                [&](const VmPlan9SocketShareAddress& address) { return address.AccessName == Request.Name; },
                [&](const VmPlan9VirtioShareAddress& address) { return address.AccessName == Request.Name; }},
            entry.second.GuestAddress);
        if (match)
        {
            const auto& share = entry.second;
            THROW_HR_IF_MSG(
                HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS),
                share.EffectiveHostPath.native() != Request.HostPath.native() || share.Backend.Plan9Flags != flags ||
                    !AreSameTokens(ResolveUserToken({share.Backend.UserToken}).get(), UserToken),
                "A Plan 9 share with this name already exists with a different request");
            return entry.second;
        }
    }

    return std::nullopt;
}

wil::shared_handle HcsVirtualMachineBackend::ResolveUserToken(const std::vector<wil::shared_handle>& Tokens) const
{
    for (const auto& token : Tokens)
    {
        if (token)
        {
            return token;
        }
    }

    auto userToken = m_configuration.Description.Identity.UserToken;
    THROW_HR_IF_MSG(E_UNEXPECTED, !userToken, "UserToken not set");

    return userToken;
}

std::wstring HcsVirtualMachineBackend::AddPlan9ShareLocked(
    const FileSystemDevice& Device, const VmFileSystemShareRequest& Request, HANDLE UserToken, const std::wstring& HostPath) const
{
    const auto flags = GetPlan9ShareFlags(Request);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !Device.Backend.Plan9Server);

    // Allow the Plan 9 server to create NT symlinks.
    //
    // N.B. This may fail for unelevated users, however symlink creation will
    //      succeed even without this privilege if developer mode is enabled.
    wsl::windows::common::security::EnableTokenPrivilege(UserToken, SE_CREATE_SYMBOLIC_LINK_NAME);

    auto accessName = Request.Name.empty() ? GenerateShareName() : Request.Name;
    auto runAsUser = wil::impersonate_token(UserToken);
    AddPlan9SharePath(Device.Backend.Plan9Server, accessName.c_str(), HostPath.c_str(), static_cast<UINT32>(flags));

    return accessName;
}

_Requires_lock_held_(m_lock)
void HcsVirtualMachineBackend::RemovePlan9ShareLocked(const FileSystemDevice& Device, const std::wstring& AccessName, HANDLE UserToken) const
{
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !Device.Backend.Plan9Server);

    auto runAsUser = wil::impersonate_token(UserToken);
    THROW_IF_FAILED(Device.Backend.Plan9Server->RemoveShare(AccessName.c_str()));
}

VmFileSystemShare HcsVirtualMachineBackend::AddFileSystemShare(VmDeviceId Device, const VmFileSystemShareRequest& Request)
{
    validation::ValidateResourceId(Device, m_configuration.Description.Identity);
    THROW_HR_IF_MSG(E_INVALIDARG, Request.HostPath.empty(), "A host path is required");
    const auto requestUserToken = Request.UserToken.value_or(wil::shared_handle{});

    WSL_LOG(
        "HcsAddFileSystemShareBegin",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"),
        TraceLoggingValue(Request.HostPath.c_str(), "path"),
        TraceLoggingValue(Request.ReadOnly, "readOnly"));

    auto lock = m_lock.lock_exclusive();
    // N.B. A torn-down VM is reported as HCS_E_TERMINATED to match WslCoreVm::AddDrvFsShare.
    THROW_HR_IF(HCS_E_TERMINATED, !m_system || !m_guestDeviceManager);
    THROW_HR_IF(E_BOUNDS, m_nextShareId == std::numeric_limits<std::uint64_t>::max());
    const auto device = FindFileSystemDeviceLocked(Device);
    const auto userToken = ResolveUserToken({requestUserToken, device->second.Backend.UserToken});
    if (!std::holds_alternative<VmVirtioFsDevice>(device->second.Transport))
    {
        if (auto existing = FindPlan9ShareByNameLocked(Device, Request, userToken.get()))
        {
            WSL_LOG(
                "HcsAddFileSystemShareEnd",
                TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
                TraceLoggingValue(Device.Value, "deviceId"),
                TraceLoggingValue(existing->Id.Value, "shareId"),
                TraceLoggingValue(false, "created"));

            return std::move(existing).value();
        }
    }

    // A virtio-fs share resolves to a canonical directory, while a Plan 9 share may be rooted at a
    // prefix such as '\\?' so that the guest can mount arbitrary subpaths below it.
    std::wstring hostPath;
    std::wstring mountOptions;
    std::map<std::wstring, std::wstring> effectiveMountOptions;
    auto shareUserToken = userToken;
    std::optional<VmFileSystemShare> reused;
    VmFileSystemShareAddress guestAddress;
    std::visit(
        Overloaded{
            [&](const VmVirtioFsDevice& transport) {
                const auto* options = std::get_if<VmVirtioFsShareOptions>(&Request.Options);
                THROW_HR_IF_MSG(E_INVALIDARG, !options, "A virtio-fs device requires virtio-fs share options");

                auto shareOptions = options->MountOptions;
                if (Request.ReadOnly)
                {
                    shareOptions[L"ro"] = {};
                }

                effectiveMountOptions = shareOptions;
                mountOptions = FormatVirtioFsMountOptions(shareOptions);

                if (transport.Layout == VmVirtioFsLayout::Aggregate)
                {
                    // An aggregate device reaches every child through the identity declared in its
                    // device options. A share cannot introduce a second one; callers that need
                    // another identity create another device.
                    THROW_HR_IF_MSG(
                        E_INVALIDARG,
                        !!Request.UserToken || !!options->UserToken,
                        "A share of an aggregate virtio-fs device is served under the identity of the device");
                    shareUserToken = ResolveUserToken({transport.Options.UserToken, device->second.Backend.UserToken});
                }
                else
                {
                    THROW_HR_IF_MSG(
                        E_INVALIDARG, !Request.Name.empty(), "A single-share virtio-fs device does not accept a share name");
                    if (options->UserToken)
                    {
                        shareUserToken = ResolveUserToken({options->UserToken, userToken});
                    }
                    else
                    {
                        shareUserToken = userToken;
                    }
                }

                {
                    const auto runAsUser = wil::impersonate_token(shareUserToken.get());
                    hostPath = NormalizeSharePath(Request.HostPath);
                }

                // Repeating a request for the same path and options reuses the existing share so that
                // multiple guest mounts of one host directory are backed by a single virtio-fs share.
                if (const auto* existing =
                        FindFileSystemShareLocked(Device, hostPath, mountOptions, Request, ResolveUserToken({shareUserToken}).get()))
                {
                    reused = *existing;
                    return;
                }

                std::optional<std::wstring> childName;
                if (transport.Layout == VmVirtioFsLayout::Aggregate)
                {
                    childName = Request.Name.empty() ? GenerateShareName() : Request.Name;
                    m_guestDeviceManager->AddVirtiofsChild(
                        device->second.GuestInstanceId.value(), childName->c_str(), mountOptions.c_str(), hostPath.c_str());
                }
                else
                {
                    // A single-share device is the share, so it is created on first use and cannot be shared further.
                    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), device->second.GuestInstanceId.has_value());
                    device->second.GuestInstanceId = m_guestDeviceManager->AddVirtiofsDevice(
                        transport.Tag.c_str(),
                        mountOptions.c_str(),
                        hostPath.c_str(),
                        ResolveUserToken({options->UserToken, userToken}).get());
                    device->second.Elevated = wsl::windows::common::security::IsTokenElevated(shareUserToken.get());
                }

                device->second.State = VmFileSystemDeviceState::Serving;
                guestAddress = VmVirtioFsShareAddress{transport.Tag, std::move(childName)};
            },
            [&](const VmPlan9SocketDevice& transport) {
                hostPath = Request.HostPath.native();
                guestAddress =
                    VmPlan9SocketShareAddress{transport.Port, AddPlan9ShareLocked(device->second, Request, userToken.get(), hostPath)};
            },
            [&](const VmPlan9HostedDevice& transport) {
                hostPath = Request.HostPath.native();
                const auto flags = GetPlan9ShareFlags(Request);
                const auto accessName = Request.Name.empty() ? GenerateShareName() : Request.Name;
                schema::AddPlan9Share(
                    m_system.get(),
                    accessName.c_str(),
                    accessName.c_str(),
                    hostPath.c_str(),
                    transport.Port.Value,
                    flags,
                    WI_IsFlagSet(flags, schema::Plan9ShareFlags::UseShareRootIdentity) ? userToken.get() : nullptr);
                guestAddress = VmPlan9SocketShareAddress{transport.Port, accessName};
            },
            [&](const VmPlan9VirtioDevice& transport) {
                hostPath = Request.HostPath.native();
                guestAddress =
                    VmPlan9VirtioShareAddress{transport.Tag, AddPlan9ShareLocked(device->second, Request, userToken.get(), hostPath)};
            }},
        device->second.Transport);

    if (reused.has_value())
    {
        WSL_LOG(
            "HcsAddFileSystemShareEnd",
            TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
            TraceLoggingValue(Device.Value, "deviceId"),
            TraceLoggingValue(reused->Id.Value, "shareId"),
            TraceLoggingValue(false, "created"));

        return reused.value();
    }

    VmFileSystemShare share{};
    share.Id = VmShareId{m_configuration.Description.Identity, m_nextShareId};
    share.Device = Device;
    share.GuestAddress = std::move(guestAddress);
    share.EffectiveHostPath = hostPath;
    share.MountOptions = std::move(effectiveMountOptions);
    share.Elevated = wsl::windows::common::security::IsTokenElevated(shareUserToken.get());
    share.ReadOnly = Request.ReadOnly;

    const auto plan9Flags = std::holds_alternative<VmVirtioFsDevice>(device->second.Transport) ? schema::Plan9ShareFlags::None
                                                                                               : GetPlan9ShareFlags(Request);
    const auto inserted =
        m_fileSystemShares
            .emplace(share.Id.Value, FileSystemShare{share, std::move(mountOptions), plan9Flags, std::move(shareUserToken)})
            .second;
    WI_ASSERT(inserted);
    ++m_nextShareId;

    WSL_LOG(
        "HcsAddFileSystemShareEnd",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"),
        TraceLoggingValue(share.Id.Value, "shareId"),
        TraceLoggingValue(true, "created"));

    return share;
}

std::optional<VmFileSystemShare> HcsVirtualMachineBackend::GetFileSystemShare(const VmFileSystemSharePredicate& Predicate) const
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

void HcsVirtualMachineBackend::RemoveFileSystemShare(VmShareId Share)
{
    WSL_LOG(
        "HcsRemoveFileSystemShareBegin",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Share.Value, "shareId"));

    validation::ValidateResourceId(Share, m_configuration.Description.Identity);

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system || !m_guestDeviceManager);
    const auto share = m_fileSystemShares.find(Share.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), share == m_fileSystemShares.end());
    const auto device = m_fileSystemDevices.find(share->second.Device.Value);
    THROW_HR_IF(E_UNEXPECTED, device == m_fileSystemDevices.end());

    // A Plan 9 share is removed under the identity that added it, matching AddPlan9ShareLocked.
    HANDLE userToken = share->second.Backend.UserToken ? share->second.Backend.UserToken.get()
                                                       : m_configuration.Description.Identity.UserToken.get();
    THROW_HR_IF_MSG(E_UNEXPECTED, !userToken, "UserToken not set for the file system share");

    // A Plan 9 device serves each of its shares by name, so removing one leaves the device serving
    // the others. A virtio-fs share is either a child of an aggregate device or the device itself.
    std::visit(
        Overloaded{
            [&](const VmVirtioFsDevice& transport) {
                THROW_HR_IF(E_UNEXPECTED, !device->second.GuestInstanceId.has_value());

                const auto& guestAddress = std::get<VmVirtioFsShareAddress>(share->second.GuestAddress);
                if (transport.Layout == VmVirtioFsLayout::Aggregate)
                {
                    THROW_HR_IF(E_UNEXPECTED, !guestAddress.ChildName.has_value());
                    m_guestDeviceManager->RemoveVirtiofsChild(device->second.GuestInstanceId.value(), guestAddress.ChildName->c_str());
                }
                else
                {
                    THROW_HR_IF(E_UNEXPECTED, guestAddress.ChildName.has_value());
                    m_guestDeviceManager->RemoveGuestDevice(device->second.GuestInstanceId.value());
                    device->second.GuestInstanceId.reset();
                    device->second.State = VmFileSystemDeviceState::Prepared;
                    device->second.Elevated = wsl::windows::common::security::IsTokenElevated(device->second.Backend.UserToken.get());
                }
            },
            [&](const VmPlan9SocketDevice&) {
                const auto& guestAddress = std::get<VmPlan9SocketShareAddress>(share->second.GuestAddress);
                RemovePlan9ShareLocked(device->second, guestAddress.AccessName, userToken);
            },
            [&](const VmPlan9HostedDevice& transport) {
                const auto& guestAddress = std::get<VmPlan9SocketShareAddress>(share->second.GuestAddress);
                schema::RemovePlan9Share(m_system.get(), guestAddress.AccessName.c_str(), transport.Port.Value);
            },
            [&](const VmPlan9VirtioDevice&) {
                const auto& guestAddress = std::get<VmPlan9VirtioShareAddress>(share->second.GuestAddress);
                RemovePlan9ShareLocked(device->second, guestAddress.AccessName, userToken);
            }},
        device->second.Transport);

    WSL_LOG(
        "HcsRemoveFileSystemShareEnd",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Share.Value, "shareId"),
        TraceLoggingValue(device->second.Id.Value, "deviceId"),
        TraceLoggingValue(GetFileSystemDeviceTag(device->second.Transport).c_str(), "tag"));

    m_fileSystemShares.erase(share);
}

VmSharedMemoryDevice HcsVirtualMachineBackend::AddSharedMemory(const VmSharedMemoryRequest& Request)
{
    THROW_HR_IF(
        E_INVALIDARG,
        Request.Tag.empty() || Request.Path.empty() || Request.SizeBytes == 0 || (Request.SizeBytes % c_mib) != 0 ||
            (Request.SizeBytes / c_mib) > UINT32_MAX);

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system || !m_guestDeviceManager);
    THROW_HR_IF(E_BOUNDS, m_nextDeviceId == UINT64_MAX);
    HANDLE userToken = Request.UserToken ? Request.UserToken->get() : m_configuration.Description.Identity.UserToken.get();
    THROW_HR_IF_MSG(E_UNEXPECTED, !userToken, "UserToken not set for the shared memory request");

    for (const auto& entry : m_sharedMemoryDevices)
    {
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), wsl::shared::string::IsEqual(entry.second.Tag, Request.Tag, false));
    }

    VmSharedMemoryDevice device{};
    device.Id = {m_configuration.Description.Identity, m_nextDeviceId};
    device.Tag = Request.Tag;
    device.ObjectPath = std::format(L"WSL\\{}\\{}", m_vmIdString, Request.Path);
    device.SizeBytes = Request.SizeBytes;
    device.GuestInstanceId = m_guestDeviceManager->AddSharedMemoryDevice(
        Request.Tag.c_str(), Request.Path.c_str(), static_cast<UINT32>(Request.SizeBytes / c_mib), userToken);
    auto removeOnFailure =
        wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] { m_guestDeviceManager->RemoveGuestDevice(device.GuestInstanceId); });
    const auto inserted = m_sharedMemoryDevices.emplace(device.Id.Value, device).second;
    WI_ASSERT(inserted);
    ++m_nextDeviceId;
    removeOnFailure.release();
    return device;
}

void HcsVirtualMachineBackend::ConfigureGuestDma(const VmGuestDmaRequest& Request)
{
    THROW_HR_IF(E_INVALIDARG, Request.BaseAddress == 0 || Request.SizeBytes == 0);
    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system || !m_guestDeviceManager);
    m_guestDeviceManager->SetSwiotlb(Request.BaseAddress, Request.SizeBytes);
}

void HcsVirtualMachineBackend::RemoveDevice(VmDeviceId Device)
{
    validation::ValidateResourceId(Device, m_configuration.Description.Identity);
    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system || !m_guestDeviceManager);

    if (const auto sharedMemory = m_sharedMemoryDevices.find(Device.Value); sharedMemory != m_sharedMemoryDevices.end())
    {
        m_guestDeviceManager->RemoveGuestDevice(sharedMemory->second.GuestInstanceId);
        m_sharedMemoryDevices.erase(sharedMemory);
        return;
    }

    if ((m_gpu && m_gpu->Id.Value == Device.Value) || m_persistentMemoryDevices.contains(Device.Value) ||
        m_networkAdapters.contains(Device.Value))
    {
        THROW_HR(c_notSupported);
    }

    const auto device = m_fileSystemDevices.find(Device.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), device == m_fileSystemDevices.end());
    // Callback-created virtio Plan 9 instances are owned for the VM lifetime.
    THROW_HR_IF(c_notSupported, std::holds_alternative<VmPlan9VirtioDevice>(device->second.Transport));
    const auto hasShares =
        std::ranges::any_of(m_fileSystemShares, [&](const auto& entry) { return entry.second.Device.Value == Device.Value; });
    const bool unavailablePlan9 = device->second.State == VmFileSystemDeviceState::Unavailable &&
                                  std::holds_alternative<VmPlan9SocketDevice>(device->second.Transport);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_BUSY), hasShares && !unavailablePlan9);

    if (unavailablePlan9)
    {
        std::erase_if(m_fileSystemShares, [&](const auto& entry) { return entry.second.Device.Value == Device.Value; });
    }

    std::visit(
        Overloaded{
            [&](const VmVirtioFsDevice&) {
                if (device->second.GuestInstanceId)
                {
                    m_guestDeviceManager->RemoveGuestDevice(device->second.GuestInstanceId.value());
                }
            },
            [](const VmPlan9VirtioDevice&) { THROW_HR(c_notSupported); },
            [&](const VmPlan9SocketDevice&) {
                if (device->second.Backend.Plan9Server)
                {
                    if (unavailablePlan9)
                    {
                        LOG_IF_FAILED(device->second.Backend.Plan9Server->Teardown());
                    }
                    else
                    {
                        THROW_IF_FAILED(device->second.Backend.Plan9Server->Teardown());
                    }
                }
            },
            [&](const VmPlan9HostedDevice&) {}},
        device->second.Transport);
    m_fileSystemDevices.erase(device);
}

std::map<std::uint64_t, HcsVirtualMachineBackend::NetworkAdapter>::iterator HcsVirtualMachineBackend::FindNetworkAdapterLocked(VmDeviceId Device)
{
    validation::ValidateResourceId(Device, m_configuration.Description.Identity);
    const auto adapter = m_networkAdapters.find(Device.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), adapter == m_networkAdapters.end());
    return adapter;
}

wil::com_ptr<IWslVirtioNetDevice> HcsVirtualMachineBackend::GetUserModeNatDeviceLocked(VmDeviceId Device) const
{
    validation::ValidateResourceId(Device, m_configuration.Description.Identity);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system || !m_guestDeviceManager);
    const auto adapter = m_networkAdapters.find(Device.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), adapter == m_networkAdapters.end());

    // A host endpoint network is served by the host network stack, which owns port forwarding, virtual
    // addresses and name resolution for the adapter. Only a user-mode NAT exposes them to the backend.
    THROW_HR_IF_MSG(
        c_notSupported,
        !std::holds_alternative<VmUserModeNatNetwork>(adapter->second.EffectiveConfiguration),
        "The adapter is not served by a user-mode NAT");

    auto device = m_guestDeviceManager->GetVirtioNetDevice(adapter->second.Tag.c_str());
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), !device);
    return device;
}

VmNetworkAttachment HcsVirtualMachineBackend::AddNetworkAdapter(const VmNetworkAdapterRequest& Request)
{
    WSL_LOG(
        "HcsAddNetworkAdapterBegin",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Request.Tag.c_str(), "tag"));

    THROW_HR_IF_MSG(E_INVALIDARG, Request.Tag.empty(), "A network adapter requires a tag");

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system || !m_guestDeviceManager);

    const auto* requestedHostEndpoint = std::get_if<VmHostEndpointNetwork>(&Request.Configuration);
    if (requestedHostEndpoint != nullptr)
    {
        THROW_HR_IF(E_INVALIDARG, IsEqualGUID(requestedHostEndpoint->EndpointId, GUID_NULL) || IsEqualGUID(requestedHostEndpoint->InstanceId, GUID_NULL));
    }

    for (const auto& [_, adapter] : m_networkAdapters)
    {
        bool duplicate = adapter.Tag == Request.Tag;
        if (requestedHostEndpoint != nullptr)
        {
            const auto* existingHostEndpoint = std::get_if<VmHostEndpointNetwork>(&adapter.EffectiveConfiguration);
            duplicate = duplicate || (existingHostEndpoint != nullptr &&
                                      (IsEqualGUID(existingHostEndpoint->EndpointId, requestedHostEndpoint->EndpointId) ||
                                       IsEqualGUID(existingHostEndpoint->InstanceId, requestedHostEndpoint->InstanceId)));
        }

        THROW_HR_IF_MSG(E_INVALIDARG, duplicate, "A network adapter with this tag, endpoint ID, or instance ID already exists");
    }

    THROW_HR_IF(E_BOUNDS, m_nextDeviceId == std::numeric_limits<std::uint64_t>::max());

    VmNetworkAttachment attachment{};
    attachment.Id = VmDeviceId{m_configuration.Description.Identity, m_nextDeviceId};
    attachment.Tag = Request.Tag;
    attachment.EffectiveConfiguration = Request.Configuration;

    // A host endpoint is attached to the running compute system as a network adapter, while a
    // user-mode NAT reaches the guest through a virtio-net device served by the device host.
    std::wstring resourcePath;
    auto rollback = wil::scope_exit([&] {
        try
        {
            if (!resourcePath.empty())
            {
                const auto& configuration = std::get<VmHostEndpointNetwork>(attachment.EffectiveConfiguration);
                schema::ModifyNetworkAdapter(
                    m_system.get(),
                    resourcePath.c_str(),
                    schema::ModifyRequestType::Remove,
                    configuration.EndpointId,
                    configuration.InstanceId,
                    configuration.MacAddress);
            }
            else if (attachment.GuestInstanceId.has_value())
            {
                m_guestDeviceManager->RemoveGuestDevice(attachment.GuestInstanceId.value());
            }
        }
        CATCH_LOG();
    });

    std::visit(
        Overloaded{
            [&](const VmHostEndpointNetwork& configuration) {
                resourcePath = wsl::core::networking::c_networkAdapterPrefix +
                               wsl::shared::string::GuidToString<wchar_t>(configuration.InstanceId);
                schema::ModifyNetworkAdapter(
                    m_system.get(),
                    resourcePath.c_str(),
                    schema::ModifyRequestType::Add,
                    configuration.EndpointId,
                    configuration.InstanceId,
                    configuration.MacAddress,
                    true);
                attachment.GuestInstanceId = configuration.InstanceId;
            },
            [&](const VmUserModeNatNetwork& configuration) {
                attachment.GuestInstanceId = m_guestDeviceManager->AddVirtioNetDevice(
                    Request.Tag.c_str(),
                    configuration.Configuration,
                    configuration.Nameservers,
                    m_configuration.Description.Identity.UserToken.get());
            }},
        Request.Configuration);

    const auto inserted = m_networkAdapters.emplace(attachment.Id.Value, NetworkAdapter{attachment, resourcePath}).second;
    WI_ASSERT(inserted);
    ++m_nextDeviceId;
    m_configuration.Description.NetworkAdapters[Request.Tag] = attachment;
    rollback.release();

    WSL_LOG(
        "HcsAddNetworkAdapterEnd",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Request.Tag.c_str(), "tag"),
        TraceLoggingValue(attachment.Id.Value, "deviceId"),
        TraceLoggingValue(true, "created"));

    return attachment;
}

void HcsVirtualMachineBackend::UpdateNetworkAdapter(VmDeviceId Device, const VmNetworkConfiguration& Configuration)
{
    WSL_LOG(
        "HcsUpdateNetworkAdapterBegin",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"));

    // A user-mode NAT can be reconfigured in place; a host endpoint is reconfigured on the host and
    // has to be removed and added again to change the endpoint the adapter is bound to.
    const auto* configuration = std::get_if<VmUserModeNatNetwork>(&Configuration);
    THROW_HR_IF_MSG(c_notSupported, !configuration, "A host endpoint adapter cannot be updated in place");

    auto lock = m_lock.lock_exclusive();
    auto adapter = FindNetworkAdapterLocked(Device);
    auto device = GetUserModeNatDeviceLocked(Device);
    IpAddress emptyNameserver{};
    auto* nameservers = configuration->Nameservers.empty() ? &emptyNameserver : const_cast<IpAddress*>(configuration->Nameservers.data());
    THROW_IF_FAILED(device->Update(
        const_cast<WslVirtioNetConfig*>(&configuration->Configuration), gsl::narrow_cast<UINT32>(configuration->Nameservers.size()), nameservers));

    adapter->second.EffectiveConfiguration = Configuration;
    m_configuration.Description.NetworkAdapters[adapter->second.Tag] = adapter->second;

    WSL_LOG(
        "HcsUpdateNetworkAdapterEnd",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"));
}

void HcsVirtualMachineBackend::RemoveNetworkAdapterLocked(std::map<std::uint64_t, NetworkAdapter>::iterator Adapter)
{
    const auto& attachment = Adapter->second;
    std::visit(
        Overloaded{
            [&](const VmHostEndpointNetwork& configuration) {
                schema::ModifyNetworkAdapter(
                    m_system.get(),
                    Adapter->second.Backend.ResourcePath.c_str(),
                    schema::ModifyRequestType::Remove,
                    configuration.EndpointId,
                    configuration.InstanceId,
                    configuration.MacAddress);
            },
            [&](const VmUserModeNatNetwork&) {
                // Tearing down the relay is best effort: the device is removed either way, and a
                // device host that already exited has released the ports with it.
                if (auto device = m_guestDeviceManager->GetVirtioNetDevice(attachment.Tag.c_str()))
                {
                    LOG_IF_FAILED(device->Teardown());
                }

                if (attachment.GuestInstanceId.has_value())
                {
                    m_guestDeviceManager->RemoveGuestDevice(attachment.GuestInstanceId.value());
                }
            }},
        attachment.EffectiveConfiguration);

    // The bindings were served by the adapter that is going away, so they no longer exist.
    std::erase_if(m_portBindings, [&](const auto& entry) { return entry.second.Device.Value == attachment.Id.Value; });
    m_configuration.Description.NetworkAdapters.erase(attachment.Tag);
    m_networkAdapters.erase(Adapter);
}

void HcsVirtualMachineBackend::RemoveNetworkAdapter(VmDeviceId Device)
{
    WSL_LOG(
        "HcsRemoveNetworkAdapterBegin",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"));

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_system || !m_guestDeviceManager);
    RemoveNetworkAdapterLocked(FindNetworkAdapterLocked(Device));

    WSL_LOG(
        "HcsRemoveNetworkAdapterEnd",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"));
}

void HcsVirtualMachineBackend::CloseNetworkAdaptersLocked() noexcept
{
    WSL_LOG(
        "HcsCloseNetworkAdapters",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(m_networkAdapters.size(), "adapterCount"));

    // The compute system is going away with its adapters, so only the device host relays, which
    // outlive it, have to be torn down.
    for (const auto& entry : m_networkAdapters)
    {
        if (std::holds_alternative<VmUserModeNatNetwork>(entry.second.EffectiveConfiguration) && m_guestDeviceManager)
        {
            try
            {
                if (auto device = m_guestDeviceManager->GetVirtioNetDevice(entry.second.Tag.c_str()))
                {
                    LOG_IF_FAILED(device->Teardown());
                }
            }
            CATCH_LOG();
        }
    }

    m_portBindings.clear();
    m_networkAdapters.clear();
}

VmPortBinding HcsVirtualMachineBackend::BindPort(VmDeviceId Device, const VmPortBindingRequest& Request)
{
    THROW_HR_IF(E_INVALIDARG, Request.GuestPort == 0);
    THROW_HR_IF(E_INVALIDARG, Request.Protocol != TransportProtocol_Tcp && Request.Protocol != TransportProtocol_Udp);
    THROW_HR_IF_MSG(c_notSupported, Request.ListenScopeId != 0, "HCS user-mode NAT does not support scoped listen addresses");
    const auto& listenAddress = Request.ListenAddress;

    WSL_LOG(
        "HcsBindPortBegin",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"),
        TraceLoggingValue(
            wsl::windows::common::string::IpAddressToWstring(Request.ListenAddress, Request.ListenScopeId).c_str(),
            "listenAddress"),
        TraceLoggingValue(Request.GuestPort, "guestPort"));

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(E_BOUNDS, m_nextPortBindingId == std::numeric_limits<std::uint64_t>::max());
    auto adapter = FindNetworkAdapterLocked(Device);
    auto device = GetUserModeNatDeviceLocked(Device);

    auto listen = listenAddress;
    UINT16 hostPort = 0;
    THROW_IF_FAILED(device->BindPort(Request.Protocol, &listen, Request.HostPort, Request.GuestPort, &hostPort));

    VmPortBinding binding{};
    binding.Id = VmPortBindingId{m_configuration.Description.Identity, m_nextPortBindingId};
    binding.Device = Device;
    binding.Protocol = Request.Protocol;
    binding.EffectiveListenAddress = Request.ListenAddress;
    binding.EffectiveListenScopeId = Request.ListenScopeId;
    binding.EffectiveHostPort = hostPort;
    binding.GuestPort = Request.GuestPort;
    // A zero listen port asks the relay to allocate one, so report the port it actually listens on.

    const auto inserted = m_portBindings.emplace(binding.Id.Value, binding).second;
    WI_ASSERT(inserted);
    ++m_nextPortBindingId;

    WSL_LOG(
        "HcsBindPortEnd",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"),
        TraceLoggingValue(binding.Id.Value, "bindingId"),
        TraceLoggingValue(
            wsl::windows::common::string::IpAddressToWstring(binding.EffectiveListenAddress, binding.EffectiveListenScopeId).c_str(),
            "listenAddress"),
        TraceLoggingValue(hostPort, "hostPort"));

    return binding;
}

void HcsVirtualMachineBackend::UnbindPort(VmPortBindingId Binding)
{
    WSL_LOG(
        "HcsUnbindPortBegin",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Binding.Value, "bindingId"));

    validation::ValidateResourceId(Binding, m_configuration.Description.Identity);

    auto lock = m_lock.lock_exclusive();
    const auto binding = m_portBindings.find(Binding.Value);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), binding == m_portBindings.end());
    auto device = GetUserModeNatDeviceLocked(binding->second.Device);

    // The relay tracks a binding by the guest port it forwards to, per protocol and address family.
    THROW_IF_FAILED(device->UnbindPort(binding->second.Protocol, binding->second.EffectiveListenAddress.family, binding->second.GuestPort));

    m_portBindings.erase(binding);

    WSL_LOG(
        "HcsUnbindPortEnd",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Binding.Value, "bindingId"));
}

IpAddress HcsVirtualMachineBackend::CreateVirtualAddress(VmDeviceId Device, const IpAddress& Destination)
{
    WSL_LOG(
        "HcsCreateVirtualAddressBegin",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"),
        TraceLoggingValue(wsl::windows::common::string::IpAddressToWstring(Destination).c_str(), "destination"));

    auto lock = m_lock.lock_exclusive();
    auto device = GetUserModeNatDeviceLocked(Device);

    auto destination = Destination;
    IpAddress virtualAddress{};
    THROW_IF_FAILED(device->CreateVirtualAddress(&destination, &virtualAddress));

    WSL_LOG(
        "HcsCreateVirtualAddressEnd",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"),
        TraceLoggingValue(wsl::windows::common::string::IpAddressToWstring(virtualAddress).c_str(), "virtualAddress"));

    return virtualAddress;
}

void HcsVirtualMachineBackend::CreateDnsRecord(VmDeviceId Device, const VmDnsRecord& Record)
{
    THROW_HR_IF_MSG(E_INVALIDARG, Record.Name.empty(), "A DNS record requires a name");
    THROW_HR_IF_MSG(c_notSupported, Record.Type != DnsRecordType_A, "Only A records are supported");
    THROW_HR_IF(E_INVALIDARG, Record.Address.family != IpAddressFamily_V4);
    const auto address = wsl::windows::common::string::IpAddressToString(Record.Address);

    WSL_LOG(
        "HcsCreateDnsRecordBegin",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"),
        TraceLoggingValue(Record.Name.c_str(), "name"),
        TraceLoggingValue(address.c_str(), "address"));

    auto lock = m_lock.lock_exclusive();
    auto device = GetUserModeNatDeviceLocked(Device);
    THROW_IF_FAILED(device->CreateDNSRecord(Record.Type, Record.Name.c_str(), address.c_str()));

    WSL_LOG(
        "HcsCreateDnsRecordEnd",
        TraceLoggingValue(m_configuration.Description.Identity.VmId, "vmId"),
        TraceLoggingValue(Device.Value, "deviceId"),
        TraceLoggingValue(Record.Name.c_str(), "name"));
}

void CALLBACK HcsVirtualMachineBackend::OnSystemEvent(HCS_EVENT* Event, void* Context) noexcept
try
{
    auto* backend = static_cast<HcsVirtualMachineBackend*>(Context);
    if (Event->Type == HcsEventSystemCrashInitiated || Event->Type == HcsEventSystemCrashReport)
    {
        backend->OnCrash(Event->EventData);
    }
    else if (Event->Type == HcsEventSystemExited || Event->Type == HcsEventServiceDisconnect)
    {
        backend->OnExit(Event);
    }
}
CATCH_LOG();

void HcsVirtualMachineBackend::OnCrash(PCWSTR Details)
{
    auto lock = m_crashInformationLock.lock_exclusive();
    if (m_vmCrashLogCaptured && m_vmSavedStateCaptured)
    {
        return;
    }

    auto signalCrash = wil::scope_exit([&] { m_vmCrashEvent.SetEvent(); });
    WSL_LOG("GuestCrash", TraceLoggingValue(Details, "Data"));
    const auto crashInformation = wsl::shared::FromJson<wsl::windows::common::hcs::CrashReport>(Details);

    if (!m_vmSavedStateCaptured && m_crashCapture && m_crashCapture->SavedStateFolder && m_vmSavedStateFile &&
        crashInformation.GuestCrashSaveInfo && crashInformation.GuestCrashSaveInfo->SaveStateFile)
    {
        schema::EnforceVmSavedStateFileLimit(
            m_crashCapture->SavedStateFolder.value(),
            static_cast<size_t>(m_crashCapture->MaxSavedStateCount) + 1,
            m_configuration.Description.Identity.UserToken.get());
        m_vmSavedStateCaptured = true;
    }

    if (!m_vmCrashLogCaptured && m_crashCapture && m_vmCrashLogFile && !crashInformation.CrashLog.empty())
    {
        schema::WriteVmCrashLog(
            m_vmCrashLogFile.value(),
            m_crashCapture->MaxCrashLogCount,
            m_configuration.Description.Identity.UserToken.get(),
            crashInformation.CrashLog);
        m_vmCrashLogCaptured = true;
    }
}

void HcsVirtualMachineBackend::OnExit(const HCS_EVENT* Event)
{
    if (m_exitReported.exchange(true))
    {
        return;
    }

    VmTerminationInformation information;
    // Publish termination even if the HCS exit payload cannot be parsed.
    auto completeExit = wil::scope_exit([&] {
        {
            auto lock = m_lock.lock_exclusive();
            m_state = VmState::Stopped;
        }

        {
            auto terminationInformationLock = m_terminationInformationLock.lock_exclusive();
            m_terminationInformation = std::move(information);
            m_exitEvent.SetEvent();
        }

        // An exit without a prior termination request must cancel pending operations.
        if (!m_terminatingEvent.is_signaled())
        {
            WSL_LOG("AbnormalVmExit", TraceLoggingValue(Event->EventData, "Details"));
            m_terminatingEvent.SetEvent();
        }

        NotifyTerminated(m_configuration.Description.Identity);
    });

    if (Event->EventData != nullptr)
    {
        information.Details = Event->EventData;
        if (Event->Type == HcsEventSystemExited)
        {
            const auto exitStatus = wsl::shared::FromJson<schema::SystemExitStatus>(Event->EventData);
            if (exitStatus.ExitType.has_value())
            {
                switch (exitStatus.ExitType.value())
                {
                case schema::NotificationType::ForcedExit:
                case schema::NotificationType::GracefulExit:
                    information.Reason = VmTerminationReason::Shutdown;
                    break;
                case schema::NotificationType::UnexpectedExit:
                    information.Reason = VmTerminationReason::Crashed;
                    break;
                default:
                    break;
                }
            }
        }
    }
}
