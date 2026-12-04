// Copyright (C) Microsoft Corporation. All rights reserved.

#include <arpa/inet.h>
#include <sys/epoll.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include "RuntimeErrorWithSourceLocation.h"
#include "DnsServer.h"
#include "Syscall.h"
#include "util.h"

// Port used by DNS server
constexpr int c_dnsServerPort = 53;
// Max number of events to be returned by epoll_wait()
constexpr int c_epollWaitMaxEvents = 100;
// Maximum size of DNS over UDP requests is 4096 bytes (max size is reached for EDNS UDP requests)
constexpr int c_maxUdpDnsBufferSize = 4096;
// Maximum time to wait for a tunneled UDP DNS response
constexpr auto c_udpRequestTimeout = std::chrono::seconds{60};
// Maximum idle time for a tunneled TCP DNS connection
constexpr auto c_tcpConnectionTimeout = std::chrono::seconds{60};
// High-bit tag in epoll_event.data.u64 to distinguish TCP connection IDs from fixed listen/pipe fds
constexpr uint64_t c_epollTcpConnectionTag = 1ULL << 63;
// Max number of pending connections in the TCP listen queue
constexpr int c_maxListenBacklog = 1000;

DnsServer::DnsServer(DnsTunnelingCallback&& tunnelDnsRequest) : m_tunnelDnsRequest(std::move(tunnelDnsRequest))
{
}

DnsServer::~DnsServer() noexcept
{
    Stop();
}

void DnsServer::Start(const std::string& ipAddress) noexcept
try
{
    // Create epoll handler fd. 0 represents default flags
    m_epollFd = Syscall(epoll_create1, 0);

    StartUdpDnsServer(ipAddress);
    StartTcpDnsServer(ipAddress);

    // Create and register the shutdown pipe with epoll
    m_shutdownServerLoopPipe = wil::unique_pipe::create(0);

    epoll_event event{};
    event.events = EPOLLIN;
    event.data.fd = m_shutdownServerLoopPipe.read().get();
    Syscall(epoll_ctl, m_epollFd.get(), EPOLL_CTL_ADD, m_shutdownServerLoopPipe.read().get(), &event);

    // Start server loop
    m_serverThread = std::thread([this]() { ServerLoop(); });
}
CATCH_LOG()

void DnsServer::StartUdpDnsServer(const std::string& ipAddress) noexcept
try
{
    sockaddr_in serverAddr{};

    serverAddr.sin_family = AF_INET;
    Syscall(inet_pton, AF_INET, ipAddress.c_str(), &serverAddr.sin_addr);
    serverAddr.sin_port = htons(c_dnsServerPort);

    // Create IPv4 UDP socket
    m_udpSocket = Syscall(socket, AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);

    // Bind socket
    Syscall(bind, m_udpSocket.get(), reinterpret_cast<sockaddr*>(&serverAddr), sizeof(serverAddr));

    // Configure epoll to track the UDP socket. EPOLLIN is used to get epoll notifications
    // whenever there is data available to be read from the socket
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.fd = m_udpSocket.get();
    Syscall(epoll_ctl, m_epollFd.get(), EPOLL_CTL_ADD, m_udpSocket.get(), &event);

    GNS_LOG_INFO("Successfully started UDP server on IP {}", ipAddress.c_str());
}
CATCH_LOG()

void DnsServer::StartTcpDnsServer(const std::string& ipAddress) noexcept
try
{
    sockaddr_in serverAddr{};

    serverAddr.sin_family = AF_INET;
    Syscall(inet_pton, AF_INET, ipAddress.c_str(), &serverAddr.sin_addr);
    serverAddr.sin_port = htons(c_dnsServerPort);

    // Create IPv4 TCP socket
    m_tcpListenSocket = Syscall(socket, AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);

    // Bind socket
    Syscall(bind, m_tcpListenSocket.get(), reinterpret_cast<sockaddr*>(&serverAddr), sizeof(serverAddr));

    // Listen for incoming connections
    Syscall(listen, m_tcpListenSocket.get(), c_maxListenBacklog);

    // Configure epoll to track the TCP listening socket. EPOLLIN is used to get epoll notifications
    // whenever there is a new incoming TCP connection.
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.fd = m_tcpListenSocket.get();
    Syscall(epoll_ctl, m_epollFd.get(), EPOLL_CTL_ADD, m_tcpListenSocket.get(), &event);

    GNS_LOG_INFO("Successfully started TCP server on IP {}", ipAddress.c_str());
}
CATCH_LOG();

void DnsServer::HandleUdpDnsResponse(const gsl::span<gsl::byte> dnsBuffer, const LX_GNS_DNS_CLIENT_IDENTIFIER& dnsClientIdentifier) noexcept
try
{
    GNS_LOG_INFO("New UDP DNS response DNS buffer size: {}, UDP request id: {}", dnsBuffer.size(), dnsClientIdentifier.DnsClientId);

    std::scoped_lock<std::mutex> lock{m_udpLock};

    auto it = m_udpRequests.find(dnsClientIdentifier.DnsClientId);
    if (it == m_udpRequests.end())
    {
        GNS_LOG_ERROR("Received a response for a UDP request that is not tracked, UDP request id: {}", dnsClientIdentifier.DnsClientId);
        return;
    }

    // Stop tracking the request, irrespective of the DNS response being successfully sent
    const auto removeDnsRequest = wil::scope_exit([&] {
        m_udpRequestExpirations.erase(it->second.m_expiration);
        m_udpRequests.erase(it);
    });

    if (dnsBuffer.empty())
    {
        return;
    }

    sockaddr_in& remoteAddr = it->second.m_remoteAddress;

    // Send DNS response buffer back to the Linux DNS client
    int bufferSize = dnsBuffer.size();
    int totalBytesSent = 0;

    while (totalBytesSent < bufferSize)
    {
        int bytesSent = Syscall(
            sendto, m_udpSocket.get(), dnsBuffer.data() + totalBytesSent, bufferSize - totalBytesSent, 0, reinterpret_cast<sockaddr*>(&remoteAddr), sizeof(remoteAddr));
        totalBytesSent += bytesSent;
    }
}
CATCH_LOG()

void DnsServer::HandleTcpDnsResponse(const gsl::span<gsl::byte> dnsBuffer, const LX_GNS_DNS_CLIENT_IDENTIFIER& dnsClientIdentifier) noexcept
try
{
    GNS_LOG_INFO(
        "New TCP DNS response "
        "DNS buffer size: {}, TCP connection id: {}",
        dnsBuffer.size(),
        dnsClientIdentifier.DnsClientId);

    std::scoped_lock<std::mutex> lock{m_tcpLock};

    auto it = m_tcpConnectionContexts.find(dnsClientIdentifier.DnsClientId);
    if (it == m_tcpConnectionContexts.end())
    {
        GNS_LOG_ERROR("Received a response for an untracked TCP connection id: {}", dnsClientIdentifier.DnsClientId);
        return;
    }

    // An empty buffer signals an unrecoverable failure on the Windows side; close the TCP connection.
    if (dnsBuffer.empty())
    {
        GNS_LOG_INFO("Closing TCP connection id: {} after DNS resolution failure", dnsClientIdentifier.DnsClientId);
        RemoveTcpConnectionLocked(it);
        return;
    }

    auto removeConnectionOnError = wil::scope_exit([&] { RemoveTcpConnectionLocked(it); });

    auto tcpConnection = it->second->m_tcpConnection.get();

    // Send DNS response buffer back to the Linux DNS client.
    //
    // Note: there might be more DNS requests sent on the same TCP connection. The DNS protocol allows sending the responses in a
    // different order than the order of the corresponding DNS requests.
    int bufferSize = dnsBuffer.size();
    int totalBytesSent = 0;

    while (totalBytesSent < bufferSize)
    {
        int bytesSent = Syscall(send, tcpConnection, dnsBuffer.data() + totalBytesSent, bufferSize - totalBytesSent, MSG_NOSIGNAL);
        totalBytesSent += bytesSent;
    }

    RefreshTcpConnectionExpirationLocked(*it->second);
    removeConnectionOnError.release();
}
CATCH_LOG()

void DnsServer::HandleNewTcpConnection() noexcept
try
{
    std::scoped_lock<std::mutex> lock{m_tcpLock};

    // Accept new connection. Mark connection socket as non-blocking
    wil::unique_fd connectionFd = Syscall(accept4, m_tcpListenSocket.get(), nullptr, nullptr, SOCK_NONBLOCK);

    // Get next connection id. If value reaches UINT_MAX + 1 it will be automatically reset to 0
    const auto connectionId = m_currentTcpConnectionId++;

    const auto expiration = std::chrono::steady_clock::now() + c_tcpConnectionTimeout;
    const auto expirationIt = m_tcpConnectionExpirations.emplace(m_tcpConnectionExpirations.end(), expiration, connectionId);
    auto removeExpirationOnError = wil::scope_exit([&] { m_tcpConnectionExpirations.erase(expirationIt); });

    // Track the new connection
    auto [it, inserted] = m_tcpConnectionContexts.emplace(
        connectionId, std::make_unique<DnsServer::TcpConnectionContext>(connectionId, std::move(connectionFd), expirationIt));
    THROW_UNEXPECTED_IF(!inserted);
    auto& localContext = it->second;

    removeExpirationOnError.release();
    auto removeContextOnError = wil::scope_exit([&] { RemoveTcpConnectionLocked(it); });

    // Register the new connection with epoll. EPOLLIN is used to get epoll notifications
    // whenever there is new data on the TCP connection.
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.u64 = c_epollTcpConnectionTag | connectionId;
    Syscall(epoll_ctl, m_epollFd.get(), EPOLL_CTL_ADD, localContext->m_tcpConnection.get(), &event);

    removeContextOnError.release();
}
CATCH_LOG();

void DnsServer::HandleNewTcpData(uint32_t connectionId) noexcept
try
{
    std::vector<gsl::byte> dnsRequest;
    uint32_t tcpConnectionId{};

    // Scoped m_tcpLock
    {
        std::scoped_lock<std::mutex> lock{m_tcpLock};

        auto it = m_tcpConnectionContexts.find(connectionId);
        if (it == m_tcpConnectionContexts.end())
        {
            return;
        }

        auto* context = it->second.get();

        // In case of any failure reading data, close the connection and stop tracking it.
        // Note: Closing the connection automatically unregisters it from epoll.
        auto removeConnectionOnError = wil::scope_exit([&] { RemoveTcpConnectionLocked(it); });

        // Read the remaining bytes of the current DNS request
        int bytesReceived = Syscall(
            recv,
            context->m_tcpConnection.get(),
            context->m_currentDnsRequest.data() + context->m_currentRequestOffset,
            context->m_currentDnsRequest.size() - context->m_currentRequestOffset,
            0);

        // 0 bytes received indicates connection was closed by the TCP client
        if (bytesReceived == 0)
        {
            return;
        }

        RefreshTcpConnectionExpirationLocked(*context);
        context->m_currentRequestOffset += bytesReceived;

        if (context->m_currentRequestOffset == context->m_currentDnsRequest.size())
        {
            // We read the 2 bytes that represent the DNS request length
            // Resize buffer to fit the entire DNS request (2 bytes storing the request length + the actual DNS request)
            if (context->m_currentDnsRequest.size() == c_byteCountTcpRequestLength)
            {
                uint16_t dnsRequestLength = 0;
                memcpy(&dnsRequestLength, context->m_currentDnsRequest.data(), c_byteCountTcpRequestLength);
                // The request length is stored in network byte order
                dnsRequestLength = ntohs(dnsRequestLength);
                if (dnsRequestLength == 0)
                {
                    return;
                }

                context->m_currentDnsRequest.resize(c_byteCountTcpRequestLength + dnsRequestLength);
            }
            // We read a full DNS request
            else
            {
                // Move request to a local variable
                dnsRequest = std::move(context->m_currentDnsRequest);
                tcpConnectionId = context->m_connectionId;

                // Reset state to prepare for the next DNS request on the connection (if any)
                context->m_currentRequestOffset = 0;
                context->m_currentDnsRequest.resize(c_byteCountTcpRequestLength);
            }
        }

        removeConnectionOnError.release();
    }

    if (!dnsRequest.empty())
    {
        // Tunnel request to Windows
        LX_GNS_DNS_CLIENT_IDENTIFIER dnsClientIdentifier{};
        dnsClientIdentifier.DnsClientId = tcpConnectionId;
        dnsClientIdentifier.Protocol = IPPROTO_TCP;

        GNS_LOG_INFO("New TCP DNS request DNS buffer size: {}, TCP connection id: {}", dnsRequest.size(), dnsClientIdentifier.DnsClientId);

        m_tunnelDnsRequest(gsl::make_span(dnsRequest), dnsClientIdentifier);
    }
}
CATCH_LOG();

void DnsServer::HandleDnsResponse(const gsl::span<gsl::byte> dnsBuffer, const LX_GNS_DNS_CLIENT_IDENTIFIER& dnsClientIdentifier) noexcept
try
{
    switch (dnsClientIdentifier.Protocol)
    {
    case IPPROTO_UDP:
    {
        HandleUdpDnsResponse(dnsBuffer, dnsClientIdentifier);
        break;
    }
    case IPPROTO_TCP:
    {
        HandleTcpDnsResponse(dnsBuffer, dnsClientIdentifier);
        break;
    }

    default:
    {
        GNS_LOG_ERROR("Unexpected DNS protocol {}", dnsClientIdentifier.Protocol);
        break;
    }
    }
}
CATCH_LOG()

void DnsServer::RefreshTcpConnectionExpirationLocked(TcpConnectionContext& context) noexcept
{
    context.m_expiration->first = std::chrono::steady_clock::now() + c_tcpConnectionTimeout;
    m_tcpConnectionExpirations.splice(m_tcpConnectionExpirations.end(), m_tcpConnectionExpirations, context.m_expiration);
}

void DnsServer::RemoveTcpConnectionLocked(std::map<uint32_t, std::unique_ptr<TcpConnectionContext>>::iterator it) noexcept
{
    m_tcpConnectionExpirations.erase(it->second->m_expiration);
    m_tcpConnectionContexts.erase(it);
}

int DnsServer::ExpireRequestsAndGetTimeout() noexcept
{
    const int udpTimeout = ExpireUdpRequestsAndGetTimeout();
    const int tcpTimeout = ExpireTcpConnectionsAndGetTimeout();

    if (udpTimeout < 0)
    {
        return tcpTimeout;
    }

    if (tcpTimeout < 0)
    {
        return udpTimeout;
    }

    return std::min(udpTimeout, tcpTimeout);
}

int DnsServer::ExpireUdpRequestsAndGetTimeout() noexcept
{
    std::scoped_lock<std::mutex> lock{m_udpLock};
    const auto now = std::chrono::steady_clock::now();

    while (!m_udpRequestExpirations.empty() && m_udpRequestExpirations.front().first <= now)
    {
        m_udpRequests.erase(m_udpRequestExpirations.front().second);
        m_udpRequestExpirations.pop_front();
    }

    if (m_udpRequestExpirations.empty())
    {
        return -1;
    }

    return static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(m_udpRequestExpirations.front().first - now).count());
}

int DnsServer::ExpireTcpConnectionsAndGetTimeout() noexcept
{
    std::scoped_lock<std::mutex> lock{m_tcpLock};
    const auto now = std::chrono::steady_clock::now();

    while (!m_tcpConnectionExpirations.empty() && m_tcpConnectionExpirations.front().first <= now)
    {
        const auto connectionId = m_tcpConnectionExpirations.front().second;
        m_tcpConnectionContexts.erase(connectionId);
        m_tcpConnectionExpirations.pop_front();
    }

    if (m_tcpConnectionExpirations.empty())
    {
        return -1;
    }

    return static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(m_tcpConnectionExpirations.front().first - now).count());
}

void DnsServer::ServerLoop() noexcept
{
    UtilSetThreadName("DnsServer");

    epoll_event events[c_epollWaitMaxEvents];
    memset(events, 0, sizeof(events));

    for (;;)
    {
        try
        {
            // A fixed number of events is requested from epoll_wait (c_epollWaitMaxEvents). In case the number of ready events is
            // greater than c_epollWaitMaxEvents, epoll will round-robin through the ready events until we get a notification for all of them.
            const auto timeout = ExpireRequestsAndGetTimeout();
            size_t numReadyEvents = Syscall(epoll_wait, m_epollFd.get(), events, c_epollWaitMaxEvents, timeout);

            // No event
            if (numReadyEvents == 0)
            {
                continue;
            }

            for (size_t index = 0; index < numReadyEvents; index++)
            {
                // Tagged TCP connection events must be checked before comparing data.fd, since data.fd aliases the low 32 bits.
                if ((events[index].data.u64 & c_epollTcpConnectionTag) != 0)
                {
                    HandleNewTcpData(static_cast<uint32_t>(events[index].data.u64 & ~c_epollTcpConnectionTag));
                }
                // Notification for the shutdown pipe == the server needs to exit
                else if (events[index].data.fd == m_shutdownServerLoopPipe.read().get())
                {
                    return;
                }
                // Notification for the listen socket == a new incoming TCP connection
                else if (events[index].data.fd == m_tcpListenSocket.get())
                {
                    HandleNewTcpConnection();
                }
                // Notification for the UDP socket == There is data to be read from the UDP socket, indicating a new DNS request was received
                else if (events[index].data.fd == m_udpSocket.get())
                {
                    HandleUdpDnsRequest();
                }
            }
        }
        CATCH_LOG()
    }
}

void DnsServer::HandleUdpDnsRequest() noexcept
try
{
    static std::array<gsl::byte, c_maxUdpDnsBufferSize> s_dnsBuffer;

    gsl::span<gsl::byte> dnsRequest;
    uint32_t udpRequestId{};

    // Scoped m_udpLock
    {
        std::scoped_lock<std::mutex> lock{m_udpLock};

        // Since we only configure an IPv4 DNS server in Linux, we expect all Linux DNS clients to use IPv4 addresses
        sockaddr_in remoteAddr{};
        socklen_t remoteAddrLen = sizeof(remoteAddr);

        // Read the DNS request
        int bytesReceived = Syscall(
            recvfrom, m_udpSocket.get(), s_dnsBuffer.data(), c_maxUdpDnsBufferSize, 0, reinterpret_cast<sockaddr*>(&remoteAddr), &remoteAddrLen);

        if (bytesReceived == 0)
        {
            GNS_LOG_ERROR("recvfrom returned 0 bytes");
            return;
        }

        // Get next request id. If value reaches UINT_MAX + 1 it will be automatically reset to 0
        const auto requestId = m_currentUdpRequestId++;

        GNS_LOG_INFO(
            "New UDP DNS request DNS client IP: {}, DNS client port {}, DNS buffer size: {}, UDP request id: {}",
            Address::FromBinary(AF_INET, 0, &remoteAddr.sin_addr).Addr().c_str(),
            ntohs(remoteAddr.sin_port),
            bytesReceived,
            requestId);

        // Move request to a local variable
        dnsRequest = std::move(gsl::make_span(s_dnsBuffer).subspan(0, bytesReceived));
        udpRequestId = requestId;

        // Track the request
        const auto expiration = std::chrono::steady_clock::now() + c_udpRequestTimeout;
        const auto expirationIt = m_udpRequestExpirations.emplace(m_udpRequestExpirations.end(), expiration, requestId);
        auto removeExpirationOnError = wil::scope_exit([&] { m_udpRequestExpirations.erase(expirationIt); });

        const auto [_, inserted] = m_udpRequests.emplace(requestId, UdpRequestContext{remoteAddr, expirationIt});
        THROW_UNEXPECTED_IF(!inserted);

        removeExpirationOnError.release();
    }

    if (!dnsRequest.empty())
    {
        auto removeRequestOnError = wil::scope_exit([&] {
            std::scoped_lock<std::mutex> lock{m_udpLock};
            const auto it = m_udpRequests.find(udpRequestId);
            if (it != m_udpRequests.end())
            {
                m_udpRequestExpirations.erase(it->second.m_expiration);
                m_udpRequests.erase(it);
            }
        });

        // Tunnel request to Windows
        LX_GNS_DNS_CLIENT_IDENTIFIER dnsClientIdentifier{};
        dnsClientIdentifier.Protocol = IPPROTO_UDP;
        dnsClientIdentifier.DnsClientId = udpRequestId;

        m_tunnelDnsRequest(dnsRequest, dnsClientIdentifier);

        removeRequestOnError.release();
    }
}
CATCH_LOG()

void DnsServer::Stop() noexcept
try
{
    GNS_LOG_INFO("stopping DNS server");

    // Signal the server loop to stop by closing the write fd of the pipe
    m_shutdownServerLoopPipe.write().reset();

    if (m_serverThread.joinable())
    {
        m_serverThread.join();
    }
}
CATCH_LOG()