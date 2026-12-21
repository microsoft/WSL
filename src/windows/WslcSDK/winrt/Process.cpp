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
} // namespace

struct Process::DeferredProcessRelease
{
    // The IO callback of the handle uses the wrapper as its context, so keep the wrapper alive until releasing the handle has
    // waited for that callback to return.
    winrt::com_ptr<Process> Owner;
    std::shared_ptr<UniqueProcessHandle> Handle;

    void Close()
    {
        Handle.reset();
        Owner->DeferredReleaseCompleted();
        Owner = nullptr;
    }
};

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

void Process::StartWaitingForExit(std::shared_ptr<UniqueProcessHandle> process)
{
    // Event mode receives exit notifications through the native callback.
    if (m_outputMode == ProcessOutputMode::Event)
    {
        return;
    }

    auto wait = StartWaitingForExitAsync(std::move(process));

    // Declared before the lock so that completed waits, which can own the handle of a previous run, are released outside of it.
    std::vector<winrt::Windows::Foundation::IAsyncAction> completedWaits;
    auto lock = m_exitWaitsLock.lock_exclusive();
    auto completed = std::ranges::partition(
        m_exitWaits, [](const auto& exitWait) { return exitWait.Status() == winrt::Windows::Foundation::AsyncStatus::Started; });
    completedWaits.assign(std::make_move_iterator(completed.begin()), std::make_move_iterator(completed.end()));
    m_exitWaits.erase(completed.begin(), completed.end());
    m_exitWaits.push_back(std::move(wait));
}

void Process::CancelExitWaits()
{
    std::vector<winrt::Windows::Foundation::IAsyncAction> exitWaits;
    {
        auto lock = m_exitWaitsLock.lock_exclusive();
        exitWaits.swap(m_exitWaits);
    }

    for (auto& wait : exitWaits)
    {
        wait.Cancel();
    }
}

winrt::Windows::Foundation::IAsyncAction Process::StartWaitingForExitAsync(std::shared_ptr<UniqueProcessHandle> process)
{
    wil::unique_handle exitEventHandle;
    winrt::check_hresult(WslcGetProcessExitEvent(process->get(), exitEventHandle.put()));

    // Allow the wait to be cancelled even if suspended for resume_on_signal.
    auto cancellation = co_await winrt::get_cancellation_token();
    cancellation.enable_propagation();

    auto weak_this = get_weak();

    // resume_on_signal completes inline when the process has already exited. Always raise Exited from a worker so that a handler
    // restarting the container can't recursively raise Exited before its Start() returns.
    co_await winrt::resume_background();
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
    UniqueProcessHandle uniqueHandle{handle};
    auto process = std::make_shared<UniqueProcessHandle>(std::move(uniqueHandle));

    // A restarted container has a new init process, which replaces the handle of the previous run.
    std::shared_ptr<UniqueProcessHandle> previous;
    {
        auto lock = m_processLock.lock_exclusive();
        previous = std::exchange(m_process, process);
    }

    ReleaseProcessHandle(std::move(previous));
    StartWaitingForExit(std::move(process));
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

    {
        auto lock = m_deferredReleaseLock.lock_exclusive();
        if (m_pendingDeferredReleases++ == 0)
        {
            m_deferredReleasesCompleted.ResetEvent();
        }
    }

    ReleaseOnBackgroundThread(std::move(deferred));
}

void Process::DeferredReleaseCompleted() noexcept
{
    auto lock = m_deferredReleaseLock.lock_exclusive();
    WI_ASSERT(m_pendingDeferredReleases > 0);
    if (--m_pendingDeferredReleases == 0)
    {
        m_deferredReleasesCompleted.SetEvent();
    }
}

void Process::WaitForDeferredReleases() const noexcept
{
    m_deferredReleasesCompleted.wait();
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
    // Write the handle straight into the published holder, since the IO callbacks are activated, and can use it, before the
    // call returns.
    auto process = std::make_shared<UniqueProcessHandle>();
    {
        auto lock = m_processLock.lock_exclusive();
        EnsureCanStart();
        m_process = process;
    }

    auto resetOnFailure = wil::scope_exit([this]() {
        auto lock = m_processLock.lock_exclusive();
        m_process.reset();
    });

    // ProcessSettings can be shared by several processes, so callbacks are set on a per-process copy.
    // The copy references storage owned by m_settings, which is kept alive until the process is created.
    WslcProcessSettings settings = *GetStructPointer(m_settings);
    if (m_outputMode == ProcessOutputMode::Event)
    {
        auto callbacks = GetEventCallbacks();
        winrt::check_hresult(WslcSetProcessSettingsCallbacks(&settings, &callbacks, this));
    }

    wil::unique_cotaskmem_string errorMessage;
    auto hr = WslcCreateContainerProcess(GetHandle(m_container), &settings, process->put(), errorMessage.put());
    THROW_MSG_IF_FAILED(hr, errorMessage);
    resetOnFailure.release();

    m_container = nullptr;
    m_settings = nullptr;

    StartWaitingForExit(std::move(process));
}

void Process::EnsureStarted() const
{
    if (!m_process || !*m_process)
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
    WithProcessHandle([&](WslcProcess process) { winrt::check_hresult(WslcGetProcessPid(process, &pid)); });
    return pid;
}

winrt::Microsoft::WSL::Containers::ProcessState Process::State()
{
    WslcProcessState state;
    WithProcessHandle([&](WslcProcess process) { winrt::check_hresult(WslcGetProcessState(process, &state)); });
    return static_cast<winrt::Microsoft::WSL::Containers::ProcessState>(state);
}

int32_t Process::ExitCode()
{
    int32_t exitCode;
    WithProcessHandle([&](WslcProcess process) { winrt::check_hresult(WslcGetProcessExitCode(process, &exitCode)); });
    return exitCode;
}

void Process::Signal(winrt::Microsoft::WSL::Containers::Signal const& signal)
{
    WithProcessHandle(
        [&](WslcProcess process) { winrt::check_hresult(WslcSignalProcess(process, static_cast<WslcSignal>(signal))); });
}

winrt::Windows::Storage::Streams::IInputStream Process::GetOutputStream(winrt::Microsoft::WSL::Containers::ProcessOutputHandle const& outputHandle)
{
    if (m_outputMode != ProcessOutputMode::Stream)
    {
        throw winrt::hresult_illegal_method_call(L"GetOutputStream requires OutputMode::Stream");
    }

    wil::unique_handle handle;
    WithProcessHandle([&](WslcProcess process) {
        winrt::check_hresult(WslcGetProcessIOHandle(process, static_cast<WslcProcessIOHandle>(outputHandle), handle.put()));
    });
    return winrt::make<IOHandleInputStream>(std::move(handle));
}

winrt::Windows::Storage::Streams::IOutputStream Process::GetInputStream()
{
    wil::unique_handle handle;
    WithProcessHandle([&](WslcProcess process) {
        winrt::check_hresult(WslcGetProcessIOHandle(process, WSLC_PROCESS_IO_HANDLE_STDIN, handle.put()));
    });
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
    auto lock = m_processLock.lock_shared();
    EnsureStarted();
    return m_process->get();
}

void Process::Close()
{
    CancelExitWaits();

    std::shared_ptr<UniqueProcessHandle> process;
    {
        auto lock = m_processLock.lock_shared();
        process = m_process;
    }

    // Only Event mode handles have IO callbacks, and releasing one waits for its callback to return.
    if (m_outputMode != ProcessOutputMode::Event)
    {
        auto lock = m_processLock.lock_exclusive();
        m_process.reset();
        return;
    }

    if (IsInIOCallback())
    {
        if (process)
        {
            throw winrt::hresult_error(HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE_STATE));
        }

        return;
    }

    // The handle stays published during the release, since the IO callbacks it waits for can still use it.
    // EnsureStarted() rejects native operations after a successful release clears the process handle.
    if (process)
    {
        winrt::check_hresult(WslcReleaseProcess(process->get()));
        std::ignore = process->release();

        auto lock = m_processLock.lock_exclusive();
        if (m_process == process)
        {
            m_process.reset();
        }
    }

    // The callbacks of previous runs can still be running until the release of their handles completes.
    WaitForDeferredReleases();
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
