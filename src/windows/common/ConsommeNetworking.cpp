// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "ConsommeNetworking.h"
#include "GuestDeviceManager.h"
#include "Stringify.h"
#include "stringshared.h"

using namespace wsl::core::networking;
using namespace wsl::shared;
using namespace wsl::windows::common::stringify;
using wsl::core::ConsommeNetworking;

static constexpr auto c_eth0DeviceName = L"eth0";
static constexpr auto c_loopbackDeviceName = TEXT(LX_INIT_LOOPBACK_DEVICE_NAME);
static constexpr wsl::shared::string::MacAddress c_defaultClientMacAddress{0x00, 0x00, 0x00, 0x00, 0x01, 0x00};
static constexpr wsl::shared::string::MacAddress c_gatewayMacAddress{0x00, 0x11, 0x22, 0x33, 0x44, 0x55};

namespace {

EthernetAddress ToEthernetAddress(const wsl::shared::string::MacAddress& address)
{
    EthernetAddress result{};
    std::copy(address.begin(), address.end(), std::begin(result.bytes));
    return result;
}

Ipv4Address ToIpv4Address(const SOCKADDR_INET& address)
{
    Ipv4Address result{};
    if (address.si_family == AF_INET)
    {
        result.value = address.Ipv4.sin_addr.S_un.S_addr;
    }

    return result;
}

Ipv6Address ToIpv6Address(const SOCKADDR_INET& address)
{
    Ipv6Address result{};
    if (address.si_family == AF_INET6)
    {
        std::copy(std::begin(address.Ipv6.sin6_addr.u.Byte), std::end(address.Ipv6.sin6_addr.u.Byte), std::begin(result.bytes));
    }

    return result;
}

IpAddress ToIpAddress(const SOCKADDR_INET& address)
{
    IpAddress result{};
    if (address.si_family == AF_INET)
    {
        result.family = IpAddressFamily_V4;
        std::copy(
            reinterpret_cast<const BYTE*>(&address.Ipv4.sin_addr),
            reinterpret_cast<const BYTE*>(&address.Ipv4.sin_addr) + sizeof(address.Ipv4.sin_addr),
            std::begin(result.bytes));
    }
    else if (address.si_family == AF_INET6)
    {
        result.family = IpAddressFamily_V6;
        std::copy(std::begin(address.Ipv6.sin6_addr.u.Byte), std::end(address.Ipv6.sin6_addr.u.Byte), std::begin(result.bytes));
    }

    return result;
}

bool AreEqual(const IpAddress& left, const IpAddress& right)
{
    return left.family == right.family && std::equal(std::begin(left.bytes), std::end(left.bytes), std::begin(right.bytes));
}

bool AreEqual(const std::vector<IpAddress>& left, const std::vector<IpAddress>& right)
{
    return std::ranges::equal(
        left, right, [](const auto& leftAddress, const auto& rightAddress) { return AreEqual(leftAddress, rightAddress); });
}

bool AreEqual(const WslVirtioNetConfig& left, const WslVirtioNetConfig& right)
{
    return left.clientIp.value == right.clientIp.value && left.hasClientIpv6 == right.hasClientIpv6 &&
           std::equal(std::begin(left.clientIpv6.bytes), std::end(left.clientIpv6.bytes), std::begin(right.clientIpv6.bytes)) &&
           std::equal(std::begin(left.clientMac.bytes), std::end(left.clientMac.bytes), std::begin(right.clientMac.bytes)) &&
           left.gatewayIp.value == right.gatewayIp.value &&
           std::equal(std::begin(left.gatewayMac.bytes), std::end(left.gatewayMac.bytes), std::begin(right.gatewayMac.bytes)) &&
           std::equal(std::begin(left.gatewayMacIpv6.bytes), std::end(left.gatewayMacIpv6.bytes), std::begin(right.gatewayMacIpv6.bytes)) &&
           left.netmask.value == right.netmask.value;
}

std::vector<IpAddress> ToIpAddresses(const DnsInfo& dns)
{
    std::vector<IpAddress> result;
    result.reserve(dns.Servers.size());
    for (const auto& server : dns.Servers)
    {
        if (server.empty())
        {
            continue;
        }

        result.emplace_back(ToIpAddress(wsl::windows::common::string::StringToSockAddrInet(wsl::shared::string::MultiByteToWide(server))));
    }

    return result;
}

WslVirtioNetConfig BuildVirtioNetConfig(
    const std::shared_ptr<NetworkSettings>& networkSettings, bool enableIpv6, std::optional<wsl::shared::string::MacAddress> clientMacAddress = {})
{
    ULONG netmask{};
    if (networkSettings->PreferredIpAddress.Address.si_family == AF_INET)
    {
        LOG_IF_WIN32_ERROR(ConvertLengthToIpv4Mask(networkSettings->PreferredIpAddress.PrefixLength, &netmask));
    }

    WslVirtioNetConfig config{};
    config.clientIp = ToIpv4Address(networkSettings->PreferredIpAddress.Address);
    config.hasClientIpv6 = enableIpv6 && networkSettings->PreferredIpv6Address.Address.si_family == AF_INET6;
    config.clientIpv6 = ToIpv6Address(networkSettings->PreferredIpv6Address.Address);
    config.clientMac = ToEthernetAddress(clientMacAddress.value_or(c_defaultClientMacAddress));
    config.gatewayIp = ToIpv4Address(networkSettings->GetBestGatewayAddress());
    config.gatewayMac = ToEthernetAddress(c_gatewayMacAddress);
    config.gatewayMacIpv6 = ToEthernetAddress(c_gatewayMacAddress);
    config.netmask.value = netmask;
    return config;
}

} // namespace

ConsommeNetworking::ConsommeNetworking(
    GnsChannel&& gnsChannel,
    ConsommeNetworkingFlags flags,
    LPCWSTR dnsOptions,
    LPCSTR hostLoopback,
    std::shared_ptr<GuestDeviceManager> guestDeviceManager,
    wil::shared_handle userToken) :
    m_guestDeviceManager(std::move(guestDeviceManager)),
    m_userToken(std::move(userToken)),
    m_gnsChannel(std::move(gnsChannel)),
    m_flags(flags),
    m_dnsOptions(dnsOptions),
    m_hostLoopback(hostLoopback ? hostLoopback : "")
{
}

ConsommeNetworking::~ConsommeNetworking()
{
    // Stop the GNS channel to unblock any stuck communications with the guest.
    m_gnsChannel.Stop();

    // Unregister notification callbacks before destroying the state they access.
    m_dnsSuffixRegistryWatcher.reset();
    m_networkNotifyHandle.reset();
}

void ConsommeNetworking::Initialize()
{
    m_dnsSuffixRegistryWatcher.emplace([this]() noexcept {
        try
        {
            RefreshGuestConnection();
        }
        CATCH_LOG()
    });

    // Initialize adapter state.
    RefreshGuestConnection();

    {
        // Serialize loopback setup with DNS refresh callbacks sharing the GNS channel.
        auto lock = m_lock.lock_exclusive();

        if (WI_IsFlagSet(m_flags, ConsommeNetworkingFlags::LocalhostRelay))
        {
            SetupLoopbackDevice();
        }

        if (!m_hostLoopback.empty())
        {
            THROW_HR_IF(E_UNEXPECTED, !WI_IsFlagSet(m_flags, ConsommeNetworkingFlags::LocalhostRelay));
            SetupHostLoopback();
        }
    }

    THROW_IF_WIN32_ERROR(NotifyNetworkConnectivityHintChange(&ConsommeNetworking::OnNetworkConnectivityChange, this, TRUE, &m_networkNotifyHandle));
}

void ConsommeNetworking::TraceLoggingRundown() noexcept
{
    auto lock = m_lock.lock_exclusive();

    WSL_LOG("ConsommeNetworking::TraceLoggingRundown", TRACE_NETWORKSETTINGS_OBJECT(m_networkSettings));
}

void ConsommeNetworking::FillInitialConfiguration(LX_MINI_INIT_NETWORKING_CONFIGURATION& message)
{
    message.NetworkingMode = LxMiniInitNetworkingModeConsomme;
    message.DisableIpv6 = WI_IsFlagClear(m_flags, ConsommeNetworkingFlags::Ipv6);
    message.EnableDhcpClient = false;
    message.PortTrackerType = LX_MINI_INIT_PORT_TRACKER_TYPE::LxMiniInitPortTrackerTypeMirrored;
}

void ConsommeNetworking::StartPortTracker(wil::unique_socket&& socket)
{
    WI_ASSERT(!m_gnsPortTrackerChannel.has_value());

    m_gnsPortTrackerChannel.emplace(
        std::move(socket),
        [&, trackerState = PortTrackerState{}](const SOCKADDR_INET& addr, int protocol, bool allocate) mutable {
            const auto result = wil::ResultFromException([&]() {
                const auto port = INETADDR_PORT(reinterpret_cast<const SOCKADDR*>(&addr));
                const PortTrackerState::GuestOnlyPort key{
                    .Address = wsl::windows::common::string::SockAddrInetToString(addr), .Port = port, .Protocol = protocol};
                if (!allocate && trackerState.GuestOnlyPorts.erase(key) != 0)
                {
                    return;
                }

                const auto result =
                    wil::ResultFromException([&]() { HandlePortNotification(addr, protocol, port, allocate, &trackerState); });

                // If the bind address is not available on the host, let the bind flow through so the kernel can decide if it is
                // valid. Keep track of bind requests that are not available on the host so we don't try to unbind them later.
                if (allocate && result == HRESULT_FROM_WIN32(WSAEADDRNOTAVAIL))
                {
                    auto family = addr.si_family;
                    const void* ipAddress = family == AF_INET ? static_cast<const void*>(&addr.Ipv4.sin_addr)
                                                              : static_cast<const void*>(&addr.Ipv6.sin6_addr);

                    if (family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&addr.Ipv6.sin6_addr))
                    {
                        family = AF_INET;
                        ipAddress = &addr.Ipv6.sin6_addr.u.Byte[12];
                    }

                    if (!INET_IS_ADDR_UNSPECIFIED(family, ipAddress) && !INET_IS_ADDR_LOOPBACK(family, ipAddress))
                    {
                        // Guest-only addresses need no host forwarding. Let Linux validate the bind.
                        trackerState.GuestOnlyPorts.insert(key);
                        return;
                    }
                }

                THROW_IF_FAILED(result);
            });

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

            case HRESULT_FROM_WIN32(WSAEADDRINUSE):
            case HRESULT_FROM_WIN32(WSAEACCES):
                return -LX_EADDRINUSE;

            default:
                return -LX_EINVAL;
            }
        },
        [](const std::string&, bool) {}); // TODO: reconsider if InterfaceStateCallback is needed.
}

void NETIOAPI_API_ ConsommeNetworking::OnNetworkConnectivityChange(PVOID context, NL_NETWORK_CONNECTIVITY_HINT hint)
try
{
    static_cast<ConsommeNetworking*>(context)->RefreshGuestConnection();
}
CATCH_LOG()

uint16_t ConsommeNetworking::HandlePortNotification(SOCKADDR_INET addr, int protocol, uint16_t guestPort, bool allocate, PortTrackerState* trackerState) const
{
    if (addr.si_family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&addr.Ipv6.sin6_addr))
    {
        SOCKADDR_IN ipv4Address{};
        ipv4Address.sin_family = AF_INET;
        ipv4Address.sin_port = addr.Ipv6.sin6_port;
        // IPv4-mapped IPv6 addresses have a 96-bit prefix, with the IPv4 address in bytes 12-15.
        memcpy(&ipv4Address.sin_addr, &addr.Ipv6.sin6_addr.u.Byte[12], sizeof(ipv4Address.sin_addr));
        addr = {};
        addr.Ipv4 = ipv4Address;
    }

    if (addr.si_family == AF_INET6 && WI_IsFlagClear(m_flags, ConsommeNetworkingFlags::Ipv6))
    {
        return 0;
    }

    const auto ipAddress = (addr.si_family == AF_INET) ? reinterpret_cast<const void*>(&addr.Ipv4.sin_addr)
                                                       : reinterpret_cast<const void*>(&addr.Ipv6.sin6_addr);
    const bool loopback = INET_IS_ADDR_LOOPBACK(addr.si_family, ipAddress);
    const bool unspecified = INET_IS_ADDR_UNSPECIFIED(addr.si_family, ipAddress);
    if (addr.si_family == AF_INET && loopback)
    {
        // Only intercepting 127.0.0.1; any other loopback address will remain on 'lo'.
        if (addr.Ipv4.sin_addr.s_addr != htonl(INADDR_LOOPBACK))
        {
            return 0;
        }
    }

    const bool mapLoopback = WI_IsFlagSet(m_flags, ConsommeNetworkingFlags::LocalhostRelay) && (unspecified || loopback);
    // Only guest tracker requests can share the loopback relay.
    if (!mapLoopback || !trackerState)
    {
        return ModifyDevicePorts(addr, protocol, guestPort, allocate, mapLoopback, !loopback);
    }

    // Count wildcard and loopback owners of the same relay endpoint separately.
    const PortTrackerState::LoopbackPort key{.Family = addr.si_family, .Protocol = protocol, .Port = guestPort};
    auto& ports = trackerState->LoopbackPorts;
    const auto entry = allocate ? ports.try_emplace(key).first : ports.find(key);
    THROW_HR_IF_MSG(
        E_UNEXPECTED, entry == ports.end(), "Untracked loopback relay port: family=%hu protocol=%d port=%hu", key.Family, key.Protocol, key.Port);
    auto& [wildcardOwners, loopbackOwners] = entry->second;
    auto& owners = unspecified ? wildcardOwners : loopbackOwners;
    THROW_HR_IF_MSG(
        E_UNEXPECTED,
        !allocate && owners == 0,
        "No %hs owner for loopback relay port: family=%hu protocol=%d port=%hu",
        unspecified ? "wildcard" : "loopback",
        key.Family,
        key.Protocol,
        key.Port);
    // A failed first bind must not leave an empty entry.
    auto removeEmpty = wil::scope_exit([&]() {
        if (wildcardOwners == 0 && loopbackOwners == 0)
        {
            ports.erase(entry);
        }
    });

    // Both bind orders share the relay: the first owner binds it and the last unbinds it.
    const auto totalOwners = wildcardOwners + loopbackOwners;
    const bool modifyLoopback = allocate ? totalOwners == 0 : totalOwners == 1;
    const auto result = ModifyDevicePorts(addr, protocol, guestPort, allocate, modifyLoopback, !loopback);
    // Change ownership only after the device operation succeeds.
    if (allocate)
    {
        ++owners;
    }
    else
    {
        --owners;
    }

    return result;
}

uint16_t ConsommeNetworking::ModifyDevicePorts(const SOCKADDR_INET& addr, int protocol, uint16_t guestPort, bool allocate, bool mapLoopback, bool mapEth0) const
{
    SOCKADDR_INET localAddr = addr;
    std::function<void()> removePort;

    auto hostPort = INETADDR_PORT(reinterpret_cast<const SOCKADDR*>(&addr));
    auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&removePort]() {
        if (removePort)
        {
            removePort();
        }
    });

    if (mapLoopback)
    {
        if (mapEth0)
        {
            INETADDR_SETLOOPBACK(reinterpret_cast<PSOCKADDR>(&localAddr));
            if (addr.si_family == AF_INET)
            {
                localAddr.Ipv4.sin_port = addr.Ipv4.sin_port;
            }
            else
            {
                localAddr.Ipv6.sin6_port = addr.Ipv6.sin6_port;
            }
        }

        hostPort = ModifyOpenPorts(c_loopbackDeviceName, localAddr, hostPort, guestPort, protocol, allocate);

        // Revert the change on failure.
        removePort = [&]() { ModifyOpenPorts(c_loopbackDeviceName, localAddr, hostPort, guestPort, protocol, !allocate); };
    }

    if (mapEth0)
    {
        hostPort = ModifyOpenPorts(c_eth0DeviceName, addr, hostPort, guestPort, protocol, allocate);
    }

    cleanup.release();

    return hostPort;
}

uint16_t ConsommeNetworking::ModifyOpenPorts(
    _In_ PCWSTR tag, _In_ const SOCKADDR_INET& hostAddress, _In_ uint16_t HostPort, _In_ uint16_t GuestPort, _In_ int protocol, _In_ bool isOpen) const
{
    THROW_HR_IF_MSG(
        HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED),
        protocol != IPPROTO_TCP && protocol != IPPROTO_UDP,
        "Unsupported bind protocol %d",
        protocol);

    auto lock = m_lock.lock_exclusive();
    const auto device = m_guestDeviceManager->GetVirtioNetDevice(tag);
    const auto transportProtocol = (protocol == IPPROTO_UDP) ? TransportProtocol_Udp : TransportProtocol_Tcp;
    auto listenAddress = ToIpAddress(hostAddress);

    if (isOpen)
    {
        UINT16 allocatedPort{};
        THROW_IF_FAILED(device->BindPort(transportProtocol, &listenAddress, HostPort, GuestPort, &allocatedPort));
        WSL_LOG(
            "MapVirtioPort",
            TraceLoggingValue(tag, "Tag"),
            TraceLoggingValue(HostPort, "HostPort"),
            TraceLoggingValue(GuestPort, "GuestPort"));
        return allocatedPort;
    }

    THROW_IF_FAILED(device->UnbindPort(transportProtocol, listenAddress.family, GuestPort));
    WSL_LOG(
        "UnmapVirtioPort",
        TraceLoggingValue(tag, "Tag"),
        TraceLoggingValue(HostPort, "HostPort"),
        TraceLoggingValue(GuestPort, "GuestPort"));
    return HostPort;
}

HRESULT ConsommeNetworking::MapPort(_In_ const SOCKADDR_INET& ListenAddress, _In_ USHORT GuestPort, _In_ int Protocol, _Out_ USHORT* AllocatedHostPort) const
try
{
    RETURN_HR_IF(E_POINTER, AllocatedHostPort == nullptr);
    RETURN_HR_IF_MSG(E_INVALIDARG, Protocol != IPPROTO_TCP && Protocol != IPPROTO_UDP, "Invalid protocol: %i", Protocol);

    *AllocatedHostPort = 0;

    *AllocatedHostPort = HandlePortNotification(ListenAddress, Protocol, GuestPort, true);

    return S_OK;
}
CATCH_RETURN()

HRESULT ConsommeNetworking::UnmapPort(_In_ const SOCKADDR_INET& ListenAddress, _In_ USHORT GuestPort, _In_ int Protocol) const
try
{
    RETURN_HR_IF(E_INVALIDARG, Protocol != IPPROTO_TCP && Protocol != IPPROTO_UDP);

    HandlePortNotification(ListenAddress, Protocol, GuestPort, false);

    return S_OK;
}
CATCH_RETURN()

void ConsommeNetworking::RefreshGuestConnection()
{
    // Serialize host queries and guest updates across notification callbacks.
    auto lock = m_lock.lock_exclusive();
    auto networkSettings = GetHostEndpointSettings();

    auto defaultRouteIpv4 = networkSettings->GetBestGatewayAddressString(AF_INET);
    const auto defaultRouteIpv6 = networkSettings->GetBestGatewayAddressString(AF_INET6);

    // Generate a fallback gateway address if the host doesn't have a usable one.
    // See: https://github.com/microsoft/WSL/issues/41740
    if (defaultRouteIpv4.empty() || defaultRouteIpv4 == LX_INIT_UNSPECIFIED_ADDRESS)
    {
        const auto gateway = GetFallbackIpv4Gateway(networkSettings->PreferredIpAddress);
        if (gateway.si_family == AF_INET)
        {
            std::erase_if(
                networkSettings->Routes, [](const auto& existing) { return existing.Family == AF_INET && existing.IsDefault(); });

            const auto route = EndpointRoute::DefaultRoute(AF_INET, gateway);
            networkSettings->Routes.emplace(route);
            defaultRouteIpv4 = route.NextHopString;

            WSL_LOG(
                "ConsommeGeneratedIpv4Gateway",
                TraceLoggingValue(networkSettings->PreferredIpAddress.AddressString.c_str(), "ClientIp"),
                TraceLoggingValue(networkSettings->PreferredIpAddress.PrefixLength, "PrefixLength"),
                TraceLoggingValue(defaultRouteIpv4.c_str(), "GatewayIp"));
        }
        else
        {
            WSL_LOG(
                "ConsommeIpv4GatewayUnavailable",
                TraceLoggingValue(networkSettings->PreferredIpAddress.AddressString.c_str(), "ClientIp"),
                TraceLoggingValue(networkSettings->PreferredIpAddress.PrefixLength, "PrefixLength"));
        }
    }

    networking::DnsInfo currentDns{};
    if (WI_IsFlagSet(m_flags, ConsommeNetworkingFlags::DnsTunneling))
    {
        currentDns = networking::HostDnsInfo::GetDnsTunnelingSettings(defaultRouteIpv4);
    }
    else
    {
        wsl::core::networking::DnsSettingsFlags dnsFlags = networking::DnsSettingsFlags::IncludeVpn;
        WI_SetFlagIf(dnsFlags, networking::DnsSettingsFlags::IncludeIpv6Servers, WI_IsFlagSet(m_flags, ConsommeNetworkingFlags::Ipv6));
        currentDns = networking::HostDnsInfo::GetDnsSettings(dnsFlags);
    }

    const auto minMtu = GetMinimumConnectedInterfaceMtu();
    auto virtioNetConfig = BuildVirtioNetConfig(networkSettings, WI_IsFlagSet(m_flags, ConsommeNetworkingFlags::Ipv6));
    auto nameservers = ToIpAddresses(currentDns);

    // Add the virtio net adapter to the guest, or update its runtime configuration.
    if (!m_adapterId.has_value())
    {
        WSL_LOG(
            "RefreshVirtioNetConnection",
            TraceLoggingValue(networkSettings->PreferredIpAddress.AddressString.c_str(), "ClientIp"),
            TraceLoggingValue(networkSettings->PreferredIpAddress.PrefixLength, "PrefixLength"),
            TraceLoggingValue(defaultRouteIpv4.c_str(), "GatewayIp"),
            TraceLoggingValue(networkSettings->PreferredIpv6Address.AddressString.c_str(), "ClientIpv6"),
            TraceLoggingValue(defaultRouteIpv6.c_str(), "GatewayIpv6"));
        m_adapterId = m_guestDeviceManager->AddVirtioNetDevice(c_eth0DeviceName, virtioNetConfig, nameservers, m_userToken.get());
    }
    else if (!m_virtioNetConfig.has_value() || !AreEqual(m_virtioNetConfig.value(), virtioNetConfig) || !AreEqual(m_virtioNetNameservers, nameservers))
    {
        IpAddress emptyNameserver{};
        auto* nameserversData = nameservers.empty() ? &emptyNameserver : nameservers.data();
        const auto device = m_guestDeviceManager->GetVirtioNetDevice(c_eth0DeviceName);
        THROW_IF_FAILED(device->Update(&virtioNetConfig, gsl::narrow_cast<UINT32>(nameservers.size()), nameserversData));
    }

    m_virtioNetConfig = virtioNetConfig;
    m_virtioNetNameservers = std::move(nameservers);

    UpdateIpv4Address(networkSettings->PreferredIpAddress);
    UpdateDefaultRoute(AF_INET, defaultRouteIpv4, m_trackedDefaultRouteIpv4);

    if (WI_IsFlagSet(m_flags, ConsommeNetworkingFlags::Ipv6))
    {
        try
        {
            UpdateIpv6Address(networkSettings->PreferredIpv6Address);
            UpdateDefaultRoute(AF_INET6, defaultRouteIpv6, m_trackedDefaultRouteIpv6);
        }
        CATCH_LOG()
    }

    UpdateDnsSettings(currentDns);
    UpdateMtu(minMtu);

    m_networkSettings = std::move(networkSettings);
}

void ConsommeNetworking::SetupHostLoopback()
{
    const auto loopbackDevice = m_guestDeviceManager->GetVirtioNetDevice(c_loopbackDeviceName);

    SOCKADDR_INET loopback{};
    loopback.Ipv4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    loopback.Ipv4.sin_family = AF_INET;
    auto loopbackIp = ToIpAddress(loopback);

    IpAddress virtualAddress;
    THROW_IF_FAILED(loopbackDevice->CreateVirtualAddress(&loopbackIp, &virtualAddress));

    uint32_t addressBytes{};
    std::memcpy(&addressBytes, &virtualAddress.bytes[0], sizeof(addressBytes));

    const auto virtualAddressString = wsl::windows::common::string::IpAddressToString(virtualAddress);

    const auto eth0 = m_guestDeviceManager->GetVirtioNetDevice(c_eth0DeviceName);
    THROW_IF_FAILED(eth0->CreateDNSRecord(DnsRecordType_A, m_hostLoopback.c_str(), virtualAddressString.c_str()));

    WSL_LOG(
        "SetupHostLoopback",
        TraceLoggingValue(m_hostLoopback.c_str(), "DnsName"),
        TraceLoggingValue(virtualAddressString.c_str(), "VirtualAddress"));
}

void ConsommeNetworking::SetupLoopbackDevice()
{
    auto loopbackSettings = std::make_shared<NetworkSettings>();
    const auto* clientIp = WI_IsFlagSet(m_flags, ConsommeNetworkingFlags::LoopbackClientIp) ? L"127.0.0.1" : L"169.254.73.250";
    loopbackSettings->PreferredIpAddress.Address = wsl::windows::common::string::StringToSockAddrInet(clientIp);
    loopbackSettings->PreferredIpAddress.AddressString = clientIp;
    loopbackSettings->PreferredIpAddress.PrefixLength = 28;
    loopbackSettings->Routes.emplace(EndpointRoute::DefaultRoute(AF_INET, wsl::windows::common::string::StringToSockAddrInet(L"169.254.73.249")));
    m_localhostAdapterId = m_guestDeviceManager->AddVirtioNetDevice(
        c_loopbackDeviceName, BuildVirtioNetConfig(loopbackSettings, false, c_gatewayMacAddress), {}, m_userToken.get());

    // The loopback gateway (see LX_INIT_IPV4_LOOPBACK_GATEWAY_ADDRESS) is 169.254.73.249, so use a /28 subnet
    // that includes both the client and gateway addresses.
    // N.B. The MAC address is advertised with the virtio device so doesn't need to be explicitly set.
    hns::HNSEndpoint endpointProperties;
    endpointProperties.ID = m_localhostAdapterId.value();
    endpointProperties.IPAddress = L"169.254.73.250";
    endpointProperties.PrefixLength = 28;
    endpointProperties.PortFriendlyName = c_loopbackDeviceName;
    m_gnsChannel.SendEndpointState(endpointProperties);

    hns::CreateDeviceRequest createLoopbackDevice;
    createLoopbackDevice.deviceName = c_loopbackDeviceName;
    createLoopbackDevice.type = hns::DeviceType::Loopback;
    createLoopbackDevice.lowerEdgeAdapterId = m_localhostAdapterId.value();

    // ipv6 duplicate address detection (DAD) breaks the ipv6 localhost relay since we can't predict the address before the guest tells us about it.
    createLoopbackDevice.flags = hns::CreateDeviceFlags::DisableDAD;
    constexpr auto loopbackType = GnsMessageType(createLoopbackDevice);
    m_gnsChannel.SendNetworkDeviceMessage(loopbackType, ToJsonW(createLoopbackDevice).c_str());
}

void ConsommeNetworking::SendDefaultRoute(ADDRESS_FAMILY family, const std::wstring& gateway, hns::ModifyRequestType requestType)
{
    WI_ASSERT(family == AF_INET || family == AF_INET6);

    if (gateway.empty() || !m_adapterId.has_value())
    {
        return;
    }

    wsl::shared::hns::Route route;
    route.NextHop = gateway;
    route.DestinationPrefix = (family == AF_INET) ? LX_INIT_DEFAULT_ROUTE_PREFIX : LX_INIT_DEFAULT_ROUTE_V6_PREFIX;
    route.Family = family;

    hns::ModifyGuestEndpointSettingRequest<hns::Route> request;
    request.RequestType = requestType;
    request.ResourceType = hns::GuestEndpointResourceType::Route;
    request.Settings = route;
    m_gnsChannel.SendHnsNotification(ToJsonW(request).c_str(), m_adapterId.value());
}

void ConsommeNetworking::UpdateDefaultRoute(ADDRESS_FAMILY family, const std::wstring& gateway, std::wstring& trackedGateway)
{
    WI_ASSERT(family == AF_INET || family == AF_INET6);

    if (!m_adapterId.has_value())
    {
        return;
    }

    if (gateway != trackedGateway)
    {
        SendDefaultRoute(family, trackedGateway, hns::ModifyRequestType::Remove);
        trackedGateway.clear();
    }

    SendDefaultRoute(family, gateway, hns::ModifyRequestType::Add);
    trackedGateway = gateway;
}

void ConsommeNetworking::UpdateDnsSettings(const networking::DnsInfo& dns)
{
    if (dns == m_trackedDnsSettings || !m_adapterId.has_value())
    {
        return;
    }

    hns::ModifyGuestEndpointSettingRequest<hns::DNS> notification{};
    notification.RequestType = hns::ModifyRequestType::Update;
    notification.ResourceType = hns::GuestEndpointResourceType::DNS;
    notification.Settings = networking::BuildDnsNotification(dns, m_dnsOptions);
    m_gnsChannel.SendHnsNotification(ToJsonW(notification).c_str(), m_adapterId.value());

    m_trackedDnsSettings = dns;
}

void ConsommeNetworking::UpdateIpv4Address(const networking::EndpointIpAddress& ipAddress)
{
    if (ipAddress == m_trackedIpv4Address || ipAddress.AddressString.empty() || !m_adapterId.has_value())
    {
        return;
    }

    // N.B. SendEndpointState triggers SetAdapterConfiguration on the Linux side
    // which brings the interface UP and configures the full adapter state.
    hns::HNSEndpoint endpointProperties;
    endpointProperties.ID = m_adapterId.value();
    endpointProperties.IPAddress = ipAddress.AddressString;
    endpointProperties.PrefixLength = ipAddress.PrefixLength;
    m_gnsChannel.SendEndpointState(endpointProperties);

    m_trackedIpv4Address = ipAddress;
}

void ConsommeNetworking::SendIpv6Address(const networking::EndpointIpAddress& ipAddress, hns::ModifyRequestType requestType)
{
    WI_ASSERT(WI_IsFlagSet(m_flags, ConsommeNetworkingFlags::Ipv6));

    if (ipAddress.AddressString.empty() || !m_adapterId.has_value())
    {
        return;
    }

    // The HNSEndpoint schema doesn't support IPv6 addresses, so use ModifyGuestEndpointSettingRequest.
    hns::ModifyGuestEndpointSettingRequest<hns::IPAddress> request;
    request.RequestType = requestType;
    request.ResourceType = hns::GuestEndpointResourceType::IPAddress;
    request.Settings.Address = ipAddress.AddressString;
    request.Settings.Family = ipAddress.Address.si_family;
    request.Settings.OnLinkPrefixLength = ipAddress.PrefixLength;
    request.Settings.PreferredLifetime = ULONG_MAX;
    m_gnsChannel.SendHnsNotification(ToJsonW(request).c_str(), m_adapterId.value());
}

void ConsommeNetworking::UpdateIpv6Address(const networking::EndpointIpAddress& ipAddress)
{
    WI_ASSERT(WI_IsFlagSet(m_flags, ConsommeNetworkingFlags::Ipv6));

    if (ipAddress == m_trackedIpv6Address || !m_adapterId.has_value())
    {
        return;
    }

    SendIpv6Address(m_trackedIpv6Address, hns::ModifyRequestType::Remove);
    m_trackedIpv6Address = ipAddress;
    SendIpv6Address(ipAddress, hns::ModifyRequestType::Add);
}

void ConsommeNetworking::UpdateMtu(std::optional<ULONG> mtu)
{
    if (!mtu || mtu.value() == m_networkMtu || !m_adapterId.has_value())
    {
        return;
    }

    hns::ModifyGuestEndpointSettingRequest<hns::NetworkInterface> notification{};
    notification.ResourceType = hns::GuestEndpointResourceType::Interface;
    notification.RequestType = hns::ModifyRequestType::Update;
    notification.Settings.Connected = true;
    notification.Settings.NlMtu = mtu.value();
    m_gnsChannel.SendHnsNotification(ToJsonW(notification).c_str(), m_adapterId.value());

    m_networkMtu = notification.Settings.NlMtu;
}
