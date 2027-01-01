/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    WslcSdkWinRtTests.cpp

Abstract:

    This file contains test cases for the WSLC SDK WinRT projection.

--*/

#include "precomp.h"
#include "Common.h"
#include "SubProcess.h"
#include "wslcsdk.h"
#include "WslcsdkPrivate.h"
#include "WSLCContainerLauncher.h"
#include "wslutil.h"
#include "wslc_schema.h"
#include "wslpolicies.h"
#include "WSLCE2EHelpers.h"

#include "winrt/Container.h"
#include "winrt/Helpers.h"
#include "winrt/Process.h"
#include "winrt/ProcessCrashInformation.h"
#include "winrt/Session.h"

#include <ctxtcall.h>
#include <winrt/Microsoft.WSL.Containers.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Networking.h>
#include <winrt/Windows.Storage.Streams.h>

using winrt::Windows::Foundation::TimeSpan;
using winrt::Windows::Foundation::Uri;
using namespace winrt::Windows::Foundation::Collections;
using namespace winrt::Windows::Storage::Streams;
using namespace std::chrono_literals;

namespace WSLCSDK = winrt::Microsoft::WSL::Containers;

extern std::wstring g_testDataPath;
extern bool g_fastTestRun;

#define VERIFY_THROWS_HR(operation, expectedHr) \
    VERIFY_THROWS_SPECIFIC( \
        operation, winrt::hresult_error, [&](winrt::hresult_error const& e) { return e.code().value == expectedHr; })

#define IGNORE_ERRORS(operation) \
    try \
    { \
        operation; \
    } \
    CATCH_LOG()
#define SCOPE_CLEANUP(operation) wil::scope_exit([&]() { IGNORE_ERRORS(operation) })
#define DELETE_CONTAINER_ON_SCOPE_EXIT(container) SCOPE_CLEANUP(container.Delete(WSLCSDK::DeleteContainerOption::Force))
#define DELETE_IMAGE_ON_SCOPE_EXIT(imageName) SCOPE_CLEANUP(m_defaultSession.DeleteImage(imageName))

struct CapturedProcessOutput
{
    uint32_t ExitCode;
    std::wstring StandardOutput;
    std::wstring StandardError;
};

std::wstring ReadStream(IInputStream const& stream)
{
    std::wstring output;
    DataReader reader{stream};
    reader.UnicodeEncoding(winrt::Windows::Storage::Streams::UnicodeEncoding::Utf8);
    uint32_t bytesRead;
    do
    {
        bytesRead = reader.LoadAsync(1024).get();
        output += reader.ReadString(bytesRead).c_str();
    } while (bytesRead > 0);
    return output;
}

// Builds process settings for the given command line. The output mode defaults to Stream so that
// stdout / stderr can be read back by the caller.
WSLCSDK::ProcessSettings MakeProcessSettings(
    std::span<const std::wstring_view> commandLine,
    bool enableStandardInput = false,
    WSLCSDK::ProcessOutputMode outputMode = WSLCSDK::ProcessOutputMode::Stream)
{
    std::vector<winrt::hstring> arguments;
    arguments.reserve(commandLine.size());
    for (const auto& argument : commandLine)
    {
        arguments.emplace_back(argument);
    }

    auto procSettings = WSLCSDK::ProcessSettings();
    procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>(std::move(arguments)));
    procSettings.OutputMode(outputMode);
    procSettings.EnableStandardInput(enableStandardInput);
    return procSettings;
}

// Writes the given input to a process's stdin and closes the stream so that the process sees EOF.
// Requires ProcessSettings::EnableStandardInput(true).
void WriteToProcessStdin(WSLCSDK::Process const& process, winrt::hstring const& input)
{
    auto stdinStream = process.GetInputStream();
    DataWriter writer{stdinStream};
    writer.WriteString(input);
    writer.StoreAsync().get();
    writer.FlushAsync().get();
    writer.DetachStream();
    stdinStream.Close();
}

// Pumps an STA so a handler can make a synchronous COM call into it, as a non-agile handler's proxy does.
class StaThread
{
public:
    StaThread()
    {
        std::promise<wil::com_ptr<IContextCallback>> contextPromise;
        m_thread = std::thread([&]() {
            try
            {
                auto coInit = wil::CoInitializeEx(COINIT_APARTMENTTHREADED);
                wil::com_ptr<IContextCallback> context;
                THROW_IF_FAILED(CoGetObjectContext(IID_PPV_ARGS(&context)));
                contextPromise.set_value(context);

                DWORD index{};
                LOG_IF_FAILED(CoWaitForMultipleHandles(0, INFINITE, 1, m_stopPumping.addressof(), &index));
            }
            catch (...)
            {
                contextPromise.set_exception(std::current_exception());
            }
        });

        auto joinOnFailure = wil::scope_exit([&]() { m_thread.join(); });
        m_context = contextPromise.get_future().get();
        joinOnFailure.release();
    }

    ~StaThread()
    {
        m_stopPumping.SetEvent();
        m_thread.join();
    }

    NON_COPYABLE(StaThread);
    NON_MOVABLE(StaThread);

    // Runs the callback on the STA through a synchronous COM call from the current thread.
    HRESULT Call(std::function<void()>& callback) const
    {
        ComCallData callData{};
        callData.pUserDefined = &callback;
        return m_context->ContextCallback(
            [](ComCallData* data) -> HRESULT {
                (*static_cast<std::function<void()>*>(data->pUserDefined))();
                return S_OK;
            },
            &callData,
            IID_ICallbackWithNoReentrancyToApplicationSTA,
            5,
            nullptr);
    }

private:
    wil::unique_event m_stopPumping{wil::EventOptions::ManualReset};
    std::thread m_thread;
    wil::com_ptr<IContextCallback> m_context;
};

class WslcSdkWinRtTests
{
    WSLC_TEST_CLASS(WslcSdkWinRtTests)

    std::filesystem::path m_storagePath;
    WSLCSDK::Session m_defaultSession{nullptr};

    static inline constexpr auto c_testSessionName = L"wslc-winrt-test";

    // -----------------------------------------------------------------------
    // Helpers
    // -----------------------------------------------------------------------

    enum class ProcessCallbackKind
    {
        Output,
        Error,
        Exit,
    };

    static winrt::event_token AddProcessCallback(WSLCSDK::Process const& process, ProcessCallbackKind kind, std::function<void()> handler)
    {
        switch (kind)
        {
        case ProcessCallbackKind::Output:
            return process.OutputReceived([handler = std::move(handler)](winrt::array_view<const uint8_t>) { handler(); });
        case ProcessCallbackKind::Error:
            return process.ErrorReceived([handler = std::move(handler)](winrt::array_view<const uint8_t>) { handler(); });
        case ProcessCallbackKind::Exit:
            return process.Exited([handler = std::move(handler)](int32_t) { handler(); });
        }

        THROW_HR(E_UNEXPECTED);
    }

    static void RemoveProcessCallback(WSLCSDK::Process const& process, ProcessCallbackKind kind, winrt::event_token token)
    {
        switch (kind)
        {
        case ProcessCallbackKind::Output:
            process.OutputReceived(token);
            return;
        case ProcessCallbackKind::Error:
            process.ErrorReceived(token);
            return;
        case ProcessCallbackKind::Exit:
            process.Exited(token);
            return;
        }
    }

    template <typename T>
    static void VerifyFinalReleaseFromCallback(T owner, WSLCSDK::Process process, ProcessCallbackKind kind)
    {
        constexpr DWORD c_completionTimeoutMs = 2 * 60 * 1000;

        struct CallbackState
        {
            wil::unique_event releaseReturned{wil::EventOptions::ManualReset};
            wil::unique_event resumeCallback{wil::EventOptions::ManualReset};
            wil::unique_event callbackReturned{wil::EventOptions::ManualReset};
            wil::unique_event processDestroyed{wil::EventOptions::ManualReset};
            std::atomic<bool> callbackTimedOut{false};
        };

        struct DestructionSignal
        {
            std::shared_ptr<CallbackState> State;
            ~DestructionSignal()
            {
                State->processDestroyed.SetEvent();
            }
        };

        auto state = std::make_shared<CallbackState>();
        {
            auto signal = std::make_shared<DestructionSignal>(state);

            // The marker's event must not be executing when the final reference is released.
            switch (kind)
            {
            case ProcessCallbackKind::Output:
            case ProcessCallbackKind::Error:
                process.Exited([signal](int32_t) {});
                break;
            case ProcessCallbackKind::Exit:
                process.OutputReceived([signal](winrt::array_view<const uint8_t>) {});
                break;
            }
        }

        const auto token = AddProcessCallback(process, kind, [owner = std::move(owner), state]() mutable {
            if (!owner)
            {
                return;
            }

            owner = nullptr;
            state->releaseReturned.SetEvent();
            state->callbackTimedOut = !state->resumeCallback.wait(c_completionTimeoutMs);
            state->callbackReturned.SetEvent();
        });

        auto weakProcess = winrt::make_weak(process);
        auto input = process.GetInputStream();
        process = nullptr;

        auto cleanup = wil::scope_exit([&]() {
            state->resumeCallback.SetEvent();
            IGNORE_ERRORS(input.Close());
            if (auto strongProcess = weakProcess.get())
            {
                IGNORE_ERRORS(strongProcess.Close());
                RemoveProcessCallback(strongProcess, kind, token);
            }
        });

        DataWriter writer{input};
        writer.WriteString(L"go\n");
        writer.StoreAsync().get();
        writer.DetachStream();
        input.Close();

        VERIFY_IS_TRUE(state->releaseReturned.wait(c_completionTimeoutMs));
        VERIFY_IS_FALSE(state->processDestroyed.wait(2 * 1000));
        state->resumeCallback.SetEvent();
        VERIFY_IS_TRUE(state->callbackReturned.wait(c_completionTimeoutMs));
        VERIFY_IS_TRUE(state->processDestroyed.wait(c_completionTimeoutMs));
        VERIFY_IS_FALSE(state->callbackTimedOut.load());
    }

    void VerifyUnloadFromCallback(bool releaseContainer)
    {
        const auto clientPath = std::filesystem::path(wil::GetModuleFileNameW<std::wstring>(wil::GetModuleInstanceHandle())).parent_path() /
                                L"wslcsdkunload.exe";
        const auto ownerKind = releaseContainer ? L"container" : L"process";
        const auto sessionName = std::format(L"wslc-winrt-unload-{}", ownerKind);
        const auto commandLine = std::format(
            L"\"{}\" \"{}\" \"{}\" \"{}\" {}",
            clientPath.wstring(),
            sessionName,
            (m_storagePath / sessionName).wstring(),
            GetTestImagePath("debian:latest").wstring(),
            ownerKind);

        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
            wil::com_ptr<IWSLCSessionManager> manager;
            THROW_IF_FAILED(CoCreateInstance(__uuidof(WSLCSessionManager), nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&manager)));
            wsl::windows::common::security::ConfigureForCOMImpersonation(manager.get());
            wil::com_ptr<IWSLCSession> session;
            if (SUCCEEDED(manager->OpenSessionByName(sessionName.c_str(), &session)))
            {
                wsl::windows::common::security::ConfigureForCOMImpersonation(session.get());
                LOG_IF_FAILED(session->Terminate());
            }
        });
        wil::unique_handle job{CreateJobObjectW(nullptr, nullptr)};
        VERIFY_IS_NOT_NULL(job.get());
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jobLimits{};
        jobLimits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        VERIFY_WIN32_BOOL_SUCCEEDED(SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &jobLimits, sizeof(jobLimits)));

        wsl::windows::common::SubProcess client(clientPath.c_str(), commandLine.c_str());
        client.SetJobObject(job.get());
        const auto result = client.RunAndCaptureOutput();
        LogInfo("SDK unload client (%ls): %ls%ls", ownerKind, result.Stdout.c_str(), result.Stderr.c_str());
        VERIFY_ARE_EQUAL(0u, result.ExitCode);
    }

    void StartProcessAndWaitForExit(WSLCSDK::Process const& process, std::chrono::milliseconds timeout = 2min)
    {
        std::promise<void> promise;
        auto autoRevoker = process.Exited(winrt::auto_revoke, [&](int32_t) { promise.set_value(); });
        process.Start();
        VERIFY_ARE_EQUAL(promise.get_future().wait_for(timeout), std::future_status::ready);
    }

    void StartContainerAndWaitForInitProcessExit(WSLCSDK::Container const& container, std::chrono::milliseconds timeout = 2min)
    {
        auto initProcess = container.InitProcess();
        std::promise<void> promise;
        auto autoRevoker = initProcess.Exited(winrt::auto_revoke, [&](int32_t) { promise.set_value(); });
        container.Start();
        VERIFY_ARE_EQUAL(promise.get_future().wait_for(timeout), std::future_status::ready);
    }

    // Starts a process whose stdin is enabled (using the provided starter, since the init process is
    // started by the container), writes the given input to stdin, and returns its stdout.
    template <typename TStart>
    std::wstring RunProcessWithStdin(WSLCSDK::Process const& process, TStart&& start, winrt::hstring const& input, std::chrono::milliseconds timeout = 2min)
    {
        std::promise<void> promise;
        auto autoRevoker = process.Exited(winrt::auto_revoke, [&](int32_t) { promise.set_value(); });

        start();

        // Acquire the output stream before writing so that it is not missed once the process exits.
        auto stdoutStream = process.GetOutputStream(WSLCSDK::ProcessOutputHandle::StandardOutput);
        WriteToProcessStdin(process, input);

        VERIFY_ARE_EQUAL(promise.get_future().wait_for(timeout), std::future_status::ready);
        return ReadStream(stdoutStream);
    }

    CapturedProcessOutput GetProcessOutput(WSLCSDK::Process const& process)
    {
        CapturedProcessOutput output;
        output.ExitCode = process.ExitCode();
        output.StandardOutput = ReadStream(process.GetOutputStream(WSLCSDK::ProcessOutputHandle::StandardOutput));
        output.StandardError = ReadStream(process.GetOutputStream(WSLCSDK::ProcessOutputHandle::StandardError));

        return output;
    }

    void WaitForProcessOutput(WSLCSDK::Process const& process, std::string_view marker, std::chrono::seconds timeout = 60s)
    {
        auto stream = process.GetOutputStream(WSLCSDK::ProcessOutputHandle::StandardOutput);
        Buffer buffer{1024};

        std::string accumulated;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (auto now = std::chrono::steady_clock::now(); now < deadline; now = std::chrono::steady_clock::now())
        {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);

            // N.B. InputStreamOptions::Partial is not supported.
            auto read = stream.ReadAsync(buffer, buffer.Capacity(), InputStreamOptions::None);
            if (read.wait_for(remaining) != winrt::Windows::Foundation::AsyncStatus::Completed)
            {
                break;
            }

            const auto result = read.GetResults();
            if (result.Length() == 0)
            {
                break;
            }

            accumulated.append(reinterpret_cast<const char*>(result.data()), result.Length());
            if (accumulated.find(marker) != std::string::npos)
            {
                return;
            }
        }

        LogError("Timed out waiting for process output marker: '%hs'. Output: '%hs'", std::string(marker).c_str(), accumulated.c_str());
        VERIFY_FAIL();
    }

    struct RunContainerOptions
    {
        std::vector<winrt::hstring> commandLine = {};
        bool enableGpu = false;
        std::optional<winrt::hstring> name = std::nullopt;
        std::chrono::milliseconds timeout = 2min;
        std::optional<WSLCSDK::ContainerNetworkingMode> networkingMode = std::nullopt;
    };

    // Creates and starts a one-shot container, waits for the init process to
    // exit, and returns the exit code.
    CapturedProcessOutput RunContainerAndWaitForExit(winrt::hstring imageName, RunContainerOptions options = {})
    {
        auto procSettings = WSLCSDK::ProcessSettings();
        if (!options.commandLine.empty())
        {
            procSettings.CommandLine(winrt::single_threaded_vector(std::move(options.commandLine)));
        }

        procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Stream);

        auto containerSettings = WSLCSDK::ContainerSettings(imageName);
        containerSettings.InitProcess(procSettings);
        containerSettings.EnableGpu(options.enableGpu);

        if (options.name)
        {
            containerSettings.Name(options.name.value());
        }

        if (options.networkingMode)
        {
            containerSettings.NetworkingMode(options.networkingMode.value());
        }

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        StartContainerAndWaitForInitProcessExit(container, options.timeout);
        auto output = GetProcessOutput(container.InitProcess());

        IGNORE_ERRORS(container.Delete(WSLCSDK::DeleteContainerOption::Force));

        return output;
    }

    bool HasImage(winrt::hstring const& imageName)
    {
        auto images = m_defaultSession.GetImages();
        return std::any_of(images.begin(), images.end(), [&](auto const& img) { return img.Name() == imageName; });
    }

    // Starts a local wslc-registry container using host-mode networking.
    // Host networking is not exposed by the WinRT projection, so this helper
    // uses WSLCContainerLauncher with the raw session handle.
    std::pair<wsl::windows::common::RunningWSLCContainer, std::string> StartLocalRegistry(
        const std::string& username = {}, const std::string& password = {}, uint16_t port = 5000)
    {
        // Get the IWSLCSession COM object from the SDK session handle and delegate to the shared helper.
        wil::com_ptr<IWSLCSession> comSession;
        VERIFY_SUCCEEDED(reinterpret_cast<WslcSessionImpl*>(WSLCSDK::implementation::GetHandle(m_defaultSession))
                             ->GetSession()
                             ->QueryInterface(IID_PPV_ARGS(comSession.put())));
        return WSLCE2ETests::StartLocalRegistry(*comSession, username, password, port);
    }

    // Tags and pushes an image to a local registry via the SDK APIs.
    void PushImageToRegistry(const std::string& repo, const std::string& tag, const std::string& registryAddress, const std::string& registryAuth)
    {
        const auto imageName = winrt::to_hstring(std::format("{}:{}", repo, tag));
        const auto registryRepo = winrt::to_hstring(std::format("{}/{}", registryAddress, repo));
        const auto registryImage = winrt::to_hstring(std::format("{}/{}:{}", registryAddress, repo, tag));

        VERIFY_IS_TRUE(HasImage(imageName));

        m_defaultSession.TagImage(WSLCSDK::TagImageOptions(imageName, registryRepo, winrt::to_hstring(tag)));

        // Ensures the registry-prefixed tag is removed after the push.
        auto cleanup = DELETE_IMAGE_ON_SCOPE_EXIT(registryImage);

        m_defaultSession.PushImageAsync(WSLCSDK::PushImageOptions(registryImage, winrt::to_hstring(registryAuth))).get();
    }

    TEST_CLASS_SETUP(TestClassSetup)
    {
        WSADATA wsaData;
        THROW_IF_WIN32_ERROR(WSAStartup(MAKEWORD(2, 2), &wsaData));

        winrt::init_apartment();

        // Use the same storage path as WSLC runtime tests to reduce pull overhead.
        m_storagePath = std::filesystem::current_path() / "test-storage";

        // Build session settings using the WinRT API
        auto settings = WSLCSDK::SessionSettings(c_testSessionName, m_storagePath.wstring());
        settings.CpuCount(4);
        settings.MemorySizeInMB(2048);
        settings.Timeout(std::chrono::duration_cast<TimeSpan>(30s));
        settings.VhdRequirements(WSLCSDK::VhdOptions(L"", 4096ull * 1024 * 1024, WSLCSDK::VhdType::Dynamic));

        m_defaultSession = WSLCSDK::Session(settings);
        m_defaultSession.Start();

        // Pull images required by the tests (no-op if already present).
        for (const auto* imageName : {"debian:latest", "python:3.12-alpine", "hello-world:latest", "wslc-registry:latest"})
        {
            const auto imagePath = GetTestImagePath(imageName);
            m_defaultSession.LoadImageAsync(imagePath.wstring()).get();
        }

        return true;
    }

    TEST_CLASS_CLEANUP(TestClassCleanup)
    {
        if (m_defaultSession)
        {
            m_defaultSession.Terminate();
            m_defaultSession = nullptr;
        }

        // Preserve the VHD in fast-run mode so subsequent runs skip image pulling.
        if (!g_fastTestRun && !m_storagePath.empty())
        {
            std::error_code error;
            std::filesystem::remove_all(m_storagePath, error);
            if (error)
            {
                LogError("Failed to cleanup storage path %ws: %hs", m_storagePath.c_str(), error.message().c_str());
            }
        }

        return true;
    }

    // -----------------------------------------------------------------------
    // Session tests
    // -----------------------------------------------------------------------

    WSLC_TEST_METHOD(CreateSession)
    {
        const std::filesystem::path extraStorage = m_storagePath / "wslc-winrt-extra-session-storage";

        auto settings = WSLCSDK::SessionSettings(L"wslc-winrt-extra-session", extraStorage.wstring());
        settings.CpuCount(2);
        settings.MemorySizeInMB(1024);
        settings.Timeout(std::chrono::duration_cast<TimeSpan>(30s));
        settings.VhdRequirements(WSLCSDK::VhdOptions(L"", 1024ull * 1024 * 1024, WSLCSDK::VhdType::Dynamic));

        // Positive: Creation must succeed with valid settings.
        {
            auto session = WSLCSDK::Session(settings);
            VERIFY_IS_NOT_NULL(session);
        }

        // Negative: Must throw if used before Start()
        {
            auto session = WSLCSDK::Session(settings);
            VERIFY_THROWS_HR(std::ignore = session.GetImages(), E_ILLEGAL_METHOD_CALL);
        }

        // Positive: Starting the session must succeed.
        {
            auto session = WSLCSDK::Session(settings);
            VERIFY_NO_THROW(session.Start());
        }

        // Negative: Null settings must fail.
        {
            VERIFY_THROWS_HR(WSLCSDK::Session(WSLCSDK::SessionSettings{nullptr}), E_POINTER);
        }
    }

    WSLC_TEST_METHOD(SessionHostLoopback)
    {
        constexpr uint16_t c_hostLoopbackTestPort = 1239;
        constexpr auto c_hostLoopbackName = L"wslc-winrt-loopback.internal";
        const auto endpoint = std::format(L"http://127.0.0.1:{}/", c_hostLoopbackTestPort);
        UniqueWebServer server(endpoint.c_str(), L"winrt-host-loopback-ok");
        ExpectHttpResponse(endpoint.c_str(), HTTP_STATUS_OK, true);

        const std::filesystem::path storage = m_storagePath / "wslc-winrt-host-loopback-storage";
        auto cleanupStorage = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] { std::filesystem::remove_all(storage); });

        auto settings = WSLCSDK::SessionSettings(L"wslc-winrt-host-loopback-test", storage.wstring());

        // Host loopback is disabled by default.
        VERIFY_ARE_EQUAL(settings.HostLoopback(), winrt::hstring{});

        // The settings keep their own copy of the hostname, so a temporary string can be passed.
        settings.HostLoopback(winrt::hstring{c_hostLoopbackName});
        VERIFY_ARE_EQUAL(settings.HostLoopback(), winrt::hstring{c_hostLoopbackName});

        auto session = WSLCSDK::Session(settings);
        session.Start();

        // Negative: the hostname cannot be changed once the session has started.
        VERIFY_THROWS_HR(settings.HostLoopback(L""), E_ILLEGAL_STATE_CHANGE);

        session.LoadImageAsync(GetTestImagePath("python:3.12-alpine").wstring()).get();

        // Positive: the hostname reaches the Windows host loopback on the first session start.
        {
            const auto url = std::format(L"http://{}:{}/", c_hostLoopbackName, c_hostLoopbackTestPort);
            const std::wstring_view commandLine[] = {L"wget", L"-q", L"-T", L"60", L"-O", L"-", url};

            auto containerSettings = WSLCSDK::ContainerSettings(L"python:3.12-alpine");
            containerSettings.InitProcess(MakeProcessSettings(commandLine));
            containerSettings.NetworkingMode(WSLCSDK::ContainerNetworkingMode::Bridged);

            auto container = session.CreateContainer(containerSettings);
            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

            StartContainerAndWaitForInitProcessExit(container);
            auto output = GetProcessOutput(container.InitProcess());

            VERIFY_ARE_EQUAL(output.ExitCode, 0u);
            VERIFY_ARE_EQUAL(output.StandardOutput, L"winrt-host-loopback-ok");
        }

        session.Terminate();
    }

    WSLC_TEST_METHOD(TerminationHandler)
    {
        // Positive: Terminating the session must trigger a graceful shutdown and fire the event
        std::promise<WSLCSDK::SessionTerminationReason> promise;

        const std::filesystem::path extraStorage = m_storagePath / "wslc-winrt-termh-storage";

        auto settings = WSLCSDK::SessionSettings(L"wslc-winrt-termh", extraStorage.wstring());
        settings.Timeout(std::chrono::duration_cast<TimeSpan>(30s));

        auto session = WSLCSDK::Session(settings);
        session.Terminated([&](WSLCSDK::SessionTerminationReason reason) { promise.set_value(reason); });

        session.Start();

        session.Terminate();

        auto future = promise.get_future();
        VERIFY_ARE_EQUAL(future.wait_for(30s), std::future_status::ready);
        VERIFY_ARE_EQUAL(future.get(), WSLCSDK::SessionTerminationReason::Shutdown);
    }

    // A regression here deadlocks, so bound it with TAEF's TestTimeout (not enforced with /inproc).
    TAEF_BEGIN_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE(TerminationHandlerCloseIsRejected)
    TEST_METHOD_PROPERTY(L"Ignore[not(@Version=2)]", L"true")
    TEST_METHOD_PROPERTY(L"TestTimeout", L"0:5")
    TAEF_END_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE()
    TEST_METHOD(TerminationHandlerCloseIsRejected)
    {
        const std::filesystem::path extraStorage = m_storagePath / "wslc-winrt-termh-close-storage";

        auto settings = WSLCSDK::SessionSettings(L"wslc-winrt-termh-close", extraStorage.wstring());
        settings.Timeout(std::chrono::duration_cast<TimeSpan>(30s));

        auto session = WSLCSDK::Session(settings);

        auto tryClose = [&]() -> HRESULT {
            try
            {
                session.Close();
                return S_OK;
            }
            catch (winrt::hresult_error const& e)
            {
                return e.code();
            }
        };

        // Negative: Close() must be rejected from every Terminated handler, since it would wait for the handler itself.
        std::promise<HRESULT> firstHandlerResult;
        std::promise<HRESULT> secondHandlerResult;
        session.Terminated([&](WSLCSDK::SessionTerminationReason) { firstHandlerResult.set_value(tryClose()); });
        session.Terminated([&](WSLCSDK::SessionTerminationReason) { secondHandlerResult.set_value(tryClose()); });

        // Drain the handlers before the promises and tryClose they capture are destroyed, including on early test failure.
        auto closeOnExit = SCOPE_CLEANUP(session.Close());

        session.Start();
        session.Terminate();

        auto firstResult = firstHandlerResult.get_future();
        auto secondResult = secondHandlerResult.get_future();
        VERIFY_ARE_EQUAL(firstResult.wait_for(30s), std::future_status::ready);
        VERIFY_ARE_EQUAL(secondResult.wait_for(30s), std::future_status::ready);
        VERIFY_ARE_EQUAL(firstResult.get(), E_ILLEGAL_METHOD_CALL);
        VERIFY_ARE_EQUAL(secondResult.get(), E_ILLEGAL_METHOD_CALL);

        // Positive: The rejected Close() must not release anything, so the session remains open until closed outside the handler.
        VERIFY_IS_NOT_NULL(WSLCSDK::implementation::GetHandle(session));
        session.Close();
        VERIFY_THROWS_HR(std::ignore = WSLCSDK::implementation::GetHandle(session), E_ILLEGAL_METHOD_CALL);
    }

    // A regression here deadlocks, so bound it with TAEF's TestTimeout (not enforced with /inproc).
    TAEF_BEGIN_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE(TerminationHandlerCloseFromStaCallIsRejected)
    TEST_METHOD_PROPERTY(L"Ignore[not(@Version=2)]", L"true")
    TEST_METHOD_PROPERTY(L"TestTimeout", L"0:5")
    TAEF_END_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE()
    TEST_METHOD(TerminationHandlerCloseFromStaCallIsRejected)
    {
        StaThread sta;

        DWORD raisingThreadId = 0;
        DWORD staThreadId = 0;
        GUID raisingLogicalThreadId = GUID_NULL;
        GUID staLogicalThreadId = GUID_NULL;
        HRESULT raisingLogicalThreadIdResult = E_UNEXPECTED;
        HRESULT staLogicalThreadIdResult = E_UNEXPECTED;
        HRESULT staCloseResult = S_OK;

        const std::filesystem::path extraStorage = m_storagePath / "wslc-winrt-termh-sta-storage";

        auto settings = WSLCSDK::SessionSettings(L"wslc-winrt-termh-sta", extraStorage.wstring());
        settings.Timeout(std::chrono::duration_cast<TimeSpan>(30s));

        auto session = WSLCSDK::Session(settings);

        std::function<void()> closeOnSta = [&]() {
            staThreadId = GetCurrentThreadId();
            staLogicalThreadIdResult = CoGetCurrentLogicalThreadId(&staLogicalThreadId);
            try
            {
                session.Close();
            }
            catch (winrt::hresult_error const& e)
            {
                staCloseResult = e.code();
            }
        };

        // Negative: Close() must be rejected on a thread serving a synchronous COM call made by the handler.
        std::promise<HRESULT> handlerResult;
        session.Terminated([&](WSLCSDK::SessionTerminationReason) {
            raisingThreadId = GetCurrentThreadId();
            raisingLogicalThreadIdResult = CoGetCurrentLogicalThreadId(&raisingLogicalThreadId);
            handlerResult.set_value(sta.Call(closeOnSta));
        });

        // Drain the handler before the STA stops pumping and before the state it captures is destroyed.
        auto closeOnExit = SCOPE_CLEANUP(session.Close());

        session.Start();
        session.Terminate();

        auto result = handlerResult.get_future();
        VERIFY_ARE_EQUAL(result.wait_for(30s), std::future_status::ready);
        VERIFY_SUCCEEDED(result.get());
        VERIFY_ARE_NOT_EQUAL(staThreadId, raisingThreadId);
        VERIFY_SUCCEEDED(raisingLogicalThreadIdResult);
        VERIFY_SUCCEEDED(staLogicalThreadIdResult);
        VERIFY_IS_FALSE(IsEqualGUID(raisingLogicalThreadId, GUID_NULL));
        VERIFY_IS_TRUE(IsEqualGUID(staLogicalThreadId, raisingLogicalThreadId));
        VERIFY_ARE_EQUAL(staCloseResult, E_ILLEGAL_METHOD_CALL);

        // Positive: The rejected Close() must not release anything.
        VERIFY_IS_NOT_NULL(WSLCSDK::implementation::GetHandle(session));
        session.Close();
        VERIFY_THROWS_HR(std::ignore = WSLCSDK::implementation::GetHandle(session), E_ILLEGAL_METHOD_CALL);
    }

    WSLC_TEST_METHOD(CloseWaitsForTerminationHandler)
    {
        const std::filesystem::path extraStorage = m_storagePath / "wslc-winrt-termh-wait-storage";

        auto settings = WSLCSDK::SessionSettings(L"wslc-winrt-termh-wait", extraStorage.wstring());
        settings.Timeout(std::chrono::duration_cast<TimeSpan>(30s));

        wil::unique_event handlerEntered{wil::EventOptions::ManualReset};
        wil::unique_event releaseHandler{wil::EventOptions::ManualReset};
        std::atomic<bool> handlerReturned{false};

        auto session = WSLCSDK::Session(settings);
        session.Terminated([&](WSLCSDK::SessionTerminationReason) {
            handlerEntered.SetEvent();
            releaseHandler.wait(60 * 1000);
            handlerReturned = true;
        });

        session.Start();
        session.Terminate();
        VERIFY_IS_TRUE(handlerEntered.wait(30 * 1000));

        // Positive: Close() from outside the handler must not return until the active handler has returned.
        auto closeResult = std::async(std::launch::async, [&]() {
            session.Close();
            return handlerReturned.load();
        });

        auto releaseHandlerOnExit = wil::scope_exit([&]() { releaseHandler.SetEvent(); });

        VERIFY_ARE_EQUAL(closeResult.wait_for(2s), std::future_status::timeout);

        releaseHandler.SetEvent();
        VERIFY_ARE_EQUAL(closeResult.wait_for(30s), std::future_status::ready);
        VERIFY_IS_TRUE(closeResult.get());
    }

    WSLC_TEST_METHOD(ProcessCrashedEvent)
    {
        // Start a long-running container so we can exec non-PID-1 processes into it.
        // The crashing process must NOT be the container's init process: Linux silently
        // drops kill()-sent signals with default disposition when targeting PID 1 in a
        // PID namespace, so no core dump would be generated if we crash the init process.
        auto initProcSettings = WSLCSDK::ProcessSettings();
        initProcSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"99"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(initProcSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);
        container.Start();

        // Positive: A crashing exec process must fire the ProcessCrashed event with correctly populated info.
        {
            std::promise<WSLCSDK::ProcessCrashInformation> promise;

            auto revoker = m_defaultSession.ProcessCrashed(winrt::auto_revoke, [&](WSLCSDK::ProcessCrashInformation info) {
                // Guard against multiple firings from concurrently running tests.
                try
                {
                    promise.set_value(info);
                }
                catch (...)
                {
                }
            });

            auto execSettings = WSLCSDK::ProcessSettings();
            execSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"kill -SEGV $$"}));

            const auto beforeCrash = winrt::clock::now();
            StartProcessAndWaitForExit(container.CreateProcess(execSettings), 30s);

            auto future = promise.get_future();
            VERIFY_ARE_EQUAL(future.wait_for(60s), std::future_status::ready);
            const auto afterCrash = winrt::clock::now();

            auto info = future.get();

            VERIFY_IS_FALSE(info.DumpPath().empty());
            VERIFY_IS_TRUE(std::filesystem::exists(info.DumpPath().c_str()));
            VERIFY_IS_TRUE(std::wstring_view(info.ProcessName()).find(L"sh") != std::wstring_view::npos);
            VERIFY_IS_GREATER_THAN(info.Pid(), 0u);
            VERIFY_ARE_EQUAL(info.Signal(), 11u); // SIGSEGV = 11

            // Crash timestamps are second-granularity; allow some slack around the measured window.
            VERIFY_IS_TRUE(info.Timestamp() >= beforeCrash - 1s);
            VERIFY_IS_TRUE(info.Timestamp() <= afterCrash + 1s);
        }

        // Negative: After revoking the subscription token, the handler must no longer fire.
        {
            std::atomic<int> callCount{0};
            {
                auto revoker =
                    m_defaultSession.ProcessCrashed(winrt::auto_revoke, [&](WSLCSDK::ProcessCrashInformation) { ++callCount; });
                // revoker goes out of scope here — handler is unsubscribed before any crash is triggered.
            }

            auto execSettings = WSLCSDK::ProcessSettings();
            execSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"kill -SEGV $$"}));

            StartProcessAndWaitForExit(container.CreateProcess(execSettings), 60s);

            // Allow the event system time to dispatch any pending callbacks.
            Sleep(1000);
            VERIFY_ARE_EQUAL(callCount.load(), 0);
        }
    }

    WSLC_TEST_METHOD(ProcessCrashInformationProperties)
    {
        // Verify that ProcessCrashInformation correctly maps all fields from WslcSessionCrashDumpInfo.
        constexpr PCWSTR c_dumpPath = L"C:\\test\\dump.dmp";
        constexpr PCSTR c_processName = "test-process";
        constexpr uint32_t c_pid = 42;
        constexpr uint32_t c_signal = 11;            // SIGSEGV
        constexpr uint64_t c_timestamp = 1700000000; // 2023-11-14 22:13:20 UTC

        WslcSessionCrashDumpInfo info{};
        info.dumpPath = c_dumpPath;
        info.processName = c_processName;
        info.pid = c_pid;
        info.signal = c_signal;
        info.timestamp = c_timestamp;

        auto impl = winrt::make_self<WSLCSDK::implementation::ProcessCrashInformation>(&info);

        VERIFY_ARE_EQUAL(impl->DumpPath(), winrt::hstring(c_dumpPath));
        VERIFY_ARE_EQUAL(impl->ProcessName(), winrt::to_hstring(c_processName));
        VERIFY_ARE_EQUAL(impl->Pid(), c_pid);
        VERIFY_ARE_EQUAL(impl->Signal(), c_signal);
        VERIFY_ARE_EQUAL(winrt::clock::to_time_t(impl->Timestamp()), static_cast<time_t>(c_timestamp));
    }

    // -----------------------------------------------------------------------
    // Image tests
    // -----------------------------------------------------------------------

    WSLC_TEST_METHOD(ImageList)
    {
        // Session has images pre-loaded - list must return at least one entry.
        const auto images = m_defaultSession.GetImages();
        VERIFY_IS_TRUE(images.Size() >= 1);

        // At least one image must be non-empty
        bool foundNonEmpty = false;
        for (auto const& img : images)
        {
            if (!img.Name().empty() && img.Size() != 0)
            {
                foundNonEmpty = true;
                break;
            }
        }
        VERIFY_IS_TRUE(foundNonEmpty);
    }

    WSLC_TEST_METHOD(LoadImage)
    {
        // Positive: load a saved image tar and verify the image can be run
        {
            // Remove the image if it already exists
            IGNORE_ERRORS(m_defaultSession.DeleteImage(L"hello-world:latest"));

            const auto imageTar = GetTestImagePath("hello-world:latest");

            // Positive: load from file path.
            VERIFY_NO_THROW(m_defaultSession.LoadImageAsync(imageTar.wstring()).get());

            // Verify the loaded image is usable
            VERIFY_IS_TRUE(HasImage(L"hello-world:latest"));
            auto output = RunContainerAndWaitForExit(L"hello-world:latest", {});
            VERIFY_ARE_EQUAL(output.ExitCode, 0);
            VERIFY_IS_TRUE(output.StandardOutput.find(L"Hello from Docker!") != std::string::npos);
        }

        // Negative: empty path must fail
        {
            VERIFY_THROWS_HR(m_defaultSession.LoadImageAsync(L"").get(), E_INVALIDARG);
        }

        // Negative: non-existent path must fail.
        {
            VERIFY_THROWS_HR(m_defaultSession.LoadImageAsync(L"C:\\bogus\\image.tar").get(), HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND));
        }
    }

    WSLC_TEST_METHOD(ImportImage)
    {
        const auto exportedImageTar = std::filesystem::path{g_testDataPath} / L"HelloWorldExported.tar";
        constexpr auto c_importedImageName = L"my-hello-world-winrt:test";

        IGNORE_ERRORS(m_defaultSession.DeleteImage(c_importedImageName));

        // Positive: import an exported image tar via path.
        {
            auto cleanup = DELETE_IMAGE_ON_SCOPE_EXIT(c_importedImageName);

            VERIFY_NO_THROW(m_defaultSession.ImportImageAsync(exportedImageTar.wstring(), c_importedImageName).get());

            VERIFY_IS_TRUE(HasImage(c_importedImageName));

            auto output = RunContainerAndWaitForExit(c_importedImageName, {.commandLine = {L"/hello"}});
            VERIFY_ARE_EQUAL(output.ExitCode, 0);
            VERIFY_IS_TRUE(output.StandardOutput.find(L"Hello from Docker!") != std::string::npos);
        }

        // Negative: empty path must fail.
        {
            VERIFY_THROWS_HR(m_defaultSession.ImportImageAsync(L"", c_importedImageName).get(), E_INVALIDARG);
        }

        // Negative: empty image name must fail.
        {
            VERIFY_THROWS_HR(m_defaultSession.ImportImageAsync(exportedImageTar.wstring(), L"").get(), E_INVALIDARG);
        }

        // Negative: non-tar file must fail.
        {
            std::filesystem::path pathToSelf = wil::QueryFullProcessImageNameW<std::wstring>(GetCurrentProcess());
            VERIFY_THROWS_HR(m_defaultSession.ImportImageAsync(pathToSelf.wstring(), L"import-self:test").get(), E_FAIL);
        }
    }

    WSLC_TEST_METHOD(ImageDelete)
    {
        VERIFY_IS_TRUE(HasImage(L"hello-world:latest"));

        // Positive: delete an existing image.
        {
            m_defaultSession.DeleteImage(L"hello-world:latest");
            VERIFY_IS_FALSE(HasImage(L"hello-world:latest"));

            // Reload for subsequent tests.
            const auto imageTar = GetTestImagePath("hello-world:latest");
            m_defaultSession.LoadImageAsync(imageTar.wstring()).get();
        }

        // Negative: non-existent image name must throw.
        {
            VERIFY_THROWS_HR(m_defaultSession.DeleteImage(L"nonexistent:no-such-tag"), WSLC_E_IMAGE_NOT_FOUND);
        }
    }

    // -----------------------------------------------------------------------
    // Network tests
    // -----------------------------------------------------------------------

    WSLC_TEST_METHOD(NetworkList)
    {
        constexpr auto c_networkName = "wslc-sdk-winrt-list-network";
        constexpr auto c_subnet = "10.231.46.0/24";
        constexpr auto c_subnetAddress = L"10.231.46.0";
        constexpr auto c_gateway = "10.231.46.1";
        const winrt::hstring networkName = winrt::to_hstring(c_networkName);

        auto comSession = wil::com_query<IWSLCSession>(
            reinterpret_cast<WslcSessionImpl*>(WSLCSDK::implementation::GetHandle(m_defaultSession))->GetSession());
        LOG_IF_FAILED(comSession->DeleteNetwork(c_networkName));

        WSLCNetworkOptions options{};
        options.Name = c_networkName;
        options.Driver = "bridge";
        options.Internal = TRUE;
        options.Subnet = c_subnet;
        options.Gateway = c_gateway;
        VERIFY_SUCCEEDED(comSession->CreateNetwork(&options, nullptr));
        auto cleanupNetwork = wil::scope_exit([&]() { LOG_IF_FAILED(comSession->DeleteNetwork(c_networkName)); });

        auto findNetwork = [](auto const& networks, winrt::hstring const& name) -> WSLCSDK::NetworkInfo {
            for (auto const& network : networks)
            {
                if (network.Name() == name)
                {
                    return network;
                }
            }

            return nullptr;
        };

        // Positive: the list includes the predefined bridge network and the created network with all fields.
        {
            const auto networks = m_defaultSession.GetNetworks();

            const auto bridge = findNetwork(networks, L"bridge");
            VERIFY_IS_NOT_NULL(bridge);
            VERIFY_ARE_EQUAL(bridge.Driver(), winrt::hstring{L"bridge"});

            const auto created = findNetwork(networks, networkName);
            VERIFY_IS_NOT_NULL(created);
            VERIFY_ARE_EQUAL(created.Id().size(), 64u);
            VERIFY_ARE_EQUAL(created.Driver(), winrt::hstring{L"bridge"});
            VERIFY_IS_GREATER_THAN(created.CreatedTimestamp().time_since_epoch().count(), 0ll);
            VERIFY_ARE_EQUAL(created.Flags(), WSLCSDK::NetworkFlags::EnableIPv4 | WSLCSDK::NetworkFlags::Internal);
            VERIFY_IS_NOT_NULL(created.IPv4Subnet());
            VERIFY_ARE_EQUAL(created.IPv4Subnet().CanonicalName(), winrt::hstring{c_subnetAddress});
            VERIFY_ARE_EQUAL(created.IPv4SubnetPrefixLength(), static_cast<uint8_t>(24));
            VERIFY_IS_NOT_NULL(created.IPv4Gateway());
            VERIFY_ARE_EQUAL(created.IPv4Gateway().CanonicalName(), winrt::to_hstring(c_gateway));
            VERIFY_IS_NULL(created.IPv6Subnet());
            VERIFY_ARE_EQUAL(created.IPv6SubnetPrefixLength(), static_cast<uint8_t>(0));
            VERIFY_IS_NULL(created.IPv6Gateway());
        }

        // Positive: a deleted network is no longer listed.
        {
            VERIFY_SUCCEEDED(comSession->DeleteNetwork(c_networkName));
            cleanupNetwork.release();

            VERIFY_IS_NULL(findNetwork(m_defaultSession.GetNetworks(), networkName));
        }
    }

    WSLC_TEST_METHOD(NetworkDelete)
    {
        constexpr auto c_networkName = "wslc-sdk-winrt-delete-network";
        const winrt::hstring networkName = winrt::to_hstring(c_networkName);

        auto comSession = wil::com_query<IWSLCSession>(
            reinterpret_cast<WslcSessionImpl*>(WSLCSDK::implementation::GetHandle(m_defaultSession))->GetSession());
        LOG_IF_FAILED(comSession->DeleteNetwork(c_networkName));

        WSLCNetworkOptions options{};
        options.Name = c_networkName;
        options.Driver = "bridge";
        VERIFY_SUCCEEDED(comSession->CreateNetwork(&options, nullptr));
        auto cleanupNetwork = wil::scope_exit([&]() { LOG_IF_FAILED(comSession->DeleteNetwork(c_networkName)); });

        // Positive: the deleted network is no longer listed.
        {
            m_defaultSession.DeleteNetwork(networkName);
            cleanupNetwork.release();

            for (auto const& network : m_defaultSession.GetNetworks())
            {
                VERIFY_ARE_NOT_EQUAL(network.Name(), networkName);
            }
        }

        // Negative: deleting a missing network fails.
        {
            VERIFY_THROWS_HR(m_defaultSession.DeleteNetwork(networkName), WSLC_E_NETWORK_NOT_FOUND);
        }

        // Negative: invalid arguments.
        {
            VERIFY_THROWS_HR(m_defaultSession.DeleteNetwork(L""), E_INVALIDARG);
        }
    }

    WSLC_TEST_METHOD(NetworkDeleteById)
    {
        constexpr auto c_networkName = "wslc-sdk-winrt-delete-network-by-id";
        const winrt::hstring networkName = winrt::to_hstring(c_networkName);

        auto comSession = wil::com_query<IWSLCSession>(
            reinterpret_cast<WslcSessionImpl*>(WSLCSDK::implementation::GetHandle(m_defaultSession))->GetSession());
        LOG_IF_FAILED(comSession->DeleteNetwork(c_networkName));

        auto findNetworkId = [&]() -> std::optional<winrt::hstring> {
            for (auto const& network : m_defaultSession.GetNetworks())
            {
                if (network.Name() == networkName)
                {
                    return network.Id();
                }
            }

            return std::nullopt;
        };

        auto createNetwork = [&]() {
            WSLCNetworkOptions options{};
            options.Name = c_networkName;
            options.Driver = "bridge";
            VERIFY_SUCCEEDED(comSession->CreateNetwork(&options, nullptr));
            const auto id = findNetworkId();
            VERIFY_IS_TRUE(id.has_value());
            return id.value();
        };

        auto cleanupNetwork = wil::scope_exit([&]() { LOG_IF_FAILED(comSession->DeleteNetwork(c_networkName)); });

        // Positive: a network can be deleted by its full ID.
        {
            m_defaultSession.DeleteNetwork(createNetwork());
            VERIFY_IS_FALSE(findNetworkId().has_value());
        }

        // Positive: a network can be deleted by a unique ID prefix.
        {
            const std::wstring id{createNetwork()};
            m_defaultSession.DeleteNetwork(winrt::hstring{id.substr(0, 12)});
            VERIFY_IS_FALSE(findNetworkId().has_value());
        }
    }

    WSLC_TEST_METHOD(NetworkCreate)
    {
        constexpr auto c_networkName = "wslc-sdk-winrt-create-network";
        constexpr auto c_subnet = L"10.231.48.0";
        constexpr auto c_gateway = L"10.231.48.1";
        const winrt::hstring networkName = winrt::to_hstring(c_networkName);

        auto comSession = wil::com_query<IWSLCSession>(
            reinterpret_cast<WslcSessionImpl*>(WSLCSDK::implementation::GetHandle(m_defaultSession))->GetSession());
        LOG_IF_FAILED(comSession->DeleteNetwork(c_networkName));

        // Positive: the created network is returned and listed with the requested settings.
        {
            WSLCSDK::NetworkSettings settings{networkName};
            settings.Flags(WSLCSDK::NetworkFlags::Internal);
            settings.Subnet(winrt::Windows::Networking::HostName{c_subnet});
            settings.SubnetPrefixLength(24);
            settings.Gateway(winrt::Windows::Networking::HostName{c_gateway});

            const auto created = m_defaultSession.CreateNetwork(settings);
            auto cleanupNetwork = wil::scope_exit([&]() { LOG_IF_FAILED(comSession->DeleteNetwork(c_networkName)); });

            VERIFY_ARE_EQUAL(created.Name(), networkName);
            VERIFY_ARE_EQUAL(created.Id().size(), 64u);
            VERIFY_ARE_EQUAL(created.Driver(), winrt::hstring{L"bridge"});
            VERIFY_ARE_EQUAL(created.Flags(), WSLCSDK::NetworkFlags::EnableIPv4 | WSLCSDK::NetworkFlags::Internal);
            VERIFY_IS_NOT_NULL(created.IPv4Subnet());
            VERIFY_ARE_EQUAL(created.IPv4Subnet().CanonicalName(), winrt::hstring{c_subnet});
            VERIFY_ARE_EQUAL(created.IPv4SubnetPrefixLength(), static_cast<uint8_t>(24));
            VERIFY_IS_NOT_NULL(created.IPv4Gateway());
            VERIFY_ARE_EQUAL(created.IPv4Gateway().CanonicalName(), winrt::hstring{c_gateway});

            bool listed = false;
            for (auto const& network : m_defaultSession.GetNetworks())
            {
                listed |= network.Id() == created.Id();
            }

            VERIFY_IS_TRUE(listed);

            // Negative: settings cannot change after they have been applied.
            VERIFY_THROWS_HR(settings.Flags(WSLCSDK::NetworkFlags::None), E_ILLEGAL_STATE_CHANGE);

            // Negative: creating a duplicate network fails.
            VERIFY_THROWS_HR(m_defaultSession.CreateNetwork(WSLCSDK::NetworkSettings{networkName}), HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS));
        }

        // Positive: a dual-stack network.
        {
            WSLCSDK::NetworkSettings settings{networkName};
            settings.Flags(WSLCSDK::NetworkFlags::EnableIPv4 | WSLCSDK::NetworkFlags::EnableIPv6);
            settings.Subnet(winrt::Windows::Networking::HostName{L"fd00:231:48::"});
            settings.SubnetPrefixLength(64);

            const auto created = m_defaultSession.CreateNetwork(settings);
            auto cleanupNetwork = wil::scope_exit([&]() { LOG_IF_FAILED(comSession->DeleteNetwork(c_networkName)); });

            VERIFY_ARE_EQUAL(created.Flags(), WSLCSDK::NetworkFlags::EnableIPv4 | WSLCSDK::NetworkFlags::EnableIPv6);
            VERIFY_IS_NOT_NULL(created.IPv6Subnet());
            VERIFY_ARE_EQUAL(created.IPv6SubnetPrefixLength(), static_cast<uint8_t>(64));
        }

        // Negative: IPv4 cannot be disabled.
        {
            WSLCSDK::NetworkSettings ipv6Only{networkName};
            ipv6Only.Flags(WSLCSDK::NetworkFlags::EnableIPv6);
            VERIFY_THROWS_HR(m_defaultSession.CreateNetwork(ipv6Only), E_NOTIMPL);
        }

        // Negative: invalid arguments.
        {
            VERIFY_THROWS_HR(m_defaultSession.CreateNetwork(nullptr), E_POINTER);
            VERIFY_THROWS_HR(WSLCSDK::NetworkSettings{L""}, E_INVALIDARG);

            WSLCSDK::NetworkSettings settings{networkName};
            VERIFY_THROWS_HR(settings.Subnet(winrt::Windows::Networking::HostName{L"example.com"}), E_INVALIDARG);

            settings.Subnet(winrt::Windows::Networking::HostName{c_subnet});
            VERIFY_THROWS_HR(m_defaultSession.CreateNetwork(settings), E_INVALIDARG);

            WSLCSDK::NetworkSettings disabledFamily{networkName};
            disabledFamily.Subnet(winrt::Windows::Networking::HostName{L"fd00:231:48::"});
            disabledFamily.SubnetPrefixLength(64);
            VERIFY_THROWS_HR(m_defaultSession.CreateNetwork(disabledFamily), E_INVALIDARG);

            WSLCSDK::NetworkSettings mismatched{networkName};
            mismatched.Subnet(winrt::Windows::Networking::HostName{c_subnet});
            mismatched.SubnetPrefixLength(24);
            mismatched.Gateway(winrt::Windows::Networking::HostName{L"fd00::1"});
            VERIFY_THROWS_HR(m_defaultSession.CreateNetwork(mismatched), E_INVALIDARG);
        }
    }

    WSLC_TEST_METHOD(ContainerNetworks)
    {
        constexpr auto c_primaryNetwork = "wslc-sdk-winrt-container-primary";
        constexpr auto c_additionalNetwork = "wslc-sdk-winrt-container-additional";
        constexpr auto c_ipv6Network = "wslc-sdk-winrt-container-ipv6";
        constexpr auto c_primaryIp = L"10.231.51.10";
        constexpr auto c_additionalIp = L"10.231.52.10";
        constexpr auto c_ipv6Ip = L"fd00:231:53::10";
        const winrt::hstring primaryNetwork = winrt::to_hstring(c_primaryNetwork);
        const winrt::hstring additionalNetwork = winrt::to_hstring(c_additionalNetwork);
        const winrt::hstring ipv6Network = winrt::to_hstring(c_ipv6Network);

        auto comSession = wil::com_query<IWSLCSession>(
            reinterpret_cast<WslcSessionImpl*>(WSLCSDK::implementation::GetHandle(m_defaultSession))->GetSession());
        LOG_IF_FAILED(comSession->DeleteNetwork(c_primaryNetwork));
        LOG_IF_FAILED(comSession->DeleteNetwork(c_additionalNetwork));
        LOG_IF_FAILED(comSession->DeleteNetwork(c_ipv6Network));

        auto createNetwork = [&](winrt::hstring const& name, const wchar_t* subnet) {
            WSLCSDK::NetworkSettings settings{name};
            settings.Subnet(winrt::Windows::Networking::HostName{subnet});
            settings.SubnetPrefixLength(24);
            m_defaultSession.CreateNetwork(settings);
        };

        createNetwork(primaryNetwork, L"10.231.51.0");
        auto cleanupPrimary = wil::scope_exit([&]() { LOG_IF_FAILED(comSession->DeleteNetwork(c_primaryNetwork)); });
        createNetwork(additionalNetwork, L"10.231.52.0");
        auto cleanupAdditional = wil::scope_exit([&]() { LOG_IF_FAILED(comSession->DeleteNetwork(c_additionalNetwork)); });

        {
            WSLCSDK::NetworkSettings settings{ipv6Network};
            settings.Flags(WSLCSDK::NetworkFlags::EnableIPv4 | WSLCSDK::NetworkFlags::EnableIPv6);
            settings.Subnet(winrt::Windows::Networking::HostName{L"fd00:231:53::"});
            settings.SubnetPrefixLength(64);
            m_defaultSession.CreateNetwork(settings);
        }
        auto cleanupIpv6 = wil::scope_exit([&]() { LOG_IF_FAILED(comSession->DeleteNetwork(c_ipv6Network)); });

        auto makeSettings = []() {
            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"99"}));
            WSLCSDK::ContainerSettings containerSettings{L"debian:latest"};
            containerSettings.InitProcess(procSettings);
            return containerSettings;
        };

        auto inspect = [](WSLCSDK::Container const& container) {
            return wsl::shared::FromJson<wsl::windows::common::wslc_schema::InspectContainer>(
                winrt::to_string(container.Inspect()).c_str());
        };

        auto hasAlias = [](const wsl::windows::common::wslc_schema::InspectEndpointSettings& endpoint, std::string_view alias) {
            return std::ranges::find(endpoint.Aliases, alias) != endpoint.Aliases.end();
        };

        // Positive: the container joins every network with its aliases, and the first network is primary.
        {
            WSLCSDK::ContainerNetwork primary{primaryNetwork};
            primary.Aliases().Append(L"db");
            primary.Aliases().Append(L"primary");
            WSLCSDK::ContainerNetwork additional{additionalNetwork};
            additional.Aliases(winrt::single_threaded_vector<winrt::hstring>({L"cache"}));

            auto containerSettings = makeSettings();
            containerSettings.Networks().Append(primary);
            containerSettings.Networks().Append(additional);

            auto container = m_defaultSession.CreateContainer(containerSettings);
            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);
            container.Start();

            const auto inspectObject = inspect(container);
            VERIFY_ARE_EQUAL(std::string(c_primaryNetwork), inspectObject.HostConfig.NetworkMode);
            VERIFY_ARE_EQUAL(inspectObject.NetworkSettings.Networks.size(), size_t{2});
            VERIFY_IS_TRUE(inspectObject.NetworkSettings.Networks.contains(c_primaryNetwork));
            VERIFY_IS_TRUE(inspectObject.NetworkSettings.Networks.contains(c_additionalNetwork));

            const auto& primaryEndpoint = inspectObject.NetworkSettings.Networks.at(c_primaryNetwork);
            const auto& additionalEndpoint = inspectObject.NetworkSettings.Networks.at(c_additionalNetwork);
            VERIFY_IS_TRUE(hasAlias(primaryEndpoint, "db"));
            VERIFY_IS_TRUE(hasAlias(primaryEndpoint, "primary"));
            VERIFY_IS_TRUE(hasAlias(additionalEndpoint, "cache"));

            // Negative: networks cannot change after they have been applied.
            VERIFY_THROWS_HR(primary.Aliases(winrt::single_threaded_vector<winrt::hstring>()), E_ILLEGAL_STATE_CHANGE);
            VERIFY_THROWS_HR(containerSettings.Networks(winrt::single_threaded_vector<WSLCSDK::ContainerNetwork>()), E_ILLEGAL_STATE_CHANGE);
        }

        // Positive: each network gets its own static IP.
        {
            WSLCSDK::ContainerNetwork primary{primaryNetwork};
            primary.IPv4Address(winrt::Windows::Networking::HostName{c_primaryIp});
            WSLCSDK::ContainerNetwork additional{additionalNetwork};
            additional.IPv4Address(winrt::Windows::Networking::HostName{c_additionalIp});
            WSLCSDK::ContainerNetwork ipv6{ipv6Network};
            ipv6.IPv6Address(winrt::Windows::Networking::HostName{c_ipv6Ip});

            auto containerSettings = makeSettings();
            containerSettings.Networks().Append(primary);
            containerSettings.Networks().Append(additional);
            containerSettings.Networks().Append(ipv6);

            auto container = m_defaultSession.CreateContainer(containerSettings);
            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);
            container.Start();

            const auto inspectObject = inspect(container);
            VERIFY_IS_TRUE(inspectObject.NetworkSettings.Networks.contains(c_primaryNetwork));
            VERIFY_IS_TRUE(inspectObject.NetworkSettings.Networks.contains(c_additionalNetwork));

            const auto& primaryEndpoint = inspectObject.NetworkSettings.Networks.at(c_primaryNetwork);
            VERIFY_IS_TRUE(primaryEndpoint.IPAMConfig.has_value());
            VERIFY_ARE_EQUAL(winrt::to_string(c_primaryIp), primaryEndpoint.IPAMConfig->IPv4Address);
            VERIFY_ARE_EQUAL(winrt::to_string(c_primaryIp), primaryEndpoint.IPAddress);

            const auto& additionalEndpoint = inspectObject.NetworkSettings.Networks.at(c_additionalNetwork);
            VERIFY_IS_TRUE(additionalEndpoint.IPAMConfig.has_value());
            VERIFY_ARE_EQUAL(winrt::to_string(c_additionalIp), additionalEndpoint.IPAMConfig->IPv4Address);
            VERIFY_ARE_EQUAL(winrt::to_string(c_additionalIp), additionalEndpoint.IPAddress);

            VERIFY_IS_TRUE(inspectObject.NetworkSettings.Networks.contains(c_ipv6Network));
            const auto& ipv6Endpoint = inspectObject.NetworkSettings.Networks.at(c_ipv6Network);
            VERIFY_IS_TRUE(ipv6Endpoint.IPAMConfig.has_value());
            VERIFY_ARE_EQUAL(winrt::to_string(c_ipv6Ip), ipv6Endpoint.IPAMConfig->IPv6Address);

            // Negative: the IPs cannot change after the network has been applied.
            VERIFY_THROWS_HR(primary.IPv4Address(nullptr), E_ILLEGAL_STATE_CHANGE);
            VERIFY_THROWS_HR(ipv6.IPv6Address(nullptr), E_ILLEGAL_STATE_CHANGE);
        }

        // Negative: invalid combinations are rejected at create time.
        {
            auto withMode = makeSettings();
            withMode.Networks().Append(WSLCSDK::ContainerNetwork{primaryNetwork});
            withMode.NetworkingMode(WSLCSDK::ContainerNetworkingMode::Bridged);
            VERIFY_THROWS_HR(m_defaultSession.CreateContainer(withMode), E_INVALIDARG);

            WSLCSDK::ContainerNetwork bridgeWithIp{L"bridge"};
            bridgeWithIp.IPv4Address(winrt::Windows::Networking::HostName{c_primaryIp});
            auto ipOnBridge = makeSettings();
            ipOnBridge.Networks().Append(bridgeWithIp);
            VERIFY_THROWS_HR(m_defaultSession.CreateContainer(ipOnBridge), E_INVALIDARG);

            WSLCSDK::ContainerNetwork bridgeWithIpv6{L"bridge"};
            bridgeWithIpv6.IPv6Address(winrt::Windows::Networking::HostName{c_ipv6Ip});
            auto ipv6OnBridge = makeSettings();
            ipv6OnBridge.Networks().Append(bridgeWithIpv6);
            VERIFY_THROWS_HR(m_defaultSession.CreateContainer(ipv6OnBridge), E_INVALIDARG);

            WSLCSDK::ContainerNetwork bridgeWithAlias{L"bridge"};
            bridgeWithAlias.Aliases().Append(L"web");
            auto aliasOnBridge = makeSettings();
            aliasOnBridge.Networks().Append(bridgeWithAlias);
            VERIFY_THROWS_HR(m_defaultSession.CreateContainer(aliasOnBridge), E_INVALIDARG);

            // A failed conversion must not be cached and reused by a later call.
            auto nullNetwork = makeSettings();
            nullNetwork.Networks().Append(nullptr);
            VERIFY_THROWS_HR(m_defaultSession.CreateContainer(nullNetwork), E_POINTER);
            VERIFY_THROWS_HR(m_defaultSession.CreateContainer(nullNetwork), E_POINTER);
        }

        // Positive: settings can be reused after the caller releases the applied networks.
        {
            auto containerSettings = makeSettings();
            {
                WSLCSDK::ContainerNetwork primary{primaryNetwork};
                primary.Aliases().Append(L"reused");
                containerSettings.Networks().Append(primary);
            }

            auto first = m_defaultSession.CreateContainer(containerSettings);
            auto cleanupFirst = DELETE_CONTAINER_ON_SCOPE_EXIT(first);

            containerSettings.Networks().Clear();

            auto second = m_defaultSession.CreateContainer(containerSettings);
            auto cleanupSecond = DELETE_CONTAINER_ON_SCOPE_EXIT(second);
            second.Start();

            const auto inspectObject = inspect(second);
            VERIFY_IS_TRUE(inspectObject.NetworkSettings.Networks.contains(c_primaryNetwork));
            VERIFY_IS_TRUE(hasAlias(inspectObject.NetworkSettings.Networks.at(c_primaryNetwork), "reused"));
        }

        // Negative: invalid property values.
        {
            VERIFY_THROWS_HR(WSLCSDK::ContainerNetwork{L""}, E_INVALIDARG);

            WSLCSDK::ContainerNetwork network{primaryNetwork};
            VERIFY_THROWS_HR(network.Name(L""), E_INVALIDARG);
            VERIFY_THROWS_HR(network.Aliases(nullptr), E_POINTER);

            VERIFY_THROWS_HR(network.IPv4Address(winrt::Windows::Networking::HostName{L"example.com"}), E_INVALIDARG);
            VERIFY_THROWS_HR(network.IPv4Address(winrt::Windows::Networking::HostName{L"fd00::1"}), E_INVALIDARG);
            VERIFY_THROWS_HR(network.IPv6Address(winrt::Windows::Networking::HostName{L"example.com"}), E_INVALIDARG);
            VERIFY_THROWS_HR(network.IPv6Address(winrt::Windows::Networking::HostName{L"10.0.0.1"}), E_INVALIDARG);

            WSLCSDK::ContainerSettings containerSettings{L"debian:latest"};
            VERIFY_THROWS_HR(containerSettings.Networks(nullptr), E_POINTER);
        }
    }

    WSLC_TEST_METHOD(ContainerNetworkConnectDisconnect)
    {
        constexpr auto c_primaryNetwork = "wslc-sdk-winrt-connect-primary";
        constexpr auto c_additionalNetwork = "wslc-sdk-winrt-connect-additional";
        constexpr auto c_additionalIp = L"10.231.55.10";
        const winrt::hstring primaryNetwork = winrt::to_hstring(c_primaryNetwork);
        const winrt::hstring additionalNetwork = winrt::to_hstring(c_additionalNetwork);

        auto comSession = wil::com_query<IWSLCSession>(
            reinterpret_cast<WslcSessionImpl*>(WSLCSDK::implementation::GetHandle(m_defaultSession))->GetSession());
        LOG_IF_FAILED(comSession->DeleteNetwork(c_primaryNetwork));
        LOG_IF_FAILED(comSession->DeleteNetwork(c_additionalNetwork));

        auto createNetwork = [&](winrt::hstring const& name, const wchar_t* subnet) {
            WSLCSDK::NetworkSettings settings{name};
            settings.Subnet(winrt::Windows::Networking::HostName{subnet});
            settings.SubnetPrefixLength(24);
            return m_defaultSession.CreateNetwork(settings);
        };

        createNetwork(primaryNetwork, L"10.231.54.0");
        auto cleanupPrimary = wil::scope_exit([&]() { LOG_IF_FAILED(comSession->DeleteNetwork(c_primaryNetwork)); });
        const auto additional = createNetwork(additionalNetwork, L"10.231.55.0");
        auto cleanupAdditional = wil::scope_exit([&]() { LOG_IF_FAILED(comSession->DeleteNetwork(c_additionalNetwork)); });

        auto makeSettings = [&](bool withNetwork) {
            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"99"}));
            WSLCSDK::ContainerSettings containerSettings{L"debian:latest"};
            containerSettings.InitProcess(procSettings);
            if (withNetwork)
            {
                containerSettings.Networks().Append(WSLCSDK::ContainerNetwork{primaryNetwork});
            }

            return containerSettings;
        };

        auto inspect = [](WSLCSDK::Container const& container) {
            return wsl::shared::FromJson<wsl::windows::common::wslc_schema::InspectContainer>(
                winrt::to_string(container.Inspect()).c_str());
        };

        // Positive: a running container connects by name with an alias and static IP, then disconnects by name.
        {
            auto container = m_defaultSession.CreateContainer(makeSettings(true));
            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);
            container.Start();

            WSLCSDK::ContainerNetwork network{additionalNetwork};
            network.Aliases().Append(L"cache");
            network.IPv4Address(winrt::Windows::Networking::HostName{c_additionalIp});
            container.ConnectNetwork(network);

            auto inspectObject = inspect(container);
            VERIFY_IS_TRUE(inspectObject.NetworkSettings.Networks.contains(c_additionalNetwork));
            const auto& endpoint = inspectObject.NetworkSettings.Networks.at(c_additionalNetwork);
            VERIFY_IS_TRUE(std::ranges::find(endpoint.Aliases, std::string_view{"cache"}) != endpoint.Aliases.end());
            VERIFY_ARE_EQUAL(winrt::to_string(c_additionalIp), endpoint.IPAddress);

            container.DisconnectNetwork(additionalNetwork);
            inspectObject = inspect(container);
            VERIFY_IS_FALSE(inspectObject.NetworkSettings.Networks.contains(c_additionalNetwork));
            VERIFY_IS_TRUE(inspectObject.NetworkSettings.Networks.contains(c_primaryNetwork));
        }

        // Positive: a created container connects by ID and disconnects by ID prefix.
        {
            auto container = m_defaultSession.CreateContainer(makeSettings(true));
            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

            const std::wstring id{additional.Id()};
            container.ConnectNetwork(WSLCSDK::ContainerNetwork{winrt::hstring{id}});
            container.Start();

            auto inspectObject = inspect(container);
            VERIFY_IS_TRUE(inspectObject.NetworkSettings.Networks.contains(c_additionalNetwork));

            container.DisconnectNetwork(winrt::hstring{id.substr(0, 12)});
            inspectObject = inspect(container);
            VERIFY_IS_FALSE(inspectObject.NetworkSettings.Networks.contains(c_additionalNetwork));
        }

        // Positive: a created container connects and disconnects, then starts without the removed network.
        {
            auto container = m_defaultSession.CreateContainer(makeSettings(true));
            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

            container.ConnectNetwork(WSLCSDK::ContainerNetwork{additionalNetwork});
            VERIFY_IS_TRUE(inspect(container).NetworkSettings.Networks.contains(c_additionalNetwork));

            container.DisconnectNetwork(additionalNetwork);
            VERIFY_IS_FALSE(inspect(container).NetworkSettings.Networks.contains(c_additionalNetwork));

            container.Start();
            const auto inspectObject = inspect(container);
            VERIFY_IS_FALSE(inspectObject.NetworkSettings.Networks.contains(c_additionalNetwork));
            VERIFY_IS_TRUE(inspectObject.NetworkSettings.Networks.contains(c_primaryNetwork));
        }

        // Negative: unknown networks, containers without networking, and invalid arguments.
        {
            auto container = m_defaultSession.CreateContainer(makeSettings(true));
            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

            VERIFY_THROWS_HR(container.ConnectNetwork(WSLCSDK::ContainerNetwork{L"wslc-sdk-winrt-missing"}), WSLC_E_NETWORK_NOT_FOUND);
            VERIFY_THROWS_HR(container.DisconnectNetwork(L"wslc-sdk-winrt-missing"), WSLC_E_NETWORK_NOT_FOUND);
            VERIFY_THROWS_HR(container.ConnectNetwork(nullptr), E_POINTER);
            VERIFY_THROWS_HR(container.DisconnectNetwork(L""), E_INVALIDARG);

            auto noNetwork = m_defaultSession.CreateContainer(makeSettings(false));
            auto cleanupNoNetwork = DELETE_CONTAINER_ON_SCOPE_EXIT(noNetwork);
            VERIFY_THROWS_HR(noNetwork.ConnectNetwork(WSLCSDK::ContainerNetwork{additionalNetwork}), E_INVALIDARG);
        }
    }

    // -----------------------------------------------------------------------
    // Container lifecycle tests
    // -----------------------------------------------------------------------

    WSLC_TEST_METHOD(CreateContainer)
    {
        // Positive: stdout is captured correctly.
        {
            auto output = RunContainerAndWaitForExit(L"debian:latest", {.commandLine = {L"/bin/echo", L"OK"}});
            VERIFY_ARE_EQUAL(output.ExitCode, 0);
            VERIFY_ARE_EQUAL(output.StandardOutput, L"OK\n");
            VERIFY_ARE_EQUAL(output.StandardError, L"");
        }

        // Positive: stdout and stderr are routed independently.
        {
            auto output = RunContainerAndWaitForExit(
                L"debian:latest", {.commandLine = {L"/bin/sh", L"-c", L"echo stdout && echo stderr >&2"}});
            VERIFY_ARE_EQUAL(output.ExitCode, 0);
            VERIFY_ARE_EQUAL(output.StandardOutput, L"stdout\n");
            VERIFY_ARE_EQUAL(output.StandardError, L"stderr\n");
        }

        // Negative: creating a container with a non-existent image fails at CreateContainer.
        {
            WSLCSDK::ContainerSettings containerSettings{L"invalid-image:notfound"};
            VERIFY_THROWS_HR(m_defaultSession.CreateContainer(containerSettings), WSLC_E_IMAGE_NOT_FOUND);
        }

        // Negative: an empty image name is rejected.
        {
            VERIFY_THROWS_HR(WSLCSDK::ContainerSettings{L""}, E_INVALIDARG);
        }

        // Verify that a null settings pointer is rejected.
        {
            VERIFY_THROWS_HR(m_defaultSession.CreateContainer(nullptr), E_POINTER);
        }
    }

    WSLC_TEST_METHOD(ContainerGetId)
    {
        auto container = m_defaultSession.CreateContainer(WSLCSDK::ContainerSettings(L"debian:latest"));
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        const auto id = container.Id();
        VERIFY_IS_FALSE(id.empty());
        // Container ID is a 64-character lowercase hex string.
        VERIFY_ARE_EQUAL(id.size(), 64u);
    }

    WSLC_TEST_METHOD(ContainerGetState)
    {
        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"99"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        // State after creation: Created.
        VERIFY_ARE_EQUAL(container.State(), WSLCSDK::ContainerState::Created);

        container.Start();

        // State while running: Running.
        VERIFY_ARE_EQUAL(container.State(), WSLCSDK::ContainerState::Running);

        container.Stop(WSLCSDK::Signal::SIGKILL, TimeSpan::zero());

        // State after stop: Exited.
        VERIFY_ARE_EQUAL(container.State(), WSLCSDK::ContainerState::Exited);
    }

    WSLC_TEST_METHOD(ContainerStopAndDelete)
    {
        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"999"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        VERIFY_NO_THROW(container.Start());

        VERIFY_ARE_EQUAL(container.State(), WSLCSDK::ContainerState::Running);

        VERIFY_NO_THROW(container.Stop(WSLCSDK::Signal::SIGKILL, TimeSpan::zero()));
        VERIFY_ARE_EQUAL(container.State(), WSLCSDK::ContainerState::Exited);

        VERIFY_NO_THROW(container.Delete(WSLCSDK::DeleteContainerOption::None));
        VERIFY_ARE_EQUAL(container.State(), WSLCSDK::ContainerState::Deleted);
    }

    WSLC_TEST_METHOD(ContainerRestartReplacesInitProcess)
    {
        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"99"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        auto initProcess = container.InitProcess();

        std::atomic<int> exitCount{0};
        wil::unique_event firstExit{wil::EventOptions::ManualReset};
        wil::unique_event secondExit{wil::EventOptions::ManualReset};
        auto revoker =
            initProcess.Exited(winrt::auto_revoke, [&](int32_t) { (++exitCount == 1 ? firstExit : secondExit).SetEvent(); });

        container.Start();
        container.Stop(WSLCSDK::Signal::SIGKILL, TimeSpan::zero());
        VERIFY_IS_TRUE(firstExit.wait(30 * 1000));
        VERIFY_ARE_NOT_EQUAL(initProcess.State(), WSLCSDK::ProcessState::Running);

        VERIFY_NO_THROW(container.Start());
        VERIFY_ARE_EQUAL(container.State(), WSLCSDK::ContainerState::Running);
        VERIFY_ARE_EQUAL(initProcess.State(), WSLCSDK::ProcessState::Running);

        // The Exited event must be raised for the new run.
        initProcess.Signal(WSLCSDK::Signal::SIGKILL);
        VERIFY_IS_TRUE(secondExit.wait(30 * 1000));
        VERIFY_ARE_EQUAL(exitCount.load(), 2);
    }

    WSLC_TEST_METHOD(OpenedContainerRestartReplacesInitProcess)
    {
        constexpr auto c_containerName = L"wslc-winrt-open-restart-test";

        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"99"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);
        containerSettings.Name(c_containerName);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        container.Start();
        container.Stop(WSLCSDK::Signal::SIGKILL, TimeSpan::zero());

        // Opening the exited container attaches the init process of the previous run.
        auto opened = m_defaultSession.OpenContainer(c_containerName, WSLCSDK::ProcessOutputMode::Discard);
        VERIFY_ARE_NOT_EQUAL(opened.InitProcess().State(), WSLCSDK::ProcessState::Running);

        VERIFY_NO_THROW(opened.Start());
        VERIFY_ARE_EQUAL(opened.InitProcess().State(), WSLCSDK::ProcessState::Running);

        opened.Stop(WSLCSDK::Signal::SIGKILL, TimeSpan::zero());
    }

    WSLC_TEST_METHOD(ContainerRestartInitProcessEvents)
    {
        std::string stdoutData;

        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"echo RUN"}));
        procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Event);

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        auto revoker = container.InitProcess().OutputReceived(winrt::auto_revoke, [&](winrt::array_view<uint8_t const> data) {
            stdoutData.append(reinterpret_cast<const char*>(data.data()), data.size());
        });

        StartContainerAndWaitForInitProcessExit(container);
        VERIFY_ARE_EQUAL(stdoutData, "RUN\n");

        // The restarted run must deliver its output and exit events too.
        StartContainerAndWaitForInitProcessExit(container);
        VERIFY_ARE_EQUAL(stdoutData, "RUN\nRUN\n");
    }

    WSLC_TEST_METHOD(ContainerRestartFromInitProcessExitedEvent)
    {
        std::string stdoutData;

        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"echo RUN"}));
        procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Event);

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        auto initProcess = container.InitProcess();
        auto outputRevoker = initProcess.OutputReceived(winrt::auto_revoke, [&](winrt::array_view<uint8_t const> data) {
            stdoutData.append(reinterpret_cast<const char*>(data.data()), data.size());
        });

        // The first exit restarts the container from the IO callback of the run that just exited.
        int exitCount = 0;
        HRESULT restartResult = E_UNEXPECTED;
        wil::unique_event restarted{wil::EventOptions::ManualReset};
        wil::unique_event secondExit{wil::EventOptions::ManualReset};
        auto exitRevoker = initProcess.Exited(winrt::auto_revoke, [&](int32_t) {
            if (exitCount++ > 0)
            {
                secondExit.SetEvent();
                return;
            }

            try
            {
                container.Start();
                restartResult = S_OK;
            }
            catch (...)
            {
                restartResult = wil::ResultFromCaughtException();
            }

            restarted.SetEvent();
        });

        container.Start();

        VERIFY_IS_TRUE(restarted.wait(2 * 60 * 1000));
        VERIFY_ARE_EQUAL(restartResult, S_OK);
        VERIFY_IS_TRUE(secondExit.wait(2 * 60 * 1000));
        VERIFY_ARE_EQUAL(exitCount, 2);
        VERIFY_ARE_EQUAL(stdoutData, "RUN\nRUN\n");
    }

    WSLC_TEST_METHOD(ContainerRestartFromInitProcessExitedEventDiscardMode)
    {
        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"1"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        // The first exit restarts the container from the worker raising Exited, which registers the exit wait of the new run.
        auto initProcess = container.InitProcess();
        std::atomic<int> exitCount{0};
        HRESULT restartResult = E_UNEXPECTED;
        wil::unique_event restarted{wil::EventOptions::ManualReset};
        wil::unique_event secondExit{wil::EventOptions::ManualReset};
        auto exitRevoker = initProcess.Exited(winrt::auto_revoke, [&](int32_t) {
            if (exitCount++ > 0)
            {
                secondExit.SetEvent();
                return;
            }

            try
            {
                container.Start();
                restartResult = S_OK;
            }
            catch (...)
            {
                restartResult = wil::ResultFromCaughtException();
            }

            restarted.SetEvent();
        });

        container.Start();

        VERIFY_IS_TRUE(restarted.wait(2 * 60 * 1000));
        VERIFY_ARE_EQUAL(restartResult, S_OK);
        VERIFY_IS_TRUE(secondExit.wait(2 * 60 * 1000));
        VERIFY_ARE_EQUAL(exitCount.load(), 2);
    }

    WSLC_TEST_METHOD(ContainerRepeatedRestartFromInitProcessExitedEventDiscardMode)
    {
        constexpr int c_restartCount = 10;

        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/true"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        // An earlier handler can still be returning from Start() when the last one runs, so the handlers share ownership of
        // their state and teardown waits for them.
        struct RestartState
        {
            wil::srwlock Lock;
            _Guarded_by_(Lock) bool Stopping = false;
            WSLCSDK::Container Container{nullptr};
            std::atomic<int> ExitCount{0};
            std::atomic<bool> NestedExit{false};
            std::atomic<HRESULT> RestartResult{S_OK};
            wil::unique_event LastExit{wil::EventOptions::ManualReset};
        };

        auto state = std::make_shared<RestartState>();
        state->Container = container;

        // Each exit restarts the immediately exiting command. The next Exited must not be raised on the same thread before
        // Start() returns, since repeated restarts would then overflow the stack.
        auto initProcess = container.InitProcess();
        auto exitRevoker = initProcess.Exited(winrt::auto_revoke, [state](int32_t) {
            static thread_local int t_handlerDepth = 0;
            if (++t_handlerDepth > 1)
            {
                state->NestedExit = true;
            }

            auto leave = wil::scope_exit([&]() { --t_handlerDepth; });

            auto lock = state->Lock.lock_shared();
            if (state->Stopping)
            {
                return;
            }

            if (++state->ExitCount > c_restartCount)
            {
                state->LastExit.SetEvent();
                return;
            }

            try
            {
                state->Container.Start();
            }
            catch (...)
            {
                state->RestartResult = wil::ResultFromCaughtException();
                state->LastExit.SetEvent();
            }
        });

        // Runs before the container is deleted, including when a verification fails.
        auto waitForHandlers = wil::scope_exit([&]() {
            exitRevoker.revoke();
            auto lock = state->Lock.lock_exclusive();
            state->Stopping = true;
            state->Container = nullptr;
        });

        container.Start();

        VERIFY_IS_TRUE(state->LastExit.wait(5 * 60 * 1000));
        VERIFY_ARE_EQUAL(state->RestartResult.load(), S_OK);
        VERIFY_ARE_EQUAL(state->ExitCount.load(), c_restartCount + 1);
        VERIFY_ARE_EQUAL(state->NestedExit.load(), false);
    }

    WSLC_TEST_METHOD(CloseWaitsForInitProcessCallbacksOfPreviousRun)
    {
        for (const bool closeContainer : {false, true})
        {
            const std::wstring_view commandLine[] = {L"/bin/sh", L"-c", L"echo RUN"};
            auto settings = WSLCSDK::ContainerSettings(L"debian:latest");
            settings.InitProcess(MakeProcessSettings(commandLine));

            // The opened container can be closed while the created one still deletes the container.
            auto container = m_defaultSession.CreateContainer(settings);
            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);
            auto opened = m_defaultSession.OpenContainer(container.Id(), WSLCSDK::ProcessOutputMode::Event);

            // The first exit restarts the container, deferring the release of the handle whose callback is still running.
            auto initProcess = opened.InitProcess();
            std::atomic<int> exitCount{0};
            std::atomic<bool> handlerReturned{false};
            HRESULT restartResult = E_UNEXPECTED;
            wil::unique_event restarted{wil::EventOptions::ManualReset};
            wil::unique_event allowReturn{wil::EventOptions::ManualReset};
            auto exitRevoker = initProcess.Exited(winrt::auto_revoke, [&](int32_t) {
                if (exitCount++ > 0)
                {
                    return;
                }

                try
                {
                    opened.Start();
                    restartResult = S_OK;
                }
                catch (...)
                {
                    restartResult = wil::ResultFromCaughtException();
                }

                restarted.SetEvent();
                allowReturn.wait(2 * 60 * 1000);
                handlerReturned = true;
            });

            // Declared before the scope exit so that a failure unblocks the handler before waiting for Close() to return.
            std::future<bool> closed;
            auto unblockHandler = wil::scope_exit([&]() { allowReturn.SetEvent(); });

            opened.Start();
            VERIFY_IS_TRUE(restarted.wait(2 * 60 * 1000));
            VERIFY_ARE_EQUAL(restartResult, S_OK);

            // Close() must not return while the callback of the previous run is still running.
            closed = std::async(std::launch::async, [&]() {
                if (closeContainer)
                {
                    opened.Close();
                }
                else
                {
                    initProcess.Close();
                }

                return handlerReturned.load();
            });

            VERIFY_ARE_EQUAL(closed.wait_for(1s), std::future_status::timeout);
            allowReturn.SetEvent();
            VERIFY_ARE_EQUAL(closed.wait_for(2min), std::future_status::ready);
            VERIFY_IS_TRUE(closed.get());
        }
    }

    // A regression here deadlocks, so bound it with TAEF's TestTimeout (not enforced with /inproc).
    TAEF_BEGIN_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE(ProcessExitedHandlerCloseFromStaCallIsRejected)
    TEST_METHOD_PROPERTY(L"Ignore[not(@Version=2)]", L"true")
    TEST_METHOD_PROPERTY(L"TestTimeout", L"0:5")
    TAEF_END_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE()
    TEST_METHOD(ProcessExitedHandlerCloseFromStaCallIsRejected)
    {
        StaThread sta;

        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"echo RUN"}));
        procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Event);

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);
        auto initProcess = container.InitProcess();

        HRESULT staCloseResult = S_OK;
        HRESULT staContainerCloseResult = S_OK;
        std::function<void()> closeOnSta = [&]() {
            try
            {
                initProcess.Close();
            }
            catch (winrt::hresult_error const& e)
            {
                staCloseResult = e.code();
            }

            try
            {
                container.Close();
            }
            catch (winrt::hresult_error const& e)
            {
                staContainerCloseResult = e.code();
            }
        };

        // Negative: Close() must be rejected on a thread serving a synchronous COM call made by the IO callback, which would
        // otherwise wait for that callback to return.
        std::promise<HRESULT> handlerResult;
        auto exitRevoker = initProcess.Exited(winrt::auto_revoke, [&](int32_t) { handlerResult.set_value(sta.Call(closeOnSta)); });

        container.Start();
        const auto processHandle = WSLCSDK::implementation::GetHandle(initProcess);

        auto result = handlerResult.get_future();
        VERIFY_ARE_EQUAL(result.wait_for(2min), std::future_status::ready);
        VERIFY_SUCCEEDED(result.get());
        VERIFY_ARE_EQUAL(staCloseResult, HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE_STATE));
        VERIFY_ARE_EQUAL(staContainerCloseResult, HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE_STATE));

        // Positive: The rejected Close() must not release anything, and Close() succeeds once the handler has returned.
        VERIFY_IS_TRUE(WSLCSDK::implementation::GetHandle(initProcess) == processHandle);
        VERIFY_NO_THROW(std::ignore = container.Id());
        exitRevoker.revoke();
        initProcess.Close();
        VERIFY_THROWS_HR(std::ignore = initProcess.Pid(), E_ILLEGAL_METHOD_CALL);
    }

    WSLC_TEST_METHOD(ProcessIOHandles)
    {
        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(
            winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"echo STDOUT_TOKEN; echo STDERR_TOKEN >&2"}));
        procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Stream);

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        auto initProcess = container.InitProcess();

        std::promise<void> promise;
        auto autoRevoker = initProcess.Exited(winrt::auto_revoke, [&](int32_t) { promise.set_value(); });

        container.Start();

        auto stdoutStream = initProcess.GetOutputStream(WSLCSDK::ProcessOutputHandle::StandardOutput);
        auto stderrStream = initProcess.GetOutputStream(WSLCSDK::ProcessOutputHandle::StandardError);

        // Verify that each handle can only be acquired once.
        {
            VERIFY_THROWS_HR(initProcess.GetOutputStream(WSLCSDK::ProcessOutputHandle::StandardOutput), HRESULT_FROM_WIN32(ERROR_INVALID_STATE));
            VERIFY_THROWS_HR(initProcess.GetOutputStream(WSLCSDK::ProcessOutputHandle::StandardError), HRESULT_FROM_WIN32(ERROR_INVALID_STATE));
        }

        VERIFY_ARE_EQUAL(promise.get_future().wait_for(1min), std::future_status::ready);

        VERIFY_ARE_EQUAL(ReadStream(stdoutStream), L"STDOUT_TOKEN\n");
        VERIFY_ARE_EQUAL(ReadStream(stderrStream), L"STDERR_TOKEN\n");
    }

    WSLC_TEST_METHOD(ContainerNetworkingMode)
    {
        // BRIDGED: eth0 interface must be present.
        {
            auto output = RunContainerAndWaitForExit(
                L"debian:latest",
                {.commandLine = {L"/bin/sh", L"-c", L"[ -d /sys/class/net/eth0 ] && echo 'HAS_ETH0' || echo 'NO_ETH0'"},
                 .networkingMode = WSLCSDK::ContainerNetworkingMode::Bridged});

            VERIFY_ARE_EQUAL(output.StandardOutput, L"HAS_ETH0\n");
        }

        // NONE: eth0 interface must not be present.
        {
            auto output = RunContainerAndWaitForExit(
                L"debian:latest",
                {.commandLine = {L"/bin/sh", L"-c", L"[ -d /sys/class/net/eth0 ] && echo 'HAS_ETH0' || echo 'NO_ETH0'"},
                 .networkingMode = WSLCSDK::ContainerNetworkingMode::None});

            VERIFY_ARE_EQUAL(output.StandardOutput, L"NO_ETH0\n");
        }

        // Invalid networking mode must fail.
        {
            WSLCSDK::ContainerSettings containerSettings{L"debian:latest"};
            VERIFY_THROWS_HR(containerSettings.NetworkingMode(static_cast<WSLCSDK::ContainerNetworkingMode>(99)), E_INVALIDARG);
        }
    }

    WSLC_TEST_METHOD(ContainerPortMapping)
    {
        // Negative: port mappings with None networking mode must fail at Start.
        {
            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.NetworkingMode(WSLCSDK::ContainerNetworkingMode::None);
            containerSettings.PortMappings(winrt::single_threaded_vector<WSLCSDK::ContainerPortMapping>(
                {WSLCSDK::ContainerPortMapping(12342, 8000, WSLCSDK::PortProtocol::TCP)}));

            VERIFY_THROWS_SPECIFIC(m_defaultSession.CreateContainer(containerSettings), winrt::hresult_error, [](winrt::hresult_error const& e) {
                return e.code() == E_INVALIDARG && e.message() == wsl::shared::Localization::MessageWslcNetworkingDisabledNoPorts();
            });
        }

        // Functional: BRIDGED networking with port mapping; HTTP server must be reachable.
        {
            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"python3", L"-m", L"http.server", L"8000"}));
            procSettings.EnvironmentVariables(
                winrt::single_threaded_map(std::map<winrt::hstring, winrt::hstring>{{L"PYTHONUNBUFFERED", L"1"}}));
            procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Stream);

            auto containerSettings = WSLCSDK::ContainerSettings(L"python:3.12-alpine");
            containerSettings.InitProcess(procSettings);
            containerSettings.NetworkingMode(WSLCSDK::ContainerNetworkingMode::Bridged);
            containerSettings.PortMappings(winrt::single_threaded_vector<WSLCSDK::ContainerPortMapping>(
                {WSLCSDK::ContainerPortMapping(12341, 8000, WSLCSDK::PortProtocol::TCP)}));

            auto container = m_defaultSession.CreateContainer(containerSettings);
            container.Start();

            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

            // Wait for the in-container HTTP server to start listening before issuing a request.
            WaitForProcessOutput(container.InitProcess(), "Serving HTTP on");

            ExpectHttpResponse(L"http://127.0.0.1:12341", 200, true);
        }

        // Functional: port mapping with explicit IPv4 WindowsAddress.
        {
            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"python3", L"-m", L"http.server", L"8000"}));
            procSettings.EnvironmentVariables(
                winrt::single_threaded_map(std::map<winrt::hstring, winrt::hstring>{{L"PYTHONUNBUFFERED", L"1"}}));
            procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Stream);

            auto portMapping = WSLCSDK::ContainerPortMapping(12343, 8000, WSLCSDK::PortProtocol::TCP);
            portMapping.WindowsAddress(winrt::Windows::Networking::HostName(L"127.0.0.1"));

            auto containerSettings = WSLCSDK::ContainerSettings(L"python:3.12-alpine");
            containerSettings.InitProcess(procSettings);
            containerSettings.NetworkingMode(WSLCSDK::ContainerNetworkingMode::Bridged);
            containerSettings.PortMappings(winrt::single_threaded_vector<WSLCSDK::ContainerPortMapping>({portMapping}));

            auto container = m_defaultSession.CreateContainer(containerSettings);
            container.Start();

            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

            // Wait for the in-container HTTP server to start listening before issuing a request.
            WaitForProcessOutput(container.InitProcess(), "Serving HTTP on");

            ExpectHttpResponse(L"http://127.0.0.1:12343", 200, true);
        }

        // Functional: port mapping with explicit IPv6 WindowsAddress.
        {
            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(
                winrt::single_threaded_vector<winrt::hstring>({L"python3", L"-m", L"http.server", L"--bind", L"::", L"8000"}));
            procSettings.EnvironmentVariables(
                winrt::single_threaded_map(std::map<winrt::hstring, winrt::hstring>{{L"PYTHONUNBUFFERED", L"1"}}));
            procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Stream);

            auto portMapping = WSLCSDK::ContainerPortMapping(12344, 8000, WSLCSDK::PortProtocol::TCP);
            portMapping.WindowsAddress(winrt::Windows::Networking::HostName(L"::1"));

            auto containerSettings = WSLCSDK::ContainerSettings(L"python:3.12-alpine");
            containerSettings.InitProcess(procSettings);
            containerSettings.NetworkingMode(WSLCSDK::ContainerNetworkingMode::Bridged);
            containerSettings.PortMappings(winrt::single_threaded_vector<WSLCSDK::ContainerPortMapping>({portMapping}));

            auto container = m_defaultSession.CreateContainer(containerSettings);
            container.Start();

            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

            // Wait for the in-container HTTP server to start listening before issuing a request.
            WaitForProcessOutput(container.InitProcess(), "Serving HTTP on");

            ExpectHttpResponse(L"http://[::1]:12344", 200, true);
        }
    }

    WSLC_TEST_METHOD(ContainerVolumeUnit)
    {
        const auto currentDirectory = std::filesystem::current_path().wstring();

        // Negative: non-absolute Windows path must fail at CreateContainer.
        VERIFY_THROWS_HR(
            {
                auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
                containerSettings.Volumes(winrt::single_threaded_vector<WSLCSDK::ContainerVolume>(
                    {WSLCSDK::ContainerVolume(L"relative", L"/mnt/path", false)}));
                m_defaultSession.CreateContainer(containerSettings);
            },
            E_INVALIDARG);

        // Negative: non-absolute container path must fail at CreateContainer.
        VERIFY_THROWS_HR(
            {
                auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
                containerSettings.Volumes(winrt::single_threaded_vector<WSLCSDK::ContainerVolume>(
                    {WSLCSDK::ContainerVolume(currentDirectory, L"./mnt/path", false)}));
                m_defaultSession.CreateContainer(containerSettings);
            },
            E_INVALIDARG);

        // Positive: absolute paths must succeed.
        {
            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.Volumes(winrt::single_threaded_vector<WSLCSDK::ContainerVolume>(
                {WSLCSDK::ContainerVolume(currentDirectory, L"/mnt/path", false)}));
            auto container = m_defaultSession.CreateContainer(containerSettings);
            container.Delete(WSLCSDK::DeleteContainerOption::None);
        }
    }

    WSLC_TEST_METHOD(ContainerVolumeFunctional)
    {
        const auto hostRwDir = std::filesystem::current_path() / "wslc-winrt-test-vol-rw";
        const auto hostRoDir = std::filesystem::current_path() / "wslc-winrt-test-vol-ro";
        std::filesystem::create_directories(hostRwDir);
        std::filesystem::create_directories(hostRoDir);

        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
            std::error_code ec;
            std::filesystem::remove_all(hostRwDir, ec);
            std::filesystem::remove_all(hostRoDir, ec);
        });

        std::ofstream{hostRwDir / "hello.txt"} << "hello-rw";
        std::ofstream{hostRoDir / "hello.txt"} << "hello-ro";

        // Container script exits 0 if all checks pass:
        //   1. RW mount is readable (hello-rw).
        //   2. RO mount is readable (hello-ro).
        //   3. Writing to RW mount succeeds.
        //   4. Writing to RO mount fails (! touch).
        constexpr auto c_script =
            "test \"$(cat /mnt/rw/hello.txt)\" = hello-rw && "
            "test \"$(cat /mnt/ro/hello.txt)\" = hello-ro && "
            "echo container-write > /mnt/rw/written.txt && "
            "! touch /mnt/ro/probe 2>/dev/null";

        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", winrt::to_hstring(c_script)}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);
        containerSettings.Volumes(winrt::single_threaded_vector<WSLCSDK::ContainerVolume>({
            WSLCSDK::ContainerVolume(hostRwDir.wstring(), L"/mnt/rw", false),
            WSLCSDK::ContainerVolume(hostRoDir.wstring(), L"/mnt/ro", true),
        }));

        auto container = m_defaultSession.CreateContainer(containerSettings);
        StartContainerAndWaitForInitProcessExit(container);

        VERIFY_ARE_EQUAL(container.InitProcess().ExitCode(), 0);
        container.Delete(WSLCSDK::DeleteContainerOption::Force);

        // Verify the file written by the container is visible on the host.
        std::ifstream written(hostRwDir / "written.txt");
        VERIFY_IS_TRUE(written.is_open());
        std::string writtenContent((std::istreambuf_iterator<char>(written)), std::istreambuf_iterator<char>());
        VERIFY_ARE_EQUAL(writtenContent, "container-write\n");
    }

    WSLC_TEST_METHOD(ContainerInspect)
    {
        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.CapabilityAdditions(winrt::single_threaded_vector<winrt::hstring>({L"NET_ADMIN", L"SYS_TIME"}));
        containerSettings.CapabilityDrops(winrt::single_threaded_vector<winrt::hstring>({L"NET_RAW", L"CHOWN"}));

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        const auto inspectJson = container.Inspect();
        VERIFY_IS_FALSE(inspectJson.empty());

        const auto id = container.Id();
        VERIFY_IS_FALSE(id.empty());

        const auto inspect = wsl::shared::FromJson<wsl::windows::common::wslc_schema::InspectContainer>(inspectJson.c_str());
        VERIFY_ARE_EQUAL(winrt::to_string(id), inspect.Id);
        VERIFY_ARE_EQUAL(2u, inspect.HostConfig.CapAdd.size());
        VERIFY_IS_TRUE(
            std::ranges::any_of(inspect.HostConfig.CapAdd, [](const auto& capability) { return capability.ends_with("NET_ADMIN"); }));
        VERIFY_IS_TRUE(
            std::ranges::any_of(inspect.HostConfig.CapAdd, [](const auto& capability) { return capability.ends_with("SYS_TIME"); }));
        VERIFY_ARE_EQUAL(2u, inspect.HostConfig.CapDrop.size());
        VERIFY_IS_TRUE(
            std::ranges::any_of(inspect.HostConfig.CapDrop, [](const auto& capability) { return capability.ends_with("NET_RAW"); }));
        VERIFY_IS_TRUE(
            std::ranges::any_of(inspect.HostConfig.CapDrop, [](const auto& capability) { return capability.ends_with("CHOWN"); }));

        container.Delete(WSLCSDK::DeleteContainerOption::None);
        cleanup.release();
    }

    WSLC_TEST_METHOD(ContainerExec)
    {
        // Start a long-running container so we can exec into it.
        auto initProcSettings = WSLCSDK::ProcessSettings();
        initProcSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"99"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(initProcSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        container.Start();

        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        // Positive: exec a command that exits 0.
        {
            auto execSettings = WSLCSDK::ProcessSettings();
            execSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/true"}));

            auto execProcess = container.CreateProcess(execSettings);
            StartProcessAndWaitForExit(execProcess);
            VERIFY_ARE_EQUAL(execProcess.ExitCode(), 0);
        }

        // Negative: no command line must fail.
        VERIFY_THROWS_HR(container.CreateProcess(WSLCSDK::ProcessSettings()).Start(), E_INVALIDARG);
    }

    WSLC_TEST_METHOD(ContainerHostName)
    {
        // Unit: setting a hostname must succeed.
        {
            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.HostName(L"unit-test-host");
        }

        // Functional: container process should see the configured hostname.
        {
            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(
                winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"test \"$(hostname)\" = my-test-host"}));

            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.InitProcess(procSettings);
            containerSettings.HostName(L"my-test-host");

            auto container = m_defaultSession.CreateContainer(containerSettings);
            StartContainerAndWaitForInitProcessExit(container);
            VERIFY_ARE_EQUAL(container.InitProcess().ExitCode(), 0);
            container.Delete(WSLCSDK::DeleteContainerOption::Force);
        }
    }

    WSLC_TEST_METHOD(ContainerDomainName)
    {
        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(
            winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"test \"$(domainname)\" = test.local"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);
        containerSettings.DomainName(L"test.local");

        auto container = m_defaultSession.CreateContainer(containerSettings);
        StartContainerAndWaitForInitProcessExit(container);
        VERIFY_ARE_EQUAL(container.InitProcess().ExitCode(), 0);
        container.Delete(WSLCSDK::DeleteContainerOption::Force);
    }

    WSLC_TEST_METHOD(ContainerCapabilityAdditions)
    {
        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.CapabilityAdditions(winrt::single_threaded_vector<winrt::hstring>({L"NET_ADMIN"}));

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        const auto inspectJson = container.Inspect();
        const auto inspect = wsl::shared::FromJson<wsl::windows::common::wslc_schema::InspectContainer>(inspectJson.c_str());
        VERIFY_ARE_EQUAL(1u, inspect.HostConfig.CapAdd.size());
        VERIFY_IS_TRUE(
            std::ranges::any_of(inspect.HostConfig.CapAdd, [](const auto& capability) { return capability.ends_with("NET_ADMIN"); }));
    }

    WSLC_TEST_METHOD(ContainerCapabilityAdditionsBlockedByPolicy)
    {
        namespace policies = wsl::windows::policies;
        RegistryKeyChange<DWORD> policy(HKEY_LOCAL_MACHINE, policies::c_registryKey, policies::c_allowWSLContainerPrivileged, 0);

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.CapabilityAdditions(winrt::single_threaded_vector<winrt::hstring>({L"NET_ADMIN"}));
        VERIFY_THROWS_HR(m_defaultSession.CreateContainer(containerSettings), static_cast<HRESULT>(WSLCSDK::Error::CapabilityAdditionsDisabled));
    }

    // -----------------------------------------------------------------------
    // Process tests
    // -----------------------------------------------------------------------

    WSLC_TEST_METHOD(ProcessEnvVariables)
    {
        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(
            winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"test \"$MY_TEST_VAR\" = hello-from-test"}));
        procSettings.EnvironmentVariables(
            winrt::single_threaded_map(std::map<winrt::hstring, winrt::hstring>{{L"MY_TEST_VAR", L"hello-from-test"}}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        StartContainerAndWaitForInitProcessExit(container);
        VERIFY_ARE_EQUAL(container.InitProcess().ExitCode(), 0);
        container.Delete(WSLCSDK::DeleteContainerOption::Force);
    }

    WSLC_TEST_METHOD(ProcessEnableStandardInput)
    {
        constexpr std::wstring_view c_catCommandLine[] = {L"/bin/cat"};
        constexpr std::wstring_view c_sleepCommandLine[] = {L"/bin/sleep", L"99"};

        // Unit: the property defaults to false and round-trips.
        {
            auto procSettings = WSLCSDK::ProcessSettings();
            VERIFY_IS_FALSE(procSettings.EnableStandardInput());

            procSettings.EnableStandardInput(true);
            VERIFY_IS_TRUE(procSettings.EnableStandardInput());
        }

        // Negative: changing the value after the settings have been applied must throw.
        {
            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"1"}));

            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.InitProcess(procSettings);

            auto container = m_defaultSession.CreateContainer(containerSettings);
            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

            VERIFY_THROWS_HR(procSettings.EnableStandardInput(true), E_ILLEGAL_STATE_CHANGE);
        }

        // Functional: without the property, stdin is closed immediately so cat produces no output.
        {
            auto output = RunContainerAndWaitForExit(L"debian:latest", {.commandLine = {L"/bin/cat"}});
            VERIFY_ARE_EQUAL(output.ExitCode, 0);
            VERIFY_ARE_EQUAL(output.StandardOutput, L"");
        }

        // Functional: with the property, input written to stdin is echoed back by cat.
        {
            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.InitProcess(MakeProcessSettings(c_catCommandLine, true));

            auto container = m_defaultSession.CreateContainer(containerSettings);
            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

            auto initProcess = container.InitProcess();
            auto output = RunProcessWithStdin(initProcess, [&]() { container.Start(); }, L"hello-from-stdin\n");
            VERIFY_ARE_EQUAL(output, L"hello-from-stdin\n");
        }

        // Functional: the property is also honored for processes created in an already running container.
        {
            auto initProcSettings = MakeProcessSettings(c_sleepCommandLine);

            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.InitProcess(initProcSettings);

            auto container = m_defaultSession.CreateContainer(containerSettings);
            container.Start();

            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

            // Without the property, stdin is closed immediately so cat produces no output.
            {
                auto execProcess = container.CreateProcess(MakeProcessSettings(c_catCommandLine));
                StartProcessAndWaitForExit(execProcess);

                VERIFY_ARE_EQUAL(execProcess.ExitCode(), 0);
                VERIFY_ARE_EQUAL(ReadStream(execProcess.GetOutputStream(WSLCSDK::ProcessOutputHandle::StandardOutput)), L"");
            }

            // With the property, input written to stdin is echoed back by cat.
            {
                auto execProcess = container.CreateProcess(MakeProcessSettings(c_catCommandLine, true));
                auto output = RunProcessWithStdin(execProcess, [&]() { execProcess.Start(); }, L"hello-from-exec-stdin\n");
                VERIFY_ARE_EQUAL(output, L"hello-from-exec-stdin\n");
            }
        }
    }

    WSLC_TEST_METHOD(ProcessSignal)
    {
        // Negative: Signal() before Start() must throw.
        {
            auto container = m_defaultSession.CreateContainer(WSLCSDK::ContainerSettings(L"debian:latest"));
            VERIFY_THROWS_HR(container.InitProcess().Signal(WSLCSDK::Signal::SIGKILL), E_ILLEGAL_METHOD_CALL);
        }

        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"99"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto process = container.InitProcess();

        std::promise<void> promise;
        auto autoRevoker = process.Exited(winrt::auto_revoke, [&](int32_t) { promise.set_value(); });

        container.Start();
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        VERIFY_ARE_EQUAL(process.State(), WSLCSDK::ProcessState::Running);

        process.Signal(WSLCSDK::Signal::SIGKILL);

        VERIFY_ARE_EQUAL(promise.get_future().wait_for(2min), std::future_status::ready);

        const auto state = process.State();
        VERIFY_IS_TRUE(state == WSLCSDK::ProcessState::Signalled || state == WSLCSDK::ProcessState::Exited);
    }

    WSLC_TEST_METHOD(ProcessGetPid)
    {
        // Negative: Pid() before Start() must throw.
        {
            auto container = m_defaultSession.CreateContainer(WSLCSDK::ContainerSettings(L"debian:latest"));
            VERIFY_THROWS_HR(std::ignore = container.InitProcess().Pid(), E_ILLEGAL_METHOD_CALL);
        }

        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"99"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        container.Start();

        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        auto process = container.InitProcess();
        VERIFY_IS_TRUE(process.Pid() > 0);
    }

    WSLC_TEST_METHOD(ProcessGetExitCode)
    {
        auto runAndGetExitCode = [&](int code) -> int32_t {
            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(
                winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", winrt::to_hstring(std::format("exit {}", code))}));

            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.InitProcess(procSettings);

            auto container = m_defaultSession.CreateContainer(containerSettings);
            StartContainerAndWaitForInitProcessExit(container);
            auto exitCode = container.InitProcess().ExitCode();

            container.Delete(WSLCSDK::DeleteContainerOption::Force);
            return exitCode;
        };

        VERIFY_ARE_EQUAL(runAndGetExitCode(0), 0);
        VERIFY_ARE_EQUAL(runAndGetExitCode(42), 42);

        // Negative: querying ExitCode while process is still running must throw.
        {
            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"99"}));

            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.InitProcess(procSettings);

            auto container = m_defaultSession.CreateContainer(containerSettings);
            container.Start();

            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

            auto process = container.InitProcess();
            VERIFY_ARE_EQUAL(process.State(), WSLCSDK::ProcessState::Running);

            VERIFY_THROWS_HR(std::ignore = process.ExitCode(), HRESULT_FROM_WIN32(ERROR_INVALID_STATE));
        }
    }

    WSLC_TEST_METHOD(ProcessGetState)
    {
        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"99"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        container.Start();

        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        auto process = container.InitProcess();

        // State while running.
        VERIFY_ARE_EQUAL(process.State(), WSLCSDK::ProcessState::Running);

        // Querying ExitCode while running must throw ERROR_INVALID_STATE.
        VERIFY_THROWS_HR(std::ignore = process.ExitCode(), HRESULT_FROM_WIN32(ERROR_INVALID_STATE));

        // Register the Exited event.
        std::promise<int32_t> exitPromise;
        auto token = process.Exited([&](int32_t code) { exitPromise.set_value(code); });
        auto cleanupToken = wil::scope_exit([&]() { process.Exited(token); });

        process.Signal(WSLCSDK::Signal::SIGKILL);

        // The Exited event must fire after the signal.
        auto future = exitPromise.get_future();
        VERIFY_ARE_EQUAL(future.wait_for(30s), std::future_status::ready);

        const auto state = process.State();
        VERIFY_IS_TRUE(state == WSLCSDK::ProcessState::Signalled || state == WSLCSDK::ProcessState::Exited);
    }

    WSLC_TEST_METHOD(ProcessWorkingDirectory)
    {
        // Functional: container should see the configured working directory.
        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"test \"$(pwd)\" = /tmp"}));
        procSettings.WorkingDirectory(L"/tmp");

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        StartContainerAndWaitForInitProcessExit(container);
        VERIFY_ARE_EQUAL(container.InitProcess().ExitCode(), 0);
        container.Delete(WSLCSDK::DeleteContainerOption::Force);
    }

    // -----------------------------------------------------------------------
    // Service tests
    // -----------------------------------------------------------------------

    WSLC_TEST_METHOD(GetVersion)
    {
        auto version = WSLCSDK::WslcService::GetVersion();
        VERIFY_IS_TRUE(version.Major() > 0 || version.Minor() > 0 || version.Revision() > 0);
    }

    WSLC_TEST_METHOD(GetMissingComponents)
    {
        const auto missing = WSLCSDK::WslcService::GetMissingComponents();
        VERIFY_ARE_EQUAL(missing.Size(), 0u);
    }

    WSLC_TEST_METHOD(InstallWithDependencies)
    {
        // Pass null options to auto-detect and install any missing components (same behavior as the old no-arg call).
        WSLCSDK::WslcService::InstallWithDependenciesAsync(nullptr).get();
        VERIFY_ARE_EQUAL(WSLCSDK::WslcService::GetMissingComponents().Size(), 0u);
    }

    WSLC_TEST_METHOD(InstallOptions_DefaultValues)
    {
        // Default-constructed InstallOptions must have null Components and Repair=false.
        auto options = WSLCSDK::InstallOptions();
        VERIFY_IS_NULL(options.Components());
        VERIFY_IS_FALSE(options.Repair());
    }

    WSLC_TEST_METHOD(InstallOptions_SetRepair)
    {
        auto options = WSLCSDK::InstallOptions();
        options.Repair(true);
        VERIFY_IS_TRUE(options.Repair());
        options.Repair(false);
        VERIFY_IS_FALSE(options.Repair());
    }

    WSLC_TEST_METHOD(InstallOptions_SetComponents)
    {
        auto options = WSLCSDK::InstallOptions();
        auto components = winrt::single_threaded_vector<WSLCSDK::Component>({WSLCSDK::Component::WslPackage});
        options.Components(components.GetView());
        VERIFY_ARE_EQUAL(1u, options.Components().Size());
        VERIFY_ARE_EQUAL(WSLCSDK::Component::WslPackage, options.Components().GetAt(0));
    }

    WSLC_TEST_METHOD(InstallWithDependencies_SdkNeedsUpdate_Throws)
    {
        // Passing SdkNeedsUpdate in the component list must throw WSLC_E_SDK_UPDATE_NEEDED.
        auto options = WSLCSDK::InstallOptions();
        auto components = winrt::single_threaded_vector<WSLCSDK::Component>({WSLCSDK::Component::SdkNeedsUpdate});
        options.Components(components.GetView());
        VERIFY_THROWS_HR(WSLCSDK::WslcService::InstallWithDependenciesAsync(options).get(), WSLC_E_SDK_UPDATE_NEEDED);
    }

    // -----------------------------------------------------------------------
    // Process IO event tests
    // -----------------------------------------------------------------------

    WSLC_TEST_METHOD(ProcessIoEventsUnit)
    {
        // Negative: registering OutputReceived/ErrorReceived without OutputMode::Event must throw.
        {
            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"1"}));

            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.InitProcess(procSettings);

            auto container = m_defaultSession.CreateContainer(containerSettings);
            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

            auto process = container.InitProcess();
            VERIFY_THROWS_HR(process.OutputReceived([](winrt::array_view<uint8_t const>) {}), E_ILLEGAL_METHOD_CALL);
            VERIFY_THROWS_HR(process.ErrorReceived([](winrt::array_view<uint8_t const>) {}), E_ILLEGAL_METHOD_CALL);

            // GetOutputStream requires OutputMode::Stream — must throw with Discard mode (even after Start).
            container.Start();
            VERIFY_THROWS_HR(process.GetOutputStream(WSLCSDK::ProcessOutputHandle::StandardOutput), E_ILLEGAL_METHOD_CALL);
        }

        // Positive: with OutputMode::Event, registering and revoking event handlers must succeed.
        {
            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"1"}));
            procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Event);

            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.InitProcess(procSettings);

            auto container = m_defaultSession.CreateContainer(containerSettings);
            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

            auto process = container.InitProcess();

            auto stdoutToken = process.OutputReceived([](winrt::array_view<uint8_t const>) {});
            auto stderrToken = process.ErrorReceived([](winrt::array_view<uint8_t const>) {});
            auto exitToken = process.Exited([](int32_t) {});

            process.OutputReceived(stdoutToken);
            process.ErrorReceived(stderrToken);
            process.Exited(exitToken);

            // GetOutputStream throws when OutputMode is Event.
            container.Start();
            VERIFY_THROWS_HR(process.GetOutputStream(WSLCSDK::ProcessOutputHandle::StandardOutput), E_ILLEGAL_METHOD_CALL);
        }

        // Negative: OutputReceived/ErrorReceived with OutputMode::Stream must throw.
        {
            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"1"}));
            procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Stream);

            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.InitProcess(procSettings);

            auto container = m_defaultSession.CreateContainer(containerSettings);
            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

            auto process = container.InitProcess();
            VERIFY_THROWS_HR(process.OutputReceived([](winrt::array_view<uint8_t const>) {}), E_ILLEGAL_METHOD_CALL);
            VERIFY_THROWS_HR(process.ErrorReceived([](winrt::array_view<uint8_t const>) {}), E_ILLEGAL_METHOD_CALL);
        }
    }

    WSLC_TEST_METHOD(ProcessIoEventsInitProcess)
    {
        std::string stdoutData, stderrData;

        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(
            winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"echo STDOUT && echo STDERR >&2"}));
        procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Event);

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto process = container.InitProcess();

        process.OutputReceived([&](winrt::array_view<uint8_t const> data) {
            stdoutData.append(reinterpret_cast<const char*>(data.data()), data.size());
        });
        process.ErrorReceived([&](winrt::array_view<uint8_t const> data) {
            stderrData.append(reinterpret_cast<const char*>(data.data()), data.size());
        });

        // Start: claims IO handles and starts the IOCallback pump thread.
        StartContainerAndWaitForInitProcessExit(container);

        VERIFY_ARE_EQUAL(stdoutData, "STDOUT\n");
        VERIFY_ARE_EQUAL(stderrData, "STDERR\n");
    }

    WSLC_TEST_METHOD(ProcessIoEventsExecProcess)
    {
        // Long-running init process to keep the container alive.
        auto initProcSettings = WSLCSDK::ProcessSettings();
        initProcSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"99"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(initProcSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        container.Start();

        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        std::string stdoutData, stderrData;

        auto execProcSettings = WSLCSDK::ProcessSettings();
        execProcSettings.CommandLine(
            winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"echo EXEC_OUT && echo EXEC_ERR >&2"}));
        execProcSettings.OutputMode(WSLCSDK::ProcessOutputMode::Event);

        auto execProcess = container.CreateProcess(execProcSettings);

        // IO callbacks can run before Start() returns, and must already be able to use the process.
        HRESULT callbackStateResult = S_OK;
        execProcess.OutputReceived([&](winrt::array_view<uint8_t const> data) {
            stdoutData.append(reinterpret_cast<const char*>(data.data()), data.size());
            try
            {
                std::ignore = execProcess.State();
            }
            catch (...)
            {
                callbackStateResult = wil::ResultFromCaughtException();
            }
        });
        execProcess.ErrorReceived([&](winrt::array_view<uint8_t const> data) {
            stderrData.append(reinterpret_cast<const char*>(data.data()), data.size());
        });

        StartProcessAndWaitForExit(execProcess);

        VERIFY_ARE_EQUAL(callbackStateResult, S_OK);
        VERIFY_ARE_EQUAL(stdoutData, "EXEC_OUT\n");
        VERIFY_ARE_EQUAL(stderrData, "EXEC_ERR\n");
    }

    WSLC_TEST_METHOD(ProcessIoEventsSharedSettingsReleaseUnstarted)
    {
        auto initProcSettings = WSLCSDK::ProcessSettings();
        initProcSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"99"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(initProcSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        container.Start();

        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        auto execProcSettings = WSLCSDK::ProcessSettings();
        execProcSettings.CommandLine(
            winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"echo EXEC_OUT && echo EXEC_ERR >&2"}));
        execProcSettings.OutputMode(WSLCSDK::ProcessOutputMode::Event);

        // Declared before the processes so the buffers outlive the IO callbacks on every exit path.
        std::string stdoutData, stderrData;

        auto process1 = container.CreateProcess(execProcSettings);
        auto process2 = container.CreateProcess(execProcSettings);

        // Releasing the last reference to the unstarted second process must not affect the first one.
        process2 = nullptr;

        process1.OutputReceived([&](winrt::array_view<uint8_t const> data) {
            stdoutData.append(reinterpret_cast<const char*>(data.data()), data.size());
        });
        process1.ErrorReceived([&](winrt::array_view<uint8_t const> data) {
            stderrData.append(reinterpret_cast<const char*>(data.data()), data.size());
        });

        StartProcessAndWaitForExit(process1);

        VERIFY_ARE_EQUAL(stdoutData, "EXEC_OUT\n");
        VERIFY_ARE_EQUAL(stderrData, "EXEC_ERR\n");
    }

    WSLC_TEST_METHOD(ProcessIoEventsSharedSettingsRouting)
    {
        auto initProcSettings = WSLCSDK::ProcessSettings();
        initProcSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"99"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(initProcSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        container.Start();

        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        auto execProcSettings = WSLCSDK::ProcessSettings();
        execProcSettings.CommandLine(
            winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"echo EXEC_OUT && echo EXEC_ERR >&2"}));
        execProcSettings.OutputMode(WSLCSDK::ProcessOutputMode::Event);

        struct ProcessEvents
        {
            std::mutex lock;
            std::string stdoutData;
            std::string stderrData;
            int exitCount = 0;
        };

        auto subscribe = [](WSLCSDK::Process const& process, ProcessEvents& events) {
            process.OutputReceived([&events](winrt::array_view<uint8_t const> data) {
                std::lock_guard guard{events.lock};
                events.stdoutData.append(reinterpret_cast<const char*>(data.data()), data.size());
            });
            process.ErrorReceived([&events](winrt::array_view<uint8_t const> data) {
                std::lock_guard guard{events.lock};
                events.stderrData.append(reinterpret_cast<const char*>(data.data()), data.size());
            });
            process.Exited([&events](int32_t) {
                std::lock_guard guard{events.lock};
                events.exitCount++;
            });
        };

        auto verifyEvents = [](ProcessEvents& events, bool expectEvents) {
            std::lock_guard guard{events.lock};
            VERIFY_ARE_EQUAL(events.stdoutData, std::string{expectEvents ? "EXEC_OUT\n" : ""});
            VERIFY_ARE_EQUAL(events.stderrData, std::string{expectEvents ? "EXEC_ERR\n" : ""});
            VERIFY_ARE_EQUAL(events.exitCount, expectEvents ? 1 : 0);
        };

        ProcessEvents events1, events2;

        // Keep both processes alive and verify each one only receives its own events.
        auto process1 = container.CreateProcess(execProcSettings);
        auto process2 = container.CreateProcess(execProcSettings);
        subscribe(process1, events1);
        subscribe(process2, events2);

        StartProcessAndWaitForExit(process1);

        verifyEvents(events1, true);
        verifyEvents(events2, false);

        StartProcessAndWaitForExit(process2);

        verifyEvents(events1, true);
        verifyEvents(events2, true);
    }

    WSLC_TEST_METHOD(ProcessIoEventsHandleExclusion)
    {
        // Register an OutputReceived handler only. The IOCallback acquires ALL pipe handles
        // (draining uncallbacked streams to prevent deadlock), so both stdout and stderr
        // handles are consumed and neither can be obtained via GetOutputStream.
        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"99"}));
        procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Event);

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        auto process = container.InitProcess();
        process.OutputReceived([](winrt::array_view<uint8_t const>) {});

        container.Start();

        // stdout handle was consumed by the OutputReceived handler — must not be obtainable.
        VERIFY_THROWS_HR(process.GetOutputStream(WSLCSDK::ProcessOutputHandle::StandardOutput), E_ILLEGAL_METHOD_CALL);

        // stderr handle was also consumed in order to drain it despite not having a handler.
        VERIFY_THROWS_HR(process.GetOutputStream(WSLCSDK::ProcessOutputHandle::StandardError), E_ILLEGAL_METHOD_CALL);
    }

    WSLC_TEST_METHOD(ProcessIoEventsExitCallback)
    {
        // Verify the Exited event fires with the correct exit code after IO has been flushed.
        auto RunAndCaptureExit = [&](int exitCodeArg) -> std::pair<int32_t, std::string> {
            std::string stdoutData;
            std::promise<int32_t> exitPromise;

            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>(
                {L"/bin/sh", L"-c", winrt::hstring(std::format(L"echo HELLO && exit {}", exitCodeArg))}));
            procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Event);

            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.InitProcess(procSettings);

            auto container = m_defaultSession.CreateContainer(containerSettings);
            auto process = container.InitProcess();

            process.OutputReceived([&](winrt::array_view<uint8_t const> data) {
                stdoutData.append(reinterpret_cast<const char*>(data.data()), data.size());
            });
            process.Exited([&](int32_t code) { exitPromise.set_value(code); });

            container.Start();

            auto future = exitPromise.get_future();
            VERIFY_ARE_EQUAL(future.wait_for(60s), std::future_status::ready);

            return {future.get(), stdoutData};
        };

        // Exit 0: Exited event must fire with code 0; IO must have been delivered first.
        {
            auto [exitCode, output] = RunAndCaptureExit(0);
            VERIFY_ARE_EQUAL(exitCode, 0);
            VERIFY_ARE_EQUAL(output, "HELLO\n");
        }

        // Non-zero exit: Exited event must report the correct code.
        {
            auto [exitCode, output] = RunAndCaptureExit(42);
            VERIFY_ARE_EQUAL(exitCode, 42);
            VERIFY_ARE_EQUAL(output, "HELLO\n");
        }
    }

    WSLC_TEST_METHOD(ProcessIoEventsCancelOnRelease)
    {
        // Verify that releasing the process handle while an exec'd process is still running
        // and writing IO cancels the event pump:
        //   - No IO events arrive after the handle is released.
        //   - Exited is never invoked (cancellation suppresses it).

        // Long-running init process to keep the container alive.
        auto initProcSettings = WSLCSDK::ProcessSettings();
        initProcSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"999"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(initProcSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        container.Start();

        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        std::atomic<int> callbackCount{0};
        std::atomic<bool> exitFired{false};

        auto execProcSettings = WSLCSDK::ProcessSettings();
        execProcSettings.CommandLine(
            winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"while true; do echo LINE; sleep 0.05; done"}));
        execProcSettings.OutputMode(WSLCSDK::ProcessOutputMode::Event);

        auto execProcess = container.CreateProcess(execProcSettings);

        execProcess.OutputReceived([&](winrt::array_view<uint8_t const>) { callbackCount.fetch_add(1); });
        execProcess.Exited([&](int32_t) { exitFired.store(true); });

        execProcess.Start();

        // Wait for events to start arriving.
        Sleep(500);
        VERIFY_IS_TRUE(callbackCount.load() > 0);

        // Release the exec process handle while it is still running and writing.
        execProcess = nullptr;

        const int countAtRelease = callbackCount.load();

        // Exited must not have fired: cancellation suppresses it.
        VERIFY_IS_FALSE(exitFired.load());

        // No further events after release.
        Sleep(200);
        VERIFY_ARE_EQUAL(callbackCount.load(), countAtRelease);
        VERIFY_IS_FALSE(exitFired.load());
    }

    WSLC_TEST_METHOD(ProcessIoEventsCloseFromCallbackFails)
    {
        for (const auto kind : {ProcessCallbackKind::Output, ProcessCallbackKind::Error, ProcessCallbackKind::Exit})
        {
            const std::wstring_view commandLine[] = {L"/bin/sh", L"-c", L"read line; echo OUT; echo ERR >&2"};
            auto settings = WSLCSDK::ContainerSettings(L"debian:latest");
            settings.InitProcess(MakeProcessSettings(commandLine, true));

            auto container = m_defaultSession.CreateContainer(settings);
            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);
            auto opened = m_defaultSession.OpenContainer(container.Id(), WSLCSDK::ProcessOutputMode::Event);
            auto process = opened.InitProcess();

            auto tryClose = [](auto const& object) -> HRESULT {
                try
                {
                    object.Close();
                    return S_OK;
                }
                catch (winrt::hresult_error const& error)
                {
                    return error.code();
                }
            };

            std::promise<std::pair<HRESULT, HRESULT>> closePromise;
            std::promise<void> exitPromise;
            std::atomic<bool> closeAttempted{false};
            AddProcessCallback(process, kind, [&]() {
                if (!closeAttempted.exchange(true))
                {
                    closePromise.set_value({tryClose(process), tryClose(opened)});
                }
            });
            process.Exited([&](int32_t) { exitPromise.set_value(); });
            auto closeOnExit = wil::scope_exit([&]() {
                IGNORE_ERRORS(process.Close());
                IGNORE_ERRORS(opened.Close());
            });

            opened.Start();
            const auto containerHandle = WSLCSDK::implementation::GetHandle(opened);
            const auto processHandle = WSLCSDK::implementation::GetHandle(process);
            const auto pid = process.Pid();
            WriteToProcessStdin(process, L"go\n");

            auto closeResult = closePromise.get_future();
            VERIFY_ARE_EQUAL(closeResult.wait_for(2min), std::future_status::ready);
            const auto [processResult, containerResult] = closeResult.get();
            VERIFY_ARE_EQUAL(processResult, HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE_STATE));
            VERIFY_ARE_EQUAL(containerResult, HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE_STATE));
            VERIFY_IS_TRUE(WSLCSDK::implementation::GetHandle(opened) == containerHandle);
            VERIFY_IS_TRUE(WSLCSDK::implementation::GetHandle(process) == processHandle);
            VERIFY_IS_TRUE(opened.InitProcess() == process);
            VERIFY_ARE_EQUAL(process.Pid(), pid);

            VERIFY_ARE_EQUAL(exitPromise.get_future().wait_for(2min), std::future_status::ready);
            process.Close();
            process.Close();
            VERIFY_THROWS_HR(std::ignore = process.Pid(), E_ILLEGAL_METHOD_CALL);
            opened.Close();
            opened.Close();
            VERIFY_THROWS_HR(std::ignore = opened.State(), RO_E_CLOSED);
        }
    }

    WSLC_TEST_METHOD(ProcessIoEventsFinalReleaseFromCallback)
    {
        const std::wstring_view initCommand[] = {L"/bin/sleep", L"infinity"};
        auto settings = WSLCSDK::ContainerSettings(L"debian:latest");
        settings.InitProcess(MakeProcessSettings(initCommand));
        auto container = m_defaultSession.CreateContainer(settings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);
        container.Start();

        for (const auto kind : {ProcessCallbackKind::Output, ProcessCallbackKind::Error, ProcessCallbackKind::Exit})
        {
            const std::wstring_view commandLine[] = {L"/bin/sh", L"-c", L"read line; echo OUT; echo ERR >&2"};
            auto process = container.CreateProcess(MakeProcessSettings(commandLine, true, WSLCSDK::ProcessOutputMode::Event));
            process.Start();
            auto owner = process;
            VerifyFinalReleaseFromCallback(std::move(owner), std::move(process), kind);
        }
    }

    WSLC_TEST_METHOD(OpenContainerEventModeFinalReleaseFromCallback)
    {
        for (const auto kind : {ProcessCallbackKind::Output, ProcessCallbackKind::Error, ProcessCallbackKind::Exit})
        {
            const std::wstring_view commandLine[] = {L"/bin/sh", L"-c", L"read line; echo OUT; echo ERR >&2"};
            auto settings = WSLCSDK::ContainerSettings(L"debian:latest");
            settings.InitProcess(MakeProcessSettings(commandLine, true));

            auto container = m_defaultSession.CreateContainer(settings);
            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);
            auto opened = m_defaultSession.OpenContainer(container.Id(), WSLCSDK::ProcessOutputMode::Event);
            opened.Start();
            auto process = opened.InitProcess();
            VerifyFinalReleaseFromCallback(std::move(opened), std::move(process), kind);
        }
    }

    WSLC_TEST_METHOD(ProcessIoEventsUnloadFromCallback)
    {
        VerifyUnloadFromCallback(false);
    }

    WSLC_TEST_METHOD(OpenContainerEventModeUnloadFromCallback)
    {
        VerifyUnloadFromCallback(true);
    }

    WSLC_TEST_METHOD(ProcessIoEventsLargeOutput)
    {
        // Generate ~1 MiB of stdout via: dd if=/dev/zero bs=1024 count=1024 | base64
        // 1,048,576 zero bytes → base64 output is 1,398,104 bytes.
        static constexpr size_t c_expectedBytes = 1'398'104;

        std::string stdoutData;
        stdoutData.reserve(c_expectedBytes + 4096);

        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>(
            {L"/bin/sh", L"-c", L"dd if=/dev/zero bs=1024 count=1024 2>/dev/null | base64 -w 0"}));
        procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Event);

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto process = container.InitProcess();

        process.OutputReceived([&](winrt::array_view<uint8_t const> data) {
            stdoutData.append(reinterpret_cast<const char*>(data.data()), data.size());
        });

        StartContainerAndWaitForInitProcessExit(container);

        VERIFY_ARE_EQUAL(stdoutData.size(), c_expectedBytes);
    }

    // -----------------------------------------------------------------------
    // Storage tests
    // -----------------------------------------------------------------------

    WSLC_TEST_METHOD(SessionCreateVhd)
    {
        constexpr auto c_volumeName = L"wslc-winrt-test-data-vol";
        constexpr uint64_t c_vhdSizeBytes = 1ull * 1024 * 1024 * 1024; // 1 GiB

        const std::filesystem::path vhdSessionStorage = m_storagePath / "wslc-winrt-vhd-test-storage";
        IGNORE_ERRORS(std::filesystem::remove_all(vhdSessionStorage));
        auto cleanup = SCOPE_CLEANUP(std::filesystem::remove_all(vhdSessionStorage));

        // Create a dedicated session so that volume creation does not affect the shared default session.
        auto settings = WSLCSDK::SessionSettings(L"wslc-winrt-vhd-test", vhdSessionStorage.wstring());
        settings.Timeout(std::chrono::duration_cast<TimeSpan>(30s));
        settings.VhdRequirements(WSLCSDK::VhdOptions(L"", 4096ull * 1024 * 1024, WSLCSDK::VhdType::Dynamic));

        auto session = WSLCSDK::Session(settings);
        session.Start();

        // Load debian.
        const auto debianTar = GetTestImagePath("debian:latest");
        session.LoadImageAsync(debianTar.wstring()).get();

        // Positive: create a named VHD volume.
        session.CreateVhdVolume(WSLCSDK::VhdOptions(c_volumeName, c_vhdSizeBytes, WSLCSDK::VhdType::Dynamic));

        // The backing VHD file must exist on disk.
        const auto expectedVhdPath = vhdSessionStorage / "volumes" / (std::wstring(c_volumeName) + L".vhdx");
        VERIFY_IS_TRUE(std::filesystem::exists(expectedVhdPath));

        // Positive: write a marker via a container that mounts the named volume.
        {
            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>(
                {L"/bin/sh", L"-c", L"echo wslc-winrt-vhd-test > /data/marker.txt"}));

            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.InitProcess(procSettings);
            containerSettings.NamedVolumes(winrt::single_threaded_vector<WSLCSDK::ContainerNamedVolume>(
                {WSLCSDK::ContainerNamedVolume(c_volumeName, L"/data", false)}));

            auto container = session.CreateContainer(containerSettings);
            StartContainerAndWaitForInitProcessExit(container);
            VERIFY_ARE_EQUAL(container.InitProcess().ExitCode(), 0);
            container.Delete(WSLCSDK::DeleteContainerOption::Force);
        }

        // Positive: read back the marker in a second container (read-only mount).
        {
            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>(
                {L"/bin/sh", L"-c", L"test \"$(cat /data/marker.txt)\" = wslc-winrt-vhd-test"}));

            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.InitProcess(procSettings);
            containerSettings.NamedVolumes(winrt::single_threaded_vector<WSLCSDK::ContainerNamedVolume>(
                {WSLCSDK::ContainerNamedVolume(c_volumeName, L"/data", true)}));

            auto container = session.CreateContainer(containerSettings);
            StartContainerAndWaitForInitProcessExit(container);
            VERIFY_ARE_EQUAL(container.InitProcess().ExitCode(), 0);
            container.Delete(WSLCSDK::DeleteContainerOption::Force);
        }

        // Positive: delete the volume.
        session.DeleteVhdVolume(c_volumeName);
        VERIFY_IS_FALSE(std::filesystem::exists(expectedVhdPath));

        // Negative: zero size must fail.
        VERIFY_THROWS_HR(session.CreateVhdVolume(WSLCSDK::VhdOptions(c_volumeName, 0, WSLCSDK::VhdType::Dynamic)), E_INVALIDARG);

        // Positive: fixed-allocation VHD; on-disk file size must be >= Size.
        {
            constexpr auto c_fixedVolumeName = L"wslc-sdk-vhd-fixed";
            constexpr auto c_fixedSizeBytes = 64ull * _1MB;
            VERIFY_NO_THROW(session.CreateVhdVolume(WSLCSDK::VhdOptions(c_fixedVolumeName, c_fixedSizeBytes, WSLCSDK::VhdType::Fixed)));

            auto deleteVolume = SCOPE_CLEANUP(session.DeleteVhdVolume(c_fixedVolumeName));

            std::filesystem::path expectedVhdPath = vhdSessionStorage / L"volumes" / (std::wstring(c_fixedVolumeName) + L".vhdx");
            VERIFY_IS_TRUE(std::filesystem::exists(expectedVhdPath));
            VERIFY_IS_GREATER_THAN_OR_EQUAL(std::filesystem::file_size(expectedVhdPath), c_fixedSizeBytes);
        }

        // Positive: Owner() bakes uid/gid into the volume root inode at mkfs time.
        // Verify by stat-ing the mount inside a container.
        {
            constexpr auto c_ownedVolumeName = L"wslc-sdk-vhd-owned";
            auto vhdOptions = WSLCSDK::VhdOptions(c_ownedVolumeName, c_vhdSizeBytes, WSLCSDK::VhdType::Dynamic);
            vhdOptions.Owner(WSLCSDK::VhdOwner{65534, 65534}); // nobody:nogroup
            session.CreateVhdVolume(vhdOptions);

            auto deleteVolume = SCOPE_CLEANUP(session.DeleteVhdVolume(c_ownedVolumeName));

            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/usr/bin/stat", L"-c", L"%u %g", L"/data"}));
            procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Stream);

            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.InitProcess(procSettings);
            containerSettings.NamedVolumes(winrt::single_threaded_vector<WSLCSDK::ContainerNamedVolume>(
                {WSLCSDK::ContainerNamedVolume(c_ownedVolumeName, L"/data", false)}));

            auto container = session.CreateContainer(containerSettings);
            StartContainerAndWaitForInitProcessExit(container);
            auto output = GetProcessOutput(container.InitProcess());
            VERIFY_ARE_EQUAL(container.InitProcess().ExitCode(), 0);
            VERIFY_ARE_EQUAL(output.StandardOutput, L"65534 65534\n");
            container.Delete(WSLCSDK::DeleteContainerOption::Force);
        }
    }

    // -----------------------------------------------------------------------
    // Authentication / registry tests
    // -----------------------------------------------------------------------

    WSLC_TEST_METHOD(AuthenticateTests)
    {
        constexpr auto c_username = "wslctest";
        constexpr auto c_password = "password";

        auto [registryContainer, registryAddress] = StartLocalRegistry(c_username, c_password);

        const auto serverUri = Uri(winrt::to_hstring(std::format("http://{}", registryAddress)));

        // Negative: wrong password must fail.
        VERIFY_THROWS_HR(m_defaultSession.Authenticate(serverUri, winrt::to_hstring(c_username), L"wrong-password"), E_FAIL);

        // Positive: correct credentials must return a non-null token of the expected type.
        {
            const auto result = m_defaultSession.Authenticate(serverUri, winrt::to_hstring(c_username), winrt::to_hstring(c_password));
            VERIFY_IS_FALSE(result.IdentityToken().empty());
            // The local test registry does not return an identity token, so credentials are embedded.
            VERIFY_ARE_EQUAL(result.TokenType(), WSLCSDK::IdentityTokenType::Credentials);
        }

        const auto xRegistryAuth = wsl::windows::common::wslutil::BuildRegistryAuthHeader(c_username, c_password);
        PushImageToRegistry("hello-world", "latest", registryAddress, xRegistryAuth);

        const auto image = winrt::to_hstring(std::format("{}/hello-world:latest", registryAddress));

        auto cleanup = SCOPE_CLEANUP(m_defaultSession.DeleteImage(image));

        // Positive: the IdentityToken from Authenticate can be passed directly as RegistryAuth.
        {
            const auto authResult = m_defaultSession.Authenticate(serverUri, winrt::to_hstring(c_username), winrt::to_hstring(c_password));
            auto opts = WSLCSDK::PullImageOptions(image);
            opts.RegistryAuth(authResult.IdentityToken());
            VERIFY_NO_THROW(m_defaultSession.PullImageAsync(opts).get());
            VERIFY_IS_TRUE(HasImage(image));
        }

        // Negative: pulling without credentials must fail.
        {
            VERIFY_THROWS_HR(m_defaultSession.PullImageAsync(WSLCSDK::PullImageOptions(image)).get(), E_FAIL);
        }

        // Negative: pulling with bad credentials must fail.
        {
            auto badAuth = wsl::windows::common::wslutil::BuildRegistryAuthHeader(c_username, "wrong");
            auto opts = WSLCSDK::PullImageOptions(image);
            opts.RegistryAuth(winrt::to_hstring(badAuth));
            VERIFY_THROWS_HR(m_defaultSession.PullImageAsync(opts).get(), E_FAIL);
        }
    }

    WSLC_TEST_METHOD(PullImage)
    {
        auto [registryContainer, registryAddress] = StartLocalRegistry();
        const auto xRegistryAuth = wsl::windows::common::wslutil::BuildRegistryAuthHeader("", "");

        {
            PushImageToRegistry("hello-world", "latest", registryAddress, xRegistryAuth);

            const auto image = winrt::to_hstring(std::format("{}/hello-world:latest", registryAddress));

            auto imageCleanup = SCOPE_CLEANUP(m_defaultSession.DeleteImage(image));

            // Delete the image locally so the pull is a real network pull.
            IGNORE_ERRORS(m_defaultSession.DeleteImage(image));

            // Positive: pull from the local registry.
            m_defaultSession.PullImageAsync(WSLCSDK::PullImageOptions(image)).get();
            VERIFY_IS_TRUE(HasImage(image));

            // Verify the pulled image is runnable.
            auto output = RunContainerAndWaitForExit(image, {});
            VERIFY_ARE_EQUAL(output.ExitCode, 0);
        }

        // Negative: image that does not exist in the registry.
        {
            const auto missing = winrt::to_hstring(std::format("{}/does-not-exist", registryAddress));
            auto opts = WSLCSDK::PullImageOptions(missing);
            opts.RegistryAuth(winrt::to_hstring(xRegistryAuth));
            VERIFY_THROWS_HR(m_defaultSession.PullImageAsync(opts).get(), static_cast<HRESULT>(WSLC_E_IMAGE_NOT_FOUND));
        }

        // Negative: empty URI must fail.
        VERIFY_THROWS_HR(m_defaultSession.PullImageAsync(WSLCSDK::PullImageOptions(L"")).get(), E_INVALIDARG);
    }

    WSLC_TEST_METHOD(PushImage)
    {
        auto [registryContainer, registryAddress] = StartLocalRegistry();
        const auto xRegistryAuth = wsl::windows::common::wslutil::BuildRegistryAuthHeader("", "");

        // Positive: push an existing image to the local registry.
        PushImageToRegistry("hello-world", "latest", registryAddress, xRegistryAuth);

        // Negative: pushing a non-existent image must fail.
        VERIFY_THROWS_HR(
            m_defaultSession.PushImageAsync(WSLCSDK::PushImageOptions(L"does-not-exist", winrt::to_hstring(xRegistryAuth))).get(), E_FAIL);

        // Negative: empty image name must fail.
        VERIFY_THROWS_HR(m_defaultSession.PushImageAsync(WSLCSDK::PushImageOptions(L"", winrt::to_hstring(xRegistryAuth))).get(), E_INVALIDARG);
    }

    WSLC_TEST_METHOD(TagImage)
    {
        // Positive: tag an existing image.
        m_defaultSession.TagImage(WSLCSDK::TagImageOptions(L"debian:latest", L"debian", L"winrt-sdk-test-tag"));
        VERIFY_IS_TRUE(HasImage(L"debian:winrt-sdk-test-tag"));

        auto cleanup = DELETE_IMAGE_ON_SCOPE_EXIT(L"debian:winrt-sdk-test-tag");

        // Negative: empty image name must fail.
        VERIFY_THROWS_HR(m_defaultSession.TagImage(WSLCSDK::TagImageOptions(L"", L"debian", L"test")), E_INVALIDARG);

        // Negative: empty repository must fail.
        VERIFY_THROWS_HR(m_defaultSession.TagImage(WSLCSDK::TagImageOptions(L"debian:latest", L"", L"test")), E_INVALIDARG);

        // Negative: empty tag must fail.
        VERIFY_THROWS_HR(m_defaultSession.TagImage(WSLCSDK::TagImageOptions(L"debian:latest", L"debian", L"")), E_INVALIDARG);
    }

    // -----------------------------------------------------------------------
    // Negative / edge-case tests
    // -----------------------------------------------------------------------

    WSLC_TEST_METHOD(ExecOnStoppedContainer)
    {
        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"10"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);

        // Wait for the short-lived init process to exit
        StartContainerAndWaitForInitProcessExit(container);

        // The init process has now exited. Attempting to exec on a stopped container must fail.
        auto execSettings = WSLCSDK::ProcessSettings();
        execSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/echo", L"should-fail"}));

        VERIFY_THROWS_HR(container.CreateProcess(execSettings).Start(), static_cast<HRESULT>(WSLC_E_CONTAINER_NOT_RUNNING));
    }

    WSLC_TEST_METHOD(DuplicateContainerName)
    {
        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"10"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);
        containerSettings.Name(L"duplicate-name-test-winrt");

        auto container1 = m_defaultSession.CreateContainer(containerSettings);
        container1.Start();

        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container1);

        // Creating a second container with the same name must fail.
        VERIFY_THROWS_HR(m_defaultSession.CreateContainer(containerSettings), HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS));
    }

    WSLC_TEST_METHOD(DeleteRunningContainerWithoutForce)
    {
        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"10"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        container.Start();

        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        // Deleting a running container without Force must fail.
        VERIFY_THROWS_HR(container.Delete(WSLCSDK::DeleteContainerOption::None), static_cast<HRESULT>(WSLC_E_CONTAINER_IS_RUNNING));
    }

    WSLC_TEST_METHOD(DeleteNonExistentImage)
    {
        VERIFY_THROWS_HR(m_defaultSession.DeleteImage(L"nonexistent-image:this-tag-does-not-exist"), static_cast<HRESULT>(WSLC_E_IMAGE_NOT_FOUND));
    }

    WSLC_TEST_METHOD(PullInvalidImageUri)
    {
        VERIFY_THROWS_HR(m_defaultSession.PullImageAsync(WSLCSDK::PullImageOptions(L"///invalid-registry-url///")).get(), E_INVALIDARG);
    }

    WSLC_TEST_METHOD(ContainerGpu)
    {
        // Negative: creating a GPU container on a session without GPU support must fail.
        {
            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.EnableGpu(true);

            VERIFY_THROWS_HR(m_defaultSession.CreateContainer(containerSettings).Start(), HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED));
        }

        // Create a GPU-enabled session.
        const std::filesystem::path gpuStorage = m_storagePath / "wslc-winrt-gpu-session-storage";
        auto cleanupStorage = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] {
            std::error_code error;
            std::filesystem::remove_all(gpuStorage, error);
        });

        auto settings = WSLCSDK::SessionSettings(L"wslc-winrt-gpu-test", gpuStorage.wstring());
        settings.EnableGpu(true);
        settings.VhdRequirements(WSLCSDK::VhdOptions(L"", 4096ull * 1024 * 1024, WSLCSDK::VhdType::Dynamic));

        auto gpuSession = WSLCSDK::Session(settings);
        gpuSession.Start();

        const auto debianTar = GetTestImagePath("debian:latest");
        gpuSession.LoadImageAsync(debianTar.wstring()).get();

        // Positive: /dev/dxg must be available with read/write permissions, and the dynamic linker must be configured to resolve
        // the WSL GPU libraries inside a GPU container.
        {
            auto procSettings = WSLCSDK::ProcessSettings();
            procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>(
                {L"/bin/sh",
                 L"-c",
                 L"test -c /dev/dxg && test -r /dev/dxg && test -w /dev/dxg && cat /etc/ld.so.conf.d/ld.wsl.conf"}));
            procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Stream);

            auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
            containerSettings.InitProcess(procSettings);
            containerSettings.EnableGpu(true);

            auto container = gpuSession.CreateContainer(containerSettings);
            auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

            StartContainerAndWaitForInitProcessExit(container);
            auto output = GetProcessOutput(container.InitProcess());

            VERIFY_ARE_EQUAL(output.StandardOutput, L"/usr/lib/wsl/lib\n");
        }

        gpuSession.Terminate();
    }

    WSLC_TEST_METHOD(OpenContainer)
    {
        constexpr auto c_containerName = L"wslc-winrt-open-test";

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.Name(c_containerName);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        const auto createdId = container.Id();

        // Positive: open by name — IDs must match.
        {
            auto opened = m_defaultSession.OpenContainer(c_containerName, WSLCSDK::ProcessOutputMode::Discard);
            VERIFY_ARE_EQUAL(opened.Id(), createdId);
        }

        // Positive: open by full 64-character ID.
        {
            auto opened = m_defaultSession.OpenContainer(createdId, WSLCSDK::ProcessOutputMode::Discard);
            VERIFY_ARE_EQUAL(opened.Id(), createdId);
        }

        // Positive: open by partial ID prefix (12 hex chars — standard short ID).
        {
            const auto shortId = winrt::hstring(std::wstring(createdId).substr(0, 12));
            auto opened = m_defaultSession.OpenContainer(shortId, WSLCSDK::ProcessOutputMode::Discard);
            VERIFY_ARE_EQUAL(opened.Id(), createdId);
        }

        // Negative: non-existent name must throw WSLC_E_CONTAINER_NOT_FOUND.
        VERIFY_THROWS_HR(m_defaultSession.OpenContainer(L"no-such-container", WSLCSDK::ProcessOutputMode::Discard), WSLC_E_CONTAINER_NOT_FOUND);

        // Negative: empty nameOrId must throw E_INVALIDARG.
        VERIFY_THROWS_HR(m_defaultSession.OpenContainer(L"", WSLCSDK::ProcessOutputMode::Discard), E_INVALIDARG);
    }

    WSLC_TEST_METHOD(OpenContainerInitProcess)
    {
        // Verify InitProcess() behaviour for an opened container:
        //  - Before Start(), InitProcess() succeeds but the underlying process handle is not yet
        //    attached, so methods that require a running process (Pid, State) throw.
        //  - After Start(), the handle is attached and the process is fully usable.
        constexpr auto c_containerName = L"wslc-winrt-open-initproc-test";

        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sleep", L"5"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);
        containerSettings.Name(c_containerName);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        auto opened = m_defaultSession.OpenContainer(c_containerName, WSLCSDK::ProcessOutputMode::Stream);

        // InitProcess() must succeed even before Start() (m_initProcess is always created for opened containers).
        auto initProcess = opened.InitProcess();

        // The process handle has not been attached yet — Pid() must throw.
        VERIFY_THROWS_HR(std::ignore = initProcess.Pid(), E_ILLEGAL_METHOD_CALL);

        // Start the opened container; the init process handle will be attached inside Start().
        opened.Start();

        // Now the init process handle is attached — Pid() must succeed and return a non-zero PID.
        VERIFY_IS_GREATER_THAN(initProcess.Pid(), 0u);

        opened.Stop(WSLCSDK::Signal::SIGKILL, TimeSpan::zero());
    }

    WSLC_TEST_METHOD(OpenContainerAndStartStreamMode)
    {
        // Verify that opening a container with ProcessOutputMode::Stream allows reading output
        // from the init process via GetOutputStream after Start().
        constexpr auto c_containerName = L"wslc-winrt-open-stream-test";

        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(
            winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"echo STDOUT && echo STDERR >&2"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);
        containerSettings.Name(c_containerName);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        auto opened = m_defaultSession.OpenContainer(c_containerName, WSLCSDK::ProcessOutputMode::Stream);

        StartContainerAndWaitForInitProcessExit(opened);
        auto output = GetProcessOutput(opened.InitProcess());

        VERIFY_ARE_EQUAL(output.ExitCode, 0u);
        VERIFY_ARE_EQUAL(output.StandardOutput, L"STDOUT\n");
        VERIFY_ARE_EQUAL(output.StandardError, L"STDERR\n");
    }

    WSLC_TEST_METHOD(OpenContainerAndStartEventMode)
    {
        // Verify that opening a container with ProcessOutputMode::Event delivers output via
        // OutputReceived / ErrorReceived events, and that Exited fires with the correct exit code.
        constexpr auto c_containerName = L"wslc-winrt-open-event-test";

        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(
            winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"echo EVENT_OUT && echo EVENT_ERR >&2"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);
        containerSettings.Name(c_containerName);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        auto opened = m_defaultSession.OpenContainer(c_containerName, WSLCSDK::ProcessOutputMode::Event);
        auto initProcess = opened.InitProcess();

        std::string stdoutAccum, stderrAccum;
        std::promise<int32_t> exitPromise;

        auto stdoutRevoker = initProcess.OutputReceived(winrt::auto_revoke, [&](winrt::array_view<const uint8_t> data) {
            stdoutAccum.append(reinterpret_cast<const char*>(data.data()), data.size());
        });

        auto stderrRevoker = initProcess.ErrorReceived(winrt::auto_revoke, [&](winrt::array_view<const uint8_t> data) {
            stderrAccum.append(reinterpret_cast<const char*>(data.data()), data.size());
        });

        auto exitRevoker = initProcess.Exited(winrt::auto_revoke, [&](int32_t exitCode) { exitPromise.set_value(exitCode); });

        opened.Start();

        auto exitFuture = exitPromise.get_future();
        VERIFY_ARE_EQUAL(exitFuture.wait_for(30s), std::future_status::ready);
        VERIFY_ARE_EQUAL(exitFuture.get(), 0);

        VERIFY_ARE_EQUAL(stdoutAccum, "EVENT_OUT\n");
        VERIFY_ARE_EQUAL(stderrAccum, "EVENT_ERR\n");
    }

    WSLC_TEST_METHOD(OpenContainerEventModeCloseDuringOutputCallback)
    {
        // Verify that closing a running Event-mode container does not destroy its init process
        // while an output callback is still executing on the IO thread.
        constexpr auto c_containerName = L"wslc-winrt-open-event-close-test";

        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"echo OUT && sleep 99"}));

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);
        containerSettings.Name(c_containerName);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        auto opened = m_defaultSession.OpenContainer(c_containerName, WSLCSDK::ProcessOutputMode::Event);

        struct DestructionSignal
        {
            HANDLE Event;
            ~DestructionSignal()
            {
                SetEvent(Event);
            }
        };

        wil::unique_event outputReceived{wil::EventOptions::ManualReset};
        wil::unique_event resumeCallback{wil::EventOptions::ManualReset};
        wil::unique_event processDestroyed{wil::EventOptions::ManualReset};

        // Release the container while the events are still alive.
        auto releaseOpened = wil::scope_exit([&]() {
            resumeCallback.SetEvent();
            opened = nullptr;
        });

        {
            auto initProcess = opened.InitProcess();

            initProcess.OutputReceived([&](winrt::array_view<const uint8_t>) {
                outputReceived.SetEvent();
                resumeCallback.wait(60 * 1000);
            });

            // The handler is only destroyed when the init process is destroyed.
            auto signal = std::make_shared<DestructionSignal>(processDestroyed.get());
            initProcess.Exited([signal](int32_t) {});
        }

        opened.Start();
        VERIFY_IS_TRUE(outputReceived.wait(30 * 1000));

        std::thread closeThread([&opened]() {
            auto coInit = wil::CoInitializeEx(COINIT_MULTITHREADED);
            opened.Close();
        });

        auto joinCloseThread = wil::scope_exit([&]() {
            resumeCallback.SetEvent();
            closeThread.join();
        });

        // The output callback is blocked, so the init process must remain alive.
        VERIFY_IS_FALSE(processDestroyed.wait(2 * 1000));

        joinCloseThread.reset();

        opened = nullptr;
        VERIFY_IS_TRUE(processDestroyed.wait(30 * 1000));
    }

    WSLC_TEST_METHOD(EventModeInitProcessAttachedBeforeOutputCallback)
    {
        // The first output can arrive while Start() is still running. The init process is the callback context,
        // so its handle must already be attached when the handler runs.
        std::atomic<HRESULT> stateHr{E_UNEXPECTED};
        std::atomic<bool> captured{false};
        wil::unique_event outputReceived{wil::EventOptions::ManualReset};

        auto procSettings = WSLCSDK::ProcessSettings();
        procSettings.CommandLine(winrt::single_threaded_vector<winrt::hstring>({L"/bin/sh", L"-c", L"echo OUT && sleep 99"}));
        procSettings.OutputMode(WSLCSDK::ProcessOutputMode::Event);

        auto containerSettings = WSLCSDK::ContainerSettings(L"debian:latest");
        containerSettings.InitProcess(procSettings);

        auto container = m_defaultSession.CreateContainer(containerSettings);
        auto cleanup = DELETE_CONTAINER_ON_SCOPE_EXIT(container);

        auto process = container.InitProcess();
        process.OutputReceived([&](winrt::array_view<const uint8_t>) {
            bool expected = false;
            if (!captured.compare_exchange_strong(expected, true))
            {
                return;
            }

            try
            {
                std::ignore = process.State();
                stateHr.store(S_OK);
            }
            catch (const winrt::hresult_error& e)
            {
                stateHr.store(e.code());
            }

            outputReceived.SetEvent();
        });

        container.Start();

        VERIFY_IS_TRUE(outputReceived.wait(30 * 1000));
        VERIFY_ARE_EQUAL(stateHr.load(), S_OK);
    }
};
