/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    WSLCSession.h

Abstract:

    TODO

--*/

#pragma once

#include "ComposeReconciler.h"
#include "wslc.h"
#include "WSLCCompat.h"
#include "WSLCVirtualMachine.h"
#include "WSLCContainer.h"
#include "WSLCIdleState.h"
#include "WSLCVolumes.h"
#include "WSLCSessionRuntime.h"
#include "WSLCNetworkMetadata.h"
#include "WSLCRestartScheduler.h"
#include "DockerEventTracker.h"
#include "DockerHTTPClient.h"
#include "EventStore.h"
#include "IORelay.h"
#include "RuntimeClass.h"
#include <atomic>
#include <ctxtcall.h>
#include <list>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace wsl::windows::service::wslc {

class WSLCSession;
class WSLCComposeOperation;
class ServiceContainerLauncher;

class UserHandle
{
    NON_COPYABLE(UserHandle);

public:
    UserHandle(WSLCSession& Session, HANDLE handle);
    UserHandle(UserHandle&& Other);

    ~UserHandle();

    UserHandle& operator=(UserHandle&& Other);

    HANDLE Get() const noexcept;
    void Reset();

private:
    WSLCSession* m_session{};
    HANDLE m_handle{};
};

class UserCOMCallback
{
    NON_COPYABLE(UserCOMCallback);

public:
    UserCOMCallback(WSLCSession& Session) noexcept;
    UserCOMCallback(UserCOMCallback&& Other) noexcept;

    ~UserCOMCallback() noexcept;

    UserCOMCallback& operator=(UserCOMCallback&& Other) noexcept;
    void Reset() noexcept;

private:
    WSLCSession* m_session{};
    DWORD m_threadId{};
};

//
// WSLCSession - Implements IWSLCSession for container management.
// Runs in a per-user COM server process for security isolation.
// The SYSTEM service passes an IWSLCVirtualMachineFactory to Initialize(); the VM is created
// lazily on first use and may be torn down when idle and recreated on demand.
//
class DECLSPEC_UUID("4877FEFC-4977-4929-A958-9F36AA1892A4") WSLCSession
    : public common::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::WinRtClassicComMix>, IWSLCSession, Microsoft::WRL::ChainInterfaces<IWSLCCompatSession2, IWSLCCompatSession>, IFastRundown, ISupportErrorInfo>
{
    // WSLCContainer::DeleteImpl acquires a VmLease to keep the VM alive (and block idle
    // teardown) for the duration of a container deletion.
    friend class WSLCContainer;
    friend class ComposeReconciler;
    friend class WSLCComposeOperation;
    friend class ServiceContainerLauncher;

public:
    WSLCSession() : m_runtime(*this), m_composeReconciler(*this)
    {
    }

    ~WSLCSession();

    void SetServiceReference(IWSLCSessionReference* Reference);

    // Type of m_crashDumpCallbacks. Exposed so CrashDumpSubscription can hold an iterator into
    // it as an O(1) registration handle.
    using CrashDumpCallbackList = std::list<wil::com_ptr<ICrashDumpCallback>>;

    // IWSLCSession - initialization methods
    IFACEMETHOD(GetProcessHandle)(_Out_ HANDLE* ProcessHandle) override;
    IFACEMETHOD(Initialize)(
        _In_ const WSLCSessionInitSettings* Settings,
        _In_ IWSLCVirtualMachineFactory* VmFactory,
        _In_ IWSLCPluginNotifier* PluginNotifier,
        _In_opt_ IWarningCallback* WarningCallback) override;

    IFACEMETHOD(GetId)(_Out_ ULONG* Id) override;
    IFACEMETHOD(GetDisplayName)(_Out_ LPWSTR* DisplayName) override;
    IFACEMETHOD(GetState)(_Out_ WSLCSessionState* State) override;
    IFACEMETHOD(GetTerminationEvent)(_Out_ HANDLE* Event) override;
    IFACEMETHOD(GetTerminationReason)(_Out_ WSLCVirtualMachineTerminationReason* Reason, _Out_ LPWSTR* Details) override;

    // Event streaming. Opens a stream object that yields matching events one at a time via
    // IWSLCEventStream::GetNext.
    IFACEMETHOD(GetEvents)(
        _In_ LONGLONG SinceTime,
        _In_ LONGLONG UntilTime,
        _In_reads_opt_(FiltersCount) const WSLCFilter* Filters,
        _In_ ULONG FiltersCount,
        _Outptr_ IWSLCEventStream** Stream) override;

    // Image management.
    IFACEMETHOD(PullImage)(
        _In_ LPCSTR Image,
        _In_opt_ LPCSTR RegistryAuthenticationInformation,
        _In_ BOOL AllTags,
        _In_opt_ IProgressCallback* ProgressCallback,
        _In_opt_ IWarningCallback* WarningCallback) override;
    IFACEMETHOD(BuildImage)(_In_ const WSLCBuildImageOptions* Options, _In_opt_ IProgressCallback* ProgressCallback, _In_opt_ HANDLE CancelEvent) override;
    IFACEMETHOD(LoadImage)(
        _In_ const WSLCHandle ImageHandle,
        _In_ ULONGLONG ContentLength,
        _In_opt_ IWarningCallback* WarningCallback,
        _In_opt_ IImageLoadCallback* LoadCallback) override;
    IFACEMETHOD(ImportImage)(
        _In_ const WSLCHandle ImageHandle,
        _In_opt_ LPCSTR ImageName,
        _In_ ULONGLONG ContentLength,
        _In_opt_ IWarningCallback* WarningCallback,
        _Out_ LPSTR* ImageId) override;
    IFACEMETHOD(SaveImage)(_In_ WSLCHandle OutputHandle, _In_ LPCSTR ImageNameOrID, _In_ IProgressCallback* ProgressCallback, _In_opt_ HANDLE CancelEvent) override;
    IFACEMETHOD(SaveImages)(_In_ WSLCHandle OutputHandle, _In_ const WSLCStringArray* ImageNames, _In_ IProgressCallback* ProgressCallback, _In_opt_ HANDLE CancelEvent) override;
    IFACEMETHOD(ListImages)(_In_opt_ const WSLCListImagesOptions* Options, _Out_ WSLCImageInformation** Images, _Out_ ULONG* Count) override;
    IFACEMETHOD(DeleteImage)(_In_ const WSLCDeleteImageOptions* Options, _Out_ WSLCDeletedImageInformation** DeletedImages, _Out_ ULONG* Count) override;
    IFACEMETHOD(TagImage)(_In_ const WSLCTagImageOptions* Options) override;
    IFACEMETHOD(PushImage)(
        _In_ LPCSTR Image,
        _In_ LPCSTR RegistryAuthenticationInformation,
        _In_ BOOL AllTags,
        _In_opt_ IProgressCallback* ProgressCallback,
        _In_opt_ IWarningCallback* WarningCallback) override;
    IFACEMETHOD(InspectImage)(_In_ LPCSTR ImageNameOrId, _Out_ LPSTR* Output) override;
    IFACEMETHOD(Authenticate)(_In_ LPCSTR ServerAddress, _In_ LPCSTR Username, _In_ LPCSTR Password, _Out_ LPSTR* IdentityToken) override;
    IFACEMETHOD(PruneImages)(
        _In_opt_ const WSLCFilter* Filters,
        _In_ ULONG FiltersCount,
        _Out_ WSLCDeletedImageInformation** DeletedImages,
        _Out_ ULONG* DeletedImagesCount,
        _Out_ ULONGLONG* SpaceReclaimed) override;

    // Container management.
    IFACEMETHOD(CreateContainer)(_In_ const WSLCContainerOptions* Options, _In_opt_ IWarningCallback* WarningCallback, _Out_ IWSLCContainer** Container) override;
    IFACEMETHOD(OpenContainer)(_In_ LPCSTR Id, _In_ IWSLCContainer** Container) override;
    IFACEMETHOD(BeginContainerOperation)(_Outptr_ IUnknown** Operation) override;
    IFACEMETHOD(ExecuteComposeOperation)(
        _In_ const WSLCComposeOperationRequest* request,
        _In_opt_ IComposeProgressCallback* progressCallback,
        _In_opt_ HANDLE cancelEvent,
        _Out_ WSLCComposeOperationResult* result) override;
    IFACEMETHOD(ListComposeProjects)(_In_ WSLCListComposeProjectsFlags flags, _Out_ WSLCComposeProjectSummary** projects, _Out_ ULONG* count) override;
    IFACEMETHOD(ListContainers)(
        _In_opt_ const WSLCListContainersOptions* Options,
        _Out_ WSLCContainerEntry** Containers,
        _Out_ ULONG* Count,
        _Out_ WSLCContainerPortMapping** Ports,
        _Out_ ULONG* PortsCount) override;
    IFACEMETHOD(PruneContainers)(_In_opt_ const WSLCFilter* Filters, _In_ ULONG FiltersCount, _Out_ WSLCPruneContainersResults* Result) override;

    // VM management.
    IFACEMETHOD(CreateRootNamespaceProcess)(
        _In_ LPCSTR Executable,
        _In_ const WSLCProcessOptions* Options,
        _In_ ULONG TtyRows,
        _In_ ULONG TtyColumns,
        _In_ BOOL AcquireVmLease,
        _Out_ IWSLCProcess** VirtualMachine,
        _Out_ int* Errno) override;

    // Disk management.
    IFACEMETHOD(FormatVirtualDisk)(_In_ LPCWSTR Path) override;

    // Volume management.
    IFACEMETHOD(CreateVolume)(_In_ const WSLCVolumeOptions* Options, _Out_ WSLCVolumeInformation* VolumeInfo) override;
    IFACEMETHOD(DeleteVolume)(_In_ LPCSTR Name) override;
    IFACEMETHOD(ListVolumes)
    (_In_reads_opt_(FiltersCount) const WSLCFilter* Filters, _In_ ULONG FiltersCount, _Out_ LPSTR* Output) override;
    IFACEMETHOD(InspectVolume)(_In_ LPCSTR Name, _Out_ LPSTR* Output) override;
    IFACEMETHOD(PruneVolumes)
    (_In_reads_opt_(FiltersCount) const WSLCFilter* Filters,
     _In_ ULONG FiltersCount,
     _In_opt_ IWarningCallback* WarningCallback,
     _Out_ WSLCVolumeName** Volumes,
     _Out_ ULONG* VolumesCount,
     _Out_ ULONGLONG* SpaceReclaimed) override;

    // Network management.
    IFACEMETHOD(CreateNetwork)(_In_ const WSLCNetworkOptions* Options, _In_opt_ IWarningCallback* WarningCallback) override;
    IFACEMETHOD(DeleteNetwork)(_In_ LPCSTR NetworkNameOrId) override;
    IFACEMETHOD(ListNetworks)
    (_In_reads_opt_(FiltersCount) const WSLCFilter* Filters, _In_ ULONG FiltersCount, _Out_ LPSTR* Output) override;
    IFACEMETHOD(InspectNetwork)(_In_ LPCSTR NetworkNameOrId, _Out_ LPSTR* Output) override;
    IFACEMETHOD(PruneNetworks)
    (_In_reads_opt_(FiltersCount) const WSLCFilter* Filters, _In_ ULONG FiltersCount, _Out_ WSLCNetworkName** Networks, _Out_ ULONG* NetworksCount)
        override;

    IFACEMETHOD(Terminate()) override;

    IFACEMETHOD(RegisterCrashDumpCallback)(_In_ ICrashDumpCallback* Callback, _Out_ IUnknown** Subscription) override;

    // Called by CrashDumpSubscription when its last reference is released. The iterator must
    // have been returned by RegisterCrashDumpCallback against this session.
    void RemoveCrashDumpCallback(CrashDumpCallbackList::iterator It) noexcept;

    // ISupportErrorInfo
    IFACEMETHOD(InterfaceSupportsErrorInfo)(_In_ REFIID riid) override;

    // Testing.
    IFACEMETHOD(MountWindowsFolder)(_In_ LPCWSTR WindowsPath, _In_ LPCSTR LinuxPath, _In_ BOOL ReadOnly, _In_ BOOL AcquireVmLease) override;
    IFACEMETHOD(UnmountWindowsFolder)(_In_ LPCSTR LinuxPath, _In_ BOOL AcquireVmLease) override;
    IFACEMETHOD(MapVmPort)(_In_ int Family, _In_ unsigned short WindowsPort, _In_ unsigned short LinuxPort) override;
    IFACEMETHOD(UnmapVmPort)(_In_ int Family, _In_ unsigned short WindowsPort, _In_ unsigned short LinuxPort) override;
    IFACEMETHOD(TriggerIdleTermination)(_Out_ BOOL* WasAlreadyIdle) override;
    IFACEMETHOD(SetNetworkFaultsForTest)(_In_ BOOL FailCreateInspect) override;

    // IWSLCCompatSession - converts the WSLCCompat types to the wslc.idl types and forwards to the methods above.
    // Methods that have an identical signature in both interfaces (Terminate, DeleteVolume, DeleteNetwork,
    // Authenticate, GetTerminationReason) are served by the single existing override and require no additional code here.
    IFACEMETHOD(PullImage)(
        _In_ LPCSTR Image,
        _In_opt_ LPCSTR RegistryAuthenticationInformation,
        _In_opt_ IWSLCCompatProgressCallback* ProgressCallback,
        _In_opt_ IWSLCCompatWarningCallback* WarningCallback) override;
    IFACEMETHOD(LoadImage)(
        _In_ WSLCCompatHandle ImageHandle,
        _In_opt_ IWSLCCompatProgressCallback* ProgressCallback,
        _In_ ULONGLONG ContentLength,
        _In_opt_ IWSLCCompatWarningCallback* WarningCallback) override;
    IFACEMETHOD(ImportImage)(
        _In_ WSLCCompatHandle ImageHandle,
        _In_opt_ LPCSTR ImageName,
        _In_opt_ IWSLCCompatProgressCallback* ProgressCallback,
        _In_ ULONGLONG ContentLength,
        _In_opt_ IWSLCCompatWarningCallback* WarningCallback,
        _Out_ LPSTR* ImageId) override;
    IFACEMETHOD(ListImages)(_In_opt_ const WSLCCompatListImagesOptions* Options, _Out_ WSLCCompatImageInformation** Images, _Out_ ULONG* Count) override;
    IFACEMETHOD(DeleteImage)(_In_ const WSLCCompatDeleteImageOptions* Options, _Out_ WSLCCompatDeletedImageInformation** DeletedImages, _Out_ ULONG* Count) override;
    IFACEMETHOD(TagImage)(_In_ const WSLCCompatTagImageOptions* Options) override;
    IFACEMETHOD(PushImage)(
        _In_ LPCSTR Image,
        _In_ LPCSTR RegistryAuthenticationInformation,
        _In_opt_ IWSLCCompatProgressCallback* ProgressCallback,
        _In_opt_ IWSLCCompatWarningCallback* WarningCallback) override;
    IFACEMETHOD(CreateContainer)(
        _In_ const WSLCCompatContainerOptions* Options,
        _In_opt_ IWSLCCompatWarningCallback* WarningCallback,
        _Out_ IWSLCCompatContainer** Container) override;
    IFACEMETHOD(OpenContainer)(_In_ LPCSTR NameOrId, _Out_ IWSLCCompatContainer** Container) override;
    IFACEMETHOD(CreateVolume)(_In_ const WSLCCompatVolumeOptions* Options, _Out_ WSLCCompatVolumeInformation* VolumeInfo) override;
    IFACEMETHOD(RegisterCrashDumpCallback)(_In_ IWSLCCompatCrashDumpCallback* Callback, _Out_ IUnknown** Subscription) override;

    // IWSLCCompatSession2
    IFACEMETHOD(CreateContainer2)(
        _In_ const WSLCCompatContainerOptions2* Options,
        _In_opt_ IWSLCCompatWarningCallback* WarningCallback,
        _Out_ IWSLCCompatContainer** Container) override;
    IFACEMETHOD(ListNetworks)(_Out_ LPSTR* Output) override;
    IFACEMETHOD(CreateNetwork)(_In_ LPCSTR Options, _In_opt_ IWSLCCompatWarningCallback* WarningCallback, _Out_ LPSTR* Network) override;

    common::io::MultiHandleWait CreateIOContext(HANDLE CancelHandle = nullptr);

    UserHandle OpenUserHandle(WSLCHandle Handle);
    void ReleaseUserHandle(HANDLE Handle);

    UserCOMCallback RegisterUserCOMCallback();
    void UnregisterUserCOMCallback(DWORD ThreadId);

    ULONG Id() const noexcept
    {
        return m_id;
    }

    bool WaitForEventOrSessionTerminating(HANDLE Event, std::chrono::milliseconds Timeout) const;

    // Shared idle-termination state. Exposed so VM-scoped objects (e.g. running containers via
    // WSLCContainerImpl's ActivityRef) can hold an activity reference for their lifetime without
    // keeping the session object itself alive.
    std::shared_ptr<IdleState> IdleStateShared() const noexcept
    {
        return m_runtime.IdleStateShared();
    }

    WSLCSessionRuntime& Runtime() noexcept
    {
        return m_runtime;
    }

    const WSLCSessionRuntime& Runtime() const noexcept
    {
        return m_runtime;
    }

    bool IsTerminating() const noexcept
    {
        return m_terminating.load();
    }

    // Runs Callback on the session's restart thread once Delay elapses. Dropped once the session terminates.
    void ScheduleRestart(std::chrono::milliseconds Delay, std::function<void()>&& Callback)
    {
        m_restartScheduler.Schedule(Delay, std::move(Callback));
    }

    // Creates an opaque activity token that holds a reference on this session's activity count for
    // its lifetime, deferring idle teardown of the VM until every outstanding token is released.
    // Used both for transient client operations (BeginContainerOperation) and to keep the VM alive
    // for the lifetime of a process whose wrapper a client may keep (root-namespace and exec'd
    // processes).
    Microsoft::WRL::ComPtr<IUnknown> CreateActivityToken();

    // Resolves a network name, full ID, or unique ID prefix across all networks known to the engine.
    // Throws WSLC_E_NETWORK_NOT_FOUND or WSLC_E_NETWORK_PREFIX_AMBIGUOUS. Callers must hold a VM lease.
    ResolvedNetwork ResolveNetwork(const std::string& NetworkNameOrId);

    // Built-in network names resolve to themselves, and exact names or IDs of session-managed networks resolve locally.
    // Any other reference must look like an ID or ID prefix and is resolved by the engine.
    __requires_lock_held(m_networksLock) ResolvedNetwork ResolveNetworkLockHeld(const std::string& NetworkNameOrId);

private:
    ULONG m_id = 0;
    void PersistSettings(const WSLCSessionInitSettings& Settings, PSID UserSid);

    using VmLease = WSLCSessionRuntime::VmLease;
    [[nodiscard]] VmLease AcquireLease(WSLCSessionRuntime::VmLeasePolicy Policy = WSLCSessionRuntime::VmLeasePolicy::Acquire);

    // Maps the AcquireVmLease flag that plugin-reachable methods carry onto the lease policy. The
    // service passes FALSE for every plugin-originated call: a plugin is never a reason to create a
    // VM, so it is served by the running one -- including one committed to stopping -- or rejected.
    [[nodiscard]] static constexpr WSLCSessionRuntime::VmLeasePolicy LeasePolicyFor(BOOL AcquireVmLease) noexcept
    {
        return AcquireVmLease ? WSLCSessionRuntime::VmLeasePolicy::Acquire : WSLCSessionRuntime::VmLeasePolicy::ExistingOnly;
    }

    __requires_lock_held(m_userHandlesLock) void CancelUserHandleIO();
    __requires_lock_held(m_userCOMCallbacksLock) void CancelUserCOMCallbacks();

    Microsoft::WRL::ComPtr<WSLCContainer> CreateContainerImpl(const WSLCContainerOptions* Options);
    HRESULT CreateNetworkImpl(const WSLCNetworkOptions* Options);
    HRESULT DeleteNetworkImpl(LPCSTR NetworkNameOrId, std::optional<std::string_view> ExpectedComposeProject = std::nullopt);
    HRESULT DeleteImageImpl(const WSLCDeleteImageOptions* Options, WSLCDeletedImageInformation** DeletedImages, ULONG* Count);

    // A create RPC hands the container off to the Docker event stream thread here and waits, so the
    // container is committed and its create event recorded from that thread. Recording it from the RPC
    // thread instead would let another container's event be recorded first and regress the event
    // stream's timestamps.
    struct PendingContainerCreate
    {
        wil::unique_event Completed{wil::EventOptions::ManualReset};
        std::shared_ptr<WSLCContainerImpl> Container;
        std::exception_ptr Exception;
    };

    __requires_lock_held(m_containersLock) std::shared_ptr<PendingContainerCreate> StartPendingCreate(std::shared_ptr<WSLCContainerImpl> Container);

    __requires_lock_held(m_containersLock) void CompletePendingCreate(
        const std::shared_ptr<PendingContainerCreate>& PendingCreate, std::exception_ptr Exception) noexcept;

    void WaitForPendingCreateCompletion(const std::shared_ptr<PendingContainerCreate>& PendingCreate);

    // Returns with the lock held once no create is in flight. Only one fits: the slot is unkeyed,
    // because the container ID isn't known until Docker assigns it.
    void WaitForConflictingCreateToComplete(std::unique_lock<std::mutex>& ContainersLock);

    void OnContainerCreated(const std::string& ContainerId, std::int64_t TimeNano) noexcept;

    // Docker network notifications are forwarded to the event store as they arrive; the session's
    // network state is committed independently by the mutators under m_networksLock.
    void OnNetworkEvent(const std::string& NetworkId, const std::string& Action, const std::map<std::string, std::string>& Attributes, std::int64_t TimeNano) noexcept;
    void OnImageEvent(const std::string& ImageId, const std::string& Action, const std::map<std::string, std::string>& Attributes, std::int64_t TimeNano) noexcept;

    // WSLCVolumes forwards every Docker volume notification to the event store after updating the volumes it tracks.
    void OnVolumeEvent(const std::string& VolumeName, const std::string& Action, const std::map<std::string, std::string>& Attributes, std::int64_t TimeNano) noexcept;
    void OnContainerAction(const std::string& ContainerId, const std::string& Action, const std::map<std::string, std::string>& Attributes, std::int64_t TimeNano) noexcept;

    void ConfigureStorage(const WSLCSessionInitSettings& Settings, PSID UserSid);

    void Ext4Format(const std::string& Device);
    std::string InspectImageLockHeld(const std::string& Id);

    // Inspects a network by name, full ID, or unique ID prefix across every network known to the engine.
    common::docker_schema::Network InspectNetworkReference(const std::string& NetworkNameOrId);
    void OnContainerDeleted(const WSLCContainerImpl* Container);

    void OnCrashDumpWritten(const std::wstring& DumpPath, const std::string& ProcessName, ULONG Pid, ULONG Signal, ULONGLONG Timestamp);

    void OnImageCreated(const std::string& ImageNameOrId) noexcept;

    // Notifies plugins for each image created by an --all-tags pull, identified by the manifest digests
    // the pull reported. Requires the VM lease.
    void OnRepositoryImagesCreated(const wsl::windows::common::wslutil::RepositoryReference& Repository, const std::vector<std::string>& Digests) noexcept;

    void OnImageDeleted(const std::string& ImageId) noexcept;
    void PullImageLockHeld(LPCSTR Image, LPCSTR RegistryAuthenticationInformation, BOOL AllTags, IProgressCallback* ProgressCallback);

    void OnContainerdExited();
    void OnDockerdExited();
    ServiceRunningProcess StartProcess(
        const std::string& Executable, const std::vector<std::string>& Args, PCSTR LogSource, std::function<void()>&& ExitCallback);
    void InstallTrustedRootCertificates();
    void StartContainerd();
    void StartDockerd();
    int StopProcess(ServiceRunningProcess& Process, DWORD TerminateTimeoutMs, DWORD KillTimeoutMs);
    std::optional<std::string> ImportImageImpl(
        DockerHTTPClient::HTTPRequestContext& Request, const WSLCHandle ImageHandle, IImageLoadCallback* LoadCallback = nullptr);
    void RecoverExistingContainers();
    void RecoverExistingNetworks();
    std::vector<common::docker_schema::ContainerInfo> ListDockerContainers(
        bool all, int limit, const std::map<std::string, std::vector<std::string>>& filters, bool size = false);
    ComposeObservedState ObserveComposeProject(const ComposeObservationRequest& request, const ComposeCancellation& cancellation);
    // Services, when supplied, receives each returned container's service name in the same order.
    std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> ResolveComposeContainers(
        const ComposeObservedState& observed, const ComposeCancellation& cancellation, std::vector<std::string>* Services = nullptr);
    std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> CreateComposeContainers(
        const ComposeSpec& spec, const ComposeCancellation& cancellation, const ComposeProgressReporter& progressReporter);

    // Returns whether the session manages the project's default network with matching Compose labels.
    bool HasComposeNetwork(std::string_view projectKey);

    // Returns whether an image with the given reference exists.
    bool HasImage(const std::string& Image);

    // Creates a managed network. When Network is set it receives the created network as a serialized
    // NetworkListEntry, written only once the network is committed.
    void CreateNetworkImpl(const WSLCNetworkOptions& Options, _Out_opt_ LPSTR* Network);

    void SaveImageImpl(std::pair<uint32_t, wil::unique_socket>& RequestCodePair, WSLCHandle OutputHandle, HANDLE CancelEvent);
    // Returns the manifest digest each pulled tag resolved to, in the order the daemon reported them.
    std::vector<std::string> StreamImageOperation(
        DockerHTTPClient::HTTPRequestContext& requestContext, LPCSTR Image, LPCSTR OperationName, IProgressCallback* ProgressCallback);

    // The VM factory is a cross-process proxy supplied by the SYSTEM service at Initialize() time
    // but first used later (on demand) from a different thread/apartment. A directly stored proxy
    // would fail with RPC_E_WRONG_THREAD, so it is parked in the process Global Interface Table and
    // re-fetched (re-marshalled into the calling apartment) each time a VM is created.
    wil::com_ptr<IGlobalInterfaceTable> m_git;
    DWORD m_vmFactoryGitCookie{};

    WSLCSessionRuntime m_runtime;
    ComposeReconciler m_composeReconciler;
    std::wstring m_displayName;
    std::wstring m_creatorProcessName;
    std::filesystem::path m_storageVhdPath;

    // N.B. The runtime lock must be acquired before acquiring m_containersLock or m_networksLock.
    // These locks protect m_containers without requiring an exclusive hold on the runtime lock.
    // This allows independent operations to proceed while container bookkeeping remains synchronized.
    // WSLCVolumes has its own internal srwlock and does not require the runtime lock.
    std::mutex m_containersLock;
    std::unordered_map<std::string, std::shared_ptr<WSLCContainerImpl>> m_containers;
    std::mutex m_networksLock;
    std::unordered_map<std::string, NetworkEntry> m_networks;
    wil::shared_event m_sessionTerminatingEvent{wil::EventOptions::ManualReset};
    wil::shared_event m_sessionTerminatedEvent{wil::EventOptions::ManualReset};

    WSLCVirtualMachineTerminationReason m_terminationReason{WSLCVirtualMachineTerminationReasonUnknown};
    std::wstring m_terminationDetails;

    // Persisted settings required to (re)create the VM on demand. The string fields point
    // into the owned storage members below (or m_displayName) so they remain valid for the
    // lifetime of the session.
    WSLCSessionInitSettings m_settings{};
    std::optional<std::wstring> m_settingsCreatorProcessName;
    std::optional<std::wstring> m_settingsStoragePath;
    std::optional<std::string> m_settingsRootVhdTypeOverride;
    std::vector<BYTE> m_userSid;

    WSLCFeatureFlags m_featureFlags{};
    wil::com_ptr<IWSLCSessionReference> m_serviceReference;
    wil::com_ptr<IContextCallback> m_serviceReferenceContext;
    std::atomic<bool> m_terminating{false};

    // Signals that the winning Terminate() call has finished, including cleanup or failure.
    wil::unique_event m_terminationCompleteEvent{wil::EventOptions::ManualReset};

    wil::com_ptr<IWSLCPluginNotifier> m_pluginNotifier;

    // Bounded in-memory ring of recent lifecycle events, shared by all event-stream subscribers.
    EventStore m_eventStore;

    __guarded_by(m_containersLock) std::shared_ptr<PendingContainerCreate> m_pendingCreate;

    // Test-only fault injection, see SetNetworkFaultsForTest.
    std::atomic<bool> m_failCreateInspectForTest{false};

    // N.B. Declared after everything OnContainerCreated() touches so the callback is unregistered first.
    DockerEventTracker::EventTrackingReference m_containerEventTracking;

    // N.B. Declared after everything OnNetworkEvent() touches so the callback is unregistered first.
    DockerEventTracker::EventTrackingReference m_networkEventTracking;

    // N.B. Declared after everything OnImageEvent() touches so the callback is unregistered first.
    DockerEventTracker::EventTrackingReference m_imageEventTracking;

    // N.B. Declared after everything OnContainerAction() touches so the callback is unregistered first.
    DockerEventTracker::EventTrackingReference m_containerActionTracking;

    // User-provided handles that the session is currently doing IO on.
    std::mutex m_userHandlesLock;
    __guarded_by(m_userHandlesLock) std::vector<HANDLE> m_userHandles;

    // Registered outgoing callbacks and Compose invocations, including gaps before callback RPC entry.
    std::recursive_mutex m_userCOMCallbacksLock;
    __guarded_by(m_userCOMCallbacksLock) std::map<DWORD, int> m_userCOMCallbackThreads;

    // Callbacks registered via RegisterCrashDumpCallback. std::list gives stable iterators that
    // survive insertions and unrelated erasures, so each CrashDumpSubscription stashes its own
    // iterator and uses it as an O(1) removal handle when the last reference is released.
    // The session's lifetime extends past Terminate() (the COM object outlives the VM), so this
    // list may outlive the runtime VM instance; that's fine because dispatch only runs while the VM
    // thread is alive.
    mutable wil::srwlock m_crashDumpLock;
    _Guarded_by_(m_crashDumpLock) CrashDumpCallbackList m_crashDumpCallbacks;

    // Restart policies apply to the containers found by the session's first VM bring-up, the
    // equivalent of a Docker daemon start. Later bring-ups follow an idle teardown.
    __guarded_by(m_containersLock) bool m_sessionStartRecoveryDone = false;

    // N.B. Declared last so it is stopped before anything a restart callback touches is destroyed.
    WSLCRestartScheduler m_restartScheduler;

    friend class WSLCSessionRuntime;
};

} // namespace wsl::windows::service::wslc
