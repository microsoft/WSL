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

    // A disconnected wrapper retains its terminal state; disconnection alone does not establish deletion.
    bool IsContainerDeleted(WSLCContainer& container)
    {
        WSLCContainerState state{};
        return SUCCEEDED(container.GetStateImpl(&state)) && state == WslcContainerStateDeleted;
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
    const auto observed = m_session.ObserveComposeProject(observation, cancellation);
    std::vector<std::string> services;
    auto containers = m_session.ResolveComposeContainers(observed, cancellation, &services);
    cancellation.Check();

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

    case WSLCComposeActionStart:
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), containers.empty());
        Start(containers, cancellation, progressReporter);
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

    case WSLCComposeActionDown:
        return {
            .AffectedContainers =
                Down(desiredProject, projectKey, containers, services, actionOptions.Value.Down, cancellation, progressReporter, primaryError),
        };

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

        if ((result == WSLC_E_CONTAINER_DELETED || result == RPC_E_DISCONNECTED) && IsContainerDeleted(*container.Get()))
        {
            continue;
        }

        RecordContainerFailure(result, firstFailure, primaryError);
    }

    THROW_IF_FAILED(firstFailure);
    return signaled;
}

std::vector<WSLCContainerEntry> ComposeReconciler::Down(
    const std::optional<ComposeSpec>& desiredProject,
    std::string_view projectKey,
    const std::vector<Microsoft::WRL::ComPtr<WSLCContainer>>& containers,
    const std::vector<std::string>& services,
    const WSLCComposeDownOptions& options,
    const ComposeCancellation& cancellation,
    const ComposeProgressReporter& progressReporter,
    std::optional<wsl::windows::common::Error>& primaryError)
{
    THROW_HR_IF(E_UNEXPECTED, containers.size() != services.size());

    // Containers whose service is absent from the documents are orphans, retained unless explicitly requested.
    std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> targets;
    targets.reserve(containers.size());
    for (size_t index = 0; index < containers.size(); ++index)
    {
        if (desiredProject.has_value() && !options.RemoveOrphans &&
            std::ranges::find(desiredProject->Containers, services[index], &ComposeContainerDefinition::ServiceName) ==
                desiredProject->Containers.end())
        {
            continue;
        }

        targets.emplace_back(containers[index]);
    }

    auto observed = ObserveContainers(targets);

    // Image references are collected before the containers that use them are removed.
    std::vector<std::string> images;
    switch (options.RemoveImages)
    {
    case WSLCComposeImageRemovalAll:
        if (desiredProject.has_value())
        {
            std::ranges::transform(desiredProject->Containers, std::back_inserter(images), &ComposeContainerDefinition::Image);
        }
        else
        {
            std::ranges::transform(
                observed, std::back_inserter(images), [](const WSLCContainerEntry& entry) { return std::string{entry.Image}; });
        }

        std::ranges::sort(images);
        images.erase(std::ranges::unique(images).begin(), images.end());
        break;

    case WSLCComposeImageRemovalLocal:
        // Compose projects do not build images, so no project-local images exist.
    case WSLCComposeImageRemovalNone:
        break;

    default:
        THROW_HR(E_INVALIDARG);
    }

    const auto deleteFlags = WSLCDeleteFlagsForce | (options.RemoveVolumes ? WSLCDeleteFlagsDeleteVolumes : WSLCDeleteFlagsNone);
    std::vector<WSLCContainerEntry> result;
    result.reserve(targets.size());

    // Attempt the remaining containers while retaining the first container failure.
    HRESULT firstFailure = S_OK;
    const HRESULT operationResult = wil::ResultFromException([&]() {
        for (size_t index = 0; index < targets.size(); ++index)
        {
            cancellation.Check();
            const auto& container = targets[index];
            if (progressReporter)
            {
                progressReporter("stop", observed[index].Name, index + 1, targets.size(), "container");
                cancellation.Check();
            }

            HRESULT containerResult = container->StopImpl(WSLCSignalNone, options.TimeoutSeconds);
            if (SUCCEEDED(containerResult) || containerResult == WSLC_E_CONTAINER_NOT_RUNNING)
            {
                if (progressReporter)
                {
                    progressReporter("remove", observed[index].Name, index + 1, targets.size(), "container");
                    cancellation.Check();
                }

                containerResult = container->DeleteImpl(deleteFlags);
            }

            // Auto-remove containers delete themselves when stopped, and a concurrent removal can win the race with stopping.
            if ((containerResult == WSLC_E_CONTAINER_DELETED || containerResult == RPC_E_DISCONNECTED) &&
                IsContainerDeleted(*container.Get()))
            {
                containerResult = S_OK;
            }

            if (FAILED(containerResult))
            {
                RecordContainerFailure(containerResult, firstFailure, primaryError);
                continue;
            }

            observed[index].State = WslcContainerStateDeleted;
            result.emplace_back(observed[index]);
        }
    });

    THROW_IF_FAILED(firstFailure);
    THROW_IF_FAILED(operationResult);

    cancellation.Check();
    if (m_session.HasComposeNetwork(projectKey))
    {
        const auto networkName = ComposeNormalizer::DefaultNetworkName(projectKey);
        if (progressReporter)
        {
            progressReporter("remove", networkName, 1, 1, "network");
            cancellation.Check();
        }

        // Retained orphan containers can keep the network in use, and a concurrent removal leaves nothing to remove.
        const HRESULT networkResult = m_session.DeleteNetworkImpl(networkName.c_str(), projectKey);
        THROW_HR_IF(networkResult, FAILED(networkResult) && networkResult != WSLC_E_NETWORK_NOT_FOUND && networkResult != HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION));
    }

    std::vector<std::string> existingImages;
    for (const auto& image : images)
    {
        cancellation.Check();
        if (m_session.HasImage(image))
        {
            existingImages.emplace_back(image);
        }
    }

    for (size_t index = 0; index < existingImages.size(); ++index)
    {
        cancellation.Check();
        const auto& image = existingImages[index];
        if (progressReporter)
        {
            progressReporter("remove", image, index + 1, existingImages.size(), "image");
            cancellation.Check();
        }

        WSLCDeleteImageOptions deleteOptions{};
        deleteOptions.Image = image.c_str();
        deleteOptions.Flags = WSLCDeleteImageFlagsNone;
        wil::unique_cotaskmem_array_ptr<WSLCDeletedImageInformation> deletedImages;
        const HRESULT imageResult = m_session.DeleteImageImpl(&deleteOptions, &deletedImages, deletedImages.size_address<ULONG>());
        // Images used by other containers are retained, and a concurrent removal leaves nothing to remove.
        THROW_HR_IF(imageResult, FAILED(imageResult) && imageResult != WSLC_E_IMAGE_NOT_FOUND && imageResult != HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION));
    }

    return result;
}

} // namespace wsl::windows::service::wslc
