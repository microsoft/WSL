/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    WSLCVirtualMachine.h

Abstract:

    WSLCVirtualMachine manages the client-side lifecycle of a WSLC virtual machine.

    The VM is created via IWSLCVirtualMachine (running in the SYSTEM service), and this class
    connects to the existing VM for unprivileged operations. Privileged operations
    like AttachDisk and AddShare are delegated back to IWSLCVirtualMachine.

--*/
#pragma once
#include "wslc.h"
#include "hcs.hpp"
#include "WSLCProcess.h"
#include "WSLCContainerMetadata.h"
#include "FolderChangeWatcher.h"
#include <thread>
#include <filesystem>
#include <optional>
#include <set>

namespace wsl::windows::service::wslc {

enum WSLCMountFlags
{
    WSLCMountFlagsNone = 0,
    WSLCMountFlagsReadOnly = 1,
    WSLCMountFlagsChroot = 2,
    WSLCMountFlagsWriteableOverlayFs = 4,
};

enum WSLCFdType
{
    WSLCFdTypeDefault = 0,
    WSLCFdTypeTty = 1,
    WSLCFdTypeTtyControl = 2,
};

struct WSLCProcessFd
{
    LONG Fd{};
    WSLCFdType Type{};
};

class WSLCVirtualMachine;

// This structure is used to keep track of tracked processes.
// It cannot be stored inside WSLCVirtualMachine because process references can outlive the VM.
struct VMProcessRegistry
{
    std::mutex Mutex;
    std::vector<std::weak_ptr<VMProcessControl>> Processes;
};

// Owns the set of in-use VM-side port numbers for a single VM instance. Held by shared_ptr from the
// VM (sole owner) and referenced weakly by each VmPortAllocation, so a VM teardown drops every
// reservation and any surviving allocation self-neuters instead of dangling into a freed VM.
struct VmPortReservations
{
    std::mutex Mutex;
    std::set<uint16_t> Ports;
};

struct VmPortAllocation
{
    NON_COPYABLE(VmPortAllocation);

    VmPortAllocation(uint16_t port, int Family, int Protocol, std::weak_ptr<VmPortReservations> reservations);
    VmPortAllocation(VmPortAllocation&& Other);
    ~VmPortAllocation();

    VmPortAllocation& operator=(VmPortAllocation&& Other);

    void Reset();
    void Release();
    uint16_t Port() const;
    int Family() const;
    int Protocol() const;

private:
    uint16_t m_port{};
    int m_family{};
    int m_protocol{};
    std::weak_ptr<VmPortReservations> m_reservations;
};

struct VMPortMapping
{
    NON_COPYABLE(VMPortMapping);

    VMPortMapping(int Protocol, int Family, uint16_t Port, const char* Address);
    ~VMPortMapping();

    VMPortMapping(VMPortMapping&& Other);
    VMPortMapping& operator=(VMPortMapping&& Other);

    void AssignVmPort(const std::shared_ptr<VmPortAllocation>& Port);

    void Unmap();
    void Release();
    bool IsLocalhost() const;
    bool IsIPv6() const;
    std::string BindingAddressString() const;
    void Attach(WSLCVirtualMachine& Vm);
    void Detach();
    uint16_t HostPort() const;
    void SetHostPort(uint16_t port);

    static VMPortMapping LocalhostTcpMapping(int Family, uint16_t WindowsPort);
    static VMPortMapping FromWSLCPortMapping(const ::WSLCPortMapping& Mapping);
    static VMPortMapping FromContainerMetaData(const wslc::WSLCPortMapping& Mapping);

    int Protocol{};
    std::shared_ptr<VmPortAllocation> VmPort;
    SOCKADDR_INET BindAddress{};

private:
    static SOCKADDR_INET ParseBindingAddress(int Family, uint16_t Port, const char* Address);

    WSLCVirtualMachine* Vm{};
};

class WSLCVirtualMachine
{
public:
    static inline const char* c_gpuLibrariesPath = "/usr/lib/wsl/lib";
    static inline const char* c_gpuDriversPath = "/usr/lib/wsl/drivers";

    // Path where the guest init writes the BuildKit source-policy JSON when the
    // WSLContainerRegistryAllowlist policy is configured. /run is tmpfs, so the file
    // disappears on VM shutdown.
    static inline const char* c_buildKitPolicyPath = "/run/wsl/buildkit-policy.json";

    // Snapshot of the WSLContainerRegistryAllowlist policy taken at VM boot. A read failure
    // throws from Initialize; NotConfigured/Configured are the only states BuildImage sees.
    enum class BuildKitPolicyState
    {
        NotConfigured,
        Configured
    };

    struct ConnectedSocket
    {
        int Fd = -1;
        wil::unique_socket Socket;
    };

    using TPrepareCommandLine = std::function<void(const std::vector<ConnectedSocket>&)>;

    // Invoked when a Linux process crash dump has been written to disk. The arguments mirror
    // ICrashDumpCallback::OnCrashDump. The VM owns producing crash events; the session owns
    // fanning them out to any registered COM callbacks.
    using TOnCrashDump =
        std::function<void(const std::wstring& DumpPath, const std::string& ProcessName, ULONG Pid, ULONG Signal, ULONGLONG Timestamp)>;

    WSLCVirtualMachine(_In_ IWSLCVirtualMachine* Vm, _In_ const WSLCSessionInitSettings* Settings, _In_ HANDLE SessionTerminatingEvent, _In_ TOnCrashDump&& OnCrashDump);
    ~WSLCVirtualMachine();

    void Initialize();

    void MapPort(VMPortMapping& Mapping);
    void UnmapPort(VMPortMapping& Mapping);
    void Unmount(_In_ const char* Path);

    HRESULT MountWindowsFolder(_In_ LPCWSTR WindowsPath, _In_ LPCSTR LinuxPath, _In_ BOOL ReadOnly);
    HRESULT UnmountWindowsFolder(_In_ LPCSTR LinuxPath);

    BuildKitPolicyState GetBuildKitPolicyState() const
    {
        return m_buildKitPolicyState;
    }

    void Signal(_In_ LONG Pid, _In_ int Signal);

    void OnSessionTerminated();

    std::shared_ptr<VmPortAllocation> TryAllocatePort(uint16_t Port, int Family, int Protocol);
    std::shared_ptr<VmPortAllocation> AllocatePort(int Family, int Protocol);

    Microsoft::WRL::ComPtr<WSLCProcess> CreateLinuxProcess(
        _In_ LPCSTR Executable,
        _In_ const WSLCProcessOptions& Options,
        _In_ ULONG TtyRows = 0,
        _In_ ULONG TtyColumns = 0,
        int* Errno = nullptr,
        const TPrepareCommandLine& PrepareCommandLine = [](const auto&) {});

    std::pair<ULONG, std::string> AttachDisk(_In_ PCWSTR Path, _In_ BOOL ReadOnly);
    void DetachDisk(_In_ ULONG Lun);
    void Ext4Format(_In_ const std::string& Device, _In_ std::optional<uint32_t> Uid = std::nullopt, _In_ std::optional<uint32_t> Gid = std::nullopt);
    void Mount(_In_ LPCSTR Source, _In_ LPCSTR Target, _In_ LPCSTR Type, _In_ LPCSTR Options, _In_ ULONG Flags);
    void RemoveDirectory(_In_ const std::string& Path);
    std::vector<std::string> ListDirectory(_In_ const std::string& Path);

    void WriteGuestFile(_In_ const std::string& Path, _In_ std::string_view Content, _In_ unsigned int Flags = WSLCWriteFileFlagsNone);

    // Throws HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) if the file doesn't exist, and
    // HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE) if it is larger than MaxSize.
    std::string ReadGuestFile(_In_ const std::string& Path, _In_ size_t MaxSize);

    wil::unique_socket ConnectUnixSocket(_In_ const char* Path);
    std::tuple<int32_t, int32_t, wsl::shared::SocketChannel> Fork(enum WSLC_FORK::ForkType Type);

    // Returns an event that is signaled when the VM is being terminated.
    // Use this to cancel pending operations.
    HANDLE TerminatingEvent() const
    {
        return m_vmTerminatingEvent.get();
    }

    // Retrieves the cached termination reason and details from the underlying VM.
    HRESULT GetTerminationReason(_Out_ WSLCVirtualMachineTerminationReason* Reason, _Out_ LPWSTR* Details) const
    {
        return m_vm->GetTerminationReason(Reason, Details);
    }

    GUID VmId() const
    {
        return m_vmId;
    }

    bool FeatureEnabled(WSLCFeatureFlags Flag) const;

    WSLCNetworkingMode NetworkingMode() const;

    // True when port forwarding goes through the userspace wslrelay path (NAT mode, or Consomme with
    // the wslrelay feature flag). That relay only supports TCP localhost mappings.
    bool UseWslRelayPortForwarding() const;

private:
    void MapRelayPort(_In_ int Family, _In_ unsigned short WindowsPort, _In_ unsigned short LinuxPort, _In_ bool Remove);

    void ConfigureLocalhost();

    // Initial setup during Connect()
    void ConfigureNetworking();

    // Queries the guest kernel for per-VM capabilities (currently the hv_pci swiotlb pool
    // reserved at boot) and forwards them to the service before virtio devices are created.
    // Called after the root filesystem is mounted.
    void ReadGuestCapabilities();

    // Reads the WSLContainerRegistryAllowlist policy from the registry and, when configured,
    // hands the BuildKit source-policy JSON to the guest init for materialisation. Cached in
    // m_buildKitPolicyState for BuildImage to consult per build.
    void ConfigureBuildKitPolicy();

    static void Mount(wsl::shared::SocketChannel& Channel, LPCSTR Source, _In_ LPCSTR Target, _In_ LPCSTR Type, _In_ LPCSTR Options, _In_ ULONG Flags);
    static void MountModules(wsl::shared::SocketChannel& Channel, _In_ LPCSTR Source);
    static void MountVirtioFsChild(
        wsl::shared::SocketChannel& Channel, _In_ LPCSTR Source, _In_ LPCSTR ChildName, _In_ LPCSTR Target, _In_ LPCSTR Options, _In_ ULONG Flags);
    void MountGpuLibraries(_In_ LPCSTR LibrariesMountPoint, _In_ LPCSTR DriversMountpoint);

    Microsoft::WRL::ComPtr<WSLCProcess> CreateLinuxProcessImpl(
        _In_ LPCSTR Executable,
        _In_ const WSLCProcessOptions& Options,
        _In_ const std::vector<WSLCProcessFd>& Fds = {},
        _In_ ULONG TtyRows = 0,
        _In_ ULONG TtyColumns = 0,
        int* Errno = nullptr,
        const TPrepareCommandLine& PrepareCommandLine = [](const auto&) {});

    std::tuple<int32_t, int32_t, wsl::shared::SocketChannel> Fork(
        wsl::shared::SocketChannel& Channel, enum WSLC_FORK::ForkType Type, ULONG TtyRows = 0, ULONG TtyColumns = 0);
    int32_t ExpectClosedChannelOrError(wsl::shared::SocketChannel& Channel);

    ConnectedSocket ConnectSocket(wsl::shared::SocketChannel& Channel, int32_t Fd);
    std::string GetVhdDevicePath(ULONG Lun);
    void LaunchPortRelay();

    HRESULT MountWindowsFolderImpl(_In_ LPCWSTR WindowsPath, _In_ LPCSTR LinuxPath, _In_ WSLCMountFlags Flags = WSLCMountFlagsNone);

    // Passes changes made on Windows to a mounted folder on to the guest's inotify watchers (see WSLC_REPLAY_CHANGES).
    void ReplayFolderChanges(_In_ const std::string& LinuxPath, _In_ const std::vector<std::string>& Paths);

    void WatchForExitedProcesses(wsl::shared::SocketChannel& Channel);

    void CollectCrashDumps(wil::unique_socket&& listenSocket);

    struct AttachedDisk
    {
        std::filesystem::path Path;
        std::string Device;
    };

    // IWSLCVirtualMachine for privileged operations on this VM
    wil::com_ptr<IWSLCVirtualMachine> m_vm;

    WSLCFeatureFlags m_featureFlags{};
    WSLCNetworkingMode m_networkingMode{};
    ULONG m_bootTimeoutMs{};

    std::string m_rootVhdType;

    // Invoked by the crash dump collection thread after a crash dump is fully written.
    // Supplied by the session, which fans out to any registered ICrashDumpCallback subscribers.
    TOnCrashDump m_onCrashDump;

    std::thread m_processExitThread;
    std::thread m_crashDumpThread;

    std::shared_ptr<VmPortReservations> m_reservations = std::make_shared<VmPortReservations>();

    GUID m_vmId{};

    std::shared_ptr<VMProcessRegistry> m_processRegistry = std::make_shared<VMProcessRegistry>();

    wil::unique_event m_vmTerminatingEvent{wil::EventOptions::ManualReset};
    HANDLE m_sessionTerminatingEvent{};

    wsl::shared::SocketChannel m_initChannel;
    DWORD m_initChannelTimeout = 30 * 1000;

    // Swiotlb pool reserved by the guest kernel (zero when the kernel lacks the WSL patch).
    uint64_t m_hvPciSwiotlbBase = 0;
    uint64_t m_hvPciSwiotlbSize = 0;

    BuildKitPolicyState m_buildKitPolicyState{BuildKitPolicyState::NotConfigured};

    // Job object that terminates child processes (wslrelay.exe) when the VM shuts down.
    // Declared before the port relay pipes so it is destroyed after them: any remaining
    // wslrelay.exe is given the chance to exit via the closed pipes / signaled terminating
    // event before the job-close kill kicks in.
    wil::unique_handle m_processJobObject;

    wil::unique_hfile m_portRelayChannelRead;
    wil::unique_hfile m_portRelayChannelWrite;

    std::map<ULONG, AttachedDisk> m_attachedDisks;
    std::map<std::string, GUID> m_mountedWindowsFolders;

    // Watchers of the read-write Windows folders, by mount point. Never stopped under m_lock: their threads take it.
    std::map<std::string, std::unique_ptr<FolderChangeWatcher>> m_folderWatchers;

    std::recursive_mutex m_lock;
    std::mutex m_portRelaylock;
};
} // namespace wsl::windows::service::wslc
