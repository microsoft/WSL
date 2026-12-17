/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ComposeService.h

Abstract:

    Defines minimal compose CLI operations.

--*/

#pragma once

#include "ComposeModel.h"
#include "ContainerModel.h"
#include "SessionModel.h"
#include "Terminal.h"

namespace wsl::windows::wslc::services {

using namespace wsl::windows::wslc::cli;

struct ComposeService
{
    static std::wstring FormatProjectStatus(const WSLCComposeProjectSummary& project, models::FormatType format);
    static std::vector<models::ComposeProjectInformation> List(models::Session& session, bool all, models::FormatType format = models::FormatType::Table);
    static void Create(Terminal& terminal, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent);
    static int Up(Terminal& terminal, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent, HANDLE forceCancelEvent);
    static void Start(Terminal& terminal, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent);
    static int Attach(Terminal& terminal, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent);
    static void Stop(Terminal& terminal, models::Session& session, const models::ComposeProject& project, ULONG timeout, HANDLE cancelEvent);
    static void Remove(Terminal& terminal, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent);
    static void Down(Terminal& terminal, models::Session& session, const models::ComposeProject& project, const WSLCComposeDownOptions& options, HANDLE cancelEvent);
    static void ForceKill(Terminal& terminal, models::Session& session, const std::string& projectKey);

    // Returns the number of running containers that were signaled.
    static size_t Kill(Terminal& terminal, models::Session& session, const models::ComposeProject& project, WSLCSignal signal, HANDLE cancelEvent);

    static std::string ResolveProjectKey(Terminal& terminal, models::Session& session, const models::ComposeProject& project, HANDLE cancelEvent);

    // Lists the project's containers sorted by name; stopped containers are included when all is set.
    static std::vector<models::ContainerInformation> ListContainers(models::Session& session, const std::string& projectKey, bool all);
    static std::string GetServiceName(const models::ContainerInformation& container);

    // Returns the distinct service names of the containers, sorted.
    static std::vector<std::string> ListServices(const std::vector<models::ContainerInformation>& containers);
    static int Logs(models::Session& session, const std::vector<models::ContainerInformation>& containers, const models::ContainerLogsOptions& options, HANDLE cancelEvent);
};
} // namespace wsl::windows::wslc::services
