/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    IOCallback.cpp

Abstract:

    Holds IO callback objects.

--*/
#include "precomp.h"
#include "WslcsdkPrivate.h"

IOCallback::IOCallback(IWSLCCompatProcess* process, const WslcContainerProcessIOCallbackOptions& options) :
    m_process(process), m_callbackOptions(std::make_unique<WslcContainerProcessIOCallbackOptions>(options))
{
    using namespace wsl::windows::common::io;

    auto addIOCallback = [&](WslcProcessIOHandle ioHandle, WslcStdIOCallback callback, PVOID context) {
        std::function<void(const gsl::span<char>& Buffer)> function;
        if (callback)
        {
            function = [ioHandle, callback, context](const gsl::span<char>& buffer) {
                callback(ioHandle, reinterpret_cast<const BYTE*>(buffer.data()), static_cast<uint32_t>(buffer.size()), context);
            };
        }
        else
        {
            function = [](const gsl::span<char>&) {};
        }

        m_io.AddHandle(std::make_unique<ReadHandle>(GetIOHandle(process, ioHandle), std::move(function)));
    };

    addIOCallback(WSLC_PROCESS_IO_HANDLE_STDOUT, options.onStdOut, options.callbackContext);
    addIOCallback(WSLC_PROCESS_IO_HANDLE_STDERR, options.onStdErr, options.callbackContext);

    if (options.onExit)
    {
        wil::unique_handle processExitEvent;
        THROW_IF_FAILED(process->GetExitEvent(&processExitEvent));
        m_io.AddHandle(std::make_unique<EventHandle>(std::move(processExitEvent)));
    }

    m_io.AddHandle(std::make_unique<EventHandle>(m_cancelEvent.get()), MultiHandleWait::CancelOnCompleted | MultiHandleWait::NeedNotComplete);

    m_thread = std::thread([this]() {
        auto setFinished = wil::scope_exit([this]() noexcept { m_finished = true; });

        try
        {
            HANDLE events[] = {m_activateEvent.get(), m_cancelEvent.get()};
            if (WaitForMultipleObjects(ARRAYSIZE(events), events, FALSE, INFINITE) != WAIT_OBJECT_0)
            {
                return;
            }

            // Will be false when cancelled.
            bool runResult = m_io.Run({});

            if (runResult && m_process && m_callbackOptions && m_callbackOptions->onExit)
            {
                WSLCProcessState state{};
                int exitCode = -1;

                // Prefer to make the callback even if we don't properly retrieve the exit code.
                if (FAILED_LOG(m_process->GetState(&state, &exitCode)))
                {
                    // Reset to our known value in case GetState stomped it while failing.
                    exitCode = -1;
                }
                else
                {
                    WI_ASSERT(state == WslcProcessStateExited);
                }

                // Regardless of our ability to get the proper exit code, inform the caller that the process
                // has exited and they will not be getting any additional IO callbacks.
                m_callbackOptions->onExit(exitCode, m_callbackOptions->callbackContext);
            }
        }
        CATCH_LOG();
    });

    m_threadId = m_thread.get_id();
}

IOCallback::~IOCallback()
try
{
    Cancel();
    Complete();
}
CATCH_LOG();

void IOCallback::Activate()
{
    m_activateEvent.SetEvent();
}

void IOCallback::Cancel()
{
    m_cancelEvent.SetEvent();
}

void IOCallback::Complete()
{
    // Complete can be called by multiple threads. Make sure that it's only ever called once since join() is not thread safe.
    std::call_once(m_join, [this]() {
        if (m_thread.joinable())
        {
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE_STATE), IsOnIOCallbackThread());

            // A callback that was never activated has no IO to drain and would otherwise wait forever.
            if (!IsActivated())
            {
                Cancel();
            }

            m_thread.join();
        }
    });
}

bool IOCallback::IsActivated() const noexcept
{
    return m_activateEvent.is_signaled();
}

bool IOCallback::IsFinished() const noexcept
{
    return m_finished;
}

bool IOCallback::IsOnIOCallbackThread() const noexcept
{
    return m_threadId == std::this_thread::get_id();
}

bool IOCallback::HasIOCallback(const WslcContainerProcessOptionsInternal* options)
{
    return options && HasIOCallback(options->ioCallbacks);
}

bool IOCallback::HasIOCallback(const WslcContainerProcessIOCallbackOptions& options)
{
    return options.onStdOut || options.onStdErr || options.onExit;
}

wil::unique_handle IOCallback::GetIOHandle(IWSLCCompatProcess* process, WslcProcessIOHandle ioHandle)
{
    WSLCCompatHandle handle{};

    THROW_IF_FAILED(process->GetStdHandle(static_cast<WSLCFD>(static_cast<std::underlying_type_t<WslcProcessIOHandle>>(ioHandle)), &handle));

    // The handle value is the same regardless of the union member that was populated.
    return wil::unique_handle{handle.Handle.File};
}
