/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    LocalhostRelayTests.cpp

Abstract:

    This file contains tests for the NAT localhost relay listener.

--*/

#include "precomp.h"
#include "Common.h"
#include "localhost.h"
#include "lxinitshared.h"
#include "socket.hpp"

using namespace WEX::TestExecution;
using wsl::windows::wslrelay::localhost::Relay;

namespace {
constexpr DWORD c_timeout = 5000;
constexpr char c_forwardedByte = 'R';

wil::unique_handle DuplicateCurrentThread()
{
    wil::unique_handle worker;
    THROW_IF_WIN32_BOOL_FALSE(
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), worker.put(), SYNCHRONIZE, FALSE, 0));
    return worker;
}

void ForwardToClient(const LX_PORT_LISTENER_THREAD_CONTEXT&, wil::unique_socket socket)
{
    THROW_LAST_ERROR_IF(send(socket.get(), &c_forwardedByte, 1, 0) != 1);
}

void VerifyForwarding(SOCKET listener)
{
    sockaddr_in address{};
    int addressSize = sizeof(address);
    VERIFY_ARE_EQUAL(0, getsockname(listener, reinterpret_cast<sockaddr*>(&address), &addressSize));

    wil::unique_socket client(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    VERIFY_IS_TRUE(static_cast<bool>(client));
    VERIFY_ARE_EQUAL(0, setsockopt(client.get(), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&c_timeout), sizeof(c_timeout)));
    VERIFY_ARE_EQUAL(0, connect(client.get(), reinterpret_cast<const sockaddr*>(&address), addressSize));

    char received{};
    VERIFY_ARE_EQUAL(1, recv(client.get(), &received, 1, 0));
    VERIFY_ARE_EQUAL(c_forwardedByte, received);
}
} // namespace

class LocalhostRelayTests
{
    BEGIN_TEST_CLASS(LocalhostRelayTests)
    END_TEST_CLASS()

    TEST_CLASS_SETUP(InitializeWinsock)
    {
        WSADATA data;
        VERIFY_ARE_EQUAL(0, WSAStartup(MAKEWORD(2, 2), &data));
        return true;
    }

    TEST_CLASS_CLEANUP(CleanupWinsock)
    {
        VERIFY_ARE_EQUAL(0, WSACleanup());
        return true;
    }

    TEST_METHOD(RestartsExitedWorkerOnRepeatRegistration)
    {
        wil::unique_event firstAccept{wil::EventOptions::ManualReset};
        wil::unique_event waitingForStop{wil::EventOptions::ManualReset};
        wil::unique_handle firstWorker;
        SOCKET listener = INVALID_SOCKET;
        unsigned int acceptCalls = 0;
        bool stoppedByEvent = false;
        Relay relay(
            {[&](SOCKET listenSocket, HANDLE exitEvent) {
                 ++acceptCalls;
                 if (acceptCalls == 1)
                 {
                     listener = listenSocket;
                     firstWorker = DuplicateCurrentThread();
                     firstAccept.SetEvent();
                     THROW_WIN32(WSAEINVAL);
                 }

                 // After forwarding two clients, the worker must wait for a connection or the final stop.
                 if (acceptCalls == 4)
                 {
                     waitingForStop.SetEvent();
                 }

                 auto client = wsl::windows::common::socket::CancellableAccept(listenSocket, 2 * c_timeout, exitEvent);
                 if (!client)
                 {
                     stoppedByEvent = wil::handle_wait(exitEvent, 0);
                 }

                 return client;
             },
             ForwardToClient});

        // Ask Winsock for an ephemeral port and repeat the same registration key.
        VERIFY_ARE_EQUAL(0, relay.StartPortListener({}, LX_AF_INET, 0, 0));
        VERIFY_IS_TRUE(firstAccept.wait(c_timeout));
        VERIFY_IS_TRUE(wil::handle_wait(firstWorker.get(), c_timeout));

        VERIFY_ARE_EQUAL(0, relay.StartPortListener({}, LX_AF_INET, 0, 0));
        VerifyForwarding(listener);

        // One stop releases a registration. The other registration must still forward connections.
        relay.StopPortListener(LX_AF_INET, 0);
        VerifyForwarding(listener);
        VERIFY_IS_TRUE(waitingForStop.wait(c_timeout));
        relay.StopPortListener(LX_AF_INET, 0);
        VERIFY_IS_TRUE(stoppedByEvent);

        sockaddr_in address{};
        int addressSize = sizeof(address);
        const int result = getsockname(listener, reinterpret_cast<sockaddr*>(&address), &addressSize);
        const int error = WSAGetLastError();
        VERIFY_ARE_EQUAL(SOCKET_ERROR, result);
        VERIFY_ARE_EQUAL(WSAENOTSOCK, error);
    }

    TEST_METHOD(RetriesConnectionReset)
    {
        VerifyRetry(WSAECONNRESET, 0);
    }

    TEST_METHOD(RetriesConnectionAborted)
    {
        VerifyRetry(WSAECONNABORTED, 0);
    }

    TEST_METHOD(RetriesBufferExhaustion)
    {
        VerifyRetry(WSAENOBUFS, 1);
    }

    TEST_METHOD(ShutdownInterruptsBufferExhaustionBackoff)
    {
        wil::unique_event backoffStarted{wil::EventOptions::ManualReset};
        wil::unique_handle worker;
        HANDLE exitEvent = nullptr;
        unsigned int acceptCalls = 0;
        Relay relay(
            {[&](SOCKET, HANDLE exit) -> std::optional<wil::unique_socket> {
                 if (++acceptCalls == 1)
                 {
                     exitEvent = exit;
                     worker = DuplicateCurrentThread();
                 }

                 THROW_WIN32(WSAENOBUFS);
             },
             ForwardToClient,
             [&] {
                 backoffStarted.SetEvent();
                 return 2 * c_timeout;
             }});

        VERIFY_ARE_EQUAL(0, relay.StartPortListener({}, LX_AF_INET, 0, 0));
        VERIFY_IS_TRUE(backoffStarted.wait(c_timeout));
        VERIFY_IS_FALSE(wil::handle_wait(worker.get(), 0));

        VERIFY_IS_TRUE(SetEvent(exitEvent));
        VERIFY_IS_TRUE(wil::handle_wait(worker.get(), c_timeout));
        VERIFY_ARE_EQUAL(1u, acceptCalls);
        relay.StopPortListener(LX_AF_INET, 0);
    }

private:
    static void VerifyRetry(int acceptError, unsigned int expectedBackoffs)
    {
        wil::unique_event firstAccept{wil::EventOptions::ManualReset};
        SOCKET listener = INVALID_SOCKET;
        unsigned int backoffs = 0;
        Relay relay(
            {[&](SOCKET listenSocket, HANDLE exitEvent) {
                 if (listener == INVALID_SOCKET)
                 {
                     listener = listenSocket;
                     firstAccept.SetEvent();
                     THROW_WIN32(acceptError);
                 }

                 return wsl::windows::common::socket::CancellableAccept(listenSocket, c_timeout, exitEvent);
             },
             ForwardToClient,
             [&] {
                 ++backoffs;
                 return 0u;
             }});

        VERIFY_ARE_EQUAL(0, relay.StartPortListener({}, LX_AF_INET, 0, 0));
        VERIFY_IS_TRUE(firstAccept.wait(c_timeout));
        VerifyForwarding(listener);
        relay.StopPortListener(LX_AF_INET, 0);
        VERIFY_ARE_EQUAL(expectedBackoffs, backoffs);
    }
};
