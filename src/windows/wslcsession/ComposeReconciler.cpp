// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "ComposeReconciler.h"
#include "WSLCSession.h"

namespace wsl::windows::service::wslc {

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
    auto discovered = m_session.DiscoverComposeContainers(projectKey);
    cancellation.Check();

    // Document-backed selections are validated against the normalized model before execution. Only Start validates
    // project-key selections against discovered service labels; other project-key actions select nothing for an
    // unknown name, so a service removed from the model can still be stopped or removed.
    const bool projectEmpty = discovered.empty();
    if (action == WSLCComposeActionStart && !desiredProject.has_value() && !services.empty() && !projectEmpty)
    {
        std::vector<std::string_view> discoveredServices;
        discoveredServices.reserve(discovered.size());
        std::ranges::transform(
            discovered, std::back_inserter(discoveredServices), [](const auto& entry) { return std::string_view{entry.Service}; });
        ValidateComposeServiceSelection(services, discoveredServices);
    }

    const auto isSelected = [&](std::string_view service) {
        return services.empty() || std::ranges::find(services, service) != services.end();
    };

    // Discovery order is retained so results and progress keep resource-identity order.
    std::vector<Microsoft::WRL::ComPtr<WSLCContainer>> containers;
    containers.reserve(discovered.size());
    bool otherServicesRemain = false;
    for (auto& entry : discovered)
    {
        if (isSelected(entry.Service))
        {
            containers.emplace_back(std::move(entry.Container));
        }
        else
        {
            otherServicesRemain = true;
        }
    }

    std::optional<ComposeSpec> selectedProject;
    if (desiredProject.has_value() && !services.empty())
    {
        selectedProject = *desiredProject;
        std::erase_if(selectedProject->Containers, [&](const auto& definition) { return !isSelected(definition.ServiceName); });
    }
    const auto& project = selectedProject.has_value() ? selectedProject : desiredProject;

    switch (action)
    {
    case WSLCComposeActionCreate:
        THROW_HR_IF(E_INVALIDARG, !project.has_value());
        // Create reuses a nonempty discovered set as the selected services' existing resources.
        if (containers.empty())
        {
            containers = m_session.CreateComposeContainers(*project, otherServicesRemain, cancellation, progressReporter);
        }
        break;

    case WSLCComposeActionUp:
        THROW_HR_IF(E_INVALIDARG, !project.has_value());
        containers = Up(*project, std::move(containers), otherServicesRemain, cancellation, progressReporter);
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
            if (progressReporter)
            {
                wil::unique_cotaskmem_ansistring name;
                THROW_IF_FAILED(container->GetNameImpl(&name));
                progressReporter("stop", name.get(), index + 1, containers.size(), "container");
                cancellation.Check();
            }

            const HRESULT result = container->StopImpl(WSLCSignalNone, static_cast<LONG>(timeout));
            // Docker Compose stop accepts containers that are already stopped.
            if (FAILED(result) && result != WSLC_E_CONTAINER_NOT_RUNNING && SUCCEEDED(firstFailure))
            {
                firstFailure = result;
                const auto* context = wsl::windows::common::ExecutionContext::Current();
                if (context != nullptr && context->ReportedError().has_value() && context->ReportedError()->Code == result)
                {
                    // Later stops can update the thread's error context; retain the first failure's details.
                    LOG_IF_FAILED(wil::ResultFromException([&]() { primaryError = context->ReportedError(); }));
                }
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

} // namespace wsl::windows::service::wslc
