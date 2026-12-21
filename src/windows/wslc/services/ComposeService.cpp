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
#include "ContainerService.h"
#include <array>
#include <relay.hpp>
#include <set>
#include <thread>
#include <WSLCContainerEntry.h>
#include <WSLCProcessLauncher.h>

namespace wsl::windows::wslc::services {

namespace {

    std::string ReadCapturedFile(const std::filesystem::path& sourcePath, const std::wstring& openFailedMessage, const std::wstring& readFailedMessage)
    {
        std::ifstream stream{sourcePath, std::ios::binary};
        THROW_HR_WITH_USER_ERROR_IF(HRESULT_FROM_WIN32(ERROR_OPEN_FAILED), openFailedMessage, !stream);

        std::string content;
        std::array<char, 4096> buffer{};
        while (stream.read(buffer.data(), buffer.size()) || stream.gcount() > 0)
        {
            const auto bytesRead = gsl::narrow<size_t>(stream.gcount());
            THROW_HR_IF_MSG(
                HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE),
                bytesRead > ULONG_MAX - content.size(),
                "Compose input exceeds the maximum transport size: %ls",
                sourcePath.c_str());
            content.append(buffer.data(), bytesRead);
        }

        THROW_HR_WITH_USER_ERROR_IF(HRESULT_FROM_WIN32(ERROR_READ_FAULT), readFailedMessage, stream.bad() || !stream.eof());

        return content;
    }

    std::string ReadComposeDocument(const std::filesystem::path& sourcePath)
    {
        return ReadCapturedFile(
            sourcePath,
            wsl::shared::Localization::MessageWslcComposeFileOpenFailed(sourcePath.wstring()),
            wsl::shared::Localization::MessageWslcComposeFileReadFailed(sourcePath.wstring()));
    }

    std::string ReadEnvironmentFile(const std::filesystem::path& sourcePath)
    {
        const auto message = wsl::shared::Localization::MessageWslcComposeEnvFileReadFailed(sourcePath.wstring());
        return ReadCapturedFile(sourcePath, message, message);
    }

    std::vector<std::string> CaptureProcessEnvironment()
    {
        const wsl::windows::common::helpers::unique_environment_strings block{GetEnvironmentStringsW()};
        THROW_LAST_ERROR_IF_NULL(block.get());

        std::vector<std::string> environment;
        for (PCWSTR entry = block.get(); *entry != L'\0'; entry += wcslen(entry) + 1)
        {
            // Entries starting with '=' track per-drive working directories and are not variables.
            if (*entry != L'=')
            {
                environment.push_back(wsl::shared::string::WideToMultiByte(entry));
            }
        }

        return environment;
    }

    struct CapturedComposeDocuments
    {
        NON_COPYABLE(CapturedComposeDocuments);
        NON_MOVABLE(CapturedComposeDocuments);

        explicit CapturedComposeDocuments(const models::ComposeProjectFiles& project) :
            sourcePaths(project.Files),
            projectDirectory(project.ProjectDirectory),
            projectName(project.ProjectName),
            environmentFilePaths(project.EnvironmentFiles)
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

            environment = CaptureProcessEnvironment();
            environmentValues.reserve(environment.size());
            for (const auto& entry : environment)
            {
                environmentValues.push_back(entry.c_str());
            }

            documents.Environment.Values = environmentValues.data();
            documents.Environment.Count = gsl::narrow<ULONG>(environmentValues.size());

            environmentContents.reserve(environmentFilePaths.size());
            for (const auto& path : environmentFilePaths)
            {
                environmentContents.push_back(ReadEnvironmentFile(path));
            }

            environmentFileEntries.resize(environmentFilePaths.size());
            for (size_t index = 0; index < environmentFilePaths.size(); ++index)
            {
                auto& file = environmentFileEntries[index];
                file.SourcePath = environmentFilePaths[index].c_str();
                file.Content = reinterpret_cast<const byte*>(environmentContents[index].data());
                file.ContentSize = gsl::narrow<ULONG>(environmentContents[index].size());
            }

            documents.EnvironmentFiles = environmentFileEntries.data();
            documents.EnvironmentFileCount = gsl::narrow<ULONG>(environmentFileEntries.size());
        }

        std::vector<std::filesystem::path> sourcePaths;
        std::filesystem::path projectDirectory;
        std::optional<std::string> projectName;
        std::vector<std::filesystem::path> environmentFilePaths;
        std::vector<std::string> contents;
        std::vector<WSLCComposeDocument> documentEntries;
        std::vector<std::string> environment;
        std::vector<LPCSTR> environmentValues;
        std::vector<std::string> environmentContents;
        std::vector<WSLCComposeEnvironmentFile> environmentFileEntries;
        WSLCComposeDocumentCollection documents{};
    };

    struct ComposeOperationResult
    {
        NON_COPYABLE(ComposeOperationResult);

        ComposeOperationResult() = default;

        ComposeOperationResult(ComposeOperationResult&& other) noexcept : value(other.value), callback(std::move(other.callback))
        {
            other.value = {};
        }

        ~ComposeOperationResult()
        {
            CoTaskMemFree(value.ErrorMessage);
            CoTaskMemFree(value.AffectedContainers);
        }

        WSLCComposeOperationResult value{};
        Microsoft::WRL::ComPtr<ComposeProgressCallback> callback;
    };

    struct CompletedComposeOperation
    {
        ComposeOperationResult Result;
        bool ForceCancellationRequested{};
    };

    bool IsCancellationRequested(HANDLE cancelEvent)
    {
        if (cancelEvent == nullptr)
        {
            return false;
        }

        const auto waitResult = WaitForSingleObject(cancelEvent, 0);
        THROW_LAST_ERROR_IF(waitResult == WAIT_FAILED);
        THROW_HR_IF(E_UNEXPECTED, waitResult != WAIT_OBJECT_0 && waitResult != WAIT_TIMEOUT);
        return waitResult == WAIT_OBJECT_0;
    }

    std::wstring ComposeErrorText(HRESULT result)
    {
        common::Error error{.Code = result};
        if (const auto* context = common::ExecutionContext::Current();
            context != nullptr && context->ReportedError().has_value() && context->ReportedError()->Code == result)
        {
            error = *context->ReportedError();
        }

        const auto strings = common::wslutil::ErrorToString(error);
        return wsl::shared::Localization::MessageErrorCode(
            strings.Message.empty() ? strings.Code : strings.Message, common::wslutil::ErrorCodeToString(result));
    }

    CompletedComposeOperation RunOperation(
        Terminal& terminal,
        models::Session& session,
        const models::ComposeProject& project,
        WSLCComposeAction action,
        HANDLE cancelEvent,
        WSLCComposeActionOptions actionOptions = {.Type = WSLCComposeActionOptionsTypeNone},
        HANDLE forceCancelEvent = nullptr,
        std::function<void()> forceAction = {})
    {
        std::optional<CapturedComposeDocuments> captured;
        WSLCComposeOperationRequest request{};
        request.Action = action;
        request.ActionOptions = actionOptions;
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

        auto callback = Microsoft::WRL::Make<ComposeProgressCallback>(terminal, action);
        THROW_IF_NULL_ALLOC(callback);

        CompletedComposeOperation completed;
        wil::unique_event operationCancelled{wil::EventOptions::ManualReset};
        wil::unique_event completionEvent{wil::EventOptions::ManualReset};
        if (IsCancellationRequested(cancelEvent))
        {
            operationCancelled.SetEvent();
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
        completed.Result.callback = std::move(callback);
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
        WSLCComposeActionOptions actionOptions = {.Type = WSLCComposeActionOptionsTypeNone},
        HANDLE forceCancelEvent = nullptr,
        std::function<void()> forceAction = {})
    {
        return VerifyResult(
            RunOperation(terminal, session, project, action, cancelEvent, actionOptions, forceCancelEvent, std::move(forceAction)));
    }

    WSLCComposeActionOptions StopActionOptions(const WSLCComposeStopOptions& stopOptions)
    {
        WSLCComposeActionOptions options{.Type = WSLCComposeActionOptionsTypeStop};
        options.Value.Stop = stopOptions;
        return options;
    }

    WSLCComposeActionOptions KillActionOptions(const WSLCComposeKillOptions& killOptions)
    {
        WSLCComposeActionOptions options{.Type = WSLCComposeActionOptionsTypeKill};
        options.Value.Kill = killOptions;
        return options;
    }

    int AttachContainers(const ComposeOperationResult& result, HANDLE cancelEvent)
    {
        THROW_HR_IF(E_UNEXPECTED, result.callback == nullptr);
        result.callback->RelayStreams(cancelEvent);
        return IsCancellationRequested(cancelEvent) ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : 0;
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
    [[maybe_unused]] auto operation = session.BeginContainerOperation();
    std::optional<std::string> projectKey;
    const HRESULT operationResult = wil::ResultFromException([&]() {
        auto completed = RunOperation(terminal, session, project, WSLCComposeActionUp, cancelEvent);
        if (completed.Result.value.ProjectKey[0] != '\0')
        {
            projectKey.emplace(completed.Result.value.ProjectKey);
        }

        const auto& value = completed.Result.value;
        if (value.Result == HRESULT_FROM_WIN32(ERROR_CANCELLED) && value.Status == WSLCComposeOperationStatusCancelled &&
            IsCancellationRequested(cancelEvent))
        {
            return;
        }

        const auto result = VerifyResult(std::move(completed));
        AttachContainers(result, cancelEvent);
    });
    const auto operationError = FAILED(operationResult) ? ComposeErrorText(operationResult) : std::wstring{};

    const HRESULT stopResult = wil::ResultFromException([&]() {
        if (!projectKey.has_value() || !IsCancellationRequested(cancelEvent))
        {
            return;
        }

        terminal.Info(L"\n{}\n", wsl::shared::Localization::WSLCCLI_ComposeGracefullyStopping());
        const models::ComposeProject stopProject{*projectKey};
        Execute(
            terminal,
            session,
            stopProject,
            WSLCComposeActionStop,
            nullptr,
            StopActionOptions({.TimeoutSeconds = WSLC_STOP_TIMEOUT_DEFAULT, .AllowEmptyProject = TRUE}),
            forceCancelEvent,
            [&]() { ForceKill(terminal, session, *projectKey); });
    });

    if (FAILED(operationResult))
    {
        terminal.Error(L"{}\n", operationError);
    }
    if (FAILED(stopResult))
    {
        terminal.Error(
            L"{}\n",
            wsl::shared::Localization::MessageErrorCode(
                wsl::shared::Localization::WSLCCLI_ComposeStopAfterCancellationFailed(), common::wslutil::ErrorCodeToString(stopResult)));
    }

    if (FAILED(operationResult) || FAILED(stopResult))
    {
        return 1;
    }

    return IsCancellationRequested(cancelEvent) ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : 0;
}

void ComposeService::Start(Terminal& terminal, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent)
{
    Execute(terminal, session, project, WSLCComposeActionStart, cancelEvent);
}

int ComposeService::Attach(Terminal& terminal, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent)
{
    [[maybe_unused]] auto operation = session.BeginContainerOperation();
    auto completed = RunOperation(terminal, session, project, WSLCComposeActionAttach, cancelEvent);
    const auto& value = completed.Result.value;
    if (value.Result == HRESULT_FROM_WIN32(ERROR_CANCELLED) && value.Status == WSLCComposeOperationStatusCancelled &&
        IsCancellationRequested(cancelEvent))
    {
        return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    }

    const auto result = VerifyResult(std::move(completed));
    return AttachContainers(result, cancelEvent);
}

void ComposeService::Stop(Terminal& terminal, models::Session& session, const models::ComposeProject& project, LONG timeout, HANDLE cancelEvent)
{
    const auto options = StopActionOptions({.TimeoutSeconds = timeout});
    Execute(terminal, session, project, WSLCComposeActionStop, cancelEvent, options);
}

size_t ComposeService::Kill(Terminal& terminal, models::Session& session, const models::ComposeProject& project, WSLCSignal signal, HANDLE cancelEvent)
{
    const auto options = KillActionOptions({.Signal = signal});
    const auto result = Execute(terminal, session, project, WSLCComposeActionKill, cancelEvent, options);
    THROW_HR_IF(E_UNEXPECTED, result.value.AffectedContainersCount > 0 && result.value.AffectedContainers == nullptr);
    return result.value.AffectedContainersCount;
}

void ComposeService::ForceKill(Terminal& terminal, models::Session& session, const std::string& projectKey)
{
    [[maybe_unused]] auto operation = session.BeginContainerOperation();

    std::vector<std::pair<std::string, wil::com_ptr<IWSLCContainer>>> running;
    for (const auto& entry : ListContainers(session, projectKey, false))
    {
        if (entry.State != WslcContainerStateRunning)
        {
            continue;
        }

        wil::com_ptr<IWSLCContainer> container;
        const HRESULT openResult = session.Get()->OpenContainer(entry.Id.c_str(), &container);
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

std::string ComposeService::ResolveProjectKey(Terminal& terminal, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent)
{
    if (const auto* projectKey = std::get_if<std::string>(&project.Value))
    {
        return *projectKey;
    }

    return Execute(terminal, session, project, WSLCComposeActionValidate, cancelEvent).value.ProjectKey;
}

std::vector<models::ContainerInformation> ComposeService::ListContainers(models::Session& session, const std::string& projectKey, bool all)
{
    namespace label = wsl::windows::service::wslc::compose::label;

    // Match the project membership rules used by compose list: containers with a missing or
    // unsupported metadata version are not part of the project.
    const std::vector<std::pair<std::string, std::string>> filters{
        {"label", std::format("{}={}", label::c_project, projectKey)},
        {"label", std::format("{}={}", label::c_metadataVersion, label::c_metadataVersionValue)}};

    auto containers = ContainerService::List(session, all, -1, filters);
    std::ranges::sort(containers, {}, &models::ContainerInformation::Name);
    return containers;
}

std::string ComposeService::GetServiceName(const models::ContainerInformation& container)
{
    const auto it = container.Labels.find(wsl::windows::service::wslc::compose::label::c_service);
    return it == container.Labels.end() ? std::string{} : it->second;
}

std::vector<std::string> ComposeService::ListServices(const std::vector<models::ContainerInformation>& containers)
{
    std::set<std::string> services;
    for (const auto& container : containers)
    {
        if (auto service = GetServiceName(container); !service.empty())
        {
            services.insert(std::move(service));
        }
    }

    return {services.begin(), services.end()};
}

int ComposeService::Logs(models::Session& session, const std::vector<models::ContainerInformation>& containers, const models::ContainerLogsOptions& options, HANDLE cancelEvent)
{
    [[maybe_unused]] auto operation = session.BeginContainerOperation();

    size_t width = 0;
    for (const auto& container : containers)
    {
        width = std::max(width, container.Name.size());
    }

    // Container output is UTF-8.
    wsl::windows::common::ConsoleState console;
    console.SetOutputCodePageUtf8();

    // Each line is written with its container's prefix so output from different containers stays line-aligned.
    auto writeLine = [](HANDLE output, const std::string& prefix, const gsl::span<char>& line) {
        std::string_view content{line.data(), line.size()};
        if (content.ends_with('\r'))
        {
            content.remove_suffix(1);
        }

        auto text = std::format("{}{}\n", prefix, content);
        DWORD written{};
        THROW_IF_WIN32_BOOL_FALSE(WriteFile(output, text.data(), gsl::narrow<DWORD>(text.size()), &written, nullptr));
    };

    common::io::MultiHandleWait io;
    for (const auto& container : containers)
    {
        wsl::windows::common::wslutil::COMOutputHandle stdoutHandle;
        wsl::windows::common::wslutil::COMOutputHandle stderrHandle;
        ContainerService::OpenLogs(session, container.Id, options, stdoutHandle, stderrHandle);

        auto prefix = std::format("{:<{}} | ", container.Name, width);
        io.AddHandle(std::make_unique<common::io::LineBasedReadHandle>(
            stdoutHandle.Release(),
            [prefix, writeLine](const gsl::span<char>& line) { writeLine(GetStdHandle(STD_OUTPUT_HANDLE), prefix, line); },
            common::io::LineBasedReadFlags::PreserveEmptyLines));

        if (!stderrHandle.Empty()) // This handle is only used for non-tty containers.
        {
            io.AddHandle(std::make_unique<common::io::LineBasedReadHandle>(
                stderrHandle.Release(),
                [prefix, writeLine](const gsl::span<char>& line) { writeLine(GetStdHandle(STD_ERROR_HANDLE), prefix, line); },
                common::io::LineBasedReadFlags::PreserveEmptyLines));
        }
    }

    io.AddHandle(
        std::make_unique<common::io::EventHandle>(cancelEvent),
        common::io::MultiHandleWait::CancelOnCompleted | common::io::MultiHandleWait::NeedNotComplete);

    return io.Run({}) ? 0 : HRESULT_FROM_WIN32(ERROR_CANCELLED);
}

} // namespace wsl::windows::wslc::services
