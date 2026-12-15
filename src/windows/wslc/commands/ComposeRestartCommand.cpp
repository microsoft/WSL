/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ComposeRestartCommand.cpp

Abstract:

    Implements the Compose restart command.

--*/

#include "precomp.h"
#include "ComposeCommand.h"
#include "ComposeTasks.h"
#include "SessionTasks.h"
#include "Task.h"

using namespace wsl::windows::wslc::task;
using namespace wsl::shared;

namespace wsl::windows::wslc {

std::vector<Argument> ComposeRestartCommand::GetArguments() const
{
    return {
        Argument::Create(ArgType::Timeout),
    };
}

std::wstring ComposeRestartCommand::ShortDescription() const
{
    return Localization::WSLCCLI_ComposeRestartDesc();
}

std::wstring ComposeRestartCommand::LongDescription() const
{
    return Localization::WSLCCLI_ComposeRestartLongDesc();
}

void ComposeRestartCommand::ExecuteInternal(CLIExecutionContext& context) const
{
    context << ResolveSession << ResolveComposeProject(ComposeProjectSelection::NameWithoutFiles) << RestartCompose;
}

} // namespace wsl::windows::wslc