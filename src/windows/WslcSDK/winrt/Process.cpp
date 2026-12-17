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
    GUID GetCurrentLogicalThreadIdNoThrow() noexcept
    {
        GUID logicalThreadId{};
        LOG_IF_FAILED(CoGetCurrentLogicalThreadId(&logicalThreadId));
        return logicalThreadId;
    }

    struct DeferredProcessRelease
    {
        // The IO callback of the handle uses the wrapper as its context, so keep the wrapper alive until releasing the handle has
        // waited for that callback to return.
        winrt::com_ptr<Process> Owner;
        std::shared_ptr<UniqueProcessHandle> Handle;

        void Close()
        {
            Handle.reset();
            Owner = nullptr;
        }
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

void Process::StartWaitingForExit()
{
    // Event mode receives exit notifications through the native callback.
    if (m_outputMode == ProcessOutputMode::Event)
    {
        return;
    }

    std::erase_if(m_exitWaits, [](const auto& wait) { return wait.Status() != winrt::Windows::Foundation::AsyncStatus::Started; });
    m_exitWaits.push_back(StartWaitingForExitAsync(m_process));
}

winrt::Windows::Foundation::IAsyncAction Process::StartWaitingForExitAsync(std::shared_ptr<UniqueProcessHandle> process)
{
    wil::unique_handle exitEventHandle;
    winrt::check_hresult(WslcGetProcessExitEvent(process->get(), exitEventHandle.put()));

    // Allow the wait to be cancelled even if suspended for resume_on_signal.
    auto cancellation = co_await winrt::get_cancellation_token();
    cancellation.enable_propagation();

    auto weak_this = get_weak();
    co_await winrt::resume_on_signal(exitEventHandle.get());

    try
    {
        // Use the handle of the run this wait belongs to, since a restart can replace m_process at any time.
        int32_t exitCode{};
        winrt::check_hresult(WslcGetProcessExitCode(process->get(), &exitCode));

        if (auto strong_this = weak_this.get())
        {
            strong_this->m_exitedEvent(exitCode);
        }
    }
    CATCH_LOG();
}

void Process::AttachHandle(WslcProcess handle)
{
    UniqueProcessHandle process{handle};

    // A restarted container has a new init process, which replaces the handle of the previous run.
    ReleaseProcessHandle(std::exchange(m_process, std::make_shared<UniqueProcessHandle>(std::move(process))));
    StartWaitingForExit();
}

void Process::ReleaseProcessHandle(std::shared_ptr<UniqueProcessHandle> process)
{
    // Only Event mode handles have IO callbacks that can block a release. Other handles may be shared with the exit wait of
    // their run, which releases the handle if it is the last owner.
    if (!process || m_outputMode != ProcessOutputMode::Event)
    {
        return;
    }

    // Releasing the handle waits for its IO callback, so it can't be done by the callback or by a thread serving a
    // synchronous COM call made from the callback.
    if (!IsInIOCallback())
    {
        const auto hr = WslcReleaseProcess(process->get());
        if (hr != HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE_STATE))
        {
            winrt::check_hresult(hr);
            std::ignore = process->release();
            return;
        }
    }

    auto deferred = std::make_unique<DeferredProcessRelease>();
    deferred->Owner = get_strong();
    deferred->Handle = std::move(process);
    ReleaseOnBackgroundThread(std::move(deferred));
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
    UniqueProcessHandle process;
    auto hr = WslcCreateContainerProcess(GetHandle(m_container), &settings, process.put(), errorMessage.put());
    THROW_MSG_IF_FAILED(hr, errorMessage);

    m_process = std::make_shared<UniqueProcessHandle>(std::move(process));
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
        process->EnterIOCallback();
        auto leaveIOCallback = wil::scope_exit([process]() { process->LeaveIOCallback(); });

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
        process->EnterIOCallback();
        auto leaveIOCallback = wil::scope_exit([process]() { process->LeaveIOCallback(); });

        process->m_exitedEvent(exitCode);
    }
    CATCH_LOG();
}

void Process::EnterIOCallback()
{
    const IOCallbackContext callback{GetCurrentThreadId(), GetCurrentLogicalThreadIdNoThrow()};

    auto lock = m_ioCallbackLock.lock_exclusive();
    m_ioCallbacks.push_back(callback);
}

void Process::LeaveIOCallback() noexcept
{
    auto lock = m_ioCallbackLock.lock_exclusive();
    const auto callback = std::ranges::find(m_ioCallbacks, GetCurrentThreadId(), &IOCallbackContext::ThreadId);
    WI_ASSERT(callback != m_ioCallbacks.end());
    if (callback != m_ioCallbacks.end())
    {
        m_ioCallbacks.erase(callback);
    }
}

bool Process::IsInIOCallback() const
{
    const auto threadId = GetCurrentThreadId();
    const auto logicalThreadId = GetCurrentLogicalThreadIdNoThrow();

    auto lock = m_ioCallbackLock.lock_shared();
    return std::ranges::any_of(m_ioCallbacks, [&](const IOCallbackContext& callback) {
        return callback.ThreadId == threadId ||
               (!IsEqualGUID(logicalThreadId, GUID_NULL) && IsEqualGUID(callback.LogicalThreadId, logicalThreadId));
    });
}

WslcProcess Process::ToHandle()
{
    EnsureStarted();
    return m_process->get();
}

void Process::Close()
{
    for (auto& wait : m_exitWaits)
    {
        wait.Cancel();
    }

    // EnsureStarted() rejects native operations after a successful release clears the process handle.
    if (m_process)
    {
        // Only Event mode handles have IO callbacks, and releasing one waits for its callback to return.
        if (m_outputMode == ProcessOutputMode::Event)
        {
            if (IsInIOCallback())
            {
                throw winrt::hresult_error(HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE_STATE));
            }

            winrt::check_hresult(WslcReleaseProcess(m_process->get()));
            std::ignore = m_process->release();
        }

        m_process.reset();
    }

    m_exitWaits.clear();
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
