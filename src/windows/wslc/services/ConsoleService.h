/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ConsoleService.h

Abstract:

    This file contains the ConsoleService definition

--*/
#pragma once

#include <wslc.h>
#include <WSLCContainerLauncher.h>
#include <ConsoleState.h>
#include "Terminal.h"

namespace wsl::windows::wslc::services {

using namespace wsl::windows::wslc::cli;
class ConsoleService
{
public:
    static int AttachToCurrentConsole(
        Terminal& terminal, wsl::windows::common::ConsoleState& console, wsl::windows::common::ClientRunningWSLCProcess&& process, bool triggerRefresh = false);
    static bool RelayInteractiveTty(
        wsl::windows::common::ConsoleState& console, wsl::windows::common::ClientRunningWSLCProcess& process, HANDLE tty, bool triggerRefresh = false);
    static void RelayNonTtyProcess(
        wsl::windows::common::io::HandleWrapper&& Stdin,
        wsl::windows::common::io::HandleWrapper&& Stdout,
        wsl::windows::common::io::HandleWrapper&& Stderr);

    // Forwards Ctrl+C and Ctrl+Break to the process as SIGINT for the lifetime of this object, like docker's --sig-proxy.
    class InterruptForwarder
    {
    public:
        NON_COPYABLE(InterruptForwarder);
        NON_MOVABLE(InterruptForwarder);

        InterruptForwarder(IWSLCProcess& process);
        ~InterruptForwarder();
    };
};
} // namespace wsl::windows::wslc::services
