// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "ImageModel.h"
#include "TestImageRegistry.h"
#include "WSLCE2EComposeHelpers.h"
#include "WSLCExecutor.h"
#include "WSLCE2EHelpers.h"

namespace WSLCE2ETests {

using wsl::shared::string::WideToMultiByte;

class WSLCE2EComposeDownTests
{
    WSLC_TEST_CLASS(WSLCE2EComposeDownTests)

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

    WSLC_TEST_METHOD(WSLCE2E_Compose_Down_RemovesProjectAndOrphans)
    {
        const auto projectDirectory = std::filesystem::current_path() / ProjectName;
        auto directoryCleanup = SetupTestDirectory(projectDirectory);
        auto resourceCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { Cleanup(); });
        const auto composePath = projectDirectory / L"compose.yaml";

        WriteComposeFile(composePath, AlpineTestImage().NameAndTag(), true);
        auto result = RunWslc(std::format(L"compose -f \"{}\" create", composePath.wstring()));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));

        result = RunWslc(std::format(L"compose -f \"{}\" start", composePath.wstring()));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        VerifyComposeProjectStatus(ProjectName, L"running(2)");

        // Containers for services absent from the documents are retained, and they keep the network in use.
        WriteComposeFile(composePath, AlpineTestImage().NameAndTag(), false);
        result = RunWslc(std::format(L"compose -f \"{}\" down -t 0", composePath.wstring()));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        VerifyContainerIsNotListed(OwnedContainerName);
        VerifyContainerIsListed(OrphanContainerName, L"running");
        VerifyNetworkIsListed(NetworkName);

        result = RunWslc(std::format(L"compose -f \"{}\" down -t 0 --remove-orphans", composePath.wstring()));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        VerifyContainerIsNotListed(OrphanContainerName);
        VerifyNetworkIsNotListed(NetworkName);
        VerifyComposeProjectAbsent(ProjectName);

        result = RunWslc(std::format(L"compose -p {} down", ProjectName));
        result.Verify({.Stderr = wsl::shared::Localization::WSLCCLI_ComposeNoResourceToRemove(ProjectName) + L"\r\n", .ExitCode = 0});
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_Down_ProjectNameRemovesImages)
    {
        const auto projectDirectory = std::filesystem::current_path() / ProjectName;
        auto directoryCleanup = SetupTestDirectory(projectDirectory);
        auto resourceCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { Cleanup(); });
        const auto composePath = projectDirectory / L"compose.yaml";

        RunWslcAndVerify(std::format(L"image tag {} {}", AlpineTestImage().NameAndTag(), TaggedImage), {.ExitCode = 0});
        WriteComposeFile(composePath, TaggedImage, false);
        auto result = RunWslc(std::format(L"compose -f \"{}\" create", composePath.wstring()));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        VERIFY_IS_TRUE(std::filesystem::remove_all(projectDirectory) > 0);

        result = RunWslc(std::format(L"compose -p {} down --rmi bogus", ProjectName));
        VERIFY_ARE_NOT_EQUAL(0u, result.ExitCode.value_or(0));
        VERIFY_IS_TRUE(result.StderrContainsSubstring(L"bogus"));
        VerifyComposeProjectStatus(ProjectName, L"created(1)");

        result = RunWslc(std::format(L"compose -p {} down --rmi all -v", ProjectName));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        VerifyComposeProjectAbsent(ProjectName);
        VerifyNetworkIsNotListed(NetworkName);
        VERIFY_IS_FALSE(IsImageRepositoryListed(TaggedImageRepository));
        VerifyImageIsListed(AlpineTestImage());
    }

private:
    static void WriteComposeFile(const std::filesystem::path& composePath, const std::wstring& image, bool includeOrphan)
    {
        auto content = std::format(
            R"(
services:
  owned:
    container_name: {}
    image: {}
    command: ["/bin/sh", "-c", "while true; do sleep 1; done"]
)",
            WideToMultiByte(OwnedContainerName),
            WideToMultiByte(image));

        if (includeOrphan)
        {
            content += std::format(
                R"(  orphan:
    container_name: {}
    image: {}
    command: ["/bin/sh", "-c", "while true; do sleep 1; done"]
)",
                WideToMultiByte(OrphanContainerName),
                WideToMultiByte(image));
        }

        WriteTestFileContent(composePath, content);
    }

    static bool IsImageRepositoryListed(const std::wstring& repository)
    {
        auto result = RunWslc(L"image list --format json");
        result.Verify({.Stderr = L"", .ExitCode = 0});
        const auto images = ParseNdjsonOutputAs<wsl::windows::wslc::models::ImageOutputInformation>(result);
        return std::ranges::find(images, WideToMultiByte(repository), &wsl::windows::wslc::models::ImageOutputInformation::Repository) !=
               images.end();
    }

    static void Cleanup()
    {
        EnsureContainerDoesNotExist(OwnedContainerName);
        EnsureContainerDoesNotExist(OrphanContainerName);
        EnsureNetworkDoesNotExist(NetworkName);
        if (IsImageRepositoryListed(TaggedImageRepository))
        {
            RunWslcAndVerify(std::format(L"image delete {}", TaggedImage), {.ExitCode = 0});
        }
    }

    inline static const std::wstring ProjectName = L"wslc-e2e-compose-down";
    inline static const std::wstring NetworkName = ProjectName + L"_default";
    inline static const std::wstring OwnedContainerName = L"wslc-compose-down-owned";
    inline static const std::wstring OrphanContainerName = L"wslc-compose-down-orphan";
    inline static const std::wstring TaggedImageRepository = L"wslc-e2e-compose-down-image";
    inline static const std::wstring TaggedImage = TaggedImageRepository + L":latest";
};

} // namespace WSLCE2ETests
