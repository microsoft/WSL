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

void Process::StartWaitingForExit()
{
    // Event mode receives exit notifications through the native callback.
    if (m_outputMode == ProcessOutputMode::Event)
    {
        return;
    }

    m_waitForExitAction = StartWaitingForExitAsync();
}

winrt::Windows::Foundation::IAsyncAction Process::StartWaitingForExitAsync()
{
    wil::unique_handle exitEventHandle;
    winrt::check_hresult(WslcGetProcessExitEvent(ToHandle(), exitEventHandle.put()));

    // Allow the wait to be cancelled even if suspended for resume_on_signal.
    auto cancellation = co_await winrt::get_cancellation_token();
    cancellation.enable_propagation();

    auto weak_this = get_weak();
    co_await winrt::resume_on_signal(exitEventHandle.get());

    try
    {
        if (auto strong_this = weak_this.get())
        {
            strong_this->m_exitedEvent(strong_this->ExitCode());
        }
    }
    CATCH_LOG();
}

void Process::StopWaitingForExit()
{
    if (m_waitForExitAction)
    {
        m_waitForExitAction.Cancel();
        m_waitForExitAction = nullptr;
    }
}

void Process::AttachHandle(unique_wslc_process&& handle)
{
    StopWaitingForExit();

    // A handle can't be released from its own IO callback thread, for example when the container is restarted from an
    // Exited handler. Such handles are kept until a later attempt succeeds.
    std::erase_if(m_retiredProcesses, [](unique_wslc_process& retired) { return SUCCEEDED(ReleaseHandle(retired)); });

    // Release waits for the previous run's callbacks, so keep its handle attached until then for handlers that query it.
    if (FAILED(ReleaseHandle(m_process)))
    {
        m_retiredProcesses.emplace_back(std::move(m_process));
    }

    m_process = std::move(handle);
    StartWaitingForExit();
}

void Process::ReleaseRetiredHandles()
{
    for (auto& retired : m_retiredProcesses)
    {
        winrt::check_hresult(ReleaseHandle(retired));
    }

    m_retiredProcesses.clear();
}

HRESULT Process::ReleaseHandle(unique_wslc_process& handle) noexcept
{
    if (handle)
    {
        const auto hr = WslcReleaseProcess(handle.get());
        if (FAILED(hr))
        {
            return hr;
        }

        std::ignore = handle.release();
    }

    return S_OK;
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

    wil::unique_cotaskmem_string errorMessage;
    auto hr = WslcCreateContainerProcess(GetHandle(m_container), &settings, m_process.put(), errorMessage.put());
    THROW_MSG_IF_FAILED(hr, errorMessage);

    m_container = nullptr;
    m_settings = nullptr;

    StartWaitingForExit();
}

void Process::EnsureStarted() const
{
    if (!m_process)
    {
        throw winrt::hresult_illegal_method_call(L"Process has not been started");
    }
}

void Process::EnsureNotStarted() const
{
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
    EnsureStarted();
    return m_process.get();
}

void Process::Close()
{
    StopWaitingForExit();

    // EnsureStarted() rejects native operations after a successful release clears the process handle.
    ReleaseRetiredHandles();
    winrt::check_hresult(ReleaseHandle(m_process));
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
