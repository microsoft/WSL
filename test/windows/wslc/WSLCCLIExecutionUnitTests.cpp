/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    WSLCCLIExecutionUnitTests.cpp

Abstract:

    This file contains unit tests for WSLC CLI command execution.

--*/

#include "precomp.h"
#include "Common.h"
#include "WSLCCLITestHelpers.h"

#include "SessionModel.h"

#include "AsyncExecution.h"
#include "Command.h"
#include "Invocation.h"
#include "RootCommand.h"
#include "ArgumentValidation.h"
#include "ComposeTasks.h"
#include "ContainerCommand.h"
#include "ContainerTasks.h"
#include "ComposeService.h"

using namespace wsl::windows::wslc;
using namespace wsl::windows::wslc::cli;
using namespace wsl::windows::cli::table;
using namespace WSLCTestHelpers;
using namespace WEX::Logging;
using namespace WEX::Common;
using namespace WEX::TestExecution;

namespace WSLCCLIExecutionUnitTests {
namespace {
    class ScopedTempDirectory
    {
    public:
        explicit ScopedTempDirectory(std::wstring_view identifier)
        {
            // Keep only the unqualified name so a __FUNCTIONW__ identifier is a valid directory name.
            if (const auto separator = identifier.rfind(L"::"); separator != std::wstring_view::npos)
            {
                identifier.remove_prefix(separator + 2);
            }

            m_path = std::filesystem::temp_directory_path() / (std::wstring{L"wslc_ut_"} + std::wstring{identifier});
            std::filesystem::remove_all(m_path);
            std::filesystem::create_directories(m_path);
            m_path = std::filesystem::canonical(m_path);
        }

        ~ScopedTempDirectory()
        {
            std::error_code error;
            std::filesystem::remove_all(m_path, error);
        }

        NON_COPYABLE(ScopedTempDirectory);
        NON_MOVABLE(ScopedTempDirectory);

        const std::filesystem::path& Path() const
        {
            return m_path;
        }

        std::filesystem::path AddFile(const std::filesystem::path& relativePath) const
        {
            auto path = m_path / relativePath;
            std::filesystem::create_directories(path.parent_path());
            std::ofstream file(path);
            THROW_HR_IF(E_FAIL, !file.is_open());
            return path;
        }

    private:
        std::filesystem::path m_path;
    };

// Creates a temp directory named after the calling test method.
#define SCOPED_TEMP_DIRECTORY(name) ScopedTempDirectory name(__FUNCTIONW__)

    wsl::windows::wslc::models::ComposeProject ResolveProject(
        std::vector<std::wstring> commandLine, task::ComposeProjectSelection selection, const std::filesystem::path& currentDirectory)
    {
        CLIExecutionContext context;
        CommandInvocation invocation{std::make_unique<RootCommand>(), std::move(commandLine)};
        invocation.ParseCommandLine(context);
        return task::ResolveComposeProjectFromArgs(context.Args, selection, currentDirectory);
    }

    const wsl::windows::wslc::models::ComposeProjectFiles& ProjectFiles(const wsl::windows::wslc::models::ComposeProject& project)
    {
        const auto* files = std::get_if<wsl::windows::wslc::models::ComposeProjectFiles>(&project.Value);
        THROW_HR_IF(E_UNEXPECTED, files == nullptr);
        return *files;
    }

    void VerifyResolveFails(std::vector<std::wstring> commandLine, task::ComposeProjectSelection selection, const std::filesystem::path& currentDirectory, HRESULT expected)
    {
        VERIFY_THROWS_SPECIFIC(
            ResolveProject(std::move(commandLine), selection, currentDirectory),
            wil::ResultException,
            [expected](const wil::ResultException& e) { return e.GetErrorCode() == expected; });
    }

    struct TestUpCommand final : Command
    {
        TestUpCommand(const std::wstring& parent) : Command(L"up", parent)
        {
        }

        std::vector<Argument> GetArguments() const override
        {
            return {Argument::Create(ArgType::Detach)};
        }

        std::wstring ShortDescription() const override
        {
            return L"Scoped global leaf";
        }

        std::wstring LongDescription() const override
        {
            return ShortDescription();
        }

    protected:
        void ExecuteInternal(CLIExecutionContext&) const override
        {
        }
    };

    struct TestComposeCommand final : Command
    {
        TestComposeCommand(const std::wstring& parent) : TestComposeCommand(L"compose", parent)
        {
        }

        TestComposeCommand(std::wstring_view name, const std::wstring& parent) : Command(name, parent)
        {
        }

        std::vector<Argument> GetGlobalArguments() const override
        {
            return {CreateGlobalArgument(ArgType::Progress)};
        }

        std::wstring ShortDescription() const override
        {
            return L"Scoped global command";
        }

        std::wstring LongDescription() const override
        {
            return ShortDescription();
        }

    protected:
        std::vector<std::unique_ptr<Command>> CreateCommands() const override
        {
            std::vector<std::unique_ptr<Command>> commands;
            commands.emplace_back(std::make_unique<TestUpCommand>(FullName()));
            return commands;
        }

        void ExecuteInternal(CLIExecutionContext&) const override
        {
        }
    };

    struct TestRootCommand final : Command
    {
        TestRootCommand() : Command(L"root", L"")
        {
        }

        std::vector<Argument> GetGlobalArguments() const override
        {
            return {CreateGlobalArgument(ArgType::Session)};
        }

        std::wstring ShortDescription() const override
        {
            return L"Scoped global root";
        }

        std::wstring LongDescription() const override
        {
            return ShortDescription();
        }

    protected:
        std::vector<std::unique_ptr<Command>> CreateCommands() const override
        {
            std::vector<std::unique_ptr<Command>> commands;
            commands.emplace_back(std::make_unique<TestComposeCommand>(FullName()));
            return commands;
        }

        void ExecuteInternal(CLIExecutionContext&) const override
        {
        }
    };

    struct TestPositionalCommand final : Command
    {
        TestPositionalCommand(const std::wstring& parent) : Command(L"show", parent)
        {
        }

        std::vector<Argument> GetArguments() const override
        {
            return {Argument::Create(ArgType::ImageId, {.Required = true})};
        }

        std::wstring ShortDescription() const override
        {
            return L"Positional leaf";
        }

        std::wstring LongDescription() const override
        {
            return ShortDescription();
        }

    protected:
        void ExecuteInternal(CLIExecutionContext&) const override
        {
        }
    };

    struct TraversalTrackingCommand final : Command
    {
        TraversalTrackingCommand(const std::wstring& parent, size_t& traversalCount) :
            Command(L"unrelated", parent), m_traversalCount(traversalCount)
        {
        }

        std::wstring ShortDescription() const override
        {
            return L"Tracks lazy subtree traversal";
        }

        std::wstring LongDescription() const override
        {
            return ShortDescription();
        }

        std::vector<Argument> GetGlobalArguments() const override
        {
            return {CreateGlobalArgument(ArgType::Progress)};
        }

    protected:
        std::vector<std::unique_ptr<Command>> CreateCommands() const override
        {
            ++m_traversalCount;
            return {};
        }

        void ExecuteInternal(CLIExecutionContext&) const override
        {
        }

    private:
        size_t& m_traversalCount;
    };

    struct PositionalTestRootCommand final : Command
    {
        PositionalTestRootCommand(size_t& traversalCount) : Command(L"root", L""), m_traversalCount(traversalCount)
        {
        }

        std::vector<Argument> GetGlobalArguments() const override
        {
            return {CreateGlobalArgument(ArgType::Session)};
        }

        std::wstring ShortDescription() const override
        {
            return L"Positional test root";
        }

        std::wstring LongDescription() const override
        {
            return ShortDescription();
        }

    protected:
        std::vector<std::unique_ptr<Command>> CreateCommands() const override
        {
            std::vector<std::unique_ptr<Command>> commands;
            commands.emplace_back(std::make_unique<TestPositionalCommand>(FullName()));
            commands.emplace_back(std::make_unique<TraversalTrackingCommand>(FullName(), m_traversalCount));
            return commands;
        }

        void ExecuteInternal(CLIExecutionContext&) const override
        {
        }

    private:
        size_t& m_traversalCount;
    };

    struct EnvironmentTestLeafCommand final : Command
    {
        EnvironmentTestLeafCommand(const std::wstring& parent) : Command(L"leaf", parent)
        {
        }

        std::wstring ShortDescription() const override
        {
            return L"Environment test leaf";
        }

        std::wstring LongDescription() const override
        {
            return ShortDescription();
        }

    protected:
        void ExecuteInternal(CLIExecutionContext&) const override
        {
        }
    };

    struct ValidationTestLeafCommand final : Command
    {
        ValidationTestLeafCommand(const std::wstring& parent, size_t& validationCount, bool& sawDetach) :
            Command(L"leaf", parent), m_validationCount(validationCount), m_sawDetach(sawDetach)
        {
        }

        std::vector<Argument> GetArguments() const override
        {
            return {
                Argument::Create(ArgType::Name, {.Name = L"session", .Alias = L"s"}),
                Argument::Create(ArgType::Detach),
            };
        }

        std::wstring ShortDescription() const override
        {
            return L"Validation test leaf";
        }

        std::wstring LongDescription() const override
        {
            return ShortDescription();
        }

    protected:
        void ValidateArgumentsInternal(ArgMap& arguments) const override
        {
            ++m_validationCount;
            m_sawDetach = arguments.GetValue<ArgType::Detach>();
        }

        void ExecuteInternal(CLIExecutionContext&) const override
        {
        }

    private:
        size_t& m_validationCount;
        bool& m_sawDetach;
    };

    struct ValidationTestRootCommand final : Command
    {
        ValidationTestRootCommand(size_t& rootValidationCount, bool& sawSession, size_t& leafValidationCount, bool& sawDetach) :
            Command(L"root", L""),
            m_rootValidationCount(rootValidationCount),
            m_sawSession(sawSession),
            m_leafValidationCount(leafValidationCount),
            m_sawDetach(sawDetach)
        {
        }

        std::vector<Argument> GetGlobalArguments() const override
        {
            return {CreateGlobalArgument(ArgType::Session, {.Alias = L"s"})};
        }

        std::wstring ShortDescription() const override
        {
            return L"Validation test root";
        }

        std::wstring LongDescription() const override
        {
            return ShortDescription();
        }

    protected:
        std::vector<std::unique_ptr<Command>> CreateCommands() const override
        {
            std::vector<std::unique_ptr<Command>> commands;
            commands.emplace_back(std::make_unique<ValidationTestLeafCommand>(FullName(), m_leafValidationCount, m_sawDetach));
            return commands;
        }

        void ValidateArgumentsInternal(ArgMap& arguments) const override
        {
            ++m_rootValidationCount;
            m_sawSession = arguments.GetValue<ArgType::Session>() == L"foo";
        }

        void ExecuteInternal(CLIExecutionContext&) const override
        {
        }

    private:
        size_t& m_rootValidationCount;
        bool& m_sawSession;
        size_t& m_leafValidationCount;
        bool& m_sawDetach;
    };

    struct LocalEnvironmentTestRootCommand final : Command
    {
        LocalEnvironmentTestRootCommand() : Command(L"root", L"")
        {
        }

        std::vector<Argument> GetArguments() const override
        {
            return {Argument::Create(ArgType::NoColor, {.Flags = Flags::EnvironmentOnly})};
        }

        std::wstring ShortDescription() const override
        {
            return L"Local environment test root";
        }

        std::wstring LongDescription() const override
        {
            return ShortDescription();
        }

    protected:
        std::vector<std::unique_ptr<Command>> CreateCommands() const override
        {
            std::vector<std::unique_ptr<Command>> commands;
            commands.emplace_back(std::make_unique<EnvironmentTestLeafCommand>(FullName()));
            return commands;
        }

        void ExecuteInternal(CLIExecutionContext&) const override
        {
        }
    };

    struct GlobalEnvironmentTestRootCommand final : Command
    {
        GlobalEnvironmentTestRootCommand() : Command(L"root", L"")
        {
        }

        std::vector<Argument> GetGlobalArguments() const override
        {
            return {CreateGlobalArgument(ArgType::NoColor, {.Flags = Flags::EnvironmentOnly})};
        }

        std::wstring ShortDescription() const override
        {
            return L"Global environment test root";
        }

        std::wstring LongDescription() const override
        {
            return ShortDescription();
        }

    protected:
        std::vector<std::unique_ptr<Command>> CreateCommands() const override
        {
            std::vector<std::unique_ptr<Command>> commands;
            commands.emplace_back(std::make_unique<EnvironmentTestLeafCommand>(FullName()));
            return commands;
        }

        void ExecuteInternal(CLIExecutionContext&) const override
        {
        }
    };

    CommandInvocation ParseTestCommandLine(std::vector<std::wstring> arguments, CLIExecutionContext& context)
    {
        CommandInvocation invocation{std::make_unique<TestRootCommand>(), std::move(arguments)};
        invocation.ParseCommandLine(context);
        return invocation;
    }
} // namespace

// Helper structure to hold test data
struct CommandLineTestCase
{
    std::wstring commandLine;
    std::wstring expectedCommand;
    bool shouldSucceed;
};

class WSLCCLIExecutionUnitTests
{
    WSLC_TEST_CLASS(WSLCCLIExecutionUnitTests)

    TEST_CLASS_SETUP(TestClassSetup)
    {
        return true;
    }

    TEST_CLASS_CLEANUP(TestClassCleanup)
    {
        return true;
    }

    TEST_METHOD(ValidateArguments_RequiredOptionUsesLongName)
    {
        RootCommand command;
        ArgMap args;
        const std::vector<Argument> definitions{Argument::Create(ArgType::Password, {.Required = true})};

        try
        {
            command.ValidateArguments(args, definitions);
            VERIFY_FAIL(L"Expected ArgumentException");
        }
        catch (const ArgumentException& exception)
        {
            VERIFY_ARE_EQUAL(wsl::shared::Localization::WSLCCLI_RequiredArgumentOptionError(L"--password"), exception.Message());
        }
    }

    TEST_METHOD(TerminalOptions_NoColorIsAppliedAndFrozen)
    {
        {
            CLIExecutionContext context;

            context.ApplyTerminalOptions();
            VERIFY_IS_FALSE(context.Terminal.IsNoColor());

            VERIFY_THROWS_SPECIFIC(context.Args.Add<ArgType::NoColor>(true), wil::ResultException, [](const wil::ResultException& e) {
                return e.GetErrorCode() == E_ILLEGAL_METHOD_CALL;
            });
        }

        {
            CLIExecutionContext present;
            present.Args.Add<ArgType::NoColor>(true);
            present.ApplyTerminalOptions();
            VERIFY_IS_TRUE(present.Terminal.IsNoColor());

            VERIFY_NO_THROW(Argument::Create(ArgType::NoColor).Validate(present.Args));
            VERIFY_THROWS_SPECIFIC(present.Args.Remove(ArgType::NoColor), wil::ResultException, [](const wil::ResultException& e) {
                return e.GetErrorCode() == E_ILLEGAL_METHOD_CALL;
            });
        }
    }

    TEST_METHOD(CancellationRequestsWithoutSupport_AreNotHandled)
    {
        CLIExecutionContext context;

        VERIFY_IS_FALSE(context.RecordCancellationRequest());
        VERIFY_IS_FALSE(context.RecordCancellationRequest());
        VERIFY_ARE_EQUAL(0ul, context.CancellationCount.load());
    }

    TEST_METHOD(CancellationRequests_GracefulThenTerminate)
    {
        CLIExecutionContext context;
        const auto cancelEvent = context.CreateCancelEvent();

        VERIFY_IS_TRUE(context.RecordCancellationRequest());
        VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_OBJECT_0), WaitForSingleObject(cancelEvent, 0));
        VERIFY_IS_FALSE(context.RecordCancellationRequest());
        VERIFY_IS_FALSE(context.RecordCancellationRequest());
        VERIFY_ARE_EQUAL(3ul, context.CancellationCount.load());
    }

    TEST_METHOD(ComposeCancellationRequests_GracefulThenForceThenTerminate)
    {
        CLIExecutionContext context;
        const auto cancelEvent = context.CreateCancelEvent(CLIExecutionContext::CancellationMode::GracefulAndForce);
        const auto forceCancelEvent = context.CreateForceCancelEvent();

        VERIFY_IS_TRUE(context.RecordCancellationRequest());
        VERIFY_ARE_EQUAL(1ul, context.CancellationCount.load());
        VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_OBJECT_0), WaitForSingleObject(cancelEvent, 0));
        VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_TIMEOUT), WaitForSingleObject(forceCancelEvent, 0));

        VERIFY_IS_TRUE(context.RecordCancellationRequest());
        VERIFY_ARE_EQUAL(2ul, context.CancellationCount.load());
        VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_OBJECT_0), WaitForSingleObject(forceCancelEvent, 0));

        VERIFY_IS_FALSE(context.RecordCancellationRequest());
        VERIFY_ARE_EQUAL(3ul, context.CancellationCount.load());
    }

    TEST_METHOD(ComposeCancellationRequestsBeforeForceEventCreation_AreReplayed)
    {
        CLIExecutionContext context;
        const auto cancelEvent = context.CreateCancelEvent(CLIExecutionContext::CancellationMode::GracefulAndForce);

        VERIFY_IS_TRUE(context.RecordCancellationRequest());
        VERIFY_IS_TRUE(context.RecordCancellationRequest());

        const auto forceCancelEvent = context.CreateForceCancelEvent();

        VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_OBJECT_0), WaitForSingleObject(cancelEvent, 0));
        VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_OBJECT_0), WaitForSingleObject(forceCancelEvent, 0));
        VERIFY_ARE_EQUAL(2ul, context.CancellationCount.load());
        VERIFY_IS_FALSE(context.RecordCancellationRequest());
    }

    TEST_METHOD(EnvironmentArguments_RootGlobalAppliedBeforeParsing)
    {
        ScopedEnvVariable noColor{L"NO_COLOR", L""};
        CommandInvocation invocation{std::make_unique<RootCommand>(), {}};
        ArgMap arguments;

        invocation.ApplyRootEnvironmentOptions(arguments);

        VERIFY_IS_TRUE(arguments.GetValue<ArgType::NoColor>());
    }

    TEST_METHOD(EnvironmentArguments_LocalAppliedOnlyWhenCommandIsSelected)
    {
        ScopedEnvVariable noColor{L"NO_COLOR", L""};

        {
            CLIExecutionContext rootContext;
            CommandInvocation rootInvocation{std::make_unique<LocalEnvironmentTestRootCommand>(), {}};
            rootInvocation.ParseCommandLine(rootContext);
            VERIFY_IS_TRUE(rootContext.Args.GetValue<ArgType::NoColor>());
        }

        {
            CLIExecutionContext leafContext;
            CommandInvocation leafInvocation{std::make_unique<LocalEnvironmentTestRootCommand>(), std::vector<std::wstring>{L"leaf"}};
            leafInvocation.ParseCommandLine(leafContext);
            VERIFY_IS_FALSE(leafContext.Args.Contains(ArgType::NoColor));
        }
    }

    TEST_METHOD(EnvironmentArguments_GlobalAppliedToDescendant)
    {
        ScopedEnvVariable noColor{L"NO_COLOR", L""};
        CLIExecutionContext context;
        CommandInvocation invocation{std::make_unique<GlobalEnvironmentTestRootCommand>(), std::vector<std::wstring>{L"leaf"}};

        invocation.ParseCommandLine(context);

        VERIFY_IS_TRUE(context.Args.GetValue<ArgType::NoColor>());
    }

    TEST_METHOD(EnvironmentArguments_CommandLineUseIsRejected)
    {
        ScopedEnvVariable noColor{L"NO_COLOR"};
        CLIExecutionContext context;
        CommandInvocation invocation{std::make_unique<GlobalEnvironmentTestRootCommand>(), std::vector<std::wstring>{L"--no-color"}};

        try
        {
            invocation.ParseCommandLine(context);
            VERIFY_FAIL(L"Expected ArgumentException");
        }
        catch (const ArgumentException& exception)
        {
            VERIFY_ARE_EQUAL(wsl::shared::Localization::WSLCCLI_InvalidNameError(L"--no-color"), exception.Message());
        }
    }

    TEST_METHOD(ScopedGlobalArguments_AccumulateAcrossCommandScopes)
    {
        CLIExecutionContext context;
        const auto invocation =
            ParseTestCommandLine({L"--session", L"foo", L"compose", L"--progress", L"plain", L"up", L"--detach"}, context);

        VERIFY_ARE_EQUAL(std::wstring_view{L"up"}, invocation.Selected().Name());
        VERIFY_ARE_EQUAL(std::wstring{L"foo"}, context.Args.GetValue<ArgType::Session>());
        VERIFY_IS_TRUE(context.Args.Contains(ArgType::Progress));
        VERIFY_IS_TRUE(context.Args.GetValue<ArgType::Detach>());

        const auto compose = invocation.Selected().Parent();
        VERIFY_IS_TRUE(compose.has_value());
        VERIFY_ARE_EQUAL(std::wstring_view{L"compose"}, compose->get().Name());

        const auto root = compose->get().Parent();
        VERIFY_IS_TRUE(root.has_value());
        VERIFY_ARE_EQUAL(&invocation.Root(), &root->get());
        VERIFY_ARE_EQUAL(7u, invocation.OriginalArguments().size());
        VERIFY_ARE_EQUAL(invocation.OriginalArguments().size(), invocation.Position());
    }

    TEST_METHOD(ScopedGlobalArguments_HelpStopsParsingAtRequestedScope)
    {
        CLIExecutionContext context;
        const auto invocation = ParseTestCommandLine({L"compose", L"--help", L"--progress", L"plain"}, context);

        VERIFY_ARE_EQUAL(std::wstring_view{L"compose"}, invocation.Selected().Name());
        VERIFY_IS_TRUE(context.Args.GetValue<ArgType::Help>());
        VERIFY_IS_FALSE(context.Args.Contains(ArgType::Progress));
    }

    TEST_METHOD(ScopedGlobalArguments_PreserveOwningCommands)
    {
        const TestRootCommand root;
        const auto& compose = *root.GetCommands().front();
        const auto& up = *compose.GetCommands().front();
        const auto rootArguments = root.GetGlobalArguments();
        const auto composeArguments = compose.GetGlobalArguments();
        const auto commandArguments = up.GetScopedArguments(Scope::Command, Flags::None);

        VERIFY_ARE_EQUAL(1u, rootArguments.size());
        VERIFY_ARE_EQUAL(Scope::Global, rootArguments[0].Scope());
        VERIFY_ARE_EQUAL(ArgType::Session, rootArguments[0].Type());
        VERIFY_IS_TRUE(rootArguments[0].GlobalOwner().has_value());
        VERIFY_ARE_EQUAL(&root, &rootArguments[0].GlobalOwner()->get());

        VERIFY_ARE_EQUAL(1u, composeArguments.size());
        VERIFY_ARE_EQUAL(Scope::Global, composeArguments[0].Scope());
        VERIFY_ARE_EQUAL(ArgType::Progress, composeArguments[0].Type());
        VERIFY_IS_TRUE(composeArguments[0].GlobalOwner().has_value());
        VERIFY_ARE_EQUAL(&compose, &composeArguments[0].GlobalOwner()->get());

        const auto detach = std::ranges::find(commandArguments, ArgType::Detach, &Argument::Type);
        VERIFY_IS_TRUE(detach != commandArguments.end());
        VERIFY_ARE_EQUAL(Scope::Command, detach->Scope());
        VERIFY_IS_FALSE(detach->GlobalOwner().has_value());
    }

    TEST_METHOD(ScopedGlobalArguments_StandaloneArgumentOwnsItself)
    {
        const TestComposeCommand command{L"standalone"};
        const auto arguments = command.GetGlobalArguments();

        VERIFY_ARE_EQUAL(1u, arguments.size());
        VERIFY_ARE_EQUAL(Scope::Global, arguments[0].Scope());
        VERIFY_IS_TRUE(arguments[0].GlobalOwner().has_value());
        VERIFY_ARE_EQUAL(&command, &arguments[0].GlobalOwner()->get());
    }

    TEST_METHOD(ScopedGlobalArguments_HelpGroupsOptionsByOwner)
    {
        const TestRootCommand root;
        const auto& compose = *root.GetCommands().front();
        const auto& up = *compose.GetCommands().front();
        CaptureTerminal capture;

        up.OutputHelp(capture.terminal);

        const auto output = capture.captured();
        VERIFY_IS_TRUE(output.find(wsl::shared::Localization::WSLCCLI_HeadingScopedGlobalOptions(L"wslc")) != std::wstring::npos);
        VERIFY_IS_TRUE(output.find(wsl::shared::Localization::WSLCCLI_HeadingScopedGlobalOptions(L"compose")) != std::wstring::npos);
        VERIFY_IS_FALSE(output.find(wsl::shared::Localization::WSLCCLI_HeadingScopedGlobalOptions(L"wslc compose")) != std::wstring::npos);
    }

    TEST_METHOD(ScopedGlobalArguments_HelpExcludesEnvironmentOnlyOptions)
    {
        const RootCommand root;
        CaptureTerminal capture;

        root.OutputHelp(capture.terminal);

        const auto output = capture.captured();
        VERIFY_IS_TRUE(output.find(L"--session") != std::wstring::npos);
        VERIFY_IS_TRUE(output.find(L"--no-color") == std::wstring::npos);
    }

    TEST_METHOD(ScopedGlobalArguments_PositionalDoesNotTraverseUnrelatedSubtrees)
    {
        size_t traversalCount = 0;
        CLIExecutionContext context;
        CommandInvocation invocation{
            std::make_unique<PositionalTestRootCommand>(traversalCount), std::vector<std::wstring>{L"show", L"image"}};

        invocation.ParseCommandLine(context);

        VERIFY_ARE_EQUAL(std::wstring_view{L"show"}, invocation.Selected().Name());
        VERIFY_ARE_EQUAL(std::wstring{L"image"}, context.Args.GetValue<ArgType::ImageId>());
        VERIFY_ARE_EQUAL(0u, traversalCount);
    }

    TEST_METHOD(ScopedGlobalArguments_BareDashRemainsPositional)
    {
        size_t traversalCount = 0;
        CLIExecutionContext context;
        CommandInvocation invocation{
            std::make_unique<PositionalTestRootCommand>(traversalCount), std::vector<std::wstring>{L"show", L"-"}};

        invocation.ParseCommandLine(context);

        VERIFY_ARE_EQUAL(std::wstring{L"-"}, context.Args.GetValue<ArgType::ImageId>());
        VERIFY_IS_FALSE(context.Args.Contains(ArgType::Session));
    }

    TEST_METHOD(EndOfOptions_LaterTokensArePositional)
    {
        for (const auto token : {L"--session", L"--", L"-?"})
        {
            size_t traversalCount = 0;
            CLIExecutionContext context;
            CommandInvocation invocation{
                std::make_unique<PositionalTestRootCommand>(traversalCount), std::vector<std::wstring>{L"show", L"--", token}};

            invocation.ParseCommandLine(context);

            VERIFY_ARE_EQUAL(std::wstring{token}, context.Args.GetValue<ArgType::ImageId>());
            VERIFY_IS_FALSE(context.Args.Contains(ArgType::Session));
            VERIFY_IS_FALSE(context.Args.Contains(ArgType::Help));
        }
    }

    TEST_METHOD(EndOfOptions_RunImageAndCommandAfterSeparator)
    {
        CLIExecutionContext context;
        CommandInvocation invocation{
            std::make_unique<RootCommand>(), std::vector<std::wstring>{L"run", L"--", L"debian", L"--session", L"foo"}};

        invocation.ParseCommandLine(context);

        VERIFY_ARE_EQUAL(std::wstring{L"debian"}, context.Args.GetValue<ArgType::ImageId>());
        VERIFY_ARE_EQUAL(std::wstring{L"--session"}, context.Args.GetValue<ArgType::Command>());
        const auto& forwardArguments = context.Args.GetValue<ArgType::ForwardArgs>();
        VERIFY_ARE_EQUAL(1u, forwardArguments.size());
        VERIFY_ARE_EQUAL(std::wstring{L"foo"}, forwardArguments[0]);
        VERIFY_IS_FALSE(context.Args.Contains(ArgType::Session));
    }

    TEST_METHOD(EndOfOptions_SeparatorCanBeOptionValue)
    {
        CLIExecutionContext context;
        CommandInvocation invocation{
            std::make_unique<RootCommand>(), std::vector<std::wstring>{L"create", L"--name", L"--", L"debian"}};

        invocation.ParseCommandLine(context);

        VERIFY_ARE_EQUAL(std::wstring{L"--"}, context.Args.GetValue<ArgType::Name>());
        VERIFY_ARE_EQUAL(std::wstring{L"debian"}, context.Args.GetValue<ArgType::ImageId>());
    }

    TEST_METHOD(EndOfOptions_SubcommandCanFollowSeparatorAtEachLevel)
    {
        CLIExecutionContext context;
        const auto invocation =
            ParseTestCommandLine({L"--session", L"foo", L"--", L"compose", L"--progress", L"plain", L"--", L"up", L"--detach"}, context);

        VERIFY_ARE_EQUAL(std::wstring_view{L"up"}, invocation.Selected().Name());
        VERIFY_ARE_EQUAL(std::wstring{L"foo"}, context.Args.GetValue<ArgType::Session>());
        VERIFY_IS_TRUE(context.Args.Contains(ArgType::Progress));
        VERIFY_IS_TRUE(context.Args.GetValue<ArgType::Detach>());
    }

    TEST_METHOD(EndOfOptions_OptionsCannotFollowSeparatorBeforeSubcommand)
    {
        const std::vector<std::pair<std::vector<std::wstring>, std::wstring>> cases{
            {{L"--", L"--session", L"foo", L"compose", L"up"}, wsl::shared::Localization::WSLCCLI_InvalidNameError(L"--session")},
            {{L"compose", L"--", L"--progress", L"plain", L"up"}, wsl::shared::Localization::WSLCCLI_InvalidNameError(L"--progress")},
            {{L"--", L"--", L"compose", L"up"}, wsl::shared::Localization::WSLCCLI_ExtraPositionalError(L"compose")},
        };

        for (const auto& [arguments, expectedMessage] : cases)
        {
            CLIExecutionContext context;
            try
            {
                ParseTestCommandLine(arguments, context);
                VERIFY_FAIL(L"Expected ArgumentException");
            }
            catch (const ArgumentException& exception)
            {
                VERIFY_ARE_EQUAL(expectedMessage, exception.Message());
            }
        }
    }

    TEST_METHOD(EndOfOptions_HelpAndVersionCanFollowSeparatorBeforeSubcommand)
    {
        const std::vector<std::tuple<std::vector<std::wstring>, std::wstring_view, ArgType>> cases{
            {{L"--", L"--version"}, RootCommand::CommandName, ArgType::Version},
            {{L"--", L"--help"}, RootCommand::CommandName, ArgType::Help},
            {{L"container", L"--", L"--help"}, L"container", ArgType::Help},
        };

        for (const auto& [arguments, selected, option] : cases)
        {
            CLIExecutionContext context;
            CommandInvocation invocation{std::make_unique<RootCommand>(), std::vector<std::wstring>{arguments}};

            invocation.ParseCommandLine(context);

            VERIFY_ARE_EQUAL(selected, invocation.Selected().Name());
            VERIFY_IS_TRUE(context.Args.Contains(option));
        }
    }

    TEST_METHOD(EndOfOptions_ExecForwardsSeparatorAsCommand)
    {
        CLIExecutionContext context;
        CommandInvocation invocation{
            std::make_unique<RootCommand>(), std::vector<std::wstring>{L"container", L"exec", L"name", L"--"}};

        invocation.ParseCommandLine(context);

        VERIFY_ARE_EQUAL(std::wstring{L"name"}, context.Args.GetValue<ArgType::ContainerId>());
        VERIFY_ARE_EQUAL(std::wstring{L"--"}, context.Args.GetValue<ArgType::Command>());
    }

    TEST_METHOD(ScopedGlobalArguments_DetachedSubtreeFormatsChildInvocation)
    {
        const TestComposeCommand command{L"root"};
        const auto& child = *command.GetCommands().front();

        VERIFY_ARE_EQUAL(std::wstring{L"wslc compose up"}, child.FormatInvocation());
    }

    TEST_METHOD(ScopedGlobalArguments_DescendantGlobalAtRootIsUnknown)
    {
        CLIExecutionContext context;

        try
        {
            ParseTestCommandLine({L"--progress", L"plain", L"compose", L"up"}, context);
            VERIFY_FAIL(L"Expected ArgumentException");
        }
        catch (const ArgumentException& exception)
        {
            VERIFY_ARE_EQUAL(wsl::shared::Localization::WSLCCLI_InvalidNameError(L"--progress"), exception.Message());
        }
    }

    TEST_METHOD(ScopedGlobalArguments_AncestorGlobalAtChildReportsCorrectPlacement)
    {
        CLIExecutionContext context;

        try
        {
            ParseTestCommandLine({L"compose", L"--session", L"foo", L"up"}, context);
            VERIFY_FAIL(L"Expected ArgumentException");
        }
        catch (const ArgumentException& exception)
        {
            VERIFY_ARE_EQUAL(
                wsl::shared::Localization::WSLCCLI_MisplacedInheritedGlobalOptionError(L"--session", L"wslc", L"compose"),
                exception.Message());
        }
    }

    TEST_METHOD(ScopedGlobalArguments_GlobalAfterLeafOptionReportsCorrectPlacement)
    {
        CLIExecutionContext context;

        try
        {
            ParseTestCommandLine({L"compose", L"up", L"--detach", L"--progress", L"plain"}, context);
            VERIFY_FAIL(L"Expected ArgumentException");
        }
        catch (const ArgumentException& exception)
        {
            VERIFY_ARE_EQUAL(
                wsl::shared::Localization::WSLCCLI_MisplacedInheritedGlobalOptionError(L"--progress", L"wslc compose", L"up"),
                exception.Message());
        }
    }

    TEST_METHOD(ScopedGlobalArguments_GlobalAfterUnlimitedPositionalReportsCorrectPlacement)
    {
        CLIExecutionContext context;
        CommandInvocation invocation{
            std::make_unique<RootCommand>(), std::vector<std::wstring>{L"image", L"inspect", L"foo", L"--session", L"bar"}};

        try
        {
            invocation.ParseCommandLine(context);
            VERIFY_FAIL(L"Expected ArgumentException");
        }
        catch (const ArgumentException& exception)
        {
            VERIFY_ARE_EQUAL(
                wsl::shared::Localization::WSLCCLI_MisplacedInheritedGlobalOptionError(L"--session", L"wslc", L"image"), exception.Message());
        }
    }

    TEST_METHOD(ScopedGlobalArguments_GlobalTokenAfterRunImageIsCommandArgument)
    {
        CLIExecutionContext context;
        CommandInvocation invocation{
            std::make_unique<RootCommand>(), std::vector<std::wstring>{L"run", L"debian", L"--session", L"foo"}};

        invocation.ParseCommandLine(context);

        VERIFY_ARE_EQUAL(std::wstring{L"debian"}, context.Args.GetValue<ArgType::ImageId>());
        VERIFY_ARE_EQUAL(std::wstring{L"--session"}, context.Args.GetValue<ArgType::Command>());
        const auto& forwardArguments = context.Args.GetValue<ArgType::ForwardArgs>();
        VERIFY_ARE_EQUAL(1u, forwardArguments.size());
        VERIFY_ARE_EQUAL(std::wstring{L"foo"}, forwardArguments[0]);
        VERIFY_IS_FALSE(context.Args.Contains(ArgType::Session));
    }

    TEST_METHOD(ComposeGlobalArguments_ParseBeforeSubcommand)
    {
        CLIExecutionContext context;
        CommandInvocation invocation{
            std::make_unique<RootCommand>(),
            std::vector<std::wstring>{L"compose", L"-p", L"proj", L"-f", L"a.yml", L"--file", L"b.yml", L"-f", L"a.yml", L"up"}};

        invocation.ParseCommandLine(context);

        VERIFY_ARE_EQUAL(std::wstring{L"up"}, invocation.Selected().Name());
        VERIFY_ARE_EQUAL(std::wstring{L"proj"}, context.Args.GetValue<ArgType::ComposeProjectName>());
        const auto files = context.Args.GetAllValues<ArgType::ComposeFile>();
        VERIFY_ARE_EQUAL(3u, files.size());
        VERIFY_ARE_EQUAL(std::wstring{L"a.yml"}, files[0]);
        VERIFY_ARE_EQUAL(std::wstring{L"b.yml"}, files[1]);
        VERIFY_ARE_EQUAL(std::wstring{L"a.yml"}, files[2]);
    }

    TEST_METHOD(ComposeGlobalArguments_AfterSubcommandIsMisplaced)
    {
        CLIExecutionContext context;
        CommandInvocation invocation{
            std::make_unique<RootCommand>(), std::vector<std::wstring>{L"compose", L"up", L"--project-name", L"proj"}};

        try
        {
            invocation.ParseCommandLine(context);
            VERIFY_FAIL(L"Expected ArgumentException");
        }
        catch (const ArgumentException& exception)
        {
            VERIFY_ARE_EQUAL(
                wsl::shared::Localization::WSLCCLI_MisplacedInheritedGlobalOptionError(L"--project-name", L"wslc compose", L"up"),
                exception.Message());
        }
    }

    TEST_METHOD(ComposeProject_DiscoversFileInParentDirectory)
    {
        SCOPED_TEMP_DIRECTORY(directory);
        const auto composeFile = directory.AddFile(L"compose.yaml");
        directory.AddFile(L"docker-compose.yml");
        const auto workingDirectory = directory.Path() / L"sub" / L"deeper";
        std::filesystem::create_directories(workingDirectory);

        const auto project = ResolveProject({L"compose", L"up"}, task::ComposeProjectSelection::Files, workingDirectory);

        const auto& files = ProjectFiles(project);
        VERIFY_ARE_EQUAL(1u, files.Files.size());
        VERIFY_ARE_EQUAL(composeFile.wstring(), files.Files[0].wstring());
        VERIFY_ARE_EQUAL(directory.Path().wstring(), files.ProjectDirectory.wstring());
        VERIFY_IS_FALSE(files.ProjectName.has_value());
    }

    TEST_METHOD(ComposeProject_DiscoveryFailures)
    {
        SCOPED_TEMP_DIRECTORY(directory);
        VerifyResolveFails({L"compose", L"up"}, task::ComposeProjectSelection::Files, directory.Path(), HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND));
    }

    TEST_METHOD(ComposeProject_DiscoversOverrideFile)
    {
        SCOPED_TEMP_DIRECTORY(directory);
        const auto composeFile = directory.AddFile(L"compose.yml");
        const auto overrideFile = directory.AddFile(L"compose.override.yml");

        const auto project = ResolveProject({L"compose", L"up"}, task::ComposeProjectSelection::Files, directory.Path());

        const auto& files = ProjectFiles(project);
        VERIFY_ARE_EQUAL(2u, files.Files.size());
        VERIFY_ARE_EQUAL(composeFile.wstring(), files.Files[0].wstring());
        VERIFY_ARE_EQUAL(overrideFile.wstring(), files.Files[1].wstring());
    }

    TEST_METHOD(ComposeProject_ExplicitFileResolvesAgainstCurrentDirectory)
    {
        SCOPED_TEMP_DIRECTORY(directory);

        const auto project =
            ResolveProject({L"compose", L"-f", L"sub\\app.yml", L"create"}, task::ComposeProjectSelection::Files, directory.Path());

        const auto& files = ProjectFiles(project);
        VERIFY_ARE_EQUAL(1u, files.Files.size());
        VERIFY_ARE_EQUAL((directory.Path() / L"sub" / L"app.yml").wstring(), files.Files[0].wstring());
        VERIFY_ARE_EQUAL((directory.Path() / L"sub").wstring(), files.ProjectDirectory.wstring());
    }

    TEST_METHOD(ComposeProject_ProjectDirectory)
    {
        SCOPED_TEMP_DIRECTORY(directory);
        const auto composeFile = directory.AddFile(L"project\\compose.yml");
        const auto projectDirectory = directory.Path() / L"project";
        const auto otherDirectory = directory.Path() / L"other";
        std::filesystem::create_directories(otherDirectory);

        auto project = ResolveProject(
            {L"compose", L"--project-directory", L"..\\project\\", L"up"}, task::ComposeProjectSelection::Files, otherDirectory);

        VERIFY_ARE_EQUAL(composeFile.wstring(), ProjectFiles(project).Files[0].wstring());
        VERIFY_ARE_EQUAL(projectDirectory.wstring(), ProjectFiles(project).ProjectDirectory.wstring());

        project = ResolveProject(
            {L"compose", L"--project-directory", L"project", L"-f", L"other\\app.yml", L"up"},
            task::ComposeProjectSelection::Files,
            directory.Path());

        VERIFY_ARE_EQUAL((otherDirectory / L"app.yml").wstring(), ProjectFiles(project).Files[0].wstring());
        VERIFY_ARE_EQUAL(projectDirectory.wstring(), ProjectFiles(project).ProjectDirectory.wstring());
    }

    TEST_METHOD(ComposeProject_DriveRelativeProjectDirectory)
    {
        SCOPED_TEMP_DIRECTORY(directory);
        const auto composeFile = directory.AddFile(L"project\\compose.yml");
        const auto projectDirectory = directory.Path() / L"project";

        auto rootName = directory.Path().root_name().wstring();
        VERIFY_ARE_EQUAL(2u, rootName.size());

        // Both letter cases of the current drive must resolve against the current directory.
        for (const wchar_t drive : {static_cast<wchar_t>(towlower(rootName[0])), static_cast<wchar_t>(towupper(rootName[0]))})
        {
            const auto driveRelative = std::wstring{drive} + L":project";
            auto project = ResolveProject(
                {L"compose", L"--project-directory", driveRelative, L"up"}, task::ComposeProjectSelection::Files, directory.Path());

            const auto& files = ProjectFiles(project);
            VERIFY_IS_TRUE(files.ProjectDirectory.is_absolute());
            VERIFY_ARE_EQUAL(projectDirectory.wstring(), files.ProjectDirectory.wstring());
            VERIFY_ARE_EQUAL(composeFile.wstring(), files.Files[0].wstring());
        }
    }

    TEST_METHOD(ComposeProject_StdinFileNotImplemented)
    {
        SCOPED_TEMP_DIRECTORY(directory);
        VerifyResolveFails({L"compose", L"-f", L"-", L"up"}, task::ComposeProjectSelection::Files, directory.Path(), E_NOTIMPL);
    }

    TEST_METHOD(ComposeProject_MultipleFilesPreserveOrder)
    {
        SCOPED_TEMP_DIRECTORY(directory);

        const auto project = ResolveProject(
            {L"compose", L"-f", L"b.yml", L"-f", L"sub\\a.yml", L"up"}, task::ComposeProjectSelection::Files, directory.Path());

        const auto& files = ProjectFiles(project);
        VERIFY_ARE_EQUAL(2u, files.Files.size());
        VERIFY_ARE_EQUAL((directory.Path() / L"b.yml").wstring(), files.Files[0].wstring());
        VERIFY_ARE_EQUAL((directory.Path() / L"sub" / L"a.yml").wstring(), files.Files[1].wstring());
        VERIFY_ARE_EQUAL(directory.Path().wstring(), files.ProjectDirectory.wstring());
    }

    TEST_METHOD(ComposeProject_EnvironmentFiles)
    {
        ScopedTempDirectory directory{L"ComposeProject_EnvironmentFiles"};
        const auto projectDirectory = directory.Path() / L"project";
        directory.AddFile(L"project\\compose.yml");

        auto project = ResolveProject({L"compose", L"up"}, task::ComposeProjectSelection::Files, projectDirectory);
        VERIFY_ARE_EQUAL(0u, ProjectFiles(project).EnvironmentFiles.size());

        const auto defaultFile = directory.AddFile(L"project\\.env");
        project = ResolveProject({L"compose", L"up"}, task::ComposeProjectSelection::Files, projectDirectory);
        VERIFY_ARE_EQUAL(1u, ProjectFiles(project).EnvironmentFiles.size());
        VERIFY_ARE_EQUAL(defaultFile.wstring(), ProjectFiles(project).EnvironmentFiles[0].wstring());

        // Explicit files resolve against the current directory, keep their order, and replace the default file.
        const auto first = directory.AddFile(L"b.env");
        const auto second = directory.AddFile(L"sub\\a.env");
        project = ResolveProject(
            {L"compose", L"--project-directory", L"project", L"--env-file", L"b.env", L"--env-file", L"sub\\a.env", L"up"},
            task::ComposeProjectSelection::Files,
            directory.Path());
        const auto& files = ProjectFiles(project);
        VERIFY_ARE_EQUAL(2u, files.EnvironmentFiles.size());
        VERIFY_ARE_EQUAL(first.wstring(), files.EnvironmentFiles[0].wstring());
        VERIFY_ARE_EQUAL(second.wstring(), files.EnvironmentFiles[1].wstring());

        VerifyResolveFails(
            {L"compose", L"--env-file", L"missing.env", L"up"},
            task::ComposeProjectSelection::Files,
            projectDirectory,
            HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND));
    }

    TEST_METHOD(ComposeProject_NameSelection)
    {
        SCOPED_TEMP_DIRECTORY(directory);
        directory.AddFile(L"compose.yml");

        auto project =
            ResolveProject({L"compose", L"-p", L"proj", L"attach"}, task::ComposeProjectSelection::NamePreferred, directory.Path());
        VERIFY_ARE_EQUAL(std::string{"proj"}, std::get<std::string>(project.Value));

        project = ResolveProject(
            {L"compose", L"-p", L"proj", L"-f", L"compose.yml", L"attach"},
            task::ComposeProjectSelection::NamePreferred,
            directory.Path());
        VERIFY_ARE_EQUAL(std::string{"proj"}, std::get<std::string>(project.Value));

        project =
            ResolveProject({L"compose", L"-p", L"proj", L"start"}, task::ComposeProjectSelection::NameWithoutFiles, directory.Path());
        VERIFY_ARE_EQUAL(std::string{"proj"}, std::get<std::string>(project.Value));

        project = ResolveProject(
            {L"compose", L"-p", L"proj", L"-f", L"compose.yml", L"stop"},
            task::ComposeProjectSelection::NameWithoutFiles,
            directory.Path());
        VERIFY_ARE_EQUAL(std::string{"proj"}, ProjectFiles(project).ProjectName.value());

        project = ResolveProject({L"compose", L"-p", L"proj", L"up"}, task::ComposeProjectSelection::Files, directory.Path());
        VERIFY_ARE_EQUAL(std::string{"proj"}, ProjectFiles(project).ProjectName.value());

        project = ResolveProject({L"compose", L"-p", L"", L"attach"}, task::ComposeProjectSelection::NamePreferred, directory.Path());
        VERIFY_IS_FALSE(ProjectFiles(project).ProjectName.has_value());
    }

    TEST_METHOD(ComposeProject_InvalidName)
    {
        SCOPED_TEMP_DIRECTORY(directory);
        directory.AddFile(L"compose.yml");

        for (const auto& name : {std::wstring{L"Proj"}, std::wstring{L"_proj"}, std::wstring{L"pro.j"}, std::wstring(256, L'a')})
        {
            VerifyResolveFails({L"compose", L"-p", name, L"up"}, task::ComposeProjectSelection::Files, directory.Path(), E_INVALIDARG);
        }
    }

    TEST_METHOD(ScopedGlobalArguments_ValidatesEveryOwnerOnSelectedPath)

    {
        size_t rootValidationCount = 0;
        size_t leafValidationCount = 0;
        bool rootSawSession = false;
        bool leafSawDetach = false;
        CLIExecutionContext context;
        CommandInvocation invocation{
            std::make_unique<ValidationTestRootCommand>(rootValidationCount, rootSawSession, leafValidationCount, leafSawDetach),
            std::vector<std::wstring>{L"--session", L"foo", L"leaf", L"--detach"}};

        invocation.ParseCommandLine(context);

        VERIFY_ARE_EQUAL(1u, rootValidationCount);
        VERIFY_ARE_EQUAL(1u, leafValidationCount);
        VERIFY_IS_TRUE(rootSawSession);
        VERIFY_IS_TRUE(leafSawDetach);
    }

    TEST_METHOD(ScopedGlobalArguments_NamesAndAliasesCanBeReusedAcrossScopes)
    {
        {
            size_t rootValidationCount = 0;
            size_t leafValidationCount = 0;
            bool rootSawSession = false;
            bool leafSawDetach = false;
            CLIExecutionContext context;
            CommandInvocation invocation{
                std::make_unique<ValidationTestRootCommand>(rootValidationCount, rootSawSession, leafValidationCount, leafSawDetach),
                std::vector<std::wstring>{L"--session", L"global", L"leaf", L"--session", L"local"}};

            invocation.ParseCommandLine(context);

            VERIFY_ARE_EQUAL(std::wstring{L"global"}, context.Args.GetValue<ArgType::Session>());
            VERIFY_ARE_EQUAL(std::wstring{L"local"}, context.Args.GetValue<ArgType::Name>());
        }

        {
            size_t rootValidationCount = 0;
            size_t leafValidationCount = 0;
            bool rootSawSession = false;
            bool leafSawDetach = false;
            CLIExecutionContext context;
            CommandInvocation invocation{
                std::make_unique<ValidationTestRootCommand>(rootValidationCount, rootSawSession, leafValidationCount, leafSawDetach),
                std::vector<std::wstring>{L"-s", L"global", L"leaf", L"-s", L"local"}};

            invocation.ParseCommandLine(context);

            VERIFY_ARE_EQUAL(std::wstring{L"global"}, context.Args.GetValue<ArgType::Session>());
            VERIFY_ARE_EQUAL(std::wstring{L"local"}, context.Args.GetValue<ArgType::Name>());
        }
    }

    TEST_METHOD(ScopedGlobalArguments_SiblingGlobalIsUnknown)
    {
        size_t traversalCount = 0;
        CLIExecutionContext context;
        CommandInvocation invocation{
            std::make_unique<PositionalTestRootCommand>(traversalCount),
            std::vector<std::wstring>{L"show", L"--progress", L"plain"}};

        try
        {
            invocation.ParseCommandLine(context);
            VERIFY_FAIL(L"Expected ArgumentException");
        }
        catch (const ArgumentException& exception)
        {
            VERIFY_ARE_EQUAL(wsl::shared::Localization::WSLCCLI_InvalidNameError(L"--progress"), exception.Message());
        }

        VERIFY_ARE_EQUAL(0u, traversalCount);
    }

    // Test: Verify EnumVariantMap on DataMap for Context Data
    TEST_METHOD(EnumVariantMap_DataMapValidation)
    {
        // DataMap is an EnumVariantMap, but for command execution context data instead of arguments.
        // It does not have rigid typing like the Args map, so this will verify every Data enum value
        // can be added and retrieved successfully. The arguments unit tests have more complex tests
        // for the EnumVariantMap behavior. This one ensures Data enum values are correct.
        wsl::windows::wslc::execution::DataMap dataMap;

        // Verify all data enum values defined.
        auto allDataTypes = std::vector<Data>{};
        for (int i = 0; i < static_cast<int>(Data::Max); ++i)
        {
            Data dataType = static_cast<Data>(i);

            // Add the data to the DataMap with a test value based on its type.
            // Each data type needs to be added here as each enum may have its own value.
            VERIFY_IS_FALSE(dataMap.Contains(dataType));
            bool handled = false;
            if (dataType == Data::Session)
            {
                // Create a null session for testing - Session requires a COM pointer
                wil::com_ptr<IWSLCSession> nullSession; // Creates null COM pointer
                wsl::windows::wslc::models::Session session{nullSession};
                dataMap.Add<Data::Session>(std::move(session));
                handled = true;
            }
            else if (dataType == Data::ComposeProjects)
            {
                std::vector<wsl::windows::wslc::models::ComposeProjectInformation> projects;
                dataMap.Add<Data::ComposeProjects>(std::move(projects));
                handled = true;
            }
            else if (dataType == Data::Containers)
            {
                std::vector<wsl::windows::wslc::models::ContainerInformation> containers;
                dataMap.Add<Data::Containers>(std::move(containers));
                handled = true;
            }
            else if (dataType == Data::ContainerOptions)
            {
                wsl::windows::wslc::models::ContainerOptions options;
                dataMap.Add<Data::ContainerOptions>(std::move(options));
                handled = true;
            }
            else if (dataType == Data::Images)
            {
                std::vector<wsl::windows::wslc::models::ImageInformation> images;
                dataMap.Add<Data::Images>(std::move(images));
                handled = true;
            }
            else if (dataType == Data::Volumes)
            {
                std::vector<wsl::windows::common::wslc_schema::VolumeListEntry> volumes;
                dataMap.Add<Data::Volumes>(std::move(volumes));
                handled = true;
            }
            else if (dataType == Data::Networks)
            {
                std::vector<wsl::windows::common::wslc_schema::NetworkListEntry> networks;
                dataMap.Add<Data::Networks>(std::move(networks));
                handled = true;
            }
            else if (dataType == Data::NetworkEndpointOptions)
            {
                wsl::windows::wslc::models::NetworkEndpointOptions endpointOptions;
                dataMap.Add<Data::NetworkEndpointOptions>(std::move(endpointOptions));
                handled = true;
            }
            else if (dataType == Data::ConfirmWarning)
            {
                dataMap.Add<Data::ConfirmWarning>(std::wstring{L"warning"});
                handled = true;
            }
            else if (dataType == Data::ConfirmMessage)
            {
                dataMap.Add<Data::ConfirmMessage>(std::wstring{L"message"});
                handled = true;
            }
            else if (dataType == Data::Table)
            {
                dataMap.Add<Data::Table>(wsl::windows::cli::table::TableData{L"HEADER"});
                handled = true;
            }
            else if (dataType == Data::Json)
            {
                dataMap.Add<Data::Json>(std::vector<std::wstring>{});
                handled = true;
            }
            else if (dataType == Data::ComposeProject)
            {
                dataMap.Add<Data::ComposeProject>(wsl::windows::wslc::models::ComposeProject{std::string{"project"}});
                handled = true;
            }

            if (!handled)
            {
                VERIFY_FAIL(L"Unhandled Data type in test");
            }

            allDataTypes.push_back(dataType);
            VERIFY_IS_TRUE(dataMap.Contains(dataType));
        }

        // Verify basic retrieval.
        auto& session = dataMap.Get<Data::Session>();
        VERIFY_IS_NULL(session.Get()); // A null ptr was added.

        auto& containers = dataMap.Get<Data::Containers>();
        VERIFY_ARE_EQUAL(0u, containers.size());

        auto& projects = dataMap.Get<Data::ComposeProjects>();
        VERIFY_ARE_EQUAL(0u, projects.size());

        auto& confirmMessage = dataMap.Get<Data::ConfirmMessage>();
        VERIFY_ARE_EQUAL(std::wstring{L"message"}, confirmMessage);

        const auto& composeProject = dataMap.Get<Data::ComposeProject>();
        VERIFY_ARE_EQUAL(std::string{"project"}, std::get<std::string>(composeProject.Value));

        // Other more complex EnumVariantMap tests are in the Args unit tests.
        // This one will just verify all the data types in the Data Map work as expected.
    }

    TEST_METHOD(ComposeProjectStatus_TableUsesLocalizedLabels)
    {
        WSLCComposeProjectSummary project{};
        project.CreatedContainersCount = 1;
        project.ExitedContainersCount = 2;
        project.OtherContainersCount = 3;
        project.RunningContainersCount = 4;

        VERIFY_ARE_EQUAL(
            std::format(
                L"{}(1), {}(2), {}(3), {}(4)",
                wsl::shared::Localization::WSLCCLI_ContainerStateCreated(),
                wsl::shared::Localization::WSLCCLI_ContainerStateExited(),
                wsl::shared::Localization::WSLCCLI_ComposeProjectStateOther(),
                wsl::shared::Localization::WSLCCLI_ContainerStateRunning()),
            services::ComposeService::FormatProjectStatus(project, models::FormatType::Table));
    }

    TEST_METHOD(ComposeProjectStatus_JsonUsesInvariantLabelsAndOmitsEmptyStates)
    {
        WSLCComposeProjectSummary project{};
        project.CreatedContainersCount = 2;
        project.ExitedContainersCount = 1;
        project.RunningContainersCount = 3;

        VERIFY_ARE_EQUAL(
            std::wstring{L"created(2), exited(1), running(3)"},
            services::ComposeService::FormatProjectStatus(project, models::FormatType::Json));
    }

    // Test: SetContainerOptionsFromArgs sets WorkingDirectory when --workdir is provided
    TEST_METHOD(SetContainerOptionsFromArgs_WithWorkDir_SetsWorkingDirectory)
    {
        CLIExecutionContext context;
        context.Args.Add<ArgType::WorkDir>(std::wstring{L"/app"});

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_ARE_EQUAL(std::string("/app"), options.WorkingDirectory);
    }

    // Test: SetContainerOptionsFromArgs leaves WorkingDirectory empty when --workdir is not provided
    TEST_METHOD(SetContainerOptionsFromArgs_WithoutWorkDir_WorkingDirectoryIsEmpty)
    {
        CLIExecutionContext context;

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_IS_TRUE(options.WorkingDirectory.empty());
    }

    // Test: Full parse of 'exec --workdir "" cont1 cmd' rejects empty working directory
    TEST_METHOD(ExecCommand_ParseWorkDirEmptyValue_ThrowsArgumentException)
    {
        // Invoke ContainerExecCommand parsing directly with the subcommand arguments it accepts.
        auto invocation = CreateInvocationFromCommandLine(L"wslc --workdir \"\" cont1 sh");

        ContainerExecCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);

        VERIFY_THROWS_SPECIFIC(
            command.ValidateArguments(context.Args), wsl::windows::wslc::ArgumentException, [](const auto&) { return true; });
    }

    // Test: Full parse of 'exec --workdir /path cont1 cmd' sets WorkingDirectory
    TEST_METHOD(ExecCommand_ParseWorkDirLongOption_SetsWorkingDirectory)
    {
        // Invoke ContainerExecCommand parsing directly with the subcommand arguments it accepts.
        auto invocation = CreateInvocationFromCommandLine(L"wslc --workdir /tmp/mydir cont1 sh");

        ContainerExecCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_ARE_EQUAL(std::string("/tmp/mydir"), options.WorkingDirectory);
    }

    // Test: Full parse of 'exec -w /path cont1 cmd' (short alias) sets WorkingDirectory
    TEST_METHOD(ExecCommand_ParseWorkDirShortOption_SetsWorkingDirectory)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc -w /app cont1 sh");

        ContainerExecCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_ARE_EQUAL(std::string("/app"), options.WorkingDirectory);
    }

    // Test: Full parse of 'run --workdir "" image cmd' rejects empty working directory
    TEST_METHOD(RunCommand_ParseWorkDirEmptyValue_ThrowsArgumentException)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --workdir \"\" ubuntu sh");

        ContainerRunCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);

        VERIFY_THROWS_SPECIFIC(
            command.ValidateArguments(context.Args), wsl::windows::wslc::ArgumentException, [](const auto&) { return true; });
    }

    // Test: Full parse of 'run --workdir /path image cmd' sets WorkingDirectory
    TEST_METHOD(RunCommand_ParseWorkDirLongOption_SetsWorkingDirectory)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --workdir /tmp/mydir ubuntu sh");

        ContainerRunCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_ARE_EQUAL(std::string("/tmp/mydir"), options.WorkingDirectory);
    }

    // Test: Full parse of 'run -w /path image cmd' (short alias) sets WorkingDirectory
    TEST_METHOD(RunCommand_ParseWorkDirShortOption_SetsWorkingDirectory)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc -w /app ubuntu sh");

        ContainerRunCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_ARE_EQUAL(std::string("/app"), options.WorkingDirectory);
    }

    // Test: Full parse of 'create --workdir "" image cmd' rejects empty working directory
    TEST_METHOD(CreateCommand_ParseWorkDirEmptyValue_ThrowsArgumentException)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --workdir \"\" ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);

        VERIFY_THROWS_SPECIFIC(
            command.ValidateArguments(context.Args), wsl::windows::wslc::ArgumentException, [](const auto&) { return true; });
    }

    // Test: Full parse of 'create --workdir /path image cmd' sets WorkingDirectory
    TEST_METHOD(CreateCommand_ParseWorkDirLongOption_SetsWorkingDirectory)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --workdir /tmp/mydir ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_ARE_EQUAL(std::string("/tmp/mydir"), options.WorkingDirectory);
    }

    // Test: Full parse of 'create -w /path image cmd' (short alias) sets WorkingDirectory
    TEST_METHOD(CreateCommand_ParseWorkDirShortOption_SetsWorkingDirectory)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc -w /app ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_ARE_EQUAL(std::string("/app"), options.WorkingDirectory);
    }

    TEST_METHOD(RunCommand_ParseGpusAll_SetsGpuOption)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --gpus all ubuntu sh");

        ContainerRunCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_IS_TRUE(options.Gpu);
    }

    TEST_METHOD(RunCommand_ParseGpusInvalid_ThrowsArgumentException)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --gpus invalid ubuntu sh");

        ContainerRunCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);

        VERIFY_THROWS_SPECIFIC(
            command.ValidateArguments(context.Args), wsl::windows::wslc::ArgumentException, [](const auto&) { return true; });
    }

    template <typename TCommand>
    static WSLCContainerRestartPolicy ParseRestartPolicy(const std::wstring& commandLine)
    {
        auto invocation = CreateInvocationFromCommandLine(commandLine);

        TCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);
        return context.Data.Get<Data::ContainerOptions>().Restart;
    }

    template <typename TCommand>
    static void VerifyRestartPolicyRejected(const std::wstring& commandLine, const std::wstring& expectedMessage)
    {
        auto invocation = CreateInvocationFromCommandLine(commandLine);

        TCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);

        VERIFY_THROWS_SPECIFIC(command.ValidateArguments(context.Args), wsl::windows::wslc::ArgumentException, [&](const auto& exception) {
            return exception.Message() == expectedMessage;
        });
    }

    TEST_METHOD(ContainerCommands_RestartPolicy_SetsOption)
    {
        VERIFY_ARE_EQUAL(WSLCContainerRestartPolicyNo, ParseRestartPolicy<ContainerRunCommand>(L"wslc ubuntu sh"));
        VERIFY_ARE_EQUAL(WSLCContainerRestartPolicyNo, ParseRestartPolicy<ContainerRunCommand>(L"wslc --restart no ubuntu sh"));
        VERIFY_ARE_EQUAL(WSLCContainerRestartPolicyAlways, ParseRestartPolicy<ContainerRunCommand>(L"wslc --restart always ubuntu sh"));
        VERIFY_ARE_EQUAL(WSLCContainerRestartPolicyAlways, ParseRestartPolicy<ContainerRunCommand>(L"wslc --restart=always -d ubuntu sh"));
        VERIFY_ARE_EQUAL(WSLCContainerRestartPolicyNo, ParseRestartPolicy<ContainerRunCommand>(L"wslc --rm --restart no ubuntu sh"));

        VERIFY_ARE_EQUAL(WSLCContainerRestartPolicyNo, ParseRestartPolicy<ContainerCreateCommand>(L"wslc ubuntu sh"));
        VERIFY_ARE_EQUAL(WSLCContainerRestartPolicyAlways, ParseRestartPolicy<ContainerCreateCommand>(L"wslc --restart always ubuntu sh"));
        VERIFY_ARE_EQUAL(WSLCContainerRestartPolicyNo, ParseRestartPolicy<ContainerCreateCommand>(L"wslc --rm --restart no ubuntu sh"));
    }

    TEST_METHOD(ContainerCommands_RestartPolicy_RejectsUnsupportedInvalidAndConflicting)
    {
        const auto unsupportedOnFailure = wsl::shared::Localization::WSLCCLI_UnsupportedRestartPolicyError(L"on-failure");
        const auto unsupportedUnlessStopped = wsl::shared::Localization::WSLCCLI_UnsupportedRestartPolicyError(L"unless-stopped");
        const auto conflict = wsl::shared::Localization::WSLCCLI_ConflictingOptionsError(L"--restart", L"--rm");

        VerifyRestartPolicyRejected<ContainerRunCommand>(L"wslc --restart on-failure ubuntu sh", unsupportedOnFailure);
        VerifyRestartPolicyRejected<ContainerRunCommand>(L"wslc --restart on-failure:3 ubuntu sh", unsupportedOnFailure);
        VerifyRestartPolicyRejected<ContainerRunCommand>(L"wslc --restart unless-stopped ubuntu sh", unsupportedUnlessStopped);
        VerifyRestartPolicyRejected<ContainerRunCommand>(
            L"wslc --restart bogus ubuntu sh", wsl::shared::Localization::WSLCCLI_InvalidRestartPolicyError(L"restart", L"bogus"));
        VerifyRestartPolicyRejected<ContainerRunCommand>(L"wslc --rm --restart always ubuntu sh", conflict);

        VerifyRestartPolicyRejected<ContainerCreateCommand>(L"wslc --restart on-failure:3 ubuntu sh", unsupportedOnFailure);
        VerifyRestartPolicyRejected<ContainerCreateCommand>(L"wslc --restart unless-stopped ubuntu sh", unsupportedUnlessStopped);
        VerifyRestartPolicyRejected<ContainerCreateCommand>(
            L"wslc --restart always:1 ubuntu sh",
            wsl::shared::Localization::WSLCCLI_InvalidRestartPolicyError(L"restart", L"always:1"));
        VerifyRestartPolicyRejected<ContainerCreateCommand>(L"wslc --restart always --rm ubuntu sh", conflict);
    }

    TEST_METHOD(CreateCommand_ParseGpusAll_SetsGpuOption)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --gpus all ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_IS_TRUE(options.Gpu);
    }

    TEST_METHOD(CreateCommand_ParseGpusInvalid_ThrowsArgumentException)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --gpus none ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);

        VERIFY_THROWS_SPECIFIC(
            command.ValidateArguments(context.Args), wsl::windows::wslc::ArgumentException, [](const auto&) { return true; });
    }

    TEST_METHOD(SetContainerOptionsFromArgs_WithoutNetwork_NetworksIsEmpty)
    {
        CLIExecutionContext context;

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_IS_TRUE(options.Networks.empty());
    }

    TEST_METHOD(RunCommand_ParseNetworkSingleValue_SetsNetwork)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --network net1 ubuntu sh");

        ContainerRunCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_ARE_EQUAL(1u, options.Networks.size());
        VERIFY_ARE_EQUAL(std::string("net1"), options.Networks[0].Name);
    }

    TEST_METHOD(RunCommand_ParseNetworkMultipleValues_PreservesOrder)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --network net1 --network net2 ubuntu sh");

        ContainerRunCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_ARE_EQUAL(2u, options.Networks.size());
        VERIFY_ARE_EQUAL(std::string("net1"), options.Networks[0].Name);
        VERIFY_ARE_EQUAL(std::string("net2"), options.Networks[1].Name);
    }

    TEST_METHOD(RunCommand_ParseDockerNetworkAliases_SetsPerNetworkAliases)
    {
        auto invocation =
            CreateInvocationFromCommandLine(L"wslc --network name=net1,alias=a,alias=b --network name=net2,alias=c ubuntu sh");

        ContainerRunCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_ARE_EQUAL(2u, options.Networks.size());
        VERIFY_ARE_EQUAL(std::string("net1"), options.Networks[0].Name);
        VERIFY_ARE_EQUAL(2u, options.Networks[0].Aliases.size());
        VERIFY_ARE_EQUAL(std::string("a"), options.Networks[0].Aliases[0]);
        VERIFY_ARE_EQUAL(std::string("b"), options.Networks[0].Aliases[1]);
        VERIFY_ARE_EQUAL(std::string("net2"), options.Networks[1].Name);
        VERIFY_ARE_EQUAL(1u, options.Networks[1].Aliases.size());
        VERIFY_ARE_EQUAL(std::string("c"), options.Networks[1].Aliases[0]);
    }

    TEST_METHOD(RunCommand_ParseDockerNetworkAliasesWithNameAfterAlias_SetsPerNetworkAliases)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --network alias=a,name=net1,alias=b ubuntu sh");

        ContainerRunCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_ARE_EQUAL(1u, options.Networks.size());
        VERIFY_ARE_EQUAL(std::string("net1"), options.Networks[0].Name);
        VERIFY_ARE_EQUAL(2u, options.Networks[0].Aliases.size());
        VERIFY_ARE_EQUAL(std::string("a"), options.Networks[0].Aliases[0]);
        VERIFY_ARE_EQUAL(std::string("b"), options.Networks[0].Aliases[1]);
    }

    TEST_METHOD(RunCommand_ParseNetworkEmptyValue_ThrowsArgumentException)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --network \"\" ubuntu sh");

        ContainerRunCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);

        VERIFY_THROWS_SPECIFIC(
            command.ValidateArguments(context.Args), wsl::windows::wslc::ArgumentException, [](const auto&) { return true; });
    }

    TEST_METHOD(CreateCommand_ParseNetworkSingleValue_SetsNetwork)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --network net1 ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_ARE_EQUAL(1u, options.Networks.size());
        VERIFY_ARE_EQUAL(std::string("net1"), options.Networks[0].Name);
    }

    TEST_METHOD(CreateCommand_ParseNetworkMultipleValues_PreservesOrder)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --network net1 --network net2 ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_ARE_EQUAL(2u, options.Networks.size());
        VERIFY_ARE_EQUAL(std::string("net1"), options.Networks[0].Name);
        VERIFY_ARE_EQUAL(std::string("net2"), options.Networks[1].Name);
    }

    TEST_METHOD(CreateCommand_ParseDockerNetworkAliases_SetsPerNetworkAliases)
    {
        auto invocation =
            CreateInvocationFromCommandLine(L"wslc --network name=net1,alias=a,alias=b --network name=net2,alias=c ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_ARE_EQUAL(2u, options.Networks.size());
        VERIFY_ARE_EQUAL(std::string("net1"), options.Networks[0].Name);
        VERIFY_ARE_EQUAL(2u, options.Networks[0].Aliases.size());
        VERIFY_ARE_EQUAL(std::string("a"), options.Networks[0].Aliases[0]);
        VERIFY_ARE_EQUAL(std::string("b"), options.Networks[0].Aliases[1]);
        VERIFY_ARE_EQUAL(std::string("net2"), options.Networks[1].Name);
        VERIFY_ARE_EQUAL(1u, options.Networks[1].Aliases.size());
        VERIFY_ARE_EQUAL(std::string("c"), options.Networks[1].Aliases[0]);
    }

    TEST_METHOD(CreateCommand_ParseDockerNetworkAliasesWithNameAfterAlias_SetsPerNetworkAliases)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --network alias=a,name=net1,alias=b ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);
        command.ValidateArguments(context.Args);

        wsl::windows::wslc::task::SetContainerOptionsFromArgs(context);

        const auto& options = context.Data.Get<Data::ContainerOptions>();
        VERIFY_ARE_EQUAL(1u, options.Networks.size());
        VERIFY_ARE_EQUAL(std::string("net1"), options.Networks[0].Name);
        VERIFY_ARE_EQUAL(2u, options.Networks[0].Aliases.size());
        VERIFY_ARE_EQUAL(std::string("a"), options.Networks[0].Aliases[0]);
        VERIFY_ARE_EQUAL(std::string("b"), options.Networks[0].Aliases[1]);
    }

    TEST_METHOD(CreateCommand_ParseNetworkDuplicateNameOption_ThrowsArgumentException)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --network name=net1,name=net2 ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);

        VERIFY_THROWS_SPECIFIC(command.ValidateArguments(context.Args), wsl::windows::wslc::ArgumentException, [](const auto& exception) {
            const auto expectedMessage = wsl::shared::Localization::WSLCCLI_NetworkDuplicateNameError(L"network");
            return exception.Message() == expectedMessage;
        });
    }

    TEST_METHOD(CreateCommand_ParseNetworkUnsupportedOption_ThrowsArgumentException)
    {
        auto invocation = CreateInvocationFromCommandLine(
            L"wslc --network name=net1,driver-opt=com.docker.network.endpoint.sysctls="
            L"net.ipv4.conf.IFNAME.log_martians=1 ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);

        VERIFY_THROWS_SPECIFIC(command.ValidateArguments(context.Args), wsl::windows::wslc::ArgumentException, [](const auto& exception) {
            const auto expectedMessage =
                wsl::shared::Localization::WSLCCLI_NetworkUnsupportedOptionError(L"network", L"driver-opt");
            return exception.Message() == expectedMessage;
        });
    }

    TEST_METHOD(CreateCommand_ParseNetworkUnknownOption_ThrowsArgumentException)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --network name=net1,aliases=a ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);

        VERIFY_THROWS_SPECIFIC(command.ValidateArguments(context.Args), wsl::windows::wslc::ArgumentException, [](const auto& exception) {
            const auto expectedMessage = wsl::shared::Localization::WSLCCLI_NetworkUnsupportedOptionError(L"network", L"aliases");
            return exception.Message() == expectedMessage;
        });
    }

    TEST_METHOD(CreateCommand_ParseNetworkBackendAliasesOption_ThrowsArgumentException)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --network name=net1,Aliases=a ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);

        VERIFY_THROWS_SPECIFIC(command.ValidateArguments(context.Args), wsl::windows::wslc::ArgumentException, [](const auto& exception) {
            const auto expectedMessage = wsl::shared::Localization::WSLCCLI_NetworkUnsupportedOptionError(L"network", L"Aliases");
            return exception.Message() == expectedMessage;
        });
    }

    TEST_METHOD(CreateCommand_ParseNetworkAliasWithoutName_ThrowsArgumentException)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --network alias=a ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);

        VERIFY_THROWS_SPECIFIC(command.ValidateArguments(context.Args), wsl::windows::wslc::ArgumentException, [](const auto& exception) {
            const auto expectedMessage = wsl::shared::Localization::WSLCCLI_NetworkEmptyError(L"network");
            return exception.Message() == expectedMessage;
        });
    }

    TEST_METHOD(CreateCommand_ParseNetworkNameWhitespaceValue_ThrowsArgumentException)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --network \"name=   \" ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);

        VERIFY_THROWS_SPECIFIC(command.ValidateArguments(context.Args), wsl::windows::wslc::ArgumentException, [](const auto& exception) {
            const auto expectedMessage = wsl::shared::Localization::WSLCCLI_NetworkEmptyError(L"network");
            return exception.Message() == expectedMessage;
        });
    }

    TEST_METHOD(ParseNetworkArgument_NameUnicodeWhitespaceValue_ThrowsArgumentException)
    {
        VERIFY_THROWS_SPECIFIC(
            validation::ParseNetworkArgument(L"name=\u3000", L"network"), wsl::windows::wslc::ArgumentException, [](const auto& exception) {
                const auto expectedMessage = wsl::shared::Localization::WSLCCLI_NetworkEmptyError(L"network");
                return exception.Message() == expectedMessage;
            });
    }

    TEST_METHOD(CreateCommand_ParseNetworkAliasEmptyValue_ThrowsArgumentException)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --network name=net1,alias= ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);

        VERIFY_THROWS_SPECIFIC(command.ValidateArguments(context.Args), wsl::windows::wslc::ArgumentException, [](const auto& exception) {
            const auto expectedMessage = wsl::shared::Localization::WSLCCLI_NetworkAliasEmptyError(L"network");
            return exception.Message() == expectedMessage;
        });
    }

    TEST_METHOD(CreateCommand_ParseNetworkEmptyValue_ThrowsArgumentException)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --network \"\" ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);

        VERIFY_THROWS_SPECIFIC(
            command.ValidateArguments(context.Args), wsl::windows::wslc::ArgumentException, [](const auto&) { return true; });
    }

    TEST_METHOD(CreateCommand_SetContainerOptionsInvalidNetwork_ThrowsArgumentExceptionWithArgumentName)
    {
        auto invocation = CreateInvocationFromCommandLine(L"wslc --network name=net1,name=net2 ubuntu sh");

        ContainerCreateCommand command{L""};
        CLIExecutionContext context;
        command.ParseArguments(invocation, context.Args);

        VERIFY_THROWS_SPECIFIC(
            wsl::windows::wslc::task::SetContainerOptionsFromArgs(context), wsl::windows::wslc::ArgumentException, [](const auto& exception) {
                const auto expectedMessage = wsl::shared::Localization::WSLCCLI_NetworkDuplicateNameError(L"network");
                return exception.Message() == expectedMessage;
            });
    }

    // Test: Command Line test parsing all cases defined in CommandLineTestCases.h
    // This test verifies the command line parsing logic used by the CLI and executes the same
    // code as the CLI up to the point of command execution, including parsing and argument validation.
    // It does not actually verify the execution of the command, just that the correct command is
    // found and the provided command line parsed correctly according to the command's defined arguments,
    // and the argument validation rules are correctly applied. The test cases are defined in
    // CommandLineTestCases.h and cover various valid and invalid command lines.
    //
    // Mirrors CoreMain's parser. Environment application is intentionally skipped so test behavior
    // is not affected by the host environment.
    TEST_METHOD(CommandLineParsing_AllCases)
    {
        std::vector<CommandLineTestCase> testCases = {
#define COMMAND_LINE_TEST_CASE(cmdLine, expectedCmd, shouldPass) {cmdLine, expectedCmd, shouldPass},
#include "CommandLineTestCases.h"
#undef COMMAND_LINE_TEST_CASE
        };

        // Run all test cases
        for (const auto& testCase : testCases)
        {
            LogComment(L"Testing: " + testCase.commandLine);

            // Pre-pend executable name, which will get stripped off by CommandLineToArgvW
            auto fullCommandLine = L"wslc " + testCase.commandLine;

            // Process the command line as Windows does.
            int argc = 0;
            auto argv = CommandLineToArgvW(fullCommandLine.c_str(), &argc);
            std::vector<std::wstring> args;
            for (int i = 1; i < argc; ++i)
            {
                args.emplace_back(argv[i]);
            }

            // And now process the command line like WSLC does.
            bool succeeded = true;
            try
            {
                CommandInvocation invocation{std::make_unique<RootCommand>(), std::move(args)};
                CLIExecutionContext context;
                invocation.ParseCommandLine(context);

                // Ensure we found the expected command
                VERIFY_ARE_EQUAL(testCase.expectedCommand, invocation.Selected().Name());
            }
            catch (const CommandException& ce)
            {
                LogComment(L"Command line parsing threw an exception: " + ce.Message());
                succeeded = false;
            }
            catch (...)
            {
                LogComment(L"Command line parsing threw an unexpected exception.");
                succeeded = false;
            }

            VERIFY_ARE_EQUAL(testCase.shouldSucceed, succeeded);
        }
    }
};

class ForEachAsyncUnitTests
{
    WSLC_TEST_CLASS(ForEachAsyncUnitTests)

    TEST_METHOD(ForEachAsync_SuccessCallbackInvokedForAllItems)
    {
        const std::vector<int> items = {1, 2, 3, 4, 5};
        std::vector<int> results;

        ForEachAsync<int>(
            items,
            [](int item) { return item * 2; },
            [&](int result) { results.push_back(result); },
            [](int /*item*/, wil::ResultException /*error*/) { VERIFY_FAIL(L"Unexpected error"); });

        VERIFY_ARE_EQUAL(items.size(), results.size());
        for (int item : items)
        {
            VERIFY_IS_TRUE(std::find(results.begin(), results.end(), item * 2) != results.end());
        }
    }

    TEST_METHOD(ForEachAsync_ErrorCallbackInvokedOnFailure)
    {
        const std::vector<int> items = {1, 2, 3};
        std::vector<int> failedItems;
        std::vector<int> succeededItems;

        ForEachAsync<int>(
            items,
            [](int item) -> int {
                if (item == 2)
                {
                    THROW_HR(E_FAIL);
                }
                return item;
            },
            [&](int result) { succeededItems.push_back(result); },
            [&](int item, wil::ResultException /*error*/) { failedItems.push_back(item); });

        VERIFY_ARE_EQUAL(1u, failedItems.size());
        VERIFY_ARE_EQUAL(2, failedItems[0]);
        VERIFY_ARE_EQUAL(2u, succeededItems.size());
    }

    TEST_METHOD(ForEachAsync_EmptyInputProducesNoCallbacks)
    {
        const std::vector<int> items;
        bool successCalled = false;
        bool errorCalled = false;

        ForEachAsync<int>(
            items,
            [](int item) { return item; },
            [&](int /*result*/) { successCalled = true; },
            [&](int /*item*/, wil::ResultException /*error*/) { errorCalled = true; });

        VERIFY_IS_FALSE(successCalled);
        VERIFY_IS_FALSE(errorCalled);
    }

    TEST_METHOD(ForEachAsync_BatchSizeOfOneProcessesAllItems)
    {
        const std::vector<int> items = {10, 20, 30, 40, 50};
        std::vector<int> results;

        ForEachAsync<int>(
            items,
            [](int item) { return item; },
            [&](int result) { results.push_back(result); },
            [](int /*item*/, wil::ResultException /*error*/) { VERIFY_FAIL(L"Unexpected error"); },
            /*batchSize=*/1);

        VERIFY_ARE_EQUAL(items.size(), results.size());
        for (int item : items)
        {
            VERIFY_IS_TRUE(std::find(results.begin(), results.end(), item) != results.end());
        }
    }

    TEST_METHOD(ForEachAsync_ErrorInOnErrorPropagatesThrow)
    {
        const std::vector<int> items = {1};

        VERIFY_THROWS_SPECIFIC(
            ForEachAsync<int>(
                items,
                [](int /*item*/) -> int { THROW_HR(E_ACCESSDENIED); },
                [](int /*result*/) {},
                [](int /*item*/, wil::ResultException error) { throw error; }),
            wil::ResultException,
            [](const wil::ResultException& ex) { return ex.GetErrorCode() == E_ACCESSDENIED; });
    }
};

} // namespace WSLCCLIExecutionUnitTests
