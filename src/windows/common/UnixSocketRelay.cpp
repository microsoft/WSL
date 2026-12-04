// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "UnixSocketRelay.h"

using wsl::windows::common::io::HandleWrapper;
using wsl::windows::common::io::IOHandleStatus;
using wsl::windows::common::io::MultiHandleWait;
using wsl::windows::common::relay::UnixSocketReadHandle;

namespace {

bool IsUnixSocket(SOCKET Socket)
{
    SOCKADDR_STORAGE address{};
    int addressLength = sizeof(address);
    THROW_HR_IF(HRESULT_FROM_WIN32(WSAGetLastError()), getsockname(Socket, reinterpret_cast<SOCKADDR*>(&address), &addressLength) == SOCKET_ERROR);
    return address.ss_family == AF_UNIX;
}

u_long BytesAvailable(SOCKET Socket)
{
    u_long bytesAvailable = 0;
    THROW_HR_IF(HRESULT_FROM_WIN32(WSAGetLastError()), ioctlsocket(Socket, FIONREAD, &bytesAvailable) == SOCKET_ERROR);
    return bytesAvailable;
}

// Relays an AF_UNIX socket to OutputHandle until the peer closes the socket or ExitHandle is signaled. Writes are
// synchronous, as in InterruptableRelay, so file output is appended and a closed output ends the relay.
void UnixSocketRelay(_In_ SOCKET Socket, _In_opt_ HANDLE OutputHandle, _In_opt_ HANDLE ExitHandle, _In_ size_t BufferSize)
{
    std::vector<HANDLE> exitHandles;
    if (ExitHandle)
    {
        exitHandles.push_back(ExitHandle);
    }

    OVERLAPPED overlapped{};
    const wil::unique_event overlappedEvent(wil::EventOptions::ManualReset);
    overlapped.hEvent = overlappedEvent.get();

    MultiHandleWait io;
    auto onRead = [&](const gsl::span<char>& Buffer) {
        if (!OutputHandle || Buffer.empty())
        {
            return;
        }

        // An offset of -1 appends to files and is ignored for other handle types.
        overlapped.Offset = MAXDWORD;
        overlapped.OffsetHigh = MAXDWORD;
        const auto bytesWritten =
            wsl::windows::common::relay::InterruptableWrite(OutputHandle, gsl::as_bytes(Buffer), exitHandles, &overlapped);
        if (bytesWritten == 0)
        {
            io.Cancel();
            return;
        }

        WI_ASSERT(bytesWritten == Buffer.size());
    };

    io.AddHandle(std::make_unique<UnixSocketReadHandle>(HandleWrapper{Socket}, std::move(onRead), BufferSize));
    if (ExitHandle)
    {
        io.AddHandle(
            std::make_unique<wsl::windows::common::io::EventHandle>(HandleWrapper{ExitHandle}),
            MultiHandleWait::CancelOnCompleted | MultiHandleWait::NeedNotComplete);
    }

    io.Run({});
}

void RelaySocket(_In_ HANDLE InputHandle, _In_opt_ HANDLE OutputHandle, _In_opt_ HANDLE ExitHandle, _In_ size_t BufferSize)
{
    wsl::windows::common::wslutil::SetThreadDescription(L"Socket IO Relay");
    wsl::windows::common::relay::InterruptableSocketRelay(InputHandle, OutputHandle, ExitHandle, BufferSize);
}

} // namespace

UnixSocketReadHandle::UnixSocketReadHandle(HandleWrapper&& Socket, std::function<void(const gsl::span<char>& Buffer)>&& OnRead, size_t BufferSize) :
    m_socket(std::move(Socket)), m_onRead(std::move(OnRead)), m_buffer(BufferSize)
{
    THROW_HR_IF(HRESULT_FROM_WIN32(WSAGetLastError()), WSAEventSelect(GetSocket(), m_event.get(), FD_READ | FD_CLOSE) == SOCKET_ERROR);
}

UnixSocketReadHandle::~UnixSocketReadHandle()
{
    // Restore blocking mode, which WSAEventSelect cleared, in case the caller continues to use the socket.
    u_long nonBlocking = 0;
    LOG_HR_IF(
        HRESULT_FROM_WIN32(WSAGetLastError()),
        WSAEventSelect(GetSocket(), nullptr, 0) == SOCKET_ERROR || ioctlsocket(GetSocket(), FIONBIO, &nonBlocking) == SOCKET_ERROR);
}

void UnixSocketReadHandle::Schedule()
{
    WI_ASSERT(State == IOHandleStatus::Standby);

    const auto socket = GetSocket();
    const int bytesRead = recv(socket, m_buffer.data(), gsl::narrow_cast<int>(m_buffer.size()), 0);
    if (bytesRead > 0)
    {
        m_onRead(gsl::make_span(m_buffer.data(), static_cast<size_t>(bytesRead)));
        return;
    }

    if (bytesRead == SOCKET_ERROR)
    {
        const auto error = WSAGetLastError();
        THROW_HR_IF(HRESULT_FROM_WIN32(error), error != WSAEWOULDBLOCK);

        // N.B. Once the peer has closed and no data remains, end the relay even if the receive didn't report end of file.
        if (!m_peerClosed || BytesAvailable(socket) != 0)
        {
            State = IOHandleStatus::Pending;
            return;
        }
    }

    // Signal an empty read for end of file.
    m_onRead({});
    State = IOHandleStatus::Completed;
}

void UnixSocketReadHandle::Collect()
{
    WI_ASSERT(State == IOHandleStatus::Pending);

    State = IOHandleStatus::Standby;

    // N.B. This also resets the event. FD_READ is signaled again after a receive leaves data buffered.
    WSANETWORKEVENTS networkEvents{};
    THROW_HR_IF(HRESULT_FROM_WIN32(WSAGetLastError()), WSAEnumNetworkEvents(GetSocket(), m_event.get(), &networkEvents) == SOCKET_ERROR);
    if (WI_IsFlagSet(networkEvents.lNetworkEvents, FD_CLOSE))
    {
        // An abortive close discards the peer's data, so it's reported as an error.
        const auto error = networkEvents.iErrorCode[FD_CLOSE_BIT];
        THROW_HR_IF(HRESULT_FROM_WIN32(error), error != 0);
        m_peerClosed = true;
    }
}

HANDLE UnixSocketReadHandle::GetHandle() const
{
    return m_event.get();
}

SOCKET UnixSocketReadHandle::GetSocket() const
{
    return reinterpret_cast<SOCKET>(m_socket.Get());
}

std::unique_ptr<wsl::windows::common::io::OverlappedIOHandle> wsl::windows::common::relay::CreateSocketRelayHandle(HandleWrapper&& Socket, HandleWrapper&& Output)
{
    if (IsUnixSocket(reinterpret_cast<SOCKET>(Socket.Get())))
    {
        return std::make_unique<io::RelayHandle<UnixSocketReadHandle>>(std::move(Socket), std::move(Output));
    }

    return std::make_unique<io::RelayHandle<io::ReadHandle>>(std::move(Socket), std::move(Output));
}

void wsl::windows::common::relay::InterruptableSocketRelay(_In_ HANDLE InputHandle, _In_opt_ HANDLE OutputHandle, _In_opt_ HANDLE ExitHandle, _In_ size_t BufferSize)
{
    const auto socket = reinterpret_cast<SOCKET>(InputHandle);
    if (IsUnixSocket(socket))
    {
        UnixSocketRelay(socket, OutputHandle, ExitHandle, BufferSize);
    }
    else
    {
        InterruptableRelay(InputHandle, OutputHandle, ExitHandle, BufferSize);
    }
}

wsl::windows::common::relay::ScopedSocketRelay::ScopedSocketRelay(_In_ wil::unique_socket&& Socket, _In_opt_ HANDLE OutputHandle, _In_ size_t BufferSize) :
    m_thread(CreateSocketThread(wil::unique_handle{reinterpret_cast<HANDLE>(Socket.release())}, OutputHandle, m_exitEvent.get(), BufferSize))
{
}

wsl::windows::common::relay::ScopedSocketRelay::~ScopedSocketRelay()
{
    m_exitEvent.SetEvent();
    Sync();
}

void wsl::windows::common::relay::ScopedSocketRelay::Sync()
{
    if (m_thread.joinable())
    {
        m_thread.join();
    }
}

std::thread wsl::windows::common::relay::CreateSocketThread(
    _In_ wil::unique_handle&& InputHandle, _In_opt_ HANDLE OutputHandle, _In_opt_ HANDLE ExitHandle, _In_ size_t BufferSize)
{
    return std::thread([InputHandle = std::move(InputHandle), OutputHandle, ExitHandle, BufferSize]() {
        try
        {
            RelaySocket(InputHandle.get(), OutputHandle, ExitHandle, BufferSize);
        }
        CATCH_LOG()
    });
}
