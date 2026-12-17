/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    WSLCSession.cpp

Abstract:

    This file contains the implementation of the WSLCSession COM class.

--*/

#include "precomp.h"
#include "WSLCSession.h"
#include "ComposeLabels.h"
#include "ComposeNormalizer.h"
#include "WSLCComposeOperation.h"
#include "WSLCExecutionContext.h"
#include "WSLCContainer.h"
#include "WSLCNetworkMetadata.h"
#include "ContainerNameGenerator.h"
#include "ServiceContainerLauncher.h"
#include "ServiceProcessLauncher.h"
#include "WindowsCertStore.h"
#include "WslCoreFilesystem.h"
#include "WSLCSessionDefaults.h"
#include "wslpolicies.h"
#include "APICompat.h"
#include "WSLCContainerEntry.h"

using namespace wsl::windows::common;
using io::MultiHandleWait;
using io::OverlappedIOHandle;
using io::WriteHandle;
using wsl::shared::Localization;
using wsl::windows::common::string::FormatHumanReadableSize;
using wsl::windows::common::wslutil::ValidateName;
using wsl::windows::service::wslc::UserCOMCallback;
using wsl::windows::service::wslc::UserHandle;
using wsl::windows::service::wslc::WSLCExecutionContext;
using wsl::windows::service::wslc::WSLCSession;
using wsl::windows::service::wslc::WSLCVirtualMachine;

constexpr auto c_containerdSocket = "/run/containerd/containerd.sock";
constexpr auto c_storageVhdFilename = wsl::windows::wslc::DefaultStorageVhdName;
constexpr uint32_t c_progressPrecision = 4;
constexpr auto c_containerCreateEventTimeout = std::chrono::seconds{60};

// Default grace period to keep an otherwise-idle VM running before tearing it down (used when the
// session's IdleTimeoutSec setting is 0/unset). This avoids thrashing the VM (repeated
// teardown/recreate) when containers are created and destroyed, or operations issued, in quick
// succession. The clock restarts whenever the VM is observed to be non-idle, so a full grace period
// of continuous idleness is required before teardown.
constexpr auto c_vmIdleGracePeriod = std::chrono::seconds(30);

namespace {

class DockerComposeResourceReader final : public wsl::windows::service::wslc::IComposeResourceReader
{
    using DockerHTTPException = wsl::windows::service::wslc::DockerHTTPException;

public:
    explicit DockerComposeResourceReader(wsl::windows::service::wslc::DockerHTTPClient& docker) : m_docker(docker)
    {
    }

    std::vector<docker_schema::ContainerInfo> ListContainers(std::string_view projectName) override
    {
        try
        {
            return m_docker.ListContainers(true, -1, Filters(projectName));
        }
        CATCH_AND_THROW_DOCKER_USER_ERROR("Failed to discover Compose containers");
    }

    std::optional<docker_schema::InspectContainer> InspectContainerByName(const std::string& name) override
    {
        try
        {
            const auto containers = m_docker.ListContainers(true, -1, {{"name", {name}}});
            const auto qualifiedName = "/" + name;
            const auto container = std::ranges::find_if(
                containers, [&](const auto& entry) { return std::ranges::find(entry.Names, qualifiedName) != entry.Names.end(); });

            if (container == containers.end())
            {
                return std::nullopt;
            }

            return InspectContainer(container->Id);
        }
        CATCH_AND_THROW_DOCKER_USER_ERROR("Failed to inspect a Compose container by name");
    }

    std::optional<docker_schema::InspectContainer> InspectContainer(const std::string& idOrName) override
    {
        return Inspect([&]() { return m_docker.InspectContainer(idOrName); });
    }

    std::vector<docker_schema::Network> ListNetworks(std::string_view projectName) override
    {
        try
        {
            return m_docker.ListNetworks(Filters(projectName));
        }
        CATCH_AND_THROW_DOCKER_USER_ERROR("Failed to discover Compose networks");
    }

    std::optional<docker_schema::Network> InspectNetwork(const std::string& idOrName) override
    {
        return Inspect([&]() { return m_docker.InspectNetwork(idOrName); });
    }

    std::vector<docker_schema::Volume> ListVolumes(std::string_view projectName) override
    {
        try
        {
            return m_docker.ListVolumes(Filters(projectName));
        }
        CATCH_AND_THROW_DOCKER_USER_ERROR("Failed to discover Compose volumes");
    }

    std::optional<docker_schema::Volume> InspectVolume(const std::string& name) override
    {
        return Inspect([&]() { return m_docker.InspectVolume(name); });
    }

private:
    static std::map<std::string, std::vector<std::string>> Filters(std::string_view projectName)
    {
        return {{"label", {std::format("{}={}", wsl::windows::service::wslc::compose::label::c_project, projectName)}}};
    }

    template <typename TInspect>
    static std::optional<std::invoke_result_t<TInspect>> Inspect(TInspect&& inspect)
    {
        try
        {
            return std::invoke(std::forward<TInspect>(inspect));
        }
        catch (const wsl::windows::service::wslc::DockerHTTPException& error)
        {
            if (error.StatusCode() == 404)
            {
                return std::nullopt;
            }
            THROW_DOCKER_USER_ERROR_MSG(error, "Failed to inspect a Compose resource");
        }
    }

    wsl::windows::service::wslc::DockerHTTPClient& m_docker;
};

bool IsComposeDefaultNetwork(const docker_schema::Network& network, std::string_view projectKey)
{
    using wsl::windows::service::wslc::ComposeResourceIdentity;
    using wsl::windows::service::wslc::ComposeResourceKind;

    const auto expectedLabels = ComposeResourceIdentity::Labels(
        {.ProjectName = std::string{projectKey}, .Kind = ComposeResourceKind::Network, .LogicalName = "default"});
    return std::ranges::all_of(expectedLabels, [&](const auto& entry) {
        const auto label = network.Labels.find(entry.first);
        return label != network.Labels.end() && label->second == entry.second;
    });
}

// Validates the target path for a NEW session (one with no existing storage VHD): if the path
// already exists it must be an empty directory, so session storage is never mixed with unrelated
// user files. A non-existent path is fine (it will be created). Enforced eagerly at session
// creation and again when the storage VHD is lazily created.
void ValidateNewSessionStorageDirectory(const std::filesystem::path& StoragePath)
{
    // status's error_code distinguishes "doesn't exist yet" (OK, we'll create it) from other I/O errors.
    std::error_code ec;
    const auto status = std::filesystem::status(StoragePath, ec);
    if (ec && ec.value() != ERROR_FILE_NOT_FOUND && ec.value() != ERROR_PATH_NOT_FOUND)
    {
        THROW_IF_WIN32_ERROR_MSG(ec.value(), "status failed for %ls", StoragePath.c_str());
    }

    if (!std::filesystem::exists(status))
    {
        return;
    }

    THROW_HR_WITH_USER_ERROR_IF(
        E_INVALIDARG, Localization::MessageWslcSessionStorageMustBeDirectory(StoragePath.c_str()), !std::filesystem::is_directory(status));

    const bool empty = std::filesystem::is_empty(StoragePath, ec);
    THROW_IF_WIN32_ERROR_MSG(ec.value(), "is_empty failed for %ls", StoragePath.c_str());
    THROW_HR_WITH_USER_ERROR_IF(E_INVALIDARG, Localization::MessageWslcSessionStorageMustBeEmpty(StoragePath.c_str()), !empty);
}

// Group policy: WSLContainerRegistryAllowlist restricts which container-image
// registries can be pulled from or pushed to. The check is enforced here at the
// service boundary so it covers ALL callers (wslc.exe CLI, the WslcSDK C API, and
// any other COM client). Callers pass the parsed repository so no reference is
// parsed twice.
void EnforceRegistryAllowlist(const wslutil::RepositoryReference& Repository)
{
    const auto policiesKey = wsl::windows::policies::OpenPoliciesKey();
    const auto serverWide = wsl::shared::string::MultiByteToWide(Repository.Server);

    if (wsl::windows::policies::IsRegistryAllowed(policiesKey.get(), serverWide))
    {
        return;
    }

    THROW_HR_WITH_USER_ERROR(WSLC_E_REGISTRY_BLOCKED_BY_POLICY, Localization::MessageRegistryBlockedByPolicy(serverWide));
}

std::string IndentLines(const std::string& input, const std::string& prefix, bool prefixFirstLine = true)
{
    if (input.empty())
    {
        return {};
    }

    std::string result = prefixFirstLine ? prefix : "";
    for (size_t i = 0; i < input.size(); i++)
    {
        result.push_back(input[i]);
        if (i + 1 < input.size())
        {
            if (input[i] == '\n' || (input[i] == '\r' && input[i + 1] != '\n'))
            {
                result.append(prefix);
            }
        }
    }

    return result;
}

wslc_schema::InspectImage ConvertInspectImage(const docker_schema::InspectImage& dockerInspect)
{
    wslc_schema::InspectImage wslcInspect{};

    // Direct field mappings
    wslcInspect.Id = dockerInspect.Id;
    wslcInspect.RepoTags = dockerInspect.RepoTags;
    wslcInspect.RepoDigests = dockerInspect.RepoDigests;
    wslcInspect.Parent = dockerInspect.Parent;
    wslcInspect.Comment = dockerInspect.Comment;
    wslcInspect.Created = dockerInspect.Created;
    wslcInspect.Author = dockerInspect.Author;
    wslcInspect.Architecture = dockerInspect.Architecture;
    wslcInspect.Os = dockerInspect.Os;
    wslcInspect.Size = dockerInspect.Size;
    wslcInspect.Metadata = dockerInspect.Metadata;

    // Convert Config from docker_schema to wslc_schema
    if (dockerInspect.Config.has_value())
    {
        wslc_schema::ImageConfig wslcConfig{};
        const auto& dockerConfig = dockerInspect.Config.value();

        wslcConfig.Cmd = dockerConfig.Cmd;
        wslcConfig.Entrypoint = dockerConfig.Entrypoint;
        wslcConfig.Env = dockerConfig.Env;
        wslcConfig.Labels = dockerConfig.Labels;
        wslcConfig.StopSignal = dockerConfig.StopSignal;
        wslcConfig.User = dockerConfig.User;
        wslcConfig.WorkingDir = dockerConfig.WorkingDir;

        if (dockerConfig.ExposedPorts.has_value())
        {
            std::map<std::string, wslc_schema::EmptyObject> ports;
            for (const auto& [port, _] : dockerConfig.ExposedPorts.value())
            {
                ports.emplace(port, wslc_schema::EmptyObject{});
            }
            wslcConfig.ExposedPorts = std::move(ports);
        }

        if (dockerConfig.Volumes.has_value())
        {
            std::map<std::string, wslc_schema::EmptyObject> volumes;
            for (const auto& [path, _] : dockerConfig.Volumes.value())
            {
                volumes.emplace(path, wslc_schema::EmptyObject{});
            }
            wslcConfig.Volumes = std::move(volumes);
        }

        wslcInspect.Config = wslcConfig;
    }

    if (dockerInspect.RootFS.has_value())
    {
        const auto& dockerRootFS = dockerInspect.RootFS.value();
        wslc_schema::ImageRootFS wslcRootFS{};
        wslcRootFS.Type = dockerRootFS.Type;
        wslcRootFS.Layers = dockerRootFS.Layers;
        wslcInspect.RootFS = std::move(wslcRootFS);
    }

    return wslcInspect;
}

using wsl::windows::service::wslc::c_descriptors;
using wsl::windows::service::wslc::c_mountains;

// Generate a random container name in the format "descriptor_mountain".
// When retry > 0, appends a random digit (0-9) to reduce collisions.
std::string GenerateContainerName(int retry)
{
    std::mt19937 gen(std::random_device{}());

    std::uniform_int_distribution<size_t> leftDist(0, c_descriptors.size() - 1);
    std::uniform_int_distribution<size_t> rightDist(0, c_mountains.size() - 1);

    auto name = std::format("{}_{}", c_descriptors[leftDist(gen)], c_mountains[rightDist(gen)]);

    if (retry > 0)
    {
        std::uniform_int_distribution<int> digitDist(0, 9);
        name += std::to_string(digitDist(gen));
    }

    return name;
}

} // namespace

namespace wsl::windows::service::wslc {

// COM object returned by WSLCSession::RegisterCrashDumpCallback. Holds a strong reference to the
// owning session so the session COM facade cannot be destroyed before all subscriptions are
// released. When the last reference is dropped, the destructor removes the matching entry from
// the session's callback list. Safe to release in any order with respect to the session pointer
// that the client also holds.
//
// The subscription is returned to callers as a bare IUnknown -- the type is an opaque lifetime
// handle with no methods of its own, so there is no need for a dedicated COM interface.
class CrashDumpSubscription
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown, IFastRundown>
{
public:
    HRESULT RuntimeClassInitialize(Microsoft::WRL::ComPtr<WSLCSession> Session, WSLCSession::CrashDumpCallbackList::iterator It)
    {
        m_session = std::move(Session);
        m_iterator = It;
        return S_OK;
    }

    ~CrashDumpSubscription()
    {
        if (m_session)
        {
            m_session->RemoveCrashDumpCallback(m_iterator);
        }
    }

private:
    Microsoft::WRL::ComPtr<WSLCSession> m_session;
    WSLCSession::CrashDumpCallbackList::iterator m_iterator{};
};

UserHandle::UserHandle(WSLCSession& Session, HANDLE handle) : m_session(&Session), m_handle(handle)
{
    WI_ASSERT(!!m_handle);
}

UserHandle::UserHandle(UserHandle&& Other)
{
    *this = std::move(Other);
}

UserHandle& UserHandle::operator=(UserHandle&& Other)
{
    if (this != &Other)
    {
        Reset();
        m_session = Other.m_session;
        m_handle = Other.m_handle;

        Other.m_handle = nullptr;
        Other.m_session = nullptr;
    }
    return *this;
}

void UserHandle::Reset()
{
    if (m_handle != nullptr)
    {
        WI_ASSERT(m_session != nullptr);

        m_session->ReleaseUserHandle(m_handle);
        m_handle = nullptr;
    }
}

UserHandle::~UserHandle()
{
    Reset();
}

HANDLE UserHandle::Get() const noexcept
{
    return m_handle;
}

UserCOMCallback::UserCOMCallback(WSLCSession& Session) noexcept : m_session(&Session), m_threadId(GetCurrentThreadId())
{
}

UserCOMCallback::UserCOMCallback(UserCOMCallback&& Other) noexcept
{
    *this = std::move(Other);
}

UserCOMCallback& UserCOMCallback::operator=(UserCOMCallback&& Other) noexcept
{
    if (this != &Other)
    {
        Reset();
        m_session = Other.m_session;
        m_threadId = Other.m_threadId;

        Other.m_threadId = 0;
        Other.m_session = nullptr;
    }
    return *this;
}

void UserCOMCallback::Reset() noexcept
{
    if (m_threadId != 0)
    {
        WI_ASSERT(m_session != nullptr);

        m_session->UnregisterUserCOMCallback(m_threadId);
        m_threadId = 0;

        LOG_IF_FAILED(CoDisableCallCancellation(nullptr));
    }
}

UserCOMCallback::~UserCOMCallback() noexcept
{
    Reset();
}

HRESULT WSLCSession::GetProcessHandle(_Out_ HANDLE* ProcessHandle)
try
{
    RETURN_HR_IF_NULL(E_POINTER, ProcessHandle);

    *ProcessHandle = wslutil::DuplicateHandle(GetCurrentProcess(), PROCESS_SET_QUOTA | PROCESS_TERMINATE | SYNCHRONIZE);
    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::Initialize(
    _In_ const WSLCSessionInitSettings* Settings,
    _In_ IWSLCVirtualMachineFactory* VmFactory,
    _In_ IWSLCPluginNotifier* PluginNotifier,
    _In_opt_ IWarningCallback* WarningCallback)
try
{
    RETURN_HR_IF(E_POINTER, Settings == nullptr || VmFactory == nullptr);
    RETURN_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED), m_vmFactoryGitCookie != 0);

    THROW_HR_IF_MSG(
        E_INVALIDARG, WI_IsAnyFlagSet(Settings->FeatureFlags, ~WSLCFeatureFlagsValid), "Invalid feature flags: 0x%x", Settings->FeatureFlags);
    THROW_HR_IF_MSG(
        E_INVALIDARG,
        WI_IsAnyFlagSet(Settings->StorageFlags, ~WSLCSessionStorageFlagsValid),
        "Invalid storage flags: 0x%x",
        Settings->StorageFlags);

    // Set up a warning context for the duration of initialization so that non-fatal
    // failures are streamed to the CLI.
    WSLCExecutionContext warningContext(this, WarningCallback);

    // The VM (and storage VHD) is created lazily on the first operation. Validate the storage
    // configuration eagerly here so misconfiguration is reported at session creation rather than
    // surfacing later on the first VM-starting operation.
    if (Settings->StoragePath != nullptr)
    {
        const std::filesystem::path storagePath{Settings->StoragePath};
        THROW_HR_WITH_USER_ERROR_IF(E_INVALIDARG, Localization::MessagePathNotAbsolute(Settings->StoragePath), !storagePath.is_absolute());

        const auto vhdPath = storagePath / c_storageVhdFilename;
        std::error_code existsError;
        const bool vhdExists = std::filesystem::exists(vhdPath, existsError);
        THROW_IF_WIN32_ERROR_MSG(existsError.value(), "exists failed for %ls", vhdPath.c_str());

        if (WI_IsFlagSet(Settings->StorageFlags, WSLCSessionStorageFlagsNoCreate))
        {
            // The storage VHD must already exist (ConfigureStorage will not create it).
            THROW_HR_WITH_USER_ERROR_IF(
                HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND), Localization::MessageWslcSessionStorageNotFound(Settings->StoragePath), !vhdExists);
        }
        else if (!vhdExists)
        {
            // New session: the target path (if it exists) must be an empty directory.
            ValidateNewSessionStorageDirectory(storagePath);
        }
    }

    // N.B. No locking is required because Initialize() is always called before the session is returned to the caller.
    m_id = Settings->SessionId;
    m_displayName = Settings->DisplayName ? Settings->DisplayName : L"";
    m_creatorProcessName = Settings->CreatorProcessName ? Settings->CreatorProcessName : L"";
    m_featureFlags = Settings->FeatureFlags;
    m_pluginNotifier = PluginNotifier;

    // Park the VM factory in the Global Interface Table. It is supplied here (on the call that
    // creates the session) but used on demand from other threads/apartments; storing the raw
    // proxy and calling it later would raise RPC_E_WRONG_THREAD.
    m_git = wil::CoCreateInstance<IGlobalInterfaceTable>(CLSID_StdGlobalInterfaceTable, CLSCTX_INPROC_SERVER);
    THROW_IF_FAILED(m_git->RegisterInterfaceInGlobal(VmFactory, __uuidof(IWSLCVirtualMachineFactory), &m_vmFactoryGitCookie));

    // Persist a deep copy of the settings (and the creating user's SID) required to
    // (re)create the VM on demand.
    const auto tokenInfo = wil::get_token_information<TOKEN_USER>(GetCurrentProcessToken());
    PersistSettings(*Settings, tokenInfo->User.Sid);

    WSL_LOG(
        "SessionInitialized",
        TraceLoggingValue(m_id, "SessionId"),
        TraceLoggingValue(m_displayName.c_str(), "DisplayName"),
        TraceLoggingValue(m_creatorProcessName.c_str(), "CreatorProcess"));

    const auto idleGracePeriod = m_settings.IdleTimeoutSec > 0 ? std::chrono::seconds(m_settings.IdleTimeoutSec) : c_vmIdleGracePeriod;

    WSLCSessionRuntime::RuntimeHooks hooks;
    hooks.BringUp = [this]() {
        // Configure storage.
        ConfigureStorage(m_settings, m_userSid.empty() ? nullptr : reinterpret_cast<PSID>(m_userSid.data()));

        // Mirror the host's trusted root CAs into the VM before dockerd starts.
        InstallTrustedRootCertificates();

        // Launch containerd first, then dockerd with the external containerd socket.
        StartContainerd();

        // Reset the readiness event before (re)starting dockerd so a stale signal from a prior
        // VM instance is not observed.
        m_runtime.ResetDockerdReady();
        StartDockerd();

        m_runtime.InitializeDockerRuntime(m_storageVhdPath.parent_path());
    };

    hooks.RecoverState = [this]() {
        RecoverExistingNetworks();
        RecoverExistingContainers();
    };

    hooks.TearDownSessionState = [this](bool permanent) {
        std::lock_guard containersLock(m_containersLock);
        std::lock_guard networksLock(m_networksLock);

        // Network metadata is rebuilt from dockerd on every VM start, so it is always dropped.
        m_networks.clear();

        // Container wrappers are kept alive across idle teardown (only cleared on permanent shutdown)
        // so client COM references stay valid; RecoverState reattaches them to the restarted VM.
        if (permanent)
        {
            for (const auto& [_, container] : m_containers)
            {
                container->Rundown();
            }

            m_containers.clear();
        }
    };

    hooks.OnSpontaneousExit = [this]() { LOG_IF_FAILED(Terminate()); };

    // Forward VM start/stop to plugins. Both are best-effort: errors are logged and ignored so a
    // misbehaving plugin cannot abort VM startup or the operation that triggered it.
    hooks.OnVmStarted = [this]() {
        if (m_pluginNotifier)
        {
            LOG_IF_FAILED(m_pluginNotifier->OnVmStarted());
        }
    };

    hooks.OnVmStopping = [this]() {
        if (m_pluginNotifier)
        {
            LOG_IF_FAILED(m_pluginNotifier->OnVmStopping());
        }
    };

    hooks.OnCrashDump = std::bind(
        &WSLCSession::OnCrashDumpWritten, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3, std::placeholders::_4, std::placeholders::_5);

    hooks.OnVolumeEvent = std::bind(
        &WSLCSession::OnVolumeEvent, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3, std::placeholders::_4);

    WSLCSessionRuntime::SessionContext sessionContext;
    sessionContext.Id = m_id;
    sessionContext.DisplayName = m_displayName;
    sessionContext.Terminating = &m_terminating;
    sessionContext.SessionTerminatingEvent = m_sessionTerminatingEvent;
    sessionContext.SessionTerminatedEvent = m_sessionTerminatedEvent;

    m_runtime.Initialize(m_vmFactoryGitCookie, m_git, &m_settings, idleGracePeriod, std::move(sessionContext), std::move(hooks));

    m_containerEventTracking = m_runtime.Events().RegisterContainerCreate(
        std::bind(&WSLCSession::OnContainerCreated, this, std::placeholders::_1, std::placeholders::_2));

    m_networkEventTracking = m_runtime.Events().RegisterNetworkUpdates(std::bind(
        &WSLCSession::OnNetworkEvent, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3, std::placeholders::_4));

    m_imageEventTracking = m_runtime.Events().RegisterImageUpdates(std::bind(
        &WSLCSession::OnImageEvent, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3, std::placeholders::_4));

    m_containerActionTracking = m_runtime.Events().RegisterContainerActions(std::bind(
        &WSLCSession::OnContainerAction, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3, std::placeholders::_4));

    return S_OK;
}
CATCH_RETURN()

void WSLCSession::PersistSettings(const WSLCSessionInitSettings& Settings, PSID UserSid)
{
    m_settings = Settings;

    // Repoint the string fields at storage owned by the session so they outlive the caller's buffers.
    m_settings.DisplayName = m_displayName.c_str();

    if (Settings.CreatorProcessName != nullptr)
    {
        m_settingsCreatorProcessName = Settings.CreatorProcessName;
        m_settings.CreatorProcessName = m_settingsCreatorProcessName->c_str();
    }
    else
    {
        m_settings.CreatorProcessName = nullptr;
    }

    if (Settings.StoragePath != nullptr)
    {
        m_settingsStoragePath = Settings.StoragePath;
        m_settings.StoragePath = m_settingsStoragePath->c_str();
    }
    else
    {
        m_settings.StoragePath = nullptr;
    }

    if (Settings.RootVhdTypeOverride != nullptr)
    {
        m_settingsRootVhdTypeOverride = Settings.RootVhdTypeOverride;
        m_settings.RootVhdTypeOverride = m_settingsRootVhdTypeOverride->c_str();
    }
    else
    {
        m_settings.RootVhdTypeOverride = nullptr;
    }

    THROW_HR_IF(E_UNEXPECTED, UserSid == nullptr);

    const auto length = GetLengthSid(UserSid);
    const auto* bytes = reinterpret_cast<const BYTE*>(UserSid);
    m_userSid.assign(bytes, bytes + length);
}

WSLCSession::VmLease WSLCSession::AcquireLease(WSLCSessionRuntime::VmLeasePolicy Policy)
{
    return m_runtime.AcquireVmLease(Policy);
}

WSLCSession::~WSLCSession()
{
    WSL_LOG("SessionTerminated", TraceLoggingValue(m_id, "SessionId"), TraceLoggingValue(m_displayName.c_str(), "DisplayName"));

    LOG_IF_FAILED(Terminate());

    // Wait for any relay-driven termination to complete before returning from the destructor.
    m_terminationCompleteEvent.wait();
    if (auto* relay = m_runtime.Relay())
    {
        relay->Stop();
    }

    if (m_serviceReference)
    {
        // wslservice holds a reference to this object until this process exits.
        // Manually disconnect from the service when the session terminates so the service doesn't keep a reference to this module indefinitely.
        ComCallData data{};
        data.pUserDefined = m_serviceReference.get();

        LOG_IF_FAILED(m_serviceReferenceContext->ContextCallback(
            [](ComCallData* data) -> HRESULT {
                return CoDisconnectObject(static_cast<IWSLCSessionReference*>(data->pUserDefined), 0);
            },
            &data,
            IID_IContextCallback,
            5,
            nullptr));
    }
}

void WSLCSession::SetServiceReference(IWSLCSessionReference* Reference)
{
    THROW_IF_FAILED(CoGetObjectContext(IID_PPV_ARGS(&m_serviceReferenceContext)));
    m_serviceReference = Reference;
}

void WSLCSession::ConfigureStorage(const WSLCSessionInitSettings& Settings, PSID UserSid)
{
    if (Settings.StoragePath == nullptr)
    {
        // If no storage path is specified, use a tmpfs for convenience.
        m_runtime.Vm().Mount("", wsl::windows::wslc::ContainerdStorageMountPoint, "tmpfs", "", 0);
        m_runtime.SetStorageMounted(true);
        return;
    }

    std::filesystem::path storagePath{Settings.StoragePath};
    THROW_HR_WITH_USER_ERROR_IF(E_INVALIDARG, Localization::MessagePathNotAbsolute(Settings.StoragePath), !storagePath.is_absolute());

    m_storageVhdPath = storagePath / c_storageVhdFilename;

    std::string diskDevice;
    std::optional<ULONG> diskLun{};
    bool vhdCreated = false;

    auto deleteVhdOnFailure = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
        if (vhdCreated)
        {
            if (diskLun.has_value())
            {
                m_runtime.Vm().DetachDisk(diskLun.value());
            }

            LOG_IF_WIN32_BOOL_FALSE(DeleteFileW(m_storageVhdPath.c_str()));
        }
    });

    auto result =
        wil::ResultFromException([&]() { diskDevice = m_runtime.Vm().AttachDisk(m_storageVhdPath.c_str(), false).second; });

    if (FAILED(result))
    {
        THROW_HR_IF_MSG(
            result,
            result != HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND) && result != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND),
            "Failed to attach vhd: %ls",
            m_storageVhdPath.c_str());

        // No existing VHD — this is a new session. Reject if the caller forbade creation.
        THROW_HR_WITH_USER_ERROR_IF(
            HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND),
            Localization::MessageWslcSessionStorageNotFound(Settings.StoragePath),
            WI_IsFlagSet(Settings.StorageFlags, WSLCSessionStorageFlagsNoCreate));

        // Reject any non-empty existing path so we don't mix user files with session storage.
        ValidateNewSessionStorageDirectory(storagePath);

        // If the VHD wasn't found, create it.
        WSL_LOG("CreateStorageVhd", TraceLoggingValue(m_storageVhdPath.c_str(), "StorageVhdPath"));

        if (WI_IsFlagSet(Settings.StorageFlags, WSLCSessionStorageFlagsWarnCustomLocation))
        {
            EMIT_USER_WARNING(Localization::MessageWslcSessionStorageCustomLocation(storagePath.c_str()));
        }

        std::filesystem::create_directories(storagePath);
        wsl::core::filesystem::CreateVhd(m_storageVhdPath.c_str(), Settings.MaximumStorageSizeMb * _1MB, UserSid, false, false);
        vhdCreated = true;

        // Then attach the new disk.
        std::tie(diskLun, diskDevice) = m_runtime.Vm().AttachDisk(m_storageVhdPath.c_str(), false);

        // Then format it.
        m_runtime.Vm().Ext4Format(diskDevice);
    }

    // Mount the device to /root.
    m_runtime.Vm().Mount(diskDevice.c_str(), wsl::windows::wslc::ContainerdStorageMountPoint, "ext4", "discard", 0);
    m_runtime.SetStorageMounted(true);

    // Configure swap on a separate ephemeral VHD.
    if (Settings.SwapSizeMb > 0)
    {
        try
        {
            std::filesystem::path swapVhdPath = storagePath / "swap.vhdx";
            m_runtime.SetSwapVhdPath(swapVhdPath);
            DeleteFileW(swapVhdPath.c_str()); // Remove stale swap from prior run
            wsl::core::filesystem::CreateVhd(swapVhdPath.c_str(), static_cast<ULONGLONG>(Settings.SwapSizeMb) * _1MB, UserSid, false, false);

            auto [_, swapDevice] = m_runtime.Vm().AttachDisk(swapVhdPath.c_str(), false);

            // Fire-and-forget: mkswap + swapon runs asynchronously since swap is best-effort.
            auto cmd = std::format("/usr/sbin/mkswap {0} && /usr/sbin/swapon {0}", swapDevice);
            ServiceProcessLauncher launcher("/bin/sh", {"/bin/sh", "-c", cmd});
            launcher.Launch(m_runtime.Vm());
        }
        catch (...)
        {
            LOG_CAUGHT_EXCEPTION();
            EMIT_USER_WARNING(Localization::MessageWslcSwapInitFailed());
        }
    }

    deleteVhdOnFailure.release();
}

HRESULT WSLCSession::GetId(ULONG* Id)
{
    RETURN_HR_IF_NULL(E_POINTER, Id);

    *Id = m_id;

    return S_OK;
}

HRESULT WSLCSession::GetDisplayName(_Out_ LPWSTR* DisplayName)
try
{
    RETURN_HR_IF_NULL(E_POINTER, DisplayName);
    *DisplayName = nullptr;

    *DisplayName = wil::make_unique_string<wil::unique_cotaskmem_string>(m_displayName.c_str()).release();
    return S_OK;
}
CATCH_RETURN();

void WSLCSession::OnDockerdExited()
{
    if (!m_sessionTerminatingEvent.is_signaled() && m_runtime.ExitDisposition() != WSLCSessionRuntime::VmExitDisposition::StopRequested)
    {
        WSL_LOG("UnexpectedDockerdExit", TraceLoggingValue(m_displayName.c_str(), "Name"));
    }
}

void WSLCSession::OnContainerdExited()
{
    if (!m_sessionTerminatingEvent.is_signaled() && m_runtime.ExitDisposition() != WSLCSessionRuntime::VmExitDisposition::StopRequested)
    {
        WSL_LOG("UnexpectedContainerdExit", TraceLoggingValue(m_displayName.c_str(), "Name"));
    }
}

ServiceRunningProcess WSLCSession::StartProcess(
    const std::string& Executable, const std::vector<std::string>& Args, PCSTR LogSource, std::function<void()>&& ExitCallback)
{
    ServiceProcessLauncher launcher{Executable, Args, {{"PATH=/bin:/usr/local/sbin:/usr/bin:/usr/sbin:/sbin"}}};

    auto process = launcher.Launch(m_runtime.Vm());

    m_runtime.Relay()->AddHandle(std::make_unique<windows::common::io::LineBasedReadHandle>(
        process.GetStdHandle(1), [this, LogSource](const auto& data) { m_runtime.OnProcessLog(data, LogSource); }));

    m_runtime.Relay()->AddHandle(std::make_unique<windows::common::io::LineBasedReadHandle>(
        process.GetStdHandle(2), [this, LogSource](const auto& data) { m_runtime.OnProcessLog(data, LogSource); }));

    m_runtime.Relay()->AddHandle(std::make_unique<windows::common::io::EventHandle>(process.GetExitEvent(), std::move(ExitCallback)));

    return process;
}

void WSLCSession::StartContainerd()
{
    constexpr auto c_containerdRoot = "/var/lib/docker/containerd/daemon";
    constexpr auto c_containerdState = "/run/docker/containerd/daemon";

    std::vector<std::string> args{"/usr/bin/containerd", "--address", c_containerdSocket, "--root", c_containerdRoot, "--state", c_containerdState};

    if (WI_IsFlagSet(m_featureFlags, WslcFeatureFlagsDebug))
    {
        args.emplace_back("--log-level");
        args.emplace_back("debug");
    }

    m_runtime.SetContainerdProcess(StartProcess("/usr/bin/containerd", args, "containerd", std::bind(&WSLCSession::OnContainerdExited, this)));
    WSL_LOG("ContainerdStarted");
}

void WSLCSession::StartDockerd()
{
    std::vector<std::string> args{"/usr/bin/dockerd", "--containerd", c_containerdSocket};

    if (WI_IsFlagSet(m_featureFlags, WslcFeatureFlagsDebug))
    {
        args.emplace_back("--debug");
    }

    m_runtime.SetDockerdProcess(StartProcess("/usr/bin/dockerd", args, "dockerd", std::bind(&WSLCSession::OnDockerdExited, this)));
    WSL_LOG("DockerdStarted");
}

void WSLCSession::InstallTrustedRootCertificates()
try
{
    const auto pem = CollectTrustedRootCertificatesPem();
    if (pem.empty())
    {
        WSL_LOG("InstallTrustedRootCertificatesSkipped");
        return;
    }

    // dockerd and containerd read the certificates found in /etc/ssl/certs into
    // their default system certificate pool.
    constexpr auto c_certPath = "/etc/ssl/certs/wsl-windows-roots.pem";
    const auto script = std::format("cat > '{}'", c_certPath);

    ServiceProcessLauncher launcher("/bin/sh", {"/bin/sh", "--norc", "-c", script}, {}, WSLCProcessFlagsStdin);
    auto process = launcher.Launch(m_runtime.Vm());

    std::unique_ptr<OverlappedIOHandle> writeStdin(
        new WriteHandle(process.GetStdHandle(WSLCFDStdin), std::vector<char>{pem.begin(), pem.end()}));
    std::vector<std::unique_ptr<OverlappedIOHandle>> extraHandles;
    extraHandles.emplace_back(std::move(writeStdin));

    const auto result = process.WaitAndCaptureOutput(60000UL, std::move(extraHandles));
    THROW_HR_IF_MSG(E_FAIL, result.Code != 0, "%hs", launcher.FormatResult(result).c_str());

    WSL_LOG(
        "InstalledTrustedRootCertificates",
        TraceLoggingValue(c_certPath, "Path"),
        TraceLoggingValue(static_cast<uint64_t>(pem.size()), "BundleBytes"));
}
catch (...)
{
    // Best-effort: failing to install the host's trusted roots must not prevent the session from starting.
    LOG_CAUGHT_EXCEPTION_MSG("Failed to install trusted root certificates into the VM");
    EMIT_USER_WARNING(Localization::MessageWslcInstallCertsFailed(wslutil::GetErrorString(wil::ResultFromCaughtException())));
}

std::vector<std::string> WSLCSession::StreamImageOperation(
    DockerHTTPClient::HTTPRequestContext& requestContext, LPCSTR Image, LPCSTR OperationName, IProgressCallback* ProgressCallback)
{
    constexpr std::string_view c_digestStatusPrefix = "Digest: ";

    std::vector<std::string> pulledDigests;

    auto io = CreateIOContext();

    struct Response
    {
        boost::beast::http::status result;
        bool isJson = false;
    };

    std::optional<UserCOMCallback> comCall;
    if (ProgressCallback != nullptr)
    {
        comCall = RegisterUserCOMCallback();
    }

    std::optional<Response> httpResponse;

    auto onHttpResponse = [&](const boost::beast::http::message<false, boost::beast::http::buffer_body>& response) {
        WSL_LOG(
            "ImageOperationHttpResponse",
            TraceLoggingValue(OperationName, "Operation"),
            TraceLoggingValue(static_cast<int>(response.result()), "StatusCode"));

        auto it = response.find(boost::beast::http::field::content_type);
        httpResponse.emplace(response.result(), it != response.end() && it->value().starts_with("application/json"));
    };

    std::string errorJson;
    std::optional<std::string> reportedError;
    auto onChunk = [&](const gsl::span<char>& Content) {
        if (httpResponse.has_value() && httpResponse->result != boost::beast::http::status::ok)
        {
            // If the status code is an error, then this is an error message, not a progress update.
            errorJson.append(Content.data(), Content.size());
            return;
        }

        std::string contentString{Content.begin(), Content.end()};
        WSL_LOG(
            "ImageOperationProgress",
            TraceLoggingValue(OperationName, "Operation"),
            TraceLoggingValue(Image, "Image"),
            TraceLoggingValue(contentString.c_str(), "Content"));

        auto parsed = wsl::shared::FromJson<docker_schema::CreateImageProgress>(contentString.c_str());

        if (parsed.errorDetail.has_value())
        {
            if (reportedError.has_value())
            {
                LOG_HR_MSG(
                    E_UNEXPECTED,
                    "Received multiple error messages during image %hs. Previous: %hs, New: %hs",
                    OperationName,
                    reportedError->c_str(),
                    parsed.errorDetail->message.c_str());
                EMIT_USER_WARNING(wsl::shared::string::MultiByteToWide(*reportedError));
            }

            reportedError = FormatDockerEngineError(parsed.errorDetail->message);
            return;
        }

        // A pull reports the digest each tag resolved to on its own status line. This and the
        // "Pulling from" line are the only per-tag messages both the graphdriver and containerd image
        // stores emit identically; the trailing "Status:" line is per-pull on one and per-tag on the
        // other, so it is not usable to enumerate what was pulled.
        if (parsed.status.starts_with(c_digestStatusPrefix))
        {
            pulledDigests.emplace_back(parsed.status.substr(c_digestStatusPrefix.size()));
        }

        if (ProgressCallback != nullptr)
        {
            THROW_IF_FAILED(ProgressCallback->OnProgress(
                parsed.status.c_str(), parsed.id.c_str(), parsed.progressDetail.current, parsed.progressDetail.total));
        }
    };

    io.AddHandle(std::make_unique<DockerHTTPClient::DockerHttpResponseHandle>(requestContext, std::move(onHttpResponse), std::move(onChunk)));

    io.Run({});

    THROW_HR_IF(E_UNEXPECTED, !httpResponse.has_value());

    if (httpResponse->result != boost::beast::http::status::ok)
    {
        std::string errorMessage;
        if (httpResponse->isJson)
        {
            // operation failed, parse the error message.
            errorMessage = FormatDockerEngineError(wsl::shared::FromJson<docker_schema::ErrorResponse>(errorJson.c_str()).message);
        }
        else
        {
            // If no error message was explicitly returned, use the response body, if any.
            errorMessage = errorJson;
        }

        if (httpResponse->result == boost::beast::http::status::not_found)
        {
            THROW_HR_WITH_USER_ERROR(WSLC_E_IMAGE_NOT_FOUND, errorMessage);
        }
        else if (httpResponse->result == boost::beast::http::status::bad_request)
        {
            THROW_HR_WITH_USER_ERROR(E_INVALIDARG, errorMessage);
        }
        else
        {
            THROW_HR_WITH_USER_ERROR(E_FAIL, errorMessage);
        }
    }
    else if (reportedError.has_value())
    {
        // Can happen if an error is returned during progress after receiving an OK status.
        THROW_HR_WITH_USER_ERROR(E_FAIL, reportedError.value().c_str());
    }

    return pulledDigests;
}

void WSLCSession::OnImageCreated(const std::string& ImageNameOrId) noexcept
try
{
    LOG_IF_FAILED(m_pluginNotifier->OnImageCreated(InspectImageLockHeld(ImageNameOrId).c_str()));
}
CATCH_LOG()

void WSLCSession::OnRepositoryImagesCreated(const wslutil::RepositoryReference& Repository, const std::vector<std::string>& Digests) noexcept
try
{
    // An --all-tags pull names a repository, so the images it created are identified by the digests the
    // pull itself reported rather than by enumerating the repository afterwards: enumerating observes
    // whatever the repository holds once the pull has finished, which is both wider than what this pull
    // created and open to being changed in between. Notifying by digest reference rather than by tag
    // keeps each notification bound to the artifact that was pulled even if its tags move, and the
    // inspect payload already carries every tag pointing at it.
    std::vector<std::string> notified;
    for (const auto& digest : Digests)
    {
        if (std::ranges::find(notified, digest) == notified.end())
        {
            notified.emplace_back(digest);
            OnImageCreated(std::format("{}@{}", Repository.Name, digest));
        }
    }
}
CATCH_LOG()

void WSLCSession::OnImageDeleted(const std::string& ImageId) noexcept
try
{
    LOG_IF_FAILED(m_pluginNotifier->OnImageDeleted(ImageId.c_str()));
}
CATCH_LOG()

HRESULT WSLCSession::PullImage(LPCSTR Image, LPCSTR RegistryAuthenticationInformation, BOOL AllTags, IProgressCallback* ProgressCallback, IWarningCallback* WarningCallback)
try
{
    WSLCExecutionContext context(this, WarningCallback);

    RETURN_HR_IF_NULL(E_POINTER, Image);

    auto runtime = m_runtime.Acquire();
    PullImageLockHeld(Image, RegistryAuthenticationInformation, AllTags, ProgressCallback);
    return S_OK;
}
CATCH_RETURN();

void WSLCSession::PullImageLockHeld(LPCSTR Image, LPCSTR RegistryAuthenticationInformation, BOOL AllTags, IProgressCallback* ProgressCallback)
{
    const auto reference = wslutil::ImageReference::Parse(Image);
    const auto& repo = reference.Repository;
    auto tagOrDigest = reference.TagOrDigest();

    THROW_HR_WITH_USER_ERROR_IF(E_INVALIDARG, Localization::WSLCCLI_AllTagsWithTagError(), AllTags && tagOrDigest.has_value());

    if (!AllTags && !tagOrDigest.has_value())
    {
        tagOrDigest = "latest";
    }

    EnforceRegistryAllowlist(repo);

    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());

    std::optional<std::string> registryAuth;

    if (RegistryAuthenticationInformation != nullptr && *RegistryAuthenticationInformation != '\0')
    {
        registryAuth = std::string(RegistryAuthenticationInformation);
    }

    auto requestContext = m_runtime.Docker().PullImage(repo.Name, tagOrDigest, registryAuth);

    const auto pulledDigests = StreamImageOperation(*requestContext, Image, "Pull", ProgressCallback);

    if (AllTags)
    {
        OnRepositoryImagesCreated(repo, pulledDigests);
    }
    else
    {
        OnImageCreated(Image);
    }
}

HRESULT WSLCSession::BuildImage(const WSLCBuildImageOptions* Options, IProgressCallback* ProgressCallback, HANDLE CancelEvent)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, Options);

    // The build context is either a Windows directory or a stream relayed to docker's stdin, never both. The stream is
    // a tar archive, or a bare Dockerfile that is built with an empty context. A streamed context occupies stdin, so it
    // cannot also carry a Dockerfile handle.
    const bool streamContext = Options->ContextHandle.Type != WSLCHandleTypeUnknown;
    const bool hasContextPath = Options->ContextPath != nullptr && *Options->ContextPath != L'\0';
    RETURN_HR_IF(E_INVALIDARG, streamContext == hasContextPath);
    RETURN_HR_IF(E_INVALIDARG, streamContext && Options->DockerfileHandle.Type != WSLCHandleTypeUnknown);
    RETURN_HR_IF(E_INVALIDARG, !streamContext && Options->DockerfilePath != nullptr);
    RETURN_HR_IF(E_INVALIDARG, Options->Tags.Count > 0 && Options->Tags.Values == nullptr);
    RETURN_HR_IF(E_INVALIDARG, Options->BuildArgs.Count > 0 && Options->BuildArgs.Values == nullptr);
    RETURN_HR_IF(E_INVALIDARG, Options->Labels.Count > 0 && Options->Labels.Values == nullptr);
    RETURN_HR_IF(E_INVALIDARG, Options->Secrets.Count > 0 && Options->Secrets.Values == nullptr);
    THROW_HR_IF_MSG(
        E_INVALIDARG,
        WI_IsAnyFlagSet(static_cast<WSLCBuildImageFlags>(Options->Flags), ~WSLCBuildImageFlagsValid),
        "Invalid flags: 0x%x",
        Options->Flags);

    auto stdinHandle = OpenUserHandle(streamContext ? Options->ContextHandle : Options->DockerfileHandle);

    std::optional<UserCOMCallback> comCall;
    if (ProgressCallback != nullptr)
    {
        comCall = RegisterUserCOMCallback();
    }

    auto runtime = m_runtime.Acquire();

    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVm());

    const auto policyState = runtime.Vm().GetBuildKitPolicyState();

    // Track every Windows folder we mount into the VM during this build so a single scope_exit
    // unmounts them all on success or on any throw partway through the loop below.
    std::vector<std::string> mountedPaths;
    auto unmountAll = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
        for (const auto& path : mountedPaths)
        {
            // Best-effort but not silent: a failed unmount can leave a file-secret share mounted in the
            // guest, so log it. Never throw here.
            LOG_IF_FAILED(runtime.Vm().UnmountWindowsFolder(path.c_str()));
        }
    });
    auto mountInVm = [&](LPCWSTR windowsPath, BOOL readOnly, std::string_view guestBase = "/mnt") -> std::string {
        GUID id{};
        THROW_IF_FAILED(CoCreateGuid(&id));
        auto vmPath = std::format("{}/{}", guestBase, wsl::shared::string::GuidToString<char>(id));
        THROW_IF_FAILED(runtime.Vm().MountWindowsFolder(windowsPath, vmPath.c_str(), readOnly));
        mountedPaths.push_back(std::move(vmPath));
        return mountedPaths.back();
    };

    // Reserve up front so mountInVm's push_back can never reallocate-and-throw after a successful
    // MountWindowsFolder, which would leak a mount the scope_exit hasn't recorded yet. At most the build
    // context (1), the single-file exporter output destination (1), the --iidfile destination (1), and
    // one parent directory per file secret are mounted.
    mountedPaths.reserve(static_cast<size_t>(3) + Options->Secrets.Count);

    // Environment for the docker process. Env/in-memory secrets are delivered as variables here so their
    // values never touch disk; kept off telemetry (only buildArgs is logged).
    std::vector<std::string> buildEnv;

    if (policyState == WSLCVirtualMachine::BuildKitPolicyState::Configured)
    {
        buildEnv.emplace_back(std::string{"EXPERIMENTAL_BUILDKIT_SOURCE_POLICY="} + WSLCVirtualMachine::c_buildKitPolicyPath);
    }

    std::string mountPath;
    if (!streamContext)
    {
        mountPath = mountInVm(Options->ContextPath, TRUE);
    }

    // Progress is requested as JSON so it can be parsed into the formatted progress messages sent to the
    // client. The raw JSON is a docker implementation detail and is never forwarded.
    std::vector<std::string> buildArgs{"/usr/bin/docker", "buildx", "build", "--builder", "default", "--progress=rawjson"};
    if (WI_IsFlagSet(Options->Flags, WSLCBuildImageFlagsNoCache))
    {
        buildArgs.push_back("--no-cache");
    }
    if (WI_IsFlagSet(Options->Flags, WSLCBuildImageFlagsPull))
    {
        buildArgs.push_back("--pull");
    }
    if (Options->Target != nullptr && Options->Target[0] != '\0')
    {
        buildArgs.push_back("--target");
        buildArgs.push_back(Options->Target);
    }
    // Docker-style --output routing. Three cases, distinguished by what the client set:
    //   * OutputHandle set (dest=- stdout): the client stripped dest= and expects the exporter output
    //     streamed back. The exporter writes to the build process's stdout, which is relayed to the
    //     client handle as the build runs, so the output never touches the VM's disk.
    //   * OutputMountPath set (single-file exporter with a real destination): the client stripped dest=
    //     and passed the destination file's parent directory, mounted read-write into the VM so buildx
    //     writes the file (at OutputMountFile within the mount) in place - nothing is streamed back.
    //   * Neither set: the spec is forwarded verbatim and the build runs entirely in the VM.
    // Directory exporters (type=local, or oci/docker with tar=false) are rejected by the client while
    // parsing --output: a Linux tree cannot be written faithfully to a Windows destination.
    const bool streamOutput = Options->OutputHandle.Type != WSLCHandleTypeUnknown;
    const bool mountOutput = Options->OutputMountPath != nullptr && Options->OutputMountPath[0] != L'\0';
    // Streaming or mounting the exporter output requires a non-empty Output spec to route from, and the
    // two destinations are mutually exclusive. Reject the mismatched combinations at the boundary rather
    // than later failing to assign a dest path.
    RETURN_HR_IF(E_INVALIDARG, (streamOutput || mountOutput) && (Options->Output == nullptr || Options->Output[0] == '\0'));
    RETURN_HR_IF(E_INVALIDARG, streamOutput && mountOutput);

    if (Options->Output != nullptr && Options->Output[0] != '\0')
    {
        std::string outputSpec = Options->Output;
        if (streamOutput)
        {
            // buildx writes the exporter tarball to stdout for dest=-, which is relayed to the client
            // handle below. With no image to load, buildx prints no image ID, so stdout carries only
            // the tarball.
            outputSpec += ",dest=-";
        }
        else if (mountOutput)
        {
            // Mount the client's destination directory read-write and point the exporter at the temp file
            // to write within it, so buildx writes the single-file output straight to the Windows target.
            auto guestMountPath = mountInVm(Options->OutputMountPath, FALSE);
            std::string dest = guestMountPath;
            if (Options->OutputMountFile != nullptr && Options->OutputMountFile[0] != L'\0')
            {
                dest += '/';
                dest += wsl::shared::string::WideToMultiByte(Options->OutputMountFile);
            }
            outputSpec += std::format(",dest={}", dest);
        }
        buildArgs.push_back("--output");
        buildArgs.push_back(outputSpec);
    }

    // Docker-style --iidfile. The destination's parent directory is mounted read-write into the VM so
    // buildx writes the image ID straight to the client's --iidfile path.
    if (Options->IidFilePath != nullptr && Options->IidFilePath[0] != L'\0')
    {
        std::filesystem::path iidPath(Options->IidFilePath);
        // The client and server have different current directories, so a relative path is ambiguous.
        THROW_HR_WITH_USER_ERROR_IF(E_INVALIDARG, Localization::MessagePathNotAbsolute(Options->IidFilePath), !iidPath.is_absolute());

        auto iidParent = iidPath.parent_path();
        auto iidFileNameUtf8 = wsl::shared::string::WideToMultiByte(iidPath.filename().wstring());
        RETURN_HR_IF(E_INVALIDARG, iidParent.empty() || iidFileNameUtf8.empty());

        auto iidMountPath = mountInVm(iidParent.c_str(), FALSE);
        buildArgs.push_back("--iidfile");
        buildArgs.push_back(std::format("{}/{}", iidMountPath, iidFileNameUtf8));
    }
    for (ULONG i = 0; i < Options->Tags.Count; i++)
    {
        RETURN_HR_IF_NULL(E_INVALIDARG, Options->Tags.Values[i]);
        RETURN_HR_IF(E_INVALIDARG, strlen(Options->Tags.Values[i]) > WSLC_MAX_IMAGE_NAME_LENGTH);
        buildArgs.push_back("-t");
        buildArgs.push_back(Options->Tags.Values[i]);
    }
    for (ULONG i = 0; i < Options->BuildArgs.Count; i++)
    {
        RETURN_HR_IF_NULL(E_INVALIDARG, Options->BuildArgs.Values[i]);
        RETURN_HR_IF(E_INVALIDARG, Options->BuildArgs.Values[i][0] == '-');
        buildArgs.push_back("--build-arg");
        buildArgs.push_back(Options->BuildArgs.Values[i]);
    }
    for (ULONG i = 0; i < Options->Labels.Count; i++)
    {
        RETURN_HR_IF_NULL(E_INVALIDARG, Options->Labels.Values[i]);
        RETURN_HR_IF(E_INVALIDARG, Options->Labels.Values[i][0] == '-');
        buildArgs.push_back("--label");
        buildArgs.push_back(Options->Labels.Values[i]);
    }

    // Deliver each secret to the build without ever writing the value to disk on host or guest, keeping
    // it off argv/telemetry and re-readable across RUN steps - matching Docker's secret semantics. Two
    // kinds of secret are handled:
    //
    //   * File (src=) secrets carry the resolved host path. We mount the file's *parent directory* into
    //     the VM read-only and reference the file in place, so the bytes are never copied off their
    //     original (possibly EFS-encrypted) location. Secrets sharing a directory reuse one mount.
    //
    //   * Env/in-memory secrets carry raw bytes (there is no source file). We hand the value to BuildKit
    //     through an environment variable of the docker process (id=<id>,env=<var>); nothing is written
    //     to disk, so there is nothing to clean up.
    if (Options->Secrets.Count > 0)
    {
        // Guest tmpfs base for file-secret directory mounts: keeping them under /run means the secret
        // contents never hit the guest disk and leave nothing to clean up if the session crashes.
        constexpr std::string_view c_secretMountBase = "/run/build-secrets";

        // (id, source spec) pairs - the source spec is docker's "src=<path>" or "env=<var>" token -
        // emitted as --secret arguments once every secret is prepared.
        std::vector<std::pair<std::string, std::string>> secretArgs;
        secretArgs.reserve(Options->Secrets.Count);

        // Dedup file-secret parent-directory mounts: secrets from the same host directory share a mount.
        std::map<std::filesystem::path, std::string> fileSecretDirMounts;

        for (ULONG i = 0; i < Options->Secrets.Count; i++)
        {
            const auto& secret = Options->Secrets.Values[i];
            RETURN_HR_IF_MSG(E_INVALIDARG, secret.Id == nullptr, "Secret %u has a null id", i);
            RETURN_HR_IF_MSG(E_INVALIDARG, secret.Id[0] == '\0', "Secret %u has an empty id", i);
            RETURN_HR_IF_MSG(E_INVALIDARG, secret.Id[0] == '-', "Invalid secret id '%hs'", secret.Id);
            // Id is interpolated into docker's comma/'='-delimited --secret spec below, so reject any
            // ',' or '=' a malicious caller could use to inject extra options.
            RETURN_HR_IF_MSG(
                E_INVALIDARG,
                std::string_view(secret.Id).find_first_of(",=") != std::string_view::npos,
                "Invalid secret id '%hs'",
                secret.Id);

            if (secret.SourcePath != nullptr)
            {
                // File secret: mount the file's parent directory read-only and reference the file in
                // place - the bytes are never copied. Mounting the whole directory (not just the file) is
                // inherent to virtiofs sharing a directory tree; sibling files are exposed to this user's
                // own build VM read-only for the build's duration only.
                std::filesystem::path sourcePath(secret.SourcePath);
                // The client and server may have different current directories, so a relative path is
                // ambiguous - require an absolute path. An empty SourcePath is not absolute, so a
                // malformed file secret fails here rather than being treated as an env secret.
                THROW_HR_WITH_USER_ERROR_IF(E_INVALIDARG, Localization::MessagePathNotAbsolute(secret.SourcePath), !sourcePath.is_absolute());
                auto parent = sourcePath.parent_path();
                auto fileNameUtf8 = sourcePath.filename().string();
                RETURN_HR_IF(E_INVALIDARG, parent.empty() || fileNameUtf8.empty());
                // The filename is interpolated into the CSV --secret spec; a ',' or '"' would corrupt it.
                RETURN_HR_IF(E_INVALIDARG, fileNameUtf8.find_first_of(",\"") != std::string::npos);

                auto it = fileSecretDirMounts.find(parent);
                if (it == fileSecretDirMounts.end())
                {
                    it = fileSecretDirMounts.emplace(parent, mountInVm(parent.c_str(), TRUE, c_secretMountBase)).first;
                }
                secretArgs.emplace_back(secret.Id, std::format("src={}/{}", it->second, fileNameUtf8));
            }
            else
            {
                // Env/in-memory secret: hand the value to BuildKit through an environment variable of the
                // docker process. BuildKit reads it (id=<id>,env=<var>) and streams it to the daemon, so
                // the value never touches disk on host or guest and needs no cleanup.
                RETURN_HR_IF(E_INVALIDARG, secret.ValueSize != 0 && secret.Value == nullptr);
                std::string_view value;
                if (secret.ValueSize != 0)
                {
                    value = std::string_view(reinterpret_cast<const char*>(secret.Value), secret.ValueSize);
                }
                // An environment variable value cannot contain a NUL; reject rather than silently
                // truncate the secret.
                RETURN_HR_IF(E_INVALIDARG, value.find('\0') != std::string_view::npos);

                auto varName = std::format("WSLC_SECRET_{}", std::to_string(i));

                buildEnv.push_back(std::format("{}={}", varName, value));
                secretArgs.emplace_back(secret.Id, std::format("env={}", varName));
            }
        }

        for (const auto& [id, source] : secretArgs)
        {
            buildArgs.push_back("--secret");
            buildArgs.push_back(std::format("id={},{}", id, source));
        }
    }

    if (streamContext)
    {
        if (Options->DockerfilePath != nullptr)
        {
            buildArgs.push_back(std::format("--file={}", Options->DockerfilePath));
        }

        buildArgs.push_back("-");
    }
    else
    {
        buildArgs.push_back("-f");
        buildArgs.push_back("-");
        buildArgs.push_back(mountPath);
    }

    WSL_LOG("BuildImageStart", TraceLoggingValue(wsl::shared::string::Join(buildArgs, ' ').c_str(), "Command"));

    ServiceProcessLauncher buildLauncher(buildArgs[0], buildArgs, buildEnv, WSLCProcessFlagsStdin);
    auto buildProcess = buildLauncher.Launch(runtime.Vm());

    // Opened before the IO context so it outlives the relay registered on it below.
    std::optional<UserHandle> userHandle;
    if (streamOutput)
    {
        userHandle.emplace(OpenUserHandle(Options->OutputHandle));
    }

    auto io = CreateIOContext();

    io.AddHandle(
        std::make_unique<io::RelayHandle<io::ReadHandle>>(stdinHandle.Get(), common::io::HandleWrapper{buildProcess.GetStdHandle(WSLCFDStdin)}),
        MultiHandleWait::NeedNotComplete,
        [&buildProcess]() {
            // If we receive an error relaying stdin, it could be because the process exited.
            // Wait up to one second for the process to exit so errors in this relay don't override the actual build result.
            if (!buildProcess.GetExitEvent().wait(1000))
            {
                // Otherwise, throw the error and cancel the build.
                throw;
            }
        });

    bool verbose = WI_IsFlagSet(Options->Flags, WSLCBuildImageFlagsVerbose);
    std::string allOutput;
    std::string pendingJson;
    std::set<std::string> reportedSteps;
    std::set<std::string> reportedCached;
    std::set<std::string> reportedErrors;
    std::map<std::string, std::string> digestToStageName;
    bool needsNewline = false; // true when the last log chunk didn't end with \n
    std::string lastLogVertex; // digest of the vertex that produced the last log output

    // Extract the named build stage from a BuildKit vertex name. Vertices within the same named stage
    // (e.g. "[builder 1/3]" and "[builder 2/3]") share a key. Returns empty for unnamed stages.
    auto getStageName = [](const std::string& name) -> std::string {
        if (name.size() < 2 || name[0] != '[')
        {
            return {};
        }

        auto close = name.find(']');
        if (close == std::string::npos)
        {
            return {};
        }

        // Pattern: "[name N/M]" or "[N/M]". The stage name is the part before "N/M".
        std::string content = name.substr(1, close - 1);
        auto slash = content.find('/');
        if (slash != std::string::npos)
        {
            auto space = content.rfind(' ', slash);
            if (space != std::string::npos)
            {
                return content.substr(0, space);
            }
        }

        return {};
    };

    // Returns the leading step token from a BuildKit vertex name, e.g. "[2/3]" from "[2/3] RUN make".
    // Falls back to the full name when there is no bracketed prefix.
    auto getStepToken = [](const std::string& name) -> std::string {
        if (name.empty() || name[0] != '[')
        {
            return name;
        }

        auto close = name.find(']');
        if (close == std::string::npos)
        {
            return name;
        }

        return name.substr(0, close + 1);
    };

    auto logPrefix = [](const std::string& name) -> std::string {
        if (name.empty())
        {
            return "  | ";
        }
        return "  [" + name + "] ";
    };

    auto reportProgress = [&](const std::string& message, const char* id = "", ULONGLONG current = 0, ULONGLONG total = 0) {
        if (ProgressCallback != nullptr)
        {
            THROW_IF_FAILED(ProgressCallback->OnProgress(message.c_str(), id, current, total));
        }
    };

    static constexpr char c_logId[] = "log";

    auto flushLine = [&]() {
        if (needsNewline)
        {
            reportProgress("\n", c_logId);
            needsNewline = false;
        }
    };

    // Accumulate lines and use accept() to detect complete JSON objects. Check for non-JSON lines between JSON objects and add
    // them to the output in case they contain helpful information about the build.
    auto captureOutput = [&](const gsl::span<char>& content) {
        std::string line{content.begin(), content.end()};

        pendingJson.append(line);

        if (!nlohmann::json::accept(pendingJson))
        {
            if (pendingJson.empty() || pendingJson[0] != '{')
            {
                allOutput.append(pendingJson).append("\n");
                pendingJson.clear();
            }

            return;
        }

        auto json = nlohmann::json::parse(pendingJson);
        pendingJson.clear();

        docker_schema::BuildKitSolveStatus status{};
        from_json(json, status);

        // Process vertices before logs so digestToStageName is populated for log correlation.
        for (const auto& vertex : status.vertexes)
        {
            if (!verbose && vertex.name.find("[internal]") != std::string::npos)
            {
                continue;
            }

            digestToStageName.try_emplace(vertex.digest, getStageName(vertex.name));

            if (!vertex.started.empty() && reportedSteps.insert(vertex.digest).second)
            {
                flushLine();
                reportProgress(vertex.name + "\n");
            }

            if (vertex.cached && reportedCached.insert(vertex.digest).second)
            {
                auto stepToken = getStepToken(vertex.name);
                if (!stepToken.empty())
                {
                    flushLine();
                    reportProgress(stepToken + " CACHED\n");
                }
            }

            if (!vertex.error.empty() && reportedErrors.insert(vertex.digest).second)
            {
                flushLine();
                reportProgress(vertex.error + "\n");
            }
        }

        for (const auto& log : status.logs)
        {
            if (auto it = digestToStageName.find(log.vertex); it != digestToStageName.end() && !log.data.empty())
            {
                std::string decoded = wslutil::Base64Decode(log.data);
                if (!decoded.empty())
                {
                    // The first character of this chunk begins a new line (and so needs a stage prefix) unless it
                    // continues an unterminated line from the same vertex.
                    bool continuingLine = needsNewline && log.vertex == lastLogVertex;

                    if (log.vertex != lastLogVertex && decoded[0] != '\n')
                    {
                        flushLine();
                    }

                    // When continuing an unterminated line, emit the leading \n or \r directly
                    // so it terminates/overwrites cleanly without a spurious prefix.
                    if (needsNewline && (decoded[0] == '\n' || decoded[0] == '\r'))
                    {
                        reportProgress(decoded.substr(0, 1), c_logId);
                        decoded.erase(0, 1);

                        continuingLine = false;
                    }

                    if (!decoded.empty())
                    {
                        reportProgress(IndentLines(decoded, logPrefix(it->second), !continuingLine), c_logId);
                    }

                    needsNewline = !decoded.empty() && decoded.back() != '\n';
                    lastLogVertex = log.vertex;
                }
            }
        }

        for (const auto& entry : status.statuses)
        {
            auto it = digestToStageName.find(entry.vertex);
            if (it == digestToStageName.end() || entry.id.empty())
            {
                continue;
            }

            if (entry.total > 0)
            {
                auto currentBytes = static_cast<ULONGLONG>(std::max<int64_t>(entry.current, 0));
                auto totalBytes = static_cast<ULONGLONG>(std::max<int64_t>(entry.total, 0));
                auto current = FormatHumanReadableSize(currentBytes, c_progressPrecision);
                auto total = FormatHumanReadableSize(totalBytes, c_progressPrecision);
                reportProgress(std::format("{}{} {} / {}", logPrefix(it->second), entry.id, current, total), entry.id.c_str(), currentBytes, totalBytes);
            }
            else if (reportedSteps.insert(entry.id).second)
            {
                flushLine();
                reportProgress(logPrefix(it->second) + entry.id + "\n");
            }
        }
    };

    // Docker writes progress to stderr and the final image ID to stdout on success (empty on failure).
    //
    // For dest=- the exporter tarball is written to stdout, so it is relayed to the client handle as the
    // build runs. RelayHandle is an overlapped handle, so a slow client only marks the relay pending and
    // stderr keeps draining in the same IO loop.
    if (streamOutput)
    {
        io.AddHandle(std::make_unique<io::RelayHandle<io::ReadHandle>>(
            common::io::HandleWrapper{buildProcess.GetStdHandle(1)}, userHandle->Get()));
    }
    else
    {
        io.AddHandle(std::make_unique<io::ReadHandle>(
            buildProcess.GetStdHandle(1), [&](const auto& content) { allOutput.append(content.begin(), content.end()); }));
    }

    io.AddHandle(std::make_unique<io::LineBasedReadHandle>(buildProcess.GetStdHandle(2), captureOutput));

    // Handle cancellation within the IO loop (NeedNotComplete) so pipes keep draining.
    bool cancelled = false;
    wil::unique_handle killTimer;
    if (CancelEvent != nullptr)
    {
        killTimer.reset(CreateWaitableTimer(nullptr, TRUE, nullptr));
        THROW_LAST_ERROR_IF_NULL(killTimer);

        io.AddHandle(
            std::make_unique<io::EventHandle>(
                CancelEvent,
                [&]() {
                    cancelled = true;
                    LOG_IF_FAILED(buildProcess.Get().Signal(WSLCSignalSIGTERM));
                    LARGE_INTEGER dueTime{.QuadPart = -10LL * 10 * 1000 * 1000}; // 10 seconds
                    THROW_IF_WIN32_BOOL_FALSE(SetWaitableTimer(killTimer.get(), &dueTime, 0, nullptr, nullptr, FALSE));
                }),
            io::MultiHandleWait::NeedNotComplete);

        io.AddHandle(
            std::make_unique<io::EventHandle>(
                killTimer.get(), [&]() { LOG_IF_FAILED(buildProcess.Get().Signal(WSLCSignalSIGKILL)); }),
            io::MultiHandleWait::NeedNotComplete);
    }

    try
    {
        io.Run({});
    }
    catch (...)
    {
        flushLine();
        LOG_IF_FAILED(buildProcess.Get().Signal(WSLCSignalSIGTERM));
        try
        {
            buildProcess.Wait(10 * 1000);
        }
        catch (...)
        {
            if (wil::ResultFromCaughtException() == HRESULT_FROM_WIN32(ERROR_TIMEOUT))
            {
                LOG_IF_FAILED(buildProcess.Get().Signal(WSLCSignalSIGKILL));
                try
                {
                    buildProcess.Wait(10 * 1000);
                }
                catch (...)
                {
                    LOG_CAUGHT_EXCEPTION_MSG("Build process did not exit after SIGKILL");
                }
            }
        }
        throw;
    }

    flushLine();

    THROW_HR_IF_MSG(E_ABORT, cancelled, "Cancellation handle was signaled");

    int exitCode = buildProcess.Wait();
    WSL_LOG("BuildImageComplete", TraceLoggingValue(exitCode, "ExitCode"));
    // Strip \r from the error output. The captured docker output sometimes contains
    // \r\n line endings (e.g., in the Dockerfile context BuildKit prints on failure).
    // When the CRT writes stderr in text mode it translates each \n to \r\n, turning
    // \r\n into \r\r\n. cmd.exe's 2> writes that as-is (one line break), but
    // PowerShell's 2> treats it as two line breaks and double-spaces the output.
    // Stripping \r normalizes to plain \n which becomes \r\n once via text-mode
    // translation.
    std::erase(allOutput, '\r');
    THROW_HR_WITH_USER_ERROR_IF(E_FAIL, allOutput, exitCode != 0);

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::LoadImage(const WSLCHandle ImageHandle, ULONGLONG ContentSize, IWarningCallback* WarningCallback, IImageLoadCallback* LoadCallback)
try
{
    WSLCExecutionContext context(this, WarningCallback);

    auto lock = AcquireLease();

    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());

    auto requestContext = m_runtime.Docker().LoadImage(ContentSize);

    std::ignore = ImportImageImpl(*requestContext, ImageHandle, LoadCallback);

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::ImportImage(const WSLCHandle ImageHandle, LPCSTR ImageName, ULONGLONG ContentSize, IWarningCallback* WarningCallback, LPSTR* ImageId)
try
{
    WSLCExecutionContext context(this, WarningCallback);

    RETURN_HR_IF_NULL(E_POINTER, ImageId);
    *ImageId = nullptr;

    std::string repo;
    std::string tag;

    if (ImageName != nullptr)
    {
        RETURN_HR_IF(E_INVALIDARG, strlen(ImageName) > WSLC_MAX_IMAGE_NAME_LENGTH);

        auto reference = wslutil::ImageReference::Parse(ImageName);
        repo = reference.Repository.Name;
        tag = reference.TagOrDigest().value_or("latest");
    }

    auto lock = AcquireLease();

    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());

    auto requestContext = m_runtime.Docker().ImportImage(repo, tag, ContentSize);

    auto imageId = ImportImageImpl(*requestContext, ImageHandle);
    THROW_HR_IF_MSG(E_UNEXPECTED, !imageId.has_value(), "Docker import succeeded but did not return an image ID");

    if (ImageName != nullptr && strlen(ImageName) > 0)
    {
        OnImageCreated(ImageName);
    }
    else
    {
        OnImageCreated(imageId->c_str());
    }

    *ImageId = wil::make_unique_ansistring<wil::unique_cotaskmem_ansistring>(imageId->c_str()).release();

    return S_OK;
}
CATCH_RETURN();

std::optional<std::string> WSLCSession::ImportImageImpl(DockerHTTPClient::HTTPRequestContext& Request, const WSLCHandle ImageHandle, IImageLoadCallback* LoadCallback)
{
    auto userHandle = OpenUserHandle(ImageHandle);

    std::optional<UserCOMCallback> comCall;
    if (LoadCallback != nullptr)
    {
        comCall = RegisterUserCOMCallback();
    }

    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());

    auto io = CreateIOContext();

    std::optional<std::string> pendingErrorJson;
    std::optional<std::string> imageId;
    auto onHttpResponse = [&](const boost::beast::http::message<false, boost::beast::http::buffer_body>& response) {
        WSL_LOG("ImageImportHttpResponse", TraceLoggingValue(static_cast<int>(response.result()), "StatusCode"));

        if (response.result_int() != 200)
        {
            auto it = response.find(boost::beast::http::field::content_type);

            THROW_HR_IF_MSG(
                E_UNEXPECTED,
                it == response.end() || !it->value().starts_with("application/json"),
                "Received HTTP %i but Content-Type is not json",
                response.result_int());

            pendingErrorJson.emplace();
        }
    };

    std::optional<std::string> errorMessage;
    auto onProgress = [&](const gsl::span<char>& buffer) {
        if (pendingErrorJson.has_value())
        {
            // If we received a non-200 status code, then the response body is an error message. Accumulate to the error message.
            pendingErrorJson->append(buffer.data(), buffer.size());
            return;
        }

        auto parsed = shared::FromJson<docker_schema::ImageLoadResult>(buffer.begin(), buffer.end());

        if (parsed.errorDetail.has_value())
        {
            if (errorMessage.has_value())
            {
                LOG_HR_MSG(
                    E_UNEXPECTED,
                    "Overriding previous error message '%hs' with new message '%hs'",
                    errorMessage->c_str(),
                    parsed.errorDetail->message.c_str());
                EMIT_USER_WARNING(wsl::shared::string::MultiByteToWide(*errorMessage));
            }

            errorMessage = FormatDockerEngineError(parsed.errorDetail->message);
        }
        else if (parsed.stream.has_value())
        {
            WSL_LOG("ImageImportProgress", TraceLoggingValue(parsed.stream->c_str(), "Content"));

            {
                static constexpr std::string_view c_loadedImagePrefix = "Loaded image: ";
                static constexpr std::string_view c_loadedImageIdPrefix = "Loaded image ID: ";

                for (const auto& entry : shared::string::Split(*parsed.stream, '\n'))
                {
                    std::string name;
                    EnumReferenceFormat format = EnumReferenceFormatNone;
                    if (entry.starts_with(c_loadedImagePrefix))
                    {
                        name = entry.substr(c_loadedImagePrefix.size());
                        format = EnumReferenceFormatTag;
                    }
                    else if (entry.starts_with(c_loadedImageIdPrefix))
                    {
                        name = entry.substr(c_loadedImageIdPrefix.size());
                        format = EnumReferenceFormatDigest;
                    }

                    if (!name.empty())
                    {
                        OnImageCreated(name);

                        if (LoadCallback != nullptr)
                        {
                            THROW_IF_FAILED(LoadCallback->OnImageLoaded(name.c_str(), format));
                        }
                    }
                }
            }
        }
        else if (parsed.status.has_value())
        {
            WSL_LOG("ImageImportProgress", TraceLoggingValue(parsed.status->c_str(), "Status"));
            if (parsed.status->starts_with("sha256:"))
            {
                THROW_HR_IF_MSG(E_UNEXPECTED, imageId.has_value(), "Received duplicate image ID in import status");
                imageId = *parsed.status;
            }
        }
        else
        {
            LOG_HR_MSG(E_UNEXPECTED, "Failed to parse import progress: %.*hs", static_cast<int>(buffer.size()), buffer.data());
            EMIT_USER_WARNING(Localization::MessageWslcImportProgressParseFailed());
        }
    };

    // Shutdown the Docker stream's write side when the user pipe is closed.
    // This is required for Docker to know when the request body is complete.
    auto onInputComplete = [socket = Request.stream.native_handle()]() {
        LOG_LAST_ERROR_IF(shutdown(socket, SD_SEND) == SOCKET_ERROR);
    };

    io.AddHandle(
        std::make_unique<io::RelayHandle<io::ReadHandle>>(
            common::io::HandleWrapper{userHandle.Get(), std::move(onInputComplete)}, common::io::HandleWrapper{Request.stream.native_handle()}),
        MultiHandleWait::NeedNotComplete);

    io.AddHandle(std::make_unique<DockerHTTPClient::DockerHttpResponseHandle>(Request, std::move(onHttpResponse), std::move(onProgress)));

    io.Run({});

    // Look for an error message returned as an HTTP response (non HTTP 200)
    if (pendingErrorJson.has_value())
    {
        auto error = wsl::shared::FromJson<docker_schema::ErrorResponse>(pendingErrorJson->c_str());

        THROW_HR_WITH_USER_ERROR(E_FAIL, FormatDockerEngineError(error.message));
    }

    // Otherwise look for an error message returned via the progress stream (HTTP 200 followed by a stream error).
    THROW_HR_WITH_USER_ERROR_IF(E_FAIL, errorMessage.value(), errorMessage.has_value());

    return imageId;
}

HRESULT WSLCSession::SaveImage(WSLCHandle OutHandle, LPCSTR ImageNameOrID, IProgressCallback* ProgressCallback, HANDLE CancelEvent)
try
{
    UNREFERENCED_PARAMETER(ProgressCallback);

    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, ImageNameOrID);
    RETURN_HR_IF(E_INVALIDARG, strlen(ImageNameOrID) > WSLC_MAX_IMAGE_NAME_LENGTH);
    auto lock = AcquireLease();

    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());

    auto retVal = m_runtime.Docker().SaveImage(ImageNameOrID);
    SaveImageImpl(retVal, OutHandle, CancelEvent);
    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::SaveImages(WSLCHandle OutHandle, const WSLCStringArray* ImageNames, IProgressCallback* ProgressCallback, HANDLE CancelEvent)
try
{
    UNREFERENCED_PARAMETER(ProgressCallback);

    COMServiceExecutionContext context;

    RETURN_HR_IF_NULL(E_POINTER, ImageNames);
    RETURN_HR_IF(E_INVALIDARG, ImageNames->Count == 0);
    RETURN_HR_IF(E_INVALIDARG, ImageNames->Count > WSLC_MAX_SAVE_IMAGES_COUNT);
    RETURN_HR_IF_NULL(E_INVALIDARG, ImageNames->Values);

    std::vector<std::string> names;
    names.reserve(ImageNames->Count);
    for (ULONG i = 0; i < ImageNames->Count; i += 1)
    {
        RETURN_HR_IF_NULL(E_INVALIDARG, ImageNames->Values[i]);
        const size_t length = strlen(ImageNames->Values[i]);
        RETURN_HR_IF(E_INVALIDARG, length == 0);
        RETURN_HR_IF(E_INVALIDARG, length > WSLC_MAX_IMAGE_NAME_LENGTH);
        names.emplace_back(ImageNames->Values[i]);
    }

    auto lock = AcquireLease();

    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());

    auto retVal = m_runtime.Docker().SaveImages(names);
    SaveImageImpl(retVal, OutHandle, CancelEvent);
    return S_OK;
}
CATCH_RETURN();

void WSLCSession::SaveImageImpl(std::pair<uint32_t, wil::unique_socket>& SocketCodePair, WSLCHandle OutputHandle, HANDLE CancelEvent)
{
    auto userHandle = OpenUserHandle(OutputHandle);

    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());

    auto io = CreateIOContext(CancelEvent);

    std::string errorJson;

    if (SocketCodePair.first != 200)
    {
        auto accumulateError = [&](const gsl::span<char>& buffer) {
            // If the save failed, accumulate the error message.
            errorJson.append(buffer.data(), buffer.size());
        };

        io.AddHandle(std::make_unique<io::ReadHandle>(common::io::HandleWrapper{std::move(SocketCodePair.second)}, std::move(accumulateError)));
    }
    else
    {
        io.AddHandle(std::make_unique<io::RelayHandle<io::HTTPChunkBasedReadHandle>>(
            common::io::HandleWrapper{std::move(SocketCodePair.second)}, userHandle.Get()));
    }

    io.Run({});

    if (SocketCodePair.first != 200)
    {
        // Save failed, parse the error message.
        auto error = wsl::shared::FromJson<docker_schema::ErrorResponse>(errorJson.c_str());
        const auto errorMessage = FormatDockerEngineError(error.message);
        THROW_HR_WITH_USER_ERROR_IF(WSLC_E_IMAGE_NOT_FOUND, errorMessage, SocketCodePair.first == 404);
        THROW_HR_WITH_USER_ERROR(E_FAIL, errorMessage);
    }
}

HRESULT WSLCSession::ListImages(const WSLCListImagesOptions* Options, WSLCImageInformation** Images, ULONG* Count)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, Images);
    RETURN_HR_IF_NULL(E_POINTER, Count);

    *Count = 0;
    *Images = nullptr;

    bool all = false;
    bool digests = false;
    bool containerCounts = false;
    std::map<std::string, std::vector<std::string>> filters;

    if (Options != nullptr)
    {
        THROW_HR_IF_MSG(
            E_INVALIDARG,
            WI_IsAnyFlagSet(static_cast<WSLCListImagesFlags>(Options->Flags), ~WSLCListImagesFlagsValid),
            "Invalid flags: 0x%lx",
            Options->Flags);

        all = WI_IsFlagSet(Options->Flags, WSLCListImagesFlagsAll);
        digests = WI_IsFlagSet(Options->Flags, WSLCListImagesFlagsDigests);
        containerCounts = WI_IsFlagSet(Options->Flags, WSLCListImagesFlagsContainerCounts);

        filters = wsl::windows::common::wslutil::ParseKeyMultiValuePairs(Options->Filters, Options->FiltersCount);
    }

    auto lock = AcquireLease();

    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());

    // The container count is gathered under the container lock alongside the image list so that no
    // container can be created or removed in between, which would report counts for a set of images
    // that no longer matches the listing.
    std::unique_lock<std::mutex> containersLock;
    if (containerCounts)
    {
        containersLock = std::unique_lock{m_containersLock};
    }

    std::vector<docker_schema::Image> images;
    try
    {
        images = m_runtime.Docker().ListImages(all, digests, filters);
    }
    CATCH_AND_THROW_DOCKER_USER_ERROR("Failed to list images");

    // Stopped containers are included, matching docker.
    std::map<std::string, LONGLONG> containersByImage;
    if (containerCounts)
    {
        try
        {
            for (const auto& container : m_runtime.Docker().ListContainers(true))
            {
                containersByImage[container.ImageID]++;
            }
        }
        CATCH_AND_THROW_DOCKER_USER_ERROR("Failed to list containers");
    }

    const auto containersForImage = [&](const std::string& id) {
        if (!containerCounts)
        {
            return -1LL;
        }

        const auto it = containersByImage.find(id);
        return it == containersByImage.end() ? 0LL : it->second;
    };

    // Rows are grouped by repository: an image is reported once per
    // repository it belongs to, tagged repositories emit one row per tag, and when digests are
    // requested each of those rows is repeated once per digest of that repository. A repository that
    // is only referenced by digest is reported with no tag, and an image with neither tags nor
    // digests is reported with neither.
    struct ImageRow
    {
        const docker_schema::Image* Source;
        std::string Image;
        std::string Digest;
    };

    std::vector<ImageRow> rows;
    for (const auto& e : images)
    {
        // RepoDigests format: "repo@sha256:digest". A bare "sha256:digest" has no repository to group by and is skipped.
        std::map<std::string, std::vector<std::string>> digestsByRepo;
        for (const auto& repoDigest : e.RepoDigests)
        {
            const auto reference = wslutil::ImageReference::TryParse(repoDigest);
            if (!reference.has_value() || !reference->Digest.has_value())
            {
                continue;
            }

            digestsByRepo[reference->Repository.Name].push_back(repoDigest);
        }

        const auto rowsBefore = rows.size();

        std::set<std::string> taggedRepos;
        for (const auto& tag : e.RepoTags)
        {
            // Extract repo name from tag (format: "repo:tag") and look up its digests.
            const auto reference = wslutil::ImageReference::TryParse(tag);
            if (!reference.has_value())
            {
                continue;
            }

            auto repoName = reference->Repository.Name;
            const auto it = digestsByRepo.find(repoName);
            taggedRepos.emplace(std::move(repoName));

            // The digest is only reported when it was requested.
            if (it == digestsByRepo.end() || !digests)
            {
                rows.push_back({&e, tag, std::string{}});
            }
            else
            {
                for (const auto& repoDigest : it->second)
                {
                    rows.push_back({&e, tag, repoDigest});
                }
            }
        }

        // Repositories that only have digests are reported after the tagged ones. The image name is
        // the bare repository, which leaves the reference without a tag.
        for (const auto& [repoName, repoDigests] : digestsByRepo)
        {
            if (taggedRepos.contains(repoName))
            {
                continue;
            }

            if (!digests)
            {
                rows.push_back({&e, repoName, std::string{}});
            }
            else
            {
                for (const auto& repoDigest : repoDigests)
                {
                    rows.push_back({&e, repoName, repoDigest});
                }
            }
        }

        // An image with no reportable repository is listed as unnamed.
        if (rows.size() == rowsBefore)
        {
            rows.push_back({&e, "<none>:<none>", std::string{}});
        }
    }

    auto output = wil::make_unique_cotaskmem<WSLCImageInformation[]>(rows.size());

    auto* entry = output.get();
    for (const auto& row : rows)
    {
        THROW_HR_IF(E_UNEXPECTED, strcpy_s(entry->Image, row.Image.c_str()) != 0);
        THROW_HR_IF(E_UNEXPECTED, strcpy_s(entry->Hash, row.Source->Id.c_str()) != 0);
        THROW_HR_IF(E_UNEXPECTED, strcpy_s(entry->Digest, row.Digest.c_str()) != 0);
        THROW_HR_IF(E_UNEXPECTED, strcpy_s(entry->ParentId, row.Source->ParentId.c_str()) != 0);
        entry->Size = row.Source->Size;
        entry->Created = row.Source->Created;
        entry->Containers = containersForImage(row.Source->Id);
        ++entry;
    }

    *Count = static_cast<ULONG>(rows.size());
    *Images = output.release();
    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::DeleteImage(const WSLCDeleteImageOptions* Options, WSLCDeletedImageInformation** DeletedImages, ULONG* Count)
try
{
    WSLCExecutionContext context(this);
    return DeleteImageImpl(Options, DeletedImages, Count);
}
CATCH_RETURN();

HRESULT WSLCSession::DeleteImageImpl(const WSLCDeleteImageOptions* Options, WSLCDeletedImageInformation** DeletedImages, ULONG* Count)
try
{
    RETURN_HR_IF_NULL(E_POINTER, Options);
    RETURN_HR_IF_NULL(E_POINTER, Options->Image);
    RETURN_HR_IF(E_INVALIDARG, strlen(Options->Image) > WSLC_MAX_IMAGE_NAME_LENGTH);
    THROW_HR_IF_MSG(
        E_INVALIDARG,
        WI_IsAnyFlagSet(static_cast<WSLCDeleteImageFlags>(Options->Flags), ~WSLCDeleteImageFlagsValid),
        "Invalid flags: 0x%x",
        Options->Flags);
    RETURN_HR_IF_NULL(E_POINTER, DeletedImages);
    RETURN_HR_IF_NULL(E_POINTER, Count);

    *DeletedImages = nullptr;
    *Count = 0;

    auto lock = AcquireLease();

    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());

    std::vector<docker_schema::DeletedImage> deletedImages;
    try
    {
        deletedImages = m_runtime.Docker().DeleteImage(
            Options->Image, WI_IsFlagSet(Options->Flags, WSLCDeleteImageFlagsForce), WI_IsFlagSet(Options->Flags, WSLCDeleteImageFlagsNoPrune));
    }
    catch (const DockerHTTPException& e)
    {
        std::string errorMessage;
        if ((e.StatusCode() >= 400 && e.StatusCode() < 500))
        {
            errorMessage = FormatDockerEngineError(e.DockerMessage<docker_schema::ErrorResponse>().message);
        }

        THROW_HR_WITH_USER_ERROR_IF(WSLC_E_IMAGE_NOT_FOUND, errorMessage, e.StatusCode() == 404);
        THROW_HR_WITH_USER_ERROR_IF(HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION), errorMessage, e.StatusCode() == 409);
        THROW_HR_WITH_USER_ERROR(E_FAIL, errorMessage);
    }

    THROW_HR_IF_MSG(E_FAIL, deletedImages.empty(), "Failed to delete image: %hs", Options->Image);

    auto output = wil::make_unique_cotaskmem<WSLCDeletedImageInformation[]>(deletedImages.size());

    size_t index = 0;
    for (const auto& image : deletedImages)
    {
        THROW_HR_IF(E_UNEXPECTED, (image.Deleted.empty() && image.Untagged.empty()) || (!image.Deleted.empty() && !image.Untagged.empty()));

        if (!image.Deleted.empty())
        {
            THROW_HR_IF(E_UNEXPECTED, strcpy_s(output[index].Image, image.Deleted.c_str()) != 0);
            output[index].Type = WSLCDeletedImageTypeDeleted;
        }
        else
        {
            THROW_HR_IF(E_UNEXPECTED, strcpy_s(output[index].Image, image.Untagged.c_str()) != 0);
            output[index].Type = WSLCDeletedImageTypeUntagged;
        }

        index++;
    }

    *Count = static_cast<ULONG>(deletedImages.size());
    *DeletedImages = output.release();

    // Notify plugin manager of all deleted image IDs.
    for (const auto& image : deletedImages)
    {
        if (!image.Deleted.empty())
        {
            OnImageDeleted(image.Deleted);
        }
    }

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::TagImage(const WSLCTagImageOptions* Options)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, Options);
    RETURN_HR_IF_NULL(E_POINTER, Options->Image);
    RETURN_HR_IF(E_INVALIDARG, strlen(Options->Image) > WSLC_MAX_IMAGE_NAME_LENGTH);
    RETURN_HR_IF_NULL(E_POINTER, Options->Repo);
    RETURN_HR_IF_NULL(E_POINTER, Options->Tag);
    RETURN_HR_IF(E_INVALIDARG, strlen(Options->Repo) + strlen(Options->Tag) + 1 > WSLC_MAX_IMAGE_NAME_LENGTH);

    auto lock = AcquireLease();

    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());

    try
    {
        m_runtime.Docker().TagImage(Options->Image, Options->Repo, Options->Tag);
    }
    catch (const DockerHTTPException& e)
    {
        std::string errorMessage;
        if ((e.StatusCode() >= 400 && e.StatusCode() < 500))
        {
            errorMessage = FormatDockerEngineError(e.DockerMessage<docker_schema::ErrorResponse>().message);
        }

        THROW_HR_WITH_USER_ERROR_IF(HRESULT_FROM_WIN32(ERROR_BAD_ARGUMENTS), errorMessage, e.StatusCode() == 400);
        THROW_HR_WITH_USER_ERROR_IF(WSLC_E_IMAGE_NOT_FOUND, errorMessage, e.StatusCode() == 404);
        THROW_HR_WITH_USER_ERROR_IF(HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION), errorMessage, e.StatusCode() == 409);
        THROW_HR_WITH_USER_ERROR(E_FAIL, errorMessage);
    }

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::PushImage(LPCSTR Image, LPCSTR RegistryAuthenticationInformation, BOOL AllTags, IProgressCallback* ProgressCallback, IWarningCallback* WarningCallback)
try
{
    WSLCExecutionContext context(this, WarningCallback);

    RETURN_HR_IF_NULL(E_POINTER, Image);
    RETURN_HR_IF_NULL(E_POINTER, RegistryAuthenticationInformation);

    const auto reference = wslutil::ImageReference::Parse(Image);
    const auto& repo = reference.Repository;
    auto tagOrDigest = reference.TagOrDigest();

    THROW_HR_WITH_USER_ERROR_IF(E_INVALIDARG, Localization::WSLCCLI_AllTagsWithTagError(), AllTags && tagOrDigest.has_value());

    if (!AllTags && !tagOrDigest.has_value())
    {
        tagOrDigest = "latest";
    }

    EnforceRegistryAllowlist(repo);

    auto lock = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());

    auto requestContext = m_runtime.Docker().PushImage(repo.Name, tagOrDigest, RegistryAuthenticationInformation);
    StreamImageOperation(*requestContext, Image, "Push", ProgressCallback);

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::InspectImage(_In_ LPCSTR ImageNameOrId, _Out_ LPSTR* Output)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, ImageNameOrId);
    RETURN_HR_IF(E_INVALIDARG, strlen(ImageNameOrId) > WSLC_MAX_IMAGE_NAME_LENGTH);
    RETURN_HR_IF_NULL(E_POINTER, Output);

    *Output = nullptr;

    auto lock = AcquireLease();
    RETURN_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());

    *Output = wil::make_unique_ansistring<wil::unique_cotaskmem_ansistring>(InspectImageLockHeld(ImageNameOrId).c_str()).release();

    return S_OK;
}
CATCH_RETURN();

std::string WSLCSession::InspectImageLockHeld(const std::string& NameOrId)
{
    docker_schema::InspectImage dockerInspect;
    try
    {
        dockerInspect = m_runtime.Docker().InspectImage(NameOrId);
    }
    catch (const DockerHTTPException& e)
    {
        std::string errorMessage = "Failed to inspect image";
        if (e.HasErrorMessage())
        {
            errorMessage = FormatDockerEngineError(e.DockerMessage<docker_schema::ErrorResponse>().message);
        }

        THROW_HR_WITH_USER_ERROR_IF(WSLC_E_IMAGE_NOT_FOUND, errorMessage, e.StatusCode() == 404);
        THROW_HR_WITH_USER_ERROR_IF(HRESULT_FROM_WIN32(ERROR_BAD_ARGUMENTS), errorMessage, e.StatusCode() == 400);
        THROW_HR_WITH_USER_ERROR(E_FAIL, errorMessage);
    }

    // Convert to WSLC schema
    auto wslcInspect = ConvertInspectImage(dockerInspect);

    // Serialize to JSON
    return wsl::shared::ToJson(wslcInspect);
}

HRESULT WSLCSession::Authenticate(_In_ LPCSTR ServerAddress, _In_ LPCSTR Username, _In_ LPCSTR Password, _Out_ LPSTR* IdentityToken)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, ServerAddress);
    RETURN_HR_IF_NULL(E_POINTER, Username);
    RETURN_HR_IF_NULL(E_POINTER, Password);
    RETURN_HR_IF_NULL(E_POINTER, IdentityToken);

    *IdentityToken = nullptr;

    auto lock = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());

    wil::unique_cotaskmem_ansistring token;

    try
    {
        auto response = m_runtime.Docker().Authenticate(ServerAddress, Username, Password);
        token = wil::make_unique_ansistring<wil::unique_cotaskmem_ansistring>(response.c_str());
    }
    CATCH_AND_THROW_DOCKER_USER_ERROR("Failed to authenticate with registry: %hs", ServerAddress);

    *IdentityToken = token.release();
    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::PruneImages(
    const WSLCFilter* Filters, ULONG FiltersCount, WSLCDeletedImageInformation** DeletedImages, ULONG* DeletedImagesCount, ULONGLONG* SpaceReclaimed)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, DeletedImages);
    RETURN_HR_IF_NULL(E_POINTER, DeletedImagesCount);
    RETURN_HR_IF_NULL(E_POINTER, SpaceReclaimed);
    *DeletedImages = nullptr;
    *DeletedImagesCount = 0;
    *SpaceReclaimed = 0;

    auto filters = wsl::windows::common::wslutil::ParseKeyMultiValuePairs(Filters, FiltersCount);

    auto lock = AcquireLease();
    RETURN_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());

    docker_schema::PruneImageResult pruneResult;
    try
    {
        pruneResult = m_runtime.Docker().PruneImages(filters);
    }
    CATCH_AND_THROW_DOCKER_USER_ERROR("Failed to prune images");

    *SpaceReclaimed = pruneResult.SpaceReclaimed;

    if (pruneResult.ImagesDeleted.has_value() && !pruneResult.ImagesDeleted->empty())
    {
        auto output = wil::make_unique_cotaskmem<WSLCDeletedImageInformation[]>(pruneResult.ImagesDeleted->size());
        size_t index = 0;
        for (const auto& image : pruneResult.ImagesDeleted.value())
        {
            THROW_HR_IF(
                E_UNEXPECTED, (image.Deleted.empty() && image.Untagged.empty()) || (!image.Deleted.empty() && !image.Untagged.empty()));

            if (!image.Deleted.empty())
            {
                THROW_HR_IF(E_UNEXPECTED, strcpy_s(output[index].Image, image.Deleted.c_str()) != 0);
                output[index].Type = WSLCDeletedImageTypeDeleted;
            }
            else
            {
                THROW_HR_IF(E_UNEXPECTED, strcpy_s(output[index].Image, image.Untagged.c_str()) != 0);
                output[index].Type = WSLCDeletedImageTypeUntagged;
            }

            index++;
        }

        *DeletedImages = output.release();
        *DeletedImagesCount = static_cast<ULONG>(pruneResult.ImagesDeleted->size());
    }

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::CreateContainer(const WSLCContainerOptions* containerOptions, IWarningCallback* WarningCallback, IWSLCContainer** Container)
try
{
    WSLCExecutionContext context(this, WarningCallback);
    THROW_HR_IF_NULL(E_POINTER, containerOptions);
    THROW_HR_IF_NULL(E_POINTER, Container);
    *Container = nullptr;
    THROW_HR_IF_NULL(E_POINTER, containerOptions->Image);
    THROW_HR_IF_MSG(
        E_INVALIDARG,
        WI_IsAnyFlagSet(containerOptions->Flags, ~WSLCContainerFlagsValid),
        "Invalid container flags: 0x%x",
        containerOptions->Flags);
    THROW_HR_IF_MSG(
        E_INVALIDARG,
        WI_IsAnyFlagSet(containerOptions->InitProcessOptions.Flags, ~WSLCProcessFlagsValid),
        "Invalid process flags: 0x%x",
        containerOptions->InitProcessOptions.Flags);

    THROW_HR_WITH_USER_ERROR_IF(
        WSLC_E_CAPABILITY_ADDITIONS_DISABLED,
        Localization::MessageWslcCapabilityAdditionsDisabled(),
        containerOptions->CapAdd.Count > 0 &&
            !wsl::windows::policies::IsFeatureAllowed(
                wsl::windows::policies::OpenPoliciesKey().get(), wsl::windows::policies::c_allowWSLContainerPrivileged));

    auto lock = AcquireLease();

    auto result = wil::ResultFromException([&]() { THROW_IF_FAILED(CreateContainerImpl(containerOptions).CopyTo(Container)); });

    // This telemetry event is used to keep track of the container creation failure rate and surface unexpected errors.
    WSL_LOG(
        "WSLCCreateContainer",
        TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage),
        TraceLoggingKeyword(MICROSOFT_KEYWORD_CRITICAL_DATA),
        TraceLoggingValue(result, "Result"),
        TraceLoggingValue(WSL_PACKAGE_VERSION, "wslVersion"),
        TraceLoggingValue(containerOptions->Image, "Image"),
        TraceLoggingValue(m_displayName.c_str(), "SessionName"),
        TraceLoggingValue(m_creatorProcessName.c_str(), "CreatorProcess"));

    return result;
}
CATCH_RETURN();

HRESULT WSLCSession::ExecuteComposeOperation(
    const WSLCComposeOperationRequest* request, IComposeProgressCallback* progressCallback, HANDLE cancelEvent, WSLCComposeOperationResult* result)
try
{
    WSLCExecutionContext context(this);
    RETURN_HR_IF_NULL(E_POINTER, result);
    *result = {};
    RETURN_HR_IF_NULL(E_POINTER, request);

    // Shutdown drains the invocation even while it has no VM lease or outgoing callback RPC.
    auto callRegistration = RegisterUserCOMCallback();
    WSLCComposeOperation operation(*this, *request, progressCallback, cancelEvent);
    operation.Execute(*result, context);
    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::ListComposeProjects(WSLCListComposeProjectsFlags flags, WSLCComposeProjectSummary** projects, ULONG* count)
try
{
    WSLCExecutionContext context(this);
    RETURN_HR_IF_NULL(E_POINTER, projects);
    RETURN_HR_IF_NULL(E_POINTER, count);

    *projects = nullptr;
    *count = 0;
    RETURN_HR_IF_MSG(E_INVALIDARG, WI_IsAnyFlagSet(flags, ~WSLCListComposeProjectsFlagsValid), "Invalid flags: 0x%x", flags);

    auto lease = AcquireLease();

    const std::map<std::string, std::vector<std::string>> filters{
        {"label",
         {
             compose::label::c_project,
         }},
    };

    const auto containers = ListDockerContainers(true, -1, filters);

    std::map<std::string, WSLCComposeProjectSummary> projectSummaries;
    std::set<std::string> activeProjects;
    for (const auto& container : containers)
    {
        const auto project = ComposeResourceIdentity::ProjectName(container.Labels);
        if (!project)
        {
            continue;
        }

        const auto& projectKey = *project;
        auto [entry, inserted] = projectSummaries.try_emplace(projectKey);
        if (inserted)
        {
            THROW_HR_IF(E_UNEXPECTED, strcpy_s(entry->second.ProjectKey, projectKey.c_str()) != 0);
        }

        switch (container.State)
        {
        case docker_schema::ContainerState::Created:
            ++entry->second.CreatedContainersCount;
            break;
        case docker_schema::ContainerState::Running:
            ++entry->second.RunningContainersCount;
            activeProjects.insert(projectKey);
            break;
        case docker_schema::ContainerState::Exited:
            ++entry->second.ExitedContainersCount;
            break;
        case docker_schema::ContainerState::Paused:
        case docker_schema::ContainerState::Restarting:
            ++entry->second.OtherContainersCount;
            activeProjects.insert(projectKey);
            break;
        case docker_schema::ContainerState::Unknown:
        case docker_schema::ContainerState::Removing:
        case docker_schema::ContainerState::Dead:
            ++entry->second.OtherContainersCount;
            break;
        }
    }

    if (!WI_IsFlagSet(flags, WSLCListComposeProjectsFlagsAll))
    {
        std::erase_if(projectSummaries, [&](const auto& entry) { return !activeProjects.contains(entry.first); });
    }

    THROW_HR_IF(E_UNEXPECTED, projectSummaries.size() > ULONG_MAX);
    if (!projectSummaries.empty())
    {
        auto output = wil::make_unique_cotaskmem<WSLCComposeProjectSummary[]>(projectSummaries.size());
        std::ranges::transform(projectSummaries, output.get(), [](const auto& entry) { return entry.second; });
        *projects = output.release();
        *count = static_cast<ULONG>(projectSummaries.size());
    }

    return S_OK;
}
CATCH_RETURN();

ComposeObservedState WSLCSession::ObserveComposeProject(const ComposeObservationRequest& request, const ComposeCancellation& cancellation)
{
    auto lease = AcquireLease();
    DockerComposeResourceReader reader{m_runtime.Docker()};
    return ComposeDiscovery::Observe(reader, request, [&]() { cancellation.Check(); });
}

std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> WSLCSession::ResolveComposeContainers(
    const ComposeObservedState& observed, const ComposeCancellation& cancellation, std::vector<std::string>* Services)
{
    cancellation.Check();
    if (Services != nullptr)
    {
        Services->clear();
        Services->reserve(observed.Containers.size());
    }

    auto lease = AcquireLease();
    const std::map<std::string, std::vector<std::string>> filters{
        {"label",
         {
             std::format("{}={}", compose::label::c_project, observed.ProjectName),
         }},
    };
    const auto dockerContainers = ListDockerContainers(true, -1, filters);
    std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> result;
    result.reserve(observed.Containers.size());
    std::unique_lock containersLock{m_containersLock};
    // Create-event publication retains the implementation backing the creator's COM wrapper.
    WaitForConflictingCreateToComplete(containersLock);
    std::erase_if(m_containers, [](const auto& entry) { return entry.second->State() == WslcContainerStateDeleted; });
    for (const auto& resource : observed.Containers)
    {
        cancellation.Check();
        const auto current = std::ranges::find(dockerContainers, resource.State.Id, &docker_schema::ContainerInfo::Id);
        if (current == dockerContainers.end())
        {
            continue;
        }
        const auto& dockerContainer = *current;
        THROW_HR_WITH_USER_ERROR_IF(
            HRESULT_FROM_WIN32(ERROR_RETRY),
            Localization::MessageWslcComposeObservationChanged(observed.ProjectName),
            ComposeResourceIdentity::Parse(
                ComposeResourceKind::Container, dockerContainer.Labels, observed.ProjectName, dockerContainer.Id) != resource.Key);
        auto existing = m_containers.find(dockerContainer.Id);
        if (existing == m_containers.end())
        {
            auto container = WSLCContainerImpl::Open(
                dockerContainer, *this, m_runtime, m_pluginNotifier.get(), std::bind(&WSLCSession::OnContainerDeleted, this, std::placeholders::_1), m_eventStore);
            if (!container)
            {
                continue;
            }
            existing = m_containers.emplace(container->ID(), std::move(container)).first;
        }

        result.emplace_back(existing->second->GetComWrapper());
        if (Services != nullptr)
        {
            Services->emplace_back(resource.Key.LogicalName);
        }
    }

    return result;
}

bool WSLCSession::HasComposeNetwork(std::string_view projectKey)
{
    const auto networkName = ComposeNormalizer::DefaultNetworkName(projectKey);
    auto lease = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());

    // Docker is the source of truth: Compose-labeled networks can exist without a session cache entry.
    DockerComposeResourceReader reader{m_runtime.Docker()};
    const auto network = reader.InspectNetwork(networkName);
    return network.has_value() && network->Name == networkName && IsComposeDefaultNetwork(*network, projectKey);
}

bool WSLCSession::HasImage(const std::string& Image)
{
    auto lease = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());
    try
    {
        m_runtime.Docker().InspectImage(Image);
        return true;
    }
    catch (const DockerHTTPException& e)
    {
        if (e.StatusCode() != 404)
        {
            THROW_DOCKER_USER_ERROR_MSG(e, "Failed to inspect image '%hs'", Image.c_str());
        }
    }

    return false;
}

std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> WSLCSession::CreateComposeContainers(
    const ComposeSpec& spec, const ComposeCancellation& cancellation, const ComposeProgressReporter& progressReporter)
{
    // Record cancellation at checkpoints so cleanup follows the operation's failure cause.
    bool cancellationObserved = false;
    const auto checkCancelled = [&]() {
        const auto result = wil::ResultFromException([&]() { cancellation.Check(); });
        cancellationObserved = result == HRESULT_FROM_WIN32(ERROR_CANCELLED);
        THROW_IF_FAILED(result);
    };

    checkCancelled();
    std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> containers;
    const std::string networkName = ComposeNormalizer::DefaultNetworkName(spec.ProjectName);

    // Create a network for the compose session.
    // TODO: open an existing network instead of deleting.

    if (progressReporter)
    {
        bool networkExists;
        {
            auto lease = AcquireLease();
            DockerComposeResourceReader reader{m_runtime.Docker()};
            networkExists = reader.InspectNetwork(networkName).has_value();
        }

        if (networkExists)
        {
            progressReporter("remove", networkName, 1, 1, "network");
            checkCancelled();
        }
    }

    auto networkCleanup = DeleteNetworkImpl(networkName.c_str(), spec.ProjectName);
    THROW_HR_IF_MSG(
        networkCleanup,
        FAILED(networkCleanup) && networkCleanup != WSLC_E_NETWORK_NOT_FOUND,
        "Failed to delete network %hs",
        networkName.c_str());

    WSLCNetworkOptions networkOptions{};
    networkOptions.Name = networkName.c_str();
    const auto networkLabels =
        ComposeResourceIdentity::Labels({.ProjectName = spec.ProjectName, .Kind = ComposeResourceKind::Network, .LogicalName = "default"});
    std::vector<WSLCLabel> networkLabelEntries;
    for (const auto& [key, value] : networkLabels)
    {
        networkLabelEntries.push_back({.Key = key.c_str(), .Value = value.c_str()});
    }
    networkOptions.Labels = networkLabelEntries.data();
    networkOptions.LabelsCount = gsl::narrow<ULONG>(networkLabelEntries.size());
    if (progressReporter)
    {
        progressReporter("create", networkName, 1, 1, "network");
    }
    checkCancelled();
    THROW_IF_FAILED(CreateNetworkImpl(&networkOptions));

    // Docker Compose can leave partial resources after interruption; labels support rediscovery on the next invocation.
    auto cleanup = wil::scope_exit([&] {
        if (cancellationObserved)
        {
            return;
        }

        for (const auto& container : containers)
        {
            LOG_IF_FAILED(container->DeleteImpl(WSLCDeleteFlagsForce));
        }

        LOG_IF_FAILED(DeleteNetworkImpl(networkName.c_str(), spec.ProjectName));
    });

    checkCancelled();
    auto lease = AcquireLease();
    for (size_t index = 0; index < spec.Containers.size(); ++index)
    {
        checkCancelled();
        const auto& definition = spec.Containers[index];
        if (progressReporter)
        {
            progressReporter("create", definition.Name, index + 1, spec.Containers.size(), "container");
            checkCancelled();
        }

        ServiceContainerLauncher launcher(
            definition.Image, definition.Name, definition.Command, definition.Environment, networkName, WSLCProcessFlagsStdin);
        for (const auto& [key, value] : ComposeResourceIdentity::Labels(
                 {.ProjectName = spec.ProjectName, .Kind = ComposeResourceKind::Container, .LogicalName = definition.ServiceName, .ContainerNumber = 1}))
        {
            launcher.AddLabel(key, value);
        }
        if (!definition.WorkingDirectory.empty())
        {
            launcher.SetWorkingDirectory(std::string{definition.WorkingDirectory});
        }

        for (const auto& port : definition.Ports)
        {
            launcher.AddPort(port.HostPort, port.ContainerPort, AF_INET);
        }

        launcher.AddPrimaryNetworkAlias(definition.Name);
        if (definition.ServiceName != definition.Name)
        {
            launcher.AddPrimaryNetworkAlias(definition.ServiceName);
        }

        for (const auto& volume : definition.Volumes)
        {
            if (volume.HostPath.has_value())
            {
                launcher.AddVolume(*volume.HostPath, volume.ContainerPath, volume.ReadOnly);
            }
            else
            {
                launcher.AddNamedVolume(volume.Name, volume.ContainerPath, volume.ReadOnly);
            }
        }

        Microsoft::WRL::ComPtr<WSLCContainer> container;
        HRESULT result = wil::ResultFromException([&]() { container = launcher.Create(*this); });
        if (result == WSLC_E_IMAGE_NOT_FOUND)
        {
            if (progressReporter)
            {
                progressReporter("pull", definition.Image, 1, 1, "image");
            }
            checkCancelled();
            PullImageLockHeld(definition.Image.c_str(), nullptr, FALSE, nullptr);
            checkCancelled();
            container = launcher.Create(*this);
        }
        else
        {
            THROW_IF_FAILED(result);
        }

        containers.emplace_back(std::move(container));
    }

    cleanup.release();

    return containers;
}

Microsoft::WRL::ComPtr<WSLCContainer> WSLCSession::CreateContainerImpl(const WSLCContainerOptions* containerOptions)
{
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVm());
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasEvents());
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVolumes());

    // Validate that name & images are valid.
    if (containerOptions->Name != nullptr && containerOptions->Name[0] != '\0')
    {
        ValidateName(containerOptions->Name, WSLC_MAX_CONTAINER_NAME_LENGTH);
    }

    THROW_HR_IF(E_INVALIDARG, strlen(containerOptions->Image) > WSLC_MAX_IMAGE_NAME_LENGTH);

    try
    {
        std::unique_lock containersLock{m_containersLock};
        WaitForConflictingCreateToComplete(containersLock);
        std::unique_lock networksLock{m_networksLock};

        // Generate a unique container name if the user didn't provide one.
        std::string containerName;
        if (containerOptions->Name != nullptr && containerOptions->Name[0] != '\0')
        {
            containerName = containerOptions->Name;
        }
        else
        {
            constexpr int c_maxNameRetries = 6;
            for (int attempt = 0; attempt < c_maxNameRetries; attempt++)
            {
                auto randomName = GenerateContainerName(attempt);
                if (std::ranges::none_of(m_containers, [&](const auto& entry) { return entry.second->Name() == randomName; }))
                {
                    containerName = randomName;
                    break;
                }
            }

            // Fallback to a GUID name.
            if (containerName.empty())
            {
                WSL_LOG("GenerateGuidContainerName");
                GUID guid{};
                THROW_IF_FAILED(CoCreateGuid(&guid));
                containerName = wsl::shared::string::GuidToString<char>(guid, wsl::shared::string::GuidToStringFlags::None);
            }
        }

        auto container = WSLCContainerImpl::Create(
            *containerOptions,
            containerName,
            *this,
            m_runtime,
            m_pluginNotifier.get(),
            std::bind(&WSLCSession::OnContainerDeleted, this, std::placeholders::_1),
            m_eventStore);

        auto pendingCreate = StartPendingCreate(container);

        containersLock.unlock();
        networksLock.unlock();

        // m_pendingCreate is published under m_containersLock before the event thread can observe it, so
        // OnContainerCreated() is guaranteed to complete this create unless the session tears down first.
        WaitForPendingCreateCompletion(pendingCreate);

        if (pendingCreate->Exception)
        {
            std::rethrow_exception(pendingCreate->Exception);
        }

        return container->GetComWrapper();
    }
    catch (const DockerHTTPException& e)
    {
        std::string errorMessage;
        if ((e.StatusCode() >= 400 && e.StatusCode() < 500))
        {
            errorMessage = FormatDockerEngineError(e.DockerMessage<docker_schema::ErrorResponse>().message);
        }

        THROW_HR_WITH_USER_ERROR_IF(WSLC_E_IMAGE_NOT_FOUND, errorMessage, e.StatusCode() == 404);
        THROW_HR_WITH_USER_ERROR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), errorMessage, e.StatusCode() == 409);
        THROW_HR_WITH_USER_ERROR(E_FAIL, errorMessage);
    }
}

__requires_lock_held(m_containersLock) std::shared_ptr<WSLCSession::PendingContainerCreate> WSLCSession::StartPendingCreate(std::shared_ptr<WSLCContainerImpl> Container)
{
    WI_ASSERT(!m_pendingCreate);

    m_pendingCreate = std::make_shared<PendingContainerCreate>();
    m_pendingCreate->Container = std::move(Container);

    return m_pendingCreate;
}

void WSLCSession::WaitForPendingCreateCompletion(const std::shared_ptr<PendingContainerCreate>& PendingCreate)
{
    auto io = CreateIOContext();
    io.AddHandle(std::make_unique<io::EventHandle>(PendingCreate->Completed.get()));

    try
    {
        io.Run(c_containerCreateEventTimeout);
    }
    catch (...)
    {
        if (wil::ResultFromCaughtException() != HRESULT_FROM_WIN32(ERROR_TIMEOUT))
        {
            throw;
        }

        // Fail this create rather than leaving m_pendingCreate set, which would wedge every later one.
        // Any container docker did manage to create is left behind; the same broken event stream makes
        // deleting it unreliable, and a late create event is ignored once m_pendingCreate is cleared.
        std::lock_guard containersLock{m_containersLock};
        if (m_pendingCreate == PendingCreate)
        {
            CompletePendingCreate(PendingCreate, std::current_exception());
        }
    }

    WI_ASSERT(PendingCreate->Completed.is_signaled());
}

__requires_lock_held(m_containersLock) void WSLCSession::CompletePendingCreate(
    const std::shared_ptr<PendingContainerCreate>& PendingCreate, std::exception_ptr Exception) noexcept
{
    WI_ASSERT(m_pendingCreate == PendingCreate);
    PendingCreate->Exception = std::move(Exception);
    m_pendingCreate.reset();
    PendingCreate->Completed.SetEvent();
}

void WSLCSession::WaitForConflictingCreateToComplete(std::unique_lock<std::mutex>& ContainersLock)
{
    while (m_pendingCreate)
    {
        auto pendingCreate = m_pendingCreate;
        ContainersLock.unlock();

        WaitForPendingCreateCompletion(pendingCreate);

        ContainersLock.lock();
    }
}

void WSLCSession::OnContainerCreated(const std::string& ContainerId, std::int64_t TimeNano) noexcept
try
{
    std::lock_guard containersLock{m_containersLock};

    // Containers created behind our back (BuildKit, for instance) have no pending create to match.
    if (!m_pendingCreate || m_pendingCreate->Container->ID() != ContainerId)
    {
        return;
    }

    auto pendingCreate = m_pendingCreate;
    std::exception_ptr exception;

    try
    {
        // Key the map by Docker's container ID, which is set in the WSLCContainerImpl constructor and stable for its lifetime.
        WI_VERIFY(m_containers.emplace(ContainerId, pendingCreate->Container).second);
        pendingCreate->Container->RecordEvent("create", TimeNano);
    }
    catch (...)
    {
        // Hand the failure to the waiting create rather than letting it return a container the session isn't tracking.
        exception = std::current_exception();
    }

    CompletePendingCreate(pendingCreate, std::move(exception));
}
CATCH_LOG()

void WSLCSession::OnNetworkEvent(
    const std::string& NetworkId, const std::string& Action, const std::map<std::string, std::string>& Attributes, std::int64_t TimeNano) noexcept
try
{
    m_eventStore.Record("network", std::string{Action}, NetworkId, Attributes, TimeNano);
}
CATCH_LOG()

void WSLCSession::OnImageEvent(const std::string& ImageId, const std::string& Action, const std::map<std::string, std::string>& Attributes, std::int64_t TimeNano) noexcept
try
{
    m_eventStore.Record("image", std::string{Action}, ImageId, Attributes, TimeNano);
}
CATCH_LOG()

void WSLCSession::OnVolumeEvent(
    const std::string& VolumeName, const std::string& Action, const std::map<std::string, std::string>& Attributes, std::int64_t TimeNano) noexcept
try
{
    m_eventStore.Record("volume", std::string{Action}, VolumeName, Attributes, TimeNano);
}
CATCH_LOG()

void WSLCSession::OnContainerAction(
    const std::string& ContainerId, const std::string& Action, const std::map<std::string, std::string>& Attributes, std::int64_t TimeNano) noexcept
try
{
    auto attributes = WSLCContainerImpl::GetEventAttributes(Attributes);
    if (attributes.has_value())
    {
        m_eventStore.Record("container", std::string{Action}, ContainerId, std::move(attributes.value()), TimeNano);
    }
}
CATCH_LOG()

HRESULT WSLCSession::OpenContainer(LPCSTR Id, IWSLCContainer** Container)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, Id);
    RETURN_HR_IF_NULL(E_POINTER, Container);

    // Accept the "/name" form returned by inspect, but strip the slash since it can't be passed in the Docker URL path.
    ValidateName(Id, WSLC_MAX_CONTAINER_NAME_LENGTH, true);
    const auto lookupId = CleanContainerName(Id);

    // Look for an exact ID match first.
    auto lock = AcquireLease();
    std::lock_guard containersLock{m_containersLock};

    // Purge containers that were auto-deleted via OnEvent (--rm).
    std::erase_if(m_containers, [](const auto& entry) { return entry.second->State() == WslcContainerStateDeleted; });
    auto it = m_containers.find(lookupId);

    // If no match is found, call Inspect() so that partial IDs and names are matched.
    if (it == m_containers.end())
    {
        // TODO: consider a trimmed down version of inspect to avoid parsing the full response.
        docker_schema::InspectContainer inspectResult;

        try
        {
            inspectResult = m_runtime.Docker().InspectContainer(lookupId);
        }
        catch (DockerHTTPException& e)
        {
            THROW_HR_WITH_USER_ERROR_IF(WSLC_E_CONTAINER_NOT_FOUND, Localization::MessageWslcContainerNotFound(Id), e.StatusCode() == 404);
            RETURN_HR_IF_MSG(WSLC_E_CONTAINER_PREFIX_AMBIGUOUS, e.StatusCode() == 400, "Ambiguous prefix: '%hs'", Id);

            THROW_HR_MSG(E_FAIL, "Unexpected error inspecting container '%hs': %hs", Id, e.what());
        }

        it = m_containers.find(inspectResult.Id);
        RETURN_HR_IF_MSG(
            E_UNEXPECTED, it == m_containers.end(), "Resolved container ID (%hs -> %hs) not found", Id, inspectResult.Id.c_str());
    }

    auto result = wil::ResultFromException([&]() { it->second->CopyTo(Container); });

    // Return WSLC_E_CONTAINER_NOT_FOUND if the container was found, but is being deleted for consistency.
    THROW_HR_WITH_USER_ERROR_IF(WSLC_E_CONTAINER_NOT_FOUND, Localization::MessageWslcContainerNotFound(Id), result == RPC_E_DISCONNECTED);

    return result;
}
CATCH_RETURN();

namespace {

    // Activity token holds an activity reference to prevent idle VM teardown while client holds it.
    // Implements IFastRundown so crashed clients reclaim stub promptly instead of slow default rundown.
    class ContainerOperation
        : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown, IFastRundown>
    {
    public:
        // Adopts an activity reference from CreateActivityToken; callback releases it.
        void Initialize(std::function<void()>&& onRelease) noexcept
        {
            m_onRelease = std::move(onRelease);
        }

        ~ContainerOperation() override
        {
            if (m_onRelease)
            {
                m_onRelease();
            }
        }

    private:
        std::function<void()> m_onRelease;
    };

} // namespace

Microsoft::WRL::ComPtr<IUnknown> WSLCSession::CreateActivityToken()
{
    // Record the in-flight activity up front so the VM cannot idle-terminate before the caller
    // takes ownership of the returned token.
    m_runtime.Idle().AddActivity();
    auto countCleanup = wil::scope_exit([this]() { m_runtime.Idle().ReleaseActivity(); });

    auto operation = Microsoft::WRL::Make<ContainerOperation>();
    THROW_IF_NULL_ALLOC(operation.Get());

    // Capture shared idle state so token can outlive session and release activity without keeping session alive.
    std::shared_ptr<IdleState> idleState = m_runtime.IdleStateShared();
    operation->Initialize([idleState = std::move(idleState)]() { idleState->ReleaseActivity(); });

    // The token now owns the activity-count reference and will release it on destruction.
    countCleanup.release();

    Microsoft::WRL::ComPtr<IUnknown> token;
    THROW_IF_FAILED(operation.As(&token));
    return token;
}

HRESULT WSLCSession::BeginContainerOperation(IUnknown** Operation)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, Operation);
    *Operation = nullptr;

    // Do not start a new operation (which would hold the VM alive) once the session is terminating
    // or has terminated. Mirrors the gate in EnsureVmRunning().
    RETURN_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), m_terminating.load() || m_sessionTerminatedEvent.is_signaled());

    // Record the in-flight operation up front so the VM cannot idle-terminate before the client
    // resolves the container and issues the operation (and streams any output).
    auto token = CreateActivityToken();

    RETURN_IF_FAILED(token.CopyTo(Operation));
    return S_OK;
}
CATCH_RETURN();

std::vector<docker_schema::ContainerInfo> WSLCSession::ListDockerContainers(
    bool all, int limit, const std::map<std::string, std::vector<std::string>>& filters, bool size)
{
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());
    try
    {
        return m_runtime.Docker().ListContainers(all, limit, filters, size);
    }
    CATCH_AND_THROW_DOCKER_USER_ERROR("Failed to list containers");
}

HRESULT WSLCSession::ListContainers(
    const WSLCListContainersOptions* Options, WSLCContainerEntry** Containers, ULONG* Count, WSLCContainerPortMapping** Ports, ULONG* PortsCount)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, Containers);
    RETURN_HR_IF_NULL(E_POINTER, Count);
    RETURN_HR_IF_NULL(E_POINTER, Ports);
    RETURN_HR_IF_NULL(E_POINTER, PortsCount);

    *Count = 0;
    *Containers = nullptr;
    *Ports = nullptr;
    *PortsCount = 0;

    bool all = false;
    bool size = false;
    int limit = -1;
    std::map<std::string, std::vector<std::string>> filters;

    if (Options != nullptr)
    {
        THROW_HR_IF_MSG(
            E_INVALIDARG,
            WI_IsAnyFlagSet(static_cast<WSLCListContainersFlags>(Options->Flags), ~WSLCListContainersFlagsValid),
            "Invalid flags: 0x%x",
            Options->Flags);

        all = WI_IsFlagSet(Options->Flags, WSLCListContainersFlagsAll);
        size = WI_IsFlagSet(Options->Flags, WSLCListContainersFlagsSize);
        limit = static_cast<int>(Options->Limit);

        filters = wsl::windows::common::wslutil::ParseKeyMultiValuePairs(Options->Filters, Options->FiltersCount);
    }

    auto lock = AcquireLease();
    const auto dockerContainers = ListDockerContainers(all, limit, filters, size);

    std::lock_guard containersLock{m_containersLock};

    // Purge containers that were auto-deleted via OnEvent (--rm).
    std::erase_if(m_containers, [](const auto& entry) { return entry.second->State() == WslcContainerStateDeleted; });

    // Allocate up to the Docker result count. The actual count (tracked via index) may be smaller
    // if some IDs returned by Docker aren't in m_containers (e.g. created externally), but in the
    // common case the two should match.
    auto output = wil::make_unique_cotaskmem<WSLCContainerEntry[]>(dockerContainers.size());
    auto freeStrings = wil::scope_exit([&] {
        for (size_t i = 0; i < dockerContainers.size(); ++i)
        {
            wsl::windows::common::wslc::FreeContainerEntryStrings(&output[i]);
        }
    });

    std::vector<WSLCContainerPortMapping> allPorts;

    size_t index = 0;
    for (const auto& dockerContainer : dockerContainers)
    {
        auto it = m_containers.find(dockerContainer.Id);
        if (it == m_containers.end())
        {
            continue;
        }

        auto* e = it->second.get();
        THROW_HR_IF(E_UNEXPECTED, strcpy_s(output[index].Image, e->Image().c_str()) != 0);
        THROW_HR_IF(E_UNEXPECTED, strcpy_s(output[index].Name, e->Name().c_str()) != 0);
        THROW_HR_IF(E_UNEXPECTED, strcpy_s(output[index].Id, e->ID().c_str()) != 0);

        // Commands and status descriptions have no bound imposed by the runtime, so they are
        // allocated rather than copied into a fixed buffer.
        output[index].Command = wil::make_unique_ansistring<wil::unique_cotaskmem_ansistring>(dockerContainer.Command.c_str()).release();
        output[index].Status = wil::make_unique_ansistring<wil::unique_cotaskmem_ansistring>(dockerContainer.Status.c_str()).release();

        // Label values can contain commas, so labels are reported as key/value pairs. Entries are
        // zero initialized, so a partially filled array is safe to free.
        if (!dockerContainer.Labels.empty())
        {
            output[index].Labels = wil::make_unique_cotaskmem<WSLCLabelInformation[]>(dockerContainer.Labels.size()).release();
            output[index].LabelsCount = gsl::narrow<ULONG>(dockerContainer.Labels.size());

            ULONG labelIndex = 0;
            for (const auto& [key, value] : dockerContainer.Labels)
            {
                auto& label = output[index].Labels[labelIndex++];
                label.Key = wil::make_unique_ansistring<wil::unique_cotaskmem_ansistring>(key.c_str()).release();
                label.Value = wil::make_unique_ansistring<wil::unique_cotaskmem_ansistring>(value.c_str()).release();
            }
        }

        // Networks and mounts are reported the way the docker CLI renders them: a comma separated
        // list. Like the command and status above they are unbounded.
        std::vector<std::string> networks;
        for (const auto& [name, _] : dockerContainer.NetworkSettings.Networks)
        {
            networks.push_back(name);
        }

        std::vector<std::string> mounts;
        ULONG localVolumes = 0;
        for (const auto& mount : dockerContainer.Mounts)
        {
            // Named volumes report a name, bind mounts only report the host path.
            mounts.push_back(mount.Name.empty() ? mount.Source : mount.Name);
            if (mount.Type == "volume")
            {
                localVolumes++;
            }
        }

        const auto joinedNetworks = wsl::shared::string::Join(networks, ',');
        const auto joinedMounts = wsl::shared::string::Join(mounts, ',');

        output[index].Networks = wil::make_unique_ansistring<wil::unique_cotaskmem_ansistring>(joinedNetworks.c_str()).release();
        output[index].Mounts = wil::make_unique_ansistring<wil::unique_cotaskmem_ansistring>(joinedMounts.c_str()).release();
        output[index].LocalVolumes = localVolumes;

        e->GetState(&output[index].State);
        e->GetStateChangedAt(&output[index].StateChangedAt);
        e->GetCreatedAt(&output[index].CreatedAt);
        output[index].SizeRw = dockerContainer.SizeRw;
        output[index].SizeRootFs = dockerContainer.SizeRootFs;

        for (const auto& port : e->GetPorts())
        {
            WSLCContainerPortMapping mapping{};
            THROW_HR_IF(E_UNEXPECTED, strcpy_s(mapping.Id, e->ID().c_str()) != 0);
            mapping.PortMapping.HostPort = port.HostPort;
            mapping.PortMapping.ContainerPort = port.ContainerPort;
            mapping.PortMapping.Family = port.Family;
            mapping.PortMapping.Protocol = port.Protocol;
            THROW_HR_IF(E_UNEXPECTED, port.BindingAddress.size() > WSLC_MAX_BINDING_ADDRESS_LENGTH);
            THROW_HR_IF(E_UNEXPECTED, strcpy_s(mapping.PortMapping.BindingAddress, port.BindingAddress.c_str()) != 0);
            allPorts.push_back(mapping);
        }

        index++;
    }

    // Finish every allocation before transferring ownership so nothing can throw once the caller
    // owns the results.
    wil::unique_cotaskmem_ptr<WSLCContainerPortMapping[]> portsOutput;
    if (!allPorts.empty())
    {
        portsOutput = wil::make_unique_cotaskmem<WSLCContainerPortMapping[]>(allPorts.size());
        memcpy(portsOutput.get(), allPorts.data(), allPorts.size() * sizeof(WSLCContainerPortMapping));
    }

    freeStrings.release();
    *Count = static_cast<ULONG>(index);
    *Containers = output.release();

    if (portsOutput)
    {
        *PortsCount = static_cast<ULONG>(allPorts.size());
        *Ports = portsOutput.release();
    }

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::PruneContainers(_In_opt_ const WSLCFilter* Filters, _In_ ULONG FiltersCount, _Out_ WSLCPruneContainersResults* Result)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, Result);
    ZeroMemory(Result, sizeof(*Result));

    const auto filters = wsl::windows::common::wslutil::ParseKeyMultiValuePairs(Filters, FiltersCount);

    auto lock = AcquireLease();
    RETURN_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());

    std::vector<docker_schema::ContainerInfo> candidates;
    try
    {
        candidates = m_runtime.Docker().ListPruneCandidates(filters);
    }
    CATCH_AND_THROW_DOCKER_USER_ERROR("Failed to prune containers");

    auto deleted = wil::make_unique_cotaskmem<WSLCContainerId[]>(candidates.size());
    ULONG count = 0;
    ULONGLONG reclaimed = 0;
    for (const auto& candidate : candidates)
    {
        std::shared_ptr<WSLCContainerImpl> container;
        {
            std::lock_guard containersLock{m_containersLock};
            if (const auto it = m_containers.find(candidate.Id); it != m_containers.end())
            {
                container = it->second;
            }
            else
            {
                WSL_LOG("ContainerPruneUnmanaged", TraceLoggingValue(candidate.Id.c_str(), "Id"));

                // Keep adoption serialized with deletion of containers without a WSLC lifecycle owner.
                try
                {
                    m_runtime.Docker().DeleteContainer(candidate.Id, false);
                }
                catch (const DockerHTTPException& e)
                {
                    if (e.StatusCode() == 404 || e.StatusCode() == 409)
                    {
                        WSL_LOG(
                            "ContainerPruneSkipped",
                            TraceLoggingValue(candidate.Id.c_str(), "Id"),
                            TraceLoggingValue(e.StatusCode(), "StatusCode"));
                        continue;
                    }
                    THROW_DOCKER_USER_ERROR_MSG(e, "Failed to prune container '%hs'", candidate.Id.c_str());
                }
            }
        }

        if (container)
        {
            if (!container->TryPrune())
            {
                continue;
            }

            std::lock_guard containersLock{m_containersLock};
            const auto it = m_containers.find(container->ID());
            if (it != m_containers.end() && it->second == container)
            {
                m_containers.erase(it);
            }
        }

        THROW_HR_IF_MSG(
            E_UNEXPECTED, strcpy_s(deleted[count], candidate.Id.c_str()) != 0, "Unexpected container id: %hs", candidate.Id.c_str());
        ++count;
        if (candidate.SizeRw > 0)
        {
            reclaimed += static_cast<ULONGLONG>(candidate.SizeRw);
        }
    }

    Result->SpaceReclaimed = reclaimed;
    Result->ContainersCount = count;
    Result->Containers = count != 0 ? deleted.release() : nullptr;

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::CreateRootNamespaceProcess(
    LPCSTR Executable, const WSLCProcessOptions* Options, ULONG TtyRows, ULONG TtyColumns, BOOL AcquireVmLease, IWSLCProcess** Process, int* Errno)
try
{
    WSLCExecutionContext context(this);

    THROW_HR_IF_NULL(E_POINTER, Executable);
    THROW_HR_IF_NULL(E_POINTER, Options);
    THROW_HR_IF_NULL(E_POINTER, Process);
    THROW_HR_IF_MSG(E_INVALIDARG, WI_IsAnyFlagSet(Options->Flags, ~WSLCProcessFlagsValid), "Invalid flags: 0x%x", Options->Flags);

    if (Errno != nullptr)
    {
        *Errno = -1; // Make sure not to return 0 if something fails.
    }

    auto runtime = m_runtime.Acquire(LeasePolicyFor(AcquireVmLease));
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVm());

    auto process = runtime.Vm().CreateLinuxProcess(Executable, *Options, TtyRows, TtyColumns, Errno);

    // The VmLease above is released when this call returns, but the process keeps running in the
    // VM and the client holds the returned proxy. A root-namespace process is not tracked as a
    // container, so attach an activity token bound to the process's lifetime; this keeps the VM
    // alive for as long as the client holds the process, preventing the idle worker from tearing
    // the VM down and killing the process out from under the client.
    //
    // Not for a plugin-originated call: it was served by whatever VM was already running, possibly
    // one already committed to stopping, and a plugin must never extend a VM's life. Attaching a
    // token anyway would keep counting activity for as long as the plugin holds the proxy and would
    // block idle termination of every subsequent VM in this session.
    if (AcquireVmLease)
    {
        process->SetKeepAliveToken(CreateActivityToken());
    }

    THROW_IF_FAILED(process.CopyTo(Process));

    return S_OK;
}
CATCH_RETURN();

void WSLCSession::Ext4Format(const std::string& Device)
{
    constexpr auto mkfsPath = "/usr/sbin/mkfs.ext4";
    ServiceProcessLauncher launcher(mkfsPath, {mkfsPath, Device});
    auto result = launcher.Launch(m_runtime.Vm()).WaitAndCaptureOutput();

    THROW_HR_IF_MSG(E_FAIL, result.Code != 0, "%hs", launcher.FormatResult(result).c_str());
}

HRESULT WSLCSession::FormatVirtualDisk(LPCWSTR Path)
try
{
    WSLCExecutionContext context(this);

    THROW_HR_WITH_USER_ERROR_IF(E_INVALIDARG, Localization::MessagePathNotAbsolute(Path), !std::filesystem::path(Path).is_absolute());

    auto lock = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVm());

    // Attach the disk to the VM (AttachDisk() performs the access check for the VHD file).
    auto [lun, device] = m_runtime.Vm().AttachDisk(Path, false);

    // N.B. DetachDisk calls sync() before detaching.
    auto detachDisk = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [this, lun]() { m_runtime.Vm().DetachDisk(lun); });

    // Format it to ext4.
    m_runtime.Vm().Ext4Format(device);

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::CreateVolume(const WSLCVolumeOptions* Options, WSLCVolumeInformation* VolumeInfo)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, Options);
    RETURN_HR_IF_NULL(E_POINTER, VolumeInfo);
    ZeroMemory(VolumeInfo, sizeof(*VolumeInfo));

    auto driverOpts = wslutil::ParseKeyValuePairs(Options->DriverOpts, Options->DriverOptsCount);
    auto labels = wslutil::ParseKeyValuePairs(Options->Labels, Options->LabelsCount, WSLCVolumeMetadataLabel);

    auto lock = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVolumes());

    if (Options->Name != nullptr && Options->Name[0] != '\0')
    {
        ValidateName(Options->Name, WSLC_MAX_VOLUME_NAME_LENGTH);
    }

    *VolumeInfo = m_runtime.Volumes().CreateVolume(Options->Name, Options->Driver, std::move(driverOpts), std::move(labels));
    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::DeleteVolume(LPCSTR Name)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, Name);

    auto lock = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVolumes());

    m_runtime.Volumes().DeleteVolume(Name);
    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::ListVolumes(const WSLCFilter* Filters, ULONG FiltersCount, LPSTR* Output)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, Output);

    *Output = nullptr;

    auto filters = wsl::windows::common::wslutil::ParseKeyMultiValuePairs(Filters, FiltersCount);

    auto lock = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVolumes());

    auto volumeList = m_runtime.Volumes().ListVolumes(std::move(filters));

    std::string json = wsl::shared::ToJson(volumeList);
    *Output = wil::make_unique_ansistring<wil::unique_cotaskmem_ansistring>(json.c_str()).release();

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::InspectVolume(LPCSTR Name, LPSTR* Output)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, Name);
    RETURN_HR_IF_NULL(E_POINTER, Output);

    *Output = nullptr;

    std::string name = Name;
    ValidateName(name.c_str(), WSLC_MAX_VOLUME_NAME_LENGTH);

    auto lock = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVolumes());

    std::string json = m_runtime.Volumes().InspectVolume(name);
    *Output = wil::make_unique_ansistring<wil::unique_cotaskmem_ansistring>(json.c_str()).release();

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::PruneVolumes(
    const WSLCFilter* Filters, ULONG FiltersCount, IWarningCallback* WarningCallback, WSLCVolumeName** Volumes, ULONG* VolumesCount, ULONGLONG* SpaceReclaimed)
try
{
    WSLCExecutionContext context(this, WarningCallback);

    RETURN_HR_IF_NULL(E_POINTER, Volumes);
    RETURN_HR_IF_NULL(E_POINTER, VolumesCount);
    RETURN_HR_IF_NULL(E_POINTER, SpaceReclaimed);
    *Volumes = nullptr;
    *VolumesCount = 0;
    *SpaceReclaimed = 0;

    auto filters = wsl::windows::common::wslutil::ParseKeyMultiValuePairs(Filters, FiltersCount);

    auto lock = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVolumes());

    WSLCVolumes::PruneVolumesResult pruneResult;
    try
    {
        pruneResult = m_runtime.Volumes().PruneVolumes(filters);
    }
    CATCH_AND_THROW_DOCKER_USER_ERROR("Failed to prune volumes");

    *SpaceReclaimed = pruneResult.SpaceReclaimed;

    if (!pruneResult.Volumes.empty())
    {
        auto output = wil::make_unique_cotaskmem<WSLCVolumeName[]>(pruneResult.Volumes.size());
        for (size_t i = 0; i < pruneResult.Volumes.size(); ++i)
        {
            THROW_HR_IF_MSG(
                E_UNEXPECTED,
                strcpy_s(output[i], pruneResult.Volumes[i].c_str()) != 0,
                "Unexpected volume name length: %hs",
                pruneResult.Volumes[i].c_str());
        }

        *Volumes = output.release();
        *VolumesCount = static_cast<ULONG>(pruneResult.Volumes.size());
    }

    return S_OK;
}
CATCH_RETURN();

// Network management.

static wslc_schema::NetworkListEntry ToNetworkListEntry(const docker_schema::Network& Network)
{
    wslc_schema::NetworkListEntry entry;
    entry.Id = Network.Id;
    entry.Name = Network.Name;
    entry.Driver = Network.Driver;
    entry.Scope = Network.Scope;
    entry.Created = Network.Created;
    entry.EnableIPv4 = Network.EnableIPv4;
    entry.EnableIPv6 = Network.EnableIPv6;
    entry.Internal = Network.Internal;
    entry.Labels = Network.Labels;
    entry.Labels.erase(WSLCNetworkManagedLabel);
    entry.IPAM.Driver = Network.IPAM.Driver;
    entry.IPAM.Options = Network.IPAM.Options;
    if (Network.IPAM.Config)
    {
        auto& configs = entry.IPAM.Config.emplace();
        for (const auto& cfg : *Network.IPAM.Config)
        {
            configs.push_back({.Subnet = cfg.Subnet, .Gateway = cfg.Gateway, .IPRange = cfg.IPRange});
        }
    }

    return entry;
}

HRESULT WSLCSession::CreateNetwork(const WSLCNetworkOptions* Options, IWarningCallback* WarningCallback)
try
{
    WSLCExecutionContext context(this, WarningCallback);
    return CreateNetworkImpl(Options);
}
CATCH_RETURN();

HRESULT WSLCSession::CreateNetworkImpl(const WSLCNetworkOptions* Options)
try
{
    RETURN_HR_IF_NULL(E_POINTER, Options);

    CreateNetworkImpl(*Options, nullptr);

    return S_OK;
}
CATCH_RETURN();

void WSLCSession::CreateNetworkImpl(const WSLCNetworkOptions& Options, LPSTR* Network)
{
    THROW_HR_IF_NULL(E_POINTER, Options.Name);

    std::string name = Options.Name;
    std::string driver = Options.Driver != nullptr ? Options.Driver : WSLCBridgeNetworkDriver;

    ValidateName(name.c_str(), WSLC_MAX_NETWORK_NAME_LENGTH);

    THROW_HR_WITH_USER_ERROR_IF(E_INVALIDARG, Localization::MessageWslcInvalidName(name), IsReservedNetworkName(name));
    THROW_HR_WITH_USER_ERROR_IF(E_INVALIDARG, Localization::MessageWslcInvalidNetworkDriver(driver), driver != WSLCBridgeNetworkDriver);

    auto driverOpts = wslutil::ParseKeyValuePairs(Options.DriverOpts, Options.DriverOptsCount);
    auto labels = wslutil::ParseKeyValuePairs(Options.Labels, Options.LabelsCount, WSLCNetworkManagedLabel);

    auto lock = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVm());

    std::lock_guard networksLock(m_networksLock);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), m_networks.contains(name));

    docker_schema::CreateNetwork request;
    request.Name = name;
    request.Driver = driver;
    request.Labels = labels;
    request.Labels[WSLCNetworkManagedLabel] = "true";

    request.Internal = static_cast<bool>(Options.Internal);
    request.EnableIPv6 = static_cast<bool>(Options.EnableIPv6);

    THROW_HR_WITH_USER_ERROR_IF(
        E_INVALIDARG, Localization::MessageWslcGatewayRequiresSubnet(), Options.Gateway != nullptr && Options.Subnet == nullptr);

    THROW_HR_WITH_USER_ERROR_IF(
        E_INVALIDARG, Localization::MessageWslcIpRangeRequiresSubnet(), Options.IpRange != nullptr && Options.Subnet == nullptr);

    if (Options.Subnet != nullptr)
    {
        docker_schema::IPAMConfig ipamConfig;
        ipamConfig.Subnet = Options.Subnet;

        if (Options.Gateway != nullptr)
        {
            ipamConfig.Gateway = Options.Gateway;
        }

        if (Options.IpRange != nullptr)
        {
            ipamConfig.IPRange = Options.IpRange;
        }

        auto& ipam = request.IPAM.emplace();
        ipam.Driver = "default";
        ipam.Config.emplace().push_back(std::move(ipamConfig));
    }

    if (!driverOpts.empty())
    {
        request.Options = std::move(driverOpts);
    }

    docker_schema::CreateNetworkResponse createResult;
    try
    {
        createResult = m_runtime.Docker().CreateNetwork(request);
    }
    catch (const DockerHTTPException& e)
    {
        THROW_HR_WITH_USER_ERROR_IF(
            HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), Localization::MessageWslcNetworkAlreadyExists(name), e.StatusCode() == 409);
        THROW_DOCKER_USER_ERROR_MSG(e, "Failed to create network '%hs'", name.c_str());
    }

    // Docker published a create event for this network, and publishes a destroy for the removal below.
    auto removeNetworkCleanup =
        wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [this, &name]() { m_runtime.Docker().RemoveNetwork(name); });

    if (!createResult.Warning.empty())
    {
        EMIT_USER_WARNING(wsl::shared::string::MultiByteToWide(createResult.Warning));
    }

    // Inspect the newly created network to cache full properties (IPAM, Scope, etc.)
    // since CreateNetworkResponse only returns {Id, Warning}.
    docker_schema::Network full;
    try
    {
        THROW_HR_IF(E_FAIL, m_failCreateInspectForTest.exchange(false));

        full = m_runtime.Docker().InspectNetwork(name);
    }
    catch (const DockerHTTPException& e)
    {
        THROW_DOCKER_USER_ERROR_MSG(e, "Failed to inspect newly created network '%hs'", name.c_str());
    }

    NetworkEntry entry;
    entry.Id = full.Id;
    entry.Driver = full.Driver;
    entry.Scope = full.Scope;
    entry.Internal = full.Internal;
    entry.EnableIPv6 = full.EnableIPv6;
    entry.Labels = full.Labels;
    entry.Options = full.Options;
    entry.IPAM.Driver = full.IPAM.Driver;
    if (full.IPAM.Config)
    {
        auto& cfgs = entry.IPAM.Config.emplace();
        for (const auto& c : *full.IPAM.Config)
        {
            cfgs.push_back({c.Subnet, c.Gateway, c.IPRange});
        }
    }

    // Serialize the result before committing so a failure rolls back this network and nothing else.
    wil::unique_cotaskmem_ansistring networkJson;
    if (Network != nullptr)
    {
        networkJson = wil::make_unique_ansistring<wil::unique_cotaskmem_ansistring>(wsl::shared::ToJson(ToNetworkListEntry(full)).c_str());
    }

    auto [it, inserted] = m_networks.insert({name, std::move(entry)});
    WI_VERIFY(inserted);

    WSL_LOG("NetworkCreated", TraceLoggingValue(name.c_str(), "NetworkName"), TraceLoggingValue(full.Id.c_str(), "NetworkId"));

    removeNetworkCleanup.release();

    if (Network != nullptr)
    {
        *Network = networkJson.release();
    }
}

ResolvedNetwork WSLCSession::ResolveNetwork(const std::string& NetworkNameOrId)
{
    std::lock_guard networksLock(m_networksLock);

    return ResolveNetworkLockHeld(NetworkNameOrId);
}

ResolvedNetwork WSLCSession::ResolveNetworkLockHeld(const std::string& NetworkNameOrId)
{
    if (IsReservedNetworkName(NetworkNameOrId))
    {
        return ResolvedNetwork{.Name = NetworkNameOrId, .Id = NetworkNameOrId};
    }

    for (const auto& [name, entry] : m_networks)
    {
        if (entry.Id == NetworkNameOrId)
        {
            return ResolvedNetwork{.Name = name, .Id = entry.Id, .Managed = true};
        }
    }

    if (const auto it = m_networks.find(NetworkNameOrId); it != m_networks.end())
    {
        return ResolvedNetwork{.Name = it->first, .Id = it->second.Id, .Managed = true};
    }

    constexpr size_t c_maxNetworkIdLength = 64;
    const bool looksLikeId = !NetworkNameOrId.empty() && NetworkNameOrId.size() <= c_maxNetworkIdLength &&
                             std::ranges::all_of(NetworkNameOrId, [](unsigned char ch) { return std::isxdigit(ch); });
    THROW_HR_WITH_USER_ERROR_IF(WSLC_E_NETWORK_NOT_FOUND, Localization::MessageWslcNetworkNotFound(NetworkNameOrId), !looksLikeId);

    auto network = InspectNetworkReference(NetworkNameOrId);

    const auto managed = m_networks.find(network.Name);
    const bool isManaged = managed != m_networks.end() && managed->second.Id == network.Id;
    return ResolvedNetwork{.Name = std::move(network.Name), .Id = std::move(network.Id), .Managed = isManaged};
}

common::docker_schema::Network WSLCSession::InspectNetworkReference(const std::string& NetworkNameOrId)
{
    try
    {
        return m_runtime.Docker().InspectNetwork(NetworkNameOrId);
    }
    catch (const DockerHTTPException& e)
    {
        THROW_HR_WITH_USER_ERROR_IF(WSLC_E_NETWORK_NOT_FOUND, Localization::MessageWslcNetworkNotFound(NetworkNameOrId), e.StatusCode() == 404);
        THROW_HR_WITH_USER_ERROR_IF(
            WSLC_E_NETWORK_PREFIX_AMBIGUOUS, Localization::MessageWslcNetworkPrefixAmbiguous(NetworkNameOrId), e.StatusCode() == 400);
        THROW_DOCKER_USER_ERROR_MSG(e, "Failed to inspect network '%hs'", NetworkNameOrId.c_str());
    }
}

HRESULT WSLCSession::DeleteNetwork(LPCSTR NetworkNameOrId)
try
{
    WSLCExecutionContext context(this);
    return DeleteNetworkImpl(NetworkNameOrId);
}
CATCH_RETURN();

HRESULT WSLCSession::DeleteNetworkImpl(LPCSTR NetworkNameOrId, std::optional<std::string_view> ExpectedComposeProject)
try
{
    RETURN_HR_IF_NULL(E_POINTER, NetworkNameOrId);
    std::string nameOrId = NetworkNameOrId;
    ValidateName(nameOrId.c_str(), WSLC_MAX_NETWORK_NAME_LENGTH);

    auto lock = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVm());

    std::lock_guard networksLock(m_networksLock);

    ResolvedNetwork network;
    if (ExpectedComposeProject.has_value())
    {
        DockerComposeResourceReader reader{m_runtime.Docker()};
        const auto current = reader.InspectNetwork(nameOrId);
        if (!current)
        {
            m_networks.erase(nameOrId);
            THROW_HR_WITH_USER_ERROR(WSLC_E_NETWORK_NOT_FOUND, Localization::MessageWslcNetworkNotFound(nameOrId));
        }
        THROW_HR_WITH_USER_ERROR_IF(
            HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS),
            Localization::MessageWslcComposeNetworkConflict(nameOrId),
            !IsComposeDefaultNetwork(*current, *ExpectedComposeProject));
        network = {.Name = current->Name, .Id = current->Id, .Managed = true};
    }
    else
    {
        network = ResolveNetworkLockHeld(nameOrId);
        THROW_HR_WITH_USER_ERROR_IF(WSLC_E_NETWORK_NOT_FOUND, Localization::MessageWslcNetworkNotFound(nameOrId), !network.Managed);
    }

    const auto& name = network.Name;
    const auto& id = network.Id;
    try
    {
        m_runtime.Docker().RemoveNetwork(id);
    }
    catch (const DockerHTTPException& e)
    {
        // Docker returns 403 when the network has active endpoints.
        THROW_HR_WITH_USER_ERROR_IF(
            HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION), Localization::MessageWslcNetworkInUse(name), e.StatusCode() == 403);
        THROW_HR_WITH_USER_ERROR_IF(WSLC_E_NETWORK_NOT_FOUND, Localization::MessageWslcNetworkNotFound(name), e.StatusCode() == 404);
        THROW_DOCKER_USER_ERROR_MSG(e, "Failed to delete network '%hs'", name.c_str());
    }

    WSL_LOG("NetworkDeleted", TraceLoggingValue(name.c_str(), "NetworkName"), TraceLoggingValue(id.c_str(), "NetworkId"));
    m_networks.erase(name);

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::ListNetworks(const WSLCFilter* Filters, ULONG FiltersCount, LPSTR* Output)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, Output);

    *Output = nullptr;

    auto filters = wsl::windows::common::wslutil::ParseKeyMultiValuePairs(Filters, FiltersCount);

    auto lock = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVm());

    std::vector<docker_schema::Network> dockerNetworks;
    try
    {
        dockerNetworks = m_runtime.Docker().ListNetworks(filters);
    }
    CATCH_AND_THROW_DOCKER_USER_ERROR("Failed to list networks");

    std::vector<wslc_schema::NetworkListEntry> networks;
    networks.reserve(dockerNetworks.size());
    for (const auto& network : dockerNetworks)
    {
        networks.push_back(ToNetworkListEntry(network));
    }

    std::string json = wsl::shared::ToJson(networks);
    *Output = wil::make_unique_ansistring<wil::unique_cotaskmem_ansistring>(json.c_str()).release();

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::InspectNetwork(LPCSTR NetworkNameOrId, LPSTR* Output)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, NetworkNameOrId);
    RETURN_HR_IF_NULL(E_POINTER, Output);

    *Output = nullptr;

    std::string nameOrId = NetworkNameOrId;
    ValidateName(nameOrId.c_str(), WSLC_MAX_NETWORK_NAME_LENGTH);

    auto lock = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVm());

    const auto network = InspectNetworkReference(nameOrId);

    wslc_schema::Network result;
    result.Id = network.Id;
    result.Name = network.Name;
    result.Created = network.Created;
    result.Driver = network.Driver;
    result.Scope = network.Scope;
    result.EnableIPv4 = network.EnableIPv4;
    result.EnableIPv6 = network.EnableIPv6;
    result.Internal = network.Internal;
    result.Attachable = network.Attachable;
    result.Ingress = network.Ingress;
    result.ConfigOnly = network.ConfigOnly;
    result.ConfigFrom.Network = network.ConfigFrom.Network;
    result.Options = network.Options;
    result.Labels = network.Labels;
    result.Labels.erase(WSLCNetworkManagedLabel);
    result.Status = network.Status;

    result.IPAM.Driver = network.IPAM.Driver;
    result.IPAM.Options = network.IPAM.Options;
    if (network.IPAM.Config)
    {
        auto& configs = result.IPAM.Config.emplace();
        for (const auto& cfg : *network.IPAM.Config)
        {
            wslc_schema::IPAMConfig inspectCfg;
            inspectCfg.Subnet = cfg.Subnet;
            inspectCfg.Gateway = cfg.Gateway;
            inspectCfg.IPRange = cfg.IPRange;
            configs.push_back(std::move(inspectCfg));
        }
    }

    for (const auto& [id, container] : network.Containers)
    {
        wslc_schema::NetworkContainer inspectContainer;
        inspectContainer.Name = container.Name;
        inspectContainer.EndpointID = container.EndpointID;
        inspectContainer.MacAddress = container.MacAddress;
        inspectContainer.IPv4Address = container.IPv4Address;
        inspectContainer.IPv6Address = container.IPv6Address;
        result.Containers.emplace(id, std::move(inspectContainer));
    }

    std::string json = wsl::shared::ToJson(result);
    *Output = wil::make_unique_ansistring<wil::unique_cotaskmem_ansistring>(json.c_str()).release();

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::PruneNetworks(const WSLCFilter* Filters, ULONG FiltersCount, WSLCNetworkName** Networks, ULONG* NetworksCount)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, Networks);
    RETURN_HR_IF_NULL(E_POINTER, NetworksCount);
    *Networks = nullptr;
    *NetworksCount = 0;

    auto filters = wsl::windows::common::wslutil::ParseKeyMultiValuePairs(Filters, FiltersCount);

    // Scope the prune to WSLC-managed networks.
    filters["label"].push_back(WSLCNetworkManagedLabel);

    auto lock = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasDocker());
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVm());

    std::lock_guard networksLock(m_networksLock);

    docker_schema::PruneNetworkResult pruneResult;
    try
    {
        pruneResult = m_runtime.Docker().PruneNetworks(filters);
    }
    CATCH_AND_THROW_DOCKER_USER_ERROR("Failed to prune networks");

    std::vector<std::string> deleted;
    if (pruneResult.NetworksDeleted.has_value())
    {
        deleted.reserve(pruneResult.NetworksDeleted->size());
        for (const auto& name : *pruneResult.NetworksDeleted)
        {
            const auto network = m_networks.find(name);
            if (network == m_networks.end())
            {
                WSL_LOG("PrunedUnknownNetwork", TraceLoggingValue(name.c_str(), "NetworkName"));
                continue;
            }

            deleted.push_back(name);
        }
    }

    // Docker has already pruned these networks, so update m_networks before marshalling.
    for (const auto& name : deleted)
    {
        m_networks.erase(name);
    }

    if (deleted.empty())
    {
        return S_OK;
    }

    WSL_LOG("NetworksPruned", TraceLoggingValue(static_cast<ULONG>(deleted.size()), "Count"));

    auto output = wil::make_unique_cotaskmem<WSLCNetworkName[]>(deleted.size());
    for (size_t i = 0; i < deleted.size(); ++i)
    {
        THROW_HR_IF_MSG(
            E_UNEXPECTED, strcpy_s(output[i], deleted[i].c_str()) != 0, "Unexpected network name length: %hs", deleted[i].c_str());
    }

    *Networks = output.release();
    *NetworksCount = static_cast<ULONG>(deleted.size());

    return S_OK;
}
CATCH_RETURN();

bool WSLCSession::WaitForEventOrSessionTerminating(HANDLE Event, std::chrono::milliseconds Timeout) const
{
    const HANDLE waitHandles[] = {Event, m_sessionTerminatingEvent.get()};
    const DWORD waitResult = WaitForMultipleObjects(RTL_NUMBER_OF(waitHandles), waitHandles, FALSE, gsl::narrow<DWORD>(Timeout.count()));

    switch (waitResult)
    {
    case WAIT_OBJECT_0:
        return true;
    case WAIT_OBJECT_0 + 1:
        THROW_HR_MSG(E_ABORT, "Session %lu is terminating.", m_id);
        break;
    case WAIT_TIMEOUT:
        return false;
    default:
        THROW_LAST_ERROR();
    }
}

HRESULT WSLCSession::Terminate()
try
{
    // Ensure only one Terminate() runs. This must be checked before taking the runtime's exclusive
    // lock because OnVmExited() is called from the IORelay thread — if an external Terminate()
    // holds that lock and calls m_runtime.Relay()->Stop(), the relay thread must not re-enter
    // Terminate() and deadlock on it.
    if (m_terminating.exchange(true))
    {
        return S_OK;
    }

    auto terminationComplete = m_terminationCompleteEvent.SetEvent_scope_exit();

    wil::rwlock_release_exclusive_scope_exit sessionLock;

    // Because it's not possible to synchronize CancelIoEx() with ReadFile() calls, keep attempting to acquire the session lock while cancelling IO & callbacks.
    // This is required because calling CancelIoEx() between two ReadFile() calls does nothing, and therefore could still allow another thread to get stuck doing synchronous IO.
    bool retrying = false;
    bool restartSchedulerStopped = false;
    while (!sessionLock)
    {
        // If this isn't the first iteration, sleep to prevent this loop from burning too much CPU.
        if (retrying)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        {
            std::lock_guard lock(m_userHandlesLock);

            // m_sessionTerminatingEvent is always valid, so it can be signalled without holding the runtime lock.
            // This allows a session to be unblocked if a stuck operation is holding the runtime lock.
            // N.B. This must happen under m_userHandlesLock to synchronize with potentially running operations.
            if (!m_sessionTerminatingEvent.is_signaled())
            {
                m_sessionTerminatingEvent.SetEvent();

                // Wake any readers parked in an event stream so they abort instead of waiting forever.
                m_eventStore.OnSessionTerminating();
            }

            // Cancel any pending IO on user-provided handles to unblock operations
            // in case the handles don't support overlapped IO.
            CancelUserHandleIO();
        }

        bool callbacksDrained;
        {
            std::lock_guard comLock(m_userCOMCallbacksLock);

            // Cancel any pending outgoing COM callback calls (e.g. IProgressCallback::OnProgress)
            // to unblock operations waiting for cross-process COM responses.
            CancelUserCOMCallbacks();
            callbacksDrained = m_userCOMCallbackThreads.empty();
        }

        // A registered thread can enter its outgoing RPC after CoCancelCall found no active call.
        // Keep cancelling until every registration is released, without holding the runtime lock.
        if (callbacksDrained)
        {
            sessionLock = m_runtime.TryLockExclusive();
            if (sessionLock && !restartSchedulerStopped)
            {
                // Drain callback-owned containers before VM teardown. Callbacks need the runtime lock to observe termination.
                sessionLock.reset();
                m_restartScheduler.Stop();
                restartSchedulerStopped = true;
            }
        }

        retrying = true;
    }

    m_runtime.Shutdown(sessionLock, m_terminationReason, m_terminationDetails);

    // Idle teardown is disabled and no operation can run past termination, so the parked VM
    // factory can no longer be re-fetched; revoke it from the GIT.
    if (m_vmFactoryGitCookie != 0)
    {
        LOG_IF_FAILED(m_git->RevokeInterfaceFromGlobal(m_vmFactoryGitCookie));
        m_vmFactoryGitCookie = 0;
    }

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::RegisterCrashDumpCallback(_In_ ICrashDumpCallback* Callback, _Out_ IUnknown** Subscription)
try
{
    RETURN_HR_IF(E_POINTER, Callback == nullptr || Subscription == nullptr);
    *Subscription = nullptr;

    CrashDumpCallbackList::iterator it;
    {
        auto lock = m_crashDumpLock.lock_exclusive();
        it = m_crashDumpCallbacks.emplace(m_crashDumpCallbacks.end(), Callback);
    }

    // Roll back the registration if creating the subscription object fails so we don't leak it.
    auto removeOnFailure = wil::scope_exit([&]() { RemoveCrashDumpCallback(it); });

    // The subscription holds a strong reference to this session, which guarantees that
    // RemoveCrashDumpCallback is safe to call from the subscription destructor regardless of the
    // order in which the client releases its session and subscription pointers.
    Microsoft::WRL::ComPtr<CrashDumpSubscription> subscription;
    RETURN_IF_FAILED(Microsoft::WRL::MakeAndInitialize<CrashDumpSubscription>(&subscription, Microsoft::WRL::ComPtr<WSLCSession>{this}, it));

    RETURN_IF_FAILED(subscription.CopyTo(Subscription));

    removeOnFailure.release();
    return S_OK;
}
CATCH_RETURN();

void WSLCSession::RemoveCrashDumpCallback(CrashDumpCallbackList::iterator It) noexcept
{
    auto lock = m_crashDumpLock.lock_exclusive();
    m_crashDumpCallbacks.erase(It);
}

void WSLCSession::OnCrashDumpWritten(const std::wstring& DumpPath, const std::string& ProcessName, ULONG Pid, ULONG Signal, ULONGLONG Timestamp)
try
{
    // Snapshot the callback list under the lock so that cross-process callback invocations don't
    // hold m_crashDumpLock (and can't deadlock with Register/Remove on the same thread that the
    // callback might in turn use).
    std::vector<wil::com_ptr<ICrashDumpCallback>> snapshot;
    {
        auto lock = m_crashDumpLock.lock_shared();
        snapshot.assign(m_crashDumpCallbacks.begin(), m_crashDumpCallbacks.end());
    }

    auto comCall = RegisterUserCOMCallback();

    for (const auto& callback : snapshot)
    {
        LOG_IF_FAILED(callback->OnCrashDump(DumpPath.c_str(), ProcessName.c_str(), Pid, Signal, Timestamp));
    }
}
CATCH_LOG();

HRESULT WSLCSession::MountWindowsFolder(LPCWSTR WindowsPath, LPCSTR LinuxPath, BOOL ReadOnly, BOOL AcquireVmLease)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, WindowsPath);
    RETURN_HR_IF_NULL(E_POINTER, LinuxPath);

    auto lock = AcquireLease(LeasePolicyFor(AcquireVmLease));
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVm());

    return m_runtime.Vm().MountWindowsFolder(WindowsPath, LinuxPath, ReadOnly);
}
CATCH_RETURN();

HRESULT WSLCSession::UnmountWindowsFolder(LPCSTR LinuxPath, BOOL AcquireVmLease)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, LinuxPath);

    auto lock = AcquireLease(LeasePolicyFor(AcquireVmLease));
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVm());

    return m_runtime.Vm().UnmountWindowsFolder(LinuxPath);
}
CATCH_RETURN();

HRESULT WSLCSession::MapVmPort(int Family, unsigned short WindowsPort, unsigned short LinuxPort)
try
{
    WSLCExecutionContext context(this);

    auto lock = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVm());

    std::lock_guard allocatedPortsLock(m_runtime.AllocatedPortsLock());

    // Look for an existing allocation first.
    auto& allocatedPorts = m_runtime.AllocatedPorts();
    auto it = allocatedPorts.find(LinuxPort);

    bool inserted = false;
    auto cleanup = wil::scope_exit([&]() {
        if (inserted)
        {
            allocatedPorts.erase(it);
        }
    });

    if (it == allocatedPorts.end())
    {
        // No existing port allocation, create a new one.
        auto allocated = std::make_pair(m_runtime.Vm().TryAllocatePort(LinuxPort, Family, IPPROTO_TCP), static_cast<size_t>(0));
        THROW_HR_IF(HRESULT_FROM_WIN32(WSAEADDRINUSE), allocated.first == nullptr);

        it = allocatedPorts.emplace(LinuxPort, allocated).first;
        inserted = true;
    }

    auto mapping = VMPortMapping::LocalhostTcpMapping(Family, WindowsPort);
    mapping.AssignVmPort(it->second.first);

    m_runtime.Vm().MapPort(mapping);

    // Increase usage count.
    it->second.second++;

    mapping.Release();
    cleanup.release();

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::UnmapVmPort(int Family, unsigned short WindowsPort, unsigned short LinuxPort)
try
{
    WSLCExecutionContext context(this);

    auto lock = AcquireLease();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_runtime.HasVm());

    std::lock_guard allocatedPortsLock(m_runtime.AllocatedPortsLock());

    auto& allocatedPorts = m_runtime.AllocatedPorts();
    auto it = allocatedPorts.find(LinuxPort);
    RETURN_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), it == allocatedPorts.end());

    auto mapping = VMPortMapping::LocalhostTcpMapping(Family, WindowsPort);
    mapping.AssignVmPort(it->second.first);
    mapping.Attach(m_runtime.Vm());

    auto cleanup = wil::scope_exit([&]() { mapping.Release(); });

    m_runtime.Vm().UnmapPort(mapping);

    it->second.second--;

    // If usage count drops to 0, release the port allocation.
    if (it->second.second == 0)
    {
        allocatedPorts.erase(it);
    }

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::TriggerIdleTermination(BOOL* WasAlreadyIdle)
try
{
    WSLCExecutionContext context(this);

    THROW_HR_IF_NULL(E_POINTER, WasAlreadyIdle);

    *WasAlreadyIdle = m_runtime.TriggerIdleTerminationForTest() ? TRUE : FALSE;

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::SetNetworkFaultsForTest(BOOL FailCreateInspect)
try
{
    WSLCExecutionContext context(this);

    m_failCreateInspectForTest.store(FailCreateInspect != FALSE);

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::InterfaceSupportsErrorInfo(REFIID riid)
{
    return riid == __uuidof(IWSLCSession) || riid == __uuidof(IWSLCCompatSession) || riid == __uuidof(IWSLCCompatSession2) ? S_OK : S_FALSE;
}

HRESULT WSLCSession::PullImage(LPCSTR Image, LPCSTR RegistryAuthenticationInformation, IWSLCCompatProgressCallback* ProgressCallback, IWSLCCompatWarningCallback* WarningCallback)
{
    const auto progress = apicompat::Convert(ProgressCallback);
    const auto warning = apicompat::Convert(WarningCallback);

    return PullImage(Image, RegistryAuthenticationInformation, FALSE, progress.Get(), warning.Get());
}

HRESULT WSLCSession::LoadImage(WSLCCompatHandle ImageHandle, IWSLCCompatProgressCallback*, ULONGLONG ContentLength, IWSLCCompatWarningCallback* WarningCallback)
{
    const auto handle = apicompat::Convert(ImageHandle);
    const auto warning = apicompat::Convert(WarningCallback);

    return LoadImage(handle, ContentLength, warning.Get(), nullptr);
}

HRESULT WSLCSession::ImportImage(
    WSLCCompatHandle ImageHandle, LPCSTR ImageName, IWSLCCompatProgressCallback*, ULONGLONG ContentLength, IWSLCCompatWarningCallback* WarningCallback, LPSTR* ImageId)
{
    const auto handle = apicompat::Convert(ImageHandle);
    const auto warning = apicompat::Convert(WarningCallback);

    return ImportImage(handle, ImageName, ContentLength, warning.Get(), ImageId);
}

HRESULT WSLCSession::ListImages(const WSLCCompatListImagesOptions* Options, WSLCCompatImageInformation** Images, ULONG* Count)
try
{
    RETURN_HR_IF_NULL(E_POINTER, Images);
    RETURN_HR_IF_NULL(E_POINTER, Count);

    *Images = nullptr;
    *Count = 0;

    wil::unique_cotaskmem_array_ptr<WSLCImageInformation> imagesImpl;

    if (Options == nullptr)
    {
        RETURN_IF_FAILED(ListImages(static_cast<const WSLCListImagesOptions*>(nullptr), &imagesImpl, imagesImpl.size_address<ULONG>()));
    }
    else
    {
        const auto options = apicompat::Convert(*Options);
        RETURN_IF_FAILED(ListImages(options.Get(), &imagesImpl, imagesImpl.size_address<ULONG>()));
    }

    if (imagesImpl.size() > 0)
    {
        auto converted = wil::make_unique_cotaskmem_nothrow<WSLCCompatImageInformation[]>(imagesImpl.size());
        RETURN_IF_NULL_ALLOC(converted);

        for (size_t index = 0; index < imagesImpl.size(); index++)
        {
            converted[index] = apicompat::Convert(imagesImpl[index]);
        }

        *Images = converted.release();
    }

    *Count = static_cast<ULONG>(imagesImpl.size());
    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::DeleteImage(const WSLCCompatDeleteImageOptions* Options, WSLCCompatDeletedImageInformation** DeletedImages, ULONG* Count)
try
{
    RETURN_HR_IF_NULL(E_POINTER, Options);
    RETURN_HR_IF_NULL(E_POINTER, DeletedImages);
    RETURN_HR_IF_NULL(E_POINTER, Count);

    *DeletedImages = nullptr;
    *Count = 0;

    const auto options = apicompat::Convert(*Options);

    wil::unique_cotaskmem_array_ptr<WSLCDeletedImageInformation> imagesImpl;

    RETURN_IF_FAILED(DeleteImage(&options, &imagesImpl, imagesImpl.size_address<ULONG>()));

    if (imagesImpl.size() > 0)
    {
        auto converted = wil::make_unique_cotaskmem_nothrow<WSLCCompatDeletedImageInformation[]>(imagesImpl.size());
        RETURN_IF_NULL_ALLOC(converted);

        for (size_t index = 0; index < imagesImpl.size(); index++)
        {
            converted[index] = apicompat::Convert(imagesImpl[index]);
        }

        *DeletedImages = converted.release();
    }

    *Count = static_cast<ULONG>(imagesImpl.size());
    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::TagImage(const WSLCCompatTagImageOptions* Options)
try
{
    RETURN_HR_IF_NULL(E_POINTER, Options);

    const auto options = apicompat::Convert(*Options);
    return TagImage(&options);
}
CATCH_RETURN();

HRESULT WSLCSession::PushImage(LPCSTR Image, LPCSTR RegistryAuthenticationInformation, IWSLCCompatProgressCallback* ProgressCallback, IWSLCCompatWarningCallback* WarningCallback)
{
    const auto progress = apicompat::Convert(ProgressCallback);
    const auto warning = apicompat::Convert(WarningCallback);

    return PushImage(Image, RegistryAuthenticationInformation, FALSE, progress.Get(), warning.Get());
}

HRESULT WSLCSession::CreateContainer(const WSLCCompatContainerOptions* Options, IWSLCCompatWarningCallback* WarningCallback, IWSLCCompatContainer** Container)
try
{
    RETURN_HR_IF_NULL(E_POINTER, Container);
    *Container = nullptr;
    RETURN_HR_IF_NULL(E_POINTER, Options);

    const auto warning = apicompat::Convert(WarningCallback);
    const auto options = apicompat::Convert(*Options);

    Microsoft::WRL::ComPtr<IWSLCContainer> container;
    RETURN_IF_FAILED(CreateContainer(options.Get(), warning.Get(), &container));
    RETURN_HR_IF_NULL(E_UNEXPECTED, container);

    return container.CopyTo(Container);
}
CATCH_RETURN();

HRESULT WSLCSession::CreateContainer2(const WSLCCompatContainerOptions2* Options, IWSLCCompatWarningCallback* WarningCallback, IWSLCCompatContainer** Container)
try
{
    RETURN_HR_IF_NULL(E_POINTER, Container);
    *Container = nullptr;
    RETURN_HR_IF_NULL(E_POINTER, Options);

    const auto warning = apicompat::Convert(WarningCallback);
    const auto options = apicompat::Convert(*Options);

    Microsoft::WRL::ComPtr<IWSLCContainer> container;
    RETURN_IF_FAILED(CreateContainer(options.Get(), warning.Get(), &container));
    RETURN_HR_IF_NULL(E_UNEXPECTED, container);

    return container.CopyTo(Container);
}
CATCH_RETURN();

HRESULT WSLCSession::OpenContainer(LPCSTR NameOrId, IWSLCCompatContainer** Container)
try
{
    RETURN_HR_IF_NULL(E_POINTER, NameOrId);
    RETURN_HR_IF_NULL(E_POINTER, Container);
    *Container = nullptr;

    Microsoft::WRL::ComPtr<IWSLCContainer> container;
    RETURN_IF_FAILED(OpenContainer(NameOrId, &container));
    RETURN_HR_IF_NULL(E_UNEXPECTED, container);

    return container.CopyTo(Container);
}
CATCH_RETURN();

HRESULT WSLCSession::CreateVolume(const WSLCCompatVolumeOptions* Options, WSLCCompatVolumeInformation* VolumeInfo)
try
{
    RETURN_HR_IF_NULL(E_POINTER, Options);

    const auto options = apicompat::Convert(*Options);

    WSLCVolumeInformation info{};
    WSLCVolumeInformation* internalInfo = (VolumeInfo != nullptr) ? &info : nullptr;
    RETURN_IF_FAILED(CreateVolume(options.Get(), internalInfo));

    if (VolumeInfo != nullptr)
    {
        *VolumeInfo = apicompat::Convert(info);
    }

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::RegisterCrashDumpCallback(IWSLCCompatCrashDumpCallback* Callback, IUnknown** Subscription)
{
    const auto callback = apicompat::Convert(Callback);

    return RegisterCrashDumpCallback(callback.Get(), Subscription);
}

HRESULT WSLCSession::ListNetworks(LPSTR* Output)
{
    return ListNetworks(nullptr, 0, Output);
}

HRESULT WSLCSession::CreateNetwork(LPCSTR Options, IWSLCCompatWarningCallback* WarningCallback, LPSTR* Network)
try
{
    RETURN_HR_IF_NULL(E_POINTER, Options);
    RETURN_HR_IF_NULL(E_POINTER, Network);
    *Network = nullptr;

    const auto warning = apicompat::Convert(WarningCallback);
    WSLCExecutionContext context(this, warning.Get());

    const auto createOptions = wsl::shared::FromJson<wslc_schema::CreateNetworkOptions>(Options);

    WSLCNetworkOptions options{};
    options.Name = createOptions.Name.c_str();
    options.Internal = createOptions.Internal;
    options.EnableIPv6 = createOptions.EnableIPv6;
    options.Subnet = createOptions.Subnet.has_value() ? createOptions.Subnet->c_str() : nullptr;
    options.Gateway = createOptions.Gateway.has_value() ? createOptions.Gateway->c_str() : nullptr;

    CreateNetworkImpl(options, Network);

    return S_OK;
}
CATCH_RETURN();

MultiHandleWait WSLCSession::CreateIOContext(HANDLE CancelHandle)
{
    io::MultiHandleWait io;

    // Cancel with E_ABORT if the session is terminating.
    io.AddHandle(
        std::make_unique<io::EventHandle>(
            m_sessionTerminatingEvent.get(), [this]() { THROW_HR_MSG(E_ABORT, "Session %lu is terminating", m_id); }),
        io::MultiHandleWait::NeedNotComplete);

    auto callerProcess = wslutil::OpenCallingProcess(SYNCHRONIZE);

    // Background operations, including automatic restarts, have no COM caller process.
    if (callerProcess)
    {
        io.AddHandle(
            std::make_unique<io::EventHandle>(
                std::move(callerProcess), [this]() { THROW_HR_MSG(E_ABORT, "Client process has exited"); }),
            io::MultiHandleWait::NeedNotComplete);
    }

    if (CancelHandle != nullptr)
    {
        io.AddHandle(
            std::make_unique<io::EventHandle>(CancelHandle, []() { THROW_HR_MSG(E_ABORT, "Cancellation handle was signaled"); }),
            io::MultiHandleWait::NeedNotComplete);
    }

    return io;
}

UserHandle WSLCSession::OpenUserHandle(WSLCHandle Handle)
{
    std::lock_guard lock(m_userHandlesLock);

    // Don't allow new handles to be added to the list if the session is terminating.
    // N.B. This check must happen under m_userHandlesLock to synchronize with Terminate().

    THROW_HR_IF_MSG(
        E_ABORT, m_sessionTerminatingEvent.is_signaled(), "Refusing to open a user handle while the session is terminating.");

    auto userHandle = common::wslutil::FromCOMInputHandle(Handle);

    m_userHandles.emplace_back(userHandle);

    return UserHandle{*this, userHandle};
}

void WSLCSession::ReleaseUserHandle(HANDLE Handle)
{
    std::lock_guard lock(m_userHandlesLock);

    auto it = std::ranges::find(m_userHandles, Handle);
    WI_ASSERT(it != m_userHandles.end());

    m_userHandles.erase(it);
}

void WSLCSession::CancelUserHandleIO()
{
    for (auto handle : m_userHandles)
    {
        // Cancel all IO on the handle.
        // N.B. This only cancels IO happening in this process.
        if (!CancelIoEx(handle, nullptr))
        {
            LOG_LAST_ERROR_IF(GetLastError() != ERROR_NOT_FOUND);
        }
    }
}

UserCOMCallback WSLCSession::RegisterUserCOMCallback()
{
    std::lock_guard lock(m_userCOMCallbacksLock);

    // Don't allow new COM calls if the session is terminating.
    // N.B. This check must happen under m_userCOMCallbacksLock to synchronize with Terminate().
    THROW_HR_IF_MSG(E_ABORT, m_terminating.load(), "Refusing to make a COM callback while the session is terminating.");

    THROW_IF_FAILED(CoEnableCallCancellation(nullptr));

    auto threadId = GetCurrentThreadId();
    auto it = m_userCOMCallbackThreads.find(threadId);
    WI_VERIFY(it == m_userCOMCallbackThreads.end() || it->second > 0);

    if (it == m_userCOMCallbackThreads.end())
    {
        m_userCOMCallbackThreads.insert({threadId, 1});
    }
    else
    {
        it->second++;
    }

    return UserCOMCallback{*this};
}

void WSLCSession::UnregisterUserCOMCallback(DWORD ThreadId)
{
    std::lock_guard lock(m_userCOMCallbacksLock);

    auto it = m_userCOMCallbackThreads.find(ThreadId);
    WI_VERIFY(it != m_userCOMCallbackThreads.end() && it->second > 0);

    if (it->second > 1)
    {
        it->second--;
    }
    else
    {
        m_userCOMCallbackThreads.erase(it);
    }
}

void WSLCSession::CancelUserCOMCallbacks()
{
    for (auto threadId : std::views::keys(m_userCOMCallbackThreads))
    {
        LOG_IF_FAILED(CoCancelCall(threadId, 0));
    }
}

void WSLCSession::OnContainerDeleted(const WSLCContainerImpl* Container)
{
    // N.B. Invoked only from WSLCContainer::DeleteImpl, which already holds a VmLease (the shared
    // session lock). The lease prevents a concurrent idle teardown from clearing m_containers,
    // so this only needs m_containersLock. It must NOT re-acquire the shared session lock here:
    // doing so while the idle worker is queued for the exclusive lock would deadlock (recursive
    // shared acquire behind a pending writer).
    std::lock_guard containersLock(m_containersLock);

    // N.B. once a container transitions to a 'Deleted' state, a call to ListContainers() can remove it from m_containers.
    // Therefore it's possible that the container is already removed when the callback from Delete() is invoked.
    m_containers.erase(Container->ID());
}

HRESULT WSLCSession::GetState(_Out_ WSLCSessionState* State)
{
    RETURN_HR_IF_NULL(E_POINTER, State);

    *State = m_sessionTerminatedEvent.is_signaled() ? WSLCSessionStateTerminated : WSLCSessionStateRunning;
    return S_OK;
}

HRESULT WSLCSession::GetTerminationEvent(_Out_ HANDLE* Event)
try
{
    RETURN_HR_IF(E_POINTER, Event == nullptr);

    *Event = nullptr;

    // Duplicate the "terminated" event. The caller owns the returned handle, which stays valid even after the session is released.
    *Event = wsl::windows::common::wslutil::DuplicateHandle(m_sessionTerminatedEvent.get(), SYNCHRONIZE);

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::GetTerminationReason(_Out_ WSLCVirtualMachineTerminationReason* Reason, _Out_ LPWSTR* Details)
try
{
    RETURN_HR_IF(E_POINTER, Reason == nullptr || Details == nullptr);

    *Reason = WSLCVirtualMachineTerminationReasonUnknown;
    *Details = nullptr;

    // m_terminationReason/m_terminationDetails are written once before m_sessionTerminatedEvent is
    // signaled and never modified afterward, so observing the signaled event safely publishes them.
    RETURN_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_sessionTerminatedEvent.is_signaled());

    *Reason = m_terminationReason;
    *Details = wil::make_cotaskmem_string(m_terminationDetails.c_str()).release();

    return S_OK;
}
CATCH_RETURN();

HRESULT WSLCSession::GetEvents(LONGLONG SinceTime, LONGLONG UntilTime, const WSLCFilter* Filters, ULONG FiltersCount, IWSLCEventStream** Stream)
try
{
    WSLCExecutionContext context(this);

    RETURN_HR_IF_NULL(E_POINTER, Stream);

    *Stream = nullptr;

    auto filters = wsl::windows::common::wslutil::ParseKeyMultiValuePairs(Filters, FiltersCount);
    auto stream = m_eventStore.CreateStream(Microsoft::WRL::ComPtr<IWSLCSession>{this}, SinceTime, UntilTime, std::move(filters));

    *Stream = stream.Detach();
    return S_OK;
}
CATCH_RETURN();

void WSLCSession::RecoverExistingContainers()
{
    WI_ASSERT(m_runtime.HasDocker());
    WI_ASSERT(m_runtime.HasEvents());
    WI_ASSERT(m_runtime.HasVm());

    auto containers = m_runtime.Docker().ListContainers(true); // all=true to include stopped containers

    std::vector<std::shared_ptr<WSLCContainerImpl>> sessionStartContainers;

    {
        std::lock_guard containersLock(m_containersLock);
        const bool sessionStart = !std::exchange(m_sessionStartRecoveryDone, true);

        for (const auto& dockerContainer : containers)
        {
            // Keep existing wrappers and their client COM references in place, then re-register their
            // ports against the restarted VM.
            if (auto existing = m_containers.find(dockerContainer.Id); existing != m_containers.end())
            {
                // Isolate recovery failures to this container so one bad container cannot fail lazy start
                // for every client, mirroring the Open() failure path below.
                try
                {
                    existing->second->RecoverPorts(dockerContainer);
                }
                catch (...)
                {
                    LOG_CAUGHT_EXCEPTION_MSG("Failed to recover container state: %hs", dockerContainer.Id.c_str());
                    EMIT_USER_WARNING(
                        Localization::MessageWslcFailedToRecoverContainer(wsl::shared::string::MultiByteToWide(dockerContainer.Id)));
                }
                continue;
            }

            try
            {
                auto container = WSLCContainerImpl::Open(
                    dockerContainer, *this, m_runtime, m_pluginNotifier.get(), std::bind(&WSLCSession::OnContainerDeleted, this, std::placeholders::_1), m_eventStore);

                if (!container)
                {
                    continue;
                }

                if (sessionStart)
                {
                    sessionStartContainers.push_back(container);
                }

                auto [it, inserted] = m_containers.emplace(container->ID(), std::move(container));
                WI_ASSERT(inserted);
            }
            catch (...)
            {
                LOG_CAUGHT_EXCEPTION_MSG("Failed to recover container: %hs", dockerContainer.Id.c_str());
                EMIT_USER_WARNING(
                    Localization::MessageWslcFailedToRecoverContainer(wsl::shared::string::MultiByteToWide(dockerContainer.Id)));
            }
        }

        WSL_LOG(
            "ContainersRecovered",
            TraceLoggingValue(m_displayName.c_str(), "SessionName"),
            TraceLoggingValue(m_containers.size(), "ContainerCount"));
    }

    for (const auto& container : sessionStartContainers)
    {
        container->OnSessionStart();
    }
}

void WSLCSession::RecoverExistingNetworks()
{
    WI_ASSERT(m_runtime.HasDocker());
    WI_ASSERT(m_runtime.HasVm());

    auto networks = m_runtime.Docker().ListNetworks();

    std::lock_guard networksLock(m_networksLock);

    for (const auto& network : networks)
    {
        if (!network.Labels.contains(WSLCNetworkManagedLabel))
        {
            continue;
        }

        try
        {
            WI_ASSERT(!m_networks.contains(network.Name));

            NetworkEntry entry;
            entry.Id = network.Id;
            entry.Driver = network.Driver;
            entry.Scope = network.Scope;
            entry.Internal = network.Internal;
            entry.EnableIPv6 = network.EnableIPv6;
            entry.Labels = network.Labels;
            entry.Options = network.Options;
            entry.IPAM.Driver = network.IPAM.Driver;
            if (network.IPAM.Config)
            {
                auto& cfgs = entry.IPAM.Config.emplace();
                for (const auto& c : *network.IPAM.Config)
                {
                    cfgs.push_back({c.Subnet, c.Gateway, c.IPRange});
                }
            }

            auto [_, inserted] = m_networks.insert({network.Name, std::move(entry)});
            WI_VERIFY(inserted);
        }
        catch (...)
        {
            LOG_CAUGHT_EXCEPTION_MSG("Failed to recover network: %hs", network.Name.c_str());
            EMIT_USER_WARNING(Localization::MessageWslcFailedToRecoverNetwork(wsl::shared::string::MultiByteToWide(network.Name)));
        }
    }

    WSL_LOG(
        "NetworksRecovered",
        TraceLoggingValue(m_displayName.c_str(), "SessionName"),
        TraceLoggingValue(m_networks.size(), "NetworkCount"));
}

} // namespace wsl::windows::service::wslc
