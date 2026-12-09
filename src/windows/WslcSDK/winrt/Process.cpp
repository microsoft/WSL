/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    Process.cpp

Abstract:

    This file contains the implementation of the WinRT wrapper for the WSLC SDK Process class.

--*/

#include "precomp.h"
#include "Process.h"
#include "Streams.h"
#include "Microsoft.WSL.Containers.Process.g.cpp"

namespace winrt::Microsoft::WSL::Containers::implementation {

namespace {

    // The process whose callback is running on this thread, if any.
    thread_local const Process* t_callbackProcess = nullptr;

    struct CallbackScope
    {
        explicit CallbackScope(const Process* process) noexcept : m_previous(std::exchange(t_callbackProcess, process))
        {
        }

        ~CallbackScope()
        {
            t_callbackProcess = m_previous;
        }

        CallbackScope(const CallbackScope&) = delete;
        CallbackScope& operator=(const CallbackScope&) = delete;

    private:
        const Process* m_previous;
    };

} // namespace

Process::Process(winrt::Microsoft::WSL::Containers::Container const& container, winrt::Microsoft::WSL::Containers::ProcessSettings const& settings) :
    Process(settings)
{
    m_container = container;
}

Process::Process(winrt::Microsoft::WSL::Containers::ProcessSettings const& settings) : m_settings(settings)
{
    if (m_settings)
    {
        m_outputMode = GetImplementation(m_settings)->OutputMode();

        // Materialize the settings now so they can no longer be changed once an Event mode process is created from them.
        if (m_outputMode == ProcessOutputMode::Event)
        {
            GetStructPointer(m_settings);
        }
    }
}

Process::Process(winrt::Microsoft::WSL::Containers::ProcessOutputMode outputMode) : m_outputMode(outputMode)
{
    // No ProcessSettings; used for opened-container paths where output mode is set independently.
    // For Event mode, callers are responsible for registering callbacks via
    // WslcSetContainerInitProcessIOCallbacks using the OutputCallback/ExitCallback statics.
}

void Process::StartWaitingForExit(Run& run)
{
    // Event mode receives exit notifications through the native callback.
    if (m_outputMode == ProcessOutputMode::Event)
    {
        return;
    }

    winrt::check_hresult(WslcGetProcessExitEvent(run.Handle.get(), run.ExitEvent.put()));
    run.ExitWait.reset(CreateThreadpoolWait(ExitWaitCallback, &run, nullptr));
    THROW_LAST_ERROR_IF(!run.ExitWait);
    SetThreadpoolWait(run.ExitWait.get(), run.ExitEvent.get(), nullptr);
}

void CALLBACK Process::ExitWaitCallback(PTP_CALLBACK_INSTANCE, PVOID context, PTP_WAIT, TP_WAIT_RESULT) noexcept
try
{
    // Use this run's handle, since the handler may restart the container and attach a new one.
    auto& run = *static_cast<Run*>(context);
    CallbackScope scope{run.Owner};

    int32_t exitCode{};
    THROW_IF_FAILED(WslcGetProcessExitCode(run.Handle.get(), &exitCode));
    run.Owner->m_exitedEvent(exitCode);
}
CATCH_LOG();

std::unique_ptr<Process::Run> Process::MakeRun(unique_wslc_process&& handle)
{
    auto run = std::make_unique<Run>();
    run->Owner = this;
    run->Handle = std::move(handle);
    return run;
}

void Process::AttachHandle(unique_wslc_process&& handle)
{
    auto run = MakeRun(std::move(handle));

    if (IsOnCallbackThread())
    {
        // Releasing would wait for this callback, or for another callback of this process that may be waiting for this one.
        if (m_run)
        {
            m_retiredRuns.emplace_back(std::move(m_run));
        }
    }
    else
    {
        std::erase_if(m_retiredRuns, [this](std::unique_ptr<Run>& retired) { return SUCCEEDED(ReleaseRun(retired)); });

        // Release waits for the previous run's callbacks, so keep it attached until then for handlers that query it.
        if (FAILED(ReleaseRun(m_run)))
        {
            m_retiredRuns.emplace_back(std::move(m_run));
        }
    }

    m_run = std::move(run);
    StartWaitingForExit(*m_run);
}

void Process::ReleaseRetiredRuns()
{
    ThrowIfOnCallbackThread();

    for (auto& retired : m_retiredRuns)
    {
        winrt::check_hresult(ReleaseRun(retired));
    }

    m_retiredRuns.clear();
}

HRESULT Process::ReleaseRun(std::unique_ptr<Run>& run) const noexcept
{
    if (!run)
    {
        return S_OK;
    }

    if (IsOnCallbackThread())
    {
        return HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE_STATE);
    }

    run->ExitWait.reset();

    if (run->Handle)
    {
        const auto hr = WslcReleaseProcess(run->Handle.get());
        if (FAILED(hr))
        {
            return hr;
        }

        std::ignore = run->Handle.release();
    }

    run.reset();
    return S_OK;
}

bool Process::IsOnCallbackThread() const noexcept
{
    return t_callbackProcess == this;
}

void Process::ThrowIfOnCallbackThread() const
{
    if (IsOnCallbackThread())
    {
        winrt::throw_hresult(HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE_STATE));
    }
}

WslcProcessCallbacks Process::GetEventCallbacks() const noexcept
{
    WslcProcessCallbacks callbacks{};
    callbacks.onStdOut = OutputCallback;
    callbacks.onStdErr = OutputCallback;
    callbacks.onExit = ExitCallback;
    return callbacks;
}

ProcessOutputMode Process::OutputMode()
{
    return m_outputMode;
}

void Process::Start()
{
    EnsureCanStart();

    // ProcessSettings can be shared by several processes, so callbacks are set on a per-process copy.
    // The copy references storage owned by m_settings, which is kept alive until the process is created.
    WslcProcessSettings settings = *GetStructPointer(m_settings);
    if (m_outputMode == ProcessOutputMode::Event)
    {
        auto callbacks = GetEventCallbacks();
        winrt::check_hresult(WslcSetProcessSettingsCallbacks(&settings, &callbacks, this));
    }

    auto run = MakeRun();
    wil::unique_cotaskmem_string errorMessage;
    auto hr = WslcCreateContainerProcess(GetHandle(m_container), &settings, run->Handle.put(), errorMessage.put());
    THROW_MSG_IF_FAILED(hr, errorMessage);

    m_run = std::move(run);
    m_container = nullptr;
    m_settings = nullptr;

    StartWaitingForExit(*m_run);
}

void Process::EnsureStarted() const
{
    if (!m_run)
    {
        throw winrt::hresult_illegal_method_call(L"Process has not been started");
    }
}

void Process::EnsureNotStarted() const
{
    if (m_run)
    {
        throw winrt::hresult_illegal_method_call(L"Process has already been started");
    }
}

void Process::EnsureCanStart() const
{
    EnsureNotStarted();

    if (!m_container)
    {
        throw winrt::hresult_illegal_method_call(L"Start() cannot be called on the init process, it is started by the container");
    }

    auto cmdLine = GetImplementation(m_settings)->CommandLine();
    if (!cmdLine || cmdLine.Size() == 0)
    {
        throw winrt::hresult_invalid_argument(L"Process requires a non-empty CommandLine to start");
    }
}

uint32_t Process::Pid()
{
    uint32_t pid;
    winrt::check_hresult(WslcGetProcessPid(ToHandle(), &pid));
    return pid;
}

winrt::Microsoft::WSL::Containers::ProcessState Process::State()
{
    WslcProcessState state;
    winrt::check_hresult(WslcGetProcessState(ToHandle(), &state));
    return static_cast<winrt::Microsoft::WSL::Containers::ProcessState>(state);
}

int32_t Process::ExitCode()
{
    int32_t exitCode;
    winrt::check_hresult(WslcGetProcessExitCode(ToHandle(), &exitCode));
    return exitCode;
}

void Process::Signal(winrt::Microsoft::WSL::Containers::Signal const& signal)
{
    winrt::check_hresult(WslcSignalProcess(ToHandle(), static_cast<WslcSignal>(signal)));
}

winrt::Windows::Storage::Streams::IInputStream Process::GetOutputStream(winrt::Microsoft::WSL::Containers::ProcessOutputHandle const& outputHandle)
{
    if (m_outputMode != ProcessOutputMode::Stream)
    {
        throw winrt::hresult_illegal_method_call(L"GetOutputStream requires OutputMode::Stream");
    }

    wil::unique_handle handle;
    winrt::check_hresult(WslcGetProcessIOHandle(ToHandle(), static_cast<WslcProcessIOHandle>(outputHandle), handle.put()));
    return winrt::make<IOHandleInputStream>(std::move(handle));
}

winrt::Windows::Storage::Streams::IOutputStream Process::GetInputStream()
{
    wil::unique_handle handle;
    winrt::check_hresult(WslcGetProcessIOHandle(ToHandle(), WSLC_PROCESS_IO_HANDLE_STDIN, handle.put()));
    return winrt::make<IOHandleOutputStream>(std::move(handle));
}

winrt::event_token Process::OutputReceived(winrt::Microsoft::WSL::Containers::ProcessOutputHandler const& handler)
{
    if (m_outputMode != ProcessOutputMode::Event)
    {
        throw winrt::hresult_illegal_method_call(L"OutputReceived requires OutputMode::Event");
    }

    return m_outputReceivedEvent.add(handler);
}

void Process::OutputReceived(winrt::event_token const& token) noexcept
{
    m_outputReceivedEvent.remove(token);
}

winrt::event_token Process::ErrorReceived(winrt::Microsoft::WSL::Containers::ProcessOutputHandler const& handler)
{
    if (m_outputMode != ProcessOutputMode::Event)
    {
        throw winrt::hresult_illegal_method_call(L"ErrorReceived requires OutputMode::Event");
    }

    return m_errorReceivedEvent.add(handler);
}

void Process::ErrorReceived(winrt::event_token const& token) noexcept
{
    m_errorReceivedEvent.remove(token);
}

winrt::event_token Process::Exited(winrt::Microsoft::WSL::Containers::ProcessExitHandler const& handler)
{
    return m_exitedEvent.add(handler);
}

void Process::Exited(winrt::event_token const& token) noexcept
{
    m_exitedEvent.remove(token);
}

void CALLBACK Process::OutputCallback(WslcProcessIOHandle ioHandle, _In_reads_bytes_(dataBytes) const BYTE* data, _In_ uint32_t dataBytes, _In_opt_ PVOID context) noexcept
{
    try
    {
        auto process = static_cast<Process*>(context);
        CallbackScope scope{process};

        auto& outputEvent = (ioHandle == WSLC_PROCESS_IO_HANDLE_STDOUT) ? process->m_outputReceivedEvent : process->m_errorReceivedEvent;
        winrt::array_view<const uint8_t> buffer{data, dataBytes};
        outputEvent(buffer);
    }
    CATCH_LOG();
}

void CALLBACK Process::ExitCallback(INT32 exitCode, _In_opt_ PVOID context) noexcept
{
    try
    {
        auto process = static_cast<Process*>(context);
        CallbackScope scope{process};
        process->m_exitedEvent(exitCode);
    }
    CATCH_LOG();
}

WslcProcess Process::ToHandle()
{
    EnsureStarted();
    return m_run->Handle.get();
}

void Process::Close()
{
    // Releasing waits for the callbacks of every run, which can't be done from one of them.
    ThrowIfOnCallbackThread();

    // EnsureStarted() rejects native operations after a successful release clears the run.
    ReleaseRetiredRuns();
    winrt::check_hresult(ReleaseRun(m_run));
}

void Process::final_release(std::unique_ptr<Process> self) noexcept
{
    // Clean up when the last reference is released, including clients that omit Close().
    try
    {
        self->Close();
        return;
    }
    catch (winrt::hresult_error const& error)
    {
        FAIL_FAST_HR_IF(static_cast<HRESULT>(error.code()), error.code() != HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE_STATE));
    }

    // Defer cleanup to a worker that can wait for the IO callback to return.
    ReleaseOnBackgroundThread(std::move(self));
}

} // namespace winrt::Microsoft::WSL::Containers::implementation
