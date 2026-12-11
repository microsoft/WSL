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

void Process::StartWaitingForExit(std::shared_ptr<unique_wslc_process> process)
{
    // Event mode receives exit notifications through the native callback.
    if (m_outputMode == ProcessOutputMode::Event)
    {
        return;
    }

    auto action = StartWaitingForExitAsync(process);

    // The Exited handler can restart the container before the wait is published, so only publish the current run's wait.
    auto lock = m_lock.lock_exclusive();
    if (m_process == process)
    {
        m_waitForExitAction = std::move(action);
    }
}

winrt::Windows::Foundation::IAsyncAction Process::StartWaitingForExitAsync(std::shared_ptr<unique_wslc_process> process)
{
    // Uses its own run's handle, which stays valid if the container is restarted before the exit is reported.
    wil::unique_handle exitEventHandle;
    winrt::check_hresult(WslcGetProcessExitEvent(process->get(), exitEventHandle.put()));

    // Allow the wait to be cancelled even if suspended for resume_on_signal.
    auto cancellation = co_await winrt::get_cancellation_token();
    cancellation.enable_propagation();

    auto weak_this = get_weak();

    // resume_on_signal completes inline if the process has already exited, which would raise Exited on the caller's thread.
    co_await winrt::resume_background();
    co_await winrt::resume_on_signal(exitEventHandle.get());

    try
    {
        if (auto strong_this = weak_this.get())
        {
            int32_t exitCode{};
            winrt::check_hresult(WslcGetProcessExitCode(process->get(), &exitCode));
            strong_this->m_exitedEvent(exitCode);
        }
    }
    CATCH_LOG();
}

void Process::AttachHandle(WslcProcess handle)
{
    unique_wslc_process owned{handle};
    auto process = std::make_shared<unique_wslc_process>(std::move(owned));

    // A query or exit wait of a previous container run can still be using the previous handle, so it is released when the
    // last reference goes away. Init process handles don't own the IO callbacks, so releasing them never waits.
    std::shared_ptr<unique_wslc_process> previous;
    {
        auto lock = m_lock.lock_exclusive();
        previous = std::exchange(m_process, process);
    }

    StartWaitingForExit(std::move(process));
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

    // The handle is written before the IO callbacks are activated, so publish its storage first for the callbacks to use.
    auto process = std::make_shared<unique_wslc_process>();
    {
        auto lock = m_lock.lock_exclusive();
        m_process = process;
    }

    wil::unique_cotaskmem_string errorMessage;
    auto hr = WslcCreateContainerProcess(GetHandle(m_container), &settings, process->put(), errorMessage.put());
    if (FAILED(hr))
    {
        auto lock = m_lock.lock_exclusive();
        m_process.reset();
    }

    THROW_MSG_IF_FAILED(hr, errorMessage);

    m_container = nullptr;
    m_settings = nullptr;

    StartWaitingForExit(std::move(process));
}

void Process::EnsureNotStarted() const
{
    auto lock = m_lock.lock_shared();
    if (m_process)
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
    winrt::check_hresult(CallProcess(WslcGetProcessPid, &pid));
    return pid;
}

winrt::Microsoft::WSL::Containers::ProcessState Process::State()
{
    WslcProcessState state;
    winrt::check_hresult(CallProcess(WslcGetProcessState, &state));
    return static_cast<winrt::Microsoft::WSL::Containers::ProcessState>(state);
}

int32_t Process::ExitCode()
{
    int32_t exitCode;
    winrt::check_hresult(CallProcess(WslcGetProcessExitCode, &exitCode));
    return exitCode;
}

void Process::Signal(winrt::Microsoft::WSL::Containers::Signal const& signal)
{
    winrt::check_hresult(CallProcess(WslcSignalProcess, static_cast<WslcSignal>(signal)));
}

winrt::Windows::Storage::Streams::IInputStream Process::GetOutputStream(winrt::Microsoft::WSL::Containers::ProcessOutputHandle const& outputHandle)
{
    if (m_outputMode != ProcessOutputMode::Stream)
    {
        throw winrt::hresult_illegal_method_call(L"GetOutputStream requires OutputMode::Stream");
    }

    wil::unique_handle handle;
    winrt::check_hresult(CallProcess(WslcGetProcessIOHandle, static_cast<WslcProcessIOHandle>(outputHandle), handle.put()));
    return winrt::make<IOHandleInputStream>(std::move(handle));
}

winrt::Windows::Storage::Streams::IOutputStream Process::GetInputStream()
{
    wil::unique_handle handle;
    winrt::check_hresult(CallProcess(WslcGetProcessIOHandle, WSLC_PROCESS_IO_HANDLE_STDIN, handle.put()));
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
        process->m_exitedEvent(exitCode);
    }
    CATCH_LOG();
}

WslcProcess Process::ToHandle()
{
    WslcProcess handle{};
    winrt::check_hresult(CallProcess([&](WslcProcess process) {
        handle = process;
        return S_OK;
    }));

    return handle;
}

void Process::Close()
{
    // Acquiring the lock exclusively waits for in-flight queries, and later queries see the detached process as not started.
    std::shared_ptr<unique_wslc_process> process;
    winrt::Windows::Foundation::IAsyncAction waitForExitAction;
    {
        auto lock = m_lock.lock_exclusive();
        process = std::exchange(m_process, {});
        waitForExitAction = std::exchange(m_waitForExitAction, nullptr);
    }

    if (waitForExitAction)
    {
        waitForExitAction.Cancel();
    }

    // Release Event mode handles here, so that Close() waits for the IO callbacks of processes that own them. Other handles
    // can still be used by the exit wait, which releases them when it completes.
    if (process && *process && m_outputMode == ProcessOutputMode::Event)
    {
        const auto hr = WslcReleaseProcess(process->get());
        if (FAILED(hr))
        {
            // Keep the handle so that it can be released later from another thread.
            auto lock = m_lock.lock_exclusive();
            m_process = std::move(process);
            winrt::throw_hresult(hr);
        }

        std::ignore = process->release();
    }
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
