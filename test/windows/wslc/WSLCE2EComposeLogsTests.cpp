// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "TestImageRegistry.h"
#include "WSLCExecutor.h"
#include "WSLCE2EHelpers.h"

namespace WSLCE2ETests {

using wsl::shared::string::WideToMultiByte;

// Runs the network compose sample unchanged: a python web server and an alpine client.
class WSLCE2EComposeLogsTests
{
    WSLC_TEST_CLASS(WSLCE2EComposeLogsTests)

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

    WSLC_TEST_METHOD(WSLCE2E_Compose_Logs_RoutesStreamsPerContainer)
    {
        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, []() { Cleanup(); });
        StartProject();
        RequestServerPage();
        WriteClientOutput();

        // Stopped containers are included.
        RunWslc(std::format(L"compose -p {} stop -t 0", ProjectName)).Verify({.ExitCode = 0});

        auto result = RunWslc(std::format(L"compose -p {} logs", ProjectName));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        VERIFY_ARE_EQUAL((std::vector<std::wstring>{L"first", L"", L"second"}), LinesWithPrefix(result.Stdout, ClientPrefix()));
        VERIFY_ARE_EQUAL(std::vector<std::wstring>{L"client-error"}, LinesWithPrefix(result.Stderr, ClientPrefix()));

        // The server writes its access log to stderr.
        const std::wstring requestLog = L"\"GET / HTTP/1.1\" 200";
        const auto serverStderr = LinesWithPrefix(result.Stderr, ServerPrefix());
        VERIFY_ARE_EQUAL(1u, serverStderr.size());
        VERIFY_ARE_NOT_EQUAL(std::wstring::npos, serverStderr[0].find(requestLog));

        // Options are forwarded to each container; the client's stderr line precedes its last two stdout lines.
        result = RunWslc(std::format(L"compose -p {} logs --tail 2", ProjectName));
        VERIFY_ARE_EQUAL(0u, result.ExitCode.value_or(1));
        VERIFY_ARE_EQUAL((std::vector<std::wstring>{L"", L"second"}), LinesWithPrefix(result.Stdout, ClientPrefix()));
        VERIFY_IS_TRUE(LinesWithPrefix(result.Stderr, ClientPrefix()).empty());
    }

    WSLC_TEST_METHOD(WSLCE2E_Compose_Logs_FollowCancels)
    {
        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, []() { Cleanup(); });
        StartProject();

        auto logs = RunWslcInteractive(
            std::format(L"compose -p {} logs --follow", ProjectName), ElevationType::Elevated, std::nullopt, ProcessGroup::Create);

        RunWslc(std::format(L"container exec {} sh -c \"echo followed > /proc/1/fd/1\"", ClientContainerName)).Verify({.ExitCode = 0});
        logs.ExpectStdout(WideToMultiByte(ClientPrefix() + L"followed\n"));
        VERIFY_IS_TRUE(logs.IsRunning());

        logs.SendCtrlBreak();
        VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_CANCELLED), logs.Wait());
    }

private:
    static void StartProject()
    {
        const auto composePath = std::filesystem::path{wil::GetModuleFileNameW<std::wstring>(wil::GetModuleInstanceHandle())}.parent_path() /
                                 L"compose-samples" / L"network" / L"compose.yaml";

        RunWslc(std::format(L"compose -p {} -f \"{}\" create", ProjectName, composePath.wstring())).Verify({.ExitCode = 0});
        RunWslc(std::format(L"compose -p {} start", ProjectName)).Verify({.ExitCode = 0});
    }

    static void RequestServerPage()
    {
        wsl::shared::retry::RetryWithTimeout<void>(
            []() {
                const auto result = RunWslc(std::format(L"container exec {} wget -qO /dev/null http://server:8080/", ClientContainerName));
                THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_RETRY), result.ExitCode != 0);
            },
            std::chrono::milliseconds(100),
            std::chrono::minutes(2));
    }

    // The client service only sleeps, so write to its main process's output streams to produce log lines.
    static void WriteClientOutput()
    {
        RunWslc(std::format(
                    L"container exec {} sh -c \"echo client-error > /proc/1/fd/2; sleep 1; echo first > /proc/1/fd/1; echo > "
                    L"/proc/1/fd/1; echo second > /proc/1/fd/1\"",
                    ClientContainerName))
            .Verify({.Stdout = L"", .Stderr = L"", .ExitCode = 0});
    }

    static std::wstring Prefix(const std::wstring& containerName)
    {
        const auto width = std::max(ServerContainerName.size(), ClientContainerName.size());
        return std::format(L"{:<{}} | ", containerName, width);
    }

    static std::wstring ServerPrefix()
    {
        return Prefix(ServerContainerName);
    }

    static std::wstring ClientPrefix()
    {
        return Prefix(ClientContainerName);
    }

    // Content of the lines written with the given container prefix.
    static std::vector<std::wstring> LinesWithPrefix(const std::optional<std::wstring>& output, const std::wstring& prefix)
    {
        std::vector<std::wstring> lines;
        std::wstringstream stream(output.value_or(L""));
        std::wstring line;
        while (std::getline(stream, line))
        {
            if (line.ends_with(L'\r'))
            {
                line.pop_back();
            }

            if (line.starts_with(prefix))
            {
                lines.push_back(line.substr(prefix.size()));
            }
        }

        return lines;
    }

    static void Cleanup()
    {
        EnsureContainerDoesNotExist(ServerContainerName);
        EnsureContainerDoesNotExist(ClientContainerName);
        EnsureNetworkDoesNotExist(ProjectName + L"_default");
    }

    inline static const std::wstring ProjectName = L"wslc-e2e-compose-logs";
    inline static const std::wstring ServerContainerName = ProjectName + L"-server-1";
    inline static const std::wstring ClientContainerName = ProjectName + L"-client-1";
};

} // namespace WSLCE2ETests
