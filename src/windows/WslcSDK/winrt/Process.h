/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    Process.h

Abstract:

    This file contains the definition of the WinRT wrapper for the WSLC SDK Process class.
--*/

#pragma once
#include "Microsoft.WSL.Containers.Process.g.h"
#include "Helpers.h"

namespace winrt::Microsoft::WSL::Containers::implementation {

using UniqueProcessHandle = wil::unique_any<WslcProcess, decltype(&WslcReleaseProcess), &WslcReleaseProcess>;

struct Process : ProcessT<Process>
{
    Process() = default;
    Process(winrt::Microsoft::WSL::Containers::ProcessSettings const& settings); // For the init process
    Process(winrt::Microsoft::WSL::Containers::Container const& container, winrt::Microsoft::WSL::Containers::ProcessSettings const& settings);
    // Package-internal: creates a Process with a fixed output mode but no ProcessSettings struct.
    // Used for containers opened via OpenContainer (SetInitProcessOutputMode and InitProcess lazy-fetch paths).
    explicit Process(winrt::Microsoft::WSL::Containers::ProcessOutputMode outputMode);

    void Start();
    uint32_t Pid();
    winrt::Microsoft::WSL::Containers::ProcessState State();
    int32_t ExitCode();
    void Signal(winrt::Microsoft::WSL::Containers::Signal const& signal);
    winrt::Windows::Storage::Streams::IInputStream GetOutputStream(winrt::Microsoft::WSL::Containers::ProcessOutputHandle const& outputHandle);
    winrt::Windows::Storage::Streams::IOutputStream GetInputStream();
    winrt::event_token OutputReceived(winrt::Microsoft::WSL::Containers::ProcessOutputHandler const& handler);
    void OutputReceived(winrt::event_token const& token) noexcept;
    winrt::event_token ErrorReceived(winrt::Microsoft::WSL::Containers::ProcessOutputHandler const& handler);
    void ErrorReceived(winrt::event_token const& token) noexcept;
    winrt::event_token Exited(winrt::Microsoft::WSL::Containers::ProcessExitHandler const& handler);
    void Exited(winrt::event_token const& token) noexcept;

    void Close();
    static void final_release(std::unique_ptr<Process> self) noexcept;

    WslcProcess ToHandle();
    ProcessOutputMode OutputMode();
    void AttachHandle(WslcProcess handle);
    // Returns the WslcProcessCallbacks struct pointing to the static callbacks with 'this' as context.
    // Only meaningful when OutputMode is Event; the callbacks fire into m_outputReceivedEvent etc.
    WslcProcessCallbacks GetEventCallbacks() const noexcept;
    // True on a thread running an IO callback, or serving a synchronous COM call made from one.
    bool IsInIOCallback() const;
    // Waits for the callbacks of previous runs, whose handles are released on a worker, to return.
    void WaitForDeferredReleases() const noexcept;

private:
    void EnsureStarted() const;
    void EnsureNotStarted() const;
    void EnsureCanStart() const;

    // Holding the lock keeps a restart or Close() from releasing the handle during the call. Native releases wait for the IO
    // callbacks, which can call these operations, so they are done outside of it.
    template <typename TFunc>
    auto WithProcessHandle(TFunc&& func)
    {
        auto lock = m_processLock.lock_shared();
        EnsureStarted();
        return func(m_process->get());
    }

    void StartWaitingForExit(std::shared_ptr<UniqueProcessHandle> process);
    winrt::Windows::Foundation::IAsyncAction StartWaitingForExitAsync(std::shared_ptr<UniqueProcessHandle> process);
    void CancelExitWaits();
    void ReleaseProcessHandle(std::shared_ptr<UniqueProcessHandle> process);

    struct DeferredProcessRelease;
    void DeferredReleaseCompleted() noexcept;

    struct IOCallbackContext
    {
        DWORD ThreadId;
        GUID LogicalThreadId;
    };

    void EnterIOCallback();
    void LeaveIOCallback() noexcept;

    static void CALLBACK OutputCallback(
        WslcProcessIOHandle ioHandle, _In_reads_bytes_(dataBytes) const BYTE* data, _In_ uint32_t dataBytes, _In_opt_ PVOID context) noexcept;
    static void CALLBACK ExitCallback(INT32 exitCode, _In_opt_ PVOID context) noexcept;

    // Only kept until Start() is called
    winrt::Microsoft::WSL::Containers::Container m_container{nullptr};
    winrt::Microsoft::WSL::Containers::ProcessSettings m_settings{nullptr};

    winrt::Microsoft::WSL::Containers::ProcessOutputMode m_outputMode{winrt::Microsoft::WSL::Containers::ProcessOutputMode::Discard};

    // One wait per run: the wait of a previous run keeps going after a restart so that its Exited event is still raised.
    // An Exited handler can restart the container from a worker thread, which registers a new wait concurrently.
    wil::srwlock m_exitWaitsLock;
    _Guarded_by_(m_exitWaitsLock) std::vector<winrt::Windows::Foundation::IAsyncAction> m_exitWaits;

    // For output mode Event
    winrt::event<winrt::Microsoft::WSL::Containers::ProcessOutputHandler> m_outputReceivedEvent;
    winrt::event<winrt::Microsoft::WSL::Containers::ProcessOutputHandler> m_errorReceivedEvent;
    winrt::event<winrt::Microsoft::WSL::Containers::ProcessExitHandler> m_exitedEvent;

    // Threads running an IO callback, and the logical threads of synchronous COM calls they make.
    mutable wil::srwlock m_ioCallbackLock;
    _Guarded_by_(m_ioCallbackLock) std::vector<IOCallbackContext> m_ioCallbacks;

    // Handles of previous runs being released on a worker, whose callbacks can still be running. Close() waits for them.
    wil::srwlock m_deferredReleaseLock;
    _Guarded_by_(m_deferredReleaseLock) uint32_t m_pendingDeferredReleases { 0 };
    wil::unique_event m_deferredReleasesCompleted{wil::EventOptions::ManualReset | wil::EventOptions::Signaled};

    // Releasing the process handle will disconnect the callbacks.
    // Keep this at the end so that it is released first, ensuring the events aren't destroyed while they may still be signaled.
    // The exit wait of a run shares the handle of that run, so the handle outlives its replacement by a restart.
    // A restart can replace the handle while callbacks of the previous run use it.
    mutable wil::srwlock m_processLock;
    _Guarded_by_(m_processLock) std::shared_ptr<UniqueProcessHandle> m_process;
};

} // namespace winrt::Microsoft::WSL::Containers::implementation

DEFINE_TYPE_HELPERS(Process);
