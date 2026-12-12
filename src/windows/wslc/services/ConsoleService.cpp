/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ConsoleService.cpp

Abstract:

    This file contains the ConsoleService implementation

--*/
#include <precomp.h>
#include <WSLCProcessLauncher.h>
#include "ConsoleService.h"

namespace wsl::windows::wslc::services {

using namespace wsl::windows::wslc::cli;

using wsl::windows::common::ClientRunningWSLCProcess;
using wsl::windows::common::io::HandleWrapper;
using wsl::windows::common::io::MultiHandleWait;
using wsl::windows::common::io::OverlappedIOHandle;
using wsl::windows::common::io::ReadConsoleHandle;
using wsl::windows::common::io::ReadHandle;
using wsl::windows::common::io::RelayHandle;

namespace {

    // SetConsoleCtrlHandler only accepts plain function pointers, so the handler reaches the attached process
    // through a static.
    std::mutex g_attachedProcessLock;
    IWSLCProcess* g_attachedProcess = nullptr;
    int g_forwardedInterrupts = 0;

    BOOL WINAPI ForwardInterrupt(DWORD ControlType)
    {
        if (ControlType != CTRL_C_EVENT && ControlType != CTRL_BREAK_EVENT)
        {
            return FALSE;
        }

        // Returning FALSE falls back to the next handler, which terminates this process. That happens on the third
        // interrupt, like the docker CLI does, so a process that ignores SIGINT can't keep the terminal.
        wil::com_ptr<IWSLCProcess> process;
        {
            std::lock_guard lock{g_attachedProcessLock};
            if (g_attachedProcess == nullptr || ++g_forwardedInterrupts >= 3)
            {
                return FALSE;
            }

            process = g_attachedProcess;
        }

        // N.B. The processes created by exec can't be signaled: terminate for those too. Other failures are ignored:
        //      the process is usually exiting, and the third interrupt terminates either way.
        return LOG_IF_FAILED(process->Signal(WSLCSignalSIGINT)) != HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    }

    // Interrupts and joins the stdin-relay worker thread at teardown.
    //
    // The worker only exists when stdin is not a console (e.g. a redirected pipe, file, or NUL), so this
    // no-ops (not joinable) for a console. When stdin is a non-overlapped
    // (synchronous) pipe the worker blocks in a ReadFile() that neither the exit event nor CancelIoEx() can
    // interrupt, so the join() below would hang until stdin is closed -- the bug this guards against.
    void InterruptAndJoinInputThread(std::thread& inputThread, wil::unique_event& exitEvent)
    {
        if (!inputThread.joinable())
        {
            return;
        }

        WI_ASSERT(exitEvent);
        exitEvent.SetEvent();

        // Overlapped IO will get terminated by SetEvent(). Synchronous IO will not, so we need to cancel it.
        const auto threadHandle = static_cast<HANDLE>(inputThread.native_handle());
        DWORD waitResult = WAIT_TIMEOUT;
        while (waitResult == WAIT_TIMEOUT)
        {
            if (!CancelSynchronousIo(threadHandle))
            {
                // ERROR_NOT_FOUND means nothing to cancel; any other error is a corrupt handle that shouldn't happen.
                const auto cancelError = GetLastError();
                if (cancelError != ERROR_NOT_FOUND)
                {
                    FAIL_FAST_WIN32(cancelError);
                }
            }

            waitResult = WaitForSingleObject(threadHandle, 50);
        }

        // Anything but WAIT_OBJECT_0 (e.g. WAIT_FAILED) means a corrupt handle that shouldn't happen.
        FAIL_FAST_LAST_ERROR_IF(waitResult != WAIT_OBJECT_0);

        inputThread.join();
    }

} // namespace

ConsoleService::InterruptForwarder::InterruptForwarder(IWSLCProcess& Process)
{
    {
        std::lock_guard lock{g_attachedProcessLock};
        WI_ASSERT(g_attachedProcess == nullptr);
        g_attachedProcess = &Process;
        g_forwardedInterrupts = 0;
    }

    // N.B. A process created with CREATE_NEW_PROCESS_GROUP ignores Ctrl+C, and so do its descendants, until one
    //      opts back in. Opt back in: with a TTY and stdin, ^C already reaches the process as a byte either way.
    LOG_IF_WIN32_BOOL_FALSE(SetConsoleCtrlHandler(nullptr, FALSE));
    LOG_IF_WIN32_BOOL_FALSE(SetConsoleCtrlHandler(ForwardInterrupt, TRUE));
}

ConsoleService::InterruptForwarder::~InterruptForwarder()
{
    LOG_IF_WIN32_BOOL_FALSE(SetConsoleCtrlHandler(ForwardInterrupt, FALSE));

    std::lock_guard lock{g_attachedProcessLock};
    g_attachedProcess = nullptr;
}

bool ConsoleService::RelayInteractiveTty(wsl::windows::common::ConsoleState& Console, ClientRunningWSLCProcess& Process, HANDLE Tty, bool TriggerRefresh)
{
    // Configure the console for interactive usage.
    Console.SetInteractiveMode();

    if (TriggerRefresh)
    {
        // In the case of an Attach, force a terminal resize to force the tty to refresh its display.
        // The docker client uses the same trick.

        auto size = Console.GetWindowSize();

        LOG_IF_FAILED(Process.Get().ResizeTty(size.Y + 1, size.X + 1));
        LOG_IF_FAILED(Process.Get().ResizeTty(size.Y, size.X));
    }

    wil::unique_event exitEvent;
    std::thread inputThread;

    auto joinThread = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { InterruptAndJoinInputThread(inputThread, exitEvent); });

    bool detached = false;
    MultiHandleWait io;

    auto inputHandle = GetStdHandle(STD_INPUT_HANDLE);

    if (wsl::windows::common::wslutil::IsConsoleHandle(inputHandle))
    {
        // Without stdin, typed input goes nowhere: keep Ctrl+C a console control event so it can be forwarded.
        if (DWORD mode{}; WI_IsFlagClear(Process.Flags(), WSLCProcessFlagsStdin) && GetConsoleMode(inputHandle, &mode))
        {
            LOG_IF_WIN32_BOOL_FALSE(SetConsoleMode(inputHandle, mode | ENABLE_PROCESSED_INPUT));
        }

        auto updateTerminal = [&Console, &Process]() {
            const auto windowSize = Console.GetWindowSize();
            LOG_IF_FAILED(Process.Get().ResizeTty(windowSize.Y, windowSize.X));
        };

        // TODO: Make this configurable (default to ctrl-p, ctrl-q).
        std::vector<wchar_t> detachSequence{0x10, 0x11};

        auto onDetach = [&detached]() { detached = true; };

        io.AddHandle(
            std::make_unique<RelayHandle<ReadConsoleHandle>>(inputHandle, Tty, std::move(updateTerminal), detachSequence, std::move(onDetach)),
            MultiHandleWait::NeedNotComplete);
    }
    else
    {
        exitEvent.create(wil::EventOptions::ManualReset);

        inputThread = std::thread{[&]() {
            try
            {
                windows::common::relay::InterruptableRelay(inputHandle, Tty, exitEvent.get());
            }
            CATCH_LOG();
        }};
    }

    io.AddHandle(std::make_unique<RelayHandle<ReadHandle>>(Tty, GetStdHandle(STD_OUTPUT_HANDLE)));

    io.Run({});

    return !detached;
}

void ConsoleService::RelayNonTtyProcess(HandleWrapper&& Stdin, HandleWrapper&& Stdout, HandleWrapper&& Stderr)
{
    // Process output is UTF-8.
    wsl::windows::common::ConsoleState console;
    console.SetOutputCodePageUtf8();

    windows::common::io::MultiHandleWait io;

    wil::unique_event exitEvent;
    std::thread inputThread;

    auto joinThread = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { InterruptAndJoinInputThread(inputThread, exitEvent); });

    if (Stdin.IsValid())
    {
        auto input = GetStdHandle(STD_INPUT_HANDLE);

        if (wsl::windows::common::wslutil::IsConsoleHandle(input))
        {
            io.AddHandle(std::make_unique<RelayHandle<ReadConsoleHandle>>(input, std::move(Stdin)), MultiHandleWait::NeedNotComplete);
        }
        else
        {
            // Required because ReadFile() blocks if stdin doesn't support overlapped IO.
            // This can create pipe deadlocks if we get blocked reading stdin while data is available on stdout / stderr.
            // TODO: Will output CR instead of LF's which can confuse the linux app.
            // Consider a custom relay logic to fix this.
            exitEvent.create(wil::EventOptions::ManualReset);

            inputThread = std::thread{[&]() {
                try
                {
                    windows::common::relay::InterruptableRelay(GetStdHandle(STD_INPUT_HANDLE), Stdin.Get(), exitEvent.get());
                }
                CATCH_LOG();

                Stdin.Reset();
            }};
        }
    }

    io.AddHandle(std::make_unique<RelayHandle<ReadHandle>>(std::move(Stdout), GetStdHandle(STD_OUTPUT_HANDLE)));
    io.AddHandle(std::make_unique<RelayHandle<ReadHandle>>(std::move(Stderr), GetStdHandle(STD_ERROR_HANDLE)));

    io.Run({});
}

int ConsoleService::AttachToCurrentConsole(
    Terminal& terminal, wsl::windows::common::ConsoleState& console, wsl::windows::common::ClientRunningWSLCProcess&& process, bool triggerRefresh)
{
    InterruptForwarder forwarder(process.Get());

    if (WI_IsFlagSet(process.Flags(), WSLCProcessFlagsTty))
    {
        auto tty = process.GetStdHandle(WSLCFDTty);
        if (!RelayInteractiveTty(console, process, tty.Get(), triggerRefresh))
        {
            terminal.Info(L"[detached]\n");
            return 0;
        }
    }
    else
    {
        HandleWrapper stdinHandle;
        if (WI_IsFlagSet(process.Flags(), WSLCProcessFlagsStdin))
        {
            stdinHandle = process.GetStdHandle(WSLCFDStdin);
        }

        RelayNonTtyProcess(std::move(stdinHandle), process.GetStdHandle(WSLCFDStdout), process.GetStdHandle(WSLCFDStderr));
    }

    return process.Wait();
}
} // namespace wsl::windows::wslc::services
