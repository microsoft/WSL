// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "TestImageRegistry.h"
#include "WSLCE2EComposeHelpers.h"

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
        RunCompose(L"hello", L"create");
        VerifyComposeProjectStatus(ProjectName(L"hello"), L"created(1)");
        RunCompose(L"hello", L"start");

        wsl::shared::retry::RetryWithTimeout<void>(
            []() {
                THROW_HR_IF(
                    HRESULT_FROM_WIN32(ERROR_RETRY),
                    InspectContainer(L"wslc-e2e-sample-hello-greeter-1").State.Status != "exited");
            },
            std::chrono::milliseconds(100),
            std::chrono::seconds(30));

        VERIFY_ARE_EQUAL(0, InspectContainer(L"wslc-e2e-sample-hello-greeter-1").State.ExitCode);
        RunWslcAndVerify(
            L"container logs wslc-e2e-sample-hello-greeter-1", {.Stdout = L"Hello from WSLC Compose!\n/tmp\n", .Stderr = L"", .ExitCode = 0});
        VerifyComposeProjectStatus(ProjectName(L"hello"), L"exited(1)");
        RunCompose(L"hello", L"remove");
        VerifyComposeProjectAbsent(ProjectName(L"hello"));
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_Sample_Web)
    {
        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, []() { Cleanup(); });
        RunCompose(L"web", L"create");
        RunCompose(L"web", L"start");
        VerifyComposeProjectStatus(ProjectName(L"web"), L"running(1)");

        const winrt::Windows::Web::Http::Filters::HttpBaseProtocolFilter filter;
        filter.CacheControl().WriteBehavior(winrt::Windows::Web::Http::Filters::HttpCacheWriteBehavior::NoCache);
        const winrt::Windows::Web::Http::HttpClient client(filter);
        const auto response = wsl::shared::retry::RetryWithTimeout<winrt::Windows::Web::Http::HttpResponseMessage>(
            [&]() { return client.GetAsync(winrt::Windows::Foundation::Uri(L"http://127.0.0.1:18080/")).get(); },
            std::chrono::milliseconds(100),
            std::chrono::seconds(30));
        VERIFY_ARE_EQUAL(200, static_cast<int>(response.StatusCode()));
        std::ifstream page{SampleDirectory(L"web") / L"site" / L"index.html", std::ios::binary};
        VERIFY_IS_TRUE(page.good());
        const std::string expectedPage{std::istreambuf_iterator<char>{page}, std::istreambuf_iterator<char>{}};
        VERIFY_ARE_EQUAL(wsl::shared::string::MultiByteToWide(expectedPage), std::wstring{response.Content().ReadAsStringAsync().get()});

        const auto inspect = InspectContainer(L"wslc-e2e-sample-web-web-1");
        VERIFY_ARE_EQUAL(1u, inspect.Mounts.size());
        VERIFY_ARE_EQUAL("bind", inspect.Mounts[0].Type);
        VERIFY_ARE_EQUAL("/www", inspect.Mounts[0].Destination);
        VERIFY_IS_FALSE(inspect.Mounts[0].ReadWrite);

        RunCompose(L"web", L"stop");
        VerifyComposeProjectStatus(ProjectName(L"web"), L"exited(1)");
        RunCompose(L"web", L"remove");
        VerifyComposeProjectAbsent(ProjectName(L"web"));
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_Sample_Network)
    {
        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, []() { Cleanup(); });
        RunCompose(L"network", L"create");
        VerifyComposeProjectStatus(ProjectName(L"network"), L"created(2)");
        RunCompose(L"network", L"start");
        VerifyComposeProjectStatus(ProjectName(L"network"), L"running(2)");
        VerifyServiceRequest();

        RunCompose(L"network", L"stop");
        VerifyComposeProjectStatus(ProjectName(L"network"), L"exited(2)");
        RunCompose(L"network", L"start");
        VerifyComposeProjectStatus(ProjectName(L"network"), L"running(2)");
        VerifyServiceRequest();

        RunCompose(L"network", L"stop");
        RunCompose(L"network", L"remove");
        VerifyComposeProjectAbsent(ProjectName(L"network"));
    }

private:
    static std::wstring ProjectName(std::wstring_view sample)
    {
        return std::format(L"wslc-e2e-sample-{}", sample);
    }

    static std::filesystem::path SampleDirectory(std::wstring_view sample)
    {
        return std::filesystem::path{wil::GetModuleFileNameW<std::wstring>(wil::GetModuleInstanceHandle())}.parent_path() /
               L"compose-samples" / sample;
    }

    static void RunCompose(std::wstring_view sample, std::wstring_view action)
    {
        auto command = std::format(L"compose -p {}", ProjectName(sample));
        if (action == L"create")
        {
            const auto composePath = SampleDirectory(sample) / L"compose.yaml";
            VERIFY_IS_TRUE(std::filesystem::is_regular_file(composePath));
            command += std::format(L" -f \"{}\"", composePath.wstring());
        }

        RunWslcAndVerify(std::format(L"{} {}", command, action), {.Stdout = L"", .Stderr = L"", .ExitCode = 0});
    }

    static void VerifyServiceRequest()
    {
        const auto result = wsl::shared::retry::RetryWithTimeout<WSLCExecutionResult>(
            []() {
                auto result = RunWslc(L"container exec wslc-e2e-sample-network-client-1 wget -qO- http://server:8080/");
                THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_RETRY), result.ExitCode != 0);
                return result;
            },
            std::chrono::milliseconds(100),
            std::chrono::seconds(30));
        result.Verify({.Stdout = L"Hello from the Compose server!\n", .Stderr = L"", .ExitCode = 0});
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
