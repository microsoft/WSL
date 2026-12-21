/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    IVirtualMachineBackend.h

Abstract:

    Interface for virtual machine backends, providing a common API for managing VMs across different implementations.

--*/

#pragma once

#include <winsock2.h>
#include <windows.h>
#include <ws2ipdef.h>
#include <windowsdefs.h>
#include <WslDeviceHost.h>
#include <wil/resource.h>
#include <array>
#include <bitset>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>
#include "GuestConnector.h"
#include "defs.h"
#include "stringshared.h"

namespace wsl::windows::common::vm {

inline constexpr UINT64 c_mib = 1024 * 1024;
inline constexpr UINT32 c_maximumDisks = 254;
inline constexpr HRESULT c_notSupported = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);

} // namespace wsl::windows::common::vm

enum class BackendKind
{
    Hcs,
    OpenVmm
};

struct VmInstanceId
{
    GUID VmId{};
    // Required VM identity; unlike request overrides, this token cannot be omitted.
    wil::shared_handle UserToken{};
};

template <typename Tag>
struct VmResourceId
{
    VmInstanceId Owner;
    std::uint64_t Value = 0;
};

struct VmDiskTag;
struct VmDeviceTag;
struct VmShareTag;
struct VmPortBindingTag;
struct VmHostSocketTag;

using VmDiskId = VmResourceId<VmDiskTag>;
using VmDeviceId = VmResourceId<VmDeviceTag>;
using VmShareId = VmResourceId<VmShareTag>;
using VmPortBindingId = VmResourceId<VmPortBindingTag>;
using VmHostSocketId = VmResourceId<VmHostSocketTag>;

// Backends own the extended resource; API methods return only its description by value.
template <typename Description, typename BackendState>
struct VmResource : Description
{
    BackendState Backend;
};

enum class VmFeatureRequest
{
    Disabled,
    Preferred,
    Required
};

enum class VmSelectionPolicy
{
    Required,
    Preferred
};

template <typename T>
struct VmRequestedValue
{
    T Value{};
    VmSelectionPolicy Policy = VmSelectionPolicy::Required;
};

enum class VmFeature
{
    NestedVirtualization,
    PerfmonPmu,
    PerfmonLbr,
    MemoryOvercommit,
    DeferredMemoryCommit,
    ColdDiscard,
    SmallPageMemory,
    HostingProcessNameSuffix,
    PhysicalDisk,
    GuestDmaWindow,
    SerialConsole,
    VirtioFsFileBacked,
    UserModeNatNetwork,
    TcpPortBinding,
    UdpPortBinding,
    Ipv6PortBinding,
    ScopedIpv6PortBinding,
    SavedStateOnCrash,
    // The backend provides virtio console ports.
    VirtioConsole,
    // Saved state is written only when the guest crashes, so requesting it leaves no file in the folder otherwise.
    SavedStateWrittenOnCrash,
    // Network adapters can be added after the VM is created.
    NetworkAdapterHotAdd,
    // The backend can serve Plan 9 file system devices.
    Plan9FileSystem,
    // A virtio-fs device can serve several shares, each under a child name (VmVirtioFsLayout::Aggregate).
    VirtioFsAggregateDevice,
    Count
};

static_assert(static_cast<size_t>(VmFeature::Count) == 23);

enum class VmDiskTransport
{
    Scsi,
    VirtioBlk
};

struct VmPlatformCapabilities
{
    BackendKind Backend;
    VmDiskTransport DiskTransport = VmDiskTransport::Scsi;
    std::bitset<static_cast<size_t>(VmFeature::Count)> Features;
};

enum class VmState
{
    Created,
    Running,
    Stopped,
    Unknown
};

struct GuestServicePort
{
    std::uint32_t Value = 0;
};

// Cancel and finish socket users before replacing or destroying the listener.
struct VmGuestListener
{
    VmGuestListener() = default;
    explicit VmGuestListener(wil::unique_socket ListenerSocket) noexcept;
    NON_COPYABLE(VmGuestListener);
    DEFAULT_MOVABLE(VmGuestListener);

    // Keep an AF_UNIX socket path alive until after the socket is closed.
    wil::unique_hfile SocketFile;
    wil::unique_socket Socket;
};

// An AF_UNIX socket file that relays each accepted connection to a guest service port.
struct VmHostSocket
{
    VmHostSocketId Id;
    GuestServicePort Port;
    std::filesystem::path Path;
};

struct VmProcessorRequest
{
    std::uint32_t Count = 0;
    VmFeatureRequest NestedVirtualization = VmFeatureRequest::Disabled;
    VmFeatureRequest PerfmonPmu = VmFeatureRequest::Disabled;
    VmFeatureRequest PerfmonLbr = VmFeatureRequest::Disabled;
};

struct VmMmioRequest
{
    std::uint64_t HighWindowSizeBytes = 0;
    // The guest address width the high MMIO window must fit below. Backends that place the window at the top of the
    // address space place it below this limit; backends that place it above RAM check the layout against the address
    // width the guest reports instead.
    std::optional<std::uint8_t> MaximumGuestAddressBits;
};

struct VmMemoryRequest
{
    std::uint64_t SizeBytes = 0;
    VmFeatureRequest AllowOvercommit = VmFeatureRequest::Disabled;
    VmFeatureRequest DeferredCommit = VmFeatureRequest::Disabled;
    VmFeatureRequest ColdDiscard = VmFeatureRequest::Disabled;
    VmFeatureRequest SmallPageBacking = VmFeatureRequest::Disabled;
    std::optional<std::uint32_t> FaultClusterSizeShift;
    std::optional<std::uint32_t> DirectMapFaultClusterSizeShift;
    // Order of the page blocks the guest reports back to the host. Reporting blocks smaller than a
    // fault cluster hands back memory the next fault immediately reclaims, so this must be at least
    // as large as the fault cluster size shifts above.
    std::optional<std::uint32_t> PageReportingOrder;
    std::optional<std::wstring> HostingProcessNameSuffix;
};

enum class VmBootMethod
{
    Automatic,
    LinuxDirect,
    Uefi
};

struct VmLinuxBootRequest
{
    std::filesystem::path KernelPath;
    std::filesystem::path InitrdPath;
    VmBootMethod Method = VmBootMethod::Automatic;
    std::wstring KernelCommandLine;
};

enum class VmConsoleRole
{
    EarlyBoot,
    KernelConsole,
    Telemetry,
    DebugShell,
    KernelDebugger
};

struct VmSerialConsole
{
    std::uint32_t Port = 0;
    std::filesystem::path NamedPipe;
};

struct VmVirtioConsole
{
    std::uint32_t Port = 0;
    std::wstring GuestName;
    std::filesystem::path NamedPipe;
};

struct VmConsoleRequest
{
    VmConsoleRole Role = VmConsoleRole::KernelConsole;
    std::variant<VmSerialConsole, VmVirtioConsole> Device;
};

using VmBootResourceKey = std::wstring;

struct VmScsiAddress
{
    std::uint32_t Controller = 0;
    std::uint32_t Lun = 0;
};

// Each virtio-blk disk is its own PCI device, so it has no controller or LUN. WSL numbers the disks
// itself and the guest locates a disk by the slot embedded in its device serial.
struct VmVirtioBlkAddress
{
    std::uint32_t Slot = 0;
};

using VmGuestDiskAddress = std::variant<VmScsiAddress, VmVirtioBlkAddress>;

VmDiskTransport GetDiskTransport(const VmGuestDiskAddress& Address) noexcept;

// Returns the transport-specific number that the guest uses to locate the disk: the LUN for SCSI, the slot for virtio-blk.
std::uint32_t GetGuestDiskDeviceId(const VmGuestDiskAddress& Address) noexcept;

VmGuestDiskAddress MakeGuestDiskAddress(VmDiskTransport Transport, std::uint32_t DeviceId);

// The path is passed to the backend as-is; its filename is not validated.
struct VmVirtualDiskSource
{
    std::filesystem::path Path;
};

struct VmPhysicalDiskSource
{
    std::wstring DevicePath;
};

struct VmDiskPlacement
{
    VmGuestDiskAddress Address;
};

struct VmDiskRequest
{
    std::variant<VmVirtualDiskSource, VmPhysicalDiskSource> Source;
    bool ReadOnly = true;
    // Must use the backend's disk transport (VmPlatformCapabilities::DiskTransport).
    std::optional<VmDiskPlacement> Placement;
    // VHD access uses this token, falling back to the VM identity when unset. Physical disk
    // requests require an elevated token; an unset token is reserved for service-authorized restore.
    std::optional<wil::shared_handle> UserToken;
    // Set for disks that the user explicitly attached (for instance via 'wsl --mount'), as opposed
    // to disks that WSL attaches on the user's behalf.
    bool UserDisk = false;
    // Timeout applied to host disk state changes and to retries when attaching a physical disk.
    std::chrono::milliseconds DeviceTimeout{5000};
};

struct VmBootDiskRequest
{
    VmBootResourceKey Key;
    VmDiskRequest Disk;
    // Set for disks whose path the user supplied, which the VM identity may not be able to reach yet.
    // Inbox disks are left alone so that their ACL does not grow on every boot.
    bool GrantHostAccess = false;
};

struct VmDiskAttachment
{
    VmDiskId Id;
    VmGuestDiskAddress GuestAddress;
    bool ReadOnly = true;
    bool UserDisk = false;
    // Host path backing the disk: a virtual disk image, or a physical disk for pass-through.
    std::wstring Path;
    // Set for pass-through disks, cleared for virtual disks.
    bool PassThrough = false;
};

struct VmCrashCaptureRequest
{
    std::filesystem::path Path;
    std::uint32_t MaxCrashLogCount = 10;
    std::optional<std::filesystem::path> SavedStateFolder;
    std::uint32_t MaxSavedStateCount = 10;
    VmSelectionPolicy Policy = VmSelectionPolicy::Required;
};

struct VmEffectiveProcessor
{
    std::uint32_t Count = 0;
    bool NestedVirtualization = false;
    bool PerfmonPmu = false;
    bool PerfmonLbr = false;
};

struct VmEffectiveMemory
{
    std::uint64_t SizeBytes = 0;
    bool AllowOvercommit = false;
    bool DeferredCommit = false;
    bool ColdDiscard = false;
    bool SmallPageBacking = false;
    std::optional<std::uint32_t> FaultClusterSizeShift;
    std::optional<std::uint32_t> DirectMapFaultClusterSizeShift;
    std::optional<std::uint32_t> PageReportingOrder;
    std::optional<std::wstring> HostingProcessNameSuffix;
    std::optional<std::uint64_t> HighMmioBaseBytes;
    std::optional<std::uint64_t> HighMmioSizeBytes;
};

struct VmEffectiveBoot
{
    VmBootMethod Method = VmBootMethod::Automatic;
    std::wstring KernelCommandLine;
    std::vector<VmConsoleRequest> Consoles;
};

// Network served by a user-mode NAT that runs on the host and reaches the guest through a virtio-net
// device. The device configuration is described with the guest device host ABI types so that the
// NAT's view of the guest is not restated by every backend.
struct VmUserModeNatNetwork
{
    WslVirtioNetConfig Configuration{};
    std::vector<IpAddress> Nameservers;
    // OpenVMM only: answer guest DNS queries with the NAT's built-in resolver instead of the host's DNS servers.
    bool InternalDns = true;
    std::wstring ClientIp;
    std::wstring GatewayIp;
    std::wstring NetMask;
    std::wstring ClientIpv6;
    bool AllowHostLocalAccess = false;
    wsl::shared::string::MacAddress ClientMacAddress() const;
};

// Network served by an endpoint that the caller created on the host network stack. The mirrored and
// NAT networking modes use this: the host owns the network, address assignment and name resolution,
// so the backend only has to attach the endpoint to the VM as an adapter.
struct VmHostEndpointNetwork
{
    GUID EndpointId{};
    // Identifies the adapter inside the VM. Mirrored networking sets this to the interface id of the
    // host interface being mirrored so that an interface keeps the same adapter as its endpoint is
    // added and removed; NAT has no host interface to match and reuses the endpoint id.
    GUID InstanceId{};
    wsl::shared::string::MacAddress MacAddress{};
};

using VmNetworkConfiguration = std::variant<VmHostEndpointNetwork, VmUserModeNatNetwork>;

struct VmNetworkAdapterRequest
{
    std::wstring Tag;
    VmNetworkConfiguration Configuration;
};

struct VmNetworkAttachment
{
    VmDeviceId Id;
    std::wstring Tag;
    std::optional<GUID> GuestInstanceId;
    VmNetworkConfiguration EffectiveConfiguration;
};

// Out-of-lock handle that can forcibly terminate a VM from any point in its lifecycle,
// including during creation and boot, without taking session or backend locks.
class VmTerminationHandle
{
public:
    class Target
    {
    public:
        virtual ~Target() noexcept = default;
        virtual void ForceTerminate() = 0;
    };

    VmTerminationHandle() = default;
    static VmTerminationHandle Create();

    explicit operator bool() const noexcept;
    bool IsTerminated() const noexcept;

    // Forcibly terminates the attached VM, or cancels creation if called before Attach().
    void ForceTerminate() const;

    // Attaches a backend-owned Target. Returns false (without storing Target) if ForceTerminate()
    // was already called.
    bool Attach(std::shared_ptr<Target> Target) const;
    void Detach() const noexcept;

private:
    struct State
    {
        wil::srwlock Lock;
        _Guarded_by_(Lock) bool Terminated = false;
        _Guarded_by_(Lock) std::shared_ptr<Target> AttachedTarget;
    };

    std::shared_ptr<State> m_state;
};

struct VmCreateRequest
{
    VmInstanceId Identity;
    std::wstring Owner;
    bool EnableTelemetry = true;
    VmProcessorRequest Processor;
    VmMemoryRequest Memory;
    VmMmioRequest Mmio;
    VmLinuxBootRequest Boot;
    std::vector<VmBootDiskRequest> BootDisks;
    std::vector<VmConsoleRequest> Consoles;
    std::optional<VmCrashCaptureRequest> CrashCapture;
    std::vector<VmNetworkAdapterRequest> NetworkAdapters;
    VmTerminationHandle TerminationHandle;
};

struct VmDescription
{
    VmInstanceId Identity;
    BackendKind Backend;
    VmEffectiveProcessor Processor;
    VmEffectiveMemory Memory;
    VmEffectiveBoot Boot;
    std::map<VmBootResourceKey, VmDiskAttachment> BootDisks;
    std::map<std::wstring, VmNetworkAttachment> NetworkAdapters;
};

struct VmPortBindingRequest
{
    TransportProtocol Protocol = TransportProtocol_Tcp;
    // Host endpoint to listen on. A zero HostPort asks the backend to allocate one.
    IpAddress ListenAddress;
    std::uint32_t ListenScopeId = 0;
    std::uint16_t HostPort = 0;
    std::uint16_t GuestPort = 0;
};

struct VmPortBinding
{
    VmPortBindingId Id;
    VmDeviceId Device;
    TransportProtocol Protocol = TransportProtocol_Tcp;
    IpAddress EffectiveListenAddress;
    std::uint32_t EffectiveListenScopeId = 0;
    std::uint16_t EffectiveHostPort = 0;
    std::uint16_t GuestPort = 0;
};

struct VmDnsRecord
{
    DnsRecordType Type = DnsRecordType_A;
    // Name the guest resolves and the address returned for it.
    std::string Name;
    IpAddress Address;
};

enum class VmVirtioFsLayout
{
    SingleShare,
    Aggregate
};

// The guest identifies a virtio-fs device by its tag, which cannot exceed the length of a GUID
// without braces.
constexpr std::size_t c_maxVirtioFsTagLength = 36;

struct VmVirtioFsShareOptions
{
    std::map<std::wstring, std::wstring> MountOptions;
    // Identity the virtio-fs device reaches its host paths through. A virtio-fs device serves every
    // path it exposes through a single identity, so an aggregate device declares it here rather than
    // inheriting it from the first share; callers that need a second identity create a second
    // device. The VM identity token is used when this is unset.
    wil::shared_handle UserToken{};
};

struct VmVirtioFsDevice
{
    std::wstring Tag;
    VmVirtioFsLayout Layout = VmVirtioFsLayout::Aggregate;
    // Options applied to the device itself, including the identity it serves through. Shares of an
    // aggregate device carry their own mount options; a single-share device inherits the options of
    // the share that it serves, so it must leave these unset.
    VmVirtioFsShareOptions Options;
};

using VmPlan9ServerFactory = std::function<wil::com_ptr<IPlan9FileSystem>(HANDLE UserToken)>;

struct VmPlan9SocketDevice
{
    GuestServicePort Port;
    VmPlan9ServerFactory ServerFactory;
};

// Plan 9 server hosted directly by HCS rather than by an out-of-process IPlan9FileSystem server.
// This is used for shares that must remain available independently of DrvFs.
struct VmPlan9HostedDevice
{
    GuestServicePort Port;
};

struct VmPlan9VirtioDevice
{
    std::wstring Tag;
    // Used to register a virtio server with the guest device host.
    GUID FileSystemClassId{};
    // Used to create the initial virtio device for the server.
    GUID DeviceType{};
    VmPlan9ServerFactory ServerFactory;
};

using VmFileSystemDeviceTransport = std::variant<VmVirtioFsDevice, VmPlan9SocketDevice, VmPlan9HostedDevice, VmPlan9VirtioDevice>;

struct VmFileSystemDeviceRequest
{
    VmFileSystemDeviceTransport Transport;
    // Host identity for the device, defaulting to the VM identity. Aggregate virtio-fs children
    // inherit this identity because the device host does not accept a token when adding a child.
    std::optional<wil::shared_handle> UserToken;
};

enum class VmFileSystemDeviceState
{
    Prepared,
    Serving,
    Unavailable
};

struct VmFileSystemDevice
{
    VmDeviceId Id;
    VmFileSystemDeviceState State = VmFileSystemDeviceState::Prepared;
    // Set once the device exists in the VM. Backends that create the device when its first share is
    // added report a prepared device without a guest instance id.
    std::optional<GUID> GuestInstanceId;
    VmFileSystemDeviceTransport Transport;
    bool Elevated = false;
};

struct VmPlan9ShareOptions
{
    bool LinuxMetadata = false;
    bool CaseSensitive = false;
    bool UseShareRootIdentity = false;
    bool AllowOptions = false;
    bool AllowSubPaths = false;
};

using VmFileSystemShareOptions = std::variant<VmVirtioFsShareOptions, VmPlan9ShareOptions>;

struct VmFileSystemShareRequest
{
    std::filesystem::path HostPath;
    // Child name for aggregate virtio-fs devices or access name for Plan9 shares. Generated when empty.
    // Reusing an explicit name requires the same effective path, options, and serving token.
    std::wstring Name;
    bool ReadOnly = true;
    VmFileSystemShareOptions Options;
    // Token whose identity is used to reach the host path, defaulting to the device identity.
    // Aggregate virtio-fs shares always use the device identity; set its token at device creation.
    std::optional<wil::shared_handle> UserToken;
};

struct VmVirtioFsShareAddress
{
    std::wstring Tag;
    std::optional<std::wstring> ChildName;
};

struct VmPlan9SocketShareAddress
{
    GuestServicePort Port;
    std::wstring AccessName;
};

struct VmPlan9VirtioShareAddress
{
    std::wstring Tag;
    std::wstring AccessName;
};

using VmFileSystemShareAddress = std::variant<VmVirtioFsShareAddress, VmPlan9SocketShareAddress, VmPlan9VirtioShareAddress>;

struct VmFileSystemShare
{
    VmShareId Id;
    VmDeviceId Device;
    VmFileSystemShareAddress GuestAddress;
    std::filesystem::path EffectiveHostPath;
    bool ReadOnly = true;
    std::map<std::wstring, std::wstring> MountOptions;
    bool Elevated = false;
};

using VmFileSystemDevicePredicate = std::function<bool(const VmFileSystemDevice&)>;
using VmFileSystemSharePredicate = std::function<bool(const VmFileSystemShare&)>;

struct VmPersistentMemoryRequest
{
    std::filesystem::path Path;
    bool ReadOnly = true;
};

struct VmPersistentMemoryDevice
{
    VmDeviceId Id;
    GUID GuestInstanceId{};
    // Position of the device among the persistent memory devices added to this VM. The guest names
    // the device after the order in which it enumerated it, so this matches /dev/pmem<Index> as
    // long as every device is added through the backend.
    std::uint32_t Index = 0;
    std::filesystem::path EffectiveHostPath;
    bool ReadOnly = true;
};

enum class VmGpuAssignmentMode
{
    Mirror
};

struct VmGpuRequest
{
    VmGpuAssignmentMode AssignmentMode = VmGpuAssignmentMode::Mirror;
    VmFeatureRequest VendorExtension = VmFeatureRequest::Preferred;
    // Presentation and GDI acceleration are only controllable on hosts that support the setting; a
    // preferred request leaves them at the host default elsewhere.
    VmFeatureRequest DisableGdiAcceleration = VmFeatureRequest::Preferred;
    VmFeatureRequest DisablePresentation = VmFeatureRequest::Preferred;
};

struct VmGpuAttachment
{
    VmDeviceId Id;
    VmGpuAssignmentMode AssignmentMode = VmGpuAssignmentMode::Mirror;
    bool VendorExtension = false;
    bool GdiAccelerationDisabled = false;
    bool PresentationDisabled = false;
};

struct VmSharedMemoryRequest
{
    std::wstring Tag;
    std::wstring Path;
    std::uint64_t SizeBytes = 0;
    // Host identity for the section, defaulting to the VM identity when omitted.
    std::optional<wil::shared_handle> UserToken;
};

struct VmSharedMemoryDevice
{
    VmDeviceId Id;
    GUID GuestInstanceId{};
    std::wstring Tag;
    std::wstring ObjectPath;
    std::uint64_t SizeBytes = 0;
};

struct VmGuestDmaRequest
{
    std::uint64_t BaseAddress = 0;
    std::uint64_t SizeBytes = 0;
};

enum class VmTerminationReason
{
    Unknown,
    Shutdown,
    Crashed
};

struct VmTerminationInformation
{
    VmTerminationReason Reason = VmTerminationReason::Unknown;
    std::wstring Details;
};

class IVirtualMachineBackend
{
public:
    using TerminationCallback = std::function<void(GUID)>;

    virtual ~IVirtualMachineBackend() noexcept = default;

    virtual VmPlatformCapabilities GetCapabilities() const = 0;
    // Returns the effective creation-time configuration, including IDs used for boot resource operations.
    virtual VmDescription GetDescription() const = 0;
    virtual VmState GetState() const = 0;
    // Returns the cached reason and backend-specific details after exit; fails before the VM has exited.
    virtual VmTerminationInformation GetTerminationReason() const = 0;
    // Signals after exit information is available. Shared events remain valid after the backend is destroyed.
    virtual wil::shared_event GetTerminationEvent() const = 0;
    // Signals when the backend has identified a VM crash, which can precede termination.
    virtual wil::shared_event GetCrashEvent() const = 0;
    // Returns a path only after the crash log has been successfully captured.
    virtual std::optional<std::filesystem::path> GetCrashLogPath() const = 0;
    virtual void Start() = 0;
    virtual void Terminate() = 0;
    // Callbacks may re-enter Terminate, but must defer destruction to another thread and must not
    // wait for that destruction. The owner must keep the backend alive during other backend calls.
    void RegisterTerminationCallback(TerminationCallback Callback);

    virtual VmGuestListener CreateGuestListener(GuestServicePort Port) = 0;
    virtual wil::unique_socket ConnectGuest(GuestServicePort Port, _In_opt_ HANDLE ExitHandle = nullptr) = 0;
    virtual wsl::windows::common::GuestConnector GetGuestConnector() const = 0;

    // Creates a host socket for host components that can connect only over AF_UNIX, such as P9Rdr.
    // Returns std::nullopt when such components can reach guest service ports directly over AF_HYPERV.
    virtual std::optional<VmHostSocket> CreateHostSocket(GuestServicePort Port) = 0;
    // Stops accepting connections on the host socket and deletes its file. Established connections are not affected.
    virtual void CloseHostSocket(VmHostSocketId Socket) = 0;

    virtual VmDiskAttachment AttachDisk(const VmDiskRequest& Request) = 0;
    virtual std::vector<VmDiskAttachment> GetAttachedDisks() const = 0;
    virtual void DetachDisk(VmDiskId Disk) = 0;

    /// <summary>
    /// Exposes a host file to the guest as a persistent memory device. Additions are serialized so
    /// that devices are enumerated by the guest in the order they were added. Callers that need to
    /// wait for guest enumeration must do so after this method returns.
    /// </summary>
    virtual VmPersistentMemoryDevice AddPersistentMemory(const VmPersistentMemoryRequest& Request) = 0;

    /// <summary>
    /// Assigns the host GPUs to the VM and reports the settings that were applied.
    /// </summary>
    virtual VmGpuAttachment AddGpu(const VmGpuRequest& Request) = 0;

    virtual VmFileSystemDevice CreateFileSystemDevice(const VmFileSystemDeviceRequest& Request) = 0;
    virtual std::optional<VmFileSystemDevice> GetFileSystemDevice(const VmFileSystemDevicePredicate& Predicate) const = 0;
    virtual VmFileSystemDevice GetFileSystemDeviceStatus(VmDeviceId Device) = 0;
    virtual VmFileSystemShare AddFileSystemShare(VmDeviceId Device, const VmFileSystemShareRequest& Request) = 0;
    virtual std::optional<VmFileSystemShare> GetFileSystemShare(const VmFileSystemSharePredicate& Predicate) const = 0;
    virtual void RemoveFileSystemShare(VmShareId Share) = 0;
    virtual VmSharedMemoryDevice AddSharedMemory(const VmSharedMemoryRequest& Request) = 0;
    virtual void ConfigureGuestDma(const VmGuestDmaRequest& Request) = 0;
    virtual void RemoveDevice(VmDeviceId Device) = 0;

    virtual VmNetworkAttachment AddNetworkAdapter(const VmNetworkAdapterRequest& Request) = 0;
    virtual void UpdateNetworkAdapter(VmDeviceId Device, const VmNetworkConfiguration& Configuration) = 0;
    virtual void RemoveNetworkAdapter(VmDeviceId Device) = 0;
    virtual VmPortBinding BindPort(VmDeviceId Device, const VmPortBindingRequest& Request) = 0;
    virtual void UnbindPort(VmPortBindingId Binding) = 0;
    virtual IpAddress CreateVirtualAddress(VmDeviceId Device, const IpAddress& Destination) = 0;
    virtual void CreateDnsRecord(VmDeviceId Device, const VmDnsRecord& Record) = 0;

protected:
    // Protects mutable backend state. Release it before blocking I/O or waiting for callbacks.
    mutable wil::srwlock m_lock;

    void NotifyTerminated(const VmInstanceId& Identity) noexcept;

private:
    wil::srwlock m_terminationCallbackLock;
    _Guarded_by_(m_terminationCallbackLock) bool m_terminated = false;
    _Guarded_by_(m_terminationCallbackLock) GUID m_terminatedVmId {};
    _Guarded_by_(m_terminationCallbackLock) TerminationCallback m_terminationCallback;
};

VmPlatformCapabilities QueryVirtualMachineBackendCapabilities(BackendKind Kind);

std::unique_ptr<IVirtualMachineBackend> CreateVirtualMachineBackend(BackendKind Kind, const VmCreateRequest& Request);

namespace wsl::windows::common::vm::validation {

/// <summary>
/// Validates that a resource id was issued by the backend that owns the VM it is used with.
/// </summary>
template <typename Tag>
void ValidateResourceId(const VmResourceId<Tag>& Id, const VmInstanceId& Owner)
{
    THROW_HR_IF(E_INVALIDARG, Id.Value == 0 || !IsEqualGUID(Id.Owner.VmId, Owner.VmId));
}

bool ValidateFeature(VmFeatureRequest Request, PCWSTR Setting, bool Supported = false);

void ValidateDiskPlacement(const VmDiskRequest& Request);

const VmVirtualDiskSource& ValidateDiskRequest(const VmDiskRequest& Request);

const std::wstring& ValidateDiskSource(const VmDiskRequest& Request);

} // namespace wsl::windows::common::vm::validation
