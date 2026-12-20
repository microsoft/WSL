// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "OpenVmmConsommeNetworking.h"
#include "WslCoreHostDnsInfo.h"
#include "WslCoreNetworkingSupport.h"

using wsl::core::OpenVmmConsommeNetworking;
using namespace wsl::shared;

namespace {

constexpr auto c_guestIpv4Address = L"10.0.0.2";
constexpr auto c_guestIpv4PrefixLength = 24;
constexpr auto c_gatewayIpv4Address = L"10.0.0.1";

// Converts an IPv4-mapped IPv6 address to the IPv4 address it maps.
SOCKADDR_INET NormalizeAddress(const SOCKADDR_INET& Address)
{
    if (Address.si_family != AF_INET6 || !IN6_IS_ADDR_V4MAPPED(&Address.Ipv6.sin6_addr))
    {
        return Address;
    }

    SOCKADDR_INET ipv4Address{};
    ipv4Address.Ipv4.sin_family = AF_INET;
    ipv4Address.Ipv4.sin_port = Address.Ipv6.sin6_port;
    memcpy(&ipv4Address.Ipv4.sin_addr, &Address.Ipv6.sin6_addr.u.Byte[12], sizeof(ipv4Address.Ipv4.sin_addr));
    return ipv4Address;
}

VmPortBindingRequest CreatePortBindingRequest(const SOCKADDR_INET& HostAddress, int Protocol, uint16_t HostPort, uint16_t GuestPort)
{
    VmPortBindingRequest request{};
    request.Protocol = (Protocol == IPPROTO_UDP) ? TransportProtocol_Udp : TransportProtocol_Tcp;
    if (HostAddress.si_family == AF_INET)
    {
        request.ListenAddress.family = IpAddressFamily_V4;
        std::copy_n(
            reinterpret_cast<const BYTE*>(&HostAddress.Ipv4.sin_addr),
            sizeof(HostAddress.Ipv4.sin_addr),
            std::begin(request.ListenAddress.bytes));
    }
    else
    {
        request.ListenAddress.family = IpAddressFamily_V6;
        std::copy_n(HostAddress.Ipv6.sin6_addr.u.Byte, sizeof(HostAddress.Ipv6.sin6_addr), std::begin(request.ListenAddress.bytes));
        request.ListenScopeId = HostAddress.Ipv6.sin6_scope_id;
    }

    request.HostPort = HostPort;
    request.GuestPort = GuestPort;
    return request;
}

// Returns a port that the host stack reports unused on the given address. The port isn't reserved.
uint16_t FindUnusedPort(const SOCKADDR_INET& Address, int Protocol)
{
    wil::unique_socket socket{::socket(Address.si_family, Protocol == IPPROTO_UDP ? SOCK_DGRAM : SOCK_STREAM, Protocol)};
    THROW_WIN32_IF(static_cast<DWORD>(WSAGetLastError()), !socket);

    auto bindAddress = Address;
    INETADDR_SET_PORT(reinterpret_cast<PSOCKADDR>(&bindAddress), 0);
    THROW_WIN32_IF(
        static_cast<DWORD>(WSAGetLastError()),
        bind(socket.get(), reinterpret_cast<const sockaddr*>(&bindAddress), sizeof(bindAddress)) == SOCKET_ERROR);

    SOCKADDR_INET boundAddress{};
    int length = sizeof(boundAddress);
    THROW_WIN32_IF(static_cast<DWORD>(WSAGetLastError()), getsockname(socket.get(), reinterpret_cast<sockaddr*>(&boundAddress), &length) == SOCKET_ERROR);

    return ntohs(INETADDR_PORT(reinterpret_cast<const SOCKADDR*>(&boundAddress)));
}

} // namespace

VmNetworkAdapterRequest wsl::core::CreateOpenVmmConsommeNetworkAdapterRequest(bool EnableDnsTunneling, const wsl::shared::string::MacAddress& ClientMac)
{
    VmUserModeNatNetwork network;
    network.InternalDns = EnableDnsTunneling;
    std::copy(ClientMac.begin(), ClientMac.end(), std::begin(network.Configuration.clientMac.bytes));
    return {L"eth0", std::move(network)};
}

VmNetworkAdapterRequest wsl::core::CreateOpenVmmLoopbackNetworkAdapterRequest()
{
    VmUserModeNatNetwork network;
    constexpr std::array<BYTE, 6> clientMac{0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    std::copy(clientMac.begin(), clientMac.end(), std::begin(network.Configuration.clientMac.bytes));
    network.InternalDns = false;
    network.ClientIp = L"127.0.0.1";
    network.GatewayIp = L"169.254.73.249";
    network.NetMask = L"255.255.255.240";
    network.AllowHostLocalAccess = true;
    return {L"loopback0", std::move(network)};
}

void wsl::core::MapHostLoopbackDnsServers(networking::DnsInfo& Dns, IVirtualMachineBackend& Backend, VmDeviceId Adapter)
{
    for (auto& server : Dns.Servers)
    {
        const auto address = wsl::windows::common::string::StringToSockAddrInet(wsl::shared::string::MultiByteToWide(server));
        IpAddress destination{};
        if (address.si_family == AF_INET && IN4_IS_ADDR_LOOPBACK(&address.Ipv4.sin_addr))
        {
            destination.family = IpAddressFamily_V4;
            std::memcpy(destination.bytes, &address.Ipv4.sin_addr, sizeof(address.Ipv4.sin_addr));
        }
        else if (address.si_family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&address.Ipv6.sin6_addr))
        {
            IN_ADDR mapped{};
            std::memcpy(&mapped, &address.Ipv6.sin6_addr.u.Byte[12], sizeof(mapped));
            if (!IN4_IS_ADDR_LOOPBACK(&mapped))
            {
                continue;
            }
            destination.family = IpAddressFamily_V4;
            std::memcpy(destination.bytes, &mapped, sizeof(mapped));
        }
        else if (address.si_family == AF_INET6 && IN6_IS_ADDR_LOOPBACK(&address.Ipv6.sin6_addr))
        {
            destination.family = IpAddressFamily_V6;
            std::memcpy(destination.bytes, &address.Ipv6.sin6_addr, sizeof(address.Ipv6.sin6_addr));
        }
        else
        {
            continue;
        }

        const auto mapped = Backend.CreateVirtualAddress(Adapter, destination);
        server = wsl::shared::string::WideToMultiByte(wsl::windows::common::string::IpAddressToWstring(mapped));
        if (mapped.family == IpAddressFamily_V6)
        {
            server += "%eth0";
        }
    }
}

OpenVmmConsommeNetworking::OpenVmmConsommeNetworking(
    IVirtualMachineBackend& Backend,
    const VmNetworkAttachment& Adapter,
    std::optional<VmNetworkAttachment> LoopbackAdapter,
    GnsChannel&& GnsChannel,
    bool EnableLocalhostRelay,
    bool EnableDnsTunneling,
    bool EnableIpv6,
    std::string HostLoopback) :
    m_backend(Backend),
    m_device(Adapter.Id),
    m_adapterId(Adapter.GuestInstanceId.value()),
    m_gnsChannel(std::move(GnsChannel)),
    m_enableLocalhostRelay(EnableLocalhostRelay),
    m_enableDnsTunneling(EnableDnsTunneling),
    m_enableIpv6(EnableIpv6),
    m_hostLoopback(std::move(HostLoopback))
{
    THROW_HR_IF(E_UNEXPECTED, (EnableLocalhostRelay || !m_hostLoopback.empty()) && !LoopbackAdapter.has_value());
    if (LoopbackAdapter.has_value())
    {
        m_loopbackDevice = LoopbackAdapter->Id;
        m_loopbackAdapterId = LoopbackAdapter->GuestInstanceId.value();
    }
}

OpenVmmConsommeNetworking::~OpenVmmConsommeNetworking()
{
    m_gnsChannel.Stop();
    m_dnsSuffixRegistryWatcher.reset();
    m_networkNotifyHandle.reset();
}

void OpenVmmConsommeNetworking::Initialize()
{
    auto lock = m_dnsLock.lock_exclusive();
    if (m_enableLocalhostRelay || !m_hostLoopback.empty())
    {
        hns::HNSEndpoint loopbackEndpointProperties{};
        loopbackEndpointProperties.ID = m_loopbackAdapterId.value();
        loopbackEndpointProperties.IPAddress = L"169.254.73.250";
        loopbackEndpointProperties.PrefixLength = 28;
        loopbackEndpointProperties.PortFriendlyName = L"loopback0";
        m_gnsChannel.SendEndpointState(loopbackEndpointProperties);

        hns::CreateDeviceRequest createLoopbackDevice{};
        createLoopbackDevice.deviceName = L"loopback0";
        createLoopbackDevice.type = hns::DeviceType::Loopback;
        createLoopbackDevice.lowerEdgeAdapterId = m_loopbackAdapterId.value();
        createLoopbackDevice.flags = hns::CreateDeviceFlags::DisableDAD;
        constexpr auto loopbackType = wsl::core::networking::GnsMessageType(createLoopbackDevice);
        m_gnsChannel.SendNetworkDeviceMessage(loopbackType, ToJsonW(createLoopbackDevice).c_str());
    }

    // Rename the loopback NIC first in case Linux initially assigned it eth0.
    hns::HNSEndpoint endpointProperties{};
    endpointProperties.ID = m_adapterId;
    endpointProperties.IPAddress = c_guestIpv4Address;
    endpointProperties.PrefixLength = c_guestIpv4PrefixLength;
    endpointProperties.PortFriendlyName = L"eth0";
    m_gnsChannel.SendEndpointState(endpointProperties);

    hns::Route route{};
    route.NextHop = c_gatewayIpv4Address;
    route.DestinationPrefix = LX_INIT_DEFAULT_ROUTE_PREFIX;
    route.Family = AF_INET;

    hns::ModifyGuestEndpointSettingRequest<hns::Route> routeNotification{};
    routeNotification.RequestType = hns::ModifyRequestType::Add;
    routeNotification.ResourceType = hns::GuestEndpointResourceType::Route;
    routeNotification.Settings = route;
    m_gnsChannel.SendHnsNotification(ToJsonW(routeNotification).c_str(), m_adapterId);

    UpdateDns();
    lock.reset();

    if (!m_hostLoopback.empty())
    {
        SetupHostLoopback();
    }

    // As with HCS Consomme, resend the guest's DNS settings when the host's DNS suffixes or connectivity change.
    m_dnsSuffixRegistryWatcher.emplace([this]() noexcept { RefreshDns(); });
    THROW_IF_WIN32_ERROR(NotifyNetworkConnectivityHintChange(
        &OpenVmmConsommeNetworking::OnNetworkConnectivityChange, this, true, &m_networkNotifyHandle));
}

void NETIOAPI_API_ OpenVmmConsommeNetworking::OnNetworkConnectivityChange(PVOID Context, NL_NETWORK_CONNECTIVITY_HINT)
{
    static_cast<OpenVmmConsommeNetworking*>(Context)->RefreshDns();
}

void OpenVmmConsommeNetworking::RefreshDns() noexcept
try
{
    auto lock = m_dnsLock.lock_exclusive();
    UpdateDns();
}
CATCH_LOG()

void OpenVmmConsommeNetworking::UpdateDns()
{
    networking::DnsInfo dns;
    if (m_enableDnsTunneling)
    {
        dns = networking::HostDnsInfo::GetDnsTunnelingSettings(c_gatewayIpv4Address);
    }
    else
    {
        auto dnsFlags = networking::DnsSettingsFlags::IncludeVpn;
        WI_SetFlagIf(dnsFlags, networking::DnsSettingsFlags::IncludeIpv6Servers, m_enableIpv6);
        dns = networking::HostDnsInfo::GetDnsSettings(dnsFlags);
        MapHostLoopbackDnsServers(dns, m_backend, m_device);
    }

    hns::ModifyGuestEndpointSettingRequest<hns::DNS> dnsNotification{};
    dnsNotification.RequestType = hns::ModifyRequestType::Update;
    dnsNotification.ResourceType = hns::GuestEndpointResourceType::DNS;
    dnsNotification.Settings = networking::BuildDnsNotification(dns);
    m_gnsChannel.SendHnsNotification(ToJsonW(dnsNotification).c_str(), m_adapterId);
}

void OpenVmmConsommeNetworking::TraceLoggingRundown() noexcept
{
    WSL_LOG(
        "OpenVmmConsommeNetworking::TraceLoggingRundown",
        TraceLoggingValue(m_enableLocalhostRelay, "localhostRelay"),
        TraceLoggingValue(m_enableDnsTunneling, "dnsTunneling"),
        TraceLoggingValue(m_enableIpv6, "ipv6"));
}

void OpenVmmConsommeNetworking::FillInitialConfiguration(LX_MINI_INIT_NETWORKING_CONFIGURATION& Message)
{
    Message.NetworkingMode = LxMiniInitNetworkingModeConsomme;
    Message.DisableIpv6 = !m_enableIpv6;
    Message.EnableDhcpClient = false;
    Message.PortTrackerType = LxMiniInitPortTrackerTypeMirrored;
}

void OpenVmmConsommeNetworking::StartPortTracker(wil::unique_socket&& Socket)
{
    WI_ASSERT(!m_gnsPortTrackerChannel.has_value());

    m_gnsPortTrackerChannel.emplace(
        std::move(Socket),
        [this](const SOCKADDR_INET& addr, int protocol, bool allocate) {
            const auto result = wil::ResultFromException([&]() { HandlePortNotification(addr, protocol, allocate); });
            LOG_IF_FAILED_MSG(
                result,
                "Port mapping failed: address=%hs port=%u protocol=%d allocate=%d",
                wsl::windows::common::string::SockAddrInetToString(addr).c_str(),
                INETADDR_PORT(reinterpret_cast<const SOCKADDR*>(&addr)),
                protocol,
                allocate);

            switch (result)
            {
            case S_OK:
                return 0;

            case HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS):
            case HRESULT_FROM_WIN32(WSAEADDRINUSE):
            case E_ACCESSDENIED:
            case HRESULT_FROM_WIN32(WSAEACCES):
                return -LX_EADDRINUSE;

            default:
                return -LX_EINVAL;
            }
        },
        [](const std::string&, bool) {});
}

void OpenVmmConsommeNetworking::HandlePortNotification(SOCKADDR_INET addr, int protocol, bool allocate)
{
    THROW_HR_IF_MSG(
        HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED),
        protocol != IPPROTO_TCP && protocol != IPPROTO_UDP,
        "Unsupported bind protocol %d",
        protocol);

    addr = NormalizeAddress(addr);

    // Binds that reserve nothing on the host stay in the guest; returning success lets Linux validate them itself.
    if ((addr.si_family != AF_INET && addr.si_family != AF_INET6) || (addr.si_family == AF_INET6 && !m_enableIpv6))
    {
        return;
    }

    const bool ipv4 = addr.si_family == AF_INET;
    const bool loopback = ipv4 ? IN4_IS_ADDR_LOOPBACK(&addr.Ipv4.sin_addr) : IN6_IS_ADDR_LOOPBACK(&addr.Ipv6.sin6_addr);
    const bool unspecified = ipv4 ? IN4_IS_ADDR_UNSPECIFIED(&addr.Ipv4.sin_addr) : IN6_IS_ADDR_UNSPECIFIED(&addr.Ipv6.sin6_addr);

    // As with Consomme on HCS, only 127.0.0.1 is relayed among the loopback addresses. Unlike it, binds to specific
    // addresses also stay in the guest, since the guest's address isn't one of the host's.
    if ((loopback && (!ipv4 || addr.Ipv4.sin_addr.s_addr != htonl(INADDR_LOOPBACK))) || (!loopback && !unspecified))
    {
        return;
    }

    auto lock = m_lock.lock_exclusive();

    // Relay host 127.0.0.1 to the guest through loopback0. Linux drops inbound packets addressed to ::1 on non-loopback
    // interfaces, so IPv6 binds aren't relayed.
    if (!m_enableLocalhostRelay || !ipv4)
    {
        // As with Consomme on HCS, a wildcard bind also reserves the port on the host's addresses, and forwards it to the guest.
        if (unspecified)
        {
            ModifyPort(false, addr, protocol, allocate);
        }

        return;
    }

    // Wildcard and 127.0.0.1 binds of the same port share the relay, and the guest can report a new bind before the
    // release of an earlier one. As with Consomme on HCS, count each kind of owner: the first owner binds the relay and
    // the last unbinds it.
    const RelayKey key{protocol, addr.Ipv4.sin_port};
    const auto entry = allocate ? m_relayOwners.try_emplace(key).first : m_relayOwners.find(key);
    THROW_HR_IF_MSG(E_UNEXPECTED, entry == m_relayOwners.end(), "Untracked loopback relay port: protocol=%d port=%hu", protocol, key.second);

    auto& [wildcardOwners, loopbackOwners] = entry->second;
    auto& owners = unspecified ? wildcardOwners : loopbackOwners;
    THROW_HR_IF_MSG(
        E_UNEXPECTED,
        !allocate && owners == 0,
        "No %hs owner for loopback relay port: protocol=%d port=%hu",
        unspecified ? "wildcard" : "loopback",
        protocol,
        key.second);

    // A failed first bind must not leave an empty entry.
    auto removeEmpty = wil::scope_exit([&] {
        if (wildcardOwners == 0 && loopbackOwners == 0)
        {
            m_relayOwners.erase(entry);
        }
    });

    const auto totalOwners = wildcardOwners + loopbackOwners;
    const bool modifyRelay = allocate ? totalOwners == 0 : totalOwners == 1;
    auto relayAddress = addr;
    relayAddress.Ipv4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (modifyRelay)
    {
        ModifyPort(true, relayAddress, protocol, allocate);
    }

    if (unspecified)
    {
        auto revertRelay = wil::scope_exit([&] {
            if (modifyRelay && allocate)
            {
                LOG_IF_FAILED(wil::ResultFromException([&] { ModifyPort(true, relayAddress, protocol, false); }));
            }
        });

        ModifyPort(false, addr, protocol, allocate);
        revertRelay.release();
    }

    // Change ownership only after the port operations succeed.
    if (allocate)
    {
        ++owners;
    }
    else
    {
        --owners;
    }
}

void OpenVmmConsommeNetworking::ModifyPort(bool loopbackDevice, const SOCKADDR_INET& hostAddress, int protocol, bool allocate)
{
    // The GNS channel stores the port in host byte order, so no conversion is needed.
    const bool ipv4 = hostAddress.si_family == AF_INET;
    const auto port = ipv4 ? hostAddress.Ipv4.sin_port : hostAddress.Ipv6.sin6_port;
    const PortKey key{loopbackDevice, hostAddress.si_family, protocol, port};

    if (!allocate)
    {
        const auto binding = m_portBindings.find(key);
        if (binding != m_portBindings.end())
        {
            m_backend.UnbindPort(binding->second);
            m_portBindings.erase(binding);
        }

        return;
    }

    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), m_portBindings.contains(key));

    const auto request = CreatePortBindingRequest(hostAddress, protocol, port, port);
    m_portBindings.emplace(key, m_backend.BindPort(loopbackDevice ? m_loopbackDevice.value() : m_device, request).Id);
}

HRESULT OpenVmmConsommeNetworking::MapPort(_In_ const SOCKADDR_INET& ListenAddress, _In_ USHORT GuestPort, _In_ int Protocol, _Out_ USHORT* AllocatedHostPort)
try
{
    RETURN_HR_IF(E_POINTER, AllocatedHostPort == nullptr);
    *AllocatedHostPort = 0;
    RETURN_HR_IF_MSG(E_INVALIDARG, Protocol != IPPROTO_TCP && Protocol != IPPROTO_UDP, "Invalid protocol: %i", Protocol);

    *AllocatedHostPort = ModifyMappedPort(ListenAddress, Protocol, GuestPort, true);
    return S_OK;
}
CATCH_RETURN()

HRESULT OpenVmmConsommeNetworking::UnmapPort(_In_ const SOCKADDR_INET& ListenAddress, _In_ USHORT GuestPort, _In_ int Protocol)
try
{
    RETURN_HR_IF_MSG(E_INVALIDARG, Protocol != IPPROTO_TCP && Protocol != IPPROTO_UDP, "Invalid protocol: %i", Protocol);

    ModifyMappedPort(ListenAddress, Protocol, GuestPort, false);
    return S_OK;
}
CATCH_RETURN()

// Forwards a host endpoint to a guest port on the caller's request. As with HCS Consomme, the localhost relay serves
// 127.0.0.1 and wildcard IPv4 endpoints through loopback0, so that the guest sees connections from 127.0.0.1. Other
// endpoints, including IPv6 ones that the relay can't serve, are forwarded to eth0, where the guest listens on every
// address.
uint16_t OpenVmmConsommeNetworking::ModifyMappedPort(SOCKADDR_INET hostAddress, int protocol, uint16_t guestPort, bool allocate)
{
    hostAddress = NormalizeAddress(hostAddress);
    THROW_HR_IF_MSG(
        E_INVALIDARG, hostAddress.si_family != AF_INET && hostAddress.si_family != AF_INET6, "Invalid family: %hu", hostAddress.si_family);

    // As in ModifyPort, callers store the port in host byte order.
    const bool ipv4 = hostAddress.si_family == AF_INET;
    auto hostPort = ipv4 ? hostAddress.Ipv4.sin_port : hostAddress.Ipv6.sin6_port;
    if (!ipv4 && !m_enableIpv6)
    {
        return hostPort;
    }

    const bool loopback = ipv4 ? IN4_IS_ADDR_LOOPBACK(&hostAddress.Ipv4.sin_addr) : IN6_IS_ADDR_LOOPBACK(&hostAddress.Ipv6.sin6_addr);
    const bool unspecified =
        ipv4 ? IN4_IS_ADDR_UNSPECIFIED(&hostAddress.Ipv4.sin_addr) : IN6_IS_ADDR_UNSPECIFIED(&hostAddress.Ipv6.sin6_addr);

    // As with HCS Consomme, 127.0.0.1 is the only IPv4 loopback address that's forwarded.
    if (ipv4 && loopback && hostAddress.Ipv4.sin_addr.s_addr != htonl(INADDR_LOOPBACK))
    {
        return hostPort;
    }

    const bool mapLoopback = m_enableLocalhostRelay && ipv4 && (loopback || unspecified);
    const bool mapEth0 = !(mapLoopback && loopback);
    const auto address = wsl::windows::common::string::SockAddrInetToString(hostAddress);

    auto lock = m_lock.lock_exclusive();
    if (!allocate)
    {
        const auto entry = m_mappedPorts.find(MappedPortKey{protocol, address, hostPort});
        THROW_HR_IF_MSG(
            HRESULT_FROM_WIN32(ERROR_NOT_FOUND),
            entry == m_mappedPorts.end() || entry->second.GuestPort != guestPort,
            "Port not mapped: %hs:%hu -> %hu, protocol: %d",
            address.c_str(),
            hostPort,
            guestPort,
            protocol);

        for (const auto binding : entry->second.Bindings)
        {
            m_backend.UnbindPort(binding);
        }

        m_mappedPorts.erase(entry);
        return hostPort;
    }

    // An endpoint that's already mapped is in use, as it would be for any other host bind.
    THROW_HR_IF(HRESULT_FROM_WIN32(WSAEADDRINUSE), hostPort != 0 && m_mappedPorts.contains(MappedPortKey{protocol, address, hostPort}));

    const auto bindPorts = [&](uint16_t port) {
        std::vector<VmPortBindingId> bindings;
        auto unbindOnFailure = wil::scope_exit([&] {
            for (const auto binding : bindings)
            {
                LOG_IF_FAILED(wil::ResultFromException([&] { m_backend.UnbindPort(binding); }));
            }
        });

        const auto bindDevicePort = [&](VmDeviceId device, const VmPortBindingRequest& request) {
            try
            {
                return m_backend.BindPort(device, request).Id;
            }
            catch (...)
            {
                const auto hr = wil::ResultFromCaughtException();
                THROW_HR_IF(HRESULT_FROM_WIN32(WSAEADDRINUSE), hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS));
                throw;
            }
        };

        if (mapLoopback)
        {
            auto loopbackAddress = hostAddress;
            loopbackAddress.Ipv4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            bindings.push_back(bindDevicePort(m_loopbackDevice.value(), CreatePortBindingRequest(loopbackAddress, protocol, port, guestPort)));
        }

        if (mapEth0)
        {
            bindings.push_back(bindDevicePort(m_device, CreatePortBindingRequest(hostAddress, protocol, port, guestPort)));
        }

        const auto [entry, inserted] =
            m_mappedPorts.try_emplace(MappedPortKey{protocol, address, port}, MappedPortEntry{guestPort, std::move(bindings)});
        THROW_HR_IF(HRESULT_FROM_WIN32(WSAEADDRINUSE), !inserted);
        unbindOnFailure.release();
    };

    // OpenVMM can't allocate a host port, so an ephemeral endpoint uses a port that the host reports unused. Another
    // process can bind that port before OpenVMM does, so a failed attempt is retried with a new port.
    if (hostPort != 0)
    {
        bindPorts(hostPort);
    }
    else
    {
        constexpr int c_maxAttempts = 5;
        for (int attempt = 1;; ++attempt)
        {
            hostPort = FindUnusedPort(hostAddress, protocol);
            const auto result = wil::ResultFromException([&] { bindPorts(hostPort); });
            if (SUCCEEDED(result))
            {
                break;
            }

            THROW_HR_IF_MSG(result, attempt == c_maxAttempts, "Failed to bind an ephemeral port after %d attempts", attempt);
            LOG_HR_MSG(result, "Failed to bind ephemeral port %hu, attempt %d", hostPort, attempt);
        }
    }

    WSL_LOG(
        "OpenVmmConsommeMapPort",
        TraceLoggingValue(address.c_str(), "address"),
        TraceLoggingValue(hostPort, "hostPort"),
        TraceLoggingValue(guestPort, "guestPort"),
        TraceLoggingValue(protocol, "protocol"),
        TraceLoggingValue(mapLoopback, "loopback0"),
        TraceLoggingValue(mapEth0, "eth0"));

    return hostPort;
}

void OpenVmmConsommeNetworking::SetupHostLoopback()
{
    IpAddress loopback{};
    loopback.family = IpAddressFamily_V4;
    const auto loopbackAddress = htonl(INADDR_LOOPBACK);
    std::memcpy(loopback.bytes, &loopbackAddress, sizeof(loopbackAddress));

    VmDnsRecord record{};
    record.Type = DnsRecordType_A;
    record.Name = m_hostLoopback;
    record.Address = m_backend.CreateVirtualAddress(m_loopbackDevice.value(), loopback);
    m_backend.CreateDnsRecord(m_device, record);

    WSL_LOG(
        "OpenVmmConsommeSetupHostLoopback",
        TraceLoggingValue(m_hostLoopback.c_str(), "dnsName"),
        TraceLoggingValue(wsl::windows::common::string::IpAddressToWstring(record.Address).c_str(), "virtualAddress"));
}
