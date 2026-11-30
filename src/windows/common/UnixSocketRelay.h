// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include "relay.hpp"

namespace wsl::windows::common::relay {

// Creates a thread that relays a socket to OutputHandle until the socket is closed or ExitHandle is signaled.
// AF_UNIX sockets use UnixSocketRelay; other sockets use InterruptableRelay.
std::thread CreateSocketThread(
    _In_ wil::unique_handle&& InputHandle, _In_opt_ HANDLE OutputHandle, _In_opt_ HANDLE ExitHandle = nullptr, _In_ size_t BufferSize = LX_RELAY_BUFFER_SIZE);

// As above, but the thread owns OutputHandle and closes it when the relay ends.
std::thread CreateSocketThread(
    _In_ wil::unique_handle&& InputHandle,
    _In_ wil::unique_handle&& OutputHandle,
    _In_opt_ HANDLE ExitHandle = nullptr,
    _In_ size_t BufferSize = LX_RELAY_BUFFER_SIZE);

// Relays a socket to OutputHandle until the socket is closed or ExitHandle is signaled.
// AF_UNIX sockets use UnixSocketRelay; other sockets use InterruptableRelay.
void InterruptableSocketRelay(_In_ HANDLE InputHandle, _In_opt_ HANDLE OutputHandle, _In_opt_ HANDLE ExitHandle = nullptr, _In_ size_t BufferSize = LX_RELAY_BUFFER_SIZE);

// Relays a socket to OutputHandle on a separate thread, as ScopedRelay does, using InterruptableSocketRelay.
class ScopedSocketRelay
{
public:
    ScopedSocketRelay(_In_ wil::unique_socket&& Socket, _In_opt_ HANDLE OutputHandle, _In_ size_t BufferSize = LX_RELAY_BUFFER_SIZE);

    ~ScopedSocketRelay();

    ScopedSocketRelay(ScopedSocketRelay&& other) = delete;
    ScopedSocketRelay(const ScopedSocketRelay&) = delete;

    ScopedSocketRelay& operator=(const ScopedSocketRelay&) = delete;
    ScopedSocketRelay& operator=(ScopedSocketRelay&&) = delete;

    // Blocks until the relay has read all of the socket's data.
    void Sync();

private:
    wil::unique_event m_exitEvent{wil::EventOptions::ManualReset};
    std::thread m_thread;
};

// Relays an AF_UNIX socket to OutputHandle until the peer closes the socket or ExitHandle is signaled.
//
// N.B. afunix.sys can leave a receive pending forever when it races with the peer's shutdown, so unlike
//      InterruptableRelay, this watches for the peer's close separately and abandons the read once no data remains.
void UnixSocketRelay(_In_ SOCKET Socket, _In_opt_ HANDLE OutputHandle, _In_opt_ HANDLE ExitHandle = nullptr, _In_ size_t BufferSize = LX_RELAY_BUFFER_SIZE);

} // namespace wsl::windows::common::relay
