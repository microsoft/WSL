// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include "GnsChannel.h"
#include "GnsPortTrackerChannel.h"
#include "INetworkingEngine.h"
#include "IVirtualMachineBackend.h"
#include "WslCoreHostDnsInfo.h"
#include "WslCoreNetworkingSupport.h"

namespace wsl::core {

// ClientMac should come from wsl::core::Config::MacAddress, which is generated when not configured.
VmNetworkAdapterRequest CreateOpenVmmConsommeNetworkAdapterRequest(bool EnableDnsTunneling, const wsl::shared::string::MacAddress& ClientMac);
VmNetworkAdapterRequest CreateOpenVmmLoopbackNetworkAdapterRequest();
void MapHostLoopbackDnsServers(networking::DnsInfo& Dns, IVirtualMachineBackend& Backend, VmDeviceId Adapter);

class OpenVmmConsommeNetworking : public INetworkingEngine, public IPortMapper
{
public:
    // HostLoopback is a DNS name through which the guest reaches the host's 127.0.0.1. It requires LoopbackAdapter.
    OpenVmmConsommeNetworking(
        IVirtualMachineBackend& Backend,
        const VmNetworkAttachment& Adapter,
        std::optional<VmNetworkAttachment> LoopbackAdapter,
        GnsChannel&& GnsChannel,
        bool EnableLocalhostRelay,
        bool EnableDnsTunneling,
        bool EnableIpv6,
        std::string HostLoopback = {});
    ~OpenVmmConsommeNetworking() override;

    void Initialize() override;
    void TraceLoggingRundown() noexcept override;
    void FillInitialConfiguration(LX_MINI_INIT_NETWORKING_CONFIGURATION& Message) override;
    void StartPortTracker(wil::unique_socket&& Socket) override;

    // IPortMapper
    HRESULT MapPort(_In_ const SOCKADDR_INET& ListenAddress, _In_ USHORT GuestPort, _In_ int Protocol, _Out_ USHORT* AllocatedHostPort) override;
    HRESULT UnmapPort(_In_ const SOCKADDR_INET& ListenAddress, _In_ USHORT GuestPort, _In_ int Protocol) override;

private:
    using PortKey = std::tuple<bool, int, int, uint16_t>;         // loopback0, address family, protocol, port
    using RelayKey = std::pair<int, uint16_t>;                    // protocol, port
    using RelayOwners = std::pair<uint32_t, uint32_t>;            // wildcard binds, 127.0.0.1 binds
    using MappedPortKey = std::tuple<int, std::string, uint16_t>; // protocol, host address, host port

    void HandlePortNotification(SOCKADDR_INET addr, int protocol, bool allocate);
    void ModifyPort(bool loopbackDevice, const SOCKADDR_INET& hostAddress, int protocol, bool allocate);
    uint16_t ModifyMappedPort(SOCKADDR_INET hostAddress, int protocol, uint16_t guestPort, bool allocate);
    void SetupHostLoopback();
    static void NETIOAPI_API_ OnNetworkConnectivityChange(PVOID Context, NL_NETWORK_CONNECTIVITY_HINT Hint);
    void RefreshDns() noexcept;
    _Requires_lock_held_(m_dnsLock)
    void UpdateDns();

    IVirtualMachineBackend& m_backend;
    VmDeviceId m_device;
    GUID m_adapterId;
    std::optional<VmDeviceId> m_loopbackDevice;
    std::optional<GUID> m_loopbackAdapterId;
    GnsChannel m_gnsChannel;
    bool m_enableLocalhostRelay;
    bool m_enableDnsTunneling;
    bool m_enableIpv6;
    std::string m_hostLoopback;
    wil::srwlock m_dnsLock;
    std::optional<networking::DnsSuffixRegistryWatcher> m_dnsSuffixRegistryWatcher;
    networking::unique_notify_handle m_networkNotifyHandle;
    wil::srwlock m_lock;
    struct MappedPortEntry
    {
        uint16_t GuestPort;
        std::vector<VmPortBindingId> Bindings;
    };

    _Guarded_by_(m_lock) std::map<PortKey, VmPortBindingId> m_portBindings;
    _Guarded_by_(m_lock) std::map<RelayKey, RelayOwners> m_relayOwners;
    _Guarded_by_(m_lock) std::map<MappedPortKey, MappedPortEntry> m_mappedPorts;
    std::optional<GnsPortTrackerChannel> m_gnsPortTrackerChannel;
};

} // namespace wsl::core
