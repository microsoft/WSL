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

private:
    friend struct ProcessExitWaitTestAccess;

    void EnsureStarted() const;
    void EnsureNotStarted() const;
    void EnsureCanStart() const;

    void StartWaitingForExit();
    void ReleaseHandle();
    static void CALLBACK OnExitSignaled(PTP_CALLBACK_INSTANCE instance, void* context, PTP_WAIT wait, TP_WAIT_RESULT result) noexcept;

    static void CALLBACK OutputCallback(
        WslcProcessIOHandle ioHandle, _In_reads_bytes_(dataBytes) const BYTE* data, _In_ uint32_t dataBytes, _In_opt_ PVOID context) noexcept;
    static void CALLBACK ExitCallback(INT32 exitCode, _In_opt_ PVOID context) noexcept;

    // Only kept until Start() is called
    winrt::Microsoft::WSL::Containers::Container m_container{nullptr};
    winrt::Microsoft::WSL::Containers::ProcessSettings m_settings{nullptr};

    winrt::Microsoft::WSL::Containers::ProcessOutputMode m_outputMode{winrt::Microsoft::WSL::Containers::ProcessOutputMode::Discard};

    wil::srwlock m_exitCloseLock;
    winrt::weak_ref<Process> m_exitWaitTarget;
    wil::unique_handle m_exitEvent;
    wil::unique_threadpool_wait m_exitWait;

    // For output mode Event
    winrt::event<winrt::Microsoft::WSL::Containers::ProcessOutputHandler> m_outputReceivedEvent;
    winrt::event<winrt::Microsoft::WSL::Containers::ProcessOutputHandler> m_errorReceivedEvent;
    winrt::event<winrt::Microsoft::WSL::Containers::ProcessExitHandler> m_exitedEvent;

    // Releasing the process handle will disconnect the callbacks.
    // Keep this at the end so that it is released first, ensuring the events aren't destroyed while they may still be signaled.
    wil::unique_any<WslcProcess, decltype(&WslcReleaseProcess), &WslcReleaseProcess> m_process{nullptr};
};

} // namespace winrt::Microsoft::WSL::Containers::implementation

DEFINE_TYPE_HELPERS(Process);
