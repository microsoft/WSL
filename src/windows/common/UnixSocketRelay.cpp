// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "UnixSocketRelay.h"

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

// Returns true if the peer closed the socket. An abortive close is reported as an error.
bool ConsumeCloseEvent(SOCKET Socket, WSAEVENT CloseEvent)
{
    WSANETWORKEVENTS networkEvents{};
    THROW_HR_IF(HRESULT_FROM_WIN32(WSAGetLastError()), WSAEnumNetworkEvents(Socket, CloseEvent, &networkEvents) == SOCKET_ERROR);
    if (WI_IsFlagClear(networkEvents.lNetworkEvents, FD_CLOSE))
    {
        return false;
    }

    const auto error = networkEvents.iErrorCode[FD_CLOSE_BIT];
    THROW_HR_IF(HRESULT_FROM_WIN32(error), error != 0);
    return true;
}

// Reads from an AF_UNIX socket. Returns 0 once the peer has closed the socket and all of its data has been read, or
// when an exit handle is signaled. PeerClosed records the peer's close across calls.
DWORD ReadUnixSocket(SOCKET Socket, gsl::span<gsl::byte> Buffer, WSAEVENT CloseEvent, const std::vector<HANDLE>& ExitHandles, OVERLAPPED& Overlapped, bool& PeerClosed)
{
    // The peer may have closed before FD_CLOSE was selected, so check whether it has hung up as well.
    if (!PeerClosed)
    {
        WSAPOLLFD pollSocket{Socket, POLLRDNORM, 0};
        THROW_HR_IF(HRESULT_FROM_WIN32(WSAGetLastError()), WSAPoll(&pollSocket, 1, 0) == SOCKET_ERROR);
        PeerClosed = WI_IsFlagSet(pollSocket.revents, POLLHUP);
    }

    // A read issued after the peer has closed may never complete, so don't issue one once no data remains.
    if (PeerClosed && BytesAvailable(Socket) == 0)
    {
        return 0;
    }

    const auto handle = reinterpret_cast<HANDLE>(Socket);
    DWORD bytesRead = 0;
    if (ReadFile(handle, Buffer.data(), gsl::narrow_cast<DWORD>(Buffer.size()), &bytesRead, &Overlapped))
    {
        return bytesRead;
    }

    auto lastError = GetLastError();
    if ((lastError == ERROR_HANDLE_EOF) || (lastError == ERROR_BROKEN_PIPE) || (lastError == ERROR_OPERATION_ABORTED))
    {
        return 0;
    }

    THROW_WIN32_IF(lastError, lastError != ERROR_IO_PENDING);

    auto cancelRead = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] {
        CancelIoEx(handle, &Overlapped);
        GetOverlappedResult(handle, &Overlapped, &bytesRead, TRUE);
    });

    std::vector<HANDLE> waitObjects{Overlapped.hEvent, CloseEvent};
    waitObjects.insert(waitObjects.end(), ExitHandles.begin(), ExitHandles.end());
    for (;;)
    {
        const auto waitResult = WaitForMultipleObjects(gsl::narrow_cast<DWORD>(waitObjects.size()), waitObjects.data(), FALSE, INFINITE);
        if (waitResult == WAIT_OBJECT_0)
        {
            break;
        }

        if (waitResult == WAIT_OBJECT_0 + 1)
        {
            // Once the peer has closed and no data remains, the pending read may never complete, so cancel it. If data
            // remains, the read completes with it.
            if (ConsumeCloseEvent(Socket, CloseEvent))
            {
                PeerClosed = true;
                if (BytesAvailable(Socket) == 0)
                {
                    CancelIoEx(handle, &Overlapped);
                    break;
                }
            }

            continue;
        }

        if ((waitResult > WAIT_OBJECT_0 + 1) && (waitResult < WAIT_OBJECT_0 + waitObjects.size()))
        {
            return 0;
        }

        THROW_HR_MSG(E_FAIL, "WaitForMultipleObjects %d", waitResult);
    }

    // The read either completed or was cancelled; a cancelled read may still have completed with data.
    cancelRead.release();
    if (!GetOverlappedResult(handle, &Overlapped, &bytesRead, TRUE))
    {
        lastError = GetLastError();
        if ((lastError == ERROR_HANDLE_EOF) || (lastError == ERROR_BROKEN_PIPE) || (lastError == ERROR_OPERATION_ABORTED))
        {
            return 0;
        }

        THROW_WIN32(lastError);
    }

    return bytesRead;
}

void RelaySocket(_In_ HANDLE InputHandle, _In_opt_ HANDLE OutputHandle, _In_opt_ HANDLE ExitHandle, _In_ size_t BufferSize)
{
    wsl::windows::common::wslutil::SetThreadDescription(L"Socket IO Relay");
    wsl::windows::common::relay::InterruptableSocketRelay(InputHandle, OutputHandle, ExitHandle, BufferSize);
}

} // namespace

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

std::thread wsl::windows::common::relay::CreateSocketThread(
    _In_ wil::unique_handle&& InputHandle, _In_ wil::unique_handle&& OutputHandle, _In_opt_ HANDLE ExitHandle, _In_ size_t BufferSize)
{
    return std::thread([InputHandle = std::move(InputHandle), OutputHandle = std::move(OutputHandle), ExitHandle, BufferSize]() {
        try
        {
            RelaySocket(InputHandle.get(), OutputHandle.get(), ExitHandle, BufferSize);
        }
        CATCH_LOG()
    });
}

void wsl::windows::common::relay::UnixSocketRelay(_In_ SOCKET Socket, _In_opt_ HANDLE OutputHandle, _In_opt_ HANDLE ExitHandle, _In_ size_t BufferSize)
{
    const auto closeEvent = WSACreateEvent();
    THROW_HR_IF(HRESULT_FROM_WIN32(WSAGetLastError()), closeEvent == WSA_INVALID_EVENT);
    auto cleanup = wil::scope_exit([&] {
        WSAEventSelect(Socket, nullptr, 0);
        WSACloseEvent(closeEvent);
    });

    THROW_HR_IF(HRESULT_FROM_WIN32(WSAGetLastError()), WSAEventSelect(Socket, closeEvent, FD_CLOSE) == SOCKET_ERROR);

    std::vector<gsl::byte> buffer(BufferSize);
    const auto readSpan = gsl::make_span(buffer);

    std::vector<HANDLE> exitHandles;
    if (ExitHandle)
    {
        exitHandles.push_back(ExitHandle);
    }

    OVERLAPPED overlapped{};
    const wil::unique_event overlappedEvent(wil::EventOptions::ManualReset);
    overlapped.hEvent = overlappedEvent.get();
    bool peerClosed = false;
    for (;;)
    {
        overlapped.Offset = 0;
        overlapped.OffsetHigh = 0;
        const auto bytesRead = ReadUnixSocket(Socket, readSpan, closeEvent, exitHandles, overlapped, peerClosed);
        if (bytesRead == 0)
        {
            break;
        }

        if (OutputHandle)
        {
            // An offset of -1 appends to files and is ignored for other handle types.
            overlapped.Offset = MAXDWORD;
            overlapped.OffsetHigh = MAXDWORD;
            const auto bytesWritten = InterruptableWrite(OutputHandle, readSpan.first(bytesRead), exitHandles, &overlapped);
            if (bytesWritten == 0)
            {
                break;
            }

            WI_ASSERT(bytesWritten == bytesRead);
        }
    }
}
