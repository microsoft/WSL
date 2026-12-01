/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ComposeLogsCommand.cpp

Abstract:

    Implements the Compose logs command.

--*/

#include "precomp.h"
#include "ComposeCommand.h"
#include "ComposeTasks.h"
#include "SessionTasks.h"
#include "Task.h"

using namespace wsl::windows::wslc::task;
using namespace wsl::shared;

namespace wsl::windows::wslc {

std::vector<Argument> ComposeLogsCommand::GetArguments() const
{
    return {
        Argument::Create(ArgType::Follow),
        Argument::Create(ArgType::Since),
        Argument::Create(ArgType::Tail),
        Argument::Create(ArgType::Timestamps),
        Argument::Create(ArgType::Until),
    };
}

std::wstring ComposeLogsCommand::ShortDescription() const
{
    return Localization::WSLCCLI_ComposeLogsDesc();
}

std::wstring ComposeLogsCommand::LongDescription() const
{
    return Localization::WSLCCLI_ComposeLogsLongDesc();
}

void ComposeLogsCommand::ExecuteInternal(CLIExecutionContext& context) const
{
    context << ResolveSession                                                //
            << ResolveComposeProject(ComposeProjectSelection::NamePreferred) //
            << GetComposeContainers(true)                                    //
            << LogsCompose;
}

} // namespace wsl::windows::wslc