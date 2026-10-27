/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ComposeService.cpp

Abstract:

    Implements minimal compose CLI operations.

--*/

#include "precomp.h"
#include "ComposeLabels.h"
#include "ComposeProgressCallback.h"
#include "ComposeService.h"
#include "ConsoleService.h"
#include <array>
#include <relay.hpp>
#include <thread>
#include <WSLCContainerEntry.h>
#include <WSLCProcessLauncher.h>

namespace wsl::windows::wslc::services {

namespace {

    constexpr ULONG c_defaultStopTimeoutSeconds = 10;

    std::string ReadComposeDocument(const std::filesystem::path& sourcePath)
    {
        std::ifstream stream{sourcePath, std::ios::binary};
        THROW_HR_WITH_USER_ERROR_IF(
            HRESULT_FROM_WIN32(ERROR_OPEN_FAILED), wsl::shared::Localization::MessageWslcComposeFileOpenFailed(sourcePath.wstring()), !stream);

        std::string content;
        std::array<char, 4096> buffer{};
        while (stream.read(buffer.data(), buffer.size()) || stream.gcount() > 0)
        {
            const auto bytesRead = gsl::narrow<size_t>(stream.gcount());
            THROW_HR_IF_MSG(
                HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE),
                bytesRead > ULONG_MAX - content.size(),
                "Compose document exceeds the maximum transport size: %ls",
                sourcePath.c_str());
            content.append(buffer.data(), bytesRead);
        }

        THROW_HR_WITH_USER_ERROR_IF(
            HRESULT_FROM_WIN32(ERROR_READ_FAULT),
            wsl::shared::Localization::MessageWslcComposeFileReadFailed(sourcePath.wstring()),
            stream.bad() || !stream.eof());
        THROW_HR_IF(E_INVALIDARG, content.empty());

        return content;
    }

    struct CapturedComposeDocuments
    {
        NON_COPYABLE(CapturedComposeDocuments);
        NON_MOVABLE(CapturedComposeDocuments);

        explicit CapturedComposeDocuments(const models::ComposeProjectFiles& project) :
            sourcePaths(project.Files), projectDirectory(project.ProjectDirectory), projectName(project.ProjectName)
        {
            THROW_HR_IF(E_INVALIDARG, sourcePaths.empty());

            // Capture document bytes and source context as the input snapshot for interpretation.
            contents.reserve(sourcePaths.size());
            for (const auto& sourcePath : sourcePaths)
            {
                contents.push_back(ReadComposeDocument(sourcePath));
            }

            // The document entries point into sourcePaths and contents, which are not modified after this point.
            documentEntries.resize(sourcePaths.size());
            for (size_t index = 0; index < sourcePaths.size(); ++index)
            {
                auto& document = documentEntries[index];
                document.SourcePath = sourcePaths[index].c_str();
                document.BaseDirectory = projectDirectory.c_str();
                document.Content = reinterpret_cast<const byte*>(contents[index].data());
                document.ContentSize = gsl::narrow<ULONG>(contents[index].size());
            }

            documents.ProjectDirectory = projectDirectory.c_str();
            documents.ExplicitProjectName = projectName.has_value() ? projectName->c_str() : nullptr;
            documents.Documents = documentEntries.data();
            documents.DocumentCount = gsl::narrow<ULONG>(documentEntries.size());
        }

        std::vector<std::filesystem::path> sourcePaths;
        std::filesystem::path projectDirectory;
        std::optional<std::string> projectName;
        std::vector<std::string> contents;
        std::vector<WSLCComposeDocument> documentEntries;
        WSLCComposeDocumentCollection documents{};
    };

    struct ComposeOperationResult
    {
        NON_COPYABLE(ComposeOperationResult);

        ComposeOperationResult() = default;

        ComposeOperationResult(ComposeOperationResult&& other) noexcept : value(other.value)
        {
            other.value = {};
        }

        ~ComposeOperationResult()
        {
            CoTaskMemFree(value.ErrorMessage);
            CoTaskMemFree(value.AffectedContainers);
        }

        WSLCComposeOperationResult value{};
    };

    struct CompletedComposeOperation
    {
        ComposeOperationResult Result;
        bool ForceCancellationRequested{};
    };

    CompletedComposeOperation RunOperation(
        Terminal& terminal,
        models::Session& session,
        const models::ComposeProject& project,
        WSLCComposeAction action,
        HANDLE cancelEvent,
        std::optional<ULONG> timeout = std::nullopt,
        HANDLE forceCancelEvent = nullptr,
        std::function<void()> forceAction = {})
    {
        std::optional<CapturedComposeDocuments> captured;
        WSLCComposeOperationRequest request{};
        request.Action = action;
        if (const auto* files = std::get_if<models::ComposeProjectFiles>(&project.Value))
        {
            captured.emplace(*files);
            request.Project.Type = WSLCComposeProjectTypeDocuments;
            request.Project.Value.Documents = &captured->documents;
        }
        else
        {
            request.Project.Type = WSLCComposeProjectTypeProjectKey;
            request.Project.Value.ProjectKey = std::get<std::string>(project.Value).c_str();
        }

        if (timeout.has_value())
        {
            request.ActionOptions.Type = WSLCComposeActionOptionsTypeStop;
            request.ActionOptions.Value.Stop.TimeoutSeconds = *timeout;
        }
        else
        {
            request.ActionOptions.Type = WSLCComposeActionOptionsTypeNone;
        }

        auto callback = Microsoft::WRL::Make<ComposeProgressCallback>(terminal, action);
        THROW_IF_NULL_ALLOC(callback);

        CompletedComposeOperation completed;
        wil::unique_event operationCancelled{wil::EventOptions::ManualReset};
        wil::unique_event completionEvent{wil::EventOptions::ManualReset};
        if (cancelEvent != nullptr)
        {
            const auto cancellationState = WaitForSingleObject(cancelEvent, 0);
            THROW_LAST_ERROR_IF(cancellationState == WAIT_FAILED);
            THROW_HR_IF(E_UNEXPECTED, cancellationState != WAIT_OBJECT_0 && cancellationState != WAIT_TIMEOUT);
            if (cancellationState == WAIT_OBJECT_0)
            {
                operationCancelled.SetEvent();
            }
        }

        // Both threads share the MTA. Joining keeps request, result, and callback storage alive through native cleanup.
        HRESULT callResult{E_PENDING};
        std::thread callThread([&]() {
            callResult = wil::ResultFromException([&]() {
                const auto coInitialize = wil::CoInitializeEx(COINIT_MULTITHREADED);
                THROW_IF_FAILED(session.Get()->ExecuteComposeOperation(
                    &request, callback.Get(), operationCancelled.get(), &completed.Result.value));
            });
            completionEvent.SetEvent();
        });
        auto joinCall = wil::scope_exit([&]() {
            operationCancelled.SetEvent();
            callThread.join();
        });

        std::array<HANDLE, 3> handles{completionEvent.get()};
        DWORD handleCount = 1;
        std::optional<DWORD> cancelIndex;
        std::optional<DWORD> forceCancelIndex;
        if (cancelEvent != nullptr)
        {
            cancelIndex = handleCount;
            handles[handleCount++] = cancelEvent;
        }
        if (forceCancelEvent != nullptr)
        {
            forceCancelIndex = handleCount;
            handles[handleCount++] = forceCancelEvent;
        }

        const DWORD waitResult = WaitForMultipleObjects(handleCount, handles.data(), FALSE, INFINITE);
        THROW_LAST_ERROR_IF(waitResult == WAIT_FAILED);
        THROW_HR_IF(E_UNEXPECTED, waitResult < WAIT_OBJECT_0 || waitResult >= WAIT_OBJECT_0 + handleCount);
        const DWORD signaledIndex = waitResult - WAIT_OBJECT_0;
        if (cancelIndex.has_value() && signaledIndex == *cancelIndex)
        {
            operationCancelled.SetEvent();
        }
        else if (forceCancelIndex.has_value() && signaledIndex == *forceCancelIndex)
        {
            if (forceAction)
            {
                forceAction();
            }
            operationCancelled.SetEvent();
            completed.ForceCancellationRequested = true;
        }

        callThread.join();
        joinCall.release();
        THROW_IF_FAILED(callResult);
        return completed;
    }

    ComposeOperationResult VerifyResult(CompletedComposeOperation&& completed)
    {
        const auto& value = completed.Result.value;
        if (completed.ForceCancellationRequested && value.Result == HRESULT_FROM_WIN32(ERROR_CANCELLED))
        {
            THROW_HR_IF(E_UNEXPECTED, value.Status != WSLCComposeOperationStatusCancelled);
            return std::move(completed.Result);
        }

        THROW_HR_WITH_USER_ERROR_IF(value.Result, value.ErrorMessage, FAILED(value.Result) && value.ErrorMessage != nullptr);
        THROW_IF_FAILED(value.Result);
        THROW_HR_IF(E_UNEXPECTED, value.Status != WSLCComposeOperationStatusSucceeded);
        return std::move(completed.Result);
    }

    ComposeOperationResult Execute(
        Terminal& terminal,
        models::Session& session,
        const models::ComposeProject& project,
        WSLCComposeAction action,
        HANDLE cancelEvent,
        std::optional<ULONG> timeout = std::nullopt,
        HANDLE forceCancelEvent = nullptr,
        std::function<void()> forceAction = {})
    {
        return VerifyResult(RunOperation(terminal, session, project, action, cancelEvent, timeout, forceCancelEvent, std::move(forceAction)));
    }

    int AttachContainers(models::Session& session, const ComposeOperationResult& result, HANDLE cancelEvent)
    {
        // Attachment covers running project containers and succeeds when none are running.
        // TODO: Align standalone attach with Docker Compose service selection and its error when no target is running.
        // TODO: Align attached up with Docker Compose attachment timing and log fallback for exited containers.
        [[maybe_unused]] auto operation = session.BeginContainerOperation();
        common::io::MultiHandleWait io;

        if (cancelEvent != nullptr)
        {
            io.AddHandle(
                std::make_unique<common::io::EventHandle>(cancelEvent),
                common::io::MultiHandleWait::CancelOnCompleted | common::io::MultiHandleWait::NeedNotComplete);
        }

        for (ULONG index = 0; index < result.value.AffectedContainersCount; ++index)
        {
            const auto& entry = result.value.AffectedContainers[index];
            if (entry.State != WslcContainerStateRunning)
            {
                continue;
            }

            wil::com_ptr<IWSLCContainer> container;
            THROW_IF_FAILED(session.Get()->OpenContainer(entry.Id, &container));

            wsl::windows::common::wslutil::COMOutputHandle stdinHandle;
            wsl::windows::common::wslutil::COMOutputHandle stdoutHandle;
            wsl::windows::common::wslutil::COMOutputHandle stderrHandle;

            const HRESULT attachResult = container->Attach(FALSE, nullptr, &stdinHandle, &stdoutHandle, &stderrHandle);
            if (attachResult == WSLC_E_CONTAINER_NOT_RUNNING)
            {
                continue;
            }
            THROW_IF_FAILED(attachResult);

            io.AddHandle(std::make_unique<wsl::windows::common::io::RelayHandle<wsl::windows::common::io::ReadHandle>>(
                stdoutHandle.Release(), GetStdHandle(STD_OUTPUT_HANDLE)));

            if (!stderrHandle.Empty())
            {
                io.AddHandle(std::make_unique<wsl::windows::common::io::RelayHandle<wsl::windows::common::io::ReadHandle>>(
                    stderrHandle.Release(), GetStdHandle(STD_ERROR_HANDLE)));
            }
        }

        io.Run({});
        return 0;
    }

} // namespace

std::wstring ComposeService::FormatProjectStatus(const WSLCComposeProjectSummary& project, models::FormatType format)
{
    std::wstring result;
    const auto append = [&](std::wstring_view name, ULONG count) {
        if (count == 0)
        {
            return;
        }

        if (!result.empty())
        {
            result += L", ";
        }

        result += std::format(L"{}({})", name, count);
    };

    switch (format)
    {
    case models::FormatType::Table:
        append(wsl::shared::Localization::WSLCCLI_ContainerStateCreated(), project.CreatedContainersCount);
        append(wsl::shared::Localization::WSLCCLI_ContainerStateExited(), project.ExitedContainersCount);
        append(wsl::shared::Localization::WSLCCLI_ComposeProjectStateOther(), project.OtherContainersCount);
        append(wsl::shared::Localization::WSLCCLI_ContainerStateRunning(), project.RunningContainersCount);
        break;
    case models::FormatType::Json:
        append(L"created", project.CreatedContainersCount);
        append(L"exited", project.ExitedContainersCount);
        append(L"other", project.OtherContainersCount);
        append(L"running", project.RunningContainersCount);
        break;
    default:
        THROW_HR(E_UNEXPECTED);
    }

    return result;
}

std::vector<models::ComposeProjectInformation> ComposeService::List(models::Session& session, bool all, models::FormatType format)
{
    const auto flags = all ? WSLCListComposeProjectsFlagsAll : WSLCListComposeProjectsFlagsNone;
    wil::unique_cotaskmem_array_ptr<WSLCComposeProjectSummary> projects;
    THROW_IF_FAILED(session.Get()->ListComposeProjects(flags, &projects, projects.size_address<ULONG>()));

    std::vector<models::ComposeProjectInformation> result;
    result.reserve(projects.size());
    for (const auto& project : projects)
    {
        result.emplace_back(project.ProjectKey, wsl::shared::string::WideToMultiByte(FormatProjectStatus(project, format)));
    }

    return result;
}

void ComposeService::Create(Terminal& terminal, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent)
{
    Execute(terminal, session, project, WSLCComposeActionCreate, cancelEvent);
}

int ComposeService::Up(Terminal& terminal, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent, HANDLE forceCancelEvent)
{
    std::optional<std::string> projectKey;
    auto stopOnCancellation = wil::scope_exit([&]() {
        const HRESULT stopResult = wil::ResultFromException([&]() {
            if (cancelEvent == nullptr)
            {
                return;
            }

            const auto waitResult = WaitForSingleObject(cancelEvent, 0);
            THROW_LAST_ERROR_IF(waitResult == WAIT_FAILED);
            THROW_HR_IF(E_UNEXPECTED, waitResult != WAIT_OBJECT_0 && waitResult != WAIT_TIMEOUT);
            if (waitResult == WAIT_OBJECT_0)
            {
                terminal.Info(L"\n{}\n", wsl::shared::Localization::WSLCCLI_ComposeGracefullyStopping());
                Execute(terminal, session, project, WSLCComposeActionStop, nullptr, c_defaultStopTimeoutSeconds, forceCancelEvent, [&]() {
                    if (projectKey.has_value())
                    {
                        ForceKill(terminal, session, *projectKey);
                    }
                });
            }
        });

        if (FAILED(stopResult))
        {
            LOG_HR(stopResult);
            LOG_IF_FAILED(wil::ResultFromException([&]() {
                terminal.Error(
                    L"{}\n",
                    wsl::shared::Localization::MessageErrorCode(
                        wsl::shared::Localization::WSLCCLI_ComposeStopAfterCancellationFailed(),
                        wsl::windows::common::wslutil::ErrorCodeToString(stopResult)));
            }));
        }
    });

    auto completed = RunOperation(terminal, session, project, WSLCComposeActionUp, cancelEvent);
    if (completed.Result.value.ProjectKey[0] != '\0')
    {
        projectKey.emplace(completed.Result.value.ProjectKey);
    }

    const auto result = VerifyResult(std::move(completed));
    return AttachContainers(session, result, cancelEvent);
}

void ComposeService::Start(Terminal& terminal, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent)
{
    Execute(terminal, session, project, WSLCComposeActionStart, cancelEvent);
}

int ComposeService::Attach(Terminal& terminal, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent)
{
    auto result = Execute(terminal, session, project, WSLCComposeActionAttach, cancelEvent);
    return AttachContainers(session, result, cancelEvent);
}

void ComposeService::Stop(Terminal& terminal, models::Session& session, const models::ComposeProject& project, ULONG timeout, HANDLE cancelEvent)
{
    Execute(terminal, session, project, WSLCComposeActionStop, cancelEvent, timeout);
}

void ComposeService::ForceKill(Terminal& terminal, models::Session& session, const std::string& projectKey)
{
    namespace label = wsl::windows::service::wslc::compose::label;

    [[maybe_unused]] auto operation = session.BeginContainerOperation();
    const std::string metadataVersionFilter = std::format("{}={}", label::c_metadataVersion, label::c_metadataVersionValue);
    const std::string projectFilter = std::format("{}={}", label::c_project, projectKey);
    const std::array filters{
        WSLCFilter{.Key = "label", .Value = metadataVersionFilter.c_str()},
        WSLCFilter{.Key = "label", .Value = projectFilter.c_str()},
    };

    WSLCListContainersOptions options{};
    options.Flags = WSLCListContainersFlagsNone;
    options.Limit = -1;
    options.Filters = filters.data();
    options.FiltersCount = static_cast<ULONG>(filters.size());

    wsl::windows::common::wslc::unique_container_entry_array containers;
    wil::unique_cotaskmem_array_ptr<WSLCContainerPortMapping> ports;
    THROW_IF_FAILED(
        session.Get()->ListContainers(&options, &containers, containers.size_address<ULONG>(), &ports, ports.size_address<ULONG>()));

    std::vector<std::pair<std::string, wil::com_ptr<IWSLCContainer>>> running;
    for (const auto& entry : containers)
    {
        if (entry.State != WslcContainerStateRunning)
        {
            continue;
        }

        wil::com_ptr<IWSLCContainer> container;
        const HRESULT openResult = session.Get()->OpenContainer(entry.Id, &container);
        if (openResult == WSLC_E_CONTAINER_NOT_FOUND)
        {
            continue;
        }
        THROW_IF_FAILED(openResult);

        running.emplace_back(entry.Name, std::move(container));
    }

    for (size_t index = 0; index < running.size(); ++index)
    {
        const auto& [name, container] = running[index];
        terminal.Info(
            L"{}\n",
            wsl::shared::Localization::MessageWslcComposeProgress(
                wsl::shared::Localization::WSLCCLI_ComposeProgressKilling(),
                wsl::shared::Localization::MessageWslcComposeResource(
                    wsl::shared::Localization::WSLCCLI_ComposeResourceContainer(), wsl::shared::string::MultiByteToWide(name)),
                index + 1,
                running.size()));

        const HRESULT killResult = container->Kill(WSLCSignalSIGKILL);
        THROW_IF_FAILED_EXCEPT(killResult, WSLC_E_CONTAINER_NOT_RUNNING);
    }
}

void ComposeService::Remove(Terminal& terminal, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent)
{
    Execute(terminal, session, project, WSLCComposeActionRemove, cancelEvent);
}

} // namespace wsl::windows::wslc::services
