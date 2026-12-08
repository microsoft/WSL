/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ComposePsCommand.cpp

Abstract:

    Implements the Compose ps command.

--*/

#include "precomp.h"
#include "CommonTasks.h"
#include "ComposeCommand.h"
#include "ComposeTasks.h"
#include "SessionTasks.h"
#include "Task.h"

using namespace wsl::windows::wslc::task;
using namespace wsl::shared;

namespace wsl::windows::wslc {

std::vector<Argument> ComposePsCommand::GetArguments() const
{
    return {
        Argument::Create(ArgType::All),
        Argument::Create(ArgType::Format),
        Argument::Create(ArgType::NoTrunc),
        Argument::Create(ArgType::Quiet),
        Argument::Create(ArgType::Services),
        Argument::Create(ArgType::ComposeServices, {.Limit = Limit::Unlimited}),
    };
}

std::wstring ComposePsCommand::ShortDescription() const
{
    return Localization::WSLCCLI_ComposePsDesc();
}

std::wstring ComposePsCommand::LongDescription() const
{
    return Localization::WSLCCLI_ComposePsLongDesc();
}

void ComposePsCommand::ExecuteInternal(CLIExecutionContext& context) const
{
    context << ResolveSession                                                //
            << ResolveComposeProject(ComposeProjectSelection::NamePreferred) //
            << GetComposeContainers(false)                                   //
            << FormatComposePsOutput                                         //
            << PrintFormattedOutput;
}

} // namespace wsl::windows::wslc