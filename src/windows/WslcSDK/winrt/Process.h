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

using unique_wslc_process = wil::unique_any<WslcProcess, decltype(&WslcReleaseProcess), &WslcReleaseProcess>;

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
    // Replaces any handle from a previous container run.
    void AttachHandle(unique_wslc_process&& handle);
    // Waits for the callbacks of handles from previous container runs. Fails from one of those callbacks.
    void ReleaseRetiredHandles();
    // Returns the WslcProcessCallbacks struct pointing to the static callbacks with 'this' as context.
    // Only meaningful when OutputMode is Event; the callbacks fire into m_outputReceivedEvent etc.
    WslcProcessCallbacks GetEventCallbacks() const noexcept;

private:
    void EnsureStarted() const;
    void EnsureNotStarted() const;
    void EnsureCanStart() const;

    void StartWaitingForExit();
    void StopWaitingForExit();
    winrt::Windows::Foundation::IAsyncAction StartWaitingForExitAsync();
    static HRESULT ReleaseHandle(unique_wslc_process& handle) noexcept;

    static void CALLBACK OutputCallback(
        WslcProcessIOHandle ioHandle, _In_reads_bytes_(dataBytes) const BYTE* data, _In_ uint32_t dataBytes, _In_opt_ PVOID context) noexcept;
    static void CALLBACK ExitCallback(INT32 exitCode, _In_opt_ PVOID context) noexcept;

    // Only kept until Start() is called
    winrt::Microsoft::WSL::Containers::Container m_container{nullptr};
    winrt::Microsoft::WSL::Containers::ProcessSettings m_settings{nullptr};

    winrt::Microsoft::WSL::Containers::ProcessOutputMode m_outputMode{winrt::Microsoft::WSL::Containers::ProcessOutputMode::Discard};

    winrt::Windows::Foundation::IAsyncAction m_waitForExitAction{nullptr};

    // For output mode Event
    winrt::event<winrt::Microsoft::WSL::Containers::ProcessOutputHandler> m_outputReceivedEvent;
    winrt::event<winrt::Microsoft::WSL::Containers::ProcessOutputHandler> m_errorReceivedEvent;
    winrt::event<winrt::Microsoft::WSL::Containers::ProcessExitHandler> m_exitedEvent;

    // Releasing the process handles will disconnect the callbacks.
    // Keep these at the end so that they are released first, ensuring the events aren't destroyed while they may still be
    // signaled. Handles from previous container runs that could not be released from within their own IO callback.
    std::vector<unique_wslc_process> m_retiredProcesses;
    unique_wslc_process m_process{nullptr};
};

} // namespace winrt::Microsoft::WSL::Containers::implementation

DEFINE_TYPE_HELPERS(Process);
