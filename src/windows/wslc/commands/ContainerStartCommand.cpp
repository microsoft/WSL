/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ContainerStartCommand.cpp

Abstract:

    Implementation of command execution logic.

--*/

#include "ContainerCommand.h"
#include "CLIExecutionContext.h"
#include "ContainerTasks.h"
#include "SessionTasks.h"
#include "Task.h"

using namespace wsl::windows::wslc::execution;
using namespace wsl::windows::wslc::task;
using namespace wsl::shared;

namespace wsl::windows::wslc {
// Container Start Command
std::vector<Argument> ContainerStartCommand::GetArguments() const
{
    return {
        Argument::Create(ArgType::ContainerId, {.Required = true, .Limit = Limit::Unlimited}),
        Argument::Create(ArgType::Attach),
        Argument::Create(ArgType::Interactive), // NYI
    };
}

std::wstring ContainerStartCommand::ShortDescription() const
{
    return Localization::WSLCCLI_ContainerStartDesc();
}

std::wstring ContainerStartCommand::LongDescription() const
{
    return Localization::WSLCCLI_ContainerStartLongDesc();
}

void ContainerStartCommand::ValidateArgumentsInternal(ArgMap& execArgs) const
{
    if (execArgs.GetValue<ArgType::Attach>() && execArgs.Count(ArgType::ContainerId) > 1)
    {
        throw ArgumentException(
            Localization::WSLCCLI_ContainerStartAttachMultipleError(), GetArgumentsForHelp({ArgType::Attach, ArgType::ContainerId}));
    }
}

void ContainerStartCommand::ExecuteInternal(CLIExecutionContext& context) const
{
    context << ResolveSession << StartContainers;
}
} // namespace wsl::windows::wslc
