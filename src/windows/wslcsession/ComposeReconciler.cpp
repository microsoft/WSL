// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "ComposeReconciler.h"
#include "ComposeNormalizer.h"
#include "ComposePlanner.h"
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

ComposeExecutionResult ComposeReconciler::Execute(
    WSLCComposeAction action,
    const std::optional<ComposeSpec>& desiredProject,
    std::string_view projectKey,
    const WSLCComposeActionOptions& actionOptions,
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
    auto activity = m_session.CreateActivityToken();
    auto observation = ComposeObservationRequest::ForAction(action, projectKey);
    if (observation.Scope == ComposeObservationScope::Project)
    {
        THROW_HR_IF(E_INVALIDARG, !desiredProject);
        observation.ExpectedResources.push_back(
            {{.ProjectName = observation.ProjectName, .Kind = ComposeResourceKind::Network, .LogicalName = "default"},
             ComposeNormalizer::DefaultNetworkName(projectKey)});
        for (const auto& container : desiredProject->Containers)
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
    std::optional<ComposePlan> existingPlan;
    if (action == WSLCComposeActionStart)
    {
        existingPlan = ComposePlanner::Start(observed);
    }
    else if ((action == WSLCComposeActionUp || action == WSLCComposeActionCreate) && !observed.Containers.empty())
    {
        THROW_HR_IF(E_INVALIDARG, !desiredProject);
        if (const auto images = m_session.FindComposeImageIds(*desiredProject, cancellation))
        {
            auto plan = ComposePlanner::Build(
                action == WSLCComposeActionUp ? ComposePlanScope::CreateStart : ComposePlanScope::Create, *desiredProject, *images, observed);
            if (std::ranges::all_of(plan.Nodes, [](const auto& node) {
                    return std::holds_alternative<std::string>(node.Target) &&
                           (node.Operation == ComposePlanOperation::StartContainer || node.Operation == ComposePlanOperation::StopContainer ||
                            node.Operation == ComposePlanOperation::RemoveContainer);
                }))
            {
                std::erase_if(observed.Containers, [&](const auto& container) {
                    return std::ranges::binary_search(plan.Orphans, container.Key);
                });
                existingPlan = std::move(plan);
            }
        }
        THROW_HR_IF(
            HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED),
            !existingPlan &&
                std::ranges::adjacent_find(observed.Containers, {}, &ComposeObservedContainer::Key) != observed.Containers.end());
    }

    auto containers = m_session.ResolveComposeContainers(observed, cancellation);
    cancellation.Check();

    if (existingPlan)
    {
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_RETRY), containers.size() != observed.Containers.size());
        ExecuteExistingPlan(*existingPlan, containers, cancellation, progressReporter);
        return {.AffectedContainers = ObserveContainers(containers), .Containers = std::move(containers)};
    }

    switch (action)
    {
    case WSLCComposeActionCreate:
        THROW_HR_IF(E_INVALIDARG, !desiredProject.has_value());
        // Create reuses a nonempty discovered set as the project's existing resources.
        if (containers.empty())
        {
            containers = Create(*desiredProject, cancellation, progressReporter);
        }
        break;

    case WSLCComposeActionUp:
        THROW_HR_IF(E_INVALIDARG, !desiredProject.has_value());
        containers = Up(*desiredProject, std::move(containers), cancellation, progressReporter);
        break;

    case WSLCComposeActionAttach:
        // Stream handoff follows final observation and release of the project lock.
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), containers.empty());
        break;

    case WSLCComposeActionStop:
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), containers.empty() && !actionOptions.Value.Stop.AllowEmptyProject);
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
    case WSLCComposeActionStart:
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

std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> ComposeReconciler::Create(
    const ComposeSpec& project, const ComposeCancellation& cancellation, const ComposeProgressReporter& progressReporter)
{
    return m_session.CreateComposeContainers(project, cancellation, progressReporter);
}

std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> ComposeReconciler::Up(
    const ComposeSpec& project,
    std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> containers,
    const ComposeCancellation& cancellation,
    const ComposeProgressReporter& progressReporter)
{
    // Up removes current containers before creating replacements. CreateComposeContainers deletes the default network,
    // so failures can leave the project partially or fully absent.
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
    auto result = m_session.CreateComposeContainers(project, cancellation, progressReporter);
    Start(result, cancellation, progressReporter);
    return result;
}

void ComposeReconciler::ExecuteExistingPlan(
    const ComposePlan& plan,
    std::vector<Microsoft::WRL::ComPtr<WSLCContainer>>& containers,
    const ComposeCancellation& cancellation,
    const ComposeProgressReporter& progressReporter)
{
    if (plan.Nodes.empty())
    {
        return;
    }

    std::map<std::string, Microsoft::WRL::ComPtr<WSLCContainer>> byId;
    for (const auto& container : containers)
    {
        WSLCContainerId id{};
        THROW_IF_FAILED(container->GetIdImpl(id));
        byId.emplace(id, container);
    }

    size_t started{};
    const auto starts = std::ranges::count(plan.Nodes, ComposePlanOperation::StartContainer, &ComposePlanNode::Operation);
    for (const auto& node : plan.Nodes)
    {
        const auto target = byId.find(std::get<std::string>(node.Target));
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_RETRY), target == byId.end());
        cancellation.Check();
        const auto& container = target->second;
        switch (node.Operation)
        {
        case ComposePlanOperation::StartContainer:
            ReportContainerProgress(progressReporter, cancellation, "start", *container.Get(), started++, starts);
            THROW_IF_FAILED_EXCEPT(container->StartImpl(WSLCContainerStartFlagsNone, nullptr), WSLC_E_CONTAINER_IS_RUNNING);
            break;
        case ComposePlanOperation::StopContainer:
            ReportContainerProgress(progressReporter, cancellation, "stop", *container.Get(), 0, 1);
            THROW_IF_FAILED_EXCEPT(container->StopImpl(WSLCSignalNone, WSLC_STOP_TIMEOUT_DEFAULT), WSLC_E_CONTAINER_NOT_RUNNING);
            break;
        case ComposePlanOperation::RemoveContainer:
            ReportContainerProgress(progressReporter, cancellation, "remove", *container.Get(), 0, 1);
            THROW_IF_FAILED(container->DeleteImpl(WSLCDeleteFlagsNone));
            std::erase_if(containers, [&](const auto& entry) { return entry.Get() == container.Get(); });
            break;
        default:
            THROW_HR(E_UNEXPECTED);
        }
    }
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
    LONG timeout,
    const ComposeCancellation& cancellation,
    const ComposeProgressReporter& progressReporter,
    std::optional<wsl::windows::common::Error>& primaryError)
{
    // An empty project never reaches the per-container validation.
    THROW_HR_IF(E_INVALIDARG, timeout < 0 && timeout != WSLC_STOP_TIMEOUT_NONE && timeout != WSLC_STOP_TIMEOUT_DEFAULT);

    // Attempt the remaining stops while retaining the first container failure.
    HRESULT firstFailure = S_OK;
    const HRESULT operationResult = wil::ResultFromException([&]() {
        for (size_t index = 0; index < containers.size(); ++index)
        {
            cancellation.Check();
            const auto& container = containers[index];
            ReportContainerProgress(progressReporter, cancellation, "stop", *container.Get(), index, containers.size());

            const HRESULT result = container->StopImpl(WSLCSignalNone, timeout);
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
