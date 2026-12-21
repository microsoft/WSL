/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ComposeCommand.cpp

Abstract:

    Implements the minimal compose command tree.

--*/

#include "precomp.h"
#include "ComposeCommand.h"

using namespace wsl::shared;

namespace wsl::windows::wslc {

std::vector<std::unique_ptr<Command>> ComposeCommand::CreateCommands() const
{
    std::vector<std::unique_ptr<Command>> commands;
    commands.push_back(std::make_unique<ComposeAttachCommand>(FullName()));
    commands.push_back(std::make_unique<ComposeCreateCommand>(FullName()));
    commands.push_back(std::make_unique<ComposeKillCommand>(FullName()));
    commands.push_back(std::make_unique<ComposeListCommand>(FullName()));
    commands.push_back(std::make_unique<ComposeLogsCommand>(FullName()));
    commands.push_back(std::make_unique<ComposePsCommand>(FullName()));
    commands.push_back(std::make_unique<ComposeRemoveCommand>(FullName()));
    commands.push_back(std::make_unique<ComposeStartCommand>(FullName()));
    commands.push_back(std::make_unique<ComposeStopCommand>(FullName()));
    commands.push_back(std::make_unique<ComposeUpCommand>(FullName()));
    return commands;
}

std::vector<Argument> ComposeCommand::GetGlobalArguments() const
{
    return {
        CreateGlobalArgument(ArgType::ComposeFile, {.Limit = Limit::Unlimited}),
        CreateGlobalArgument(ArgType::EnvFile, {.Limit = Limit::Unlimited}),
        CreateGlobalArgument(ArgType::ComposeProjectDirectory),
        CreateGlobalArgument(ArgType::ComposeProjectName),
    };
}

std::wstring ComposeCommand::ShortDescription() const
{
    return Localization::WSLCCLI_ComposeCommandDesc();
}

std::wstring ComposeCommand::LongDescription() const
{
    return Localization::WSLCCLI_ComposeCommandLongDesc();
}

void ComposeCommand::ExecuteInternal(CLIExecutionContext& context) const
{
    OutputHelp(context.Terminal);
}

} // namespace wsl::windows::wslc
