/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    WSLCContainer.h

Abstract:

    Contains the definition for WSLCContainer.

--*/

#pragma once

#include "ServiceProcessLauncher.h"
#include "WSLCSession.h"
#include "WSLCIdleState.h"
#include "DockerEventTracker.h"
#include "DockerHTTPClient.h"
#include "WSLCProcessControl.h"
#include "IORelay.h"
#include "COMImplClass.h"
#include "RuntimeClass.h"
#include "wslc_schema.h"
#include "WSLCCompat.h"
#include "WSLCContainerMetadata.h"
#include "WSLCContainerStateStore.h"
#include "WSLCExitRequestState.h"
#include "WSLCRestartBackoff.h"
#include "WSLCRestartTransaction.h"
#include "WSLCVhdVolume.h"
#include <unordered_map>

namespace wsl::windows::service::wslc {

class WSLCContainer;
class WSLCSession;
class WSLCSessionRuntime;
class WSLCVolumes;
class EventStore;

std::string CleanContainerName(const std::string& name);

class unique_com_disconnect
{
public:
    NON_COPYABLE(unique_com_disconnect);
    DEFAULT_MOVABLE(unique_com_disconnect);

    unique_com_disconnect() = default;
    unique_com_disconnect(Microsoft::WRL::ComPtr<WSLCContainer>&& wrapper) noexcept;
    ~unique_com_disconnect() noexcept;

private:
    Microsoft::WRL::ComPtr<WSLCContainer> m_wrapper;
};

struct ContainerPortMapping
{
    NON_COPYABLE(ContainerPortMapping);

    ContainerPortMapping(VMPortMapping&& VmMapping, uint16_t ContainerPort);
    ContainerPortMapping(ContainerPortMapping&& Other);

    ContainerPortMapping& operator=(ContainerPortMapping&& Other);
    const char* ProtocolString() const;

    WSLCPortMapping Serialize() const;

    VMPortMapping VmMapping;
    uint16_t ContainerPort{};
};

class WSLCContainerImpl : public std::enable_shared_from_this<WSLCContainerImpl>
{
public:
    NON_COPYABLE(WSLCContainerImpl);
    NON_MOVABLE(WSLCContainerImpl);

    WSLCContainerImpl(
        WSLCSession& wslcSession,
        WSLCSessionRuntime& runtime,
        IWSLCPluginNotifier* pluginNotifier,
        std::string&& Id,
        std::string&& Name,
        std::string&& Image,
        std::string NetworkMode,
        std::vector<WSLCVolumeMount>&& volumes,
        std::vector<std::string>&& namedVolumes,
        std::vector<ContainerPortMapping>&& ports,
        std::map<std::string, std::string>&& labels,
        std::function<void(const WSLCContainerImpl*)>&& OnDeleted,
        EventStore& eventStore,
        WSLCContainerState InitialState,
        std::int64_t CreatedAt,
        WSLCProcessFlags InitProcessFlags,
        WSLCContainerFlags ContainerFlags,
        WSLCContainerRestartPolicy RestartPolicy,
        const WSLCPersistedContainerState& PersistentState,
        HRESULT PersistentStateLoadError);

    ~WSLCContainerImpl();

    void Initialize();

    void Rundown() noexcept;

    // Applies the restart policy to a container found when the session starts.
    void OnSessionStart();

    wil::com_ptr<IWSLCProcess> Start(WSLCContainerStartFlags Flags, const WSLCProcessStartOptions* StartOptions);
    void Attach(bool AttachStdin, LPCSTR DetachKeys, WSLCHandle* Stdin, WSLCHandle* Stdout, WSLCHandle* Stderr) const;
    void Stop(_In_ WSLCSignal Signal, _In_ LONG TimeoutSeconds, bool Kill);
    void Restart(_In_ WSLCSignal Signal, _In_ LONG TimeoutSeconds);
    void Delete(WSLCDeleteFlags Flags);
    bool TryPrune();
    void Export(WSLCHandle TarHandle) const;
    void UploadArchive(WSLCHandle TarHandle, LPCSTR DestPath, ULONGLONG ContentSize);
    void DownloadArchive(LPCSTR SrcPath, BOOL FollowLink, WSLCHandle OutHandle);
    void GetStateChangedAt(_Out_ LONGLONG* StateChangedAt);
    void GetCreatedAt(_Out_ LONGLONG* CreatedAt);
    void GetState(_Out_ WSLCContainerState* State);
    void GetInitProcess(_Out_ IWSLCProcess** process) const;
    void Exec(_In_ const WSLCProcessOptions* Options, const WSLCProcessStartOptions* StartOptions, _Out_ IWSLCProcess** Process);
    void Inspect(BOOL Size, LPSTR* Output) const;
    void Logs(WSLCLogsFlags Flags, WSLCHandle* Stdout, WSLCHandle* Stderr, LONGLONG Since, LONGLONG Until, ULONGLONG Tail) const;
    void Stats(LPSTR* Output) const;
    void GetLabels(WSLCLabelInformation** Labels, ULONG* Count) const;
    void ConnectToNetwork(const WSLCNetworkConnectionOptions* Options);
    void DisconnectFromNetwork(LPCSTR NetworkNameOrId);

    void CopyTo(IWSLCContainer** Container) const;
    Microsoft::WRL::ComPtr<WSLCContainer> GetComWrapper() const;

    const std::string& Image() const noexcept;
    std::string Name() const;
    void Rename(std::string name);
    WSLCContainerState State() const noexcept;
    std::vector<WSLCPortMapping> GetPorts() const;

    // Returns the attributes to record for a Docker container event, or nothing if WSLC didn't create the container.
    static std::optional<std::map<std::string, std::string>> GetEventAttributes(std::map<std::string, std::string> DockerAttributes);

    // Re-registers a stopped container's VM-scoped port allocations against the restarted VM.
    void RecoverPorts(const common::docker_schema::ContainerInfo& dockerContainer);

    __requires_lock_held(m_lock) void CommitState(
        WSLCContainerState State, std::int64_t TimeNano, const std::map<std::string, std::string>& DockerAttributes) noexcept;

    const std::string& ID() const noexcept;

    // Returns the container flags used to decide whether to
    // auto-delete the container on stop.
    WSLCContainerFlags Flags() const noexcept
    {
        return m_containerFlags;
    }

    static std::shared_ptr<WSLCContainerImpl> Create(
        const WSLCContainerOptions& Options,
        const std::string& Name,
        WSLCSession& wslcSession,
        WSLCSessionRuntime& runtime,
        IWSLCPluginNotifier* pluginNotifier,
        std::function<void(const WSLCContainerImpl*)>&& OnDeleted,
        EventStore& eventStore,
        std::string_view observedNetworkId);

    // Returns empty if the container disappears before recovery completes.
    static std::shared_ptr<WSLCContainerImpl> Open(
        const common::docker_schema::ContainerInfo& DockerContainer,
        WSLCSession& wslcSession,
        WSLCSessionRuntime& runtime,
        IWSLCPluginNotifier* pluginNotifier,
        std::function<void(const WSLCContainerImpl*)>&& OnDeleted,
        EventStore& eventStore);

    // Appends an event for this container to the session's event stream. Must be called from the Docker
    // event stream thread so that recorded events keep Docker's delivery order.
    void RecordEvent(std::string&& Action, std::int64_t TimeNano) noexcept;
    void RecordEvent(std::string&& Action, std::int64_t TimeNano, const std::map<std::string, std::string>& DockerAttributes) noexcept;

private:
    enum class TransitionKind
    {
        Start,
        Stop,
        Delete
    };

    struct StateTransition
    {
        StateTransition(TransitionKind kind, ContainerEvent expectedEvent) : Kind(kind), ExpectedEvent(expectedEvent)
        {
        }

        const TransitionKind Kind;
        wil::unique_event Completed{wil::EventOptions::ManualReset};
        std::exception_ptr Exception;

        // Access under WSLCContainerImpl::m_lock.
        ContainerEvent ExpectedEvent;
        unique_com_disconnect Wrapper;
    };

    __requires_exclusive_lock_held(m_lock) bool RequestDeleteExclusiveLockHeld(WSLCDeleteFlags Flags, bool Prune = false);

    void AllocateBridgedModePorts();
    void OnEvent(ContainerEvent event, std::optional<int> exitCode, const std::map<std::string, std::string>& attributes, std::int64_t eventTimeNano) noexcept;

    __requires_exclusive_lock_held(m_lock) std::shared_ptr<StateTransition> StartTransition(TransitionKind kind, ContainerEvent expectedEvent);

    // Returns with both locks held when no transition is active (or it matches kind), if waitForRestart, no restart
    // is in flight, and, if waitForExitRequests, no stop or kill request is in flight against an exited run. All
    // conditions are re-checked every time the locks come back.
    void WaitForConflictingTransitionToComplete(
        wil::rwlock_release_exclusive_scope_exit& lock,
        wil::rwlock_release_shared_scope_exit& lifecycleLock,
        std::optional<TransitionKind> kind = std::nullopt,
        bool waitForRestart = true,
        bool waitForExitRequests = false);

    // Phases of Restart(). Identical to Start() and Stop() except that they do not stand down for the
    // restart they are part of. PolicyRestartToken identifies a start requested by the restart policy,
    // which does nothing unless that scheduled restart is still pending.
    wil::com_ptr<IWSLCProcess> StartPhase(
        WSLCContainerStartFlags Flags,
        const WSLCProcessStartOptions* StartOptions,
        bool RestartPhase,
        std::optional<std::uint64_t> PolicyRestartToken = std::nullopt);
    void StopPhase(WSLCSignal Signal, LONG TimeoutSeconds, bool Kill, bool RestartPhase);
    __requires_exclusive_lock_held(m_lock) void CreateInitProcess(std::unique_ptr<WSLCProcessIO> io);

    __requires_exclusive_lock_held(m_lock) void SchedulePolicyRestartLockHeld(std::chrono::milliseconds Delay) noexcept;
    __requires_exclusive_lock_held(m_lock) void CancelPolicyRestartLockHeld() noexcept;
    __requires_shared_lock_held(m_lock) bool HasPolicyRestartAuthorityLockHeld(std::uint64_t Token) const noexcept;
    void RunPolicyRestart(std::uint64_t Token) noexcept;
    void OnPolicyRestartFailed(std::uint64_t Token) noexcept;

    // Logs a failure to save the persisted state and warns the caller.
    void ReportStateSaveFailure(HRESULT Result) noexcept;

    // Undoes what the phases left half-done: releases the resources the stop phase held back and
    // requests the auto-delete OnStopped() deferred, returning that delete's transition.
    __requires_exclusive_lock_held(m_lock) std::shared_ptr<StateTransition> OnFailedRestartExclusiveLockHeld();

    void WaitForCompletionEvent(HANDLE Event) const;
    void WaitForTransitionCompletion(const std::shared_ptr<StateTransition>& transition) const;
    void AttachToTransition(const std::shared_ptr<StateTransition>& transition) const;

    __requires_exclusive_lock_held(m_lock) void CompleteTransition(
        const std::shared_ptr<StateTransition>& transition, std::exception_ptr exception = {}) noexcept;

    __requires_exclusive_lock_held(m_lock) [[nodiscard]] unique_com_disconnect ReleaseResources();
    __requires_exclusive_lock_held(m_lock) void ReleaseRuntimeResources();
    __requires_exclusive_lock_held(m_lock) void UnmountVolumesLockHeld();
    __requires_exclusive_lock_held(m_lock) void ReleaseProcesses();

    // Archive operations stat every bind source, so a container that is not running needs its volumes
    // mounted for the duration of the copy. Each acquire must be paired with a release.
    void AcquireArchiveVolumeMounts();
    void ReleaseArchiveVolumeMounts() noexcept;
    __requires_exclusive_lock_held(m_lock) [[nodiscard]] unique_com_disconnect PrepareDisconnectComWrapper();

    __requires_exclusive_lock_held(m_lock) void OnStopped(int exitCode, const std::map<std::string, std::string>& attributes, std::int64_t stopTimeNano);

    std::map<std::string, std::string> BuildEventAttributes() const;

    void SetExitCode(int ExitCode) noexcept;
    void SignalInitProcessExit() noexcept;

    std::unique_ptr<RelayedProcessIO> CreateRelayedProcessIO(wil::shared_socket stream, WSLCProcessFlags flags);

    wsl::windows::common::wslc_schema::InspectContainer BuildInspectContainer(const wsl::windows::common::docker_schema::InspectContainer& dockerInspect) const;

    void MapPorts();
    void UnmapPorts();

    // Acquires or releases the activity hold so it is held exactly while the container is Running or
    // has a policy restart pending, keeping the session's VM alive across idle teardown.
    __requires_lock_held(m_lock) void UpdateActivityHoldLockHeld() noexcept;

    __requires_shared_lock_held(m_lock) std::string InspectLockHeld(bool Size = false) const;

    // Lifecycle requests hold this shared until their transitions are published; event delivery holds it exclusively.
    // N.B. Stop releases it across the docker request, which can block indefinitely, and re-checks m_stateGeneration instead.
    wil::srwlock m_lifecycleLock;
    mutable wil::srwlock m_lock;
    std::once_flag m_rundown;
    std::string m_name;
    std::string m_image;
    std::string m_id;
    WSLCProcessFlags m_initProcessFlags{};
    WSLCContainerFlags m_containerFlags{};
    mutable std::mutex m_processesLock;
    __guarded_by(m_processesLock) std::vector<std::weak_ptr<DockerExecProcessControl>> m_processes;
    __guarded_by(m_processesLock) Microsoft::WRL::ComPtr<IWSLCProcess> m_initProcess;
    __guarded_by(m_processesLock) std::shared_ptr<DockerContainerProcessControl> m_initProcessControl;

    _Guarded_by_(m_lock) std::shared_ptr<StateTransition> m_transition;

    // Owns the stop/start pair until Running commits, its owner completes cleanup, or the container is Deleted.
    // Start() and Stop() stand down for that window, and OnStopped() retains runtime resources and suppresses
    // auto-removal of an --rm container. Delete() can take effect between the phases, causing the start phase to fail.
    _Guarded_by_(m_lock) std::shared_ptr<WSLCRestartTransaction> m_restart;

    // True between a successful StartPhase() and the release of the container's ports and mounts. A
    // restart leaves this set across the two phases, which is what tells the start phase they are still
    // held and must not be re-acquired.
    _Guarded_by_(m_lock) bool m_runtimeResourcesHeld = false;

    // Number of in-flight archive operations holding the volume mounts. Volumes are mounted exactly
    // while m_runtimeResourcesHeld is set or this is non-zero.
    _Guarded_by_(m_lock) ULONG m_archiveMountUsers = 0;

    // The container outlives any single VM: it survives idle-termination and is reused when the VM
    // restarts. VM-scoped resources (Vm(), Docker(), Volumes(), Events(), Relay()) are therefore
    // fetched from the (stable) runtime at each use rather than cached, since a cached reference
    // would dangle across a restart. They are only valid while a VM lease is held.
    WSLCSessionRuntime& m_runtime;
    std::int64_t m_stateChangedAt{static_cast<std::int64_t>(std::time(nullptr))};
    std::int64_t m_createdAt{};
    WSLCContainerState m_state = WslcContainerStateInvalid;
    __guarded_by(m_lock) std::optional<std::map<std::string, std::string>> m_pendingStopAttributes;

    // Bumped on every state change so a thread that released m_lock can detect a state cycle, not just a difference.
    std::uint64_t m_stateGeneration{};
    WSLCSession& m_wslcSession;
    IWSLCPluginNotifier* m_pluginNotifier;
    std::vector<ContainerPortMapping> m_mappedPorts;
    std::vector<WSLCVolumeMount> m_mountedVolumes;

    std::vector<std::string> m_namedVolumes;

    std::map<std::string, std::string> m_labels;
    Microsoft::WRL::ComPtr<WSLCContainer> m_comWrapper;
    DockerEventTracker::EventTrackingReference m_containerEvents;
    EventStore& m_eventStore;
    std::string m_networkMode;

    // Held (non-empty) while the container is Running, has a policy restart pending, or awaits an exit-request outcome so the
    // session's VM stays alive even when no client holds the wrapper (e.g. a detached `run -d`
    // container). Maintained by UpdateActivityHoldLockHeld(); released automatically when the
    // container is destroyed.
    ActivityRef m_activityHold;

    // Policy admission checks authority under the lifecycle and container locks without transition waits.
    // Rejected validation and attachment preserve pending work; accepted starts consume or cancel it.
    // VM leases protect accepted work; pending policy work holds activity and cannot create a VM.
    // Run duration is captured once at exit and reused for deferred policy decisions.
    const WSLCContainerRestartPolicy m_restartPolicy;

    // Successful stop or kill requests suppress restart for the run. In-flight requests defer the exit decision.
    _Guarded_by_(m_lock) WSLCExitRequestState m_exitRequests;

    // Set while a policy restart is scheduled and not yet started. The container is Exited meanwhile.
    _Guarded_by_(m_lock) bool m_policyRestartPending = false;

    // Bumped by every scheduled policy restart and by every lifecycle request that supersedes one, so a
    // scheduled restart only runs if nothing else happened since.
    _Guarded_by_(m_lock) std::uint64_t m_policyRestartToken = 0;

    // Delay before the next policy restart; reset when a run lasts long enough or by an explicit start.
    _Guarded_by_(m_lock) WSLCRestartBackoff m_restartBackoff;

    // State persisted across VM shutdown for the lifetime of the container. Internally synchronized.
    WSLCContainerStateStore m_persistentState;
};

class DECLSPEC_UUID("B1F1C4E3-C225-4CAE-AD8A-34C004DE1AE4") WSLCContainer
    : public common::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IWSLCContainer, Microsoft::WRL::ChainInterfaces<IWSLCCompatContainer2, IWSLCCompatContainer>, IFastRundown, ISupportErrorInfo>,
      public COMImplClass<WSLCContainerImpl, std::weak_ptr<WSLCContainerImpl>>
{

public:
    WSLCContainer(
        WSLCSession& session,
        const std::string& id,
        const std::string& name,
        const std::string& image,
        WSLCContainerState state,
        std::function<void(const WSLCContainerImpl*)>&& OnDeleted);

    IFACEMETHOD(Attach)(_In_ BOOL AttachStdin, _In_opt_ LPCSTR DetachKeys, _Out_ WSLCHandle* Stdin, _Out_ WSLCHandle* Stdout, _Out_ WSLCHandle* Stderr) override;
    IFACEMETHOD(Stop)(_In_ WSLCSignal Signal, _In_ LONG TimeoutSeconds) override;
    IFACEMETHOD(Restart)(_In_ WSLCSignal Signal, _In_ LONG TimeoutSeconds, _In_opt_ IWarningCallback* WarningCallback) override;
    IFACEMETHOD(Kill)(_In_ WSLCSignal Signal) override;
    IFACEMETHOD(Delete)(WSLCDeleteFlags Flags) override;
    IFACEMETHOD(Export)(_In_ WSLCHandle TarHandle) override;
    IFACEMETHOD(UploadArchive)(_In_ WSLCHandle TarHandle, _In_ LPCSTR DestPath, _In_ ULONGLONG ContentSize) override;
    IFACEMETHOD(DownloadArchive)(_In_ LPCSTR SrcPath, _In_ BOOL FollowLink, _In_ WSLCHandle OutHandle) override;
    IFACEMETHOD(GetState)(_Out_ WSLCContainerState* State) override;
    IFACEMETHOD(GetInitProcess)(_Out_ IWSLCProcess** process) override;
    IFACEMETHOD(Exec)(_In_ const WSLCProcessOptions* Options, _In_opt_ const WSLCProcessStartOptions* StartOptions, _Out_ IWSLCProcess** Process) override;
    IFACEMETHOD(Start)(WSLCContainerStartFlags Flags, _In_opt_ const WSLCProcessStartOptions* StartOptions, _In_opt_ IWarningCallback* WarningCallback) override;
    IFACEMETHOD(StartWithProcess)(
        WSLCContainerStartFlags Flags,
        _In_opt_ const WSLCProcessStartOptions* StartOptions,
        _In_opt_ IWarningCallback* WarningCallback,
        _Out_ IWSLCProcess** Process) override;
    IFACEMETHOD(Inspect)(_In_ BOOL Size, _Out_ LPSTR* Output) override;
    IFACEMETHOD(Logs)(_In_ WSLCLogsFlags Flags, _Out_ WSLCHandle* Stdout, _Out_ WSLCHandle* Stderr, _In_ LONGLONG Since, _In_ LONGLONG Until, _In_ ULONGLONG Tail) override;
    IFACEMETHOD(GetId)(_Out_ WSLCContainerId Id) override;
    IFACEMETHOD(GetName)(_Out_ LPSTR* Name) override;
    IFACEMETHOD(GetImage)(_Out_ LPSTR* Image) override;
    IFACEMETHOD(GetLabels)(_Out_ WSLCLabelInformation** Labels, _Out_ ULONG* Count) override;
    IFACEMETHOD(Stats)(_Out_ LPSTR* Output) override;
    IFACEMETHOD(ConnectToNetwork)(_In_ const WSLCNetworkConnectionOptions* Options) override;
    IFACEMETHOD(DisconnectFromNetwork)(_In_ LPCSTR NetworkNameOrId) override;

    // IWSLCCompatContainer.
    IFACEMETHOD(Start)(_In_ WSLCContainerStartFlags Flags) override;
    IFACEMETHOD(GetInitProcess)(_Out_ IWSLCCompatProcess** Process) override;
    IFACEMETHOD(Exec)(_In_ const WSLCCompatProcessOptions* Options, _Out_ IWSLCCompatProcess** Process) override;
    IFACEMETHOD(Inspect)(_Out_ LPSTR* Output) override;

    // IWSLCCompatContainer2.
    IFACEMETHOD(ConnectNetwork)(_In_ const WSLCCompatNetworkConnection* Network) override;
    IFACEMETHOD(DisconnectNetwork)(_In_ LPCSTR NetworkNameOrId) override;

    IFACEMETHOD(InterfaceSupportsErrorInfo)(REFIID riid);

    // Internal entry points share the caller's execution context.
    HRESULT AttachImpl(BOOL AttachStdin, LPCSTR DetachKeys, WSLCHandle* Stdin, WSLCHandle* Stdout, WSLCHandle* Stderr);
    HRESULT LogsImpl(WSLCLogsFlags Flags, WSLCHandle* Stdout, WSLCHandle* Stderr, LONGLONG Since, LONGLONG Until, ULONGLONG Tail);
    HRESULT StartImpl(WSLCContainerStartFlags Flags, const WSLCProcessStartOptions* StartOptions, IWSLCProcess** Process = nullptr);
    HRESULT StopImpl(WSLCSignal Signal, LONG TimeoutSeconds);
    HRESULT KillImpl(WSLCSignal Signal);
    HRESULT DeleteImpl(WSLCDeleteFlags Flags);
    HRESULT RenameImpl(const std::string& name);
    void CacheName(std::string name) noexcept;
    // S_FALSE means the container is ineligible for pruning.
    HRESULT TryPruneImpl();
    HRESULT GetStateImpl(WSLCContainerState* State);
    HRESULT GetIdImpl(WSLCContainerId Id);
    HRESULT GetNameImpl(LPSTR* Name);
    HRESULT GetImageImpl(LPSTR* Image);

    // Called with the impl's state and process locks held whenever either property changes.
    void CacheState(WSLCContainerState state, const Microsoft::WRL::ComPtr<IWSLCProcess>& initProcess) noexcept;

private:
    Microsoft::WRL::ComPtr<IWSLCSession> ResolveSession(bool Required = true) const;

    Microsoft::WRL::ComPtr<IWeakReference> m_weakSession;

    // Only access this reference while holding a successfully resolved m_weakSession.
    WSLCSession& m_session;
    std::function<void(const WSLCContainerImpl*)> m_onDeleted;

    mutable wil::srwlock m_cacheLock;
    const std::string m_cachedId;
    _Guarded_by_(m_cacheLock) std::string m_cachedName;
    const std::string m_cachedImage;
    _Guarded_by_(m_cacheLock) WSLCContainerState m_cachedState;
    _Guarded_by_(m_cacheLock) Microsoft::WRL::ComPtr<IWSLCProcess> m_cachedInitProcess;
};

} // namespace wsl::windows::service::wslc
