/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    HcsVirtualMachine.cpp

Abstract:

    Implementation of IWSLCVirtualMachine - represents a single HCS-based VM instance.

--*/

#include "HcsVirtualMachine.h"
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include "hcs_schema.h"
#include "ConsommeNetworking.h"
#include "NatNetworking.h"
#include "wslsecurity.h"
#include "wslutil.h"
#include "lxinitshared.h"
#include "DnsResolver.h"
#include "string.hpp"
#include "SecurityAudit.h"
#include "ExecutionContext.h"
#include "securityaudit/ProcessExecutionAuditFormatter.h"
#include "SocketChannel.h"
#include "message.h"

using namespace wsl::windows::common;
using helpers::WindowsBuildNumbers;
using wsl::windows::service::wslc::HcsVirtualMachine;

constexpr auto MAX_VM_CRASH_FILES = 3;
namespace {

SOCKADDR_INET CreateListenAddress(LPCSTR Address, uint16_t HostPort)
{
    auto listenAddr = wsl::windows::common::string::StringToSockAddrInet(wsl::shared::string::MultiByteToWide(Address));

    if (listenAddr.si_family == AF_INET)
    {
        listenAddr.Ipv4.sin_port = HostPort;
    }
    else if (listenAddr.si_family == AF_INET6)
    {
        listenAddr.Ipv6.sin6_port = HostPort;
    }
    else
    {
        THROW_HR_MSG(E_INVALIDARG, "Unsupported address family: %d", listenAddr.si_family);
    }

    return listenAddr;
}

// Replace any character outside the conservative ASCII allowlist with '_' so the
// result is safe to use as the HCS HostingProcessNameSuffix (which becomes the
// vmmem-XXX process name visible in Task Manager and parsed by various tooling).
std::wstring SanitizeHostingProcessNameSuffix(std::wstring_view name)
{
    constexpr std::wstring_view c_allowed = L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::wstring sanitized{name};
    for (auto& c : sanitized)
    {
        if (c_allowed.find(c) == std::wstring_view::npos)
        {
            c = L'_';
        }
    }

    return sanitized;
}

} // namespace

HcsVirtualMachine::HcsVirtualMachine(_In_ const WSLCSessionSettings* Settings)
{
    THROW_HR_IF(E_POINTER, Settings == nullptr);

    // Store the user token.
    m_userToken = wil::shared_handle{wsl::windows::common::security::GetUserToken(TokenImpersonation).release()};
    m_crashDumpFolder = GetCrashDumpFolder();

    std::unique_lock lock(m_lock);

    THROW_IF_FAILED(CoCreateGuid(&m_vmId));
    m_vmIdString = wsl::shared::string::GuidToString<wchar_t>(m_vmId, wsl::shared::string::GuidToStringFlags::Uppercase);
    m_featureFlags = Settings->FeatureFlags;
    m_networkingMode = Settings->NetworkingMode;
    m_hostLoopback = Settings->HostLoopback ? Settings->HostLoopback : "";
    m_bootTimeoutMs = Settings->BootTimeoutMs;

    // Build HCS settings
    hcs::ComputeSystem systemSettings{};
    systemSettings.Owner = Settings->DisplayName ? Settings->DisplayName : L"WSLC";
    systemSettings.ShouldTerminateOnLastHandleClosed = true;

    // Determine which schema version to use based on the Windows version. Windows 10 does not support
    // newer schema versions and some features may be disabled as a result.
    if (wsl::windows::common::helpers::IsWindows11OrAbove())
    {
        systemSettings.SchemaVersion.Major = 2;
        systemSettings.SchemaVersion.Minor = 7;
    }
    else
    {
        systemSettings.SchemaVersion.Major = 2;
        systemSettings.SchemaVersion.Minor = 3;
    }

    hcs::VirtualMachine vmSettings{};
    vmSettings.StopOnReset = true;
    vmSettings.Chipset.UseUtc = true;

    // Ensure the 2MB granularity enforced by HCS.
    vmSettings.ComputeTopology.Memory.SizeInMB = Settings->MemoryMb & ~0x1;
    vmSettings.ComputeTopology.Memory.AllowOvercommit = true;
    vmSettings.ComputeTopology.Memory.EnableDeferredCommit = true;
    vmSettings.ComputeTopology.Memory.EnableColdDiscardHint = true;
    vmSettings.ComputeTopology.Processor.Count = Settings->CpuCount;

    const auto windowsVersion = wsl::windows::common::helpers::GetWindowsVersion();
    if (windowsVersion.BuildNumber >= WindowsBuildNumbers::Germanium)
    {
        // Let HCS derive a virtual NUMA topology from the requested resources and the host topology.
        vmSettings.ComputeTopology.Numa.emplace();
    }

    // Configure backing page size, fault cluster shift size, and page reporting order to favor density (lower vmmem usage).
    //
    // N.B. Page reporting order must be >= fault cluster size shift.
    int pageReportingOrder;
    if (windowsVersion.BuildNumber >= WindowsBuildNumbers::Germanium)
    {
        vmSettings.ComputeTopology.Memory.BackingPageSize = hcs::MemoryBackingPageSize::Small;
        vmSettings.ComputeTopology.Memory.FaultClusterSizeShift = 4;
        vmSettings.ComputeTopology.Memory.DirectMapFaultClusterSizeShift = 4;
        pageReportingOrder = 5; // 128k
    }
    else
    {
        pageReportingOrder = 9; // 2MB
    }

    if (helpers::IsVmemmSuffixSupported() && Settings->DisplayName)
    {
        // The vmmem-XXX process name shown in Task Manager (and parsed by tooling)
        // can't tolerate spaces / unicode / etc., so sanitize before use. Note that
        // Settings->DisplayName itself (e.g. the HCS Owner) is left untouched.
        vmSettings.ComputeTopology.Memory.HostingProcessNameSuffix = SanitizeHostingProcessNameSuffix(Settings->DisplayName);
    }

#ifdef _AMD64_

    HV_X64_HYPERVISOR_HARDWARE_FEATURES hardwareFeatures{};
    __cpuid(reinterpret_cast<int*>(&hardwareFeatures), HvCpuIdFunctionMsHvHardwareFeatures);
    vmSettings.ComputeTopology.Processor.EnablePerfmonPmu = hardwareFeatures.ChildPerfmonPmuSupported != 0;
    vmSettings.ComputeTopology.Processor.EnablePerfmonLbr = hardwareFeatures.ChildPerfmonLbrSupported != 0;

#endif

    // Compute a swiotlb size that fits this VM's RAM for the kernel command line.
    // Only needed when a virtio device that requires bounce buffers will be attached.
    ULONG64 swiotlbSizeBytes = 0;
    if (FeatureEnabled(WslcFeatureFlagsVirtioFs) || m_networkingMode == WSLCNetworkingModeConsomme)
    {
        swiotlbSizeBytes = helpers::ComputeDefaultSwiotlbConfig(static_cast<UINT64>(Settings->MemoryMb) * _1MB);
    }

    // Initialize kernel command line.
    std::wstring kernelCmdLine = L"initrd=\\" LXSS_VM_MODE_INITRD_NAME L" " TEXT(WSLC_ROOT_INIT_ENV) L"=1 panic=-1";
    helpers::AppendCommonKernelCommandLine(kernelCmdLine, pageReportingOrder, swiotlbSizeBytes, Settings->CpuCount);

    // Setup dmesg collector with optional DmesgOutput handle.
    // TODO: move dmesg collector to user session process.
    // N.B. 'DmesgOutput' needs to be duplicated since COM will close it when this call completes.
    wil::unique_handle dmesgOutputHandle;
    if (Settings->DmesgOutput.Handle.File != nullptr && Settings->DmesgOutput.Handle.File != INVALID_HANDLE_VALUE)
    {
        dmesgOutputHandle.reset(wslutil::DuplicateHandle(wslutil::FromCOMInputHandle(Settings->DmesgOutput), GENERIC_WRITE | SYNCHRONIZE));
    }

    m_dmesgCollector = DmesgCollector::Create(
        m_vmId, m_vmExitEvent.get(), true, false, L"", FeatureEnabled(WslcFeatureFlagsEarlyBootDmesg), std::move(dmesgOutputHandle));

    if (FeatureEnabled(WslcFeatureFlagsEarlyBootDmesg))
    {
        if constexpr (!wsl::shared::Arm64)
        {
            kernelCmdLine += L" earlycon=uart8250,io,0x3f8,115200";
        }
        else
        {
            kernelCmdLine += L" earlycon=pl011,0xeffec000,115200";
        }

        vmSettings.Devices.ComPorts["0"] = hcs::ComPort{m_dmesgCollector->EarlyConsoleName()};
    }

    if (helpers::IsVirtioSerialConsoleSupported())
    {
        kernelCmdLine += L" console=hvc0 debug";
        vmSettings.Devices.VirtioSerial.emplace();
        hcs::VirtioSerialPort virtioPort{};
        virtioPort.Name = L"hvc0";
        virtioPort.NamedPipe = m_dmesgCollector->VirtioConsoleName();
        virtioPort.ConsoleSupport = true;
        vmSettings.Devices.VirtioSerial->Ports["0"] = std::move(virtioPort);
    }

    // Set up boot params.
    //
    // N.B. Linux kernel direct boot is not yet supported on ARM64.
    auto basePath = wslutil::GetBasePath();

#ifdef WSL_KERNEL_PATH
    auto kernelPath = std::filesystem::path(WSL_KERNEL_PATH);
#else
    auto kernelPath = std::filesystem::path(basePath) / L"tools" / LXSS_VM_MODE_KERNEL_NAME;
#endif

    if constexpr (!wsl::shared::Arm64)
    {
        vmSettings.Chipset.LinuxKernelDirect.emplace();
        vmSettings.Chipset.LinuxKernelDirect->KernelFilePath = kernelPath.wstring();
        vmSettings.Chipset.LinuxKernelDirect->InitRdPath = (basePath / L"tools" / LXSS_VM_MODE_INITRD_NAME).c_str();
        vmSettings.Chipset.LinuxKernelDirect->KernelCmdLine = kernelCmdLine;
    }
    else
    {
        auto bootThis = hcs::UefiBootEntry{};
        bootThis.DeviceType = hcs::UefiBootDevice::VmbFs;
        bootThis.VmbFsRootPath = (basePath / L"tools").c_str();
        bootThis.DevicePath = L"\\" LXSS_VM_MODE_KERNEL_NAME;
        bootThis.OptionalData = kernelCmdLine;
        hcs::Uefi uefiSettings{};
        uefiSettings.BootThis = std::move(bootThis);
        vmSettings.Chipset.Uefi = std::move(uefiSettings);
    }

#ifdef WSL_KERNEL_MODULES_PATH
    auto kernelModulesPath = std::filesystem::path(TEXT(WSL_KERNEL_MODULES_PATH));
#else
    auto kernelModulesPath = basePath / L"tools" / L"artifacts.vhd";
#endif

    // Get root VHD path
    std::filesystem::path rootVhdPath;
    if (Settings->RootVhdOverride != nullptr)
    {
        rootVhdPath = Settings->RootVhdOverride;
    }
    else
    {
#ifdef WSL_SYSTEM_DISTRO_PATH
        rootVhdPath = TEXT(WSL_SYSTEM_DISTRO_PATH);
#else
        rootVhdPath = std::filesystem::path(wslutil::GetMsiPackagePath().value()) / L"system.vhd";
#endif
    }

    // Setup boot VHDs
    hcs::Scsi scsiController{};
    auto attachScsiDisk = [&](PCWSTR path, bool grantUserAccess) {
        const ULONG lun = AllocateLun();
        hcs::Attachment disk{};
        disk.Type = hcs::AttachmentType::VirtualDisk;
        disk.Path = path;
        disk.ReadOnly = true;
        disk.SupportCompressedVolumes = true;
        disk.AlwaysAllowSparseFiles = true;
        disk.SupportEncryptedFiles = true;
        scsiController.Attachments[std::to_string(lun)] = std::move(disk);

        DiskInfo diskInfo{path};

        if (grantUserAccess)
        {
            auto runAsUser = wil::impersonate_token(m_userToken.get());
            hcs::GrantVmAccess(m_vmIdString.c_str(), path);
            diskInfo.AccessGranted = true;
        }

        m_attachedDisks.emplace(lun, std::move(diskInfo));
    };

    attachScsiDisk(rootVhdPath.c_str(), Settings->RootVhdOverride != nullptr);
    attachScsiDisk(kernelModulesPath.c_str(), false);

    vmSettings.Devices.Scsi["0"] = std::move(scsiController);

    // Setup HvSocket security
    auto tokenUser = wil::get_token_information<TOKEN_USER>(m_userToken.get());
    wil::unique_hlocal_string userSidString;
    THROW_LAST_ERROR_IF(!ConvertSidToStringSidW(tokenUser->User.Sid, &userSidString));

    std::wstring securityDescriptor = std::format(L"D:P(A;;FA;;;SY)(A;;FA;;;{})", userSidString.get());
    hcs::HvSocket hvSocketConfig{};
    hvSocketConfig.HvSocketConfig.DefaultBindSecurityDescriptor = securityDescriptor;
    hvSocketConfig.HvSocketConfig.DefaultConnectSecurityDescriptor = securityDescriptor;
    vmSettings.Devices.HvSocket = std::move(hvSocketConfig);

    // Enable .vmrs dump collection if supported.
    if (wsl::windows::common::helpers::IsWindows11OrAbove())
    {
        CreateVmSavedStateFile(m_userToken.get());
        if (!m_vmSavedStateFile.empty())
        {
            hcs::DebugOptions debugOptions{};
            debugOptions.BugcheckSavedStateFileName = m_vmSavedStateFile;
            vmSettings.DebugOptions = std::move(debugOptions);
        }
    }

    systemSettings.VirtualMachine = std::move(vmSettings);
    auto json = wsl::shared::ToJsonW(systemSettings);

    WSL_LOG("CreateWSLCVirtualMachine", TraceLoggingValue(json.c_str(), "json"));

    // Create and start compute system
    m_computeSystem = hcs::CreateComputeSystem(m_vmIdString.c_str(), json.c_str());

    if (FeatureEnabled(WslcFeatureFlagsVirtioFs) || m_networkingMode == WSLCNetworkingModeConsomme)
    {
        m_guestDeviceManager = std::make_shared<::GuestDeviceManager>(m_vmIdString, m_vmId);
    }

    // A failed constructor does not run our destructor. Release resources that could cause callbacks before returning.
    auto unregisterOnFailure = wil::scope_exit([&]() {
        lock.unlock();
        m_guestDeviceManager.reset();
        m_computeSystem.reset();
    });

    hcs::RegisterCallback(m_computeSystem.get(), &HcsVirtualMachine::OnVmExitCallback, this);

    // Create a listening socket for mini_init to connect to once the VM is running.
    m_listenSocket = wsl::windows::common::hvsocket::Listen(m_vmId, LX_INIT_UTILITY_VM_INIT_PORT);

    // Start the virtual machine
    hcs::StartComputeSystem(m_computeSystem.get(), json.c_str());

    // Add GPU to the VM if requested
    if (FeatureEnabled(WslcFeatureFlagsGPU))
    {
        hcs::AddMirroredGpu(m_computeSystem.get());
    }

    unregisterOnFailure.release();
}

HcsVirtualMachine::~HcsVirtualMachine()
{
    // Do not hold m_lock: waiting on m_vmExitEvent and closing the compute system below both block
    // on in-flight HCS exit/crash callbacks, which may themselves need m_lock. OnExit() is lock-free,
    // and closing the compute system drains all callbacks, so the rest of teardown needs no lock.

    m_securityAuditStop.SetEvent();
    if (m_securityAuditThread.joinable())
    {
        m_securityAuditThread.join();
    }

    // Wait up to 30 seconds for the VM to terminate gracefully.
    bool forceTerminate = false;
    if (!m_vmExitEvent.wait(30000))
    {
        forceTerminate = true;
        try
        {
            hcs::TerminateComputeSystem(m_computeSystem.get());
        }
        CATCH_LOG()
    }

    WSL_LOG("WSLCTerminateVm", TraceLoggingValue(forceTerminate, "forced"));

    // N.B. Destruction order matters: the networking engine and device manager must be torn down
    // before the compute system handle is closed. The networking engine holds a shared_ptr to
    // GuestDeviceManager, so it must be released first for the device manager reset to be effective.
    m_networkEngine.reset();
    m_guestDeviceManager.reset();
    if (m_plan9Server)
    {
        LOG_IF_FAILED(m_plan9Server->Teardown());
        m_plan9Server.reset();
    }
    m_computeSystem.reset();

    // Revoke VM access for attached disks
    for (const auto& e : m_attachedDisks)
    {
        try
        {
            if (e.second.AccessGranted)
            {
                hcs::RevokeVmAccess(m_vmIdString.c_str(), e.second.Path.c_str(), m_userToken.get());
            }
        }
        CATCH_LOG()
    }

    // If the VM did not crash, the saved state file should be empty, so we can remove it.
    if (!m_vmSavedStateFile.empty() && !m_vmSavedStateCaptured)
    {
        try
        {
            auto runAsUser = wil::impersonate_token(m_userToken.get());
            WI_ASSERT(std::filesystem::is_empty(m_vmSavedStateFile));
            std::filesystem::remove(m_vmSavedStateFile);
        }
        CATCH_LOG()
    }
}

bool HcsVirtualMachine::FeatureEnabled(WSLCFeatureFlags Value) const
{
    return static_cast<ULONG>(m_featureFlags) & static_cast<ULONG>(Value);
}

HRESULT HcsVirtualMachine::GetId(_Out_ GUID* VmId)
try
{
    RETURN_HR_IF_NULL(E_POINTER, VmId);

    *VmId = m_vmId;
    return S_OK;
}
CATCH_RETURN()

HRESULT HcsVirtualMachine::AcceptConnection(_Out_ HANDLE* Socket)
try
{
    RETURN_HR_IF_NULL(E_POINTER, Socket);
    *Socket = nullptr;
    std::lock_guard lock(m_lock);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED), m_initConnectionAccepted);

    auto socket = wsl::windows::common::socket::CancellableAccept(m_listenSocket.get(), m_bootTimeoutMs, m_vmExitEvent.get());
    THROW_HR_IF(E_ABORT, !socket.has_value());
    m_initConnectionAccepted = true;

    wsl::shared::SocketChannel channel{std::move(*socket), "WSLCAuditBootstrap", {m_vmExitEvent.get()}};
    uint32_t auditCategories = LxSecurityAuditNone;
    bool includeCommandLine = false;
    try
    {
        auditCategories = securityaudit::QueryEnabledCategories();
        if (auditCategories != LxSecurityAuditNone && !wsl::core::Config::ReadSecurityAuditSetting(m_userToken.get()))
        {
            auditCategories = LxSecurityAuditNone;
        }
        if ((auditCategories & LxSecurityAuditProcessExecution) != 0)
        {
            includeCommandLine = securityaudit::IncludeProcessCommandLine();
        }
    }
    catch (...)
    {
        auditCategories = LxSecurityAuditNone;
        ReportAuditUnavailable(wil::ResultFromCaughtException());
    }

    if (auditCategories != LxSecurityAuditNone)
    {
        // The one-way bootstrap request completes before the session takes ownership of this channel.
        wsl::shared::MessageWriter<LX_MINI_INIT_CONFIG_MESSAGE> audit;
        audit->EnableSecurityAudit = true;
        audit->SecurityAuditCategories = auditCategories;
        audit->IncludeAuditCommandLine = includeCommandLine;
        auto transaction = channel.StartTransaction(m_bootTimeoutMs);
        transaction.Send<LX_MINI_INIT_CONFIG_MESSAGE>(audit.Span());
        try
        {
            auto auditSocket =
                wsl::windows::common::socket::CancellableAccept(m_listenSocket.get(), m_bootTimeoutMs, m_vmExitEvent.get());
            THROW_HR_IF(E_ABORT, !auditSocket.has_value());
            wsl::shared::SocketChannel auditChannel{
                std::move(*auditSocket), "WSLCSecurityAudit", {m_vmExitEvent.get(), m_securityAuditStop.get()}};
            // Wait only for private mounts (or worker exit), not for eBPF to attach or the first event.
            THROW_HR_IF(E_UNEXPECTED, auditChannel.ReceiveMessage<RESULT_MESSAGE<int32_t>>(nullptr, m_bootTimeoutMs).Result != 0);
            m_securityAuditThread =
                std::thread(&HcsVirtualMachine::SecurityAuditWorker, this, std::move(auditChannel), auditCategories, includeCommandLine);
        }
        catch (...)
        {
            ReportAuditUnavailable(wil::ResultFromCaughtException());
        }
    }

    // This VM's init listener has no further consumers. Reject any late audit connection after a timeout.
    m_listenSocket.reset();
    *Socket = reinterpret_cast<HANDLE>(channel.Release().release());
    return S_OK;
}
CATCH_RETURN()

void HcsVirtualMachine::ReportAuditUnavailable(HRESULT Result) const noexcept
try
{
    if (!m_vmExitEvent.is_signaled() && !m_securityAuditStop.is_signaled())
    {
        WSL_LOG("WSLCSecurityAuditUnavailable", TraceLoggingGuid(m_vmId, "VmId"), TraceLoggingHResult(Result, "Result"));
        WriteServiceWarning(
            wsl::shared::Localization::MessageWslcAuditUnavailable(m_vmIdString, std::format(L"0x{:08X}", static_cast<DWORD>(Result))));
    }
}
CATCH_LOG()

void HcsVirtualMachine::SecurityAuditWorker(wsl::shared::SocketChannel Channel, uint32_t Categories, bool IncludeCommandLine)
try
{
    constexpr size_t c_maxCachedContainers = 4096;
    auto self = wil::run_as_self();
    securityaudit::EventSource source{m_vmIdString};
    securityaudit::QueuedEventWriter writer{[&](gsl::span<gsl::byte> eventBytes, const securityaudit::AuditAttribution& attribution) {
        securityaudit::ReportEvent(source, eventBytes, Categories, IncludeCommandLine, &attribution);
    }};
    const auto hostDeviceId = securityaudit::GetHostDeviceId();
    const auto wslDeviceId = wsl::shared::string::GuidToString<char>(m_vmId);
    std::unordered_map<uint64_t, std::string> containerIds;
    for (;;)
    {
        gsl::span<gsl::byte> bytes;
        const auto& header = Channel.ReceiveMessage<MESSAGE_HEADER>(&bytes);
        if (header.MessageType == LxInitMessageAuditContainer)
        {
            const auto* info = gslhelpers::try_get_struct<LX_INIT_AUDIT_CONTAINER_INFO>(bytes);
            if (!info || bytes.size() != sizeof(*info) || info->CgroupId == 0)
            {
                continue;
            }
            const auto* end = static_cast<const char*>(memchr(info->ContainerId, '\0', sizeof(info->ContainerId)));
            if (!end || end == info->ContainerId)
            {
                continue;
            }
            if (containerIds.size() >= c_maxCachedContainers)
            {
                containerIds.clear();
            }
            containerIds.insert_or_assign(info->CgroupId, std::string(info->ContainerId, static_cast<size_t>(end - info->ContainerId)));
            continue;
        }

        uint64_t cgroupId = 0;
        switch (header.MessageType)
        {
        case LxInitMessageProcessCreated:
            if (const auto* event = gslhelpers::try_get_struct<LX_INIT_PROCESS_CREATED>(bytes))
            {
                cgroupId = event->CgroupId;
            }
            break;
        case LxInitMessageNetworkAudit:
            if (const auto* event = gslhelpers::try_get_struct<LX_INIT_NETWORK_AUDIT>(bytes))
            {
                cgroupId = event->CgroupId;
            }
            break;
        case LxInitMessageSystemAudit:
            if (const auto* event = gslhelpers::try_get_struct<LX_INIT_SYSTEM_AUDIT>(bytes))
            {
                cgroupId = event->CgroupId;
            }
            break;
        case LxInitMessageProcessExecutedDetails:
            if (const auto* event = gslhelpers::try_get_struct<LX_INIT_PROCESS_EXECUTED_DETAILS>(bytes))
            {
                cgroupId = event->CgroupId;
            }
            break;
        default:
            break;
        }

        securityaudit::AuditAttribution attribution;
        attribution.HostDeviceId = hostDeviceId;
        attribution.WslDeviceId = wslDeviceId;
        if (cgroupId != 0)
        {
            if (const auto found = containerIds.find(cgroupId); found != containerIds.end())
            {
                attribution.ContainerId = found->second;
            }
        }
        writer.Enqueue(bytes, std::move(attribution));
    }
}
catch (...)
{
    ReportAuditUnavailable(wil::ResultFromCaughtException());
}

HRESULT HcsVirtualMachine::ConfigureNetworking(_In_ HANDLE GnsSocket, _In_opt_ HANDLE* DnsSocket)
try
{
    std::lock_guard lock(m_lock);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED), m_networkEngine != nullptr);

    if (m_networkingMode == WSLCNetworkingModeNone)
    {
        return S_OK;
    }

    // Duplicate the socket handles - COM manages the lifetime of the marshalled handles,
    // so we need our own copies to take ownership.
    wil::unique_socket gnsSocketHandle{reinterpret_cast<SOCKET>(wslutil::DuplicateHandle(GnsSocket))};
    wil::unique_socket dnsSocketHandle;

    // The DNS hvsocket is only allocated for NAT mode.
    THROW_HR_IF(E_INVALIDARG, (FeatureEnabled(WslcFeatureFlagsDnsTunneling) && m_networkingMode == WSLCNetworkingModeNAT) != (DnsSocket != nullptr));

    // The check still applies to Consomme because the host Consomme NAT uses the same Windows DNS APIs.
    if (FeatureEnabled(WslcFeatureFlagsDnsTunneling))
    {
        const auto result = wsl::core::networking::DnsResolver::LoadDnsResolverMethods();
        if (FAILED(result))
        {
            LOG_HR_MSG(result, "Failed to load DNS resolver methods, DNS tunneling will be disabled");
            WI_ClearFlag(m_featureFlags, WslcFeatureFlagsDnsTunneling);
        }
    }

    if (DnsSocket != nullptr && FeatureEnabled(WslcFeatureFlagsDnsTunneling))
    {
        dnsSocketHandle.reset(reinterpret_cast<SOCKET>(wslutil::DuplicateHandle(*DnsSocket)));
    }

    if (m_networkingMode == WSLCNetworkingModeNAT)
    {
        // TODO: refactor this to avoid using wsl config
        m_natConfig.emplace(nullptr);
        if (!wsl::core::NatNetworking::IsHyperVFirewallSupported(*m_natConfig))
        {
            m_natConfig->FirewallConfig.reset();
        }

        // Enable DNS tunneling if a DNS socket was provided
        if (FeatureEnabled(WslcFeatureFlagsDnsTunneling))
        {
            WI_ASSERT(dnsSocketHandle);

            m_natConfig->EnableDnsTunneling = true;
            in_addr address{};
            WI_VERIFY(inet_pton(AF_INET, LX_INIT_DNS_TUNNELING_IP_ADDRESS, &address) == 1);
            m_natConfig->DnsTunnelingIpAddress = address.S_un.S_addr;
        }

        m_networkEngine = std::make_unique<wsl::core::NatNetworking>(
            m_computeSystem.get(),
            wsl::core::NatNetworking::CreateNetwork(*m_natConfig),
            wsl::core::GnsChannel(std::move(gnsSocketHandle)),
            *m_natConfig,
            std::move(dnsSocketHandle),
            nullptr);
    }
    else if (m_networkingMode == WSLCNetworkingModeConsomme)
    {
        wsl::core::ConsommeNetworkingFlags flags = wsl::core::ConsommeNetworkingFlags::Ipv6;
        if (FeatureEnabled(WslcFeatureFlagsDnsTunneling))
        {
            WI_SetFlag(flags, wsl::core::ConsommeNetworkingFlags::DnsTunneling);
        }

        if (!FeatureEnabled(WslcFeatureFlagsPortRelayWslRelay))
        {
            WI_SetFlag(flags, wsl::core::ConsommeNetworkingFlags::LocalhostRelay);
        }

        m_networkEngine = std::make_unique<wsl::core::ConsommeNetworking>(
            wsl::core::GnsChannel(std::move(gnsSocketHandle)), flags, nullptr, m_hostLoopback.c_str(), m_guestDeviceManager, m_userToken);
    }
    else
    {
        THROW_HR_MSG(E_INVALIDARG, "Invalid networking mode: %lu", m_networkingMode);
    }

    m_networkEngine->Initialize();

    return S_OK;
}
CATCH_RETURN()

HRESULT HcsVirtualMachine::AttachDisk(_In_ LPCWSTR Path, _In_ BOOL ReadOnly, _Out_ ULONG* Lun)
try
{
    RETURN_HR_IF(E_POINTER, Path == nullptr || Lun == nullptr);

    std::lock_guard lock(m_lock);

    DiskInfo disk{Path};
    const ULONG allocatedLun = AllocateLun();

    auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
        if (disk.AccessGranted)
        {
            hcs::RevokeVmAccess(m_vmIdString.c_str(), disk.Path.c_str(), m_userToken.get());
        }

        FreeLun(allocatedLun);
    });

    auto grantDiskAccess = [&]() {
        auto runAsUser = wil::impersonate_token(m_userToken.get());
        hcs::GrantVmAccess(m_vmIdString.c_str(), Path);
        disk.AccessGranted = true;
    };

    if (!ReadOnly)
    {
        grantDiskAccess();
    }

    auto result = wil::ResultFromException([&]() { hcs::AddVhd(m_computeSystem.get(), Path, allocatedLun, ReadOnly); });

    if (result == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) && !disk.AccessGranted)
    {
        grantDiskAccess();
        hcs::AddVhd(m_computeSystem.get(), Path, allocatedLun, ReadOnly);
    }
    else
    {
        THROW_IF_FAILED(result);
    }

    m_attachedDisks.emplace(allocatedLun, std::move(disk));

    cleanup.release();

    *Lun = allocatedLun;
    return S_OK;
}
CATCH_RETURN()

HRESULT HcsVirtualMachine::DetachDisk(_In_ ULONG Lun)
try
{
    std::lock_guard lock(m_lock);

    auto it = m_attachedDisks.find(Lun);
    RETURN_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), it == m_attachedDisks.end());

    hcs::RemoveScsiDisk(m_computeSystem.get(), Lun);

    FreeLun(Lun);

    if (it->second.AccessGranted)
    {
        hcs::RevokeVmAccess(m_vmIdString.c_str(), it->second.Path.c_str(), m_userToken.get());
    }

    m_attachedDisks.erase(it);

    return S_OK;
}
CATCH_RETURN()

HRESULT HcsVirtualMachine::AddShare(_In_ LPCWSTR WindowsPath, _In_ BOOL ReadOnly, _Out_ GUID* ShareId)
try
{
    RETURN_HR_IF(E_POINTER, WindowsPath == nullptr || ShareId == nullptr);

    std::lock_guard lock(m_lock);

    GUID shareIdLocal;
    THROW_IF_FAILED(CoCreateGuid(&shareIdLocal));
    auto shareName = wsl::shared::string::GuidToString<wchar_t>(shareIdLocal, wsl::shared::string::None);

    // Add the share entry upfront so the emplace cannot fail after the device is created.
    auto it = m_shares.emplace(shareIdLocal, std::nullopt).first;
    auto cleanup = wil::scope_exit([&]() { m_shares.erase(it); });

    if (!FeatureEnabled(WslcFeatureFlagsVirtioFs))
    {
        auto runAsUser = wil::impersonate_token(m_userToken.get());
        if (!m_plan9Server)
        {
            auto server =
                wsl::windows::common::wslutil::CreateComServerAsUser<p9fs::Plan9FileSystem, IPlan9FileSystem>(m_userToken.get());
            THROW_IF_FAILED(server->Init(&m_vmId, LX_INIT_UTILITY_VM_PLAN9_PORT));
            THROW_IF_FAILED(server->Resume());
            m_plan9Server = std::move(server);
        }

        auto flags = hcs::Plan9ShareFlags::AllowOptions;
        WI_SetFlagIf(flags, hcs::Plan9ShareFlags::ReadOnly, ReadOnly);
        THROW_IF_FAILED(m_plan9Server->AddSharePath(shareName.c_str(), WindowsPath, static_cast<UINT32>(flags)));
    }
    else
    {
        // N.B. The 'metadata' option is required so the virtiofs device host persists per-file
        //      uid/gid in NTFS extended attributes. Without it, all files appear as root-owned.
        std::wstring options = ReadOnly ? L"ro;metadata" : L"metadata";
        if (!m_virtioFsDevice.has_value())
        {
            VirtioFsShareOptions aggregateOptions{.Kind = VirtiofsShareKind_Aggregate};
            m_virtioFsDevice =
                m_guestDeviceManager->AddVirtiofsDevice(TEXT(LX_INIT_DRVFS_VIRTIO_TAG), L"", L"", m_userToken.get(), aggregateOptions);
        }

        m_guestDeviceManager->AddVirtiofsChild(m_virtioFsDevice.value(), shareName.c_str(), options.c_str(), WindowsPath);
        it->second = m_virtioFsDevice;
    }

    cleanup.release();

    *ShareId = shareIdLocal;
    return S_OK;
}
CATCH_RETURN()

HRESULT HcsVirtualMachine::RemoveShare(_In_ REFGUID ShareId)
try
{
    std::lock_guard lock(m_lock);

    auto it = m_shares.find(ShareId);
    RETURN_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), it == m_shares.end());

    if (!it->second.has_value())
    {
        auto runAsUser = wil::impersonate_token(m_userToken.get());
        auto shareName = wsl::shared::string::GuidToString<wchar_t>(it->first, wsl::shared::string::None);
        THROW_IF_FAILED(m_plan9Server->RemoveShare(shareName.c_str()));
    }
    else
    {
        auto shareName = wsl::shared::string::GuidToString<wchar_t>(it->first, wsl::shared::string::None);
        m_guestDeviceManager->RemoveVirtiofsChild(it->second.value(), shareName.c_str());
    }

    m_shares.erase(it);

    return S_OK;
}
CATCH_RETURN()

HRESULT HcsVirtualMachine::ApplyGuestCapabilities(_In_ const WSLCGuestCapabilities* Capabilities)
try
{
    RETURN_HR_IF_NULL(E_POINTER, Capabilities);

    std::lock_guard lock(m_lock);

    THROW_HR_IF(E_INVALIDARG, m_swiotlbConfigured);

    if (Capabilities->HvPciSwiotlbBase != 0 && Capabilities->HvPciSwiotlbSize != 0)
    {
        if (m_guestDeviceManager)
        {
            m_guestDeviceManager->SetSwiotlb(Capabilities->HvPciSwiotlbBase, Capabilities->HvPciSwiotlbSize);
        }

        m_swiotlbConfigured = true;
    }

    WSL_LOG(
        "WSLCApplyGuestCapabilities",
        TraceLoggingValue(Capabilities->HvPciSwiotlbBase, "HvPciSwiotlbBase"),
        TraceLoggingValue(Capabilities->HvPciSwiotlbSize, "HvPciSwiotlbSize"));

    return S_OK;
}
CATCH_RETURN()

HRESULT HcsVirtualMachine::GetTerminationEvent(_Out_ HANDLE* Event)
try
{
    RETURN_HR_IF_NULL(E_POINTER, Event);

    *Event = wslutil::DuplicateHandle(m_vmExitEvent.get());

    return S_OK;
}
CATCH_RETURN()

HRESULT HcsVirtualMachine::MapVirtioNetPort(_In_ USHORT HostPort, _In_ USHORT GuestPort, _In_ int Protocol, _In_ LPCSTR ListenAddress, _Out_ USHORT* AllocatedHostPort)
try
{
    RETURN_HR_IF(E_POINTER, AllocatedHostPort == nullptr || ListenAddress == nullptr);

    *AllocatedHostPort = 0;

    std::lock_guard lock(m_lock);

    auto* consommeNet = dynamic_cast<wsl::core::ConsommeNetworking*>(m_networkEngine.get());
    RETURN_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED), consommeNet == nullptr);

    return consommeNet->MapPort(CreateListenAddress(ListenAddress, HostPort), GuestPort, Protocol, AllocatedHostPort);
}
CATCH_RETURN()

HRESULT HcsVirtualMachine::UnmapVirtioNetPort(_In_ USHORT HostPort, _In_ USHORT GuestPort, _In_ int Protocol, _In_ LPCSTR ListenAddress)
try
{
    RETURN_HR_IF(E_POINTER, ListenAddress == nullptr);

    std::lock_guard lock(m_lock);

    auto* consommeNet = dynamic_cast<wsl::core::ConsommeNetworking*>(m_networkEngine.get());
    RETURN_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED), consommeNet == nullptr);

    return consommeNet->UnmapPort(CreateListenAddress(ListenAddress, HostPort), GuestPort, Protocol);
}
CATCH_RETURN()

void CALLBACK HcsVirtualMachine::OnVmExitCallback(HCS_EVENT* Event, void* Context)
try
{
    WSL_LOG(
        "OnVmExitCallback",
        TraceLoggingValue(Event->EventData, "details"),
        TraceLoggingValue(static_cast<int>(Event->Type), "type"));

    auto* vm = reinterpret_cast<HcsVirtualMachine*>(Context);
    if (Event->Type == HcsEventSystemExited || Event->Type == HcsEventServiceDisconnect)
    {
        vm->OnExit(Event);
    }
    else if (Event->Type == HcsEventSystemCrashInitiated || Event->Type == HcsEventSystemCrashReport)
    {
        vm->OnCrash(Event);
    }
}
CATCH_LOG()

void HcsVirtualMachine::OnExit(const HCS_EVENT* Event)
{
    if (m_vmExitReported.exchange(true))
    {
        return;
    }

    auto signalExit = wil::scope_exit([&] { m_vmExitEvent.SetEvent(); });

    m_terminationDetails = Event->EventData != nullptr ? Event->EventData : L"";

    if (Event->Type == HcsEventSystemExited && Event->EventData != nullptr)
    {
        const auto exitStatus = wsl::shared::FromJson<wsl::windows::common::hcs::SystemExitStatus>(Event->EventData);

        if (exitStatus.ExitType.has_value())
        {
            switch (exitStatus.ExitType.value())
            {
            case hcs::NotificationType::ForcedExit:
            case hcs::NotificationType::GracefulExit:
                m_terminationReason = WSLCVirtualMachineTerminationReasonShutdown;
                break;
            case hcs::NotificationType::UnexpectedExit:
                m_terminationReason = WSLCVirtualMachineTerminationReasonCrashed;
                break;
            default:
                m_terminationReason = WSLCVirtualMachineTerminationReasonUnknown;
                break;
            }
        }
    }
}

HRESULT HcsVirtualMachine::GetTerminationReason(_Out_ WSLCVirtualMachineTerminationReason* Reason, _Out_ LPWSTR* Details)
try
{
    RETURN_HR_IF(E_POINTER, Reason == nullptr || Details == nullptr);

    *Reason = WSLCVirtualMachineTerminationReasonUnknown;
    *Details = nullptr;

    // m_terminationReason/m_terminationDetails are written once in OnExit before m_vmExitEvent is
    // signaled and never modified afterward, so observing the signaled event safely publishes them.
    RETURN_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_vmExitEvent.is_signaled());

    *Reason = m_terminationReason;
    *Details = wil::make_cotaskmem_string(m_terminationDetails.c_str()).release();

    return S_OK;
}
CATCH_RETURN()

void HcsVirtualMachine::OnCrash(const HCS_EVENT* Event)
{
    if (m_crashLogCaptured.load() && m_vmSavedStateCaptured.load())
    {
        return;
    }

    const auto crashReport = wsl::shared::FromJson<wsl::windows::common::hcs::CrashReport>(Event->EventData);

    if (crashReport.GuestCrashSaveInfo.has_value() && crashReport.GuestCrashSaveInfo->SaveStateFile.has_value())
    {
        if (!m_vmSavedStateCaptured.exchange(true))
        {
            auto resetFlag = wil::scope_exit([&]() noexcept { m_vmSavedStateCaptured.store(false); });
            EnforceVmSavedStateFileLimit();
            resetFlag.release();
        }
    }

    if (!crashReport.CrashLog.empty())
    {
        if (!m_crashLogCaptured.exchange(true))
        {
            auto resetFlag = wil::scope_exit([&]() noexcept { m_crashLogCaptured.store(false); });
            WriteCrashLog(crashReport.CrashLog);
            resetFlag.release();
        }
    }
}

std::filesystem::path HcsVirtualMachine::GetCrashDumpFolder()
{
    auto tempPath = wsl::windows::common::filesystem::GetTempFolderPath(m_userToken.get());
    return tempPath / L"wslc-crashes";
}

void HcsVirtualMachine::CreateVmSavedStateFile(HANDLE InUserToken)
{
    m_vmSavedStateFile = hcs::CreateVmSavedStateFile(m_crashDumpFolder, m_vmId, InUserToken);
}

void HcsVirtualMachine::EnforceVmSavedStateFileLimit()
{
    hcs::EnforceVmSavedStateFileLimit(m_crashDumpFolder, MAX_VM_CRASH_FILES + 1, m_userToken.get());
}

void HcsVirtualMachine::WriteCrashLog(const std::wstring& crashLog)
{
    auto runAsUser = wil::impersonate_token(m_userToken.get());

    constexpr auto c_extension = L".txt";
    constexpr auto c_prefix = L"kernel-panic-";
    const auto filename = std::format(L"{}{}-{}{}", c_prefix, std::time(nullptr), m_vmIdString, c_extension);
    auto filePath = m_crashDumpFolder / filename;

    WI_ASSERT(std::filesystem::exists(m_crashDumpFolder));
    WI_ASSERT(std::filesystem::is_directory(m_crashDumpFolder));

    auto pred = [&c_extension, &c_prefix](const auto& e) {
        return WI_IsFlagSet(GetFileAttributes(e.path().c_str()), FILE_ATTRIBUTE_TEMPORARY) && e.path().has_extension() &&
               e.path().extension() == c_extension && e.path().has_filename() && e.path().filename().wstring().find(c_prefix) == 0;
    };

    wsl::windows::common::wslutil::EnforceFileLimit(m_crashDumpFolder.c_str(), MAX_VM_CRASH_FILES, pred);

    {
        std::wofstream outputFile(filePath.wstring());
        THROW_HR_IF(E_UNEXPECTED, !outputFile.is_open());

        outputFile << crashLog;
        THROW_HR_IF(E_UNEXPECTED, outputFile.fail());
    }

    THROW_IF_WIN32_BOOL_FALSE(SetFileAttributesW(filePath.c_str(), FILE_ATTRIBUTE_TEMPORARY));
}

ULONG HcsVirtualMachine::AllocateLun()
{
    for (ULONG index = 0; index < gsl::narrow_cast<ULONG>(m_lunBitmap.size()); index += 1)
    {
        if (!m_lunBitmap[index])
        {
            m_lunBitmap[index] = true;
            return index;
        }
    }

    THROW_HR(WSL_E_TOO_MANY_DISKS_ATTACHED);
}

void HcsVirtualMachine::FreeLun(ULONG Lun)
{
    THROW_HR_IF(E_BOUNDS, Lun >= m_lunBitmap.size());
    THROW_HR_IF(E_INVALIDARG, !m_lunBitmap[Lun]);

    m_lunBitmap[Lun] = false;
}

namespace wsl::windows::service::wslc {

WSLCVirtualMachineFactory::WSLCVirtualMachineFactory(_In_ const WSLCSessionSettings* Settings)
{
    THROW_HR_IF(E_POINTER, Settings == nullptr);

    m_displayName = Settings->DisplayName ? Settings->DisplayName : L"";
    m_storagePath = Settings->StoragePath ? Settings->StoragePath : L"";

    if (Settings->RootVhdOverride != nullptr)
    {
        m_rootVhdOverride.emplace(Settings->RootVhdOverride);
    }

    if (Settings->RootVhdTypeOverride != nullptr)
    {
        m_rootVhdTypeOverride.emplace(Settings->RootVhdTypeOverride);
    }

    // Keep our own duplicate of the dmesg sink so recreated VMs can reuse it.
    if (Settings->DmesgOutput.Handle.File != nullptr && Settings->DmesgOutput.Handle.File != INVALID_HANDLE_VALUE)
    {
        m_dmesgOutput.reset(wslutil::DuplicateHandle(wslutil::FromCOMInputHandle(Settings->DmesgOutput), GENERIC_WRITE | SYNCHRONIZE));
    }

    m_maximumStorageSizeMb = Settings->MaximumStorageSizeMb;
    m_cpuCount = Settings->CpuCount;
    m_memoryMb = Settings->MemoryMb;
    m_bootTimeoutMs = Settings->BootTimeoutMs;
    m_networkingMode = Settings->NetworkingMode;
    m_featureFlags = Settings->FeatureFlags;
    m_hostLoopback = Settings->HostLoopback ? Settings->HostLoopback : "";
    m_storageFlags = Settings->StorageFlags;
}

WSLCSessionSettings WSLCVirtualMachineFactory::BuildSettings()
{
    WSLCSessionSettings settings{};
    settings.DisplayName = m_displayName.c_str();
    settings.StoragePath = m_storagePath.empty() ? nullptr : m_storagePath.c_str();
    settings.MaximumStorageSizeMb = m_maximumStorageSizeMb;
    settings.CpuCount = m_cpuCount;
    settings.MemoryMb = m_memoryMb;
    settings.BootTimeoutMs = m_bootTimeoutMs;
    settings.NetworkingMode = m_networkingMode;
    settings.FeatureFlags = m_featureFlags;
    settings.HostLoopback = m_hostLoopback.empty() ? nullptr : m_hostLoopback.c_str();
    settings.StorageFlags = m_storageFlags;
    settings.RootVhdOverride = m_rootVhdOverride ? m_rootVhdOverride->c_str() : nullptr;
    settings.RootVhdTypeOverride = m_rootVhdTypeOverride ? m_rootVhdTypeOverride->c_str() : nullptr;

    if (m_dmesgOutput)
    {
        settings.DmesgOutput = wslutil::ToCOMInputHandle(m_dmesgOutput.get());
    }

    return settings;
}

HRESULT WSLCVirtualMachineFactory::CreateVirtualMachine(_Out_ IWSLCVirtualMachine** Vm)
try
{
    RETURN_HR_IF(E_POINTER, Vm == nullptr);
    *Vm = nullptr;

    const auto settings = BuildSettings();
    auto vm = Microsoft::WRL::Make<HcsVirtualMachine>(&settings);
    THROW_IF_NULL_ALLOC(vm);

    *Vm = vm.Detach();
    return S_OK;
}
CATCH_RETURN()

} // namespace wsl::windows::service::wslc
