/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ComposeService.cpp

Abstract:

    Implements minimal compose CLI operations.

--*/

#include "precomp.h"
#include "ComposeService.h"
#include "ConsoleService.h"
#include "ContainerService.h"
#include <array>
#include <ComposeLabels.h>
#include <relay.hpp>
#include <set>
#include <WSLCContainerEntry.h>
#include <WSLCProcessLauncher.h>

namespace wsl::windows::wslc::services {

namespace {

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

    ComposeOperationResult Execute(
        models::Session& session, const models::ComposeProject& project, WSLCComposeAction action, HANDLE cancelEvent, std::optional<ULONG> timeout = std::nullopt)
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

        ComposeOperationResult result;
        THROW_IF_FAILED(session.Get()->ExecuteComposeOperation(&request, nullptr, cancelEvent, &result.value));
        const bool failedWithMessage = FAILED(result.value.Result) && result.value.ErrorMessage != nullptr;
        THROW_HR_WITH_USER_ERROR_IF(result.value.Result, result.value.ErrorMessage, failedWithMessage);
        THROW_IF_FAILED(result.value.Result);
        THROW_HR_IF(E_UNEXPECTED, result.value.Status != WSLCComposeOperationStatusSucceeded);
        return result;
    }

    int AttachContainers(models::Session& session, const ComposeOperationResult& result)
    {
        [[maybe_unused]] auto operation = session.BeginContainerOperation();
        common::io::MultiHandleWait io;

        for (ULONG index = 0; index < result.value.AffectedContainersCount; ++index)
        {
            const auto& entry = result.value.AffectedContainers[index];
            wil::com_ptr<IWSLCContainer> container;
            THROW_IF_FAILED(session.Get()->OpenContainer(entry.Id, &container));

            wsl::windows::common::wslutil::COMOutputHandle stdinHandle;
            wsl::windows::common::wslutil::COMOutputHandle stdoutHandle;
            wsl::windows::common::wslutil::COMOutputHandle stderrHandle;

            THROW_IF_FAILED(container->Attach(FALSE, nullptr, &stdinHandle, &stdoutHandle, &stderrHandle));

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

void ComposeService::Create(Terminal&, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent)
{
    Execute(session, project, WSLCComposeActionCreate, cancelEvent);
}

int ComposeService::Up(Terminal&, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent)
{
    const auto result = Execute(session, project, WSLCComposeActionUp, cancelEvent);
    return AttachContainers(session, result);
}

void ComposeService::Start(Terminal&, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent)
{
    Execute(session, project, WSLCComposeActionStart, cancelEvent);
}

int ComposeService::Attach(Terminal&, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent)
{
    auto result = Execute(session, project, WSLCComposeActionAttach, cancelEvent);
    return AttachContainers(session, result);
}

void ComposeService::Stop(Terminal&, models::Session& session, const models::ComposeProject& project, ULONG timeout, HANDLE cancelEvent)
{
    Execute(session, project, WSLCComposeActionStop, cancelEvent, timeout);
}

void ComposeService::Remove(Terminal& terminal, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent)
{
    const auto result = Execute(session, project, WSLCComposeActionRemove, cancelEvent);
    if (result.value.AffectedContainersCount == 0)
    {
        terminal.Info(L"{}\n", wsl::shared::Localization::WSLCCLI_ComposeNoStoppedContainers());
    }
}

std::string ComposeService::ResolveProjectKey(models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent)
{
    if (const auto* projectKey = std::get_if<std::string>(&project.Value))
    {
        return *projectKey;
    }

    return Execute(session, project, WSLCComposeActionValidate, cancelEvent).value.ProjectKey;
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

void ComposeService::Logs(models::Session& session, const std::vector<models::ContainerInformation>& containers, const ComposeLogsOptions& options)
{
    [[maybe_unused]] auto operation = session.BeginContainerOperation();

    WSLCLogsFlags flags = WSLCLogsFlagsNone;
    WI_SetFlagIf(flags, WSLCLogsFlagsFollow, options.Follow);
    WI_SetFlagIf(flags, WSLCLogsFlagsTimestamps, options.Timestamps);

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
        wil::com_ptr<IWSLCContainer> containerInstance;
        THROW_IF_FAILED(session.Get()->OpenContainer(container.Id.c_str(), &containerInstance));

        wsl::windows::common::wslutil::COMOutputHandle stdoutHandle;
        wsl::windows::common::wslutil::COMOutputHandle stderrHandle;
        THROW_IF_FAILED(containerInstance->Logs(flags, &stdoutHandle, &stderrHandle, options.Since, options.Until, options.Tail));

        auto prefix = std::format("{:<{}} | ", container.Name, width);
        io.AddHandle(std::make_unique<common::io::LineBasedReadHandle>(
            stdoutHandle.Release(),
            [prefix, writeLine](const gsl::span<char>& line) { writeLine(GetStdHandle(STD_OUTPUT_HANDLE), prefix, line); },
            false));

        if (!stderrHandle.Empty()) // This handle is only used for non-tty containers.
        {
            io.AddHandle(std::make_unique<common::io::LineBasedReadHandle>(
                stderrHandle.Release(),
                [prefix, writeLine](const gsl::span<char>& line) { writeLine(GetStdHandle(STD_ERROR_HANDLE), prefix, line); },
                false));
        }
    }

    io.Run({});
}

} // namespace wsl::windows::wslc::services
