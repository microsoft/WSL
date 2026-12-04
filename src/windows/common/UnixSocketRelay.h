// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include "relay.hpp"

namespace wsl::windows::common::relay {

// Reads an AF_UNIX socket for MultiHandleWait. It waits for FD_READ or FD_CLOSE and then reads without blocking, so no
// receive is ever left pending.
//
// N.B. afunix.sys can leave a pending receive incomplete forever when it races with the peer's shutdown. Selecting
//      the events makes the socket non-blocking until the handle is destroyed.
class UnixSocketReadHandle : public io::OverlappedIOHandle
{
public:
    NON_COPYABLE(UnixSocketReadHandle);
    NON_MOVABLE(UnixSocketReadHandle);

    UnixSocketReadHandle(io::HandleWrapper&& Socket, std::function<void(const gsl::span<char>& Buffer)>&& OnRead, size_t BufferSize = LX_RELAY_BUFFER_SIZE);
    ~UnixSocketReadHandle();

    void Schedule() override;
    void Collect() override;
    HANDLE GetHandle() const override;

private:
    SOCKET GetSocket() const;

    io::HandleWrapper m_socket;
    std::function<void(const gsl::span<char>& Buffer)> m_onRead;
    wil::unique_event m_event{wil::EventOptions::ManualReset};
    std::vector<char> m_buffer;
    bool m_peerClosed = false;
};

// Returns a MultiHandleWait handle that relays Socket to Output. AF_UNIX sockets are read with UnixSocketReadHandle;
// other sockets are read with ReadHandle.
std::unique_ptr<io::OverlappedIOHandle> CreateSocketRelayHandle(io::HandleWrapper&& Socket, io::HandleWrapper&& Output);

// Creates a thread that relays a socket to OutputHandle until the socket is closed or ExitHandle is signaled.
std::thread CreateSocketThread(
    _In_ wil::unique_handle&& InputHandle, _In_opt_ HANDLE OutputHandle, _In_opt_ HANDLE ExitHandle = nullptr, _In_ size_t BufferSize = LX_RELAY_BUFFER_SIZE);

// Relays a socket to OutputHandle until the socket is closed or ExitHandle is signaled. AF_UNIX sockets are read with
// UnixSocketReadHandle; other sockets use InterruptableRelay.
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

} // namespace wsl::windows::common::relay
