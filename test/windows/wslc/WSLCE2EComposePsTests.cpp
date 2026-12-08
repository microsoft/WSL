// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "TestImageRegistry.h"
#include "WSLCE2EComposeHelpers.h"
#include "WSLCExecutor.h"
#include "WSLCE2EHelpers.h"

namespace WSLCE2ETests {

using namespace wsl::shared;
using wsl::shared::string::MultiByteToWide;
using wsl::shared::string::WideToMultiByte;

class WSLCE2EComposePsTests
{
    WSLC_TEST_CLASS(WSLCE2EComposePsTests)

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

    WSLC_TEST_METHOD(WSLCE2E_Compose_Ps_ListsProjectContainers)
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
  web:
    container_name: {}
    image: {}
    command: ["sleep", "3600"]
  worker:
    container_name: {}
    image: {}
    command: ["sleep", "3600"]
)",
                WideToMultiByte(WebContainerName),
                WideToMultiByte(AlpineTestImage().NameAndTag()),
                WideToMultiByte(WorkerContainerName),
                WideToMultiByte(AlpineTestImage().NameAndTag())));

        auto result = RunWslc(std::format(L"compose -f \"{}\" create", composePath.wstring()));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        result = RunWslc(std::format(L"compose -p {} start", ProjectName));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        result = RunWslc(std::format(L"container stop -t 0 {}", WorkerContainerName));
        result.Verify({.Stderr = L"", .ExitCode = 0});

        // A second container for the web service. Its extra label value embeds a fake service label to
        // verify that the service name is read from the real label.
        CreateLabeledContainer(
            ReplicaContainerName,
            ProjectName,
            L"1",
            L"web",
            std::format(L"--label com.microsoft.wslc.compose.container-number=2 --label note=x,{}=spoofed", ServiceLabel));

        CreateLabeledContainer(OtherProjectContainerName, OtherProjectName, L"1", L"other", L"");
        CreateLabeledContainer(UnsupportedContainerName, ProjectName, L"2", L"unsupported", L"");

        // Running containers only by default.
        result = RunWslc(std::format(L"compose -p {} ps --format json", ProjectName));
        result.Verify({.Stderr = L"", .ExitCode = 0});
        auto containers = ParseNdjsonOutput(result);
        VERIFY_ARE_EQUAL(1u, containers.size());
        VERIFY_ARE_EQUAL(WideToMultiByte(WebContainerName), containers[0]["Names"].get<std::string>());
        VERIFY_ARE_EQUAL(std::string{"web"}, containers[0]["Service"].get<std::string>());

        // --all includes stopped and created containers, sorted by name, and excludes other projects and
        // unsupported metadata versions.
        result = RunWslc(std::format(L"compose -p {} ps --all --format json", ProjectName));
        result.Verify({.Stderr = L"", .ExitCode = 0});
        containers = ParseNdjsonOutput(result);
        VERIFY_ARE_EQUAL(3u, containers.size());
        VERIFY_ARE_EQUAL(WideToMultiByte(ReplicaContainerName), containers[0]["Names"].get<std::string>());
        VERIFY_ARE_EQUAL(std::string{"web"}, containers[0]["Service"].get<std::string>());
        VERIFY_ARE_EQUAL(WideToMultiByte(WebContainerName), containers[1]["Names"].get<std::string>());
        VERIFY_ARE_EQUAL(std::string{"web"}, containers[1]["Service"].get<std::string>());
        VERIFY_ARE_EQUAL(WideToMultiByte(WorkerContainerName), containers[2]["Names"].get<std::string>());
        VERIFY_ARE_EQUAL(std::string{"worker"}, containers[2]["Service"].get<std::string>());

        std::vector<std::wstring> ids;
        for (const auto& container : containers)
        {
            ids.push_back(MultiByteToWide(container["ID"].get<std::string>()));
        }

        result = RunWslc(std::format(L"compose -p {} ps --all --quiet", ProjectName));
        result.Verify({.Stderr = L"", .ExitCode = 0});
        VERIFY_ARE_EQUAL(ids, GetOutputLines(result));

        result = RunWslc(std::format(L"compose -p {} ps --services", ProjectName));
        result.Verify({.Stderr = L"", .ExitCode = 0});
        VERIFY_ARE_EQUAL(std::vector<std::wstring>{L"web"}, GetOutputLines(result));

        result = RunWslc(std::format(L"compose -p {} ps --all --services", ProjectName));
        result.Verify({.Stderr = L"", .ExitCode = 0});
        VERIFY_ARE_EQUAL((std::vector<std::wstring>{L"web", L"worker"}), GetOutputLines(result));

        result = RunWslc(std::format(L"compose -p {} ps --all --no-trunc", ProjectName));
        result.Verify({.Stderr = L"", .ExitCode = 0});
        VERIFY_IS_TRUE(result.StdoutContainsSubstring(Localization::WSLCCLI_TableHeaderName()));
        VERIFY_IS_TRUE(result.StdoutContainsSubstring(Localization::WSLCCLI_TableHeaderService()));
        VERIFY_IS_TRUE(result.StdoutContainsSubstring(WebContainerName));
        VERIFY_IS_TRUE(result.StdoutContainsSubstring(WorkerContainerName));
        VERIFY_IS_TRUE(result.StdoutContainsSubstring(ReplicaContainerName));
        VERIFY_IS_FALSE(result.StdoutContainsSubstring(OtherProjectContainerName));
        VERIFY_IS_FALSE(result.StdoutContainsSubstring(UnsupportedContainerName));
        VERIFY_IS_FALSE(result.StdoutContainsSubstring(L"spoofed"));
    }

private:
    static void CreateLabeledContainer(
        const std::wstring& name, const std::wstring& project, const std::wstring& metadataVersion, const std::wstring& service, const std::wstring& extraArgs)
    {
        const auto result = RunWslc(std::format(
            L"container create --name {} --label com.microsoft.wslc.compose.project={} --label "
            L"com.microsoft.wslc.compose.metadata-version={} --label {}={} {} {}",
            name,
            project,
            metadataVersion,
            ServiceLabel,
            service,
            extraArgs,
            AlpineTestImage().NameAndTag()));
        result.Verify({.Stderr = L"", .ExitCode = 0});
    }

    // Non-empty output lines with trailing table padding removed.
    static std::vector<std::wstring> GetOutputLines(const WSLCExecutionResult& result)
    {
        std::vector<std::wstring> lines;
        for (auto line : result.GetStdoutLines())
        {
            line.erase(line.find_last_not_of(L' ') + 1);
            if (!line.empty())
            {
                lines.push_back(std::move(line));
            }
        }

        return lines;
    }

    static void Cleanup()
    {
        EnsureContainerDoesNotExist(WebContainerName);
        EnsureContainerDoesNotExist(WorkerContainerName);
        EnsureContainerDoesNotExist(ReplicaContainerName);
        EnsureContainerDoesNotExist(OtherProjectContainerName);
        EnsureContainerDoesNotExist(UnsupportedContainerName);
        EnsureNetworkDoesNotExist(ProjectName + L"_default");
    }

    inline static const std::wstring ServiceLabel = L"com.microsoft.wslc.compose.service";
    inline static const std::wstring ProjectName = L"wslc-e2e-compose-ps";
    inline static const std::wstring WebContainerName = L"wslc-compose-ps-web";
    inline static const std::wstring WorkerContainerName = L"wslc-compose-ps-worker";
    inline static const std::wstring ReplicaContainerName = L"wslc-compose-ps-replica";
    inline static const std::wstring OtherProjectName = L"wslc-e2e-compose-ps-other";
    inline static const std::wstring OtherProjectContainerName = L"wslc-compose-ps-other";
    inline static const std::wstring UnsupportedContainerName = L"wslc-compose-ps-unsupported";
};

} // namespace WSLCE2ETests
