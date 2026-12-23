/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    WSLCVirtualMachine.cpp

Abstract:

    Client-side class for WSLC virtual machine operations.
    The VM is created via IWSLCVirtualMachine (running in the SYSTEM service).
    This class connects to the existing VM for unprivileged operations
    and delegates privileged operations back to IWSLCVirtualMachine.

--*/

#include "precomp.h"
#include "WSLCVirtualMachine.h"
#include "ExecutionContext.h"
#include "Localization.h"
#include <format>
#include <filesystem>
#include <nlohmann/json.hpp>
#include "ServiceProcessLauncher.h"
#include "wslutil.h"
#include "lxinitshared.h"

using namespace wsl::windows::common;
using wsl::windows::common::io::HandleWrapper;
using wsl::windows::service::wslc::TypedHandle;
using wsl::windows::service::wslc::VmPortAllocation;
using wsl::windows::service::wslc::VMPortMapping;
using wsl::windows::service::wslc::WSLCProcess;
using wsl::windows::service::wslc::WSLCVirtualMachine;
namespace wslutil = wsl::windows::common::wslutil;

constexpr auto CONTAINER_PORT_RANGE = std::pair<uint16_t, uint16_t>(20002, 65535);

static_assert(c_ephemeralPortRange.second < CONTAINER_PORT_RANGE.first);

namespace {

// Linux <fcntl.h> flags for open().
constexpr int c_lxOWriteOnly = 0x1;
constexpr int c_lxOCreate = 0x40;
constexpr int c_lxOTruncate = 0x200;
constexpr int c_lxOCloseOnExec = 0x80000;
constexpr int c_lxONoFollow = 0x20000;

// Escapes regex metacharacters in `input` so a literal hostname can be embedded into a BuildKit
// source-policy regex identifier (e.g. `myreg:5000` stays a literal match).
std::string EscapeRegexMetacharacters(std::string_view input)
{
    static constexpr std::string_view c_metacharacters = R"(\.+*?()|[]{}^$)";
    std::string escaped;
    escaped.reserve(input.size());
    for (const char ch : input)
    {
        if (c_metacharacters.find(ch) != std::string_view::npos)
        {
            escaped.push_back('\\');
        }
        escaped.push_back(ch);
    }
    return escaped;
}

// DENY-all first, then per-host ALLOW: BuildKit evaluates rules in order and last match wins.
// Hosts are lowercased because BuildKit normalises identifiers before regex matching.
// https://github.com/moby/buildkit/blob/master/docs/sourcepolicy.md
std::string BuildBuildKitSourcePolicyJson(const std::vector<std::string>& allowedHosts)
{
    nlohmann::json rules = nlohmann::json::array();
    rules.push_back({{"action", "DENY"}, {"selector", {{"identifier", "docker-image://.*"}, {"match_type", "REGEX"}}}});

    for (const auto& host : allowedHosts)
    {
        std::string lowered;
        lowered.reserve(host.size());
        std::transform(host.begin(), host.end(), std::back_inserter(lowered), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });

        const auto identifier = "docker-image://" + EscapeRegexMetacharacters(lowered) + "/.*";
        rules.push_back({{"action", "ALLOW"}, {"selector", {{"identifier", identifier}, {"match_type", "REGEX"}}}});
    }

    nlohmann::json document;
    document["rules"] = std::move(rules);
    return document.dump();
}

} // namespace

VmPortAllocation::VmPortAllocation(uint16_t port, int family, int protocol, std::weak_ptr<VmPortReservations> reservations) :
    m_port(port), m_family(family), m_protocol(protocol), m_reservations(std::move(reservations))
{
}

VmPortAllocation::VmPortAllocation(VmPortAllocation&& Other)
{
    *this = std::move(Other);
}

VmPortAllocation& VmPortAllocation::operator=(VmPortAllocation&& Other)
{
    if (this != &Other)
    {
        Reset();
        m_port = Other.m_port;
        m_family = Other.m_family;
        m_protocol = Other.m_protocol;
        m_reservations = Other.m_reservations;

        Other.Release();
    }
    return *this;
}

VmPortAllocation::~VmPortAllocation()
{
    Reset();
}

void VmPortAllocation::Reset()
{
    // Release the reservation only if the owning VM (and its table) is still alive. If the VM was torn
    // down the table is already gone and lock() returns null, so a surviving allocation is a safe no-op.
    if (auto reservations = m_reservations.lock())
    {
        std::lock_guard lock{reservations->Mutex};
        LOG_HR_IF(E_UNEXPECTED, reservations->Ports.erase(m_port) != 1);
    }

    Release();
}

void VmPortAllocation::Release()
{
    m_reservations.reset();
    m_port = 0;
    m_family = 0;
    m_protocol = 0;
}

uint16_t VmPortAllocation::Port() const
{
    return m_port;
}

int VmPortAllocation::Family() const
{
    return m_family;
}

int VmPortAllocation::Protocol() const
{
    return m_protocol;
}

VMPortMapping::VMPortMapping(int protocol, int Family, uint16_t Port, const char* Address) : Protocol(protocol)
{
    THROW_HR_IF_MSG(E_INVALIDARG, Protocol != IPPROTO_TCP && Protocol != IPPROTO_UDP, "Invalid protocol: %i", Protocol);
    THROW_HR_IF(E_POINTER, Address == nullptr);
    if (Family == AF_INET)
    {
        common::wslutil::ParseIpv4Address(Address, BindAddress.Ipv4.sin_addr);
        BindAddress.Ipv4.sin_port = htons(Port);
    }
    else if (Family == AF_INET6)
    {
        common::wslutil::ParseIpv6Address(Address, BindAddress.Ipv6.sin6_addr);
        BindAddress.Ipv6.sin6_port = htons(Port);
    }
    else
    {
        THROW_HR_MSG(E_INVALIDARG, "Invalid address family: %i", Family);
    }

    // Must be assigned after parsing is done, since inet_pton writes to the family field as well.
    BindAddress.si_family = Family;
}

VMPortMapping::~VMPortMapping()
{
    try
    {
        Unmap();
    }
    CATCH_LOG();
}

VMPortMapping::VMPortMapping(VMPortMapping&& Other)
{
    *this = std::move(Other);
}

void VMPortMapping::AssignVmPort(const std::shared_ptr<VmPortAllocation>& Port)
{
    WI_ASSERT(!VmPort);

    VmPort = Port;
}

void VMPortMapping::Unmap()
{
    if (Vm)
    {
        auto clearVm = wil::scope_exit([&] { Vm = nullptr; });
        Vm->UnmapPort(*this);
    }
}

void VMPortMapping::Release()
{
    Vm = nullptr;
    VmPort.reset();
}

bool VMPortMapping::IsLocalhost() const
{
    if (BindAddress.si_family == AF_INET6)
    {
        return IN6_IS_ADDR_LOOPBACK(&BindAddress.Ipv6.sin6_addr);
    }
    else
    {
        return IN4ADDR_ISLOOPBACK(&BindAddress.Ipv4);
    }
}

bool VMPortMapping::IsIPv6() const
{
    return BindAddress.si_family == AF_INET6;
}

uint16_t VMPortMapping::HostPort() const
{
    if (BindAddress.si_family == AF_INET6)
    {
        return ntohs(BindAddress.Ipv6.sin6_port);
    }
    else
    {
        WI_ASSERT(BindAddress.si_family == AF_INET);
        return ntohs(BindAddress.Ipv4.sin_port);
    }
}

void VMPortMapping::SetHostPort(uint16_t port)
{
    if (BindAddress.si_family == AF_INET6)
    {
        BindAddress.Ipv6.sin6_port = htons(port);
    }
    else
    {
        WI_ASSERT(BindAddress.si_family == AF_INET);
        BindAddress.Ipv4.sin_port = htons(port);
    }
}

std::string VMPortMapping::BindingAddressString() const
{
    char buffer[INET6_ADDRSTRLEN]{};
    if (BindAddress.Ipv4.sin_family == AF_INET6)
    {
        THROW_LAST_ERROR_IF(inet_ntop(AF_INET6, &BindAddress.Ipv6.sin6_addr, buffer, sizeof(buffer)) == nullptr);
    }
    else
    {
        THROW_LAST_ERROR_IF(inet_ntop(AF_INET, &BindAddress.Ipv4.sin_addr, buffer, sizeof(buffer)) == nullptr);
    }

    return buffer;
}

void VMPortMapping::Attach(WSLCVirtualMachine& Vm)
{
    WI_ASSERT(this->Vm == nullptr);

    this->Vm = &Vm;
}

void VMPortMapping::Detach()
{
    WI_ASSERT(Vm != nullptr);

    this->Vm = nullptr;
}

VMPortMapping VMPortMapping::LocalhostTcpMapping(int Family, uint16_t WindowsPort)
{
    WI_ASSERT(Family == AF_INET || Family == AF_INET6);

    return VMPortMapping(IPPROTO_TCP, Family, WindowsPort, Family == AF_INET ? "127.0.0.1" : "::1");
}

VMPortMapping VMPortMapping::FromWSLCPortMapping(const ::WSLCPortMapping& Mapping)
{
    return VMPortMapping(Mapping.Protocol, Mapping.Family, Mapping.HostPort, Mapping.BindingAddress);
}

VMPortMapping VMPortMapping::FromContainerMetaData(const wslc::WSLCPortMapping& Mapping)
{
    return VMPortMapping(Mapping.Protocol, Mapping.Family, Mapping.HostPort, Mapping.BindingAddress.c_str());
}

VMPortMapping& VMPortMapping::operator=(VMPortMapping&& Other)
{
    if (this != &Other)
    {
        Unmap();
        Protocol = Other.Protocol;
        VmPort = std::move(Other.VmPort);
        BindAddress = Other.BindAddress;
        Vm = Other.Vm;

        Other.Protocol = 0;
        ZeroMemory(&Other.BindAddress, sizeof(Other.BindAddress));
        Other.Vm = nullptr;
    }
    return *this;
}

WSLCVirtualMachine::WSLCVirtualMachine(
    _In_ IWSLCVirtualMachine* Vm, _In_ const WSLCSessionInitSettings* Settings, _In_ HANDLE SessionTerminatingEvent, _In_ TOnCrashDump&& OnCrashDump) :
    m_vm(Vm),
    m_featureFlags(static_cast<WSLCFeatureFlags>(Settings->FeatureFlags)),
    m_networkingMode(Settings->NetworkingMode),
    m_bootTimeoutMs(Settings->BootTimeoutMs),
    m_rootVhdType(Settings->RootVhdTypeOverride ? Settings->RootVhdTypeOverride : "ext4"),
    m_onCrashDump(std::move(OnCrashDump)),
    m_sessionTerminatingEvent(SessionTerminatingEvent)
{
    // N.B. The constructor should not run any operation that could throw, so the destructor runs even if the VM fails to boot.
}

void WSLCVirtualMachine::Initialize()
{
    THROW_IF_FAILED(m_vm->GetId(&m_vmId));

    // Create a job object that will terminate child processes (wslrelay.exe)
    // when the VM is destroyed.
    m_processJobObject = wsl::windows::common::helpers::CreateKillOnCloseJob();

    // Start crash dump collection thread.
    auto crashDumpSocket = hvsocket::Listen(m_vmId, LX_INIT_UTILITY_VM_CRASH_DUMP_PORT);
    THROW_LAST_ERROR_IF(!crashDumpSocket);

    m_crashDumpThread = std::thread{[this, socket = std::move(crashDumpSocket)]() mutable { CollectCrashDumps(std::move(socket)); }};

    // Establish a socket channel with mini_init in the VM.
    wil::unique_socket socket;
    THROW_IF_FAILED(m_vm->AcceptConnection(reinterpret_cast<HANDLE*>(&socket)));

    m_initChannel = wsl::shared::SocketChannel{std::move(socket), "mini_init", {m_vmTerminatingEvent.get(), m_sessionTerminatingEvent}};

    // Create a thread to watch for exited processes.
    auto [__, ___, childChannel] = Fork(WSLC_FORK::Thread);
    childChannel.SetExitEvents({m_vmTerminatingEvent.get()});

    WSLC_WATCH_PROCESSES watchMessage{};
    auto watchTransaction = childChannel.StartTransaction(m_initChannelTimeout);
    watchTransaction.Send(watchMessage);

    THROW_HR_IF(E_FAIL, watchTransaction.Receive<RESULT_MESSAGE<uint32_t>>().Result != 0);

    m_processExitThread = std::thread(std::bind(&WSLCVirtualMachine::WatchForExitedProcesses, this, std::move(childChannel)));

    // Mount VHDs
    const auto rootDevice = GetVhdDevicePath(0);
    Mount(m_initChannel, rootDevice.c_str(), "/mnt", m_rootVhdType.c_str(), "ro", WSLC_MOUNT::Chroot | WSLC_MOUNT::OverlayFs);

    ConfigureLocalhost();

    const auto modulesDevice = GetVhdDevicePath(1);
    MountModules(m_initChannel, modulesDevice.c_str());

    // Discover the per-VM guest capabilities (currently the hv_pci swiotlb pool) and forward them
    // to the service before virtiofs shares or Consomme networking devices are created.
    ReadGuestCapabilities();

    // Configure GPU mounts if enabled
    MountGpuLibraries(c_gpuLibrariesPath, c_gpuDriversPath);

    // Snapshot the container-registry allowlist and, if configured, hand the BuildKit source-policy
    // JSON to init. Done at boot rather than per build so a compromised user process cannot bypass
    // enforcement by racing the write.
    ConfigureBuildKitPolicy();

    // Configure networking. This must happen after all filesystems are mounted since /gns needs to access /sys.
    ConfigureNetworking();
}

WSLCVirtualMachine::~WSLCVirtualMachine()
{
    WSL_LOG("WSLCTerminateVmStart");

    m_vmTerminatingEvent.SetEvent();

    // Stop the folder watchers first: they use the init channel.
    {
        decltype(m_folderWatchers) watchers;
        {
            std::lock_guard lock{m_lock};
            watchers.swap(m_folderWatchers);
        }
    }

    if (m_processExitThread.joinable())
    {
        m_processExitThread.join();
    }

    // Detach under the registry lock, but notify processes outside it so their destructors can unregister.
    std::vector<std::weak_ptr<VMProcessControl>> processes;
    {
        std::lock_guard lock{m_processRegistry->Mutex};
        processes.swap(m_processRegistry->Processes);
    }
    m_processRegistry.reset();

    for (const auto& e : processes)
    {
        if (auto locked = e.lock())
        {
            locked->OnVmTerminated();
        }
    }

    m_initChannel.Close();

    // Terminate the VM.
    m_vm.reset();

    if (m_crashDumpThread.joinable())
    {
        m_crashDumpThread.join();
    }
}

void WSLCVirtualMachine::ConfigureLocalhost()
{
    constexpr std::string_view c_hosts = "127.0.0.1\tlocalhost\n::1\tlocalhost ip6-localhost ip6-loopback\n";

    WriteGuestFile("/etc/hosts", c_hosts);
}

void WSLCVirtualMachine::ConfigureNetworking()
{
    if (m_networkingMode == WSLCNetworkingModeNone)
    {
        return;
    }

    // Launch /gns with auto-allocated file descriptors for the GNS channel (and DNS channel if enabled).
    std::vector<WSLCProcessFd> fds;
    fds.emplace_back(WSLCProcessFd{.Fd = -1, .Type = WSLCFdType::WSLCFdTypeDefault});

    // Consomme forwards DNS via the host proxy, so the DNS channel and /gns args are only needed for NAT mode.
    const bool enableDnsTunneling = FeatureEnabled(WslcFeatureFlagsDnsTunneling) && m_networkingMode != WSLCNetworkingModeConsomme;
    if (enableDnsTunneling)
    {
        fds.emplace_back(WSLCProcessFd{.Fd = -1, .Type = WSLCFdType::WSLCFdTypeDefault});
    }

    // Because the file descriptor numbers aren't known in advance, the command line needs to be generated after the
    // file descriptors are allocated.
    std::vector<const char*> cmd{"/gns", LX_INIT_GNS_SOCKET_ARG};
    std::string gnsSocketFdArg;
    std::string dnsSocketFdArg;
    int gnsChannelFd = -1;
    int dnsChannelFd = -1;

    WSLCProcessOptions options{};
    auto prepareCommandLine = [&](const auto& sockets) {
        gnsChannelFd = sockets[0].Fd;
        gnsSocketFdArg = std::to_string(gnsChannelFd);
        cmd.push_back(gnsSocketFdArg.c_str());

        if (enableDnsTunneling)
        {
            dnsChannelFd = sockets[1].Fd;
            dnsSocketFdArg = std::to_string(dnsChannelFd);
            cmd.push_back(LX_INIT_GNS_DNS_SOCKET_ARG);
            cmd.push_back(dnsSocketFdArg.c_str());
            cmd.push_back(LX_INIT_GNS_DNS_TUNNELING_IP);
            cmd.push_back(LX_INIT_DNS_TUNNELING_IP_ADDRESS);
        }

        options.CommandLine = {.Values = cmd.data(), .Count = static_cast<ULONG>(cmd.size())};
    };

    auto process = CreateLinuxProcessImpl("/init", options, fds, 0, 0, nullptr, prepareCommandLine);

    // Call back to the service to configure the networking engine.
    auto gnsHandle = process->GetStdHandle(gnsChannelFd);

    HandleWrapper dnsHandle;
    HANDLE dnsSocketHandle = nullptr;
    if (enableDnsTunneling)
    {
        dnsHandle = process->GetStdHandle(dnsChannelFd);
        dnsSocketHandle = dnsHandle.Get();
    }

    THROW_IF_FAILED(m_vm->ConfigureNetworking(gnsHandle.Get(), enableDnsTunneling ? &dnsSocketHandle : nullptr));

    // Launch port relay for port forwarding
    LaunchPortRelay();
}

void WSLCVirtualMachine::ReadGuestCapabilities()
{
    WSLC_GET_GUEST_CAPABILITIES message{};
    const auto& response = m_initChannel.Transaction(message, nullptr, m_initChannelTimeout);

    m_hvPciSwiotlbBase = response.HvPciSwiotlbBase;
    m_hvPciSwiotlbSize = response.HvPciSwiotlbSize;

    WSL_LOG(
        "WSLCReadGuestCapabilities",
        TraceLoggingValue(m_hvPciSwiotlbBase, "HvPciSwiotlbBase"),
        TraceLoggingValue(m_hvPciSwiotlbSize, "HvPciSwiotlbSize"));

    // Forward the values to the service so AddShare and ConfigureNetworking can configure
    // wsldevicehost. Passing zero for both means the guest kernel does not support hv_pci swiotlb.
    WSLCGuestCapabilities capabilities{};
    capabilities.HvPciSwiotlbBase = m_hvPciSwiotlbBase;
    capabilities.HvPciSwiotlbSize = m_hvPciSwiotlbSize;
    THROW_IF_FAILED(m_vm->ApplyGuestCapabilities(&capabilities));
}

void WSLCVirtualMachine::ConfigureBuildKitPolicy()
{
    const auto snapshot = wsl::windows::policies::ReadRegistryAllowlistSnapshotFromPoliciesRoot();

    if (snapshot.State == wsl::windows::policies::RegistryAllowlistState::NotConfigured)
    {
        m_buildKitPolicyState = BuildKitPolicyState::NotConfigured;
        return;
    }

    std::vector<std::string> hosts;
    hosts.reserve(snapshot.Hosts.size());
    std::ranges::transform(snapshot.Hosts, std::back_inserter(hosts), [](const std::wstring& host) {
        return wsl::shared::string::WideToMultiByte(host);
    });

    const auto policyJson = BuildBuildKitSourcePolicyJson(hosts);

    WriteGuestFile(c_buildKitPolicyPath, policyJson);

    m_buildKitPolicyState = BuildKitPolicyState::Configured;
}

bool WSLCVirtualMachine::FeatureEnabled(WSLCFeatureFlags Value) const
{
    return static_cast<ULONG>(m_featureFlags) & static_cast<ULONG>(Value);
}

WSLCNetworkingMode WSLCVirtualMachine::NetworkingMode() const
{
    return m_networkingMode;
}

bool WSLCVirtualMachine::UseWslRelayPortForwarding() const
{
    return m_networkingMode == WSLCNetworkingModeNAT ||
           (m_networkingMode == WSLCNetworkingModeConsomme && FeatureEnabled(WslcFeatureFlagsPortRelayWslRelay));
}

void WSLCVirtualMachine::WatchForExitedProcesses(wsl::shared::SocketChannel& Channel)
try
{
    // TODO: Terminate the VM if this thread exits unexpectedly.
    while (true)
    {
        auto [message, _] = Channel.ReceiveMessageOrClosed<WSLC_PROCESS_EXITED>();
        if (message == nullptr)
        {
            break; // Channel has been closed, exit
        }

        WSL_LOG(
            "ProcessExited",
            TraceLoggingValue(message->Pid, "Pid"),
            TraceLoggingValue(message->Code, "Code"),
            TraceLoggingValue(message->Signaled, "Signaled"));

        // Releasing the last process reference acquires the registry lock, so snapshot weak references first.
        std::vector<std::weak_ptr<VMProcessControl>> processes;
        {
            std::lock_guard lock{m_processRegistry->Mutex};
            processes = m_processRegistry->Processes;
        }

        std::shared_ptr<VMProcessControl> exited;
        for (const auto& process : processes)
        {
            auto locked = process.lock();
            if (locked && locked->GetPid() == message->Pid)
            {
                exited = std::move(locked);
                break;
            }
        }

        if (exited)
        {
            try
            {
                exited->OnExited(message->Signaled ? 128 + message->Code : message->Code);
            }
            CATCH_LOG();
        }
    }
}
CATCH_LOG();

std::pair<ULONG, std::string> WSLCVirtualMachine::AttachDisk(_In_ PCWSTR Path, _In_ BOOL ReadOnly)
{
    std::lock_guard lock{m_lock};

    ULONG Lun{};
    std::string Device;

    // Delegate to IWSLCVirtualMachine for the privileged HCS operation
    const auto result = m_vm->AttachDisk(Path, ReadOnly, &Lun);
    if (FAILED(result))
    {
        // Forward the service's user-facing error (e.g. which disk failed to attach and why).
        if (auto comError = wslutil::GetCOMErrorInfo(); comError && comError->Message)
        {
            THROW_HR_WITH_USER_ERROR(result, comError->Message.get());
        }

        THROW_HR(result);
    }

    // Detach on failure so the service-side state stays consistent.
    auto detachOnFailure = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { LOG_IF_FAILED(m_vm->DetachDisk(Lun)); });

    // Query the guest for the device path
    Device = GetVhdDevicePath(Lun);

    WSL_LOG(
        "WSLCAttachDisk",
        TraceLoggingValue(Path, "Path"),
        TraceLoggingValue(ReadOnly, "ReadOnly"),
        TraceLoggingValue(Device.c_str(), "Device"),
        TraceLoggingValue(Lun, "Lun"));

    m_attachedDisks.emplace(Lun, AttachedDisk{Path, Device});

    detachOnFailure.release();

    return {Lun, Device};
}

void WSLCVirtualMachine::Ext4Format(const std::string& Device, std::optional<uint32_t> Uid, std::optional<uint32_t> Gid)
{
    constexpr auto mkfsPath = "/usr/sbin/mkfs.ext4";

    // Uid/Gid must be paired; the named-volume parser enforces this for user
    // input — this guards future internal callers that bypass it.
    THROW_HR_IF(E_UNEXPECTED, Uid.has_value() != Gid.has_value());

    std::vector<std::string> args = {mkfsPath};
    std::string rootOwner;
    if (Uid.has_value() && Gid.has_value())
    {
        rootOwner = std::format("root_owner={}:{}", *Uid, *Gid);
        args.push_back("-E");
        args.push_back(rootOwner);
    }
    args.push_back(Device);

    ServiceProcessLauncher launcher(mkfsPath, args);
    auto result = launcher.Launch(*this).WaitAndCaptureOutput();

    THROW_HR_IF_MSG(E_FAIL, result.Code != 0, "%hs", launcher.FormatResult(result).c_str());
}

void WSLCVirtualMachine::RemoveDirectory(const std::string& Path)
{
    // rmdir only removes an empty directory, so callers can rely on it to leave
    // a non-empty directory untouched.
    constexpr auto rmdirPath = "/bin/rmdir";

    std::vector<std::string> args = {rmdirPath, Path};

    ServiceProcessLauncher launcher(rmdirPath, args);
    auto result = launcher.Launch(*this).WaitAndCaptureOutput();

    THROW_HR_IF_MSG(E_FAIL, result.Code != 0, "%hs", launcher.FormatResult(result).c_str());
}

std::vector<std::string> WSLCVirtualMachine::ListDirectory(const std::string& Path)
{
    wsl::shared::MessageWriter<WSLC_LISTDIR> message;
    message.WriteString(Path);

    gsl::span<gsl::byte> responseSpan;

    std::lock_guard lock{m_lock};
    const auto& response = m_initChannel.Transaction<WSLC_LISTDIR>(message.Span(), &responseSpan, m_initChannelTimeout);

    THROW_HR_IF_MSG(E_FAIL, response.Result != 0, "Failed to list directory '%hs', init returned: %d", Path.c_str(), response.Result);

    return wsl::shared::string::ArrayFromSpan(responseSpan, response.EntriesIndex);
}

void WSLCVirtualMachine::WriteGuestFile(const std::string& Path, std::string_view Content, unsigned int Flags)
{
    wsl::shared::MessageWriter<WSLC_WRITE_FILE> message;
    message.WriteString(message->PathIndex, Path);
    message->ContentLength = gsl::narrow<unsigned int>(Content.size());
    gsl::copy(gsl::as_bytes(gsl::make_span(Content.data(), Content.size())), message.InsertBuffer(message->ContentIndex, Content.size()));
    message->OpenFlags = c_lxOWriteOnly | c_lxOCreate | c_lxOTruncate | c_lxOCloseOnExec | c_lxONoFollow;
    message->Permissions = 0644;
    message->Flags = Flags;

    std::lock_guard lock{m_lock};
    const auto& response = m_initChannel.Transaction<WSLC_WRITE_FILE>(message.Span(), nullptr, m_initChannelTimeout);

    if (response.Result != 0)
    {
        THROW_HR_WITH_USER_ERROR_MSG(
            E_FAIL,
            wsl::shared::Localization::MessageWslcGuestFileWriteFailed(wsl::shared::string::MultiByteToWide(Path), response.Result),
            "Failed to write '%hs', init returned: %d",
            Path.c_str(),
            response.Result);
    }
}

std::string WSLCVirtualMachine::ReadGuestFile(const std::string& Path, size_t MaxSize)
{
    wsl::shared::MessageWriter<WSLC_READ_FILE> message;
    message.WriteString(message->PathIndex, Path);
    message->MaxSize = gsl::narrow<unsigned int>(MaxSize);

    std::lock_guard lock{m_lock};

    gsl::span<gsl::byte> responseSpan;
    const auto& response = m_initChannel.Transaction<WSLC_READ_FILE>(message.Span(), &responseSpan, m_initChannelTimeout);

    THROW_WIN32_IF_MSG(ERROR_FILE_NOT_FOUND, response.Result == ENOENT, "File not found: '%hs'", Path.c_str());
    THROW_WIN32_IF_MSG(ERROR_FILE_TOO_LARGE, response.Result == EFBIG, "'%hs' is larger than %zu bytes", Path.c_str(), MaxSize);
    THROW_HR_IF_MSG(E_FAIL, response.Result != 0, "Failed to read '%hs', init returned: %d", Path.c_str(), response.Result);
    THROW_HR_IF_MSG(E_UNEXPECTED, response.ContentIndex > responseSpan.size(), "Invalid read response for '%hs'", Path.c_str());

    // The content fills the rest of the message.
    const auto content = responseSpan.subspan(response.ContentIndex);
    return {reinterpret_cast<const char*>(content.data()), content.size()};
}

void WSLCVirtualMachine::Unmount(_In_ const char* Path)
{
    auto [pid, _, subChannel] = Fork(WSLC_FORK::Thread);

    wsl::shared::MessageWriter<WSLC_UNMOUNT> message;
    message.WriteString(Path);

    const auto& response = subChannel.Transaction<WSLC_UNMOUNT>(message.Span(), nullptr, m_initChannelTimeout);

    // TODO: Return errno to caller
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), response.Result == EINVAL);
    THROW_HR_IF(E_FAIL, response.Result != 0);
}

void WSLCVirtualMachine::DetachDisk(_In_ ULONG Lun)
{
    std::lock_guard lock{m_lock};

    // Find the disk
    auto it = m_attachedDisks.find(Lun);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), it == m_attachedDisks.end());

    // Detach it from the guest
    WSLC_DETACH message;
    message.Lun = Lun;
    const auto& response = m_initChannel.Transaction(message, nullptr, m_initChannelTimeout);

    // TODO: Return errno to caller
    THROW_HR_IF(E_FAIL, response.Result != 0);

    // Remove it from the VM
    THROW_IF_FAILED(m_vm->DetachDisk(Lun));

    m_attachedDisks.erase(it);
}

std::tuple<int32_t, int32_t, wsl::shared::SocketChannel> WSLCVirtualMachine::Fork(enum WSLC_FORK::ForkType Type)
{
    std::lock_guard lock{m_lock};
    return Fork(m_initChannel, Type);
}

std::tuple<int32_t, int32_t, wsl::shared::SocketChannel> WSLCVirtualMachine::Fork(
    wsl::shared::SocketChannel& Channel, enum WSLC_FORK::ForkType Type, ULONG TtyRows, ULONG TtyColumns)
{
    uint32_t port{};
    int32_t pid{};
    int32_t ptyMaster{};
    {
        WSLC_FORK message;
        message.ForkType = Type;
        message.TtyColumns = static_cast<uint16_t>(TtyColumns);
        message.TtyRows = static_cast<uint16_t>(TtyRows);
        const auto& response = Channel.Transaction(message, nullptr, m_initChannelTimeout);
        port = response.Port;
        pid = response.Pid;
        ptyMaster = response.PtyMasterFd;
    }

    THROW_HR_IF_MSG(E_FAIL, pid <= 0, "fork() returned %i", pid);

    auto socket = wsl::windows::common::hvsocket::Connect(m_vmId, port, m_vmTerminatingEvent.get(), m_initChannelTimeout);

    return std::make_tuple(
        pid, ptyMaster, wsl::shared::SocketChannel{std::move(socket), std::to_string(pid), std::vector<HANDLE>(Channel.GetExitEvents())});
}

WSLCVirtualMachine::ConnectedSocket WSLCVirtualMachine::ConnectSocket(wsl::shared::SocketChannel& Channel, int32_t Fd)
{
    WSLC_ACCEPT message{};
    message.Fd = Fd;

    auto transaction = Channel.StartTransaction(m_initChannelTimeout);
    transaction.Send(message);
    const auto& response = transaction.Receive<WSLC_ACCEPT::TResponse>();

    ConnectedSocket socket;
    socket.Socket = wsl::windows::common::hvsocket::Connect(m_vmId, response.Result, m_vmTerminatingEvent.get(), m_initChannelTimeout);

    // If the FD was unspecified, read the Linux file descriptor from the guest.
    if (Fd == -1)
    {
        socket.Fd = transaction.Receive<RESULT_MESSAGE<int32_t>>().Result;
    }
    else
    {
        socket.Fd = Fd;
    }

    return socket;
}

std::string WSLCVirtualMachine::GetVhdDevicePath(ULONG Lun)
{
    WSLC_GET_DISK message{};
    message.Header.MessageSize = sizeof(message);
    message.Header.MessageType = WSLC_GET_DISK::Type;
    message.ScsiLun = Lun;
    gsl::span<gsl::byte> responseSpan;
    const auto& response = m_initChannel.Transaction(message, &responseSpan, m_initChannelTimeout);
    THROW_HR_IF_MSG(E_FAIL, response.Result != 0, "Failed to get disk path, init returned: %lu", response.Result);

    return std::string{wsl::shared::string::FromMessageBuffer<WSLC_GET_DISK_RESULT>(responseSpan)};
}

Microsoft::WRL::ComPtr<WSLCProcess> WSLCVirtualMachine::CreateLinuxProcess(
    _In_ LPCSTR Executable, _In_ const WSLCProcessOptions& Options, ULONG TtyRows, ULONG TtyColumns, int* Errno, const TPrepareCommandLine& PrepareCommandLine)
{
    // Check if this is a tty or not
    std::vector<WSLCProcessFd> fds;
    if (WI_IsFlagSet(Options.Flags, WSLCProcessFlagsTty))
    {
        fds.emplace_back(WSLCProcessFd{.Fd = WSLCFDTty, .Type = WSLCFdType::WSLCFdTypeTty});
        fds.emplace_back(WSLCProcessFd{.Fd = 0, .Type = WSLCFdType::WSLCFdTypeTtyControl});
    }
    else
    {
        if (WI_IsFlagSet(Options.Flags, WSLCProcessFlagsStdin))
        {
            fds.emplace_back(WSLCProcessFd{.Fd = WSLCFDStdin, .Type = WSLCFdType::WSLCFdTypeDefault});
        }

        fds.emplace_back(WSLCProcessFd{.Fd = WSLCFDStdout, .Type = WSLCFdType::WSLCFdTypeDefault});
        fds.emplace_back(WSLCProcessFd{.Fd = WSLCFDStderr, .Type = WSLCFdType::WSLCFdTypeDefault});
    }

    return CreateLinuxProcessImpl(Executable, Options, fds, TtyRows, TtyColumns, Errno, PrepareCommandLine);
}

Microsoft::WRL::ComPtr<WSLCProcess> WSLCVirtualMachine::CreateLinuxProcessImpl(
    LPCSTR Executable, const WSLCProcessOptions& Options, const std::vector<WSLCProcessFd>& Fds, ULONG TtyRows, ULONG TtyColumns, int* Errno, const TPrepareCommandLine& PrepareCommandLine)
{
    // N.B This check is there to prevent processes from being started before the VM is done initializing.
    // to avoid potential deadlocks, since the processExitThread is required to signal the process exit events.
    // std::thread::joinable() is const, so this can be called without acquiring the lock.
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_processExitThread.joinable());

    THROW_WIN32_IF_MSG(
        ERROR_NOT_SUPPORTED, Options.User != nullptr, "Custom users are not supported for root namespace processes");

    auto setErrno = [Errno](int Error) {
        if (Errno != nullptr)
        {
            *Errno = Error;
        }
    };

    // Check if this is a tty or not
    const WSLCProcessFd* tty = nullptr;
    auto [pid, _, childChannel] = Fork(WSLC_FORK::Process);

    std::vector<WSLCVirtualMachine::ConnectedSocket> sockets;
    ConnectedSocket ttyControlhandle;
    for (const auto& e : Fds)
    {

        if (e.Type == WSLCFdTypeTtyControl)
        {
            THROW_HR_IF_MSG(E_INVALIDARG, ttyControlhandle.Fd != -1, "Multiple terminal control fds specified");

            ttyControlhandle = ConnectSocket(childChannel, e.Fd);
        }
        else
        {
            if (e.Type == WSLCFdTypeTty)
            {
                THROW_HR_IF_MSG(E_INVALIDARG, tty != nullptr, "Multiple terminal fds specified");
                tty = &e;
            }

            sockets.emplace_back(ConnectSocket(childChannel, e.Fd));
        }
    }

    PrepareCommandLine(sockets);

    wsl::shared::MessageWriter<WSLC_EXEC> Message;

    Message.WriteString(Message->ExecutableIndex, Executable);
    Message.WriteString(Message->CurrentDirectoryIndex, Options.CurrentDirectory ? Options.CurrentDirectory : "/");
    Message.WriteStringArray(Message->CommandLineIndex, Options.CommandLine.Values, Options.CommandLine.Count);
    Message.WriteStringArray(Message->EnvironmentIndex, Options.Environment.Values, Options.Environment.Count);

    // N.B. The process control needs to be registered before the actual exec message is sent. Otherwise, if the process exits quickly, we might receive the exit notification before registering it.
    std::shared_ptr<VMProcessControl> control;
    auto registerProcess = [&](int processPid) {
        control = std::make_shared<VMProcessControl>(*this, processPid, std::move(ttyControlhandle.Socket), m_processRegistry);
        {
            std::lock_guard lock{m_processRegistry->Mutex};
            m_processRegistry->Processes.emplace_back(control);
        }
    };

    // If this is an interactive tty, we need a relay process
    if (tty != nullptr)
    {
        auto [grandChildPid, ptyMaster, grandChildChannel] = Fork(childChannel, WSLC_FORK::Pty, TtyRows, TtyColumns);
        WSLC_TTY_RELAY relayMessage{};
        relayMessage.TtyMaster = ptyMaster;
        relayMessage.Socket = tty->Fd;
        relayMessage.TtyControl = ttyControlhandle.Fd; // N.B. Fd is set to -1 if unset.
        {
            auto relayTransaction = childChannel.StartTransaction(m_initChannelTimeout);
            relayTransaction.Send(relayMessage);
        }

        auto result = ExpectClosedChannelOrError(childChannel);
        if (result != 0)
        {
            setErrno(result);
            THROW_HR_MSG(E_FAIL, "errno: %i", result);
        }

        registerProcess(grandChildPid);

        {
            auto execTransaction = grandChildChannel.StartTransaction(m_initChannelTimeout);
            execTransaction.Send<WSLC_EXEC>(Message.Span());
            auto [execResponse, execSpan] = execTransaction.ReceiveOrClosed<RESULT_MESSAGE<int32_t>>();
            result = execResponse != nullptr ? execResponse->Result : 0;
        }
        if (result != 0)
        {
            setErrno(result);
            THROW_HR_MSG(E_FAIL, "errno: %i", result);
        }

        pid = grandChildPid;
    }
    else
    {
        registerProcess(pid);

        auto execTransaction = childChannel.StartTransaction(m_initChannelTimeout);
        execTransaction.Send<WSLC_EXEC>(Message.Span());
        auto [execResponse, execSpan] = execTransaction.ReceiveOrClosed<RESULT_MESSAGE<int32_t>>();
        auto result = execResponse != nullptr ? execResponse->Result : 0;
        if (result != 0)
        {
            setErrno(result);
            THROW_HR_MSG(E_FAIL, "errno: %i", result);
        }
    }

    std::map<ULONG, TypedHandle> stdHandles;
    for (auto& [fd, handle] : sockets)
    {
        stdHandles.emplace(fd, TypedHandle{std::move(handle), WSLCHandleTypeSocket});
    }

    auto io = std::make_unique<VMProcessIO>(std::move(stdHandles));

    auto process = wil::MakeOrThrow<WSLCProcess>(std::move(control), std::move(io), Options.Flags);

    setErrno(0);

    return process;
}

void WSLCVirtualMachine::Mount(LPCSTR Source, LPCSTR Target, LPCSTR Type, LPCSTR Options, ULONG Flags)
{
    std::lock_guard lock{m_lock};

    Mount(m_initChannel, Source, Target, Type, Options, Flags);
}

void WSLCVirtualMachine::Mount(shared::SocketChannel& Channel, LPCSTR Source, LPCSTR Target, LPCSTR Type, LPCSTR Options, ULONG Flags)
{
    static_assert(WSLCMountFlagsNone == WSLC_MOUNT::None);
    static_assert(WSLCMountFlagsReadOnly == WSLC_MOUNT::ReadOnly);
    static_assert(WSLCMountFlagsChroot == WSLC_MOUNT::Chroot);
    static_assert(WSLCMountFlagsWriteableOverlayFs == WSLC_MOUNT::OverlayFs);

    wsl::shared::MessageWriter<WSLC_MOUNT> message;

    auto optionalAdd = [&](auto value, unsigned int& index) {
        if (value != nullptr)
        {
            message.WriteString(index, value);
        }
    };

    optionalAdd(Source, message->SourceIndex);
    optionalAdd(Target, message->DestinationIndex);
    optionalAdd(Type, message->TypeIndex);
    optionalAdd(Options, message->OptionsIndex);
    message->Flags = Flags;

    const auto& response = Channel.Transaction<WSLC_MOUNT>(message.Span());

    WSL_LOG(
        "WSLCMount",
        TraceLoggingValue(Source == nullptr ? "<null>" : Source, "Source"),
        TraceLoggingValue(Target == nullptr ? "<null>" : Target, "Target"),
        TraceLoggingValue(Type == nullptr ? "<null>" : Type, "Type"),
        TraceLoggingValue(Options == nullptr ? "<null>" : Options, "Options"),
        TraceLoggingValue(Flags, "Flags"),
        TraceLoggingValue(response.Result, "Result"));

    THROW_HR_IF(E_FAIL, response.Result != 0);
}

void WSLCVirtualMachine::MountModules(shared::SocketChannel& Channel, LPCSTR Source)
{
    wsl::shared::MessageWriter<WSLC_MOUNT_MODULES> message;
    message.WriteString(message->SourceIndex, Source);

    const auto& response = Channel.Transaction<WSLC_MOUNT_MODULES>(message.Span());

    WSL_LOG("WSLCMountModules", TraceLoggingValue(Source, "Source"), TraceLoggingValue(response.Result, "Result"));

    THROW_HR_IF(E_FAIL, response.Result != 0);
}

void WSLCVirtualMachine::MountVirtioFsChild(shared::SocketChannel& Channel, LPCSTR Source, LPCSTR ChildName, LPCSTR Target, LPCSTR Options, ULONG Flags)
{
    wsl::shared::MessageWriter<WSLC_MOUNT_VIRTIOFS> message;
    message.WriteString(message->SourceIndex, Source);
    message.WriteString(message->ChildNameIndex, ChildName);
    message.WriteString(message->DestinationIndex, Target);
    message.WriteString(message->TypeIndex, "virtiofs");
    message.WriteString(message->OptionsIndex, Options);
    message->Flags = Flags;

    const auto& response = Channel.Transaction<WSLC_MOUNT_VIRTIOFS>(message.Span());

    WSL_LOG(
        "WSLCMountVirtioFsChild",
        TraceLoggingValue(Source, "Source"),
        TraceLoggingValue(ChildName, "ChildName"),
        TraceLoggingValue(Target, "Target"),
        TraceLoggingValue(Options, "Options"),
        TraceLoggingValue(Flags, "Flags"),
        TraceLoggingValue(response.Result, "Result"));

    THROW_HR_IF(E_FAIL, response.Result != 0);
}

int32_t WSLCVirtualMachine::ExpectClosedChannelOrError(wsl::shared::SocketChannel& Channel)
{
    auto [response, span] = Channel.ReceiveMessageOrClosed<RESULT_MESSAGE<int32_t>>();
    if (response != nullptr)
    {
        return response->Result;
    }
    else
    {
        return 0;
    }
}

void WSLCVirtualMachine::Signal(_In_ LONG Pid, _In_ int Signal)
{
    std::lock_guard lock(m_lock);

    WSLC_SIGNAL message;
    message.Pid = Pid;
    message.Signal = Signal;
    const auto& response = m_initChannel.Transaction(message, nullptr, m_initChannelTimeout);

    THROW_HR_IF(E_FAIL, response.Result != 0);
}

void WSLCVirtualMachine::LaunchPortRelay()
{
    WI_ASSERT(!m_portRelayChannelRead);

    auto [_, __, channel] = Fork(WSLC_FORK::ForkType::Process);

    std::lock_guard lock(m_portRelaylock);
    auto relayPort = channel.Transaction<WSLC_PORT_RELAY>();

    // wslrelay uses synchronous I/O on its ends. This process uses overlapped I/O so requests can be interrupted.
    wil::unique_hfile readPipe;
    wil::unique_hfile writePipe;
    std::tie(readPipe, m_portRelayChannelWrite) = wsl::windows::common::wslutil::OpenAnonymousPipe(0, false, true);
    std::tie(m_portRelayChannelRead, writePipe) = wsl::windows::common::wslutil::OpenAnonymousPipe(0, true, false);

    // TODO: move the port relay infra into this process. Create a thread, pass handle ownership to thread, refactor and remove
    // wslrelaymode. wsl::windows::wslrelay::localhost::RunWSLCPortRelay(
    //     readPipe.release(), writePipe.release(), m_vmId, relayPort.Result, m_vmTerminatingEvent.get());

    wsl::windows::common::helpers::SetHandleInheritable(readPipe.get());
    wsl::windows::common::helpers::SetHandleInheritable(writePipe.get());
    wsl::windows::common::helpers::SetHandleInheritable(m_vmTerminatingEvent.get());

    auto path = wsl::windows::common::wslutil::GetBasePath() / L"wslrelay.exe";

    auto cmd = std::format(
        L"\"{}\" {} {} {} {} {} {} {} {}",
        path,
        wslrelay::mode_option,
        static_cast<int>(wslrelay::RelayMode::WSLCPortRelay),
        wslrelay::exit_event_option,
        HandleToUlong(m_vmTerminatingEvent.get()),
        wslrelay::port_option,
        relayPort.Result,
        wslrelay::vm_id_option,
        m_vmId);

    WSL_LOG("LaunchWslRelay", TraceLoggingValue(cmd.c_str(), "cmd"));

    wsl::windows::common::SubProcess process{nullptr, cmd.c_str()};
    process.SetStdHandles(readPipe.get(), writePipe.get(), nullptr);
    process.InheritHandle(m_vmTerminatingEvent.get());
    process.SetJobObject(m_processJobObject.get());
    process.Start();
}

void WSLCVirtualMachine::MapRelayPort(_In_ int Family, _In_ unsigned short WindowsPort, _In_ unsigned short LinuxPort, _In_ bool Remove)
{
    std::lock_guard lock(m_portRelaylock);

    THROW_HR_IF(E_ILLEGAL_STATE_CHANGE, !m_portRelayChannelWrite);

    WSLC_MAP_PORT message;
    message.WindowsPort = WindowsPort;
    message.LinuxPort = LinuxPort;
    message.AddressFamily = Family;
    message.Stop = Remove;

    // An interrupted or failed exchange leaves the channel out of sync, so close it. wslrelay exits once its input closes.
    auto closeChannel = wil::scope_exit([&]() {
        m_portRelayChannelWrite.reset();
        m_portRelayChannelRead.reset();
    });

    using io::MultiHandleWait;

    MultiHandleWait wait;
    std::vector<char> response;

    // Any I/O failure ends the exchange. The incomplete response is reported below.
    auto onError = [&]() {
        LOG_CAUGHT_EXCEPTION();
        wait.Cancel();
    };

    wait.AddHandle(
        std::make_unique<io::WriteHandle>(HandleWrapper{m_portRelayChannelWrite.get()}, gslhelpers::struct_as_writeable_bytes(message)),
        MultiHandleWait::None,
        onError);

    wait.AddHandle(
        std::make_unique<io::ReadHandle>(
            HandleWrapper{m_portRelayChannelRead.get()},
            [&](const gsl::span<char>& buffer) {
                response.insert(response.end(), buffer.begin(), buffer.end());
                if (response.size() >= sizeof(HRESULT))
                {
                    wait.Cancel();
                }
            }),
        MultiHandleWait::None,
        onError);

    for (const auto event : {m_vmTerminatingEvent.get(), m_sessionTerminatingEvent})
    {
        wait.AddHandle(std::make_unique<io::EventHandle>(event), MultiHandleWait::CancelOnCompleted | MultiHandleWait::NeedNotComplete);
    }

    wait.Run({});

    THROW_HR_IF_MSG(E_ABORT, response.size() != sizeof(HRESULT), "Port relay exchange interrupted, %zu response bytes", response.size());

    closeChannel.release();

    HRESULT result = E_UNEXPECTED;
    std::memcpy(&result, response.data(), sizeof(result));

    THROW_IF_FAILED_MSG(result, "Failed to map port: WindowsPort=%d, LinuxPort=%d, Family=%d, Remove=%d", WindowsPort, LinuxPort, Family, Remove);
}

void WSLCVirtualMachine::MapPort(VMPortMapping& Mapping)
{
    THROW_HR_IF_MSG(E_INVALIDARG, !Mapping.VmPort, "Can't map a VM port without an allocated port");

    if (m_networkingMode == WSLCNetworkingModeNone)
    {
        THROW_HR_MSG(E_ILLEGAL_STATE_CHANGE, "Port mapping is not supported with the current networking mode");
    }
    else if (UseWslRelayPortForwarding())
    {
        THROW_HR_IF_MSG(
            HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED),
            !Mapping.IsLocalhost() || Mapping.Protocol != IPPROTO_TCP,
            "Unsupported port mapping for the wslrelay port relay: %hs, protocol: %i",
            Mapping.BindingAddressString().c_str(),
            Mapping.Protocol);

        MapRelayPort(Mapping.BindAddress.si_family, Mapping.HostPort(), Mapping.VmPort->Port(), false);
    }
    else if (m_networkingMode == WSLCNetworkingModeConsomme)
    {
        USHORT allocatedHostPort = 0;
        auto result = m_vm->MapVirtioNetPort(
            Mapping.HostPort(), Mapping.VmPort->Port(), Mapping.Protocol, Mapping.BindingAddressString().c_str(), &allocatedHostPort);

        if (FAILED(result))
        {
            auto portString = std::format(
                "{}:{}/{}",
                Mapping.IsIPv6() ? std::format("[{}]", Mapping.BindingAddressString()) : Mapping.BindingAddressString(),
                Mapping.HostPort(),
                Mapping.Protocol == IPPROTO_TCP ? "tcp" : "udp");

            THROW_HR_WITH_USER_ERROR(result, shared::Localization::MessageFailedToMapPort(portString, common::wslutil::GetErrorString(result)));
        }

        // For anonymous binds, write back the allocated host port.
        if (Mapping.HostPort() == WSLC_EPHEMERAL_PORT)
        {
            WSL_LOG(
                "AllocatedHostPort",
                TraceLoggingValue(allocatedHostPort, "HostPort"),
                TraceLoggingValue(Mapping.VmPort->Port(), "GuestPort"));
            Mapping.SetHostPort(allocatedHostPort);
        }
    }
    else
    {
        THROW_HR_MSG(E_UNEXPECTED, "Unexpected networking mode: %i", m_networkingMode);
    }

    Mapping.Attach(*this);
}

void WSLCVirtualMachine::UnmapPort(VMPortMapping& Mapping)
{
    THROW_HR_IF_MSG(E_INVALIDARG, !Mapping.VmPort, "Can't unmap a VM port without an allocated port");

    if (m_networkingMode == WSLCNetworkingModeNone)
    {
        THROW_HR_MSG(E_ILLEGAL_STATE_CHANGE, "Port mapping is not supported with the current networking mode");
    }
    else if (UseWslRelayPortForwarding())
    {
        MapRelayPort(Mapping.BindAddress.si_family, Mapping.HostPort(), Mapping.VmPort->Port(), true);
    }
    else if (m_networkingMode == WSLCNetworkingModeConsomme)
    {
        THROW_IF_FAILED(m_vm->UnmapVirtioNetPort(
            Mapping.HostPort(), Mapping.VmPort->Port(), Mapping.Protocol, Mapping.BindingAddressString().c_str()));
    }
    else
    {
        THROW_HR_MSG(E_UNEXPECTED, "Unexpected networking mode: %i", m_networkingMode);
    }

    Mapping.Detach();
}

HRESULT WSLCVirtualMachine::MountWindowsFolder(_In_ LPCWSTR WindowsPath, _In_ LPCSTR LinuxPath, _In_ BOOL ReadOnly)
{
    return MountWindowsFolderImpl(WindowsPath, LinuxPath, ReadOnly ? WSLCMountFlagsReadOnly : WSLCMountFlagsNone);
}

HRESULT WSLCVirtualMachine::MountWindowsFolderImpl(_In_ LPCWSTR WindowsPath, _In_ LPCSTR LinuxPath, _In_ WSLCMountFlags Flags)
try
{
    std::filesystem::path path(WindowsPath);
    THROW_HR_IF_MSG(E_INVALIDARG, !path.is_absolute(), "Path is not absolute: '%ls'", WindowsPath);
    THROW_HR_IF_MSG(
        HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND), !std::filesystem::is_directory(path), "Path is not a directory: '%ls'", WindowsPath);

    THROW_HR_IF_MSG(E_INVALIDARG, LinuxPath[0] != '/', "Mountpoint is not absolute: '%hs'", LinuxPath);

    const bool readOnly = WI_IsFlagSet(Flags, WSLCMountFlagsReadOnly);
    GUID shareGuid{};

    std::unique_lock lock(m_lock);

    // Verify that this folder isn't already mounted.
    auto it = m_mountedWindowsFolders.find(LinuxPath);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), it != m_mountedWindowsFolders.end());

    // Delegate to IWSLCVirtualMachine for the privileged share creation.
    THROW_IF_FAILED(m_vm->AddShare(WindowsPath, readOnly, &shareGuid));

    m_mountedWindowsFolders.emplace(LinuxPath, shareGuid);

    auto deleteOnFailure = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
        if (!lock.owns_lock())
        {
            lock.lock();
        }

        auto mountIt = m_mountedWindowsFolders.find(LinuxPath);
        if (WI_VERIFY(mountIt != m_mountedWindowsFolders.end()))
        {
            m_mountedWindowsFolders.erase(mountIt);
            LOG_IF_FAILED(m_vm->RemoveShare(shareGuid));
        }
    });

    auto [_, __, channel] = Fork(WSLC_FORK::Thread);

    lock.unlock();

    // Create the guest mount
    auto shareName = shared::string::GuidToString<char>(shareGuid, shared::string::None);
    if (!FeatureEnabled(WslcFeatureFlagsVirtioFs))
    {
        WSLC_CONNECT message;
        message.HostPort = LX_INIT_UTILITY_VM_PLAN9_PORT;

        auto fd = channel.Transaction(message).Result;
        THROW_HR_IF_MSG(E_FAIL, fd < 0, "WSLC_CONNECT failed with %i", fd);

        auto mountOptions = std::format(
            "{},msize={},trans=fd,rfdno={},wfdno={},aname={},cache=mmap", readOnly ? "ro" : "rw", LX_INIT_UTILITY_VM_PLAN9_BUFFER_SIZE, fd, fd, shareName);

        Mount(channel, shareName.c_str(), LinuxPath, "9p", mountOptions.c_str(), Flags);
    }
    else
    {
        std::string options = readOnly ? "ro" : "rw";
        MountVirtioFsChild(channel, LX_INIT_DRVFS_VIRTIO_TAG, shareName.c_str(), LinuxPath, options.c_str(), Flags);
    }

    deleteOnFailure.release();

    // Pass changes made on Windows on to the guest's inotify watchers (see WSLC_REPLAY_CHANGES). The mount works without it.
    if (!readOnly)
    {
        try
        {
            auto watcher = std::make_unique<FolderChangeWatcher>(
                path, [this, mountPoint = std::string{LinuxPath}](const std::vector<std::string>& Paths) {
                    ReplayFolderChanges(mountPoint, Paths);
                });

            // Released before the watcher is destroyed on failure: its thread may be waiting for the lock.
            lock.lock();
            auto unlock = wil::scope_exit([&]() { lock.unlock(); });
            m_folderWatchers.emplace(LinuxPath, std::move(watcher));
        }
        CATCH_LOG_MSG("Failed to watch '%ls' for changes", WindowsPath);
    }

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCVirtualMachine::UnmountWindowsFolder(_In_ LPCSTR LinuxPath)
try
{
    // Stopped once the lock is released: its thread may be waiting for it.
    std::unique_ptr<FolderChangeWatcher> watcher;

    std::lock_guard lock(m_lock);

    // Verify that this folder is mounted.
    auto it = m_mountedWindowsFolders.find(LinuxPath);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), it == m_mountedWindowsFolders.end());

    if (auto watcherIt = m_folderWatchers.find(LinuxPath); watcherIt != m_folderWatchers.end())
    {
        watcher = std::move(watcherIt->second);
        m_folderWatchers.erase(watcherIt);
    }

    // Unmount the folder from the guest.
    auto result = wil::ResultFromException([&]() { Unmount(LinuxPath); });
    THROW_HR_IF(result, FAILED(result) && result != HRESULT_FROM_WIN32(ERROR_NOT_FOUND));

    auto shareId = it->second;

    // Delegate to IWSLCVirtualMachine for the privileged share removal.
    THROW_IF_FAILED(m_vm->RemoveShare(shareId));

    m_mountedWindowsFolders.erase(it);

    return S_OK;
}
CATCH_RETURN();

void WSLCVirtualMachine::ReplayFolderChanges(_In_ const std::string& LinuxPath, _In_ const std::vector<std::string>& Paths)
try
{
    wsl::shared::MessageWriter<WSLC_REPLAY_CHANGES> message;
    message.WriteString(message->MountPointIndex, LinuxPath);
    const auto pointers = wsl::shared::string::StringPointersFromArray(Paths, false);
    message.WriteStringArray(message->PathsIndex, pointers.data(), pointers.size());

    // Held throughout, so that the folder isn't unmounted meanwhile.
    std::lock_guard lock{m_lock};
    if (m_vmTerminatingEvent.is_signaled() || !m_mountedWindowsFolders.contains(LinuxPath))
    {
        return;
    }

    auto [_, __, channel] = Fork(WSLC_FORK::Thread);
    const auto& response = channel.Transaction<WSLC_REPLAY_CHANGES>(message.Span(), nullptr, m_initChannelTimeout);
    LOG_HR_IF_MSG(E_FAIL, response.Result != 0, "Failed to replay changes in '%hs': %d", LinuxPath.c_str(), response.Result);
}
CATCH_LOG();

void WSLCVirtualMachine::MountGpuLibraries(_In_ LPCSTR LibrariesMountPoint, _In_ LPCSTR DriversMountpoint)
{
    if (!FeatureEnabled(WslcFeatureFlagsGPU))
    {
        return;
    }

    auto windowsPath = wil::GetWindowsDirectoryW<std::wstring>();

    // Mount drivers.
    THROW_IF_FAILED(MountWindowsFolderImpl(
        std::format(L"{}\\System32\\DriverStore\\FileRepository", windowsPath).c_str(), DriversMountpoint, WSLCMountFlagsReadOnly));

    // Mount the inbox libraries.
    auto inboxLibPath = std::format(L"{}\\System32\\lxss\\lib", windowsPath);
    std::optional<std::string> inboxLibMountPoint;
    if (std::filesystem::is_directory(inboxLibPath))
    {
        inboxLibMountPoint = std::format("{}/inbox", LibrariesMountPoint);
        THROW_IF_FAILED(MountWindowsFolderImpl(inboxLibPath.c_str(), inboxLibMountPoint->c_str(), WSLCMountFlagsReadOnly));
    }

    // Mount the packaged libraries.
#ifdef WSL_GPU_LIB_PATH

    auto packagedLibPath = std::filesystem::path(TEXT(WSL_GPU_LIB_PATH));

#else

    auto packagedLibPath = wslutil::GetBasePath() / L"lib";

#endif

    if (inboxLibMountPoint.has_value())
    {
        // Mount an overlay containing both inbox and packaged libraries (the packaged mount takes precedence).
        auto packagedLibMountPoint = std::format("{}/packaged", LibrariesMountPoint);
        THROW_IF_FAILED(MountWindowsFolderImpl(packagedLibPath.c_str(), packagedLibMountPoint.c_str(), WSLCMountFlagsReadOnly));

        Mount(
            m_initChannel,
            "none",
            LibrariesMountPoint,
            "overlay",
            std::format("lowerdir={}:{}", packagedLibMountPoint, inboxLibMountPoint.value()).c_str(),
            0);
    }
    else
    {
        // If the inbox libraries are not present, mount the packaged libraries directly at final location (no overlay needed).
        THROW_IF_FAILED(MountWindowsFolderImpl(packagedLibPath.c_str(), LibrariesMountPoint, WSLCMountFlagsReadOnly));
    }
}
void WSLCVirtualMachine::OnSessionTerminated()
{
    std::lock_guard lock{m_lock};

    // Don't cancel init transactions on the session termination event, since that event is set.
    m_initChannel.SetExitEvents({m_vmTerminatingEvent.get()});

    // Set a lower timeout for init transactions since we're terminating.
    m_initChannelTimeout = 15 * 1000;
}

std::shared_ptr<VmPortAllocation> WSLCVirtualMachine::TryAllocatePort(uint16_t Port, int Family, int Protocol)
{
    std::lock_guard lock{m_reservations->Mutex};

    WSL_LOG("AllocatePort", TraceLoggingValue(Port, "Port"));

    if (!m_reservations->Ports.insert(Port).second)
    {
        return {};
    }

    // Roll the reservation back if the allocation object can't be created: nothing owns the port
    // until the shared_ptr exists, so it would otherwise stay marked in use for the VM's lifetime.
    auto reservationCleanup = wil::scope_exit([&]() { m_reservations->Ports.erase(Port); });
    auto allocation = std::make_shared<VmPortAllocation>(Port, Family, Protocol, m_reservations);
    reservationCleanup.release();

    return allocation;
}

std::shared_ptr<VmPortAllocation> WSLCVirtualMachine::AllocatePort(int Family, int Protocol)
{
    std::lock_guard lock{m_reservations->Mutex};

    for (uint32_t i = CONTAINER_PORT_RANGE.first; i <= CONTAINER_PORT_RANGE.second; i++)
    {
        uint16_t port = static_cast<uint16_t>(i);
        if (!m_reservations->Ports.contains(port))
        {
            WI_VERIFY(m_reservations->Ports.insert(port).second);

            auto reservationCleanup = wil::scope_exit([&]() { m_reservations->Ports.erase(port); });
            auto allocation = std::make_shared<VmPortAllocation>(port, Family, Protocol, m_reservations);
            reservationCleanup.release();

            return allocation;
        }
    }

    // Fail if we couldn't find a port.
    THROW_HR_MSG(HRESULT_FROM_WIN32(ERROR_NO_SYSTEM_RESOURCES), "Failed to allocate port");
}

wil::unique_socket WSLCVirtualMachine::ConnectUnixSocket(const char* Path)
{
    auto [_, __, channel] = Fork(WSLC_FORK::Thread);

    shared::MessageWriter<WSLC_UNIX_CONNECT> message;
    message.WriteString(message->PathOffset, Path);

    auto result = channel.Transaction<WSLC_UNIX_CONNECT>(message.Span());

    THROW_HR_IF_MSG(E_FAIL, result.Result < 0, "Failed to connect to unix socket: '%hs', %i", Path, result.Result);

    return channel.Release();
}

void WSLCVirtualMachine::CollectCrashDumps(wil::unique_socket&& listenSocket)
{
    // No impersonation needed - the session process already runs as the user.
    wslutil::SetThreadDescription(L"CrashDumpCollection");

    const auto coInit = wil::CoInitializeEx(COINIT_MULTITHREADED);

    const auto crashDumpFolder = filesystem::GetTempFolderPath(GetCurrentProcessToken()) / L"wslc-crashes";

    while (!m_vmTerminatingEvent.is_signaled())
    {
        try
        {
            auto socket = wsl::windows::common::socket::CancellableAccept(listenSocket.get(), INFINITE, m_vmTerminatingEvent.get());
            if (!socket)
            {
                // VM is exiting.
                break;
            }

            constexpr DWORD timeout = 30 * 1000;
            THROW_LAST_ERROR_IF(setsockopt(socket->get(), SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout)) == SOCKET_ERROR);

            auto channel = wsl::shared::SocketChannel{
                std::move(socket.value()), "crash_dump", {m_vmTerminatingEvent.get(), m_sessionTerminatingEvent}};

            auto transaction = channel.ReceiveTransaction();
            gsl::span<gsl::byte> responseSpan;
            const auto& message = transaction.Receive<LX_PROCESS_CRASH>(&responseSpan);

            const auto bufferSize = responseSpan.size_bytes() - offsetof(LX_PROCESS_CRASH, Buffer);
            const std::string process(message.Buffer, strnlen(message.Buffer, bufferSize));

            const auto crashPid = message.Pid;
            const auto crashSignal = message.Signal;
            const auto crashTimestamp = message.Timestamp;

            constexpr auto dumpExtension = ".dmp";
            constexpr auto dumpPrefix = "wsl-crash";

            auto filename = std::format("{}-{}-{}-{}-{}{}", dumpPrefix, crashTimestamp, crashPid, process, crashSignal, dumpExtension);

            std::replace_if(
                filename.begin(),
                filename.end(),
                [](char e) { return !std::isalnum(static_cast<unsigned char>(e)) && e != '.' && e != '-'; },
                '_');

            auto fullPath = crashDumpFolder / filename;

            WSL_LOG(
                "WSLCLinuxCrash",
                TraceLoggingValue(fullPath.c_str(), "FullPath"),
                TraceLoggingValue(crashPid, "Pid"),
                TraceLoggingValue(crashSignal, "Signal"),
                TraceLoggingValue(process.c_str(), "process"));

            filesystem::EnsureDirectory(crashDumpFolder.c_str());

            // Only delete files that:
            // - have the temporary flag set
            // - start with 'wsl-crash'
            // - end in .dmp
            //
            // This logic is here to prevent accidental user file deletion
            auto pred = [&dumpExtension, &dumpPrefix](const auto& e) {
                return WI_IsFlagSet(GetFileAttributes(e.path().c_str()), FILE_ATTRIBUTE_TEMPORARY) && e.path().has_extension() &&
                       e.path().extension() == dumpExtension && e.path().has_filename() &&
                       e.path().filename().string().find(dumpPrefix) == 0;
            };

            wslutil::EnforceFileLimit(crashDumpFolder.c_str(), 10, pred);

            wil::unique_hfile file{CreateFileW(fullPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr)};
            THROW_LAST_ERROR_IF(!file);

            transaction.SendResultMessage<std::int32_t>(0);
            relay::InterruptableRelay(reinterpret_cast<HANDLE>(channel.Socket()), file.get(), nullptr);

            file.reset();

            // Notify the session that a crash dump has been fully written. The session fans out
            // to any registered ICrashDumpCallback subscribers. Failures are caller-handled.
            if (m_onCrashDump)
            {
                m_onCrashDump(fullPath.wstring(), process, crashPid, crashSignal, crashTimestamp);
            }
        }
        CATCH_LOG()
    }
}
