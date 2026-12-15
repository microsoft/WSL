/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ComposeDownCommand.cpp

Abstract:

    Implements the Compose down command.

--*/

#include "precomp.h"
#include "ComposeCommand.h"
#include "ComposeTasks.h"
#include "SessionTasks.h"
#include "Task.h"

using namespace wsl::windows::wslc::task;
using namespace wsl::shared;

namespace wsl::windows::wslc {

std::vector<Argument> ComposeDownCommand::GetArguments() const
{
    return {
        Argument::Create(ArgType::RemoveOrphans),
        Argument::Create(ArgType::Rmi),
        Argument::Create(ArgType::Timeout),
        Argument::Create(ArgType::Volumes),
    };
}

std::wstring ComposeDownCommand::ShortDescription() const
{
    return Localization::WSLCCLI_ComposeDownDesc();
}

std::wstring ComposeDownCommand::LongDescription() const
{
    return Localization::WSLCCLI_ComposeDownLongDesc();
}

void ComposeDownCommand::ExecuteInternal(CLIExecutionContext& context) const
{
    context << ResolveSession << ResolveComposeProject(ComposeProjectSelection::NameWithoutFiles) << DownCompose;
}

} // namespace wsl::windows::wslc
