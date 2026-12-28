/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ContainerCommand.h

Abstract:

    Declaration of command classes and interfaces.

--*/
#pragma once
#include "Command.h"

namespace wsl::windows::wslc {
// Root Container Command
struct ContainerCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"container";
    ContainerCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    std::vector<std::unique_ptr<Command>> CreateCommands() const override;
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

// Attach Command
struct ContainerAttachCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"attach";
    ContainerAttachCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

// Create Command
struct ContainerCreateCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"create";
    ContainerCreateCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ValidateArgumentsInternal(ArgMap& execArgs) const override;
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

// Cp Command
struct ContainerCpCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"cp";
    ContainerCpCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

// Exec Command
struct ContainerExecCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"exec";
    ContainerExecCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

// Export Command
struct ContainerExportCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"export";
    ContainerExportCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

// Inspect Command
struct ContainerInspectCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"inspect";
    ContainerInspectCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

// Kill Command
struct ContainerKillCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"kill";
    ContainerKillCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

// List Command
struct ContainerListCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"list";
    ContainerListCommand(const std::wstring& parent) : Command(CommandName, {L"ls", L"ps"}, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
    void ValidateArgumentsInternal(ArgMap& execArgs) const override;
};

// Logs Command
struct ContainerLogsCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"logs";
    ContainerLogsCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

// Remove Command
struct ContainerRemoveCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"remove";
    ContainerRemoveCommand(const std::wstring& parent) : Command(CommandName, {L"delete", L"rm"}, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

// Restart Command
struct ContainerRestartCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"restart";
    ContainerRestartCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

// Run Command
struct ContainerRunCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"run";
    ContainerRunCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ValidateArgumentsInternal(ArgMap& execArgs) const override;
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

// Start Command
struct ContainerStartCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"start";
    ContainerStartCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ValidateArgumentsInternal(ArgMap& execArgs) const override;
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

// Stats Command
struct ContainerStatsCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"stats";
    ContainerStatsCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

// Stop Command
struct ContainerStopCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"stop";
    ContainerStopCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};

// Prune Command
struct ContainerPruneCommand final : public Command
{
    constexpr static std::wstring_view CommandName = L"prune";
    ContainerPruneCommand(const std::wstring& parent) : Command(CommandName, parent)
    {
    }
    std::vector<Argument> GetArguments() const override;
    std::wstring ShortDescription() const override;
    std::wstring LongDescription() const override;

protected:
    void ExecuteInternal(CLIExecutionContext& context) const override;
};
} // namespace wsl::windows::wslc
