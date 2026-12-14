// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include "CLIExecutionContext.h"
#include "ComposeModel.h"
#include "Task.h"

using wsl::windows::wslc::execution::CLIExecutionContext;

namespace wsl::windows::wslc::task {

// How a subcommand identifies its project when a project name is supplied.
enum class ComposeProjectSelection
{
    // Always load the project from its compose files.
    Files,

    // Use the project name when no compose files are supplied.
    NameWithoutFiles,

    // Use the project name whenever it is supplied.
    NamePreferred,
};

wsl::windows::wslc::models::ComposeProject ResolveComposeProjectFromArgs(
    wsl::windows::wslc::argument::ArgMap& args, ComposeProjectSelection selection, const std::filesystem::path& currentDirectory);

struct ResolveComposeProject : public Task
{
    ResolveComposeProject(ComposeProjectSelection selection) : m_selection(selection)
    {
    }

    void operator()(CLIExecutionContext& context) const override;

private:
    ComposeProjectSelection m_selection;
};

// Adds the project's containers to Data::Containers. Stopped containers are included when --all is
// passed, or when the command has no --all argument and allByDefault is set.
struct GetComposeContainers : public Task
{
    GetComposeContainers(bool allByDefault) : m_allByDefault(allByDefault)
    {
    }

    void operator()(CLIExecutionContext& context) const override;

private:
    bool m_allByDefault;
};

void AttachCompose(CLIExecutionContext& context);
void CreateCompose(CLIExecutionContext& context);
void FormatComposeOutput(CLIExecutionContext& context);
void FormatComposePsOutput(CLIExecutionContext& context);
void GetComposeProjects(CLIExecutionContext& context);
void KillCompose(CLIExecutionContext& context);
void LogsCompose(CLIExecutionContext& context);
void RemoveCompose(CLIExecutionContext& context);
void RestartCompose(CLIExecutionContext& context);
void StartCompose(CLIExecutionContext& context);
void StopCompose(CLIExecutionContext& context);
void UpCompose(CLIExecutionContext& context);

} // namespace wsl::windows::wslc::task
