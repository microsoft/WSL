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
    // A nonempty services list restricts the kill to those services' running containers.
    static void ForceKill(Terminal& terminal, models::Session& session, const std::string& projectKey, const std::vector<std::string>& services = {});
};
} // namespace wsl::windows::wslc::services
