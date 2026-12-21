// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "TestImageRegistry.h"
#include "WSLCE2EComposeHelpers.h"
#include "WSLCExecutor.h"
#include "WSLCE2EHelpers.h"

namespace WSLCE2ETests {

using namespace wsl::shared;
using wsl::shared::string::WideToMultiByte;

class WSLCE2EComposeListTests
{
    WSLC_TEST_CLASS(WSLCE2EComposeListTests)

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

    WSLC_TEST_METHOD(WSLCE2E_Compose_List_ManagedProjectsOnly)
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
    command: ["/bin/sh", "-c", "while true; do sleep 1; done"]
)",
                WideToMultiByte(OwnedContainerName),
                WideToMultiByte(AlpineTestImage().NameAndTag())));

        auto result = RunWslc(std::format(
            L"container create --name {} --label com.docker.compose.project={} --label com.docker.compose.service=service {}",
            DockerContainerName,
            DockerProjectName,
            AlpineTestImage().NameAndTag()));
        result.Verify({.Stderr = L"", .ExitCode = 0});

        result = RunWslc(std::format(L"compose -f \"{}\" create", composePath.wstring()));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));

        result = RunWslc(L"compose list --format json");
        result.Verify({.Stderr = L"", .ExitCode = 0});
        auto projects = ParseNdjsonOutputAs<ComposeProjectInformation>(result);
        VERIFY_IS_FALSE(ContainsComposeProject(projects, WideToMultiByte(ProjectName)));

        result = RunWslc(L"compose list --all --format json");
        result.Verify({.Stderr = L"", .ExitCode = 0});
        projects = ParseNdjsonOutputAs<ComposeProjectInformation>(result);
        const auto project = FindComposeProject(projects, WideToMultiByte(ProjectName));
        VERIFY_IS_TRUE(project.has_value());
        VERIFY_ARE_EQUAL(std::string{"created(1)"}, project->Status);
        VERIFY_IS_FALSE(ContainsComposeProject(projects, WideToMultiByte(DockerProjectName)));

        result = RunWslc(std::format(L"compose -p {} start", ProjectName));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));

        result = RunWslc(L"compose ls --format json");
        result.Verify({.Stderr = L"", .ExitCode = 0});
        projects = ParseNdjsonOutputAs<ComposeProjectInformation>(result);
        const auto runningProject = FindComposeProject(projects, WideToMultiByte(ProjectName));
        VERIFY_IS_TRUE(runningProject.has_value());
        VERIFY_ARE_EQUAL(std::string{"running(1)"}, runningProject->Status);

        for (const auto& command : {L"compose list --quiet", L"compose list --quiet --format json"})
        {
            result = RunWslc(command);
            result.Verify({.Stderr = L"", .ExitCode = 0});
            const auto quietOutput = result.GetStdoutLines();
            VERIFY_ARE_NOT_EQUAL(quietOutput.end(), std::ranges::find(quietOutput, ProjectName));
        }

        result = RunWslc(L"compose list");
        result.Verify({.Stderr = L"", .ExitCode = 0});
        VERIFY_IS_TRUE(result.StdoutContainsSubstring(Localization::WSLCCLI_TableHeaderName()));
        VERIFY_IS_TRUE(result.StdoutContainsSubstring(Localization::WSLCCLI_TableHeaderStatus()));
        VERIFY_IS_TRUE(result.StdoutContainsSubstring(ProjectName));
        VERIFY_IS_TRUE(result.StdoutContainsSubstring(std::format(L"{}(1)", Localization::WSLCCLI_ContainerStateRunning())));

        result = RunWslc(std::format(L"compose -p {} stop", ProjectName));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));

        result = RunWslc(L"compose list --all --format json");
        result.Verify({.Stderr = L"", .ExitCode = 0});
        projects = ParseNdjsonOutputAs<ComposeProjectInformation>(result);
        const auto stoppedProject = FindComposeProject(projects, WideToMultiByte(ProjectName));
        VERIFY_IS_TRUE(stoppedProject.has_value());
        VERIFY_ARE_EQUAL(std::string{"exited(1)"}, stoppedProject->Status);

        result = RunWslc(std::format(
            L"container create --name {} --label com.microsoft.wslc.compose.project={} --label "
            L"com.microsoft.wslc.compose.metadata-version=2 {}",
            UnsupportedContainerName,
            UnsupportedProjectName,
            AlpineTestImage().NameAndTag()));
        result.Verify({.Stderr = L"", .ExitCode = 0});

        result = RunWslc(L"compose list --all --format json");
        result.Verify({.Stderr = L"", .ExitCode = 0});
        projects = ParseNdjsonOutputAs<ComposeProjectInformation>(result);
        VERIFY_IS_TRUE(ContainsComposeProject(projects, WideToMultiByte(ProjectName)));
        VERIFY_IS_FALSE(ContainsComposeProject(projects, WideToMultiByte(DockerProjectName)));
        VERIFY_IS_FALSE(ContainsComposeProject(projects, WideToMultiByte(UnsupportedProjectName)));
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_List_MixedStatesPreserveCounts)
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
  primary:
    container_name: {}
    image: {}
    command: ["sleep", "3600"]
  secondary:
    container_name: {}
    image: {}
    command: ["sleep", "3600"]
)",
                WideToMultiByte(OwnedContainerName),
                WideToMultiByte(AlpineTestImage().NameAndTag()),
                WideToMultiByte(SecondaryContainerName),
                WideToMultiByte(AlpineTestImage().NameAndTag())));

        auto result = RunWslc(std::format(L"compose -f \"{}\" create", composePath.wstring()));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        result = RunWslc(std::format(L"compose -p {} start", ProjectName));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        result = RunWslc(std::format(L"container stop {}", SecondaryContainerName));
        result.Verify({.Stderr = L"", .ExitCode = 0});

        for (const auto& command : {L"compose list --format json", L"compose list --all --format json"})
        {
            result = RunWslc(command);
            result.Verify({.Stderr = L"", .ExitCode = 0});
            const auto projects = ParseNdjsonOutputAs<ComposeProjectInformation>(result);
            const auto project = FindComposeProject(projects, WideToMultiByte(ProjectName));
            VERIFY_IS_TRUE(project.has_value());
            VERIFY_ARE_EQUAL(std::string{"exited(1), running(1)"}, project->Status);
        }

        result = RunWslc(std::format(L"compose -p {} stop", ProjectName));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        result = RunWslc(L"compose list --format json");
        result.Verify({.Stderr = L"", .ExitCode = 0});
        const auto projects = ParseNdjsonOutputAs<ComposeProjectInformation>(result);
        VERIFY_IS_FALSE(ContainsComposeProject(projects, WideToMultiByte(ProjectName)));
        VerifyComposeProjectStatus(ProjectName, L"exited(2)");
    }

private:
    static void Cleanup()
    {
        EnsureContainerDoesNotExist(OwnedContainerName);
        EnsureContainerDoesNotExist(SecondaryContainerName);
        EnsureContainerDoesNotExist(DockerContainerName);
        EnsureContainerDoesNotExist(UnsupportedContainerName);
        EnsureNetworkDoesNotExist(ProjectName + L"_default");
    }

    inline static const std::wstring ProjectName = L"wslc-e2e-compose-list";
    inline static const std::wstring OwnedContainerName = L"wslc-compose-list-owned";
    inline static const std::wstring SecondaryContainerName = L"wslc-compose-list-secondary";
    inline static const std::wstring DockerProjectName = L"docker-compose-list";
    inline static const std::wstring DockerContainerName = L"wslc-compose-list-docker";
    inline static const std::wstring UnsupportedProjectName = L"unsupported-compose-list";
    inline static const std::wstring UnsupportedContainerName = L"wslc-compose-list-unsupported";
};

} // namespace WSLCE2ETests
