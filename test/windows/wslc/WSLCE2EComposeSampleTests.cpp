// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "TestImageRegistry.h"
#include "WSLCE2EHelpers.h"

namespace WSLCE2ETests {

class WSLCE2EComposeSampleTests
{
    WSLC_TEST_CLASS(WSLCE2EComposeSampleTests)

    TEST_CLASS_SETUP(ClassSetup)
    {
        TestImageRegistry::Instance().EnsureLoaded(AlpineTestImage());
        TestImageRegistry::Instance().EnsureLoaded(PythonTestImage());
        Cleanup();
        return true;
    }

    TEST_CLASS_CLEANUP(ClassCleanup)
    {
        Cleanup();
        return true;
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_Sample_Hello)
    {
        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, []() { Cleanup(); });
        RunCompose(
            L"hello",
            L"create",
            L"Creating Network wslc-e2e-sample-hello_default (1/1)\r\n"
            L"Creating Container wslc-e2e-sample-hello-greeter-1 (1/1)\r\n");
        RunCompose(L"hello", L"start", L"Starting Container wslc-e2e-sample-hello-greeter-1 (1/1)\r\n");

        wsl::shared::retry::RetryWithTimeout<void>(
            []() {
                THROW_HR_IF(
                    HRESULT_FROM_WIN32(ERROR_RETRY),
                    InspectContainer(L"wslc-e2e-sample-hello-greeter-1").State.Status != "exited");
            },
            std::chrono::milliseconds(100),
            std::chrono::minutes(2));

        VERIFY_ARE_EQUAL(0, InspectContainer(L"wslc-e2e-sample-hello-greeter-1").State.ExitCode);
        RunCompose(L"hello", L"stop", L"Stopping Container wslc-e2e-sample-hello-greeter-1 (1/1)\r\n");
        RunCompose(L"hello", L"remove", L"Removing Container wslc-e2e-sample-hello-greeter-1 (1/1)\r\n");
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_Sample_Web)
    {
        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, []() { Cleanup(); });
        RunCompose(
            L"web",
            L"create",
            L"Creating Network wslc-e2e-sample-web_default (1/1)\r\n"
            L"Creating Container wslc-e2e-sample-web-web-1 (1/1)\r\n");
        RunCompose(L"web", L"start", L"Starting Container wslc-e2e-sample-web-web-1 (1/1)\r\n");

        wsl::shared::retry::RetryWithTimeout<void>(
            []() { ExpectHttpResponse(L"http://127.0.0.1:18080/", 200); }, std::chrono::milliseconds(100), std::chrono::minutes(2));

        RunCompose(L"web", L"stop", L"Stopping Container wslc-e2e-sample-web-web-1 (1/1)\r\n");
        RunCompose(L"web", L"remove", L"Removing Container wslc-e2e-sample-web-web-1 (1/1)\r\n");
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_Sample_Network)
    {
        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, []() { Cleanup(); });
        RunCompose(
            L"network",
            L"create",
            L"Creating Network wslc-e2e-sample-network_default (1/1)\r\n"
            L"Creating Container wslc-e2e-sample-network-client-1 (1/2)\r\n"
            L"Creating Container wslc-e2e-sample-network-server-1 (2/2)\r\n");
        RunCompose(
            L"network",
            L"start",
            L"Starting Container wslc-e2e-sample-network-client-1 (1/2)\r\n"
            L"Starting Container wslc-e2e-sample-network-server-1 (2/2)\r\n");

        const auto result = wsl::shared::retry::RetryWithTimeout<WSLCExecutionResult>(
            []() {
                auto result = RunWslc(L"container exec wslc-e2e-sample-network-client-1 wget -qO- http://server:8080/");
                THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_RETRY), result.ExitCode != 0);
                return result;
            },
            std::chrono::milliseconds(100),
            std::chrono::minutes(2));
        result.Verify({.Stderr = L"", .ExitCode = 0});

        RunCompose(
            L"network",
            L"stop",
            L"Stopping Container wslc-e2e-sample-network-client-1 (1/2)\r\n"
            L"Stopping Container wslc-e2e-sample-network-server-1 (2/2)\r\n");
        RunCompose(
            L"network",
            L"remove",
            L"Removing Container wslc-e2e-sample-network-client-1 (1/2)\r\n"
            L"Removing Container wslc-e2e-sample-network-server-1 (2/2)\r\n");
    }

private:
    static std::wstring ProjectName(std::wstring_view sample)
    {
        return std::format(L"wslc-e2e-sample-{}", sample);
    }

    static void RunCompose(std::wstring_view sample, std::wstring_view action, std::wstring expectedStderr)
    {
        auto command = std::format(L"compose -p {}", ProjectName(sample));
        if (action == L"create")
        {
            const auto composePath =
                std::filesystem::path{wil::GetModuleFileNameW<std::wstring>(wil::GetModuleInstanceHandle())}.parent_path() /
                L"compose-samples" / sample / L"compose.yaml";
            command += std::format(L" -f \"{}\"", composePath.wstring());
        }

        RunWslcAndVerify(std::format(L"{} {}", command, action), {.Stderr = std::move(expectedStderr), .ExitCode = 0});
    }

    static void Cleanup()
    {
        EnsureContainerDoesNotExist(L"wslc-e2e-sample-hello-greeter-1");
        EnsureContainerDoesNotExist(L"wslc-e2e-sample-web-web-1");
        EnsureContainerDoesNotExist(L"wslc-e2e-sample-network-client-1");
        EnsureContainerDoesNotExist(L"wslc-e2e-sample-network-server-1");
        for (const auto* sample : {L"hello", L"web", L"network"})
        {
            EnsureNetworkDoesNotExist(ProjectName(sample) + L"_default");
        }
    }
};

} // namespace WSLCE2ETests
