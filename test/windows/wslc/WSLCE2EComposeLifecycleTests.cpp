// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "TestImageRegistry.h"
#include "WSLCE2EComposeHelpers.h"
#include "WSLCExecutor.h"
#include "WSLCE2EHelpers.h"
#include <array>

namespace WSLCE2ETests {

using wsl::shared::string::WideToMultiByte;

class WSLCE2EComposeLifecycleTests
{
    WSLC_TEST_CLASS(WSLCE2EComposeLifecycleTests)

    TEST_CLASS_SETUP(ClassSetup)
    {
        TestImageRegistry::Instance().EnsureLoaded(AlpineTestImage());
        Cleanup();
        return true;
    }

    TEST_CLASS_CLEANUP(ClassCleanup)
    {
        Cleanup();
        return true;
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_ReportsServiceValidationError)
    {
        const auto projectDirectory = std::filesystem::current_path() / ProjectName;
        auto directoryCleanup = SetupTestDirectory(projectDirectory);
        const auto composePath = projectDirectory / L"compose.yaml";
        WriteTestFileContent(composePath, "services:\n  bad name:\n    image: alpine:latest\n");

        const auto result = RunWslc(std::format(L"compose -f \"{}\" up", composePath.wstring()));
        result.Verify({.Stdout = L"", .ExitCode = 1});
        const auto message = wsl::shared::Localization::MessageWslcComposeServiceNameInvalid("bad name");
        VERIFY_IS_TRUE(result.StderrContainsSubstring(message));
        VERIFY_IS_FALSE(result.StderrContainsSubstring(wsl::shared::string::MultiByteToWide(WSLC_COMPOSE_DIAGNOSTIC_OPERATION_FAILED)));
        const auto position = result.Stderr->find(message);
        VERIFY_ARE_EQUAL(std::wstring::npos, result.Stderr->find(message, position + message.size()));
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_Lifecycle_AcceptsFileAndProjectKey)
    {
        const auto projectDirectory = std::filesystem::current_path() / ProjectName;
        auto directoryCleanup = SetupTestDirectory(projectDirectory);
        auto resourceCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { Cleanup(); });
        const auto composePath = projectDirectory / L"compose.yaml";

        WriteTestFileContent(
            composePath,
            std::format(
                R"(
services:
  owned:
    container_name: {}
    image: {}
    command: ["/bin/sh", "-c", "while true; do echo compose-lifecycle; sleep 1; done"]
)",
                WideToMultiByte(ContainerName),
                WideToMultiByte(AlpineTestImage().NameAndTag())));

        auto result = RunWslc(std::format(L"compose -f \"{}\" create", composePath.wstring()));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));

        result = RunWslc(std::format(L"compose -f \"{}\" start", composePath.wstring()));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        VerifyComposeProjectStatus(ProjectName, L"running(1)");

        auto attach = RunWslcInteractive(std::format(L"compose -f \"{}\" attach", composePath.wstring()));
        VERIFY_IS_TRUE(attach.IsRunning());
        attach.ExpectStdout("compose-lifecycle\n");

        result = RunWslc(std::format(L"compose -f \"{}\" stop", composePath.wstring()));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        VERIFY_ARE_EQUAL(0, attach.Wait(120'000));
        VerifyComposeProjectStatus(ProjectName, L"exited(1)");

        auto up = RunWslcInteractive(std::format(L"compose -f \"{}\" up", composePath.wstring()));
        VERIFY_IS_TRUE(up.IsRunning());
        up.ExpectStdout("compose-lifecycle\n");

        result = RunWslc(std::format(L"compose -f \"{}\" stop", composePath.wstring()));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        VERIFY_ARE_EQUAL(0, up.Wait(120'000));
        VerifyComposeProjectStatus(ProjectName, L"exited(1)");

        VERIFY_IS_TRUE(std::filesystem::remove_all(projectDirectory) > 0);

        result = RunWslc(std::format(L"compose -p {} start", ProjectName));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        VerifyComposeProjectStatus(ProjectName, L"running(1)");

        auto projectAttach = RunWslcInteractive(std::format(L"compose -p {} attach", ProjectName));
        VERIFY_IS_TRUE(projectAttach.IsRunning());
        projectAttach.ExpectStdout("compose-lifecycle\n");

        result = RunWslc(std::format(L"compose -p {} stop", ProjectName));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        VERIFY_ARE_EQUAL(0, projectAttach.Wait(120'000));
        VerifyComposeProjectStatus(ProjectName, L"exited(1)");
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_SymlinkUsesTargetProjectAndVolumes)
    {
        const auto projectDirectory = std::filesystem::current_path() / ProjectName;
        auto directoryCleanup = SetupTestDirectory(projectDirectory);
        auto resourceCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { Cleanup(); });
        const auto composePath = projectDirectory / L"compose.yaml";
        const auto linkDirectory = projectDirectory / L"links";
        const auto linkPath = linkDirectory / L"compose.yaml";
        VERIFY_IS_TRUE(std::filesystem::create_directory(linkDirectory));
        VERIFY_IS_TRUE(std::filesystem::create_directory(projectDirectory / L"data"));
        VERIFY_IS_TRUE(std::filesystem::create_directory(linkDirectory / L"data"));
        WriteTestFileContent(projectDirectory / L"data" / L"marker.txt", "target-directory\n");
        WriteTestFileContent(linkDirectory / L"data" / L"marker.txt", "link-directory\n");
        WriteTestFileContent(
            composePath,
            std::format(
                R"(
services:
 owned:
   container_name: {}
   image: {}
   command: ["/bin/sleep", "99999"]
   volumes:
     - ./data:/work:ro
)",
                WideToMultiByte(ContainerName),
                WideToMultiByte(AlpineTestImage().NameAndTag())));
        VERIFY_WIN32_BOOL_SUCCEEDED(CreateSymbolicLinkW(linkPath.c_str(), composePath.c_str(), 0));

        auto result = RunWslc(std::format(L"compose -f \"{}\" create", linkPath.wstring()));
        result.Verify(
            {.Stderr = std::format(L"Creating Network {}_default (1/1)\r\nCreating Container {} (1/1)\r\n", ProjectName, ContainerName),
             .ExitCode = 0});
        VERIFY_ARE_EQUAL(WideToMultiByte(ProjectName), InspectContainer(ContainerName).Config.Labels.at("com.microsoft.wslc.compose.project"));

        result = RunWslc(std::format(L"compose -f \"{}\" start", composePath.wstring()));
        result.Verify({.Stderr = std::format(L"Starting Container {} (1/1)\r\n", ContainerName), .ExitCode = 0});
        result = RunWslc(std::format(L"container exec {} cat /work/marker.txt", ContainerName));
        result.Verify({.Stdout = L"target-directory\n", .Stderr = L"", .ExitCode = 0});

        result = RunWslc(std::format(L"compose -f \"{}\" stop", linkPath.wstring()));
        result.Verify({.Stderr = std::format(L"Stopping Container {} (1/1)\r\n", ContainerName), .ExitCode = 0});
        VERIFY_IS_FALSE(InspectContainer(ContainerName).State.Running);
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_MergesDiscoveredOverrideFile)
    {
        const auto projectDirectory = std::filesystem::current_path() / ProjectName;
        auto directoryCleanup = SetupTestDirectory(projectDirectory);
        auto resourceCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { Cleanup(); });

        WriteTestFileContent(
            projectDirectory / L"compose.yaml",
            std::format(
                "services:\n  owned:\n    container_name: {}\n    image: {}\n    environment:\n      SOURCE: base\n      KEEP: "
                "base\n",
                WideToMultiByte(ContainerName),
                WideToMultiByte(AlpineTestImage().NameAndTag())));
        WriteTestFileContent(
            projectDirectory / L"compose.override.yaml", "services:\n  owned:\n    environment:\n      SOURCE: override\n");

        const auto result = RunWslc(std::format(L"compose --project-directory \"{}\" create", projectDirectory.wstring()));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));

        const auto inspect = InspectContainer(ContainerName);
        VERIFY_IS_TRUE(inspect.Config.Env.has_value());
        const auto& env = *inspect.Config.Env;
        VERIFY_IS_TRUE(std::ranges::find(env, std::string{"SOURCE=override"}) != env.end());
        VERIFY_IS_TRUE(std::ranges::find(env, std::string{"KEEP=base"}) != env.end());
        VERIFY_IS_TRUE(std::ranges::find(env, std::string{"SOURCE=base"}) == env.end());
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_IgnoresEmptyDiscoveredOverrideFile)
    {
        const auto projectDirectory = std::filesystem::current_path() / ProjectName;
        auto directoryCleanup = SetupTestDirectory(projectDirectory);
        auto resourceCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { Cleanup(); });

        WriteTestFileContent(
            projectDirectory / L"compose.yaml",
            std::format(
                "services:\n  owned:\n    container_name: {}\n    image: {}\n",
                WideToMultiByte(ContainerName),
                WideToMultiByte(AlpineTestImage().NameAndTag())));
        WriteTestFileContent(projectDirectory / L"compose.override.yaml", "");

        const auto result = RunWslc(std::format(L"compose --project-directory \"{}\" create", projectDirectory.wstring()));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        InspectContainer(ContainerName);
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_UpInterruptEscalatesDuringNativeStop)
    {
        const auto projectDirectory = std::filesystem::current_path() / ProjectName;
        auto directoryCleanup = SetupTestDirectory(projectDirectory);
        auto resourceCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { Cleanup(); });
        const auto composePath = projectDirectory / L"compose.yaml";
        WriteTestFileContent(
            composePath,
            std::format(
                R"(
services:
  owned:
    container_name: {}
    image: {}
    command: ["/bin/sh", "-c", "trap '' TERM; while :; do echo compose-cancel-ready; sleep 1; done"]
)",
                WideToMultiByte(ContainerName),
                WideToMultiByte(AlpineTestImage().NameAndTag())));

        auto up = RunWslcInteractive(
            std::format(L"compose -f \"{}\" up", composePath.wstring()), ElevationType::Elevated, std::nullopt, ProcessGroup::Create);
        up.ExpectStdout("compose-cancel-ready\n");
        up.ExpectStderr(WideToMultiByte(std::format(
            L"Creating Network {}_default (1/1)\r\nCreating Container {} (1/1)\r\nStarting Container {} (1/1)\r\n", ProjectName, ContainerName, ContainerName)));

        up.SendCtrlBreak();
        up.ExpectStderr(WideToMultiByte(std::format(
            L"\r\n{}\r\nStopping Container {} (1/1)\r\n", wsl::shared::Localization::WSLCCLI_ComposeGracefullyStopping(), ContainerName)));
        up.SendCtrlBreak();
        up.ExpectStderr(WideToMultiByte(std::format(L"Killing Container {} (1/1)\r\n", ContainerName)));
        VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_CANCELLED), up.Wait(120'000));
        VERIFY_ARE_EQUAL(128 + WSLCSignalSIGKILL, InspectContainer(ContainerName).State.ExitCode);
        VerifyComposeProjectStatus(ProjectName, L"exited(1)");
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_UpInterruptUsesResolvedProjectKey)
    {
        const auto projectDirectory = std::filesystem::current_path() / ProjectName;
        auto directoryCleanup = SetupTestDirectory(projectDirectory);
        const auto otherProjectName = ProjectName + L"-other";
        auto resourceCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
            Cleanup();
            EnsureNetworkDoesNotExist(otherProjectName + L"_default");
        });
        const auto composePath = projectDirectory / L"compose.yaml";
        const auto composeDocument = std::format(
            R"(
services:
  owned:
    container_name: {}
    image: {}
    command: ["/bin/sh", "-c", "while :; do echo compose-cancel-ready; sleep 1; done"]
)",
            WideToMultiByte(ContainerName),
            WideToMultiByte(AlpineTestImage().NameAndTag()));
        WriteTestFileContent(
            composePath,
            std::format(
                R"(
services:
  owned:
    container_name: {}
    image: {}
    command: ["/bin/sleep", "99999"]
)",
                WideToMultiByte(InactiveContainerName),
                WideToMultiByte(AlpineTestImage().NameAndTag())));
        RunWslc(std::format(L"compose -p {} -f \"{}\" create", otherProjectName, composePath.wstring()))
            .Verify(
                {.Stdout = L"",
                 .Stderr = std::format(L"Creating Network {}_default (1/1)\r\nCreating Container {} (1/1)\r\n", otherProjectName, InactiveContainerName),
                 .ExitCode = 0});
        RunWslc(std::format(L"compose -p {} start", otherProjectName))
            .Verify({.Stdout = L"", .Stderr = std::format(L"Starting Container {} (1/1)\r\n", InactiveContainerName), .ExitCode = 0});

        const std::array<std::optional<std::string>, 3> changedDocuments{
            std::format("name: {}\n{}", WideToMultiByte(otherProjectName), composeDocument), std::string{"services: ["}, std::nullopt};
        for (const auto& changedDocument : changedDocuments)
        {
            WriteTestFileContent(composePath, composeDocument);
            auto up = RunWslcInteractive(
                std::format(L"compose -f \"{}\" up", composePath.wstring()), ElevationType::Elevated, std::nullopt, ProcessGroup::Create);
            up.ExpectStdout("compose-cancel-ready\n");
            up.ExpectStderr(WideToMultiByte(std::format(
                L"Creating Network {}_default (1/1)\r\nCreating Container {} (1/1)\r\nStarting Container {} (1/1)\r\n", ProjectName, ContainerName, ContainerName)));

            if (changedDocument.has_value())
            {
                WriteTestFileContent(composePath, *changedDocument);
            }
            else
            {
                VERIFY_IS_TRUE(std::filesystem::remove(composePath));
            }

            up.SendCtrlBreak();
            up.ExpectStderr(WideToMultiByte(std::format(
                L"\r\n{}\r\nStopping Container {} (1/1)\r\n", wsl::shared::Localization::WSLCCLI_ComposeGracefullyStopping(), ContainerName)));
            VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_CANCELLED), up.Wait(120'000));
            VERIFY_IS_FALSE(InspectContainer(ContainerName).State.Running);
            VERIFY_IS_TRUE(InspectContainer(InactiveContainerName).State.Running);
            VerifyComposeProjectStatus(ProjectName, L"exited(1)");
            VerifyComposeProjectStatus(otherProjectName, L"running(1)");
            EnsureContainerDoesNotExist(ContainerName);
            EnsureNetworkDoesNotExist(ProjectName + L"_default");
        }
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_UpReplaysStartupOutput)
    {
        const auto projectDirectory = std::filesystem::current_path() / ProjectName;
        auto directoryCleanup = SetupTestDirectory(projectDirectory);
        auto resourceCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { Cleanup(); });
        const auto composePath = projectDirectory / L"compose.yaml";
        WriteTestFileContent(
            composePath,
            std::format(
                R"(
services:
  owned:
    container_name: {}
    image: {}
    command: ["/bin/sh", "-c", "i=0; while [ $$i -lt 256 ]; do printf '%064d\\n' $$i; printf 'err-%064d\\n' $$i >&2; i=$$((i + 1)); done"]
)",
                WideToMultiByte(ContainerName),
                WideToMultiByte(AlpineTestImage().NameAndTag())));
        std::wstring expectedStdout;
        auto expectedStderr = std::format(
            L"Creating Network {}_default (1/1)\r\nCreating Container {} (1/1)\r\nStarting Container {} (1/1)\r\n", ProjectName, ContainerName, ContainerName);
        for (int index = 0; index < 256; ++index)
        {
            expectedStdout += std::format(L"{:064}\n", index);
            expectedStderr += std::format(L"err-{:064}\n", index);
        }

        RunWslc(std::format(L"compose -f \"{}\" up", composePath.wstring())).Verify({.Stdout = expectedStdout, .Stderr = expectedStderr, .ExitCode = 0});
        VERIFY_IS_FALSE(InspectContainer(ContainerName).State.Running);
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_UpInterruptReportsStopFailure)
    {
        const auto projectDirectory = std::filesystem::current_path() / ProjectName;
        auto directoryCleanup = SetupTestDirectory(projectDirectory);
        auto resourceCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { Cleanup(); });
        const auto composePath = projectDirectory / L"compose.yaml";
        WriteTestFileContent(
            composePath,
            std::format(
                R"(
services:
  owned:
    container_name: {}
    image: {}
    command: ["/bin/sh", "-c", "while :; do echo compose-cancel-ready; sleep 1; done"]
)",
                WideToMultiByte(ContainerName),
                WideToMultiByte(AlpineTestImage().NameAndTag())));
        auto up = RunWslcInteractive(
            std::format(L"compose -f \"{}\" up", composePath.wstring()), ElevationType::Elevated, std::nullopt, ProcessGroup::Create);
        up.ExpectStdout("compose-cancel-ready\n");
        up.ExpectStderr(WideToMultiByte(std::format(
            L"Creating Network {}_default (1/1)\r\nCreating Container {} (1/1)\r\nStarting Container {} (1/1)\r\n", ProjectName, ContainerName, ContainerName)));
        RunWslc(std::format(
                    L"container create --name {} --label com.microsoft.wslc.compose.project={} "
                    L"--label com.microsoft.wslc.compose.service=other --label com.microsoft.wslc.compose.container-number=1 "
                    L"--label com.microsoft.wslc.compose.metadata-version=2 {}",
                    InactiveContainerName,
                    ProjectName,
                    AlpineTestImage().NameAndTag()))
            .Verify({.Stderr = L"", .ExitCode = 0});

        std::wstring expectedError;
        for (const auto character : wsl::shared::Localization::MessageErrorCode(
                 wsl::shared::Localization::WSLCCLI_ComposeStopAfterCancellationFailed(),
                 wsl::windows::common::wslutil::ErrorCodeToString(HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED))))
        {
            if (character == L'\n')
            {
                expectedError += L'\r';
            }
            expectedError += character;
        }

        up.SendCtrlBreak();
        up.ExpectStderr(WideToMultiByte(
            std::format(L"\r\n{}\r\n{}\r\n", wsl::shared::Localization::WSLCCLI_ComposeGracefullyStopping(), expectedError)));
        VERIFY_ARE_EQUAL(1, up.Wait(120'000));
        VERIFY_IS_TRUE(InspectContainer(ContainerName).State.Running);
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_Attach_SkipsInactiveContainers)
    {
        const auto projectDirectory = std::filesystem::current_path() / ProjectName;
        auto directoryCleanup = SetupTestDirectory(projectDirectory);
        auto resourceCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { Cleanup(); });
        const auto composePath = projectDirectory / L"compose.yaml";

        WriteTestFileContent(
            composePath,
            std::format(
                R"(
services:
  active:
    container_name: {}
    image: {}
    command: ["/bin/sh", "-c", "while true; do echo compose-active; sleep 1; done"]
  inactive:
    container_name: {}
    image: {}
    command: ["/bin/sh", "-c", "sleep 300"]
)",
                WideToMultiByte(ContainerName),
                WideToMultiByte(AlpineTestImage().NameAndTag()),
                WideToMultiByte(InactiveContainerName),
                WideToMultiByte(AlpineTestImage().NameAndTag())));

        RunWslc(std::format(L"compose -f \"{}\" create", composePath.wstring()))
            .Verify(
                {.Stderr = std::format(
                     L"Creating Network {}_default (1/1)\r\nCreating Container {} (1/2)\r\nCreating Container {} (2/2)\r\n", ProjectName, ContainerName, InactiveContainerName),
                 .ExitCode = 0});
        RunWslc(std::format(L"compose -p {} attach", ProjectName)).Verify({.Stderr = L"", .ExitCode = 0});
        RunWslc(std::format(L"compose -p {} start", ProjectName))
            .Verify(
                {.Stderr = std::format(L"Starting Container {} (1/2)\r\nStarting Container {} (2/2)\r\n", ContainerName, InactiveContainerName),
                 .ExitCode = 0});
        RunWslc(std::format(L"container stop {} -t 0", InactiveContainerName)).Verify({.Stderr = L"", .ExitCode = 0});

        auto attach = RunWslcInteractive(
            std::format(L"compose -p {} attach", ProjectName), ElevationType::Elevated, std::nullopt, ProcessGroup::Create);
        attach.ExpectStdout("compose-active\n");
        attach.SendCtrlBreak();
        VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_CANCELLED), attach.Wait());
        VERIFY_IS_TRUE(InspectContainer(ContainerName).State.Running);

        auto reattach = RunWslcInteractive(std::format(L"compose -p {} attach", ProjectName));
        reattach.ExpectStdout("compose-active\n");

        RunWslc(std::format(L"compose -p {} stop", ProjectName))
            .Verify(
                {.Stderr = std::format(L"Stopping Container {} (1/2)\r\nStopping Container {} (2/2)\r\n", ContainerName, InactiveContainerName),
                 .ExitCode = 0});
        VERIFY_ARE_EQUAL(0, reattach.Wait());
        RunWslc(std::format(L"compose -p {} attach", ProjectName)).Verify({.Stderr = L"", .ExitCode = 0});
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_StopUsesContainerStopTimeout)
    {
        using namespace std::chrono_literals;
        auto resourceCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { Cleanup(); });

        // The container ignores SIGTERM, so every stop waits for the full timeout before killing it.
        RunWslc(std::format(
                    LR"(container run -d --name {} --stop-timeout 1 --label com.microsoft.wslc.compose.project={} --label com.microsoft.wslc.compose.service=owned --label com.microsoft.wslc.compose.container-number=1 --label com.microsoft.wslc.compose.metadata-version=1 {} /bin/sh -c "trap '' TERM; while true; do sleep 1; done")",
                    ContainerName,
                    ProjectName,
                    AlpineTestImage().NameAndTag()))
            .Verify({.Stderr = L"", .ExitCode = 0});
        VerifyComposeProjectStatus(ProjectName, L"running(1)");

        const auto timeStop = [&](std::wstring_view timeoutArguments) {
            const auto start = std::chrono::steady_clock::now();
            const auto result = RunWslc(std::format(L"compose -p {} stop{}", ProjectName, timeoutArguments));
            const auto elapsed = std::chrono::steady_clock::now() - start;
            VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
            VerifyComposeProjectStatus(ProjectName, L"exited(1)");
            return elapsed;
        };

        VERIFY_IS_TRUE(timeStop(L"") < 8s);

        RunWslc(std::format(L"compose -p {} start", ProjectName)).Verify({.ExitCode = 0});
        VerifyComposeProjectStatus(ProjectName, L"running(1)");
        VERIFY_IS_TRUE(timeStop(L" --timeout 5") >= 4s);
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_InterpolatesDotEnvAndProcessVariables)
    {
        const auto projectDirectory = std::filesystem::current_path() / ProjectName;
        auto directoryCleanup = SetupTestDirectory(projectDirectory);
        auto resourceCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { Cleanup(); });

        VERIFY_WIN32_BOOL_SUCCEEDED(SetEnvironmentVariableW(L"WSLC_E2E_COMPOSE_OVERRIDE", L"process"));
        auto environmentCleanup =
            wil::scope_exit([]() { LOG_IF_WIN32_BOOL_FALSE(SetEnvironmentVariableW(L"WSLC_E2E_COMPOSE_OVERRIDE", nullptr)); });

        WriteTestFileContent(
            projectDirectory / L"compose.yaml",
            "services:\n"
            "  owned:\n"
            "    container_name: ${CONTAINER_NAME}\n"
            "    image: ${IMAGE}\n"
            "    environment:\n"
            "      FROM_DOTENV: ${DOTENV_VALUE}\n"
            "      OVERRIDE: ${WSLC_E2E_COMPOSE_OVERRIDE}\n"
            "      WSLC_E2E_COMPOSE_OVERRIDE:\n");
        WriteTestFileContent(
            projectDirectory / L".env",
            std::format(
                "CONTAINER_NAME={}\nIMAGE={}\nDOTENV_VALUE=\"dotenv value\"\nWSLC_E2E_COMPOSE_OVERRIDE=file\n",
                WideToMultiByte(ContainerName),
                WideToMultiByte(AlpineTestImage().NameAndTag())));

        const auto result = RunWslc(std::format(L"compose --project-directory \"{}\" create", projectDirectory.wstring()));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));

        const auto inspect = InspectContainer(ContainerName);
        VERIFY_IS_TRUE(inspect.Config.Env.has_value());
        const auto& env = *inspect.Config.Env;
        VERIFY_IS_TRUE(std::ranges::find(env, std::string{"FROM_DOTENV=dotenv value"}) != env.end());
        VERIFY_IS_TRUE(std::ranges::find(env, std::string{"OVERRIDE=process"}) != env.end());
        VERIFY_IS_TRUE(std::ranges::find(env, std::string{"WSLC_E2E_COMPOSE_OVERRIDE=process"}) != env.end());
    }

private:
    static void Cleanup()
    {
        EnsureContainerDoesNotExist(ContainerName);
        EnsureContainerDoesNotExist(InactiveContainerName);
        EnsureNetworkDoesNotExist(ProjectName + L"_default");
    }

    inline static const std::wstring ProjectName = L"wslc-e2e-compose-lifecycle";
    inline static const std::wstring ContainerName = L"wslc-compose-lifecycle-owned";
    inline static const std::wstring InactiveContainerName = L"wslc-compose-lifecycle-inactive";
};

} // namespace WSLCE2ETests
