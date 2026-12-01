/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ContainerTasks.h

Abstract:

    Declaration of container command execution tasks.

--*/
#pragma once
#include "CLIExecutionContext.h"
#include "ContainerModel.h"
#include "Task.h"

using wsl::windows::wslc::execution::CLIExecutionContext;

namespace wsl::windows::wslc::task {

// Builds the list representation of a container shared by table and json output.
wsl::windows::wslc::models::ContainerOutputInformation ToContainerOutput(
    const wsl::windows::wslc::models::ContainerInformation& container, bool truncate, wsl::windows::wslc::models::FormatType format);

// Reads the logs arguments. Arguments the command does not define resolve to their unset value.
wsl::windows::wslc::models::ContainerLogsOptions GetLogsOptions(CLIExecutionContext& context);

struct AttachContainer : public Task
{
    AttachContainer(const std::wstring& containerId) : m_containerId(containerId)
    {
    }
    void operator()(CLIExecutionContext& context) const override;

private:
    std::wstring m_containerId;
};

void CreateContainer(CLIExecutionContext& context);
void ContainerCp(CLIExecutionContext& context);
void ExecContainer(CLIExecutionContext& context);
void ExportContainer(CLIExecutionContext& context);
void FormatContainerOutput(CLIExecutionContext& context);

// Collects the stats before building the output.
void FormatContainerStatsOutput(CLIExecutionContext& context);
void GetContainers(CLIExecutionContext& context);
void InspectContainers(CLIExecutionContext& context);
void KillContainers(CLIExecutionContext& context);
void PruneContainers(CLIExecutionContext& context);
void RemoveContainers(CLIExecutionContext& context);
void RestartContainers(CLIExecutionContext& context);
void RunContainer(CLIExecutionContext& context);
void SetContainerOptionsFromArgs(CLIExecutionContext& context);
void StartContainer(CLIExecutionContext& context);
void StopContainers(CLIExecutionContext& context);
void ViewContainerLogs(CLIExecutionContext& context);
} // namespace wsl::windows::wslc::task
