// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "ArgumentConvertedTypes.h"
#include "ComposeService.h"
#include "ComposeTasks.h"
#include "ContainerTasks.h"
#include "TableData.h"
#include <filesystem.hpp>
#include <JsonUtils.h>

using namespace wsl::windows::wslc::argument;
using namespace wsl::windows::wslc::execution;
using namespace wsl::windows::wslc::models;
using namespace wsl::windows::wslc::services;
using namespace wsl::windows::cli::table;
using namespace wsl::shared;
using namespace wsl::shared::string;

namespace wsl::windows::wslc::task {

namespace {

    constexpr std::array c_defaultFileNames{L"compose.yaml", L"compose.yml", L"docker-compose.yml", L"docker-compose.yaml"};
    constexpr std::array c_defaultOverrideFileNames{
        L"compose.override.yml", L"compose.override.yaml", L"docker-compose.override.yml", L"docker-compose.override.yaml"};

    template <size_t N>
    std::optional<std::filesystem::path> FindComposeFile(const std::filesystem::path& directory, const std::array<const wchar_t*, N>& names)
    {
        for (const auto* name : names)
        {
            auto candidate = directory / name;
            std::error_code error;
            if (std::filesystem::exists(candidate, error))
            {
                return candidate;
            }
        }

        return std::nullopt;
    }

    // Searches the directory and each of its parents for a compose file and its optional override.
    std::vector<std::filesystem::path> DiscoverComposeFiles(const std::filesystem::path& startDirectory)
    {
        auto directory = startDirectory;
        while (true)
        {
            if (auto file = FindComposeFile(directory, c_defaultFileNames))
            {
                std::vector<std::filesystem::path> files{std::move(*file)};
                if (auto overrideFile = FindComposeFile(directory, c_defaultOverrideFileNames))
                {
                    files.push_back(std::move(*overrideFile));
                }

                return files;
            }

            auto parent = directory.parent_path();
            THROW_HR_WITH_USER_ERROR_IF(
                HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND), Localization::WSLCCLI_ComposeFileNotFoundError(startDirectory.wstring()), parent == directory);

            directory = std::move(parent);
        }
    }

    // Make the path absolute and resolve symlinks so project identity and relative paths follow the target.
    std::filesystem::path ResolvePath(const std::filesystem::path& path)
    {
        std::error_code error;
        auto resolved = wsl::windows::common::filesystem::GetCanonicalPath(path, error);
        THROW_HR_WITH_USER_ERROR_IF(
            HRESULT_FROM_WIN32(error.value()), Localization::MessageWslcComposePathResolveFailed(path.wstring()), static_cast<bool>(error));

        return resolved;
    }

    std::filesystem::path ResolveDirectory(const std::filesystem::path& currentDirectory, const std::wstring& directory)
    {
        // A drive-relative path (e.g. "c:project") on the current drive is relative to the current directory.
        // Root names are compared case-insensitively since the path join treats "c:" and "C:" as different drives.
        std::filesystem::path path{directory};
        if (path.has_root_name() && !path.has_root_directory() &&
            wsl::shared::string::IsEqual(path.root_name().native(), currentDirectory.root_name().native(), true))
        {
            path = ResolvePath(currentDirectory / path.relative_path());
        }
        else
        {
            path = ResolvePath(currentDirectory / path);
        }

        if (!path.has_filename() && path.has_relative_path())
        {
            path = path.parent_path();
        }

        return path;
    }

    bool IsLowerAlphanumeric(wchar_t character)
    {
        return (character >= L'a' && character <= L'z') || (character >= L'0' && character <= L'9');
    }

    std::optional<std::string> ProjectName(ArgMap& args)
    {
        const auto& name = args.GetValue<ArgType::ComposeProjectName>();
        if (name.empty())
        {
            return std::nullopt;
        }

        const bool valid = name.size() <= WSLC_MAX_COMPOSE_PROJECT_NAME_LENGTH && IsLowerAlphanumeric(name.front()) &&
                           std::ranges::all_of(name, [](wchar_t character) {
                               return IsLowerAlphanumeric(character) || character == L'-' || character == L'_';
                           });

        THROW_HR_WITH_USER_ERROR_IF(
            E_INVALIDARG, Localization::WSLCCLI_ComposeProjectNameInvalidError(name, WSLC_MAX_COMPOSE_PROJECT_NAME_LENGTH), !valid);

        return wsl::shared::string::WideToMultiByte(name);
    }

    models::ComposeProjectFiles ResolveProjectFiles(ArgMap& args, const std::filesystem::path& currentDirectory, std::optional<std::string> projectName)
    {
        std::optional<std::filesystem::path> projectDirectory;
        if (const auto& directory = args.GetValue<ArgType::ComposeProjectDirectory>(); !directory.empty())
        {
            projectDirectory = ResolveDirectory(currentDirectory, directory);
        }

        std::vector<std::filesystem::path> files;
        for (const auto& file : args.GetAllValues<ArgType::ComposeFile>())
        {
            THROW_HR_WITH_USER_ERROR_IF(E_NOTIMPL, Localization::WSLCCLI_ComposeStdinFileNotImplementedError(), file == L"-");
            files.push_back(ResolvePath(currentDirectory / file));
        }

        if (files.empty())
        {
            files = DiscoverComposeFiles(projectDirectory.value_or(currentDirectory));
            std::ranges::transform(files, files.begin(), ResolvePath);
        }

        models::ComposeProjectFiles project;
        project.ProjectDirectory = projectDirectory.value_or(files.front().parent_path());
        project.Files = std::move(files);
        project.ProjectName = std::move(projectName);
        return project;
    }

    // Repeated service names select the service once, keeping the first occurrence's position.
    std::vector<std::string> SelectedServices(ArgMap& args)
    {
        std::vector<std::string> services;
        for (const auto& service : args.GetAllValues<ArgType::ComposeServices>())
        {
            auto name = wsl::shared::string::WideToMultiByte(service);
            if (std::ranges::find(services, name) == services.end())
            {
                services.emplace_back(std::move(name));
            }
        }

        return services;
    }

    std::variant<models::ComposeProjectFiles, std::string> ResolveProjectValue(
        ArgMap& args, ComposeProjectSelection selection, const std::filesystem::path& currentDirectory)
    {
        auto projectName = ProjectName(args);
        if (projectName.has_value())
        {
            switch (selection)
            {
            case ComposeProjectSelection::NamePreferred:
                return std::move(*projectName);
            case ComposeProjectSelection::NameWithoutFiles:
                if (!args.Contains(ArgType::ComposeFile))
                {
                    return std::move(*projectName);
                }
                break;
            case ComposeProjectSelection::Files:
                break;
            }
        }

        return ResolveProjectFiles(args, currentDirectory, std::move(projectName));
    }

} // namespace

models::ComposeProject ResolveComposeProjectFromArgs(ArgMap& args, ComposeProjectSelection selection, const std::filesystem::path& currentDirectory)
{
    return models::ComposeProject{
        .Value = ResolveProjectValue(args, selection, currentDirectory),
        .Services = SelectedServices(args),
    };
}

void ResolveComposeProject::operator()(CLIExecutionContext& context) const
{
    context.Data.Add<Data::ComposeProject>(ResolveComposeProjectFromArgs(context.Args, m_selection, std::filesystem::current_path()));
}

void AttachCompose(CLIExecutionContext& context)
{
    auto& session = context.Data.Get<Data::Session>();

    // Attach accepts several services but only attaches to the first.
    auto project = context.Data.Get<Data::ComposeProject>();
    project.Services.resize(std::min<size_t>(project.Services.size(), 1));
    context.ExitCode = ComposeService::Attach(context.Terminal, session, project, context.CreateCancelEvent());
}

void CreateCompose(CLIExecutionContext& context)
{
    auto& session = context.Data.Get<Data::Session>();
    ComposeService::Create(context.Terminal, session, context.Data.Get<Data::ComposeProject>(), context.CreateCancelEvent());
}

void GetComposeProjects(CLIExecutionContext& context)
{
    context.Data.Add<Data::ComposeProjects>(ComposeService::List(
        context.Data.Get<Data::Session>(), context.Args.GetValue<ArgType::All>(), context.Args.GetValue<ArgType::Format>(models::FormatType::Table)));
}

void FormatComposeOutput(CLIExecutionContext& context)
{
    const auto& projects = context.Data.Get<Data::ComposeProjects>();
    if (context.Args.GetValue<ArgType::Quiet>())
    {
        TableData table{Localization::WSLCCLI_TableHeaderName()};
        table.ShowHeader = false;
        table.Reserve(projects.size());
        for (const auto& project : projects)
        {
            table.AddRow({wsl::shared::string::MultiByteToWide(project.Name)});
        }

        context.Data.Add<Data::Table>(std::move(table));
        return;
    }

    switch (context.Args.GetValue<ArgType::Format>(models::FormatType::Table))
    {
    case models::FormatType::Json:
    {
        std::vector<std::wstring> json;
        json.reserve(projects.size());
        for (const auto& project : projects)
        {
            json.push_back(wsl::shared::ToJsonW(project, wsl::shared::c_jsonCompactIndent));
        }

        context.Data.Add<Data::Json>(std::move(json));
        break;
    }

    case models::FormatType::Table:
    {
        TableData table{Localization::WSLCCLI_TableHeaderName(), Localization::WSLCCLI_TableHeaderStatus()};
        table.Reserve(projects.size());
        for (const auto& project : projects)
        {
            table.AddRow({wsl::shared::string::MultiByteToWide(project.Name), wsl::shared::string::MultiByteToWide(project.Status)});
        }

        context.Data.Add<Data::Table>(std::move(table));
        break;
    }

    default:
        THROW_HR(E_UNEXPECTED);
    }
}

void RemoveCompose(CLIExecutionContext& context)
{
    auto& session = context.Data.Get<Data::Session>();
    ComposeService::Remove(context.Terminal, session, context.Data.Get<Data::ComposeProject>(), context.CreateCancelEvent());
}

void StartCompose(CLIExecutionContext& context)
{
    auto& session = context.Data.Get<Data::Session>();
    ComposeService::Start(context.Terminal, session, context.Data.Get<Data::ComposeProject>(), context.CreateCancelEvent());
}

void StopCompose(CLIExecutionContext& context)
{
    constexpr LONG c_defaultTimeout = 10;
    const LONG timeout = context.Args.Contains(ArgType::Time) ? context.Args.GetValue<ArgType::Time>() : c_defaultTimeout;
    THROW_HR_IF(E_INVALIDARG, timeout < 0);

    auto& session = context.Data.Get<Data::Session>();
    ComposeService::Stop(
        context.Terminal, session, context.Data.Get<Data::ComposeProject>(), static_cast<ULONG>(timeout), context.CreateCancelEvent());
}

void KillCompose(CLIExecutionContext& context)
{
    const auto signal = context.Args.GetValue<ArgType::Signal>(WSLCSignalSIGKILL);

    auto& session = context.Data.Get<Data::Session>();
    if (ComposeService::Kill(context.Terminal, session, context.Data.Get<Data::ComposeProject>(), signal, context.CreateCancelEvent()) == 0)
    {
        context.Terminal.Warn(L"{}\n", Localization::WSLCCLI_ComposeKillNoContainers());
    }
}

void LogsCompose(CLIExecutionContext& context)
{
    WI_ASSERT(context.Data.Contains(Data::Containers));
    const auto& containers = context.Data.Get<Data::Containers>();
    if (containers.empty())
    {
        return;
    }

    // GetComposeContainers already created the cancel event for this invocation.
    context.ExitCode =
        ComposeService::Logs(context.Data.Get<Data::Session>(), containers, GetLogsOptions(context), context.CancelEvent.get());
}

namespace {

    TableData FormatComposeServices(const std::vector<ContainerInformation>& containers)
    {
        TableData table{Localization::WSLCCLI_TableHeaderService()};
        table.ShowHeader = false;
        for (const auto& service : ComposeService::ListServices(containers))
        {
            table.AddRow({MultiByteToWide(service)});
        }

        return table;
    }

    TableData FormatComposeContainerIds(const std::vector<ContainerInformation>& containers, bool trunc)
    {
        TableData table{Localization::WSLCCLI_TableHeaderContainerId()};
        table.ShowHeader = false;
        table.Reserve(containers.size());
        for (const auto& container : containers)
        {
            table.AddRow({MultiByteToWide(ToContainerOutput(container, trunc, FormatType::Table).ID)});
        }

        return table;
    }

    std::vector<std::wstring> FormatComposeContainersJson(const std::vector<ContainerInformation>& containers, bool trunc)
    {
        std::vector<std::wstring> json;
        json.reserve(containers.size());
        for (const auto& container : containers)
        {
            nlohmann::json entry = ToContainerOutput(container, trunc, FormatType::Json);
            entry["Service"] = ComposeService::GetServiceName(container);
            json.push_back(MultiByteToWide(entry.dump(c_jsonCompactIndent)));
        }

        return json;
    }

    TableData FormatComposeContainersTable(const std::vector<ContainerInformation>& containers, bool trunc)
    {
        using enum ColumnOverflow;

        TableData table;
        table.Truncate(trunc)
            .AddColumn(Localization::WSLCCLI_TableHeaderName(), {.MaxWidth = 20, .Overflow = Shrink})
            .AddColumn(Localization::WSLCCLI_TableHeaderImage(), {.MaxWidth = 20, .Overflow = Shrink})
            .AddColumn(Localization::WSLCCLI_TableHeaderCommand(), {.Overflow = Shrink})
            .AddColumn(Localization::WSLCCLI_TableHeaderService(), {.Overflow = Shrink})
            .AddColumn(Localization::WSLCCLI_TableHeaderCreated(), {.Overflow = Shrink})
            .AddColumn(Localization::WSLCCLI_TableHeaderStatus(), {.Overflow = Shrink})
            .AddColumn(Localization::WSLCCLI_TableHeaderPorts(), {.Overflow = Shrink});

        table.Reserve(containers.size());
        for (const auto& container : containers)
        {
            const auto entry = ToContainerOutput(container, trunc, FormatType::Table);

            Row row;
            row.AddCell(MultiByteToWide(entry.Names))
                .AddCell(MultiByteToWide(entry.Image))
                .AddCell(MultiByteToWide(entry.Command))
                .AddCell(MultiByteToWide(ComposeService::GetServiceName(container)))
                .AddCell(MultiByteToWide(entry.RunningFor))
                .AddCell(MultiByteToWide(entry.Status))
                .AddCell(MultiByteToWide(entry.Ports));

            table.AddRow(std::move(row));
        }

        return table;
    }

} // namespace

void GetComposeContainers::operator()(CLIExecutionContext& context) const
{
    auto& session = context.Data.Get<Data::Session>();
    const auto& project = context.Data.Get<Data::ComposeProject>();

    // Document-backed selections are validated against the compose model while resolving the project key. A project-key
    // selection only filters by service label.
    const auto projectKey = ComposeService::ResolveProjectKey(context.Terminal, session, project, context.CreateCancelEvent());
    const bool all = context.Args.GetValue<ArgType::All>(m_allByDefault);
    context.Data.Add<Data::Containers>(ComposeService::ListContainers(session, projectKey, all, project.Services));
}

void FormatComposePsOutput(CLIExecutionContext& context)
{
    WI_ASSERT(context.Data.Contains(Data::Containers));
    const auto& containers = context.Data.Get<Data::Containers>();
    const bool trunc = !context.Args.GetValue<ArgType::NoTrunc>();

    if (context.Args.GetValue<ArgType::Services>())
    {
        context.Data.Add<Data::Table>(FormatComposeServices(containers));
        return;
    }

    if (context.Args.GetValue<ArgType::Quiet>())
    {
        context.Data.Add<Data::Table>(FormatComposeContainerIds(containers, trunc));
        return;
    }

    switch (context.Args.GetValue<ArgType::Format>(FormatType::Table))
    {
    case FormatType::Json:
        context.Data.Add<Data::Json>(FormatComposeContainersJson(containers, trunc));
        break;
    case FormatType::Table:
        context.Data.Add<Data::Table>(FormatComposeContainersTable(containers, trunc));
        break;
    default:
        THROW_HR(E_UNEXPECTED);
    }
}

void UpCompose(CLIExecutionContext& context)
{
    auto& session = context.Data.Get<Data::Session>();
    const auto cancelEvent = context.CreateCancelEvent(CLIExecutionContext::CancellationMode::GracefulAndForce);
    const auto forceCancelEvent = context.CreateForceCancelEvent();
    context.ExitCode = ComposeService::Up(context.Terminal, session, context.Data.Get<Data::ComposeProject>(), cancelEvent, forceCancelEvent);
}

} // namespace wsl::windows::wslc::task
