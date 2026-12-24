// Copyright (C) Microsoft Corporation. All rights reserved.

#include <algorithm>
#include <filesystem>
#include <optional>
#include <iostream>
#include <linux/audit.h> /* Definition of AUDIT_* constants */
#include <linux/sock_diag.h>
#include <linux/inet_diag.h>
#include <linux/net.h>
#include <net/if.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include "common.h" // Needs to be included before sal.h before of __reserved macro
#include "NetlinkTransactionError.h"
#include "GnsPortTracker.h"
#include "lxinitshared.h"
#include "seccomp_defs.h"

// TODO: Include <sys/pidfd.h> and remove this once musl provides it.
// <linux/pidfd.h> cannot be used because it conflicts with musl's <fcntl.h>.
#ifndef PIDFD_THREAD
#define PIDFD_THREAD O_EXCL
#endif

constexpr std::chrono::seconds c_bind_timeout_seconds{60};
constexpr std::chrono::milliseconds c_sock_diag_listing_delay{500};

GnsPortTracker::GnsPortTracker(
    std::shared_ptr<wsl::shared::SocketChannel> hvSocketChannel,
    NetlinkChannel&& netlinkChannel,
    std::shared_ptr<SecCompDispatcher> seccompDispatcher,
    LX_MINI_INIT_NETWORKING_MODE networkingMode) :
    m_hvSocketChannel(std::move(hvSocketChannel)),
    m_channel(std::move(netlinkChannel)),
    m_seccompDispatcher(seccompDispatcher),
    m_networkingMode(networkingMode)
{
    m_networkNamespace = std::filesystem::read_symlink("/proc/self/ns/net").string();
    GNS_LOG_INFO("GnsPortTracker initialized with networking mode ({})", static_cast<int>(m_networkingMode));
}

void GnsPortTracker::RunPortListing()
{
    UtilSetThreadName("GnsPortTracker");

    // The polling of bound sockets is done in a separate thread because
    // sock_diag sometimes fails with EBUSY when a bind() is in progress.
    // Doing this in a separate thread allows the main thread not to be delayed
    // because of transient sock_diag failures

    for (;;)
    {
        // Netlink will sometimes return EBUSY. Don't fail for that
        try
        {
            auto result = ListPortsResult{ListBoundPorts(), Clock::now()};
            m_eventQueue.post(TrackerEvent{std::move(result)});

            m_portListingResume.get();
        }
        catch (const NetlinkTransactionError& e)
        {
            if (e.Error().value_or(0) != -EBUSY)
            {
                std::cerr << "Failed to refresh allocated ports, " << e.what() << std::endl;
            }
        }

        std::this_thread::sleep_for(c_sock_diag_listing_delay);
    }
}

int GnsPortTracker::ProcessSecCompNotification(seccomp_notif* notification)
{
    m_eventQueue.post(TrackerEvent{*notification});
    return m_reply.get();
}

void GnsPortTracker::Run()
{
    // This method consumes seccomp notifications and allows / disallows port allocations
    // depending on wsl core's response.
    // After dealing with a notification it also looks at the bound ports list to check
    // for port deallocation

    std::thread{std::bind(&GnsPortTracker::RunPortListing, this)}.detach();

    bool portListingAwaitingAcknowledgement = false;

    for (;;)
    {
        try
        {
            auto resumeListing = wil::scope_exit([&]() {
                try
                {
                    if (portListingAwaitingAcknowledgement && !m_allocatedPorts.empty())
                    {
                        m_portListingResume.post(true);
                        portListingAwaitingAcknowledgement = false;
                    }
                }
                CATCH_LOG()
            });

            // This single-slot queue blocks producers while occupied, so concurrent seccomp notifications
            // and port-listing results are serialized instead of overwriting one another.
            auto event = m_eventQueue.get();
            if (const auto* notification = std::get_if<seccomp_notif>(&event))
            {
                // Default to denying the syscall if processing throws before establishing a result.
                // A zero result allows the syscall to continue in the kernel.
                int result = EIO;
                auto replyGuard = wil::scope_exit([&]() {
                    try
                    {
                        CompleteRequest(result);
                    }
                    catch (const std::exception& e)
                    {
                        GNS_LOG_ERROR("Failed to complete seccomp request, {}", e.what());
                    }
                });

                if (notification->data.nr == __NR_ioctl)
                {
                    result = HandleInterfaceStateChange(*notification);
                    continue;
                }

                auto bindCall = ReadRequest(*notification);
                if (bindCall.Request.has_value())
                {
                    PortAllocation& allocationRequest = bindCall.Request.value();
                    result = HandleRequest(allocationRequest);
                    if (result == 0)
                    {
                        TrackPort(allocationRequest);
                        GNS_LOG_INFO(
                            "Tracking bind call: family ({}) port ({}) protocol ({})",
                            allocationRequest.Family,
                            allocationRequest.Port,
                            allocationRequest.Protocol);

                        if (bindCall.DualStackRequest.has_value())
                        {
                            TrackDualStackPort(bindCall.DualStackRequest.value());
                        }
                    }
                }
                else
                {
                    // No host reservation is needed. This also allows port-zero binds to complete before resolving the assigned port.
                    result = 0;
                }

                replyGuard.reset();

                if (bindCall.PortZeroBind.has_value())
                {
                    try
                    {
                        const auto& lookup = bindCall.PortZeroBind.value();
                        auto allocation = ResolvePortZeroBind(lookup);
                        if (allocation.has_value())
                        {
                            const auto portResult = HandleRequest(allocation.value());
                            if (portResult == 0)
                            {
                                auto dualStackAllocation = GetDualStackAllocation(allocation.value(), lookup.DuplicatedSocketFd.get());
                                TrackPort(std::move(allocation.value()));

                                if (dualStackAllocation.has_value())
                                {
                                    TrackDualStackPort(dualStackAllocation.value());
                                }
                            }
                            else
                            {
                                GNS_LOG_ERROR(
                                    "Failed to register resolved port-0 bind: family ({}) port ({}) protocol ({}), error {}",
                                    allocation->Family,
                                    allocation->Port,
                                    allocation->Protocol,
                                    portResult);
                            }
                        }
                    }
                    catch (const std::exception& e)
                    {
                        GNS_LOG_ERROR("Failed to resolve port-0 bind, {}", e.what());
                    }
                }
            }
            else
            {
                auto listPortsResult = std::get<ListPortsResult>(std::move(event));
                portListingAwaitingAcknowledgement = true;

                ReconcileAllocatedPorts(listPortsResult.Ports, listPortsResult.Timestamp);
            }
        }
        CATCH_LOG()
    }
}

GnsPortTracker::ActivePorts GnsPortTracker::ListBoundPorts()
{
    ActivePorts ports;

    inet_diag_req_v2 message{};
    message.sdiag_family = AF_INET;
    message.sdiag_protocol = IPPROTO_TCP;
    message.idiag_states = ~0;

    auto onMessage = [&](const NetlinkResponse& response) {
        for (const auto& e : response.Messages<inet_diag_msg>(SOCK_DIAG_BY_FAMILY))
        {
            const auto* payload = e.Payload();
            ports.PortProtocolPairs.emplace(ntohs(payload->id.idiag_sport), static_cast<int>(message.sdiag_protocol));

            in6_addr address = {};
            if (payload->idiag_family == AF_INET6)
            {
                static_assert(sizeof(address.s6_addr32) == 16);
                static_assert(sizeof(address.s6_addr32) == sizeof(payload->id.idiag_src));
                memcpy(address.s6_addr32, payload->id.idiag_src, sizeof(address.s6_addr32));
            }
            else
            {
                address.s6_addr32[0] = payload->id.idiag_src[0];
            }

            ports.FullAllocations.emplace(
                ntohs(payload->id.idiag_sport), static_cast<int>(payload->idiag_family), static_cast<int>(message.sdiag_protocol), address);

            if (!IsMirroredMode() && payload->idiag_family == AF_INET6 && IN6_IS_ADDR_UNSPECIFIED(&address))
            {
                try
                {
                    const auto ipv6Only = e.Attributes<uint8_t>(INET_DIAG_SKV6ONLY);
                    if (ipv6Only.size() == 1 && *ipv6Only.front() == 0)
                    {
                        in6_addr ipv4Address = {};
                        ports.FullAllocations.emplace(ntohs(payload->id.idiag_sport), AF_INET, static_cast<int>(message.sdiag_protocol), ipv4Address);
                    }
                }
                catch (const NetlinkParseException& exception)
                {
                    GNS_LOG_ERROR("Failed to read bound socket IPv6-only attribute: {}", exception.what());
                }
            }
        }
    };

    {
        auto transaction = m_channel.CreateTransaction(message, SOCK_DIAG_BY_FAMILY, NLM_F_DUMP);
        transaction.Execute(onMessage);
    }

    message.sdiag_family = AF_INET6;
    {
        auto transaction = m_channel.CreateTransaction(message, SOCK_DIAG_BY_FAMILY, NLM_F_DUMP);
        transaction.Execute(onMessage);
    }

    message.sdiag_protocol = IPPROTO_UDP;
    message.sdiag_family = AF_INET;
    {
        auto transaction = m_channel.CreateTransaction(message, SOCK_DIAG_BY_FAMILY, NLM_F_DUMP);
        transaction.Execute(onMessage);
    }

    message.sdiag_family = AF_INET6;
    {
        auto transaction = m_channel.CreateTransaction(message, SOCK_DIAG_BY_FAMILY, NLM_F_DUMP);
        transaction.Execute(onMessage);
    }

    return ports;
}

void GnsPortTracker::ReconcileAllocatedPorts(const ActivePorts& Ports, Clock::time_point Timestamp)
{
    // Because there's no way to get notified when the bind() call actually completes, it' possible
    // that this method is called before the bind() completion and so the port allocation may not be visible yet.
    // To avoid deallocating ports that simply haven't been done allocating yet, m_allocatedPorts stores a timeout
    // that prevents deallocating the port unless:
    //
    // - The port has been seen to be allocated (if so, then the timeout is empty)
    // - The timeout has expired

    for (auto it = m_allocatedPorts.begin(); it != m_allocatedPorts.end();)
    {
        bool portStillActive = false;
        if (IsMirroredMode())
        {
            // In mirrored mode, match by port+protocol only. Sockets can use a source port even though an explicit
            // bind() was not made for that port. As long as there is a socket using the source port, we should not
            // deallocate it yet.
            //
            // For example, a listening socket on port X and a connection socket accepted from that listening socket
            // will both use port X. Even if the listening socket is closed the connection socket may still be using
            // the same port.
            portStillActive = Ports.PortProtocolPairs.contains({it->first.Port, it->first.Protocol});
        }
        else
        {
            // In other modes, match by full allocation (port+family+protocol+address).
            portStillActive = Ports.FullAllocations.contains(it->first);
        }

        if (!portStillActive)
        {
            if (!it->second.has_value() || it->second.value() < Timestamp)
            {
                auto result = RequestPort(it->first, false);
                if (result != 0)
                {
                    std::cerr << "GnsPortTracker: Failed to deallocate port " << it->first << ", " << result << std::endl;
                }

                GNS_LOG_INFO(
                    "No longer tracking bind call: family ({}) port ({}) protocol ({})",
                    it->first.Family,
                    it->first.Port,
                    it->first.Protocol);

                it = m_allocatedPorts.erase(it);
                continue;
            }
        }
        else
        {
            it->second.reset(); // The port is known to be allocated, remove the timeout
        }

        ++it;
    }
}

int GnsPortTracker::RequestPort(const PortAllocation& Port, bool allocate)
{
    LX_GNS_PORT_ALLOCATION_REQUEST request{};
    request.Header.MessageType = LxGnsMessagePortMappingRequest;
    request.Header.MessageSize = sizeof(request);
    request.Af = Port.Family;
    request.Protocol = Port.Protocol;
    request.Port = Port.Port;
    request.Allocate = allocate;
    static_assert(sizeof(request.Address32) == 16);
    static_assert(sizeof(request.Address32) == sizeof(Port.Address.s6_addr32));
    memcpy(request.Address32, Port.Address.s6_addr32, sizeof(request.Address32));

    const auto& response = m_hvSocketChannel->Transaction(request);

    return response.Result;
}

int GnsPortTracker::HandleRequest(const PortAllocation& Port)
{
    // If the port is already allocated, let the call go through and the kernel will
    // decide if bind() should succeed or not
    // Note: Returning 0 will also cause the port's timeout to be updated

    if (m_allocatedPorts.contains(Port))
    {
        GNS_LOG_INFO("Request for a port that's already reserved (family {}, port {}, protocol {})", Port.Family, Port.Port, Port.Protocol);
        return 0;
    }

    // Ask the host for this port otherwise
    const auto error = RequestPort(Port, true);
    GNS_LOG_INFO(
        "Requested the host for port allocation on port (family {}, port {}, protocol {}) - returned {}", Port.Family, Port.Port, Port.Protocol, error);
    return error;
}

GnsPortTracker::BindCall GnsPortTracker::ReadRequest(const seccomp_notif& Notification)
{
    // This logic needs to be defensive because the calling process is blocked until
    // CompleteRequest() is called, so if the call information can't be processed because
    // the caller has done something wrong (bad pointer, fd, or protocol), just let it go through
    // and the kernel will fail it

    try
    {
        return GetCallInfo(
            Notification.id, Notification.pid, Notification.data.arch, Notification.data.nr, gsl::make_span(Notification.data.args));
    }
    catch (const std::exception& e)
    {
        GNS_LOG_ERROR("Failed to read bind() call info with ID {} for pid {}, {}", Notification.id, Notification.pid, e.what());
        return {{}, {}, Notification.id};
    }
}

GnsPortTracker::BindCall GnsPortTracker::GetCallInfo(uint64_t CallId, pid_t Pid, int Arch, int SysCallNumber, const gsl::span<const unsigned long long>& Arguments)
{
    auto ParseSocket = [&](int Socket, size_t AddressPtr, size_t AddressLength) -> BindCall {
        if (AddressLength < sizeof(sockaddr) || AddressLength > sizeof(sockaddr_storage))
        {
            return {{}, {}, CallId}; // Invalid sockaddr. Let it go through.
        }

        auto networkNamespace = std::filesystem::read_symlink(std::format("/proc/{}/ns/net", Pid)).string();
        if (networkNamespace != m_networkNamespace)
        {
            GNS_LOG_INFO("Skipping bind() call for pid {} in network namespace {}", Pid, networkNamespace.c_str());
            return {{}, {}, CallId}; // Different network namespace. Let it go through.
        }

        auto processMemory = m_seccompDispatcher->ReadProcessMemory(CallId, Pid, AddressPtr, AddressLength);
        if (!processMemory.has_value())
        {
            throw RuntimeErrorWithSourceLocation("Failed to read process memory");
        }

        sockaddr& address = *reinterpret_cast<sockaddr*>(processMemory->data());

        if ((address.sa_family != AF_INET && address.sa_family != AF_INET6) ||
            (address.sa_family == AF_INET6 && AddressLength < sizeof(sockaddr_in6)))
        {
            return {{}, {}, CallId}; // This is a non IP call, or invalid sockaddr_in6. Let it go through
        }

        // Read the port.  The port *happens* to be in the same spot in memory for both sockaddr_in
        // and sockaddr_in6. To avoid a second memory read, we take advantage of this fact to fetch
        // the port from the currently read memory, regardless of the address family.
        static_assert(sizeof(sockaddr_in) <= sizeof(sockaddr));

        const auto* inAddr = reinterpret_cast<sockaddr_in*>(&address);
        in_port_t port = ntohs(inAddr->sin_port);
        if (port == 0)
        {
            // Port 0 means the kernel will assign an ephemeral port. We can't know
            // the port until after the bind() completes, so duplicate the socket fd
            // now (while the process is still stopped by seccomp) and defer the
            // getsockname() lookup to after CompleteRequest() unblocks it.
            try
            {
                const int protocol = GetSocketProtocol(Pid, Socket);
                auto dupFd = DuplicateSocketFd(Pid, Socket);
                if (!dupFd)
                {
                    return {{}, {}, CallId};
                }
                if (!m_seccompDispatcher->ValidateCookie(CallId))
                {
                    return {{}, {}, CallId};
                }
                return {{}, DeferredPortLookup{Pid, std::move(dupFd), protocol}, CallId};
            }
            catch (const std::exception&)
            {
                return {{}, {}, CallId}; // Can't determine protocol, just let it through
            }
        }

        in6_addr storedAddress = {};

        if (address.sa_family == AF_INET)
        {
            storedAddress.s6_addr32[0] = inAddr->sin_addr.s_addr;
        }
        else
        {
            const auto* inAddr6 = reinterpret_cast<sockaddr_in6*>(&address);
            memcpy(storedAddress.s6_addr32, inAddr6->sin6_addr.s6_addr32, sizeof(storedAddress.s6_addr32));
        }

        // It's possible that the calling process lied and passed a sockaddr that
        // doesn't match the underlying socket family or a bad fd. If that's the case,
        // then GetSocketProtocol() will throw
        const int protocol = GetSocketProtocol(Pid, Socket);
        PortAllocation allocation(port, address.sa_family, protocol, storedAddress);

        std::optional<PortAllocation> dualStackAllocation;
        if (IsDualStackCandidate(allocation))
        {
            if (const auto dupFd = DuplicateSocketFd(Pid, Socket))
            {
                dualStackAllocation = GetDualStackAllocation(allocation, dupFd.get());
            }
        }

        // As GetSocketProtocol interacts with /proc/<pid>, to avoid TOCTOU races we need to
        // verify that call is still valid (call id is the same thing as cookie)
        if (!m_seccompDispatcher->ValidateCookie(CallId))
        {
            throw RuntimeErrorWithSourceLocation(std::format("Invalid call id {}", CallId));
        }

        return {std::move(allocation), {}, CallId, std::move(dualStackAllocation)};
    };

    // listen() can trigger an implicit autobind (assigning an ephemeral port) on a socket that
    // was never explicitly bind()'d. There's no sockaddr to inspect here (listen() only takes a
    // socket fd and a backlog), and we can't tell in advance whether the socket is already bound,
    // so duplicate the fd and check getsockname() immediately: if it's already bound (the common
    // bind()+listen() case), resolve the port synchronously here. Otherwise defer resolution to
    // ResolvePortZeroBind(), the same as a bind(port=0) call, since the port isn't assigned until
    // the listen() syscall (which performs the implicit autobind) actually completes in-kernel.
    auto ParseListen = [&](int Socket) -> BindCall {
        try
        {
            auto networkNamespace = std::filesystem::read_symlink(std::format("/proc/{}/ns/net", Pid)).string();
            if (networkNamespace != m_networkNamespace)
            {
                GNS_LOG_INFO("Skipping listen() call for pid {} in network namespace {}", Pid, networkNamespace.c_str());
                return {{}, {}, CallId}; // Different network namespace. Let it go through.
            }

            const int protocol = GetSocketProtocol(Pid, Socket);
            auto dupFd = DuplicateSocketFd(Pid, Socket);
            if (!dupFd)
            {
                return {{}, {}, CallId};
            }
            if (!m_seccompDispatcher->ValidateCookie(CallId))
            {
                return {{}, {}, CallId};
            }

            // If the socket was already explicitly bind()'d - the common case of a normal
            // bind() followed by listen() - its port is already known right now, before the
            // listen() syscall even runs, so resolve it immediately instead of deferring
            // through the post-completion polling path. That path is reserved for the case
            // where listen() itself is what triggers the kernel's implicit autobind (i.e. no
            // prior bind() call), which can only be observed after listen() has completed.
            sockaddr_storage storage{};
            socklen_t addressLength = sizeof(storage);
            if (getsockname(dupFd.get(), reinterpret_cast<sockaddr*>(&storage), &addressLength) == 0)
            {
                in_port_t port = 0;
                in6_addr address = {};
                if (storage.ss_family == AF_INET)
                {
                    const auto* sin = reinterpret_cast<const sockaddr_in*>(&storage);
                    port = ntohs(sin->sin_port);
                    address.s6_addr32[0] = sin->sin_addr.s_addr;
                }
                else if (storage.ss_family == AF_INET6)
                {
                    const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(&storage);
                    port = ntohs(sin6->sin6_port);
                    memcpy(address.s6_addr32, sin6->sin6_addr.s6_addr32, sizeof(address.s6_addr32));
                }

                if (port != 0)
                {
                    PortAllocation allocation(port, static_cast<int>(storage.ss_family), protocol, address);
                    auto dualStackAllocation = GetDualStackAllocation(allocation, dupFd.get());
                    return {std::move(allocation), {}, CallId, std::move(dualStackAllocation)};
                }
            }

            return {{}, DeferredPortLookup{Pid, std::move(dupFd), protocol}, CallId};
        }
        catch (const std::exception&)
        {
            return {{}, {}, CallId}; // Not an IP socket (or can't determine its protocol), just let it through
        }
    };

#ifdef __x86_64__
    if (Arch & __AUDIT_ARCH_64BIT)
    {
        if (SysCallNumber == __NR_listen)
        {
            return ParseListen(Arguments[0]);
        }

        return ParseSocket(Arguments[0], Arguments[1], Arguments[2]);
    }
    // The i386 ABI supports direct syscalls as well as socketcall, whose first argument
    // is SYS_BIND/SYS_LISTEN and second points to the 32-bit argument block.
    else
    {
        if (SysCallNumber == I386_NR_bind)
        {
            return ParseSocket(Arguments[0], static_cast<uint32_t>(Arguments[1]), static_cast<uint32_t>(Arguments[2]));
        }

        if (SysCallNumber == I386_NR_listen)
        {
            return ParseListen(Arguments[0]);
        }

        if (Arguments[0] == SYS_LISTEN)
        {
            // Grab the first parameter (the socket fd).
            auto processMemory = m_seccompDispatcher->ReadProcessMemory(CallId, Pid, Arguments[1], sizeof(uint32_t));
            if (!processMemory.has_value())
            {
                throw RuntimeErrorWithSourceLocation("Failed to read process memory");
            }

            const uint32_t* CopiedArguments = reinterpret_cast<uint32_t*>(processMemory->data());
            return ParseListen(CopiedArguments[0]);
        }

        if (Arguments[0] != SYS_BIND)
        {
            return {{}, {}, CallId}; // Not a bind or listen call, just let the call go through
        }
        // Grab the first 3 parameters
        auto processMemory = m_seccompDispatcher->ReadProcessMemory(CallId, Pid, Arguments[1], sizeof(uint32_t) * 3);
        if (!processMemory.has_value())
        {
            throw RuntimeErrorWithSourceLocation("Failed to read process memory");
        }

        uint32_t* CopiedArguments = reinterpret_cast<uint32_t*>(processMemory->data());
        return ParseSocket(CopiedArguments[0], CopiedArguments[1], CopiedArguments[2]);
    }
#else
    // Both native 64-bit listen() (trapped via __NR_listen, e.g. on aarch64) and 32-bit ARM
    // compat listen() (trapped via the hardcoded ARMV7_NR_listen syscall number) land here, so
    // both syscall numbers must be checked.
    if (SysCallNumber == __NR_listen || SysCallNumber == ARMV7_NR_listen)
    {
        return ParseListen(Arguments[0]);
    }

    return ParseSocket(Arguments[0], Arguments[1], Arguments[2]);
#endif
}

void GnsPortTracker::CompleteRequest(int result)
{
    m_reply.post(result);
}

int GnsPortTracker::GetSocketProtocol(int pid, int fd)
{
    const auto path = std::format("/proc/{}/fd/{}", pid, fd);

    // Because there's a race between the time where the buffer size is determined
    // and the actual getxattr() call, retry until the buffer size is big enough
    std::string protocol;
    int result = -1;
    do
    {
        int bufferSize = Syscall(getxattr, path.c_str(), "system.sockprotoname", nullptr, 0);
        protocol.resize(std::max(0, bufferSize - 1));

        result = getxattr(path.c_str(), "system.sockprotoname", protocol.data(), bufferSize);
    } while (result < 0 && errno == ERANGE);

    if (result < 0)
    {
        throw RuntimeErrorWithSourceLocation(std::format("Failed to read protocol for socket: {}, {}", path, errno));
    }

    // In case the size of the attribute shrunk between the two getxattr calls
    protocol.resize(std::max(0, result - 1));

    if (protocol == "TCP" || protocol == "TCPv6")
    {
        return IPPROTO_TCP;
    }
    else if (protocol == "UDP" || protocol == "UDPv6")
    {
        return IPPROTO_UDP;
    }

    throw RuntimeErrorWithSourceLocation(std::format("Unexpected IP socket protocol: {}", protocol));
}

wil::unique_fd GnsPortTracker::DuplicateSocketFd(pid_t Pid, int SocketFd)
{
    // Duplicate the socket fd from the target process into our address space.
    // We cannot use open("/proc/pid/fd/N") for sockets because the symlink target
    // (socket:[inode]) is not a valid filesystem path. Use pidfd_getfd() instead.
    // PIDFD_THREAD requires kernel >= 6.9. Without it, only a thread group leader can be opened,
    // so open the leader of the calling thread instead.
    pid_t target = Pid;
    int pidFdResult = static_cast<int>(syscall(SYS_pidfd_open, Pid, PIDFD_THREAD));
    if (pidFdResult < 0 && errno == EINVAL)
    {
        target = GetThreadGroupId(Pid);
        pidFdResult = static_cast<int>(syscall(SYS_pidfd_open, target, 0u));
    }

    wil::unique_fd pidFd(pidFdResult);
    if (!pidFd)
    {
        GNS_LOG_INFO("Port-0 bind: pidfd_open failed for pid {} (errno {})", target, errno);
        return {};
    }

    wil::unique_fd dupFd(static_cast<int>(syscall(SYS_pidfd_getfd, pidFd.get(), SocketFd, 0u)));
    if (!dupFd)
    {
        GNS_LOG_INFO("Port-0 bind: pidfd_getfd failed for pid {} fd {} (errno {})", target, SocketFd, errno);
        return {};
    }

    // A thread can have its own fd table, so check that the leader's fd is the caller's socket.
    if (target != Pid)
    {
        struct stat expected{};
        struct stat actual{};
        if (stat(std::format("/proc/{}/fd/{}", Pid, SocketFd).c_str(), &expected) != 0 || fstat(dupFd.get(), &actual) != 0 ||
            expected.st_dev != actual.st_dev || expected.st_ino != actual.st_ino)
        {
            GNS_LOG_INFO("Port-0 bind: thread {} doesn't share fd {} with pid {}", Pid, SocketFd, target);
            return {};
        }
    }

    return dupFd;
}

pid_t GnsPortTracker::GetThreadGroupId(pid_t Tid)
try
{
    constexpr std::string_view prefix = "\nTgid:";
    const auto status = UtilReadFileContent(std::format("/proc/{}/status", Tid));
    const auto position = status.find(prefix);
    if (position == std::string::npos)
    {
        throw RuntimeErrorWithSourceLocation("Tgid not found");
    }

    return std::stoi(status.substr(position + prefix.size()));
}
catch (const std::exception& e)
{
    GNS_LOG_INFO("Failed to read the thread group of thread {}, {}", Tid, e.what());
    return Tid;
}

void GnsPortTracker::TrackPort(PortAllocation allocation)
try
{
    // Use insert_or_assign so the deallocation timeout is refreshed if the same
    // port key is already present (emplace would silently keep the old entry).
    m_allocatedPorts.insert_or_assign(std::move(allocation), Clock::now() + c_bind_timeout_seconds);
}
catch (const std::exception& e)
{
    GNS_LOG_ERROR("Failed to track port allocation, {}", e.what());
}

bool GnsPortTracker::IsDualStackCandidate(const PortAllocation& Allocation) const
{
    // Mirrored mode reserves ports regardless of address family.
    return !IsMirroredMode() && Allocation.Family == AF_INET6 && IN6_IS_ADDR_UNSPECIFIED(&Allocation.Address);
}

std::optional<GnsPortTracker::PortAllocation> GnsPortTracker::GetDualStackAllocation(const PortAllocation& Allocation, int SocketFd) const
{
    // A socket bound to [::] without IPV6_V6ONLY also accepts IPv4, which the host relays separately.
    if (!IsDualStackCandidate(Allocation))
    {
        return {};
    }

    int ipv6Only = 1;
    socklen_t length = sizeof(ipv6Only);
    if (getsockopt(SocketFd, IPPROTO_IPV6, IPV6_V6ONLY, &ipv6Only, &length) != 0)
    {
        GNS_LOG_ERROR("Failed to read IPV6_V6ONLY for port ({}) (errno {})", Allocation.Port, errno);
        return {};
    }

    if (ipv6Only != 0)
    {
        return {};
    }

    in6_addr ipv4Address = {};
    return PortAllocation(Allocation.Port, AF_INET, Allocation.Protocol, ipv4Address);
}

void GnsPortTracker::TrackDualStackPort(const PortAllocation& allocation)
{
    // Best effort, the IPv6 side is already allocated so don't fail the bind().
    const auto result = HandleRequest(allocation);
    if (result != 0)
    {
        GNS_LOG_ERROR(
            "Failed to allocate IPv4 side of dual-stack bind: port ({}) protocol ({}), error {}", allocation.Port, allocation.Protocol, result);
        return;
    }

    TrackPort(allocation);
    GNS_LOG_INFO("Tracking IPv4 side of dual-stack bind: port ({}) protocol ({})", allocation.Port, allocation.Protocol);
}

std::optional<GnsPortTracker::PortAllocation> GnsPortTracker::ResolvePortZeroBind(const DeferredPortLookup& lookup)
{
    using namespace std::chrono_literals;

    // This resolves the port for both an explicit bind(port=0) and an implicit
    // autobind triggered by listen(), since neither can be known until after the
    // syscall has actually completed in-kernel.
    //
    // The socket fd was already duplicated (via pidfd_getfd) while the target process
    // was stopped by seccomp, so it remains valid even if the process has closed or
    // reused the original fd number.

    // The bind() syscall has been completed (CompleteRequest() already unblocked the
    // caller). Poll getsockname() briefly until the kernel assigns a port.
    // At most 235 ms of sleep: 1 through 9 ms, then 19 retries at 10 ms.
    constexpr int maxRetries = 28;
    auto retryDelay = 0ms;

    in_port_t port = 0;
    in6_addr address = {};
    int resolvedFamily = 0;

    for (int attempt = 0; attempt <= maxRetries; ++attempt)
    {
        if (attempt > 0)
        {
            retryDelay = std::min(retryDelay + 1ms, 10ms);
            std::this_thread::sleep_for(retryDelay);
        }

        sockaddr_storage storage{};
        socklen_t addrLen = sizeof(storage);
        if (getsockname(lookup.DuplicatedSocketFd.get(), reinterpret_cast<sockaddr*>(&storage), &addrLen) != 0)
        {
            GNS_LOG_ERROR("Port-0 bind: getsockname failed for pid {} (errno {})", lookup.Pid, errno);
            return {};
        }

        resolvedFamily = static_cast<int>(storage.ss_family);

        if (storage.ss_family == AF_INET)
        {
            const auto* sin = reinterpret_cast<const sockaddr_in*>(&storage);
            port = ntohs(sin->sin_port);
            address.s6_addr32[0] = sin->sin_addr.s_addr;
        }
        else if (storage.ss_family == AF_INET6)
        {
            const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(&storage);
            port = ntohs(sin6->sin6_port);
            memcpy(address.s6_addr32, sin6->sin6_addr.s6_addr32, sizeof(address.s6_addr32));
        }
        else
        {
            GNS_LOG_ERROR("Port-0 bind: unexpected address family ({}) for pid {}", resolvedFamily, lookup.Pid);
            return {};
        }

        if (port != 0)
        {
            break;
        }
    }

    if (port == 0)
    {
        GNS_LOG_ERROR("Port-0 bind: kernel did not assign a port for pid {} after retries", lookup.Pid);
        return {};
    }

    GNS_LOG_INFO(
        "Port-0 bind resolved: family ({}) port ({}) protocol ({}) for pid {}", resolvedFamily, port, lookup.Protocol, lookup.Pid);
    return PortAllocation(port, resolvedFamily, lookup.Protocol, address);
}

std::ostream& operator<<(std::ostream& out, const GnsPortTracker::PortAllocation& entry)
{
    return out << "Port=" << entry.Port << ", Family=" << entry.Family << ", Protocol=" << entry.Protocol;
}

int GnsPortTracker::HandleInterfaceStateChange(const seccomp_notif& Notification)
{
    LX_GNS_TUN_BRIDGE_REQUEST request{};
    request.Header.MessageType = LxGnsMessageIfStateChangeRequest;
    request.Header.MessageSize = sizeof(request);
    auto ifreqMemory = m_seccompDispatcher->ReadProcessMemory(Notification.id, Notification.pid, Notification.data.args[2], sizeof(ifreq));
    if (!ifreqMemory.has_value())
    {
        return -1;
    }

    const auto& ifRequest = *reinterpret_cast<const ifreq*>(ifreqMemory->data());
    memcpy(request.InterfaceName, ifRequest.ifr_ifrn.ifrn_name, sizeof(request.InterfaceName));
    request.InterfaceUp = ifRequest.ifr_ifru.ifru_flags & IFF_UP;
    const auto& reply = m_hvSocketChannel->Transaction(request);

    return reply.Result;
}
