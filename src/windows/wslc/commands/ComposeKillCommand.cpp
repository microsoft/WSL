/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ComposeKillCommand.cpp

Abstract:

    Implements the Compose kill command.

--*/

#include "precomp.h"
#include "ComposeCommand.h"
#include "ComposeTasks.h"
#include "SessionTasks.h"
#include "Task.h"

using namespace wsl::windows::wslc::task;
using namespace wsl::shared;

namespace wsl::windows::wslc {

std::vector<Argument> ComposeKillCommand::GetArguments() const
{
    return {
        Argument::Create(ArgType::ComposeServices, {.Limit = Limit::Unlimited}),
        Argument::Create(ArgType::Signal),
    };
}

std::wstring ComposeKillCommand::ShortDescription() const
{
    return Localization::WSLCCLI_ComposeKillDesc();
}

std::wstring ComposeKillCommand::LongDescription() const
{
    return Localization::WSLCCLI_ComposeKillLongDesc();
}

void ComposeKillCommand::ExecuteInternal(CLIExecutionContext& context) const
{
    context << ResolveSession                                                   //
            << ResolveComposeProject(ComposeProjectSelection::NameWithoutFiles) //
            << KillCompose;
}

} // namespace wsl::windows::wslc