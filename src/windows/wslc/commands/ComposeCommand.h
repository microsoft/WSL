/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ComposeCommand.h

Abstract:

    Declares the minimal compose command tree.

--*/

#pragma once

#include "Command.h"

namespace wsl::windows::wslc {

struct ComposeCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"compose";
    ComposeCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }

    std::vector<Argument> GetGlobalArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    std::vector<std::unique_ptr<Command>> CreateCommands() const override;
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

struct ComposeAttachCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"attach";
    ComposeAttachCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }

    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

struct ComposeCreateCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"create";
    ComposeCreateCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }

    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

struct ComposeKillCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"kill";
    ComposeKillCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }

    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

struct ComposeListCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"list";
    ComposeListCommand(const std::wstring& parent) : Command(CommandName, {L"ls"}, parent)
    {
    }

    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

struct ComposeLogsCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"logs";
    ComposeLogsCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }

    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

struct ComposePsCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"ps";
    ComposePsCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }

    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

struct ComposeRemoveCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"remove";
    ComposeRemoveCommand(const std::wstring& parent) : Command(CommandName, {L"delete", L"rm"}, parent)
    {
    }

    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

struct ComposeRestartCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"restart";
    ComposeRestartCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }

    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};
struct ComposeStartCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"start";
    ComposeStartCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }

    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

struct ComposeStopCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"stop";
    ComposeStopCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }

    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

struct ComposeUpCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"up";
    ComposeUpCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }

    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

} // namespace wsl::windows::wslc
