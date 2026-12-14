// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "ComposeReconciler.h"
#include "ComposeNormalizer.h"
#include "WSLCSession.h"

namespace wsl::windows::service::wslc {

namespace {

    // Retains the first container failure and its reported error details while later containers are still attempted.
    void RecordContainerFailure(HRESULT result, HRESULT& firstFailure, std::optional<wsl::windows::common::Error>& primaryError)
    {
        if (SUCCEEDED(result) || FAILED(firstFailure))
        {
            return;
        }

        firstFailure = result;
        const auto* context = wsl::windows::common::ExecutionContext::Current();
        if (context != nullptr && context->ReportedError().has_value() && context->ReportedError()->Code == result)
        {
            // Later operations can update the thread's error context; retain the first failure's details.
            LOG_IF_FAILED(wil::ResultFromException([&]() { primaryError = context->ReportedError(); }));
        }
    }

    void ReportContainerProgress(
        const ComposeProgressReporter& progressReporter,
        const ComposeCancellation& cancellation,
        std::string_view operation,
        WSLCContainer& container,
        size_t index,
        size_t total)
    {
        if (!progressReporter)
        {
            return;
        }

        wil::unique_cotaskmem_ansistring name;
        THROW_IF_FAILED(container.GetNameImpl(&name));
        progressReporter(operation, name.get(), index + 1, total, "container");
        cancellation.Check();
    }

} // namespace

ComposeReconciler::ComposeReconciler(WSLCSession& session) noexcept : m_session(session)
{
}

void ValidateComposeServiceSelection(const std::vector<std::string>& services, const std::vector<std::string_view>& knownServices)
{
    for (const auto& service : services)
    {
        THROW_HR_WITH_USER_ERROR_IF(
            E_INVALIDARG,
            wsl::shared::Localization::MessageWslcComposeNoSuchService(service.c_str()),
            std::ranges::find(knownServices, std::string_view{service}) == knownServices.end());
    }
}

ComposeExecutionResult ComposeReconciler::Execute(
    WSLCComposeAction action,
    const std::optional<ComposeSpec>& desiredProject,
    std::string_view projectKey,
    const WSLCComposeActionOptions& actionOptions,
    const std::vector<std::string>& services,
    const ComposeCancellation& cancellation,
    const ComposeProgressReporter& progressReporter,
    std::optional<wsl::windows::common::Error>& primaryError)
{
    cancellation.Check();
    auto projectLockEntry = ResolveProjectLock(projectKey);
    auto projectLock = cancellation.AcquireMutex(projectLockEntry->Lock.get());
    // Kernel mutexes are recursive; nested execution must not interleave project mutations.
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_BUSY), projectLockEntry->Active);
    projectLockEntry->Active = true;
    auto clearActive = wil::scope_exit([&]() { projectLockEntry->Active = false; });
    const auto isSelected = [&](std::string_view service) {
        return services.empty() || std::ranges::find(services, service) != services.end();
    };

    std::optional<ComposeSpec> selectedProject;
    if (desiredProject.has_value() && !services.empty())
    {
        selectedProject = *desiredProject;
        std::erase_if(selectedProject->Containers, [&](const auto& definition) { return !isSelected(definition.ServiceName); });
    }
    const auto& project = selectedProject.has_value() ? selectedProject : desiredProject;

    auto activity = m_session.CreateActivityToken();
    auto observation = ComposeObservationRequest::ForAction(action, projectKey);
    if (observation.Scope == ComposeObservationScope::Project)
    {
        THROW_HR_IF(E_INVALIDARG, !project);
        observation.ExpectedResources.push_back(
            {{.ProjectName = observation.ProjectName, .Kind = ComposeResourceKind::Network, .LogicalName = "default"},
             ComposeNormalizer::DefaultNetworkName(projectKey)});
        for (const auto& container : project->Containers)
        {
            observation.ExpectedResources.push_back(
                {{.ProjectName = observation.ProjectName, .Kind = ComposeResourceKind::Container, .LogicalName = container.ServiceName, .ContainerNumber = 1},
                 container.Name});
            for (const auto& volume : container.Volumes)
            {
                if (!volume.HostPath)
                {
                    observation.ReferencedVolumes.insert(volume.Name);
                }
            }
        }
    }
    auto observed = m_session.ObserveComposeProject(observation, cancellation);
    cancellation.Check();

    // Document-backed selections are validated against the normalized model before execution. Only Start validates
    // project-key selections against observed service labels; other project-key actions select nothing for an
    // unknown name, so a service removed from the model can still be stopped or removed.
    const bool projectEmpty = observed.Containers.empty();
    if (action == WSLCComposeActionStart && !desiredProject.has_value() && !services.empty() && !projectEmpty)
    {
        std::vector<std::string_view> observedServices;
        observedServices.reserve(observed.Containers.size());
        std::ranges::transform(observed.Containers, std::back_inserter(observedServices), [](const auto& entry) {
            return std::string_view{entry.Key.LogicalName};
        });
        ValidateComposeServiceSelection(services, observedServices);
    }

    // Containers outside the selection keep using the default network, so Create and Up must not replace it.
    const auto isObservedSelected = [&](const ComposeObservedContainer& entry) { return isSelected(entry.Key.LogicalName); };
    const bool otherServicesRemain = !std::ranges::all_of(observed.Containers, isObservedSelected);
    std::erase_if(observed.Containers, std::not_fn(isObservedSelected));
    const ComposeResourceKey defaultNetworkKey{
        .ProjectName = observed.ProjectName, .Kind = ComposeResourceKind::Network, .LogicalName = "default"};
    const bool reuseNetwork = otherServicesRemain && std::ranges::find(observed.Networks, defaultNetworkKey, &ComposeObservedNetwork::Key) !=
                                                         observed.Networks.end();

    // Container creation resolves networks from the session cache, which omits labeled networks created outside the
    // session. Cache a reused network before Up removes any containers.
    if (reuseNetwork && (action == WSLCComposeActionCreate || action == WSLCComposeActionUp))
    {
        m_session.CacheNetwork(ComposeNormalizer::DefaultNetworkName(projectKey));
    }

    // Observation order is retained so results and progress keep resource-identity order.
    auto containers = m_session.ResolveComposeContainers(observed, cancellation);
    cancellation.Check();

    switch (action)
    {
    case WSLCComposeActionCreate:
        THROW_HR_IF(E_INVALIDARG, !project.has_value());
        // Create reuses a nonempty discovered set as the selected services' existing resources.
        if (containers.empty())
        {
            containers = m_session.CreateComposeContainers(*project, reuseNetwork, cancellation, progressReporter);
        }
        break;

    case WSLCComposeActionUp:
        THROW_HR_IF(E_INVALIDARG, !project.has_value());
        containers = Up(*project, std::move(containers), reuseNetwork, cancellation, progressReporter);
        break;

    case WSLCComposeActionStart:
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), containers.empty());
        Start(containers, cancellation, progressReporter);
        break;

    case WSLCComposeActionAttach:
    {
        // Stream handoff follows final observation and release of the project lock.
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), containers.empty() && services.empty());
        auto affectedContainers = ObserveContainers(containers);
        const bool anyRunning =
            std::ranges::any_of(affectedContainers, [](const auto& entry) { return entry.State == WslcContainerStateRunning; });
        THROW_HR_WITH_USER_ERROR_IF(
            WSLC_E_CONTAINER_NOT_RUNNING,
            wsl::shared::Localization::MessageWslcComposeServiceNotRunning(services.front().c_str()),
            !services.empty() && !anyRunning);

        return {
            .AffectedContainers = std::move(affectedContainers),
            .Containers = std::move(containers),
        };
    }

    case WSLCComposeActionStop:
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), projectEmpty && !actionOptions.Value.Stop.AllowEmptyProject);
        Stop(containers, actionOptions.Value.Stop.TimeoutSeconds, cancellation, progressReporter, primaryError);
        break;

    case WSLCComposeActionRemove:
        return {
            .AffectedContainers = Remove(containers, cancellation, progressReporter),
        };

    case WSLCComposeActionKill:
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), containers.empty());
        containers = Kill(containers, actionOptions.Value.Kill.Signal, cancellation, progressReporter, primaryError);
        break;

    case WSLCComposeActionValidate:
    default:
        THROW_HR(E_INVALIDARG);
    }

    return {
        .AffectedContainers = ObserveContainers(containers),
        .Containers = std::move(containers),
    };
}

std::shared_ptr<ComposeReconciler::ProjectLock> ComposeReconciler::ResolveProjectLock(std::string_view projectKey)
{
    std::lock_guard projectLocksLock(m_projectLocksLock);
    // Holders and waiters retain the same entry; map-only entries are idle and reclaimable.
    std::erase_if(m_projectLocks, [](const auto& entry) { return entry.second.use_count() == 1; });

    const auto existing = m_projectLocks.find(std::string{projectKey});
    if (existing != m_projectLocks.end())
    {
        return existing->second;
    }

    auto projectLock = std::make_shared<ProjectLock>();
    const auto [entry, inserted] = m_projectLocks.emplace(std::string{projectKey}, projectLock);
    WI_ASSERT(inserted);
    return entry->second;
}

std::vector<WSLCContainerEntry> ComposeReconciler::ObserveContainers(const std::vector<Microsoft::WRL::ComPtr<WSLCContainer>>& containers)
{
    std::vector<WSLCContainerEntry> result;
    result.reserve(containers.size());
    for (const auto& container : containers)
    {
        WSLCContainerEntry entry{};
        wil::unique_cotaskmem_ansistring name;
        THROW_IF_FAILED(container->GetNameImpl(&name));
        THROW_IF_FAILED(container->GetIdImpl(entry.Id));
        THROW_IF_FAILED(container->GetStateImpl(&entry.State));
        THROW_HR_IF(E_UNEXPECTED, strcpy_s(entry.Name, name.get()) != 0);

        wil::unique_cotaskmem_ansistring image;
        THROW_IF_FAILED(container->GetImageImpl(&image));
        THROW_HR_IF(E_UNEXPECTED, strcpy_s(entry.Image, image.get()) != 0);
        result.emplace_back(entry);
    }

    return result;
}

std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> ComposeReconciler::Up(
    const ComposeSpec& project,
    std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> containers,
    bool reuseNetwork,
    const ComposeCancellation& cancellation,
    const ComposeProgressReporter& progressReporter)
{
    // Up removes the selected services' containers before creating replacements. Unless other services' containers
    // remain, CreateComposeContainers replaces the default network, so failures can leave the project partially or
    // fully absent.
    for (size_t index = 0; index < containers.size(); ++index)
    {
        cancellation.Check();
        const auto& container = containers[index];
        if (progressReporter)
        {
            wil::unique_cotaskmem_ansistring name;
            THROW_IF_FAILED(container->GetNameImpl(&name));
            progressReporter("remove", name.get(), index + 1, containers.size(), "container");
            cancellation.Check();
        }

        const HRESULT result = container->DeleteImpl(WSLCDeleteFlagsForce);
        if (result == RPC_E_DISCONNECTED)
        {
            // A disconnected wrapper retains its terminal state; disconnection alone does not establish deletion.
            WSLCContainerState state{};
            THROW_IF_FAILED(container->GetStateImpl(&state));
            THROW_HR_IF(result, state != WslcContainerStateDeleted);
        }
        THROW_IF_FAILED_EXCEPT(result, RPC_E_DISCONNECTED);
    }

    cancellation.Check();
    auto result = m_session.CreateComposeContainers(project, reuseNetwork, cancellation, progressReporter);
    Start(result, cancellation, progressReporter);
    return result;
}

void ComposeReconciler::Start(const std::vector<Microsoft::WRL::ComPtr<WSLCContainer>>& containers, const ComposeCancellation& cancellation, const ComposeProgressReporter& progressReporter)
{
    for (size_t index = 0; index < containers.size(); ++index)
    {
        cancellation.Check();
        const auto& container = containers[index];
        if (progressReporter)
        {
            wil::unique_cotaskmem_ansistring name;
            THROW_IF_FAILED(container->GetNameImpl(&name));
            progressReporter("start", name.get(), index + 1, containers.size(), "container");
            cancellation.Check();
        }

        const HRESULT result = container->StartImpl(WSLCContainerStartFlagsNone, nullptr);
        // Docker Compose start accepts containers that are already running.
        THROW_IF_FAILED_EXCEPT(result, WSLC_E_CONTAINER_IS_RUNNING);
    }
}

void ComposeReconciler::Stop(
    const std::vector<Microsoft::WRL::ComPtr<WSLCContainer>>& containers,
    ULONG timeout,
    const ComposeCancellation& cancellation,
    const ComposeProgressReporter& progressReporter,
    std::optional<wsl::windows::common::Error>& primaryError)
{
    THROW_HR_IF(E_INVALIDARG, timeout > LONG_MAX);

    // Attempt the remaining stops while retaining the first container failure.
    HRESULT firstFailure = S_OK;
    const HRESULT operationResult = wil::ResultFromException([&]() {
        for (size_t index = 0; index < containers.size(); ++index)
        {
            cancellation.Check();
            const auto& container = containers[index];
            ReportContainerProgress(progressReporter, cancellation, "stop", *container.Get(), index, containers.size());

            const HRESULT result = container->StopImpl(WSLCSignalNone, static_cast<LONG>(timeout));
            // Docker Compose stop accepts containers that are already stopped.
            if (result != WSLC_E_CONTAINER_NOT_RUNNING)
            {
                RecordContainerFailure(result, firstFailure, primaryError);
            }
        }
    });

    THROW_IF_FAILED(firstFailure);
    THROW_IF_FAILED(operationResult);
}

std::vector<WSLCContainerEntry> ComposeReconciler::Remove(
    const std::vector<Microsoft::WRL::ComPtr<WSLCContainer>>& containers, const ComposeCancellation& cancellation, const ComposeProgressReporter& progressReporter)
{
    std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> stoppedContainers;
    for (const auto& container : containers)
    {
        WSLCContainerState state{};
        THROW_IF_FAILED(container->GetStateImpl(&state));
        if (state == WslcContainerStateCreated || state == WslcContainerStateExited)
        {
            stoppedContainers.emplace_back(container);
        }
    }

    auto observed = ObserveContainers(stoppedContainers);
    std::vector<WSLCContainerEntry> result;
    result.reserve(stoppedContainers.size());
    for (size_t index = 0; index < stoppedContainers.size(); ++index)
    {
        cancellation.Check();
        const auto& container = stoppedContainers[index];
        if (progressReporter)
        {
            wil::unique_cotaskmem_ansistring name;
            THROW_IF_FAILED(container->GetNameImpl(&name));
            progressReporter("remove", name.get(), index + 1, stoppedContainers.size(), "container");
            cancellation.Check();
        }

        const HRESULT deleteResult = container->TryPruneImpl();
        if (deleteResult == S_FALSE)
        {
            continue;
        }

        if (deleteResult == RPC_E_DISCONNECTED)
        {
            WSLCContainerState state{};
            THROW_IF_FAILED(container->GetStateImpl(&state));
            THROW_HR_IF(deleteResult, state != WslcContainerStateDeleted);
        }
        THROW_IF_FAILED_EXCEPT(deleteResult, RPC_E_DISCONNECTED);
        observed[index].State = WslcContainerStateDeleted;
        result.emplace_back(observed[index]);
    }

    return result;
}

std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> ComposeReconciler::Kill(
    const std::vector<Microsoft::WRL::ComPtr<WSLCContainer>>& containers,
    WSLCSignal signal,
    const ComposeCancellation& cancellation,
    const ComposeProgressReporter& progressReporter,
    std::optional<wsl::windows::common::Error>& primaryError)
{
    // Only running containers are signaled.
    std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> running;
    for (const auto& container : containers)
    {
        WSLCContainerState state{};
        THROW_IF_FAILED(container->GetStateImpl(&state));
        if (state == WslcContainerStateRunning)
        {
            running.push_back(container);
        }
    }

    std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> signaled;
    HRESULT firstFailure = S_OK;
    for (size_t index = 0; index < running.size(); ++index)
    {
        cancellation.Check();
        const auto& container = running[index];
        ReportContainerProgress(progressReporter, cancellation, "kill", *container.Get(), index, running.size());

        const HRESULT result = container->KillImpl(signal);
        if (SUCCEEDED(result))
        {
            signaled.push_back(container);
            continue;
        }

        // A container can exit, or exit and be removed, between the state check and the signal.
        if (result == WSLC_E_CONTAINER_NOT_RUNNING)
        {
            continue;
        }

        if (result == WSLC_E_CONTAINER_DELETED || result == RPC_E_DISCONNECTED)
        {
            // A disconnected wrapper retains its terminal state; disconnection alone does not establish deletion.
            WSLCContainerState state{};
            if (SUCCEEDED(container->GetStateImpl(&state)) && state == WslcContainerStateDeleted)
            {
                continue;
            }
        }

        RecordContainerFailure(result, firstFailure, primaryError);
    }

    THROW_IF_FAILED(firstFailure);
    return signaled;
}

} // namespace wsl::windows::service::wslc
