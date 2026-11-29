/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    helpers.cpp

Abstract:

    This file contains helper function definitions.

--*/

#include "precomp.h"
#include "helpers.hpp"
#include "svccomm.hpp"
#include "socket.hpp"
#include "hvsocket.hpp"
#include "relay.hpp"
#include "localhost.h"
#include <gsl/algorithm>
#include <gslhelpers.h>

#define LOCALHOST_RELAY_BUFFER_SIZE (0x20000)

struct in6_addr_linux
{
    union
    {
        uint8_t addr[16];
        uint32_t addr32[4];
    } u;
};

const uint32_t ADDR6_MASK3 = ~in6_addr_linux(IN6ADDR_LOOPBACK_INIT).u.addr32[3];
const uint32_t N_ADDR_LOOPBACK = ntohl(INADDR_LOOPBACK);
const uint32_t N_ADDR_ANY = ntohl(INADDR_ANY);

static wil::unique_socket BindRelayListener(ADDRESS_FAMILY const Family, USHORT const Port);
static void ForwardConnection(const LX_PORT_LISTENER_THREAD_CONTEXT& Listener, wil::unique_socket InetSocket);

static int GetPortListener(_In_ wsl::shared::SocketChannel& Channel)
{
    const auto& GuestAgentInfo = Channel.ReceiveMessage<LX_GNS_SET_PORT_LISTENER>();
    return GuestAgentInfo.HvSocketPort;
}

static int WindowsAddressFamily(int LinuxAddressFamily)
{
    switch (LinuxAddressFamily)
    {
    case LX_AF_INET:
        return AF_INET;

    case LX_AF_INET6:
        return AF_INET6;
    }
    WSL_LOG("PortRelayBindFamily", TraceLoggingValue(LinuxAddressFamily, "LinuxAddressFamily"), TraceLoggingLevel(WINEVENT_LEVEL_VERBOSE));

    THROW_HR(E_INVALIDARG);
}

bool BindsLocalhost(int Af, uint32_t const* Address)
{
    switch (Af)
    {
    case LX_AF_INET:
        return Address[0] == N_ADDR_ANY || Address[0] == N_ADDR_LOOPBACK;
    case LX_AF_INET6:
        return (Address[0] | Address[1] | Address[2] | (Address[3] & ADDR6_MASK3)) == 0;
    }
    return false;
}

void wsl::windows::wslrelay::localhost::RelayWorker(_In_ wsl::shared::SocketChannel& Channel, _In_ const GUID& VmId)
{
    std::vector<gsl::byte> Buffer;
    Relay Relay;
    const int HvSocketPort = GetPortListener(Channel);

    for (;;)
    {
        auto Transaction = Channel.ReceiveTransaction();
        auto [Message, Span] = Transaction.ReceiveOrClosed<MESSAGE_HEADER>();
        if (Message == nullptr)
        {
            break;
        }

        switch (Message->MessageType)
        {
        case LxGnsMessagePortListenerRelayStart:
        case LxGnsMessagePortListenerRelayStop:
        {
            const auto* RelayOperation = gslhelpers::try_get_struct<LX_GNS_PORT_LISTENER_RELAY>(Span);
            THROW_HR_IF(E_INVALIDARG, !RelayOperation);
            // Ignore non-localhost addresses.
            if (WindowsAddressFamily(RelayOperation->Family) == AF_INET)
            {
                if (RelayOperation->Address[0] != INADDR_ANY && RelayOperation->Address[0] != htonl(INADDR_LOOPBACK))
                {
                    continue;
                }
            }
            else
            {
                WI_ASSERT(WindowsAddressFamily(RelayOperation->Family) == AF_INET6);
                bool IgnorePort = false;
                for (int Part = 0; Part < 3; ++Part)
                {
                    if (RelayOperation->Address[Part] != 0)
                    {
                        IgnorePort = true;
                        break;
                    }
                }
                // Create relays for unspecified (any) or loopback Ipv6 addresses.
                if (IgnorePort || ntohl(RelayOperation->Address[3]) > 1)
                {
                    continue;
                }
            }
            if (Message->MessageType == LxGnsMessagePortListenerRelayStart)
            {
                Relay.StartPortListener(VmId, RelayOperation->Family, RelayOperation->Port, HvSocketPort);
            }
            else
            {
                Relay.StopPortListener(RelayOperation->Family, RelayOperation->Port);
            }
            break;
        }
        case LxGnsMessagePortMappingRequest:
        {
            // TODO: handle UDP binds
            const auto* RelayOperation = gslhelpers::try_get_struct<LX_GNS_PORT_ALLOCATION_REQUEST>(Span);
            THROW_HR_IF(E_INVALIDARG, !RelayOperation);
            RESULT_MESSAGE<int32_t> Response = {};
            Response.Header.MessageType = decltype(Response)::Type;
            Response.Header.MessageSize = sizeof(Response);

            if (RelayOperation->Protocol == IPPROTO_TCP && BindsLocalhost(RelayOperation->Af, RelayOperation->Address32))
            {
                if (RelayOperation->Allocate)
                {
                    Response.Result = Relay.StartPortListener(VmId, RelayOperation->Af, RelayOperation->Port, HvSocketPort);
                }
                else
                {
                    Relay.StopPortListener(RelayOperation->Af, RelayOperation->Port);
                }
            }

            Transaction.Send(Response);
            break;
        }

        default:
            THROW_HR_MSG(E_UNEXPECTED, "Unexpected message %d", Message->MessageType);
        }
    }
}

wsl::windows::wslrelay::localhost::Relay::Relay() :
    Relay(
        {[](SOCKET ListenSocket, HANDLE ExitEvent) {
             return wsl::windows::common::socket::CancellableAccept(ListenSocket, INFINITE, ExitEvent);
         },
         ForwardConnection})
{
}

wsl::windows::wslrelay::localhost::Relay::Relay(ListenerOperations Operations) : m_Operations(std::move(Operations))
{
}

wsl::windows::wslrelay::localhost::Relay::~Relay()
{
    // Iterate through each relay and set the exit event and wait for all worker threads to finish.
    auto lock = m_lock.lock_exclusive();
    for (auto const& entry : m_RelayThreads)
    {
        entry.second->ThreadContext->ExitEvent.SetEvent();
    }

    m_RelayThreads.clear();
}

int wsl::windows::wslrelay::localhost::Relay::StartPortListener(_In_ const GUID& VmId, _In_ unsigned short Family, _In_ unsigned short Port, _In_ int HvSocketPort)
try
{
    auto lock = m_lock.lock_exclusive();
    if (const auto iter = m_RelayThreads.find({Family, Port}); iter != m_RelayThreads.end())
    {
        auto& listener = *iter->second;
        if (wil::handle_wait(listener.Worker.native_handle(), 0))
        {
            // Leave the completed worker joinable if starting its replacement fails.
            std::thread replacement(&Relay::PortListenerAsync, this, listener.ThreadContext);
            listener.Worker.join();
            listener.Worker = std::move(replacement);
        }

        listener.ThreadContext->Count++;
        return 0;
    }

    // Create a worker thread to service the port relay.
    //
    // N.B. The worker thread takes ownership of the arguments pointer.
    const auto Arguments = std::make_shared<LX_PORT_LISTENER_CONTEXT>();
    Arguments->ThreadContext = std::make_shared<LX_PORT_LISTENER_THREAD_CONTEXT>();
    Arguments->ThreadContext->VmId = VmId;
    Arguments->ThreadContext->Family = Family;
    Arguments->ThreadContext->Port = Port;
    Arguments->ThreadContext->HvSocketPort = HvSocketPort;
    Arguments->ThreadContext->ExitEvent.create(wil::EventOptions::ManualReset);
    Arguments->ThreadContext->ListenSocket = BindRelayListener(Family, Port);
    Arguments->Worker = std::thread(&Relay::PortListenerAsync, this, Arguments->ThreadContext);

    m_RelayThreads[{Family, Port}] = Arguments;

    return 0;
}
catch (...)
{
    LOG_CAUGHT_EXCEPTION();
    switch (wil::ResultFromCaughtException())
    {
    case HRESULT_FROM_WIN32(WSAEADDRINUSE):
    case HRESULT_FROM_WIN32(WSAEACCES): // TODO: Remap and handle this next to the bind call.
        return -LX_EADDRINUSE;
    default:
        return -LX_EINVAL;
    }
}

void wsl::windows::wslrelay::localhost::Relay::StopPortListener(_In_ unsigned short Family, _In_ unsigned short Port)
{
    try
    {
        // Search through the worker threads and terminate any that match the address family and port.
        auto lock = m_lock.lock_exclusive();
        const auto iter = m_RelayThreads.find({Family, Port});
        if (iter != m_RelayThreads.end())
        {
            iter->second->ThreadContext->Count--;
            if (iter->second->ThreadContext->Count <= 0)
            {
                iter->second->ThreadContext->ExitEvent.SetEvent();
                iter->second->Worker.join();
                m_RelayThreads.erase(iter);
                WSL_LOG("PortRelayUnBind", TraceLoggingValue(Family, "family"), TraceLoggingValue(Port, "port"), TraceLoggingLevel(WINEVENT_LEVEL_VERBOSE));
            }
        }
    }
    CATCH_LOG()
}

static wil::unique_socket BindRelayListener(ADDRESS_FAMILY const Family, USHORT const Port)
{

    // Perform a mapping from Linux address family to Windows.
    const int AddressFamily = WindowsAddressFamily(Family);

    // Create a listening tcp socket on the specified port.

    wil::unique_socket ListenSocket(WSASocket(AddressFamily, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED));

    THROW_LAST_ERROR_IF(!ListenSocket);

    // Set the SO_REUSEADDR socket option.

    constexpr BOOLEAN On = true;
    THROW_LAST_ERROR_IF(setsockopt(ListenSocket.get(), SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&On), sizeof(On)) == SOCKET_ERROR);

    sockaddr* Address;
    sockaddr_in InetAddress{};
    sockaddr_in6 Inet6Address{};
    DWORD AddressSize;
    if (AddressFamily == AF_INET)
    {
        InetAddress.sin_family = AF_INET;
        InetAddress.sin_port = htons(Port);
        InetAddress.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        Address = reinterpret_cast<sockaddr*>(&InetAddress);
        AddressSize = sizeof(InetAddress);
    }
    else
    {
        Inet6Address.sin6_family = AF_INET6;
        Inet6Address.sin6_port = htons(Port);
        Inet6Address.sin6_addr = IN6ADDR_LOOPBACK_INIT;
        Address = reinterpret_cast<sockaddr*>(&Inet6Address);
        AddressSize = sizeof(Inet6Address);
    }

    // Start listening on the specified port.
    // TODO: Catch relevant bind errors WSAEACCES, WSAEADDRINUSE and throw as a new hr that will
    // end up being emitted by seccomp as EADDRINUSE.
    THROW_LAST_ERROR_IF(bind(ListenSocket.get(), Address, AddressSize) == SOCKET_ERROR);

    THROW_LAST_ERROR_IF(listen(ListenSocket.get(), -1) == SOCKET_ERROR);

    WSL_LOG("PortRelayBind", TraceLoggingValue(Family, "family"), TraceLoggingValue(Port, "port"), TraceLoggingLevel(WINEVENT_LEVEL_VERBOSE));

    return ListenSocket;
}

void wsl::windows::wslrelay::localhost::Relay::PortListenerAsync(std::shared_ptr<LX_PORT_LISTENER_THREAD_CONTEXT> Arguments) const
try
{
    // Begin accepting connections until the relay is stopped.

    while (!Arguments->ExitEvent.is_signaled())
    {
        std::optional<wil::unique_socket> InetSocket;
        try
        {
            InetSocket = m_Operations.Accept(Arguments->ListenSocket.get(), Arguments->ExitEvent.get());
        }
        catch (...)
        {
            const auto hr = wil::ResultFromCaughtException();
            if (hr == HRESULT_FROM_WIN32(WSAECONNRESET) || hr == HRESULT_FROM_WIN32(WSAECONNABORTED))
            {
                continue;
            }

            if (hr != HRESULT_FROM_WIN32(WSAENOBUFS))
            {
                throw;
            }

            LOG_CAUGHT_EXCEPTION();
            if (Arguments->ExitEvent.wait(m_Operations.RetryDelay()))
            {
                break;
            }

            continue;
        }

        if (!InetSocket)
        {
            break; // Exit event was signaled, exit.
        }

        WSL_LOG("PortRelayUsage", TraceLoggingValue(Arguments->Family, "family"), TraceLoggingValue(Arguments->Port, "port"), TraceLoggingLevel(WINEVENT_LEVEL_INFO));
        m_Operations.Forward(*Arguments, std::move(*InetSocket));
    }
}
CATCH_LOG()

static void ForwardConnection(const LX_PORT_LISTENER_THREAD_CONTEXT& Listener, wil::unique_socket InetSocket)
{
    // Established connections must not retain the port's listening socket.
    auto RelayThread = std::thread([VmId = Listener.VmId,
                                    HvSocketPort = Listener.HvSocketPort,
                                    Family = Listener.Family,
                                    Port = Listener.Port,
                                    InetSocket = std::move(InetSocket)]() {
        try
        {
            wsl::windows::common::wslutil::SetThreadDescription(L"Port relay");
            constexpr DWORD c_noDelay = 1;
            THROW_LAST_ERROR_IF(
                setsockopt(InetSocket.get(), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&c_noDelay), sizeof(c_noDelay)) == SOCKET_ERROR);

            const auto HvSocket = wsl::windows::common::hvsocket::Connect(VmId, HvSocketPort);
            LX_INIT_START_SOCKET_RELAY Message{};
            Message.Header.MessageType = LxInitMessageStartSocketRelay;
            Message.Header.MessageSize = sizeof(Message);
            Message.Family = Family;
            Message.Port = Port;
            Message.BufferSize = LOCALHOST_RELAY_BUFFER_SIZE;
            wsl::windows::common::socket::Send(HvSocket.get(), gslhelpers::struct_as_bytes(Message));
            wsl::windows::common::relay::SocketRelay(InetSocket.get(), HvSocket.get(), Message.BufferSize);
        }
        CATCH_LOG()
    });

    RelayThread.detach();
}

struct PortRelay
{
    wil::unique_socket ListenSocket;
    uint32_t LinuxPort;
    uint32_t RelayPort;
    wil::unique_event AcceptEvent{wil::EventOptions::None};
    OVERLAPPED Overlapped{};
    bool Pending = false;
    wil::unique_socket PendingSocket;
    int Family;
    CHAR AcceptBuffer[2 * sizeof(SOCKADDR_STORAGE)]{};

    PortRelay(wil::unique_socket&& ListenSocket, uint32_t LinuxPort, uint32_t RelayPort, int Family) :
        ListenSocket(std::move(ListenSocket)), LinuxPort(LinuxPort), RelayPort(RelayPort), Family(Family)
    {
        Overlapped.hEvent = AcceptEvent.get();
    }

    ~PortRelay()
    {
        if (Pending) // Cancel pending accept(), if any.
        {
            DWORD bytesProcessed;
            DWORD flagsReturned;
            CancelIoEx(reinterpret_cast<HANDLE>(ListenSocket.get()), &Overlapped);
            WSAGetOverlappedResult(ListenSocket.get(), &Overlapped, &bytesProcessed, TRUE, &flagsReturned);
        }
    }

    void LaunchRelay(const GUID& VmId)
    {
        WI_VERIFY(PendingSocket);

        std::thread thread{
            [WindowsSocket = std::move(PendingSocket), LinuxPort = LinuxPort, RelayPort = RelayPort, Family = Family, VmId = VmId]() {
                try
                {
                    WSL_LOG(
                        "StartPortRelay",
                        TraceLoggingValue(LinuxPort, "LinuxPort"),
                        TraceLoggingValue(WindowsSocket.get(), "Socket"),
                        TraceLoggingValue(Family, "Family"));

                    RunRelay(WindowsSocket.get(), VmId, LinuxPort, RelayPort, Family);
                }
                CATCH_LOG();

                WSL_LOG(
                    "StopPortRelay",
                    TraceLoggingValue(LinuxPort, "LinuxPort"),
                    TraceLoggingValue(WindowsSocket.get(), "Socket"),
                    TraceLoggingValue(Family, "Family"));
            }};

        thread.detach();
    }

    static void RunRelay(SOCKET WindowsSocket, const GUID& VmId, uint32_t LinuxPort, uint32_t RelayPort, uint32_t Family)
    {
        constexpr DWORD c_noDelay = 1;
        THROW_LAST_ERROR_IF(
            setsockopt(WindowsSocket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&c_noDelay), sizeof(c_noDelay)) == SOCKET_ERROR);

        wsl::shared::SocketChannel channel(wsl::windows::common::hvsocket::Connect(VmId, RelayPort), "SocketRelay");

        WI_VERIFY(Family == AF_INET || Family == AF_INET6);
        LX_INIT_START_SOCKET_RELAY message{};
        message.Port = LinuxPort;
        message.Family = Family == AF_INET ? LX_AF_INET : LX_AF_INET6;
        message.BufferSize = LOCALHOST_RELAY_BUFFER_SIZE;
        channel.SendMessage(message);

        wsl::windows::common::relay::SocketRelay(WindowsSocket, channel.Socket(), message.BufferSize);
    }

    // Completes the overlapped AcceptEx initiated by ScheduleAccept, and sets accept context on the accepted socket.
    void CompleteAccept()
    {
        Pending = false;

        DWORD bytes{};
        DWORD flags{};
        if (!WSAGetOverlappedResult(ListenSocket.get(), &Overlapped, &bytes, false, &flags))
        {
            THROW_WIN32(WSAGetLastError());
        }

        // Set the accept context to mark the socket as connected.
        wsl::windows::common::socket::SetAcceptContext(PendingSocket.get(), ListenSocket.get());
    }

    // If the accept completes immediately, accept context will be set on the accepted socket.
    bool ScheduleAccept()
    {
        WI_VERIFY(!Pending);

        PendingSocket.reset(WSASocket(Family, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED));
        memset(AcceptBuffer, 0, sizeof(AcceptBuffer));
        DWORD BytesReturned{};
        if (!AcceptEx(ListenSocket.get(), PendingSocket.get(), AcceptBuffer, 0, sizeof(SOCKADDR_STORAGE), sizeof(SOCKADDR_STORAGE), &BytesReturned, &Overlapped))
        {
            const int error = WSAGetLastError();
            THROW_HR_IF(HRESULT_FROM_WIN32(error), error != WSA_IO_PENDING);

            Pending = true;
            return false;
        }

        // Set the accept context to mark the socket as connected.
        wsl::windows::common::socket::SetAcceptContext(PendingSocket.get(), ListenSocket.get());
        return true;
    }
};

std::shared_ptr<PortRelay> CreatePortListener(uint16_t WindowsPort, uint16_t LinuxPort, uint32_t RelayPort, int Family)
{
    wil::unique_socket ListenSocket(WSASocket(Family, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED));

    THROW_LAST_ERROR_IF(!ListenSocket);

    constexpr BOOLEAN On = true;
    THROW_LAST_ERROR_IF(setsockopt(ListenSocket.get(), SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&On), sizeof(On)) == SOCKET_ERROR);

    sockaddr* Address{};
    sockaddr_in InetAddress{};
    sockaddr_in6 Inet6Address{};
    DWORD AddressSize{};
    if (Family == AF_INET)
    {
        InetAddress.sin_family = AF_INET;
        InetAddress.sin_port = htons(WindowsPort);
        InetAddress.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        Address = reinterpret_cast<sockaddr*>(&InetAddress);
        AddressSize = sizeof(InetAddress);
    }
    else
    {
        Inet6Address.sin6_family = AF_INET6;
        Inet6Address.sin6_port = htons(WindowsPort);
        Inet6Address.sin6_addr = IN6ADDR_LOOPBACK_INIT;
        Address = reinterpret_cast<sockaddr*>(&Inet6Address);
        AddressSize = sizeof(Inet6Address);
    }

    THROW_LAST_ERROR_IF(bind(ListenSocket.get(), Address, AddressSize) == SOCKET_ERROR);
    THROW_LAST_ERROR_IF(listen(ListenSocket.get(), -1) == SOCKET_ERROR);

    return std::make_shared<PortRelay>(std::move(ListenSocket), LinuxPort, RelayPort, Family);
}

void AcceptThread(std::vector<std::shared_ptr<PortRelay>>& ports, const GUID& VmId, HANDLE ExitEvent)
{
    while (true)
    {
        // First make sure that all the accept() are scheduled
        std::vector<HANDLE> events{ExitEvent};
        for (auto& e : ports)
        {
            if (!e->Pending)
            {
                while (e->ScheduleAccept())
                {
                    e->LaunchRelay(VmId); // Start the relay if accept completes immediately.
                }
            }

            events.push_back(e->AcceptEvent.get());
        }

        // WaitForMultipleObjects supports at most MAXIMUM_WAIT_OBJECTS (64) handles.
        auto result = WaitForMultipleObjects(static_cast<DWORD>(events.size()), events.data(), false, INFINITE);
        THROW_LAST_ERROR_IF(result == WAIT_FAILED);

        if (result == 0) // If the exit event is signaled, leave the loop
        {
            break;
        }

        // Otherwise complete the accept and start a relay
        try
        {
            ports[result - 1]->CompleteAccept();
            ports[result - 1]->LaunchRelay(VmId);
        }
        CATCH_LOG();
    }
}

std::optional<WSLC_MAP_PORT> ReceiveServiceMessage()
{
    WSLC_MAP_PORT message{};

    DWORD bytesRead{};
    if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), &message, sizeof(message), &bytesRead, nullptr))
    {
        LOG_LAST_ERROR();
        return {};
    }
    else if (bytesRead == 0)
    {
        return {};
    }

    WI_ASSERT(message.Header.MessageSize == sizeof(message));
    WI_ASSERT(message.Header.MessageType == LxMessageWSLCMapPort);
    return message;
}

void wsl::windows::wslrelay::localhost::RunWSLCPortRelay(const GUID& VmId, uint32_t RelayPort, HANDLE ExitEvent)
{
    std::map<std::tuple<uint16_t, uint32_t>, std::shared_ptr<PortRelay>> ports;

    std::thread acceptThread;
    wil::unique_event acceptThreadEvent{wil::EventOptions::ManualReset};

    auto stopAcceptThread = [&]() {
        if (acceptThread.joinable())
        {
            acceptThreadEvent.SetEvent();
            acceptThread.join();
            acceptThread = {};
            acceptThreadEvent.ResetEvent();
        }
    };

    auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { stopAcceptThread(); });

    while (true)
    {
        // Receive a message
        auto message = ReceiveServiceMessage();
        if (!message.has_value())
        {
            return;
        }

        std::tuple<uint16_t, uint16_t> key{message->WindowsPort, message->AddressFamily};

        HRESULT result = E_UNEXPECTED;
        auto sendResponse = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
            WSL_LOG(
                "PortMapping",
                TraceLoggingValue(result, "Result"),
                TraceLoggingValue(message->AddressFamily, "Family"),
                TraceLoggingValue(message->WindowsPort, "WindowsPort"),
                TraceLoggingValue(message->LinuxPort, "LinuxPort"),
                TraceLoggingValue(message->Stop, "Remove"));

            THROW_LAST_ERROR_IF(!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), &result, sizeof(result), nullptr, nullptr));
        });

        // Check if the binding is valid.
        bool update = false;
        auto it = ports.find(key);
        if (message->Stop)
        {
            if (it == ports.end())
            {
                result = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
                continue;
            }
            else
            {
                ports.erase(it);
                update = true;
            }
        }
        else
        {
            if (it != ports.end())
            {
                result = HRESULT_FROM_WIN32(WSAEADDRINUSE);
                continue;
            }
            else
            {
                // WaitForMultipleObjects supports at most MAXIMUM_WAIT_OBJECTS (64) handles.
                // Reject the mapping if adding it would exceed the limit (1 handle reserved for the exit event).
                constexpr size_t c_maxPorts = MAXIMUM_WAIT_OBJECTS - 1;
                if (ports.size() >= c_maxPorts)
                {
                    result = HRESULT_FROM_WIN32(ERROR_TOO_MANY_OPEN_FILES);
                    continue;
                }

                try
                {
                    ports.emplace(key, CreatePortListener(message->WindowsPort, message->LinuxPort, RelayPort, message->AddressFamily));
                    update = true;
                }
                catch (...)
                {
                    result = wil::ResultFromCaughtException();
                    if (result == HRESULT_FROM_WIN32(WSAEACCES))
                    {
                        // Translate WSAEACCES to WSAEADDRINUSE to match the virtionet behavior.
                        result = HRESULT_FROM_WIN32(WSAEADDRINUSE);
                    }

                    continue;
                }
            }
        }

        // Update the ports list
        if (update)
        {
            stopAcceptThread();
        }

        // Start the accept thread, if needed
        if (!acceptThread.joinable())
        {
            std::vector<std::shared_ptr<PortRelay>> relays;
            for (auto& e : ports)
            {
                relays.emplace_back(e.second);
            }

            acceptThread = std::thread([&, relays = std::move(relays)]() mutable {
                try
                {
                    AcceptThread(relays, VmId, acceptThreadEvent.get());
                }
                CATCH_LOG();
            });
        }

        result = S_OK;
    }
}
