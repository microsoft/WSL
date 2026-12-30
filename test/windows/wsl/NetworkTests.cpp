/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    NetworkTests.cpp

Abstract:

    This file contains test cases for the networking logic.

--*/

#include "precomp.h"
#include "computenetwork.h"
#include "Common.h"
#include "InstallGuard.h"
#include "LxssHttpProxy.h"
#include "wslpolicies.h"
#include "hns_schema.h"
#include "MirroredNetworkRepair.h"
#include "NatNetworking.h"
#include "ServiceBusyToken.h"
#include "WslCoreNetworkEndpointSettings.h"
#include "WslCoreNetworkingSupport.h"
#include "WslCoreTcpIpStateTracking.h"
#include "DnsResolver.h"
#include "SocketChannel.h"
#include "message.h"

#include <map>
#include <mstcpip.h>
#include <stdexcept>
#include <winhttp.h>
#include <winsock2.h>
#include <netlistmgr.h>

using wsl::shared::hns::GuestEndpointResourceType;
using wsl::shared::hns::ModifyGuestEndpointSettingRequest;
using wsl::shared::hns::ModifyRequestType;

#define HYPERV_FIREWALL_TEST_ONLY() \
    { \
        WINDOWS_11_TEST_ONLY(); \
        if (!AreExperimentalNetworkingFeaturesSupported() || !IsHyperVFirewallSupported()) \
        { \
            LogSkipped("Hyper-V Firewall not supported on this OS. Skipping test..."); \
            return; \
        } \
    }

#define MIRRORED_NETWORKING_TEST_ONLY() \
    { \
        if (!IsMirroredNetworkingSupported()) \
        { \
            LogSkipped("Mirrored networking not supported on this OS. Skipping test.."); \
            return; \
        } \
    }

#define DNS_TUNNELING_TEST_ONLY() \
    { \
        WINDOWS_11_TEST_ONLY(); \
        if (!AreExperimentalNetworkingFeaturesSupported()) \
        { \
            LogSkipped("DNS tunneling not supported on this OS. Skipping test..."); \
            return; \
        } \
        if (!TryLoadDnsResolverMethods()) \
        { \
            LogSkipped("DNS tunneling APIs not present on this OS. Skipping test..."); \
            return; \
        } \
    }

#define CONSOMME_TEST_ONLY() \
    { \
    }

static constexpr auto c_wslVmCreatorId = L"\'{40e0ac32-46a5-438a-A0B2-2B479E8F2E90}\'";
static constexpr auto c_wsaVmCreatorId = L"\'{9E288F02-CE00-4D9E-BE2B-14CE463B0298}\'";
static constexpr auto c_anyVmCreatorId = L"\'{00000000-0000-0000-0000-000000000000}\'";
static constexpr auto c_firewallRuleActionBlock = L"Block";
static constexpr auto c_firewallRuleActionAllow = L"Allow";
static constexpr auto c_firewallTrafficTestCmd = L"ping -c 3 -W 5 1.1.1.1";
static const std::wstring c_firewallTrafficTestPort = L"80";
static const std::wstring c_firewallTestOtherPort = L"443";
static const std::wstring c_dnsTunnelingDefaultIp = L"10.255.255.254";

// Set ManualConnectivityValidation to true to manually check stdout from the test to verify the correct calls are made in Linux/Init
static constexpr bool ManualConnectivityValidation = false;

namespace {

wil::com_ptr<IWslNetworkMaintenance> OpenNetworkMaintenance()
{
    auto session = wil::CoCreateInstance<LxssUserSession, ILxssUserSession>(CLSCTX_LOCAL_SERVER);
    auto maintenance = session.query<IWslNetworkMaintenance>();
    wsl::windows::common::security::ConfigureForCOMImpersonation(maintenance.get());
    return maintenance;
}

auto GetNetworkInventory()
{
    using wsl::windows::common::helpers::GuidLess;
    std::map<GUID, std::vector<GUID>, GuidLess> inventory;
    for (const auto& id : wsl::core::networking::EnumerateNetworks())
    {
        auto endpoints = wsl::core::networking::EnumerateEndpointsByNetworkId(id);
        std::ranges::sort(endpoints, GuidLess{});
        inventory.emplace(id, std::move(endpoints));
    }

    return inventory;
}

bool DefaultSwitchExists()
{
    for (const auto& id : wsl::core::networking::EnumerateNetworks())
    {
        const auto network = wsl::core::networking::OpenNetwork(id);
        const auto [properties, propertiesString] = wsl::core::networking::QueryNetworkProperties(network.get());
        if (properties.Name == L"Default Switch")
        {
            return true;
        }
    }

    return false;
}

GUID GetCurrentUserNatNetworkId()
{
    const auto user = wil::get_token_information<TOKEN_USER>();
    const std::wstring sid{wsl::windows::common::wslutil::SidToString(user->User.Sid).get()};
    const bool enableFirewall = AreExperimentalNetworkingFeaturesSupported() && IsHyperVFirewallSupported();
    const auto machineKey = wsl::windows::common::registry::OpenLxssMachineKey(KEY_QUERY_VALUE);
    const auto savedSid =
        wsl::windows::common::registry::ReadOptionalString(machineKey.get(), nullptr, wsl::core::networking::c_defaultNatNetworkOwnerSid);
    return savedSid && *savedSid == sid ? wsl::core::networking::GetNatNetworkId(enableFirewall)
                                        : wsl::core::networking::GetUserNatNetworkId(enableFirewall, sid);
}

std::wstring GetMacAddress(const std::wstring& adapter = L"eth0")
{
    auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"cat /sys/class/net/" + adapter + L"/address", 0);
    out.pop_back(); // remove LF
    return out;
}

template <class T>
class Stopwatch
{
private:
    LARGE_INTEGER m_startQpc;
    LARGE_INTEGER m_frequencyQpc;
    T m_timeoutInterval;

public:
    Stopwatch(_In_opt_ T TimeoutInterval = T::max()) : m_timeoutInterval(TimeoutInterval)
    {
        QueryPerformanceFrequency(&m_frequencyQpc);
        QueryPerformanceCounter(&m_startQpc);
    }

    T Elapsed()
    {
        LARGE_INTEGER End;
        UINT64 ElapsedQpc;

        QueryPerformanceCounter(&End);
        ElapsedQpc = End.QuadPart - m_startQpc.QuadPart;

        return T((ElapsedQpc * T::period::den) / T::period::num / m_frequencyQpc.QuadPart);
    }

    bool IsExpired()
    {
        return Elapsed() >= m_timeoutInterval;
    }
};

} // namespace

namespace NetworkTests {

class ConsommeTests;

class NetworkTests
{
    WSL_TEST_CLASS(NetworkTests)

    friend class MirroredTests;
    friend class BridgedTests;
    friend class ConsommeTests;

    struct IpAddress
    {
        std::wstring Address;
        uint8_t PrefixLength;
        bool Preferred = false;

        bool operator==(const IpAddress& other) const
        {
            return Address == other.Address && PrefixLength == other.PrefixLength;
        }

        std::wstring GetPrefix() const
        {
            DWORD status = ERROR_INVALID_FUNCTION;
            SOCKADDR_INET* address = nullptr;
            unsigned char* addressPointer{};

            NET_ADDRESS_INFO netAddrInfo{};
            status = ParseNetworkString(Address.c_str(), NET_STRING_IP_ADDRESS, &netAddrInfo, nullptr, nullptr);
            if (status != NO_ERROR)
            {
                return std::wstring(L"");
            }

            address = reinterpret_cast<SOCKADDR_INET*>(&netAddrInfo.IpAddress);
            addressPointer = (address->si_family == AF_INET) ? reinterpret_cast<unsigned char*>(&address->Ipv4.sin_addr)
                                                             : address->Ipv6.sin6_addr.u.Byte;

            constexpr int c_numBitsPerByte = 8;
            for (int i = 0, currPrefixLength = PrefixLength; i < INET_ADDR_LENGTH(address->si_family); i++, currPrefixLength -= c_numBitsPerByte)
            {
                if (currPrefixLength < c_numBitsPerByte)
                {
                    const int bitShiftAmt = (c_numBitsPerByte - std::max(currPrefixLength, 0));
                    addressPointer[i] &= (0xFF >> bitShiftAmt) << bitShiftAmt;
                }
            }

            return wsl::windows::common::string::SockAddrInetToWstring(*address) + L"/" + std::to_wstring(PrefixLength);
        }
    };

    struct InterfaceState
    {
        std::wstring Name;
        std::vector<IpAddress> V4Addresses;
        std::optional<std::wstring> Gateway;
        std::vector<IpAddress> V6Addresses;
        std::optional<std::wstring> V6Gateway;

        bool Up = false;
        int Mtu = 0;
        bool Rename = false;
    };

    struct Route
    {
        std::wstring Via;
        std::wstring Device;
        std::optional<std::wstring> Prefix;
        int Metric = 0;

        bool operator==(const Route& other) const
        {
            return Via == other.Via && Device == other.Device && Prefix == other.Prefix;
        }
    };

    struct RoutingTableState
    {
        std::optional<Route> DefaultRoute;
        std::vector<Route> Routes;
    };

    enum class FirewallType
    {
        Host,
        HyperV
    };

    struct FirewallRule
    {
        FirewallType Type;
        std::wstring Name;
        std::wstring RemotePorts;
        std::wstring Action;
        std::wstring VmCreatorId;
    };

    GUID AdapterId;

    TEST_CLASS_SETUP(TestClassSetup)
    {
        VERIFY_ARE_EQUAL(LxsstuInitialize(false), TRUE);

        return true;
    }

    TEST_CLASS_CLEANUP(TestClassCleanup)
    {
        if (LxsstuVmMode())
        {
            WslShutdown();
        }

        VERIFY_NO_THROW(LxsstuUninitialize(false));

        return true;
    }

    TEST_METHOD_SETUP(MethodSetup)
    {
        if (!LxsstuVmMode())
        {
            return true;
        }

        AdapterId = NetworkTests::QueryAdapterId();
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ln -f -s /init /gns"), (DWORD)0);

        return true;
    }

    WSL2_TEST_METHOD(MirroredRepairRejectsUnelevatedCaller)
    {
        WslKeepAlive workload(nullptr, LXSS_DISTRO_NAME_TEST_L);
        VERIFY_IS_TRUE(wsl::windows::common::install::IsServiceBusy());
        const auto maintenance = OpenNetworkMaintenance();
        const auto token = GetNonElevatedToken(TokenImpersonation);
        VERIFY_IS_FALSE(wsl::windows::common::security::IsTokenElevated(token.get()));

        ULONG removed = 1;
        HRESULT operationResult = E_UNEXPECTED;
        const auto impersonate = wil::impersonate_token(token.get());
        VERIFY_ARE_EQUAL(E_ACCESSDENIED, maintenance->ResetMirroredNetworks(&removed, &operationResult));
        VERIFY_ARE_EQUAL(0UL, removed);
    }

    TEST_METHOD(MirroredRepairTargetSelection)
    {
        using wsl::shared::hns::NetworkFlags;
        using wsl::windows::common::networkrepair::IsRepairTarget;

        wsl::shared::hns::HNSNetwork network{};
        network.Name = L"FSE Switch (Ethernet)";
        network.Type = L"Mirrored";
        network.Flags = NetworkFlags::EnableFlowSteering | NetworkFlags::EnableNonPersistent;
        VERIFY_IS_FALSE(IsRepairTarget(network));
        network.InterfaceConstraint.InterfaceGuid.Data1 = 1;
        VERIFY_IS_TRUE(IsRepairTarget(network));
        network.Flags |= NetworkFlags::EnableFirewall;
        VERIFY_IS_TRUE(IsRepairTarget(network));

        network.Type = L"ICS";
        VERIFY_IS_FALSE(IsRepairTarget(network));
        network.Type = L"NAT";
        VERIFY_IS_FALSE(IsRepairTarget(network));
        network.Type = L"Mirrored";
        network.Name = L"Custom network";
        VERIFY_IS_FALSE(IsRepairTarget(network));
        network.Name = L"FSE Switch (Ethernet)";
        network.Flags |= NetworkFlags::EnablePersistent;
        VERIFY_IS_FALSE(IsRepairTarget(network));
        network.Flags = NetworkFlags::EnableNonPersistent;
        VERIFY_IS_FALSE(IsRepairTarget(network));
    }

    TEST_METHOD(MirroredRepairPreflight)
    {
        using wsl::windows::common::networkrepair::RemoveIdleNetworks;
        using wsl::windows::service::ServiceActivity;
        using Access = ServiceActivity::Access;

        struct TestHost
        {
            std::vector<int> Targets{1, 2};
            std::vector<int> Removed;
            bool Active = false;
            int BusyId = 0;
            bool StartAfterFirstRemoval = false;
            int FailRemovalId = 0;
            bool FailRecheck = false;
            ServiceActivity* Activity = nullptr;
            bool AdmittedDuringRemoval = false;

            std::vector<int> GetTargets() const
            {
                return Targets;
            }

            bool HasComputeSystems() const
            {
                return Active;
            }

            bool IsIdleTarget(int id) const
            {
                if (FailRecheck && !Removed.empty())
                {
                    throw std::runtime_error("Idle check failed");
                }

                return id != BusyId;
            }

            void Remove(int id)
            {
                if (Activity)
                {
                    AdmittedDuringRemoval |= Activity->TryAcquire(Access::Shared);
                }

                if (id == FailRemovalId)
                {
                    throw std::logic_error("Removal failed");
                }

                Removed.push_back(id);
                Active = StartAfterFirstRemoval;
            }
        };

        ULONG removed{};
        TestHost host;
        host.Active = true;
        VERIFY_IS_FALSE(RemoveIdleNetworks(host, removed));
        host.Active = false;
        host.BusyId = 2;
        VERIFY_IS_FALSE(RemoveIdleNetworks(host, removed));
        VERIFY_IS_TRUE(host.Removed.empty() && removed == 0);

        host.BusyId = 0;
        host.StartAfterFirstRemoval = true;
        VERIFY_IS_FALSE(RemoveIdleNetworks(host, removed));
        VERIFY_IS_TRUE(host.Removed == std::vector<int>{1} && removed == 1);

        TestHost failure;
        failure.FailRemovalId = 1;
        VERIFY_THROWS(RemoveIdleNetworks(failure, removed), std::logic_error);
        VERIFY_IS_TRUE(removed == 0);

        failure.Targets = {1, 2, 3};
        failure.FailRemovalId = 3;
        VERIFY_THROWS(RemoveIdleNetworks(failure, removed), std::logic_error);
        VERIFY_IS_TRUE(removed == 2);

        TestHost recheck;
        recheck.FailRecheck = true;
        VERIFY_THROWS(RemoveIdleNetworks(recheck, removed), std::runtime_error);
        VERIFY_IS_TRUE(recheck.Removed == std::vector<int>{1} && removed == 1);

        ServiceActivity activity;
        VERIFY_IS_TRUE(activity.TryAcquire(Access::Exclusive));
        TestHost idle;
        idle.Activity = &activity;
        VERIFY_IS_TRUE(RemoveIdleNetworks(idle, removed));
        VERIFY_IS_TRUE(idle.Removed == idle.Targets && removed == 2);
        VERIFY_IS_FALSE(idle.AdmittedDuringRemoval);
        activity.Release();
        VERIFY_IS_TRUE(activity.TryAcquire(Access::Shared));
        activity.Release();

        idle.Targets.clear();
        VERIFY_IS_TRUE(RemoveIdleNetworks(idle, removed));
        VERIFY_IS_TRUE(removed == 0);
    }

    TEST_METHOD(MirroredRepairAdmission)
    {
        using wsl::windows::service::ServiceActivity;
        using Access = ServiceActivity::Access;

        ServiceActivity activity;
        VERIFY_IS_TRUE(activity.TryAcquire(Access::Shared));
        VERIFY_IS_TRUE(activity.TryAcquire(Access::Shared));
        VERIFY_IS_FALSE(activity.TryAcquire(Access::Exclusive));
        activity.Release();
        VERIFY_IS_FALSE(activity.TryAcquire(Access::Exclusive));
        activity.Release();
        VERIFY_IS_FALSE(activity.IsBusy());

        VERIFY_IS_TRUE(activity.TryAcquire(Access::Exclusive));
        VERIFY_IS_TRUE(activity.IsBusy());
        VERIFY_IS_FALSE(activity.TryAcquire(Access::Shared));
        VERIFY_IS_FALSE(activity.TryAcquire(Access::Exclusive));
        activity.Release();
        VERIFY_IS_FALSE(activity.IsBusy());
        VERIFY_IS_TRUE(activity.TryAcquire(Access::Shared));
        activity.Release();
    }

    TEST_METHOD(DefaultRouteClassification)
    {
        const auto makeRoute = [](ADDRESS_FAMILY family, const wchar_t* destination, uint8_t prefixLength) {
            MIB_IPFORWARD_ROW2 routeRow{};
            routeRow.DestinationPrefix.Prefix = wsl::windows::common::string::StringToSockAddrInet(destination);
            routeRow.DestinationPrefix.PrefixLength = prefixLength;
            routeRow.NextHop.si_family = family;
            return wsl::core::networking::EndpointRoute(routeRow);
        };

        VERIFY_IS_TRUE(makeRoute(AF_INET, L"0.0.0.0", 0).IsDefault());
        VERIFY_IS_FALSE(makeRoute(AF_INET, L"0.0.0.0", 1).IsDefault());
        VERIFY_IS_FALSE(makeRoute(AF_INET, L"128.0.0.0", 1).IsDefault());
        VERIFY_IS_FALSE(makeRoute(AF_INET, L"0.0.0.0", 32).IsDefault());

        VERIFY_IS_TRUE(makeRoute(AF_INET6, L"::", 0).IsDefault());
        VERIFY_IS_FALSE(makeRoute(AF_INET6, L"::", 1).IsDefault());
        VERIFY_IS_FALSE(makeRoute(AF_INET6, L"8000::", 1).IsDefault());
        VERIFY_IS_FALSE(makeRoute(AF_INET6, L"::", 128).IsDefault());
    }

    TEST_METHOD(FallbackIpv4Gateway)
    {
        const auto getGateway = [](const wchar_t* address, uint8_t prefixLength) {
            wsl::core::networking::EndpointIpAddress endpoint{};
            endpoint.Address = wsl::windows::common::string::StringToSockAddrInet(address);
            endpoint.PrefixLength = prefixLength;
            return wsl::windows::common::string::SockAddrInetToWstring(wsl::core::networking::GetFallbackIpv4Gateway(endpoint));
        };

        VERIFY_ARE_EQUAL(getGateway(L"198.18.0.1", 30), std::wstring(L"198.18.0.2"));
        VERIFY_ARE_EQUAL(getGateway(L"198.18.0.2", 30), std::wstring(L"198.18.0.1"));
        VERIFY_ARE_EQUAL(getGateway(L"198.18.0.0", 31), std::wstring(L"198.18.0.1"));
        VERIFY_ARE_EQUAL(getGateway(L"198.18.0.1", 31), std::wstring(L"198.18.0.0"));
        VERIFY_ARE_EQUAL(getGateway(L"198.18.0.4", 32), std::wstring(L"198.18.0.5"));
        VERIFY_ARE_EQUAL(getGateway(L"198.18.0.5", 32), std::wstring(L"198.18.0.4"));
    }

    WSL2_TEST_METHOD(RemoveAndAddDefaultRoute)
    {
        TestCase({{L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1"}});

        // Verify that the default routes are set
        auto state = GetIpv4RoutingTableState();
        VERIFY_IS_TRUE(state.DefaultRoute.has_value());
        VERIFY_ARE_EQUAL(state.DefaultRoute->Via, L"192.168.0.1");

        auto v6State = GetIpv6RoutingTableState();
        VERIFY_IS_TRUE(v6State.DefaultRoute.has_value());
        VERIFY_ARE_EQUAL(v6State.DefaultRoute->Via, L"fc00::1");

        // Now remove them
        wsl::shared::hns::Route route;
        route.NextHop = L"192.168.0.1";
        route.DestinationPrefix = LX_INIT_DEFAULT_ROUTE_PREFIX;
        route.Family = AF_INET;
        SendDeviceSettingsRequest(L"eth0", route, ModifyRequestType::Remove, GuestEndpointResourceType::Route);

        wsl::shared::hns::Route v6Route;
        v6Route.NextHop = L"fc00::1";
        v6Route.DestinationPrefix = LX_INIT_DEFAULT_ROUTE_V6_PREFIX;
        v6Route.Family = AF_INET6;
        SendDeviceSettingsRequest(L"eth0", v6Route, ModifyRequestType::Remove, GuestEndpointResourceType::Route);

        // Verify that the routes are removed
        state = GetIpv4RoutingTableState();
        VERIFY_IS_FALSE(state.DefaultRoute.has_value());

        v6State = GetIpv6RoutingTableState();
        VERIFY_IS_FALSE(v6State.DefaultRoute.has_value());

        // Add them again
        SendDeviceSettingsRequest(L"eth0", route, ModifyRequestType::Add, GuestEndpointResourceType::Route);
        SendDeviceSettingsRequest(L"eth0", v6Route, ModifyRequestType::Add, GuestEndpointResourceType::Route);

        // Verify that the routes are restored
        state = GetIpv4RoutingTableState();
        VERIFY_IS_TRUE(state.DefaultRoute.has_value());
        VERIFY_ARE_EQUAL(state.DefaultRoute->Via, L"192.168.0.1");
        VERIFY_ARE_EQUAL(state.DefaultRoute->Device, L"eth0");

        v6State = GetIpv6RoutingTableState();
        VERIFY_IS_TRUE(v6State.DefaultRoute.has_value());
        VERIFY_ARE_EQUAL(v6State.DefaultRoute->Via, L"fc00::1");
        VERIFY_ARE_EQUAL(v6State.DefaultRoute->Device, L"eth0");
    }

    WSL2_TEST_METHOD(AddDefaultRouteWithOfflinkGateway)
    {
        TestCase({{L"eth0", {{L"100.96.5.160", 32}}, L"100.96.5.161"}});
    }

    WSL2_TEST_METHOD(AddRemoveDefaultOnlinkRoutes)
    {
        wsl::shared::hns::Route defaultRouteV4;
        defaultRouteV4.NextHop = L"0.0.0.0";
        defaultRouteV4.DestinationPrefix = LX_INIT_DEFAULT_ROUTE_PREFIX;
        defaultRouteV4.Family = AF_INET;
        defaultRouteV4.Metric = 1;
        SendDeviceSettingsRequest(L"eth0", defaultRouteV4, ModifyRequestType::Add, GuestEndpointResourceType::Route);

        wsl::shared::hns::Route defaultRouteV6;
        defaultRouteV6.NextHop = L"::";
        defaultRouteV6.DestinationPrefix = LX_INIT_DEFAULT_ROUTE_V6_PREFIX;
        defaultRouteV6.Family = AF_INET6;
        defaultRouteV6.Metric = 1;
        SendDeviceSettingsRequest(L"eth0", defaultRouteV6, ModifyRequestType::Add, GuestEndpointResourceType::Route);

        const bool defaultV4RouteExists =
            LxsstuLaunchWsl(L"ip -4 route show | grep \"default dev eth0\" | grep -w \"metric 1\"") == (DWORD)0;
        const bool defaultV6RouteExists =
            LxsstuLaunchWsl(L"ip -6 route show | grep \"default dev eth0\" | grep -w \"metric 1\"") == (DWORD)0;

        SendDeviceSettingsRequest(L"eth0", defaultRouteV4, ModifyRequestType::Remove, GuestEndpointResourceType::Route);
        SendDeviceSettingsRequest(L"eth0", defaultRouteV6, ModifyRequestType::Remove, GuestEndpointResourceType::Route);

        const bool defaultV4RouteRemoved =
            LxsstuLaunchWsl(L"ip -4 route show | grep \"default dev eth0\" | grep -w \"metric 1\"") != (DWORD)0;
        const bool defaultV6RouteRemoved =
            LxsstuLaunchWsl(L"ip -6 route show | grep \"default dev eth0\" | grep -w \"metric 1\"") != (DWORD)0;

        VERIFY_IS_TRUE(defaultV4RouteExists);
        VERIFY_IS_TRUE(defaultV6RouteExists);
        VERIFY_IS_TRUE(defaultV4RouteRemoved);
        VERIFY_IS_TRUE(defaultV6RouteRemoved);
    }

    WSL2_TEST_METHOD(SetInterfaceDownAndUp)
    {
        // Disconnect interface
        wsl::shared::hns::NetworkInterface link;
        link.Connected = false;
        RunGns(link, ModifyRequestType::Update, GuestEndpointResourceType::Interface);
        VERIFY_IS_FALSE(GetInterfaceState(L"eth0").Up);

        // Connect it again
        link.Connected = true;
        RunGns(link, ModifyRequestType::Update, GuestEndpointResourceType::Interface);
        VERIFY_IS_TRUE(GetInterfaceState(L"eth0").Up);
    }

    WSL2_TEST_METHOD(SetMtu)
    {
        const auto output = LxsstuLaunchWslAndCaptureOutput(L"ip -j -d link show dev eth0", 0).first;
        const auto device = nlohmann::json::parse(wsl::shared::string::WideToMultiByte(output)).at(0);
        const auto maxMtu = device.at("max_mtu").get<int>();

        wsl::shared::hns::NetworkInterface link;
        link.Connected = true;
        auto restoreMtu = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] {
            link.NlMtu = device.at("mtu").get<uint32_t>();
            RunGns(link, ModifyRequestType::Update, GuestEndpointResourceType::Interface);
        });

        // Set MTU - must be 1280 bytes or above to meet IPv6 minimum MTU requirement
        link.NlMtu = 1280;
        RunGns(link, ModifyRequestType::Update, GuestEndpointResourceType::Interface);
        VERIFY_ARE_EQUAL(GetInterfaceState(L"eth0").Mtu, 1280);

        link.NlMtu = maxMtu + 1;
        RunGns(link, ModifyRequestType::Update, GuestEndpointResourceType::Interface);
        VERIFY_ARE_EQUAL(GetInterfaceState(L"eth0").Mtu, maxMtu);
    }

    WSL2_TEST_METHOD(AddAndRemoveCustomRoute)
    {
        TestCase({{L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1"}});

        // Add custom routes, one per address family
        wsl::shared::hns::Route route;
        route.NextHop = L"192.168.0.12";
        route.DestinationPrefix = L"192.168.2.0/24";
        route.Family = AF_INET;
        SendDeviceSettingsRequest(L"eth0", route, ModifyRequestType::Add, GuestEndpointResourceType::Route);

        wsl::shared::hns::Route v6Route;
        v6Route.NextHop = L"fc00::12";
        v6Route.DestinationPrefix = L"fc00:abcd::/80";
        v6Route.Family = AF_INET6;
        SendDeviceSettingsRequest(L"eth0", v6Route, ModifyRequestType::Add, GuestEndpointResourceType::Route);

        // Check that the routes are there
        const bool v4CustomRouteExists = RouteExists({L"192.168.0.12", L"eth0", L"192.168.2.0/24"});
        const bool v6CustomRouteExists = RouteExists({L"fc00::12", L"eth0", L"fc00:abcd::/80"});

        // Now remove them
        SendDeviceSettingsRequest(L"eth0", route, ModifyRequestType::Remove, GuestEndpointResourceType::Route);
        SendDeviceSettingsRequest(L"eth0", v6Route, ModifyRequestType::Remove, GuestEndpointResourceType::Route);

        // Check that the routes are gone
        const bool v4CustomRouteGone = !RouteExists({L"192.168.0.12", L"eth0", L"192.168.2.0/24"});
        const bool v6CustomRouteGone = !RouteExists({L"fc00::12", L"eth0", L"fc00:abcd::/80"});

        VERIFY_IS_TRUE(v4CustomRouteExists);
        VERIFY_IS_TRUE(v6CustomRouteExists);

        VERIFY_IS_TRUE(v4CustomRouteGone);
        VERIFY_IS_TRUE(v6CustomRouteGone);
    }

    WSL2_TEST_METHOD(AddRouteWithMetrics)
    {
        TestCase({{L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1"}});

        // Add a custom route per address family
        wsl::shared::hns::Route route;
        route.NextHop = L"192.168.0.12";
        route.DestinationPrefix = L"192.168.2.0/24";
        route.Family = AF_INET;
        route.Metric = 12;
        SendDeviceSettingsRequest(L"eth0", route, ModifyRequestType::Add, GuestEndpointResourceType::Route);

        wsl::shared::hns::Route v6Route;
        v6Route.NextHop = L"fc00::12";
        v6Route.DestinationPrefix = L"fc00:abcd::/64";
        v6Route.Family = AF_INET6;
        v6Route.Metric = 12;
        SendDeviceSettingsRequest(L"eth0", v6Route, ModifyRequestType::Add, GuestEndpointResourceType::Route);

        // Check that the routes are there
        const bool v4CustomRouteExists = RouteExists({L"192.168.0.12", L"eth0", L"192.168.2.0/24", 12});
        const bool v6CustomRouteExists = RouteExists({L"fc00::12", L"eth0", L"fc00:abcd::/64", 12});

        // Now remove them
        SendDeviceSettingsRequest(L"eth0", route, ModifyRequestType::Remove, GuestEndpointResourceType::Route);
        SendDeviceSettingsRequest(L"eth0", v6Route, ModifyRequestType::Remove, GuestEndpointResourceType::Route);

        // Check that the routes are gone
        const bool v4CustomRouteGone = !RouteExists({L"192.168.0.12", L"eth0", L"192.168.2.0/24", 12});
        const bool v6CustomRouteGone = !RouteExists({L"fc00::12", L"eth0", L"fc00:abcd::/64", 12});

        VERIFY_IS_TRUE(v4CustomRouteExists);
        VERIFY_IS_TRUE(v6CustomRouteExists);

        VERIFY_IS_TRUE(v4CustomRouteGone);
        VERIFY_IS_TRUE(v6CustomRouteGone);
    }

    // Verifies the netlink flags used to add routes don't cause failures for the exact same route added on a different interface.
    WSL2_TEST_METHOD(DuplicateRoutesOnMultipleInterfaces)
    {
        TestCase({{L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1"}});

        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link add dummy0 type veth peer name dummy0peer"), (DWORD)0);
        // Deleting dummy0 will also delete dummy0peer automatically
        auto cleanupDummy = wil::scope_exit([&] { LxsstuLaunchWsl(L"ip link delete dummy0"); });
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link set dummy0 up"), (DWORD)0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link set dummy0peer up"), (DWORD)0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip addr add 192.168.0.3/24 dev dummy0"), (DWORD)0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip addr add fc00::3/64 dev dummy0"), (DWORD)0);

        // Same destination prefix, metric, and gateway on both interfaces - differing only by oif.
        wsl::shared::hns::Route v4Route;
        v4Route.NextHop = L"192.168.0.12";
        v4Route.DestinationPrefix = L"192.168.77.0/24";
        v4Route.Family = AF_INET;
        v4Route.Metric = 7;
        SendDeviceSettingsRequest(L"eth0", v4Route, ModifyRequestType::Add, GuestEndpointResourceType::Route);
        SendDeviceSettingsRequest(L"dummy0", v4Route, ModifyRequestType::Add, GuestEndpointResourceType::Route);

        wsl::shared::hns::Route v6Route;
        v6Route.NextHop = L"fc00::12";
        v6Route.DestinationPrefix = L"fc00:77::/80";
        v6Route.Family = AF_INET6;
        v6Route.Metric = 7;
        SendDeviceSettingsRequest(L"eth0", v6Route, ModifyRequestType::Add, GuestEndpointResourceType::Route);
        SendDeviceSettingsRequest(L"dummy0", v6Route, ModifyRequestType::Add, GuestEndpointResourceType::Route);

        const bool v4RouteOnEth0 = RouteExists({L"192.168.0.12", L"eth0", L"192.168.77.0/24", 7});
        const bool v4RouteOnDummy0 = RouteExists({L"192.168.0.12", L"dummy0", L"192.168.77.0/24", 7});

        // Unlike IPv4, the kernel merges same-prefix/same-metric IPv6 routes into a single ECMP
        // route with one "nexthop via ... dev ..." line per interface, so check each nexthop's
        // presence directly rather than via the single-line RouteExists parser. Sample output:
        //   fc00:77::/80 proto kernel metric 7 pref medium
        //           nexthop via fc00::12 dev eth0 weight 1
        //           nexthop via fc00::12 dev dummy0 weight 1
        auto v6RouteExists = [](const std::wstring& device) {
            return LxsstuLaunchWsl(L"ip -6 route show fc00:77::/80 | grep \"via fc00::12\" | grep -w " + device) == (DWORD)0;
        };
        const bool v6RouteOnEth0 = v6RouteExists(L"eth0");
        const bool v6RouteOnDummy0 = v6RouteExists(L"dummy0");

        SendDeviceSettingsRequest(L"eth0", v4Route, ModifyRequestType::Remove, GuestEndpointResourceType::Route);
        SendDeviceSettingsRequest(L"dummy0", v4Route, ModifyRequestType::Remove, GuestEndpointResourceType::Route);
        SendDeviceSettingsRequest(L"eth0", v6Route, ModifyRequestType::Remove, GuestEndpointResourceType::Route);
        SendDeviceSettingsRequest(L"dummy0", v6Route, ModifyRequestType::Remove, GuestEndpointResourceType::Route);

        const bool v4RouteGoneEth0 = !RouteExists({L"192.168.0.12", L"eth0", L"192.168.77.0/24", 7});
        const bool v4RouteGoneDummy0 = !RouteExists({L"192.168.0.12", L"dummy0", L"192.168.77.0/24", 7});
        const bool v6RouteGoneEth0 = !v6RouteExists(L"eth0");
        const bool v6RouteGoneDummy0 = !v6RouteExists(L"dummy0");

        VERIFY_IS_TRUE(v4RouteOnEth0);
        VERIFY_IS_TRUE(v4RouteOnDummy0);
        VERIFY_IS_TRUE(v6RouteOnEth0);
        VERIFY_IS_TRUE(v6RouteOnDummy0);

        VERIFY_IS_TRUE(v4RouteGoneEth0);
        VERIFY_IS_TRUE(v4RouteGoneDummy0);
        VERIFY_IS_TRUE(v6RouteGoneEth0);
        VERIFY_IS_TRUE(v6RouteGoneDummy0);
    }

    WSL2_TEST_METHOD(ResetRoutes)
    {
        TestCase({{L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1"}});

        // Add a custom route per address family
        wsl::shared::hns::Route route;
        route.NextHop = L"192.168.0.12";
        route.DestinationPrefix = L"192.168.2.0/24";
        route.Family = AF_INET;
        SendDeviceSettingsRequest(L"eth0", route, ModifyRequestType::Add, GuestEndpointResourceType::Route);

        wsl::shared::hns::Route v6Route;
        v6Route.NextHop = L"fc00::12";
        v6Route.DestinationPrefix = L"fc00:abcd::/80";
        v6Route.Family = AF_INET6;
        SendDeviceSettingsRequest(L"eth0", v6Route, ModifyRequestType::Add, GuestEndpointResourceType::Route);

        // Check that the custom routes are there
        bool v4RouteExists = RouteExists({L"192.168.0.12", L"eth0", L"192.168.2.0/24"});
        bool v6RouteExists = RouteExists({L"fc00::12", L"eth0", L"fc00:abcd::/80"});

        // Reset the routing table
        SendDeviceSettingsRequest(L"eth0", route, ModifyRequestType::Reset, GuestEndpointResourceType::Route);
        SendDeviceSettingsRequest(L"eth0", v6Route, ModifyRequestType::Reset, GuestEndpointResourceType::Route);

        // Check that both routes are gone, per address family
        bool v4RouteGoneAfterReset = !RouteExists({L"192.168.0.12", L"eth0", L"192.168.2.0/24"});
        auto state = GetIpv4RoutingTableState();
        bool v4GwGoneAfterReset = !state.DefaultRoute.has_value();

        bool v6RouteGoneAfterReset = !RouteExists({L"fc00::12", L"eth0", L"fc00:abcd::/80"});
        auto v6State = GetIpv6RoutingTableState();
        bool v6GwGoneAfterReset = !v6State.DefaultRoute.has_value();

        // Add the custom and default routes back
        SendDeviceSettingsRequest(L"eth0", route, ModifyRequestType::Add, GuestEndpointResourceType::Route);
        route.DestinationPrefix = LX_INIT_DEFAULT_ROUTE_PREFIX;
        route.NextHop = L"192.168.0.1";
        SendDeviceSettingsRequest(L"eth0", route, ModifyRequestType::Add, GuestEndpointResourceType::Route);

        SendDeviceSettingsRequest(L"eth0", v6Route, ModifyRequestType::Add, GuestEndpointResourceType::Route);
        v6Route.DestinationPrefix = LX_INIT_DEFAULT_ROUTE_V6_PREFIX;
        v6Route.NextHop = L"fc00::1";
        SendDeviceSettingsRequest(L"eth0", v6Route, ModifyRequestType::Add, GuestEndpointResourceType::Route);

        // Verify that all the routes are there
        bool v4RouteRestored = RouteExists({L"192.168.0.12", L"eth0", L"192.168.2.0/24"});
        state = GetIpv4RoutingTableState();
        bool v4GwRestored = state.DefaultRoute.has_value();
        bool v4GwRestoredCorrectly = state.DefaultRoute->Via == L"192.168.0.1";

        bool v6RouteRestored = RouteExists({L"fc00::12", L"eth0", L"fc00:abcd::/80"});
        v6State = GetIpv6RoutingTableState();
        bool v6GwRestored = v6State.DefaultRoute.has_value();
        bool v6GwRestoredCorrectly = v6State.DefaultRoute->Via == L"fc00::1";

        VERIFY_IS_TRUE(v4RouteExists);
        VERIFY_IS_TRUE(v6RouteExists);

        VERIFY_IS_TRUE(v4RouteGoneAfterReset);
        VERIFY_IS_TRUE(v4GwGoneAfterReset);
        VERIFY_IS_TRUE(v6RouteGoneAfterReset);
        VERIFY_IS_TRUE(v6GwGoneAfterReset);

        VERIFY_IS_TRUE(v4RouteRestored);
        VERIFY_IS_TRUE(v4GwRestored);
        VERIFY_IS_TRUE(v4GwRestoredCorrectly);
        VERIFY_IS_TRUE(v6RouteRestored);
        VERIFY_IS_TRUE(v6GwRestored);
        VERIFY_IS_TRUE(v6GwRestoredCorrectly);
    }

    WSL2_TEST_METHOD(ResetRoutesTwice)
    {
        TestCase({{L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1"}});

        auto state = GetIpv4RoutingTableState();
        VERIFY_IS_TRUE(state.DefaultRoute.has_value());

        auto v6State = GetIpv6RoutingTableState();
        VERIFY_IS_TRUE(v6State.DefaultRoute.has_value());

        // Reset the IPv4 table twice
        wsl::shared::hns::Route route;
        route.Family = AF_INET;
        SendDeviceSettingsRequest(L"eth0", route, ModifyRequestType::Reset, GuestEndpointResourceType::Route);
        SendDeviceSettingsRequest(L"eth0", route, ModifyRequestType::Reset, GuestEndpointResourceType::Route);

        state = GetIpv4RoutingTableState();
        VERIFY_IS_FALSE(state.DefaultRoute.has_value());
        VERIFY_IS_TRUE(state.Routes.empty());

        // Then reset the IPv6 table twice
        route.Family = AF_INET6;
        SendDeviceSettingsRequest(L"eth0", route, ModifyRequestType::Reset, GuestEndpointResourceType::Route);
        SendDeviceSettingsRequest(L"eth0", route, ModifyRequestType::Reset, GuestEndpointResourceType::Route);

        state = GetIpv6RoutingTableState();
        VERIFY_IS_FALSE(state.DefaultRoute.has_value());
        VERIFY_IS_TRUE(state.Routes.empty());
    }

    TEST_METHOD(TrackedRouteOrderingPreservesRouteIdentity)
    {
        const auto makeRoute = [](const wchar_t* destination, uint8_t prefixLength, const wchar_t* nextHop, ULONG metric = 10) {
            MIB_IPFORWARD_ROW2 routeRow{};
            routeRow.DestinationPrefix.Prefix = wsl::windows::common::string::StringToSockAddrInet(destination);
            routeRow.DestinationPrefix.PrefixLength = prefixLength;
            routeRow.NextHop = wsl::windows::common::string::StringToSockAddrInet(nextHop);
            routeRow.Metric = metric;
            return wsl::core::networking::EndpointRoute(routeRow);
        };

        std::set<wsl::core::networking::TrackedRoute> routes;
        routes.emplace(makeRoute(L"10.0.0.0", 8, L"192.168.0.1"));
        routes.emplace(makeRoute(L"10.0.0.0", 24, L"192.168.0.1"));
        routes.emplace(makeRoute(L"10.0.0.0", 24, L"192.168.0.2"));
        routes.emplace(makeRoute(L"10.0.0.0", 24, L"192.168.0.2", 20));
        routes.emplace(makeRoute(L"10.0.0.0", 24, L"192.168.0.2"));

        VERIFY_ARE_EQUAL(static_cast<size_t>(4), routes.size());

        auto autoGeneratedRoute = makeRoute(L"192.168.0.0", 24, L"0.0.0.0");
        autoGeneratedRoute.IsAutoGeneratedPrefixRoute = true;
        const wsl::core::networking::TrackedRoute trackedAutoGeneratedRoute(autoGeneratedRoute);
        const wsl::core::networking::TrackedRoute trackedOnlinkRoute(makeRoute(L"192.168.1.0", 24, L"0.0.0.0"));
        const wsl::core::networking::TrackedRoute trackedOfflinkRoute(makeRoute(L"192.168.2.0", 24, L"192.168.0.1"));

        VERIFY_IS_TRUE(trackedAutoGeneratedRoute < trackedOnlinkRoute);
        VERIFY_IS_TRUE(trackedOnlinkRoute < trackedOfflinkRoute);
    }

    WSL2_TEST_METHOD(UpdateIpAddress)
    {
        TestCase({{L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1"}});

        // Verify that the IPs are in the preferred state
        auto interfaceState = GetInterfaceState(L"eth0");
        VERIFY_ARE_EQUAL(1, interfaceState.V4Addresses.size());
        VERIFY_ARE_EQUAL(L"192.168.0.2", interfaceState.V4Addresses[0].Address);
        VERIFY_IS_TRUE(interfaceState.V4Addresses[0].Preferred);

        VERIFY_ARE_EQUAL(1, interfaceState.V6Addresses.size());
        VERIFY_ARE_EQUAL(L"fc00::2", interfaceState.V6Addresses[0].Address);
        VERIFY_IS_TRUE(interfaceState.V6Addresses[0].Preferred);

        // Change current ip addresses to be deprecated
        wsl::shared::hns::IPAddress address;
        address.Address = L"192.168.0.2";
        address.OnLinkPrefixLength = 24;
        address.Family = AF_INET;
        address.PreferredLifetime = 0;
        SendDeviceSettingsRequest(L"eth0", address, ModifyRequestType::Update, GuestEndpointResourceType::IPAddress);

        wsl::shared::hns::IPAddress v6Address;
        v6Address.Address = L"fc00::2";
        v6Address.OnLinkPrefixLength = 64;
        v6Address.Family = AF_INET6;
        address.PreferredLifetime = 0;
        SendDeviceSettingsRequest(L"eth0", v6Address, ModifyRequestType::Update, GuestEndpointResourceType::IPAddress);

        // Validate that the IPs are no longer preferred
        interfaceState = GetInterfaceState(L"eth0");
        VERIFY_ARE_EQUAL(1, interfaceState.V4Addresses.size());
        VERIFY_ARE_EQUAL(L"192.168.0.2", interfaceState.V4Addresses[0].Address);
        VERIFY_IS_FALSE(interfaceState.V4Addresses[0].Preferred);

        VERIFY_ARE_EQUAL(1, interfaceState.V6Addresses.size());
        VERIFY_ARE_EQUAL(L"fc00::2", interfaceState.V6Addresses[0].Address);
        VERIFY_IS_FALSE(interfaceState.V6Addresses[0].Preferred);
    }

    enum IpPrefixOrigin
    {
        IpPrefixOriginOther = 0,
        IpPrefixOriginManual,
        IpPrefixOriginWellKnown,
        IpPrefixOriginDhcp,
        IpPrefixOriginRouterAdvertisement,
    };

    enum IpSuffixOrigin
    {
        IpSuffixOriginOther = 0,
        IpSuffixOriginManual,
        IpSuffixOriginWellKnown,
        IpSuffixOriginDhcp,
        IpSuffixOriginLinkLayerAddress,
        IpSuffixOriginRandom,
    };

    WSL2_TEST_METHOD(TemporaryAddress)
    {
        TestCase({{L"eth0", {}, {}, {{L"fc00::2", 64}}, L"fc00::1"}});

        // Make the address public
        wsl::shared::hns::IPAddress v6Address;
        v6Address.Address = L"fc00::2";
        v6Address.OnLinkPrefixLength = 64;
        v6Address.Family = AF_INET6;
        v6Address.PrefixOrigin = IpPrefixOriginRouterAdvertisement;
        v6Address.SuffixOrigin = IpSuffixOriginLinkLayerAddress;
        v6Address.PreferredLifetime = 0xFFFFFFFF;
        SendDeviceSettingsRequest(L"eth0", v6Address, ModifyRequestType::Update, GuestEndpointResourceType::IPAddress);

        // Add a temporary address
        v6Address.Address = L"fc00::abcd:1234:5678:9999";
        v6Address.OnLinkPrefixLength = 64;
        v6Address.Family = AF_INET6;
        v6Address.PrefixOrigin = IpPrefixOriginRouterAdvertisement;
        v6Address.SuffixOrigin = IpSuffixOriginRandom;
        v6Address.PreferredLifetime = 0xFFFFFFFF;
        SendDeviceSettingsRequest(L"eth0", v6Address, ModifyRequestType::Add, GuestEndpointResourceType::IPAddress);

        // Wait for DAD to finish to avoid it being a factor in source address selection
        std::this_thread::sleep_for(std::chrono::milliseconds(2000));

        VERIFY_ARE_EQUAL(2, GetInterfaceState(L"eth0").V6Addresses.size());

        // Ensure that the temporary address is preferred during source address selection
        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"ip route get 2001::5");
        LogInfo("'ip route get 2001::5' - '%ls'", out.c_str());

        auto [out5, _5] = LxsstuLaunchWslAndCaptureOutput(L"ip addr show eth0");
        LogInfo("[TemporaryAddress] ip addr show output:\r\n%ls", FixLineEndings(out5).c_str());

        std::wsmatch match;
        std::wregex pattern(L"2001::5 from :: via fc00::1 dev eth0 proto kernel src ([a-f,A-F,0-9,:]+)");
        VERIFY_IS_TRUE(std::regex_search(out, match, pattern));
        VERIFY_ARE_EQUAL(2, match.size());
        VERIFY_ARE_EQUAL(L"fc00::abcd:1234:5678:9999", match.str(1));

        // Make another public address
        v6Address.Address = L"fc00::3";
        v6Address.OnLinkPrefixLength = 64;
        v6Address.Family = AF_INET6;
        v6Address.PrefixOrigin = IpPrefixOriginRouterAdvertisement;
        v6Address.SuffixOrigin = IpSuffixOriginLinkLayerAddress;
        v6Address.PreferredLifetime = 0xFFFFFFFF;
        SendDeviceSettingsRequest(L"eth0", v6Address, ModifyRequestType::Add, GuestEndpointResourceType::IPAddress);

        // Test source address selection again
        auto [out2, _2] = LxsstuLaunchWslAndCaptureOutput(L"ip route get 2001::6");
        LogInfo("'ip route get 2001::6' - '%ls'", out2.c_str());

        std::wregex pattern2(L"2001::6 from :: via fc00::1 dev eth0 proto kernel src ([a-f,A-F,0-9,:]+)");
        VERIFY_IS_TRUE(std::regex_search(out2, match, pattern2));
        VERIFY_ARE_EQUAL(2, match.size());
        VERIFY_ARE_EQUAL(L"fc00::abcd:1234:5678:9999", match.str(1));
    }

    WSL2_TEST_METHOD(SimpleCase)
    {
        TestCase({{L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1"}});
    }

    WSL2_TEST_METHOD(AddressChange)
    {
        TestCase(
            {{L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1"},
             {L"eth0", {{L"192.168.0.3", 24}}, L"192.168.0.1", {{L"fc00::3", 64}}, L"fc00::1"}});
    }

    WSL2_TEST_METHOD(GatewayChange)
    {
        TestCase(
            {{L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1"},
             {L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.3", {{L"fc00::2", 64}}, L"fc00::3"}});
    }

    WSL2_TEST_METHOD(NetworkChange)
    {
        TestCase(
            {{L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1"},
             {L"eth0", {{L"10.0.0.2", 16}}, L"10.0.0.1", {{L"fc00:abcd::5", 80}}, L"fc00:abcd::1"}});
    }

    WSL2_TEST_METHOD(NetworkChangeAndBack)
    {
        TestCase(
            {{L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1"},
             {L"eth0", {{L"10.0.0.2", 16}}, L"10.0.0.1", {{L"fc00:abcd::5", 80}}, L"fc00:abcd::1"},
             {L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1"}});
    }

    WSL2_TEST_METHOD(NoChange)
    {
        TestCase(
            {{L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1"},
             {L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1"}});
    }

    WSL2_TEST_METHOD(MultipleIps)
    {
        TestCase(
            {{L"eth0",
              {{L"192.168.0.2", 24}, {L"192.168.0.3", 24}},
              L"192.168.0.1",
              {{L"fc00::2", 64}, {L"fc00::3", 64}},
              L"fc00::1"}});
    }

    WSL2_TEST_METHOD(MacAddressChangeAndBack)
    {
        const auto originalMac = GetMacAddress();

        wsl::shared::hns::MacAddress macAddress;
        macAddress.PhysicalAddress = "AA-AA-FF-FF-FF-FF";
        SendDeviceSettingsRequest(L"eth0", macAddress, ModifyRequestType::Update, GuestEndpointResourceType::MacAddress);
        VERIFY_ARE_EQUAL(GetMacAddress(), L"aa:aa:ff:ff:ff:ff");

        macAddress.PhysicalAddress = wsl::shared::string::WideToMultiByte(originalMac);
        std::replace(macAddress.PhysicalAddress.begin(), macAddress.PhysicalAddress.end(), ':', '-');
        SendDeviceSettingsRequest(L"eth0", macAddress, ModifyRequestType::Update, GuestEndpointResourceType::MacAddress);
        VERIFY_ARE_EQUAL(GetMacAddress(), originalMac);
    }

    static void VerifyDigDnsResolution(const std::wstring& digCommandLine)
    {
        // dig has exit code 0 when it receives a DNS response
        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(digCommandLine.data(), 0);

        // Verify dig returned a non-empty output
        VERIFY_IS_TRUE(!out.empty());
    }

    static void VerifyDnsResolutionBasic()
    {
        // Verify basic DNS resolution using getent
        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"getent ahosts bing.com", 0);
        VERIFY_IS_TRUE(!out.empty());
    }

    static void VerifyDnsResolutionDig()
    {
        if (HostHasInternetConnectivity(AF_INET))
        {
            // Test A record resolution (IPv4) with both UDP and TCP
            VerifyDigDnsResolution(L"dig +short +time=10 A bing.com");
            VerifyDigDnsResolution(L"dig +tcp +short +time=10 A bing.com");

            // Test reverse DNS lookup
            VerifyDigDnsResolution(L"dig +short +time=10 -x 8.8.8.8");
            VerifyDigDnsResolution(L"dig +tcp +short +time=10 -x 8.8.8.8");
        }
        else
        {
            LogInfo("Host does not have IPv4 internet connectivity. Skipping IPv4 DNS tests.");
        }

        if (HostHasInternetConnectivity(AF_INET6))
        {
            // Test AAAA record resolution (IPv6) with both UDP and TCP
            VerifyDigDnsResolution(L"dig +short +time=10 AAAA bing.com");
            VerifyDigDnsResolution(L"dig +tcp +short +time=10 AAAA bing.com");
        }
        else
        {
            LogInfo("Host does not have IPv6 internet connectivity. Skipping IPv6 DNS tests.");
        }
    }

    static void VerifyDnsResolutionRecordTypes()
    {
        // Test various DNS record types
        VerifyDigDnsResolution(L"dig +short +time=10 MX bing.com");
        VerifyDigDnsResolution(L"dig +short +time=10 NS bing.com");
        VerifyDigDnsResolution(L"dig +short +time=10 TXT bing.com");
        VerifyDigDnsResolution(L"dig +short +time=10 SOA bing.com");
    }

    static void VerifyDnsQueries()
    {
        // query for A/IPv4 records
        VerifyDigDnsResolution(L"dig +short +time=10 A bing.com");
        VerifyDigDnsResolution(L"dig +tcp +short +time=10 A bing.com");

        // query for AAAA/IPv6 records
        VerifyDigDnsResolution(L"dig +short +time=10 AAAA bing.com");
        VerifyDigDnsResolution(L"dig +tcp +short +time=10 AAAA bing.com");

        // query for MX records
        VerifyDigDnsResolution(L"dig +short +time=10 MX bing.com");
        VerifyDigDnsResolution(L"dig +tcp +short +time=10 MX bing.com");

        // query for NS records
        VerifyDigDnsResolution(L"dig +short +time=10 NS bing.com");
        VerifyDigDnsResolution(L"dig +tcp +short +time=10 NS bing.com");

        // reverse DNS lookup
        VerifyDigDnsResolution(L"dig +short +time=10 -x 8.8.8.8");
        VerifyDigDnsResolution(L"dig +tcp +short +time=10 -x 8.8.8.8");

        // query for SOA records
        VerifyDigDnsResolution(L"dig +short +time=10 SOA bing.com");
        VerifyDigDnsResolution(L"dig +tcp +short +time=10 SOA bing.com");

        // query for TXT records
        VerifyDigDnsResolution(L"dig +short +time=10 TXT bing.com");
        VerifyDigDnsResolution(L"dig +tcp +short +time=10 TXT bing.com");

        // query for CNAME records
        VerifyDigDnsResolution(L"dig +time=10 CNAME bing.com");
        VerifyDigDnsResolution(L"dig +tcp +time=10 CNAME bing.com");

        // query for SRV records
        VerifyDigDnsResolution(L"dig +time=10 SRV bing.com");
        VerifyDigDnsResolution(L"dig +tcp +time=10 SRV bing.com");

        // query for ANY - for this option dig expects a large response so it will query directly over TCP,
        // instead of trying UDP first and falling back to TCP.
        VerifyDigDnsResolution(L"dig +short +time=10 ANY bing.com");
    }

    static void VerifyDnsSuffixes()
    {
        WslKeepAlive keepAlive;

        // Verify global DNS suffixes are reflected in Linux
        auto [outGlobal, errGlobal] = LxsstuLaunchPowershellAndCaptureOutput(
            L"Get-DnsClientGlobalSetting | Select-Object -Property SuffixSearchList | ForEach-Object {$_.SuffixSearchList}");

        const std::wstring separators = L" \n\t\r";
        std::vector<std::wstring> quotedOriginalSuffixes;

        for (const auto& suffix : wsl::shared::string::SplitByMultipleSeparators(outGlobal, separators))
        {
            if (!suffix.empty())
            {
                quotedOriginalSuffixes.emplace_back(std::format(L"'{}'", std::regex_replace(suffix, std::wregex(L"'"), L"''")));
                // use grep -F as suffixes can contain '.'
                VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"cat /etc/resolv.conf | grep search | grep -F " + suffix), static_cast<DWORD>(0));
            }
        }

        // Verify per-interface DNS suffixes are reflected in Linux
        auto [outPerInterface, errPerInterface] =
            LxsstuLaunchPowershellAndCaptureOutput(L"Get-DnsClient | ForEach-Object {$_.ConnectionSpecificSuffix}");

        for (const auto& suffix : wsl::shared::string::SplitByMultipleSeparators(outPerInterface, separators))
        {
            if (!suffix.empty())
            {
                // use grep -F as suffixes can contain '.'
                VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"cat /etc/resolv.conf | grep search | grep -F " + suffix), static_cast<DWORD>(0));
            }
        }

        // Verify DNS suffix changes are reflected in Linux without restarting WSL
        const auto restoreCommand = std::format(
            L"Set-DnsClientGlobalSetting -SuffixSearchList @({}) -ErrorAction Stop", wsl::shared::string::Join(quotedOriginalSuffixes, L','));
        auto restoreGlobalSuffixes =
            wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] { LxsstuLaunchPowershellAndCaptureOutput(restoreCommand); });

        GUID suffixId{};
        VERIFY_SUCCEEDED(CoCreateGuid(&suffixId));
        const auto testSuffix = std::format(
            L"wsl-{}.invalid", wsl::shared::string::GuidToString<wchar_t>(suffixId, wsl::shared::string::GuidToStringFlags::None));

        const auto verifySuffix = [&](bool present) {
            VERIFY_NO_THROW(wsl::shared::retry::RetryWithTimeout<void>(
                [&] {
                    const auto [contents, error] = LxsstuLaunchWslAndCaptureOutput(L"cat /etc/resolv.conf", 0);
                    THROW_HR_IF(E_PENDING, (contents.find(testSuffix) != std::wstring::npos) != present);
                },
                std::chrono::milliseconds(100),
                std::chrono::seconds(30)));
        };

        LxsstuLaunchPowershellAndCaptureOutput(
            std::format(L"Set-DnsClientGlobalSetting -SuffixSearchList @('{}') -ErrorAction Stop", testSuffix));
        verifySuffix(true);

        LxsstuLaunchPowershellAndCaptureOutput(restoreCommand);
        restoreGlobalSuffixes.release();
        verifySuffix(false);
    }

    static void VerifyEtcHosts()
    {
        const auto windowsHostsPath = "C:\\Windows\\System32\\drivers\\etc\\hosts";

        // Save existing Windows /etc/hosts
        std::wifstream windowsHostsRead(windowsHostsPath);
        const auto oldWindowsHosts = std::wstring{std::istreambuf_iterator<wchar_t>(windowsHostsRead), {}};
        windowsHostsRead.close();

        auto restoreWindowsHosts = wil::scope_exit([&] {
            std::wofstream windowsHostsWrite(windowsHostsPath);
            windowsHostsWrite << oldWindowsHosts;
        });

        // Add dummy entry matching bing.com to IP 1.2.3.4
        std::wofstream windowsHostsWrite(windowsHostsPath, std::ios_base::app);
        windowsHostsWrite << "\n1.2.3.4 bing.com";
        windowsHostsWrite.close();

        // Verify Linux /etc/hosts does *not* contain 1.2.3.4
        VERIFY_ARE_NOT_EQUAL(LxsstuLaunchWsl(L"cat /etc/hosts | grep -F 1.2.3.4"), static_cast<DWORD>(0));

        // Verify bing.com gets resolved to 1.2.3.4 by dig
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"dig bing.com | grep -F 1.2.3.4"), static_cast<DWORD>(0));
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"dig +tcp bing.com | grep -F 1.2.3.4"), static_cast<DWORD>(0));
    }

    static void VerifyDnsTunneling(const std::wstring& dnsTunnelingIpAddress)
    {
        // Verify /etc/resolv.conf is configured with the expected nameserver
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"cat /etc/resolv.conf | grep nameserver | grep -F " + dnsTunnelingIpAddress), static_cast<DWORD>(0));

        // Verify that we have a working connection.
        GuestClient(L"tcp-connect:bing.com:80");

        // Verify multiple types of DNS queries
        VerifyDnsQueries();

        // Verify resolution via Windows /etc/hosts
        VerifyEtcHosts();

        // Verify DNS tunneling works with systemd enabled
        auto revert = EnableSystemd();

        GuestClient(L"tcp-connect:bing.com:80");
        VerifyDnsQueries();
    }

    TEST_METHOD(ProcessDnsRequest_TcpFailureSendsCloseNotificationOverChannel)
    {
        using wsl::core::networking::DnsResolver;
        using wsl::core::networking::DnsResolverFlags;

        DNS_TUNNELING_TEST_ONLY();
        VERIFY_SUCCEEDED(DnsResolver::LoadDnsResolverMethods());

        const auto lxssKey = wsl::windows::common::registry::OpenLxssMachineKey(KEY_READ);
        const auto constraintName = wsl::windows::common::registry::ReadString(
            lxssKey.get(), nullptr, wsl::core::networking::c_interfaceConstraintKey, L"");
        if (!constraintName.empty())
        {
            LogSkipped("ExternalInterfaceConstraint is configured on this host.");
            return;
        }

        auto [peerSocket, resolverSocket] = MakeSocketPair();
        DnsResolver resolver(std::move(resolverSocket), DnsResolverFlags::None);
        wsl::shared::SocketChannel peerChannel(std::move(peerSocket), "NetworkTests");

        auto sendQuery = [&](uint8_t protocol, uint32_t clientId, std::vector<gsl::byte> payload) {
            wsl::shared::MessageWriter<LX_GNS_DNS_TUNNELING_MESSAGE> request(LxGnsMessageDnsTunneling);
            request->DnsClientIdentifier.Protocol = protocol;
            request->DnsClientIdentifier.DnsClientId = clientId;
            request.WriteSpan(gsl::make_span(payload));
            peerChannel.SendMessage<LX_GNS_DNS_TUNNELING_MESSAGE>(request.Span());
        };

        auto expectTcpCloseNotification = [&](uint32_t expectedClientId) {
            auto [header, span] = peerChannel.ReceiveMessageOrClosed<MESSAGE_HEADER>(5000);
            VERIFY_IS_NOT_NULL(header);
            VERIFY_ARE_EQUAL(LxGnsMessageDnsTunneling, header->MessageType);
            const auto* msg = gslhelpers::try_get_struct<LX_GNS_DNS_TUNNELING_MESSAGE>(span);
            VERIFY_IS_NOT_NULL(msg);
            VERIFY_ARE_EQUAL(static_cast<uint8_t>(IPPROTO_TCP), msg->DnsClientIdentifier.Protocol);
            VERIFY_ARE_EQUAL(expectedClientId, msg->DnsClientIdentifier.DnsClientId);

            const auto dnsReply = span.subspan(offsetof(LX_GNS_DNS_TUNNELING_MESSAGE, Buffer));
            VERIFY_IS_TRUE(dnsReply.empty());
        };

        // 1. Failing UDP query must not send an empty close notification; the next message on the channel
        // must be the close notification for the subsequent failing TCP query.
        const auto zeroQuestionHeader = MakeBytes({0x42, 0x42, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
        sendQuery(IPPROTO_UDP, 6, zeroQuestionHeader);
        sendQuery(IPPROTO_TCP, 7, WrapTcpDnsMessage(zeroQuestionHeader));
        expectTcpCloseNotification(7);

        // 2. Malformed TCP payload must also trigger a close notification instead of hanging.
        sendQuery(IPPROTO_TCP, 8, MakeBytes({0x00, 0x02, 0xDE, 0xAD}));
        expectTcpCloseNotification(8);

        resolver.Stop();
    }

    WSL2_TEST_METHOD(NatDnsTunneling)
    {
        DNS_TUNNELING_TEST_ONLY();

        WslConfigChange config(LxssGenerateTestConfig({.dnsTunneling = true}));

        VerifyDnsTunneling(c_dnsTunnelingDefaultIp);
    }

    WSL2_TEST_METHOD(NatDnsTunnelingWithSpecificIp)
    {
        DNS_TUNNELING_TEST_ONLY();

        WslConfigChange config(LxssGenerateTestConfig({.dnsTunneling = true, .dnsTunnelingIpAddress = L"10.255.255.1"}));

        VerifyDnsTunneling(L"10.255.255.1");
    }

    WSL2_TEST_METHOD(NatDnsTunnelingVerifySuffixes)
    {
        DNS_TUNNELING_TEST_ONLY();

        WslConfigChange config(LxssGenerateTestConfig({.dnsTunneling = true}));

        VerifyDnsSuffixes();
    }

    WSL2_TEST_METHOD(NatWithoutIcsDnsProxy)
    {
        // Verify WSL has connectivity in NAT mode when the ICS DNS proxy is turned off (in which case the DNS servers
        // from Windows are mirrored in Linux)
        WslConfigChange config(LxssGenerateTestConfig({.dnsProxy = false}));

        GuestClient(L"tcp-connect:bing.com:80");
    }

    WSL2_TEST_METHOD(DnsChange)
    {
        wsl::shared::hns::DNS dns;
        dns.ServerList = {L"1.1.1.1"};
        dns.Options = LX_INIT_RESOLVCONF_FULL_HEADER;
        RunGns(dns, ModifyRequestType::Update, GuestEndpointResourceType::DNS);

        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"cat /etc/resolv.conf", 0);
        const std::wstring expected = std::wstring(LX_INIT_RESOLVCONF_FULL_HEADER) + L"nameserver 1.1.1.1\n";
        VERIFY_ARE_EQUAL(expected, out.c_str());
    }

    WSL2_TEST_METHOD(DnsChangeMultipleServerAndSearch)
    {
        wsl::shared::hns::DNS dns;
        dns.ServerList = L"1.1.1.1,1.1.1.2";
        dns.Search = L"foo.microsoft.com,bar.microsoft.com";
        dns.Options = LX_INIT_RESOLVCONF_FULL_HEADER;
        RunGns(dns, ModifyRequestType::Update, GuestEndpointResourceType::DNS);

        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"cat /etc/resolv.conf", 0);

        const std::wstring expected = std::wstring(LX_INIT_RESOLVCONF_FULL_HEADER) +
                                      L"nameserver 1.1.1.1\n"
                                      L"nameserver 1.1.1.2\n"
                                      L"search foo.microsoft.com bar.microsoft.com\n";
        VERIFY_ARE_EQUAL(expected, out.c_str());
    }

    WSL2_TEST_METHOD(DnsResolutionBasic)
    {
        NetworkTests::VerifyDnsResolutionBasic();
    }

    WSL2_TEST_METHOD(DnsResolutionDig)
    {
        NetworkTests::VerifyDnsResolutionDig();
    }

    WSL2_TEST_METHOD(DnsResolutionRecordTypes)
    {
        NetworkTests::VerifyDnsResolutionRecordTypes();
    }

    static void ClearHttpProxySettings(bool userScope)
    {
        auto command = L"Set-WinhttpProxy -SettingScope Machine -Proxy \\\"\\\" -AutoconfigUrl \\\"\\\"";
        if (userScope)
        {
            command = L"Set-WinhttpProxy -SettingScope User -Proxy \\\"\\\" -AutoconfigUrl \\\"\\\"";
        }
        LxsstuLaunchPowershellAndCaptureOutput(command);
    }

    static void SetHttpProxySettings(const std::wstring& proxyString, const std::wstring& bypasses, const std::wstring& autoconfigUrl, bool userScope)
    {
        std::wstringstream proxySettings{};
        if (userScope)
        {
            proxySettings << L" -SettingScope User";
        }
        else
        {
            proxySettings << L" -SettingScope Machine";
        }
        if (!proxyString.empty())
        {
            proxySettings << L" -Proxy " + proxyString;
        }
        if (!bypasses.empty())
        {
            proxySettings << L" -ProxyBypass \\\"" + bypasses + L"\\\"";
        }
        if (!autoconfigUrl.empty())
        {
            proxySettings << L" -AutoconfigUrl " + autoconfigUrl;
        }
        LogInfo("SetHttpProxySettings %ls", proxySettings.str().c_str());
        auto [out, _] = LxsstuLaunchPowershellAndCaptureOutput(L"Set-WinhttpProxy" + proxySettings.str());
        LogInfo("WinhttpProxy %ls", out.c_str());
    }

    static constexpr auto c_httpProxyLower = L"http_proxy";
    static constexpr auto c_httpProxyUpper = L"HTTP_PROXY";
    static constexpr auto c_httpsProxyLower = L"https_proxy";
    static constexpr auto c_httpsProxyUpper = L"HTTPS_PROXY";
    static constexpr auto c_proxyBypassLower = L"no_proxy";
    static constexpr auto c_proxyBypassUpper = L"NO_PROXY";
    static constexpr auto c_pacProxy = L"WSL_PAC_URL";
    static constexpr auto c_httpProxyHostPort = L"test.com:8888";
    static inline const std::wstring c_httpProxyString = std::wstring(L"http://") + c_httpProxyHostPort;
    static constexpr auto c_httpProxyString2 = L"http://otherServer.com:1234";
    static constexpr auto c_httpProxyLocalhost = L"http://localhost:8888";
    static constexpr auto c_httpProxyLoopback = L"http://loopback:8888";
    static constexpr auto c_httpProxyLocalhostv4 = L"http://127.0.0.1:8888";
    static constexpr auto c_httpProxyLocalhostv6 = L"http://[::1]:8888";
    static constexpr auto c_httpProxyIpV4 = L"http://198.168.1.128:8888";
    static constexpr auto c_httpProxyIpV6 = L"http://[2001::1]:8888";
    static constexpr auto c_httpProxyBypassString = L"test";
    static constexpr auto c_pacServerPrefix = L"http://127.0.0.1:12399/";
    static constexpr auto c_pacUrl = L"http://127.0.0.1:12399/wslproxy.pac";
    static inline const std::wstring c_pacScript =
        std::wstring(LR"(function FindProxyForURL(url, host) { return \"PROXY )") + c_httpProxyHostPort + LR"(\"; })";

    static void VerifyWslEnvVariable(const std::wstring& envVar, const std::wstring& proxyString)
    {
        auto [output, _] = LxsstuLaunchWslAndCaptureOutput(L"echo -n $" + envVar);
        VERIFY_ARE_EQUAL(proxyString, output);
    }

    static void VerifyHttpProxyBypassesMirrored(const std::wstring& bypassString)
    {
        VerifyWslEnvVariable(c_proxyBypassLower, bypassString);
        VerifyWslEnvVariable(c_proxyBypassUpper, bypassString);
    }

    static void VerifyHttpProxyPacUrlMirrored(const std::wstring& pacUrl)
    {
        VerifyWslEnvVariable(c_pacProxy, pacUrl);
    }

    static void VerifyHttpProxyStringMirrored(const std::wstring& proxyString)
    {
        VerifyWslEnvVariable(c_httpProxyLower, proxyString);
        VerifyWslEnvVariable(c_httpProxyUpper, proxyString);
        VerifyWslEnvVariable(c_httpsProxyLower, proxyString);
        VerifyWslEnvVariable(c_httpsProxyUpper, proxyString);
    }

    static void VerifyHttpProxyEnvVariables(const std::wstring& proxyString, const std::wstring& bypassString, const std::wstring& pacUrl)
    {
        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"printenv");
        LogInfo("VerifyHttpProxyEnvVariables:\r\n%ls", FixLineEndings(out).c_str());

        VerifyHttpProxyStringMirrored(proxyString);
        VerifyHttpProxyBypassesMirrored(bypassString);
        VerifyHttpProxyPacUrlMirrored(pacUrl);
    }

    static void VerifyHttpProxySimple(bool userScope = true)
    {
        auto restoreProxySettings = wil::scope_exit([&] { ClearHttpProxySettings(userScope); });

        SetHttpProxySettings(c_httpProxyString, L"", L"", userScope);
        VerifyHttpProxyEnvVariables(c_httpProxyString, L"", L"");
    }

    static void VerifyNoHttpProxyConfigured(bool userScope = true)
    {
        ClearHttpProxySettings(userScope);
        VerifyHttpProxyEnvVariables(L"", L"", L"");
    }

    static void VerifyHttpProxyWithBypassesConfigured(bool userScope = true)
    {
        auto restoreProxySettings = wil::scope_exit([&] { ClearHttpProxySettings(userScope); });

        SetHttpProxySettings(c_httpProxyString, c_httpProxyBypassString, L"", userScope);
        VerifyHttpProxyEnvVariables(c_httpProxyString, c_httpProxyBypassString, L"");
    }

    static void VerifyHttpProxyChange(bool userScope = true)
    {
        auto restoreProxySettings = wil::scope_exit([&] { ClearHttpProxySettings(userScope); });

        SetHttpProxySettings(c_httpProxyString, L"", L"", userScope);
        VerifyHttpProxyEnvVariables(c_httpProxyString, L"", L"");

        SetHttpProxySettings(c_httpProxyString2, L"", L"", userScope);
        VerifyHttpProxyEnvVariables(c_httpProxyString2, L"", L"");
    }

    static void VerifyHttpProxyAndWslEnv(bool userScope = true)
    {
        auto restoreProxySettings = wil::scope_exit([&] {
            ClearHttpProxySettings(userScope);
            THROW_LAST_ERROR_IF(!SetEnvironmentVariable(c_httpProxyLower, nullptr));
            THROW_LAST_ERROR_IF(!SetEnvironmentVariable(L"WSLENV", nullptr));
        });

        THROW_LAST_ERROR_IF(!SetEnvironmentVariable(c_httpProxyLower, c_httpProxyString.c_str()));
        std::wstring wslEnvVal{c_httpProxyLower};
        THROW_LAST_ERROR_IF(!SetEnvironmentVariable(L"WSLENV", wslEnvVal.append(L"/u").c_str()));

        VerifyWslEnvVariable(c_httpProxyLower, c_httpProxyString);
        SetHttpProxySettings(c_httpProxyString2, L"", L"", true);
        // the user set environment variable should have priority over the proxy configured on host
        VerifyWslEnvVariable(c_httpProxyLower, c_httpProxyString);
        // this variable was not configured by user, so we use host configured proxy
        VerifyWslEnvVariable(c_httpProxyUpper, c_httpProxyString2);
    }

    static void VerifyHttpProxyFilterByNetworkConfiguration(bool isNatMode)
    {
        auto restoreProxySettings = wil::scope_exit([&] { ClearHttpProxySettings(true); });

        SetHttpProxySettings(c_httpProxyLocalhost, L"", L"", true);
        if (isNatMode)
        {
            VerifyHttpProxyEnvVariables(L"", L"", L"");
        }
        else
        {
            VerifyHttpProxyEnvVariables(c_httpProxyLocalhost, L"", L"");
        }

        ClearHttpProxySettings(true);

        SetHttpProxySettings(c_httpProxyLoopback, L"", L"", true);
        if (isNatMode)
        {
            VerifyHttpProxyEnvVariables(L"", L"", L"");
        }
        else
        {
            VerifyHttpProxyEnvVariables(c_httpProxyLoopback, L"", L"");
        }

        ClearHttpProxySettings(true);

        SetHttpProxySettings(c_httpProxyLocalhostv4, L"", L"", true);
        if (isNatMode)
        {
            VerifyHttpProxyEnvVariables(L"", L"", L"");
        }
        else
        {
            VerifyHttpProxyEnvVariables(c_httpProxyLocalhostv4, L"", L"");
        }

        ClearHttpProxySettings(true);

        SetHttpProxySettings(c_httpProxyLocalhostv4, c_httpProxyBypassString, L"", true);
        if (isNatMode)
        {
            VerifyHttpProxyEnvVariables(L"", L"", L"");
        }
        else
        {
            VerifyHttpProxyEnvVariables(c_httpProxyLocalhostv4, c_httpProxyBypassString, L"");
        }

        ClearHttpProxySettings(true);
        // validate nonloopback v4 still works
        SetHttpProxySettings(c_httpProxyIpV4, L"", L"", true);
        VerifyHttpProxyEnvVariables(c_httpProxyIpV4, L"", L"");

        ClearHttpProxySettings(true);

        SetHttpProxySettings(c_httpProxyIpV6, c_httpProxyBypassString, L"", true);
        // v6 addresses is only supported in mirrored mode
        if (isNatMode)
        {
            VerifyHttpProxyEnvVariables(L"", L"", L"");
        }
        else
        {
            VerifyHttpProxyEnvVariables(c_httpProxyIpV6, c_httpProxyBypassString, L"");
        }

        ClearHttpProxySettings(true);
        // v6 loopback is unsupported in both network modes
        SetHttpProxySettings(c_httpProxyLocalhostv6, L"", L"", true);
        VerifyHttpProxyEnvVariables(L"", L"", L"");
    }

    static void VerifyHttpProxyFilterByNetworkConfigurationNAT()
    {
        VerifyHttpProxyFilterByNetworkConfiguration(true);
    }

    static void VerifyHttpProxyFilterByNetworkConfigurationMirrored()
    {
        VerifyHttpProxyFilterByNetworkConfiguration(false);
    }

    static void VerifyHttpProxyPac(bool userScope = true)
    {
        UniqueWebServer pacServer(c_pacServerPrefix, c_pacScript.c_str());

        auto restoreProxySettings = wil::scope_exit([&] { ClearHttpProxySettings(userScope); });

        SetHttpProxySettings(L"", L"", c_pacUrl, userScope);

        // The update race condition is more likely to trigger for PAC as there is an additional http round trip.
        wsl::shared::retry::RetryWithTimeout<void>(
            [&]() {
                auto [out, _] = LxsstuLaunchWslAndCaptureOutput(std::wstring(L"echo -n $") + c_httpProxyLower);
                THROW_HR_IF(E_FAIL, out != c_httpProxyString);
            },
            std::chrono::seconds(1),
            std::chrono::minutes(2));

        VerifyHttpProxyPacUrlMirrored(c_pacUrl);
        VerifyHttpProxyStringMirrored(c_httpProxyString);
    }

    WSL2_TEST_METHOD(NatHttpProxyVerifyConfigDisabled)
    {
        WINHTTP_PROXY_TEST_ONLY();
        WslConfigChange config(LxssGenerateTestConfig({.autoProxy = false}));

        auto restoreProxySettings = wil::scope_exit([&] { ClearHttpProxySettings(true); });
        SetHttpProxySettings(c_httpProxyString, L"", L"", true);
        VerifyHttpProxyEnvVariables(L"", L"", L"");
    }

    WSL2_TEST_METHOD(NatHttpProxySimple)
    {
        WINHTTP_PROXY_TEST_ONLY();
        WslConfigChange config(LxssGenerateTestConfig({.autoProxy = true}));

        VerifyHttpProxySimple();
    }

    WSL2_TEST_METHOD(NatHttpProxySimpleMachineScope)
    {
        WINHTTP_PROXY_TEST_ONLY();
        WslConfigChange config(LxssGenerateTestConfig({.autoProxy = true}));

        // verify with machine scope
        VerifyHttpProxySimple(false);
    }

    WSL2_TEST_METHOD(NatNoHttpProxyConfigured)
    {
        WINHTTP_PROXY_TEST_ONLY();
        WslConfigChange config(LxssGenerateTestConfig({.autoProxy = true}));

        VerifyNoHttpProxyConfigured();
    }

    WSL2_TEST_METHOD(NatHttpProxyWithBypassesConfigured)
    {
        WINHTTP_PROXY_TEST_ONLY();
        WslConfigChange config(LxssGenerateTestConfig({.autoProxy = true}));
        VerifyHttpProxyWithBypassesConfigured();
    }

    WSL2_TEST_METHOD(NatHttpProxyChange)
    {
        WINHTTP_PROXY_TEST_ONLY();
        WslConfigChange config(LxssGenerateTestConfig({.autoProxy = true}));
        VerifyHttpProxyChange();
    }

    WSL2_TEST_METHOD(NatHttpProxyAndWslEnv)
    {
        WINHTTP_PROXY_TEST_ONLY();
        WslConfigChange config(LxssGenerateTestConfig({.autoProxy = true}));
        VerifyHttpProxyAndWslEnv();
    }

    WSL2_TEST_METHOD(NatHttpProxyFilterByNetworkConfiguration)
    {
        WINHTTP_PROXY_TEST_ONLY();
        WslConfigChange config(LxssGenerateTestConfig({.autoProxy = true}));
        VerifyHttpProxyFilterByNetworkConfigurationNAT();
    }

    WSL2_TEST_METHOD(NatHttpProxyPac)
    {
        WINHTTP_PROXY_TEST_ONLY();
        WslConfigChange config(LxssGenerateTestConfig({.autoProxy = true}));
        VerifyHttpProxyPac();
    }

    WSL2_TEST_METHOD(RenameInterface)
    {
        // Disconnect "eth0" interface so it can be renamed
        wsl::shared::hns::NetworkInterface link;
        link.Connected = false;
        RunGns(link, ModifyRequestType::Update, GuestEndpointResourceType::Interface);
        const bool eth0Disconnected = !GetInterfaceState(L"eth0").Up;

        TestCase({{L"myeth", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1", false, 1500, true}});
        const bool myethConnected = GetInterfaceState(L"myeth").Up;

        // Disconnect "myeth" interface so it can be restored
        link.Connected = false;
        RunGns(link, ModifyRequestType::Update, GuestEndpointResourceType::Interface);
        const bool myethDisconnected = !GetInterfaceState(L"myeth").Up;

        TestCase({{L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1", false, 1500, true}});
        const bool eth0Connected = GetInterfaceState(L"eth0").Up;

        VERIFY_IS_TRUE(eth0Disconnected);
        VERIFY_IS_TRUE(myethConnected);
        VERIFY_IS_TRUE(myethDisconnected);
        VERIFY_IS_TRUE(eth0Connected);
    }

    WSL2_TEST_METHOD(RenameWifiInterface)
    {
        std::wstring commandLine(L"wsl.exe bash -c \"zcat /proc/config.gz | grep CONFIG_PROXY_WIFI=y\"");
        const auto out = std::get<0>(LxsstuLaunchCommandAndCaptureOutputWithResult(commandLine.data()));
        if (out.empty())
        {
            LogSkipped("Kernel does not support PROXY_WIFI. Skipping test...");
            return;
        }

        // Disconnect "eth0" interface so it can be renamed
        wsl::shared::hns::NetworkInterface link;
        link.Connected = false;
        RunGns(link, ModifyRequestType::Update, GuestEndpointResourceType::Interface);
        const bool eth0Disconnected = !GetInterfaceState(L"eth0").Up;

        TestCase({{L"wlan0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1", false, 1500, true}});
        const bool _wlan0Connected = GetInterfaceState(L"_wlan0").Up;

        const bool _wlan0Deleted = LxsstuLaunchWsl(L"ip link del wlan0") == (DWORD)0;
        TestCase({{L"eth0", {{L"192.168.0.2", 24}}, L"192.168.0.1", {{L"fc00::2", 64}}, L"fc00::1", false, 1500, true}});
        const bool eth0Connected = GetInterfaceState(L"eth0").Up;

        VERIFY_IS_TRUE(eth0Disconnected);
        VERIFY_IS_TRUE(_wlan0Connected);
        VERIFY_IS_TRUE(_wlan0Deleted);
        VERIFY_IS_TRUE(eth0Connected);
    }

    WSL2_TEST_METHOD(EnableLoopbackRouting)
    {
        // Enable accept_local and route_localnet settings for eth0
        wsl::shared::hns::VmNicCreatedNotification creationNotification{AdapterId};
        RunGns(creationNotification, LxGnsMessageVmNicCreatedNotification);

        // Verify the settings were enabled
        const bool acceptLocalEnabled = LxsstuLaunchWsl(L"sysctl net.ipv4.conf.eth0.accept_local | grep -w 1") == (DWORD)0;
        const bool routeLocalnetEnabled = LxsstuLaunchWsl(L"sysctl net.ipv4.conf.eth0.route_localnet | grep -w 1") == (DWORD)0;

        VERIFY_IS_TRUE(acceptLocalEnabled);
        VERIFY_IS_TRUE(routeLocalnetEnabled);
    }

    WSL2_TEST_METHOD(InitializeLoopbackConfiguration)
    {
        // Assume eth0 is the GELNIC
        wsl::shared::hns::CreateDeviceRequest createDeviceRequest{wsl::shared::hns::DeviceType::Loopback, L"loopback", AdapterId};
        RunGns(createDeviceRequest, LxGnsMessageCreateDeviceRequest);

        // Verify the expected ip rules are present
        const bool gelnicRuleTcpExists =
            LxsstuLaunchWsl(L"ip rule show | grep \"from all iif eth0 ipproto tcp lookup local\" | grep ^0:") == (DWORD)0;
        const bool gelnicRuleUdpExists =
            LxsstuLaunchWsl(L"ip rule show | grep \"from all iif eth0 ipproto tcp lookup local\" | grep ^0:") == (DWORD)0;

        const bool table127RuleTcpExists =
            LxsstuLaunchWsl(L"ip rule show | grep \"from all ipproto tcp lookup 127\" | grep ^1:") == (DWORD)0;
        const bool table127RuleUdpExists =
            LxsstuLaunchWsl(L"ip rule show | grep \"from all ipproto udp lookup 127\" | grep ^1:") == (DWORD)0;
        const bool table128RuleTcpExists =
            LxsstuLaunchWsl(L"ip rule show | grep \"from all ipproto tcp lookup 128\" | grep ^1:") == (DWORD)0;
        const bool table128RuleUdpExists =
            LxsstuLaunchWsl(L"ip rule show | grep \"from all ipproto udp lookup 128\" | grep ^1:") == (DWORD)0;

        const bool localTableRuleExists = LxsstuLaunchWsl(L"ip rule show | grep \"from all lookup local\" | grep ^2:") == (DWORD)0;

        // Verify that the static neighbor entry was added for the gateway
        const bool gatewayArpEntryExists =
            LxsstuLaunchWsl(L"ip neigh show dev eth0 | grep \"169\\.254\\.73\\.249 lladdr 00:11:22:33:44:55 PERMANENT\"") == (DWORD)0;

        // Verify route was added for destination 127.0.0.1, with preferred source 127.0.0.1
        const bool routeToLoopbackRangeExists =
            LxsstuLaunchWsl(
                L"ip route show table 127 | grep \"127\\.0\\.0\\.1 via 169\\.254\\.73\\.249 dev eth0\" | grep "
                L"\"src 127\\.0\\.0\\.1\" | grep onlink") == (DWORD)0;

        const bool shutdownSuccessful = WslShutdown();

        VERIFY_IS_TRUE(gelnicRuleTcpExists);
        VERIFY_IS_TRUE(gelnicRuleUdpExists);
        VERIFY_IS_TRUE(table127RuleTcpExists);
        VERIFY_IS_TRUE(table127RuleUdpExists);
        VERIFY_IS_TRUE(table128RuleTcpExists);
        VERIFY_IS_TRUE(table128RuleUdpExists);
        VERIFY_IS_TRUE(localTableRuleExists);

        VERIFY_IS_TRUE(gatewayArpEntryExists);
        VERIFY_IS_TRUE(routeToLoopbackRangeExists);

        VERIFY_IS_TRUE(shutdownSuccessful);
    }

    WSL2_TEST_METHOD(AddRemoveLoopbackRoutesv4)
    {
        const std::wstring interfaceName = L"eth0";
        const std::vector<std::wstring> ipAddresses = {L"127.0.0.1", L"127.0.0.2"};

        // Add routes on interface eth0 and verify that the routes were added in the custom local routing table (id 128)
        for (const auto address : ipAddresses)
        {
            wsl::shared::hns::LoopbackRoutesRequest addRequest{interfaceName, wsl::shared::hns::OperationType::Create, AF_INET, address};
            RunGns(addRequest, LxGnsMessageLoopbackRoutesRequest);
        }

        const bool firstRouteExists =
            LxsstuLaunchWsl(
                L"ip route show table 128 | grep \"127\\.0\\.0\\.1 via 169\\.254\\.73\\.249 dev eth0\" | grep \"src "
                L"127\\.0\\.0\\.1\" | grep onlink") == (DWORD)0;
        const bool secondRouteExists =
            LxsstuLaunchWsl(
                L"ip route show table 128 | grep \"127\\.0\\.0\\.2 via 169\\.254\\.73\\.249 dev eth0\" | grep \"src "
                L"127\\.0\\.0\\.2\" | grep onlink") == (DWORD)0;

        // Verify that the static neighbor entry was added for the gateway
        const bool gatewayArpEntryExists =
            LxsstuLaunchWsl(L"ip neigh show dev eth0 | grep \"169\\.254\\.73\\.249 lladdr 00:11:22:33:44:55 PERMANENT\"") == (DWORD)0;

        // Verify that the routes are deleted
        for (const auto address : ipAddresses)
        {
            wsl::shared::hns::LoopbackRoutesRequest removeRequest{interfaceName, wsl::shared::hns::OperationType::Remove, AF_INET, address};
            RunGns(removeRequest, LxGnsMessageLoopbackRoutesRequest);
        }

        const bool firstRouteDeleted = LxsstuLaunchWsl(L"ip route show table 128 | grep 127\\.0\\.0\\.1") == (DWORD)1;
        const bool secondRouteDeleted = LxsstuLaunchWsl(L"ip route show table 128 | grep 127\\.0\\.0\\.2") == (DWORD)1;

        const bool shutdownSuccessful = WslShutdown();

        VERIFY_IS_TRUE(firstRouteExists);
        VERIFY_IS_TRUE(secondRouteExists);

        VERIFY_IS_TRUE(gatewayArpEntryExists);

        VERIFY_IS_TRUE(firstRouteDeleted);
        VERIFY_IS_TRUE(secondRouteDeleted);

        VERIFY_IS_TRUE(shutdownSuccessful);
    }

    /*
        The test uses the "ip route get" command, which is equivalent to asking the OS what route it will take for a packet. It
        functions as a small integration test.
    */
    WSL2_TEST_METHOD(LoopbackGetRoute)
    {
        // Verify that before configurations are applied, the route chosen for 127.0.0.1 tcp/udp uses the local routing table
        const bool loopbackTcpUsesLocalTable =
            LxsstuLaunchWsl(L"ip route get from 127.0.0.1 127.0.0.1 ipproto tcp | grep local") == (DWORD)0;
        const bool loopbackUdpUsesLocalTable =
            LxsstuLaunchWsl(L"ip route get from 127.0.0.1 127.0.0.1 ipproto udp | grep local") == (DWORD)0;

        // Assume eth0 is the GELNIC
        wsl::shared::hns::CreateDeviceRequest createDeviceRequest{wsl::shared::hns::DeviceType::Loopback, L"loopback", AdapterId};
        RunGns(createDeviceRequest, LxGnsMessageCreateDeviceRequest);

        // Verify that after configurations are applied, the route chosen for 127.0.0.1 tcp/udp is the desired one
        const bool loopbackTcpUsesCustomTable =
            LxsstuLaunchWsl(L"ip route get from 127.0.0.1 127.0.0.1 ipproto tcp | grep \"via 169\\.254\\.73\\.249 dev eth0\"") == (DWORD)0;
        const bool loopbackUdpUsesCustomTable =
            LxsstuLaunchWsl(L"ip route get from 127.0.0.1 127.0.0.1 ipproto udp | grep \"via 169\\.254\\.73\\.249 dev eth0\"") == (DWORD)0;

        const bool shutdownSuccessful = WslShutdown();

        VERIFY_IS_TRUE(loopbackTcpUsesLocalTable);
        VERIFY_IS_TRUE(loopbackUdpUsesLocalTable);

        VERIFY_IS_TRUE(loopbackTcpUsesCustomTable);
        VERIFY_IS_TRUE(loopbackUdpUsesCustomTable);

        VERIFY_IS_TRUE(shutdownSuccessful);
    }

    // Validate that adapter has an ip address, default route and DNS configuration in NAT mode
    WSL2_TEST_METHOD(NatConfiguration)
    {
        WslConfigChange config(LxssGenerateTestConfig());

        const auto state = GetInterfaceState(L"eth0");
        VERIFY_IS_FALSE(state.V4Addresses.empty());
        VERIFY_IS_TRUE(state.Gateway.has_value());

        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"cat /etc/resolv.conf", 0);
        const std::wregex pattern(L"(.|\n)*nameserver [0-9\\. ]+(.|\n)*", std::regex::extended);

        VERIFY_IS_TRUE(std::regex_match(out, pattern));
    }

    static void WriteNatConfiguration(const std::wstring& network, const std::wstring& gateway, const std::wstring& ipAddress)
    {
        using namespace wsl::windows::common;
        const auto user = wil::get_token_information<TOKEN_USER>();
        const std::wstring sid{wslutil::SidToString(user->User.Sid).get()};
        const auto machineKey = registry::OpenLxssMachineKey(KEY_READ | KEY_WRITE);
        const auto settingsKey = registry::CreateKey(
            machineKey.get(), std::format(L"{}\\{}", wsl::core::networking::c_natNetworkSettingsKey, sid).c_str(), KEY_READ | KEY_WRITE);
        const auto userKey = registry::OpenLxssUserKey();

        if (gateway == L"delete")
        {
            registry::DeleteValue(settingsKey.get(), L"NatGatewayIpAddress");
        }
        else if (!gateway.empty())
        {
            registry::WriteString(settingsKey.get(), nullptr, L"NatGatewayIpAddress", gateway.c_str());
        }

        if (network == L"delete")
        {
            registry::DeleteValue(settingsKey.get(), L"NatNetwork");
        }
        else if (!network.empty())
        {
            registry::WriteString(settingsKey.get(), nullptr, L"NatNetwork", network.c_str());
        }

        const auto ownerString = wsl::shared::string::GuidToString<wchar_t>(GetCurrentUserNatNetworkId());
        registry::WriteString(settingsKey.get(), nullptr, L"NatNetworkOwnerId", ownerString.c_str());

        if (ipAddress == L"delete")
        {
            registry::DeleteValue(userKey.get(), L"NatIpAddress");
        }
        else if (!ipAddress.empty())
        {
            registry::WriteString(userKey.get(), nullptr, L"NatIpAddress", ipAddress.c_str());
        }
    }

    struct NatNetworkingConfiguration
    {
        std::wstring networkRange;
        std::wstring gatewayIpAddress;
        std::wstring ipAddress;
    };

    static NatNetworkingConfiguration GetNatConfiguration()
    {
        using namespace wsl::windows::common;
        const auto user = wil::get_token_information<TOKEN_USER>();
        const std::wstring sid{wslutil::SidToString(user->User.Sid).get()};
        const auto machineKey = registry::OpenLxssMachineKey(KEY_READ);
        auto [settingsKey, openResult] = registry::OpenKeyNoThrow(
            machineKey.get(), std::format(L"{}\\{}", wsl::core::networking::c_natNetworkSettingsKey, sid).c_str(), KEY_QUERY_VALUE);
        if (openResult == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || openResult == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND))
        {
            settingsKey.reset();
        }
        else
        {
            THROW_IF_FAILED(openResult);
        }

        const auto userKey = registry::OpenLxssUserKey();

        return {
            settingsKey ? registry::ReadString(settingsKey.get(), nullptr, L"NatNetwork", L"") : L"",
            settingsKey ? registry::ReadString(settingsKey.get(), nullptr, L"NatGatewayIpAddress", L"") : L"",
            registry::ReadString(userKey.get(), nullptr, L"NatIpAddress", L"")};
    }

    static void ResetWslNetwork()
    {
        wil::unique_cotaskmem_string error;
        const auto hr = HcnDeleteNetwork(GetCurrentUserNatNetworkId(), &error);
        VERIFY_SUCCEEDED(hr, error.get());
    }

    TEST_METHOD(UserNatNetworkNames)
    {
        const GUID networkId{0x12345678, 0x9abc, 0xdef0, {0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0}};
        auto otherNetworkId = networkId;
        otherNetworkId.Data4[7] = 0xf1;

        VERIFY_ARE_EQUAL(std::wstring{L"WSL-12345678-9abc-def0-1234-56789abcdef0"}, wsl::core::networking::GetUserNatNetworkName(false, networkId));
        VERIFY_ARE_EQUAL(
            std::wstring{L"WSL-Firewall-12345678-9abc-def0-1234-56789abcdef0"}, wsl::core::networking::GetUserNatNetworkName(true, networkId));
        VERIFY_IS_TRUE(wsl::core::networking::GetUserNatNetworkName(false, networkId) != wsl::core::networking::GetUserNatNetworkName(false, otherNetworkId));
    }

    TEST_METHOD(AcceptableNatNetworkRanges)
    {
        for (const auto* range : {L"172.16.0.0/16", L"172.18.0.0/16", L"10.0.0.0/8"})
        {
            VERIFY_IS_FALSE(wsl::core::networking::CheckDockerDefaultSubnetOverlap(range));
        }

        for (const auto* range : {L"172.17.0.0/16", L"172.17.16.0/20", L"172.16.0.0/12", L"0.0.0.0/0"})
        {
            VERIFY_IS_TRUE(wsl::core::networking::CheckDockerDefaultSubnetOverlap(range));
        }

        VERIFY_THROWS(wsl::core::networking::CheckDockerDefaultSubnetOverlap(L"InvalidRange"), wil::ResultException);

        VERIFY_IS_TRUE(wsl::core::networking::Ipv4NetworkPrefixesOverlap(L"172.20.0.0/16", L"172.20.16.0/20"));
        VERIFY_IS_TRUE(wsl::core::networking::Ipv4NetworkPrefixesOverlap(L"10.0.0.0/8", L"10.0.0.0/8"));
        VERIFY_IS_TRUE(wsl::core::networking::Ipv4NetworkPrefixesOverlap(L"192.168.16.0/20", L"192.168.0.0/16"));
        VERIFY_IS_FALSE(wsl::core::networking::Ipv4NetworkPrefixesOverlap(L"172.20.0.0/20", L"172.20.16.0/20"));
        VERIFY_IS_FALSE(wsl::core::networking::Ipv4NetworkPrefixesOverlap(L"10.0.0.0/8", L"172.16.0.0/12"));
        VERIFY_THROWS(wsl::core::networking::Ipv4NetworkPrefixesOverlap(L"InvalidRange", L"172.16.0.0/12"), wil::ResultException);

        VERIFY_IS_TRUE(wsl::core::networking::ValidateIpv4NatConfiguration(L"192.168.16.0/20", L"192.168.16.1"));
        VERIFY_IS_FALSE(wsl::core::networking::ValidateIpv4NatConfiguration(L"192.168.16.42/20", L"192.168.16.1"));
        VERIFY_IS_TRUE(wsl::core::networking::ValidateIpv4NatConfiguration(L"10.0.0.0/30", L"10.0.0.1"));

        VERIFY_IS_FALSE(wsl::core::networking::ValidateIpv4NatConfiguration(std::nullopt, L"192.168.16.1"));
        VERIFY_IS_FALSE(wsl::core::networking::ValidateIpv4NatConfiguration(L"192.168.16.0/20", std::nullopt));
        VERIFY_IS_FALSE(wsl::core::networking::ValidateIpv4NatConfiguration(L"", L"192.168.16.1"));
        VERIFY_IS_FALSE(wsl::core::networking::ValidateIpv4NatConfiguration(L"192.168.16.0/20", L""));

        VERIFY_IS_TRUE(wsl::core::networking::IsIpv6NetworkRange(L"fd00::/64"));
        VERIFY_IS_FALSE(wsl::core::networking::IsIpv6NetworkRange(L"192.168.16.0/20"));

        for (const auto* range : {L"fd00::/64", L"192.168.16.0/20x", L"192.168.16.0/x/20", L"192.168.16.0/276"})
        {
            VERIFY_IS_FALSE(wsl::core::networking::ValidateIpv4NatConfiguration(range, L"192.168.16.1"));
        }

        for (const auto* gateway : {L"InvalidGateway", L"192.168.16.0", L"192.168.31.255", L"192.168.32.1"})
        {
            VERIFY_IS_FALSE(wsl::core::networking::ValidateIpv4NatConfiguration(L"192.168.16.0/20", gateway));
        }

        VERIFY_IS_TRUE(wsl::core::networking::ValidateIpv4NatIpAddress(L"192.168.16.0/20", L"192.168.16.1", L"192.168.31.254"));
        for (const auto* address :
             {L"",
              L"InvalidAddress",
              L"fd00::1",
              L"192.168.15.255",
              L"192.168.32.1",
              L"192.168.16.0",
              L"192.168.31.255",
              L"192.168.16.1"})
        {
            VERIFY_IS_FALSE(wsl::core::networking::ValidateIpv4NatIpAddress(L"192.168.16.0/20", L"192.168.16.1", address));
        }
    }

    WSL2_TEST_METHOD(DefaultNatNetworkOwnerEmptyMarker)
    {
        WslConfigChange config(LxssGenerateTestConfig());
        auto restoreService = wil::scope_exit([] { RestartWslService(); });
        RegistryKeyChange<std::wstring> owner(
            HKEY_LOCAL_MACHINE, LXSS_REGISTRY_PATH, wsl::core::networking::c_defaultNatNetworkOwnerSid, L"temporary");
        const auto key = owner.OpenKey();
        const auto user = wil::get_token_information<TOKEN_USER>();
        const std::wstring sid{wsl::windows::common::wslutil::SidToString(user->User.Sid).get()};
        const auto defaultNetworkId =
            wsl::core::networking::GetNatNetworkId(AreExperimentalNetworkingFeaturesSupported() && IsHyperVFirewallSupported());

        for (const bool zeroBytes : {true, false})
        {
            if (zeroBytes)
            {
                THROW_IF_WIN32_ERROR(RegSetValueExW(key.get(), wsl::core::networking::c_defaultNatNetworkOwnerSid, 0, REG_SZ, nullptr, 0));
            }
            else
            {
                owner.Set(std::wstring{});
            }

            RestartWslService();
            const auto state = GetInterfaceState(L"eth0");
            VERIFY_IS_FALSE(state.V4Addresses.empty());
            const auto network = wsl::core::networking::OpenNetwork(defaultNetworkId);
            VERIFY_IS_NOT_NULL(network.get());
            VERIFY_ARE_EQUAL(
                wsl::windows::common::registry::ReadString(key.get(), nullptr, wsl::core::networking::c_defaultNatNetworkOwnerSid), sid);
        }
    }

    WSL2_TEST_METHOD(NatInvalidRange)
    {
        WslConfigChange config(LxssGenerateTestConfig());
        WriteNatConfiguration(L"InvalidRange", {}, {L"delete"});
        ResetWslNetwork();
        RestartWslService();

        const auto state = GetInterfaceState(
            L"eth0",
            L"wsl: Saved WSL NAT network settings (range: 'InvalidRange', gateway: '*') are invalid. WSL will try to select a "
            L"new network range.*");

        VERIFY_IS_FALSE(state.V4Addresses.empty());
        VERIFY_IS_TRUE(state.Gateway.has_value());

        const auto networkConfiguration = GetNatConfiguration();
        VERIFY_IS_TRUE(networkConfiguration.networkRange != L"InvalidRange");
        VERIFY_IS_FALSE(networkConfiguration.networkRange.empty());
        VERIFY_ARE_EQUAL(state.V4Addresses[0].Address, networkConfiguration.ipAddress);
        VERIFY_ARE_EQUAL(state.Gateway.value_or(L""), networkConfiguration.gatewayIpAddress);
    }

    WSL2_TEST_METHOD(NatInvalidGateway)
    {
        WslConfigChange config(LxssGenerateTestConfig());
        WriteNatConfiguration({}, L"InvalidGateway", {});
        ResetWslNetwork();
        RestartWslService();

        const auto state = GetInterfaceState(
            L"eth0",
            L"wsl: Saved WSL NAT network settings (range: '*', gateway: 'InvalidGateway') are invalid. WSL will try to select a "
            L"new network range.*");

        VERIFY_IS_FALSE(state.V4Addresses.empty());
        VERIFY_IS_TRUE(state.Gateway.has_value());

        const auto networkConfiguration = GetNatConfiguration();
        VERIFY_IS_FALSE(networkConfiguration.networkRange.empty());
        VERIFY_ARE_EQUAL(state.V4Addresses[0].Address, networkConfiguration.ipAddress);
        VERIFY_ARE_EQUAL(state.Gateway.value_or(L""), networkConfiguration.gatewayIpAddress);
    }

    WSL2_TEST_METHOD(NatInvalidAddress)
    {
        WslConfigChange config(LxssGenerateTestConfig());

        const auto previousConfiguration = GetNatConfiguration();
        WriteNatConfiguration({}, {}, L"InvalidAddress");
        ResetWslNetwork();
        RestartWslService();

        const auto state = GetInterfaceState(
            L"eth0",
            L"wsl: Saved WSL NAT IP address 'InvalidAddress' is invalid for the saved network range '*'. WSL will try to assign "
            L"a new address.*");
        VERIFY_IS_FALSE(state.V4Addresses.empty());
        VERIFY_IS_TRUE(state.Gateway.has_value());

        const auto networkConfiguration = GetNatConfiguration();
        // The network range should be the same
        VERIFY_ARE_EQUAL(networkConfiguration.networkRange, previousConfiguration.networkRange);

        VERIFY_IS_FALSE(networkConfiguration.networkRange.empty());
        VERIFY_ARE_EQUAL(state.V4Addresses[0].Address, networkConfiguration.ipAddress);
        VERIFY_ARE_EQUAL(state.Gateway.value_or(L""), networkConfiguration.gatewayIpAddress);
    }

    WSL2_TEST_METHOD(NatUserNetworkConstraintsIgnored)
    {
        WslConfigChange config(LxssGenerateTestConfig());

        constexpr auto ignoredNetwork = L"198.51.100.0/24";
        constexpr auto ignoredGateway = L"198.51.100.1";
        const auto userKey = wsl::windows::common::registry::OpenLxssUserKey();
        const auto ownerString = wsl::shared::string::GuidToString<wchar_t>(GetCurrentUserNatNetworkId());
        RegistryKeyChange<std::wstring> userNetwork(HKEY_CURRENT_USER, LXSS_REGISTRY_PATH, L"NatNetwork", ignoredNetwork);
        RegistryKeyChange<std::wstring> userGateway(HKEY_CURRENT_USER, LXSS_REGISTRY_PATH, L"NatGatewayIpAddress", ignoredGateway);
        RegistryKeyChange<std::wstring> userOwner(HKEY_CURRENT_USER, LXSS_REGISTRY_PATH, L"NatNetworkOwnerId", ownerString);

        ResetWslNetwork();
        RestartWslService();

        // GetInterfaceState also rejects a constrained-create failure followed by an unconstrained retry.
        const auto state = GetInterfaceState(L"eth0");
        const auto networkConfiguration = GetNatConfiguration();
        VERIFY_IS_TRUE(networkConfiguration.networkRange != ignoredNetwork);
        VERIFY_IS_TRUE(networkConfiguration.gatewayIpAddress != ignoredGateway);
        VERIFY_ARE_EQUAL(state.Gateway.value_or(L""), networkConfiguration.gatewayIpAddress);
        VERIFY_ARE_EQUAL(
            std::wstring{ignoredNetwork}, wsl::windows::common::registry::ReadString(userKey.get(), nullptr, L"NatNetwork", L""));
    }

    struct unique_kill_process
    {
        unique_kill_process()
        {
        }
        unique_kill_process(wil::unique_handle&& process) : m_process(std::move(process))
        {
        }

        unique_kill_process(unique_kill_process&&) = default;
        unique_kill_process& operator=(unique_kill_process&&) = default;

        unique_kill_process& operator=(const unique_kill_process&) = delete;
        unique_kill_process(const unique_kill_process&) = delete;

        ~unique_kill_process()
        {
            reset();
        }

        void reset()
        {
            if (m_process)
            {
                TerminateProcess(m_process.get(), 0);
                m_process.reset();
            }
        }

        wil::unique_handle m_process;
    };

    static void VerifyLoopbackHostToGuest(const std::wstring& address, int protocol, std::chrono::duration<int> timeout = std::chrono::minutes(5))
    {
        LogInfo("VerifyLoopbackHostToGuest(address=%ls, protocol=%d)", address.c_str(), protocol);

        SOCKADDR_INET addr = wsl::windows::common::string::StringToSockAddrInet(address);
        SS_PORT(&addr) = htons(1234);

        {
            // Create listener in guest
            std::optional<GuestListener> listener;

            // Note: If a previous test case had the same port bound it can take a bit of time for the port to be released on the host.
            auto createListener = [&]() { listener.emplace(addr, protocol); };
            try
            {
                wsl::shared::retry::RetryWithTimeout<void>(
                    createListener, std::chrono::seconds(1), timeout, []() { return wil::ResultFromCaughtException() == E_FAIL; });
            }
            catch (...)
            {
                LogError("Failed to bind %ls in the guest, 0x%x", address.c_str(), wil::ResultFromCaughtException());
                VERIFY_FAIL();
            }

            // If the guest is listening on any address, connect via loopback.
            const auto ipAddress = (addr.si_family == AF_INET) ? reinterpret_cast<const void*>(&addr.Ipv4.sin_addr)
                                                               : reinterpret_cast<const void*>(&addr.Ipv6.sin6_addr);
            if (INET_IS_ADDR_UNSPECIFIED(addr.si_family, ipAddress))
            {
                INETADDR_SETLOOPBACK(reinterpret_cast<PSOCKADDR>(&addr));
                SS_PORT(&addr) = htons(1234);
            }

            // Connect from a client on the host
            const wil::unique_socket clientSocket(socket(addr.si_family, (protocol == IPPROTO_UDP) ? SOCK_DGRAM : SOCK_STREAM, protocol));
            VERIFY_ARE_NOT_EQUAL(clientSocket.get(), INVALID_SOCKET);
            // The WSL2 loopback relay may have a one second delay after creation.

            auto pred = [&]() {
                if (protocol == IPPROTO_UDP)
                {
                    const char buffer = 'A';
                    THROW_HR_IF(
                        E_FAIL,
                        sendto(clientSocket.get(), &buffer, sizeof(buffer), 0, reinterpret_cast<SOCKADDR*>(&addr), sizeof(addr)) !=
                            sizeof(buffer));
                }
                else
                {
                    THROW_HR_IF(E_FAIL, connect(clientSocket.get(), reinterpret_cast<SOCKADDR*>(&addr), sizeof(addr)) == SOCKET_ERROR);
                }
            };

            try
            {
                wsl::shared::retry::RetryWithTimeout<void>(pred, std::chrono::seconds(1), timeout);
            }
            catch (...)
            {
                LogError("Timed out trying to connect to %ls", address.c_str());
                VERIFY_FAIL();
            }

            // Verify the connection was accepted on the listener
            listener->AcceptConnection();
        }

        // Wait until the guest has released its port
        VerifyNotBound(addr, addr.si_family, protocol);
    }

    TEST_METHOD(HostToGuestLoopback)
    {
        BEGIN_TEST_METHOD_PROPERTIES()
            TEST_METHOD_PROPERTY(L"Data:NetConfig", L"{1, 2, 3, 4}")
        END_TEST_METHOD_PROPERTIES()

        // All networking modes for both WSL1/2 are expected to support TCP/IPv4 host to guest loopback by default.
        int networkingModeVal = 0;
        WEX::TestExecution::TestData::TryGetValue(L"NetConfig", networkingModeVal);
        auto networkingMode = static_cast<wsl::core::NetworkingMode>(networkingModeVal);
        switch (networkingMode)
        {
        case wsl::core::NetworkingMode::Bridged:
            WINDOWS_11_TEST_ONLY();
            __fallthrough;
        case wsl::core::NetworkingMode::Mirrored:
        case wsl::core::NetworkingMode::Consomme:
            if (!LxsstuVmMode())
            {
                LogSkipped("This test is only applicable to WSL2");
                return;
            }
            break;
        }

        if (networkingMode == wsl::core::NetworkingMode::Bridged && !DefaultSwitchExists())
        {
            LogSkipped("Bridged networking requires the Default Switch. Skipping test...");
            return;
        }

        if (networkingMode == wsl::core::NetworkingMode::Mirrored)
        {
            MIRRORED_NETWORKING_TEST_ONLY();
        }

        LogInfo("HostToGuestLoopback (networkingMode=%hs)", ToString(networkingMode));
        WslConfigChange config(LxssGenerateTestConfig({.networkingMode = networkingMode, .vmSwitch = L"Default Switch"}));
        VerifyLoopbackHostToGuest(L"127.0.0.1", IPPROTO_TCP);
        VerifyLoopbackHostToGuest(L"0.0.0.0", IPPROTO_TCP);
    }

    static void VerifyLoopbackGuestToHost(const std::wstring& address, int protocol)
    {
        LogInfo("VerifyLoopbackGuestToHost(address=%ls, protocol=%d)", address.c_str(), protocol);

        SOCKADDR_INET addr = wsl::windows::common::string::StringToSockAddrInet(address);
        SS_PORT(&addr) = htons(1234);

        // Create a listener on the host
        const wil::unique_socket listenSocket(socket(addr.si_family, (protocol == IPPROTO_UDP) ? SOCK_DGRAM : SOCK_STREAM, protocol));
        VERIFY_ARE_NOT_EQUAL(listenSocket.get(), INVALID_SOCKET);
        VERIFY_ARE_NOT_EQUAL(bind(listenSocket.get(), reinterpret_cast<SOCKADDR*>(&addr), sizeof(addr)), SOCKET_ERROR);
        if (protocol == IPPROTO_TCP)
        {
            VERIFY_ARE_NOT_EQUAL(listen(listenSocket.get(), SOMAXCONN), SOCKET_ERROR);
        }

        // Connect from a client in the guest
        GuestClient client(addr, protocol);

        // Accept the connection on the listener
        SOCKADDR_INET remoteAddr{};
        int remoteAddrLen = sizeof(remoteAddr);
        if (protocol == IPPROTO_UDP)
        {
            char buffer[2048];
            int Timeout = 3000;
            VERIFY_ARE_NOT_EQUAL(setsockopt(listenSocket.get(), SOL_SOCKET, SO_RCVTIMEO, (char*)&Timeout, sizeof(Timeout)), SOCKET_ERROR);
            VERIFY_ARE_NOT_EQUAL(
                recvfrom(listenSocket.get(), buffer, sizeof(buffer), 0, reinterpret_cast<SOCKADDR*>(&remoteAddr), &remoteAddrLen), SOCKET_ERROR);
        }
        else
        {
            // TODO: this accept call needs to timeout to avoid indefinite wait
            const wil::unique_socket acceptSocket(accept(listenSocket.get(), reinterpret_cast<SOCKADDR*>(&remoteAddr), &remoteAddrLen));
            VERIFY_ARE_NOT_EQUAL(acceptSocket.get(), INVALID_SOCKET);
        }
    }

    static void VerifyLoopbackGuestToGuest(const std::wstring& address, int protocol)
    {
        LogInfo("VerifyLoopbackGuestToGuest(address=%ls, protocol=%d)", address.c_str(), protocol);

        SOCKADDR_INET addr = wsl::windows::common::string::StringToSockAddrInet(address);
        SS_PORT(&addr) = htons(1234);

        {
            std::optional<GuestListener> listener;

            auto createListener = [&]() { listener.emplace(addr, protocol); };
            try
            {
                wsl::shared::retry::RetryWithTimeout<void>(createListener, std::chrono::seconds(1), std::chrono::minutes(1), []() {
                    return wil::ResultFromCaughtException() == E_FAIL;
                });
            }
            catch (...)
            {
                LogError("Failed to bind %ls", address.c_str());
                VERIFY_FAIL();
            }

            // Create listener in guest

            // Connect from a client in the guest
            GuestClient client(addr, protocol);

            // Verify the connection was accepted on the listener
            listener->AcceptConnection();
        }

        // Wait until the guest has released its port
        VerifyNotBound(addr, addr.si_family, protocol);
    }

    static void VerifyLoopbackConnectivity(const std::wstring& address)
    {
        // Verify guest to host
        VerifyLoopbackGuestToHost(address, IPPROTO_UDP);
        VerifyLoopbackGuestToHost(address, IPPROTO_TCP);

        // Verify host to guest
        VerifyLoopbackHostToGuest(address, IPPROTO_UDP);
        VerifyLoopbackHostToGuest(address, IPPROTO_TCP);

        // Verify guest to guest
        VerifyLoopbackGuestToGuest(address, IPPROTO_UDP);
        VerifyLoopbackGuestToGuest(address, IPPROTO_TCP);
    }

    static wil::unique_socket BindHostPort(
        uint16_t Port,
        int Type,
        int Protocol,
        bool ExpectSuccess,
        bool Ipv6 = false,
        bool Localhost = false,
        std::chrono::seconds BindTimeout = std::chrono::seconds::zero())
    {
        int AddressFamily{};
        const SOCKADDR* Address{};
        int AddressSize{};
        SOCKADDR_IN Address4{};
        SOCKADDR_IN6 Address6{};
        if (Ipv6)
        {
            AddressFamily = AF_INET6;
            Address6.sin6_family = AF_INET6;
            Address6.sin6_port = htons(Port);
            if (Localhost)
            {
                Address6.sin6_addr = IN6ADDR_LOOPBACK_INIT;
            }
            Address = reinterpret_cast<SOCKADDR*>(&Address6);
            AddressSize = sizeof(Address6);
        }
        else
        {
            AddressFamily = AF_INET;
            Address4.sin_family = AF_INET;
            Address4.sin_port = htons(Port);
            if (Localhost)
            {
                Address4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            }
            Address = reinterpret_cast<SOCKADDR*>(&Address4);
            AddressSize = sizeof(Address4);
        }

        wil::unique_socket listenSocket(socket(AddressFamily, Type, Protocol));
        VERIFY_IS_TRUE(!!listenSocket);

        bool bound = false;
        int error = 0;
        VERIFY_NO_THROW(wsl::shared::retry::RetryWithTimeout<void>(
            [&]() {
                bound = bind(listenSocket.get(), Address, AddressSize) != SOCKET_ERROR;
                error = bound ? 0 : WSAGetLastError();
                THROW_HR_IF_MSG(
                    HRESULT_FROM_WIN32(error),
                    ExpectSuccess && !bound,
                    "Host bind failed: port=%u protocol=%d family=%d WSAGetLastError=%d",
                    Port,
                    Protocol,
                    AddressFamily,
                    error);
            },
            std::chrono::milliseconds(100),
            BindTimeout,
            [&]() {
                return ExpectSuccess && BindTimeout > std::chrono::seconds::zero() && (error == WSAEADDRINUSE || error == WSAEACCES);
            }));

        VERIFY_ARE_EQUAL(bound, ExpectSuccess);

        return listenSocket;
    }

    static std::tuple<unique_kill_process, bool, wil::unique_handle> BindGuestPortHelper(std::wstring_view BindSpec)
    {
        auto [stdErrRead, stdErrWrite] = CreateSubprocessPipe(false, true);
        auto [stdOutRead, stdOutWrite] = CreateSubprocessPipe(false, true);
        const std::wstring wslCmd = L"socat -dd " + std::wstring(BindSpec) + L" STDOUT";
        auto cmd = LxssGenerateWslCommandLine(wslCmd.data());

        auto process = LxsstuStartProcess(cmd.data(), nullptr, stdOutWrite.get(), stdErrWrite.get());
        stdErrWrite.reset();
        stdOutWrite.reset();

        const std::map<std::string_view, bool> patterns = {
            {"listening on", true},
            {"Address already in use", false},
        };

        bool success = false;
        bool finished = false;
        DWORD writeOffset = 0;
        constexpr DWORD readOffset = 0;
        std::string output(512, '\0');
        while (!finished)
        {
            DWORD bytesRead = 0;
            if (!ReadFile(stdErrRead.get(), output.data() + writeOffset, static_cast<DWORD>(output.size() - writeOffset), &bytesRead, nullptr))
            {
                break;
            }

            writeOffset += bytesRead;
            LogInfo("output %hs", output.c_str());
            std::string_view outputView = output;
            for (const auto& pattern : patterns)
            {
                DWORD patternOffset = readOffset;
                auto matchString = pattern.first;
                while (!finished && (patternOffset + matchString.length() < writeOffset))
                {
                    if (outputView.substr(patternOffset).starts_with(matchString))
                    {
                        finished = true;
                        success = pattern.second;
                    }
                    patternOffset++;
                }
            }
        }

        VERIFY_IS_TRUE(finished);

        return std::tuple(std::move(process), success, std::move(stdOutRead));
    }

    static std::tuple<unique_kill_process, wil::unique_handle> BindGuestPort(std::wstring_view BindSpec, bool ExpectSuccess)
    {
        auto [process, success, read] = BindGuestPortHelper(BindSpec);

        VERIFY_ARE_EQUAL(ExpectSuccess, success);

        return std::tuple(std::move(process), std::move(read));
    }

    // Bind port 0 in the guest and return the process handle and the kernel-assigned port.
    // Uses socat's -dd output to extract the actual port from the "listening on" line.
    static std::tuple<unique_kill_process, uint16_t> BindGuestPortZero(bool Ipv6 = false)
    {
        auto [stdErrRead, stdErrWrite] = CreateSubprocessPipe(false, true);
        const std::wstring protocol = Ipv6 ? L"TCP6-LISTEN:0" : L"TCP4-LISTEN:0";
        const std::wstring wslCmd = L"socat -dd " + protocol + L" STDOUT";
        auto cmd = LxssGenerateWslCommandLine(wslCmd.data());

        auto process = LxsstuStartProcess(cmd.data(), nullptr, nullptr, stdErrWrite.get());
        stdErrWrite.reset();

        // Parse the assigned port from socat's debug output.
        // socat -dd prints a line like: "... listening on AF=2 0.0.0.0:PORT"
        std::string output(512, '\0');
        DWORD writeOffset = 0;
        uint16_t assignedPort = 0;
        bool found = false;

        while (!found)
        {
            // Grow the buffer if full to avoid zero-byte reads and infinite loops.
            if (writeOffset == output.size())
            {
                output.resize(output.size() * 2);
            }

            DWORD bytesRead = 0;
            if (!ReadFile(stdErrRead.get(), output.data() + writeOffset, static_cast<DWORD>(output.size() - writeOffset), &bytesRead, nullptr))
            {
                break;
            }

            if (bytesRead == 0)
            {
                break;
            }

            writeOffset += bytesRead;
            LogInfo("output %hs", output.c_str());
            std::string_view outputView(output.data(), writeOffset);
            auto pos = outputView.find("listening on");
            if (pos != std::string_view::npos)
            {
                // Limit the search to just the "listening on" line to avoid
                // matching colons in subsequent debug lines socat may emit.
                auto lineEnd = outputView.find('\n', pos);
                auto line = outputView.substr(pos, lineEnd != std::string_view::npos ? lineEnd - pos : std::string_view::npos);

                // Find the last ':' before the port digits. For IPv6, socat outputs
                // "listening on AF=10 :::PORT", so using find() would match the
                // first colon in the address instead of the port separator.
                auto colonPos = line.rfind(':');
                if (colonPos != std::string_view::npos)
                {
                    auto portStr = line.substr(colonPos + 1);
                    auto end = portStr.find_first_not_of("0123456789");
                    if (end != std::string_view::npos)
                    {
                        portStr = portStr.substr(0, end);
                    }

                    if (portStr.empty())
                    {
                        continue;
                    }

                    assignedPort = static_cast<uint16_t>(std::stoi(std::string(portStr)));
                    found = true;
                }
            }
        }

        VERIFY_IS_TRUE(found);
        VERIFY_IS_TRUE(assignedPort > 0);
        LogInfo("Port-0 bind resolved to port %u", assignedPort);

        return {std::move(process), assignedPort};
    }

    // Create a TCP listening socket in the guest via listen() WITHOUT ever calling bind() first
    // (implicit autobind to an ephemeral port on the wildcard address, e.g. INADDR_ANY:0).
    // This exercises the seccomp listen() trap added for the implicit-autobind port tracking fix,
    // as opposed to BindGuestPortZero() which exercises the pre-existing explicit bind(0) path.
    static std::tuple<unique_kill_process, uint16_t> BindGuestPortViaListenOnly()
    {
        auto [stdOutRead, stdOutWrite] = CreateSubprocessPipe(false, true);

        // Perl one-liner: socket() + listen() with no bind(), print the kernel-assigned
        // port via getsockname(), then accept() (blocking) to keep the socket alive.
        const std::wstring wslCmd =
            L"perl -MSocket -e '"
            L"$|=1;"
            L"socket(S,AF_INET,SOCK_STREAM,0) or die;"
            L"listen(S,5) or die;"
            L"my $port=(sockaddr_in(getsockname(S)))[0];"
            L"print \"PORT=$port\\n\";"
            L"accept(C,S);"
            L"'";
        auto cmd = LxssGenerateWslCommandLine(wslCmd.data());

        auto process = LxsstuStartProcess(cmd.data(), nullptr, stdOutWrite.get(), nullptr);
        stdOutWrite.reset();

        std::string output(256, '\0');
        DWORD writeOffset = 0;
        uint16_t assignedPort = 0;
        bool found = false;

        while (!found)
        {
            if (writeOffset == output.size())
            {
                output.resize(output.size() * 2);
            }

            DWORD bytesRead = 0;
            if (!ReadFile(stdOutRead.get(), output.data() + writeOffset, static_cast<DWORD>(output.size() - writeOffset), &bytesRead, nullptr) ||
                bytesRead == 0)
            {
                break;
            }

            writeOffset += bytesRead;
            LogInfo("output %hs", output.c_str());
            std::string_view outputView(output.data(), writeOffset);
            auto pos = outputView.find("PORT=");
            if (pos != std::string_view::npos)
            {
                auto portStr = outputView.substr(pos + 5);

                // Only parse once the line is fully read (terminated by '\n'); otherwise a
                // partial read could truncate the port digits (e.g. "123" read as "12").
                auto newlinePos = portStr.find('\n');
                if (newlinePos != std::string_view::npos)
                {
                    portStr = portStr.substr(0, newlinePos);
                    if (!portStr.empty())
                    {
                        assignedPort = static_cast<uint16_t>(std::stoi(std::string(portStr)));
                        found = true;
                    }
                }
            }
        }

        VERIFY_IS_TRUE(found);
        VERIFY_IS_TRUE(assignedPort > 0);
        LogInfo("listen()-only autobind resolved to port %u", assignedPort);

        return {std::move(process), assignedPort};
    }

    static void VerifyI386PortIsTracked(bool bindSocket)
    {
        WslKeepAlive keepAlive;

        for (const auto* abi : {L"direct", L"socketcall"})
        {
            LogInfo("Testing i386 %ls via %ls", bindSocket ? L"bind" : L"listen", abi);
            uint16_t selectedPort{};
            if (bindSocket)
            {
                auto availablePort = BindHostPort(0, SOCK_DGRAM, IPPROTO_UDP, true);
                SOCKADDR_IN availableAddress{};
                int addressLength = sizeof(availableAddress);
                VERIFY_ARE_EQUAL(getsockname(availablePort.get(), reinterpret_cast<SOCKADDR*>(&availableAddress), &addressLength), 0);
                selectedPort = ntohs(availableAddress.sin_port);
            }

            auto [read, write] = CreateSubprocessPipe(false, true);
            auto command = LxssGenerateWslCommandLine(
                std::format(L"--exec timeout --signal=KILL 90s /data/test/socket_i386 {} {} {}", bindSocket ? L"bind" : L"listen", abi, selectedPort)
                    .c_str());
            unique_kill_process process(LxsstuStartProcess(command.data(), nullptr, write.get()));
            write.reset();
            PartialHandleRead output{read.get()};

            std::string portBytes;
            VERIFY_NO_THROW(portBytes = output.ConsumeBytes(sizeof(uint16_t)));
            uint16_t networkPort{};
            memcpy(&networkPort, portBytes.data(), sizeof(networkPort));
            const auto port = ntohs(networkPort);
            VERIFY_ARE_NOT_EQUAL(port, 0);
            if (bindSocket)
            {
                VERIFY_ARE_EQUAL(port, selectedPort);
                BindHostPort(port, SOCK_DGRAM, IPPROTO_UDP, false);
                continue;
            }

            const auto connectToGuest = [&]() {
                wil::unique_socket clientSocket(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
                THROW_LAST_ERROR_IF(!clientSocket);

                SOCKADDR_IN address{};
                address.sin_family = AF_INET;
                address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                address.sin_port = networkPort;
                THROW_LAST_ERROR_IF(connect(clientSocket.get(), reinterpret_cast<SOCKADDR*>(&address), sizeof(address)) == SOCKET_ERROR);
            };

            VERIFY_NO_THROW(wsl::shared::retry::RetryWithTimeout<void>(connectToGuest, std::chrono::seconds(1), std::chrono::seconds(30)));
        }
    }

    // Verifies that a listen() call with no preceding bind() (implicit autobind) is tracked
    // by the host port tracker, mirroring VerifyPortZeroBindIsTracked's coverage of the
    // pre-existing explicit bind(0) path.
    static void VerifyListenWithoutBindIsTracked(bool verifyRelease = true)
    {
        WslKeepAlive keepAlive;

        auto [guestProcess, assignedPort] = BindGuestPortViaListenOnly();

        // Port resolution is asynchronous (deferred to a background thread) for the case where
        // the socket wasn't already bound. Retry until the host port tracker registers the port,
        // blocking the host bind.
        VERIFY_NO_THROW(wsl::shared::retry::RetryWithTimeout<void>(
            [&assignedPort]() {
                wil::unique_socket sock(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
                THROW_LAST_ERROR_IF(!sock);

                SOCKADDR_IN addr{};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(assignedPort);
                THROW_HR_IF(E_FAIL, bind(sock.get(), reinterpret_cast<SOCKADDR*>(&addr), sizeof(addr)) != SOCKET_ERROR);
            },
            std::chrono::seconds(1),
            std::chrono::seconds(30)));

        if (!verifyRelease)
        {
            return;
        }

        // Kill the guest process so the port tracker releases the port.
        guestProcess.reset();

        // Retry until the host can bind the port again, confirming it was released.
        VERIFY_NO_THROW(wsl::shared::retry::RetryWithTimeout<void>(
            [&assignedPort]() {
                wil::unique_socket sock(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
                THROW_LAST_ERROR_IF(!sock);

                SOCKADDR_IN addr{};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(assignedPort);
                THROW_HR_IF(E_FAIL, bind(sock.get(), reinterpret_cast<SOCKADDR*>(&addr), sizeof(addr)) == SOCKET_ERROR);
            },
            std::chrono::seconds(1),
            std::chrono::minutes(2)));
    }

    static void VerifyPortZeroBindIsTracked(bool verifyRelease = true)
    {
        // Make sure the VM doesn't time out while we wait for async port resolution
        WslKeepAlive keepAlive;

        // Bind port 0 in the guest - the kernel assigns an ephemeral port.
        // The port tracker intercepts the bind() via seccomp and defers lookup
        // to a background thread that resolves the actual port via getsockname().
        auto [guestProcess, assignedPort] = BindGuestPortZero();

        // The port-0 resolution is asynchronous (deferred to a background thread).
        // Retry until the host port tracker registers the port, blocking the host bind.
        VERIFY_NO_THROW(wsl::shared::retry::RetryWithTimeout<void>(
            [&assignedPort]() {
                wil::unique_socket sock(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
                THROW_LAST_ERROR_IF(!sock);

                SOCKADDR_IN addr{};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(assignedPort);
                THROW_HR_IF(E_FAIL, bind(sock.get(), reinterpret_cast<SOCKADDR*>(&addr), sizeof(addr)) != SOCKET_ERROR);
            },
            std::chrono::seconds(1),
            std::chrono::seconds(30)));

        if (!verifyRelease)
        {
            return;
        }

        // Kill the guest process so the port tracker releases the port.
        guestProcess.reset();

        // Retry until the host can bind the port again, confirming it was released.
        VERIFY_NO_THROW(wsl::shared::retry::RetryWithTimeout<void>(
            [&assignedPort]() {
                wil::unique_socket sock(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
                THROW_LAST_ERROR_IF(!sock);

                SOCKADDR_IN addr{};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(assignedPort);
                THROW_HR_IF_MSG(
                    E_FAIL,
                    bind(sock.get(), reinterpret_cast<SOCKADDR*>(&addr), sizeof(addr)) == SOCKET_ERROR,
                    "Failed to bind port %u",
                    assignedPort);
            },
            std::chrono::seconds(1),
            std::chrono::minutes(2)));
    }

    static void VerifyPortZeroBindFromThreadIsTracked(bool verifyRelease = true)
    {
        WslKeepAlive keepAlive;

        auto [stdOutRead, stdOutWrite] = CreateSubprocessPipe(false, true);
        // LXT uses one bit per variation; the threaded port-zero server is the sixth server variation.
        constexpr unsigned long long c_portZeroThreadVariationMask = 1ull << 5;
        const auto commandLine = std::format(L"/data/test/wsl_unit_tests socket -s -v {}", c_portZeroThreadVariationMask);
        auto cmd = LxssGenerateWslCommandLine(commandLine.data());
        unique_kill_process serverProcess(LxsstuStartProcess(cmd.data(), nullptr, stdOutWrite.get()));
        stdOutWrite.reset();

        constexpr std::string_view portMarker = "PORT_ZERO_THREAD_LISTENER_PORT=";
        std::string output(512, '\0');
        DWORD writeOffset = 0;
        uint16_t assignedPort = 0;
        while (assignedPort == 0)
        {
            if (writeOffset == output.size())
            {
                output.resize(output.size() * 2);
            }

            DWORD bytesRead = 0;
            VERIFY_IS_TRUE(ReadFile(
                stdOutRead.get(), output.data() + writeOffset, static_cast<DWORD>(output.size() - writeOffset), &bytesRead, nullptr));
            VERIFY_ARE_NOT_EQUAL(bytesRead, 0u);
            writeOffset += bytesRead;

            const std::string_view outputView(output.data(), writeOffset);
            const auto markerPosition = outputView.find(portMarker);
            if (markerPosition == std::string_view::npos)
            {
                continue;
            }

            const auto portBegin = markerPosition + portMarker.size();
            const auto portEnd = outputView.find_first_not_of("0123456789", portBegin);
            if (portEnd == std::string_view::npos)
            {
                continue;
            }

            assignedPort = static_cast<uint16_t>(std::stoi(std::string(outputView.substr(portBegin, portEnd - portBegin))));
        }

        LogInfo("Threaded guest listener assigned port %u", assignedPort);
        const auto connectToGuest = [&]() {
            wil::unique_socket clientSocket(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
            THROW_LAST_ERROR_IF(!clientSocket);

            SOCKADDR_IN address{};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            address.sin_port = htons(assignedPort);
            THROW_LAST_ERROR_IF(connect(clientSocket.get(), reinterpret_cast<SOCKADDR*>(&address), sizeof(address)) == SOCKET_ERROR);
        };

        VERIFY_NO_THROW(wsl::shared::retry::RetryWithTimeout<void>(connectToGuest, std::chrono::seconds(1), std::chrono::seconds(30)));

        serverProcess.reset();

        if (verifyRelease)
        {
            // Wait beyond the port tracker's grace period for the exact loopback mapping to be released.
            // A wildcard bind can succeed while that mapping still prevents the next test from forwarding this port.
            BindHostPort(assignedPort, SOCK_STREAM, IPPROTO_TCP, true, false, true, std::chrono::minutes(2));
        }
    }

    static void VerifyPortZeroRebindSucceeds()
    {
        // Verify that bind(0) -> close -> immediate rebind on the same port succeeds.
        // Uses a perl one-liner to perform the entire sequence in a single process,
        // matching the semantics of a native C test (no SO_REUSEADDR, same-process rebind).
        VERIFY_ARE_EQUAL(
            LxsstuLaunchWsl(L"perl -MSocket -e '"
                            L"socket(S1,AF_INET,SOCK_STREAM,0) or die;"
                            L"bind(S1,sockaddr_in(0,INADDR_ANY)) or die;"
                            L"my $port=(sockaddr_in(getsockname(S1)))[0];"
                            L"close(S1);"
                            L"socket(S2,AF_INET,SOCK_STREAM,0) or die;"
                            L"bind(S2,sockaddr_in($port,INADDR_ANY)) or die;"
                            L"close(S2)"
                            L"'"),
            0L);
    }

    // Verifies that after a listen socket is closed, the port remains allocated to the guest
    // as long as an accepted connection in Linux is still using it.
    static void VerifyAcceptedConnectionPortTracking()
    {
        WslKeepAlive keepAlive;

        // Perl server: listen on port 1234, print "listening", accept one connection,
        // close the listen socket, print "ready", then wait forever to keep the accepted connection alive.
        auto serverCmd = LxssGenerateWslCommandLine(
            L"perl -MSocket -e '"
            L"$|=1;"
            L"socket(S,AF_INET,SOCK_STREAM,0) or die;"
            L"bind(S,sockaddr_in(1234,INADDR_ANY)) or die;"
            L"listen(S,1) or die;"
            L"print \"listening\\n\";"
            L"accept(C,S) or die;"
            L"close(S);"
            L"print \"ready\\n\";"
            L"while(1){sleep 1000}"
            L"'");

        wil::unique_handle serverOutRead;
        wil::unique_handle serverOutWrite;
        VERIFY_WIN32_BOOL_SUCCEEDED(CreatePipe(&serverOutRead, &serverOutWrite, nullptr, 0));
        VERIFY_WIN32_BOOL_SUCCEEDED(SetHandleInformation(serverOutWrite.get(), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT));

        unique_kill_process serverProcess(LxsstuStartProcess(serverCmd.data(), nullptr, serverOutWrite.get()));
        serverOutWrite.reset();

        // Wait for the server to be listening
        std::string output;
        VERIFY_IS_TRUE(FindSubstring(serverOutRead, "listening", output));

        // Perl client: connect to 127.0.0.1:1234, then wait forever to keep the connection alive.
        auto clientCmd = LxssGenerateWslCommandLine(
            L"perl -MSocket -e '"
            L"socket(S,AF_INET,SOCK_STREAM,0) or die;"
            L"connect(S,sockaddr_in(1234,inet_aton(\"127.0.0.1\"))) or die;"
            L"while(1){sleep 1000}"
            L"'");

        unique_kill_process guestClientProcess(LxsstuStartProcess(clientCmd.data()));

        // Wait for the server to accept the connection and close the listen socket
        VERIFY_IS_TRUE(FindSubstring(serverOutRead, "ready", output));

        // We need to wait > 60 seconds so that the port tracker's deallocation logic kicks in for this port.
        // See c_bind_timeout_seconds in GnsPortTracker.cpp
        std::this_thread::sleep_for(std::chrono::seconds(90));

        // Verify the port is still allocated to the guest — host bind should fail
        BindHostPort(1234, SOCK_STREAM, IPPROTO_TCP, false);

        // stop server and client processes
        serverProcess.reset();
        guestClientProcess.reset();

        // Verify the port is eventually released and host is able to bind to it
        wsl::shared::retry::RetryWithTimeout<void>(
            [&]() {
                wil::unique_socket sock(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
                THROW_LAST_ERROR_IF(!sock);

                SOCKADDR_IN addr{};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(1234);
                THROW_HR_IF(E_FAIL, bind(sock.get(), reinterpret_cast<SOCKADDR*>(&addr), sizeof(addr)) == SOCKET_ERROR);
            },
            std::chrono::seconds(1),
            std::chrono::minutes(2));
    }

    template <typename T>
    static void VerifyNotBound(T& Address, int AddressFamily, int Protocol)
    {
        const wil::unique_socket listenSocket(socket(AddressFamily, (Protocol == IPPROTO_TCP) ? SOCK_STREAM : SOCK_DGRAM, Protocol));
        VERIFY_IS_TRUE(!!listenSocket);

        const auto timeout = std::chrono::steady_clock::now() + std::chrono::minutes(2);

        bool bound = false;
        while (!bound && std::chrono::steady_clock::now() < timeout)
        {
            bound = bind(listenSocket.get(), reinterpret_cast<SOCKADDR*>(&Address), sizeof(Address)) != SOCKET_ERROR;
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }

        VERIFY_IS_TRUE(bound);
    }

    static void VerifyNotBoundLoopback(uint16_t port, bool Ipv6)
    {
        if (Ipv6)
        {
            SOCKADDR_IN6 Address{};
            Address.sin6_family = AF_INET6;
            Address.sin6_port = htons(port);
            Address.sin6_addr = IN6ADDR_LOOPBACK_INIT;

            VerifyNotBound(Address, Address.sin6_family, IPPROTO_TCP);
        }
        else
        {
            SOCKADDR_IN Address{};
            Address.sin_family = AF_INET;
            Address.sin_port = htons(port);
            Address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

            VerifyNotBound(Address, Address.sin_family, IPPROTO_TCP);
        }
    }

    struct
    {
        wchar_t const* const SocatServer = {};
        bool const Ipv6 = false;
        bool const expectRelay = true;
    } LoopbackBindTests[5] = {
        {
            .SocatServer = L"TCP4-LISTEN:1234,bind=127.0.0.1",
        },
        {
            .SocatServer = L"TCP4-LISTEN:1234,bind=127.0.0.2",
            .expectRelay = false,
        },
        {
            .SocatServer = L"TCP4-LISTEN:1234,bind=0.0.0.0",
        },
        {
            .SocatServer = L"TCP6-LISTEN:1234,bind=::1",
            .Ipv6 = true,
        },
        {
            .SocatServer = L"TCP6-LISTEN:1234,bind=::",
            .Ipv6 = true,
        },
    };

    void NatGuestPortIsReleased()
    {
        constexpr uint16_t port = 1234;
        for (auto const& test : LoopbackBindTests)
        {
            {
                auto guestProcess = BindGuestPort(test.SocatServer, true);
                std::this_thread::sleep_for(std::chrono::seconds(3));
                BindHostPort(port, SOCK_STREAM, IPPROTO_TCP, !test.expectRelay, test.Ipv6, true);
            }

            VerifyNotBoundLoopback(port, test.Ipv6);
        }
    }

    void NatHostPortCantBeBoundByGuest()
    {
        constexpr uint16_t port = 1234;
        for (auto const& test : LoopbackBindTests)
        {
            {
                auto hostPort = BindHostPort(port, SOCK_STREAM, IPPROTO_TCP, true, test.Ipv6, true);
                BindGuestPort(test.SocatServer, !test.expectRelay);
            }

            VerifyNotBoundLoopback(port, test.Ipv6);
        }
    }

    static void NatReusePortOnGuest()
    {
        constexpr uint16_t port = 1234;
        {
            auto [guestLocal, write] = BindGuestPort(L"TCP4-LISTEN:1234,bind=127.0.0.1,reuseport", true);
            BindHostPort(port, SOCK_STREAM, IPPROTO_TCP, false, false, true);
            auto guestWild = BindGuestPort(L"TCP4-LISTEN:1234,bind=0.0.0.0,reuseport", true);
            BindHostPort(port, SOCK_STREAM, IPPROTO_TCP, false, false, true);
            guestLocal.reset();
            BindHostPort(port, SOCK_STREAM, IPPROTO_TCP, false, false, true);
        }

        VerifyNotBoundLoopback(port, false);
    }

    static void ValidateLocalhostRelayTraffic(ADDRESS_FAMILY addressFamily, HANDLE read)
    {
        THROW_HR_IF(E_INVALIDARG, addressFamily != AF_INET && addressFamily != AF_INET6);

        // Connect to the port via the localhost relay
        wil::unique_socket hostSocket;
        SOCKADDR_INET addr{};
        addr.si_family = addressFamily;
        INETADDR_SETLOOPBACK((PSOCKADDR)&addr);
        SS_PORT(&addr) = htons(1234);

        auto pred = [&]() {
            hostSocket.reset(socket(addressFamily, SOCK_STREAM, IPPROTO_TCP));
            THROW_HR_IF(E_ABORT, !hostSocket);
            THROW_HR_IF(E_FAIL, connect(hostSocket.get(), reinterpret_cast<SOCKADDR*>(&addr), sizeof(addr)) == SOCKET_ERROR);
        };

        try
        {
            wsl::shared::retry::RetryWithTimeout<void>(pred, std::chrono::seconds(1), std::chrono::minutes(1));
        }
        catch (...)
        {
            LogError("Timed out trying to connect to relay, 0x%x", wil::ResultFromCaughtException());
            VERIFY_FAIL();
        }

        // Send data from host to guest.
        constexpr auto buffer = "test-relay-buffer";
        VERIFY_ARE_EQUAL(send(hostSocket.get(), buffer, static_cast<int>(strlen(buffer)), 0), strlen(buffer));

        {
            // Validate that the guest received the correct data.
            std::string content(strlen(buffer), '\0');

            DWORD totalRead{};
            while (totalRead < content.size())
            {
                DWORD bytesRead{};
                VERIFY_IS_TRUE(ReadFile(read, content.data() + totalRead, static_cast<DWORD>(content.size()) - totalRead, &bytesRead, nullptr));
                LogInfo("Read %lu bytes", bytesRead);

                totalRead += bytesRead;
            }
            VERIFY_ARE_EQUAL(content, buffer);
        }
    }

    static void ValidateLocalhostRelayTraffic(ADDRESS_FAMILY addressFamily)
    {
        auto [guestProcess, read] =
            BindGuestPort(addressFamily == AF_INET6 ? L"TCP6-LISTEN:1234,bind=::1" : L"TCP4-LISTEN:1234,bind=127.0.0.1", true);

        ValidateLocalhostRelayTraffic(addressFamily, read.get());
    }

    WSL2_TEST_METHOD(NatLocalhostRelay)
    {
        WslKeepAlive keepAlive;

        ValidateLocalhostRelayTraffic(AF_INET);
        ValidateLocalhostRelayTraffic(AF_INET6);
    }

    WSL2_TEST_METHOD(NatLocalhostRelayDualStack)
    {
        WslConfigChange config(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Nat}));
        WslKeepAlive keepAlive;

        for (int iteration = 0; iteration < 2; ++iteration)
        {
            {
                auto [guestProcess, read] = BindGuestPort(L"TCP6-LISTEN:1234,bind=::,ipv6only=0,fork", true);

                ValidateLocalhostRelayTraffic(AF_INET6, read.get());
                ValidateLocalhostRelayTraffic(AF_INET, read.get());
            }

            VerifyNotBoundLoopback(1234, false);
            VerifyNotBoundLoopback(1234, true);
        }
    }

    WSL2_TEST_METHOD(NatLocalhostRelayIpv6Only)
    {
        WslConfigChange config(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Nat}));
        WslKeepAlive keepAlive;

        for (const auto* bindSpec : {L"TCP6-LISTEN:1234,bind=::,ipv6only=1,fork", L"TCP6-LISTEN:1234,bind=::1,ipv6only=0,fork"})
        {
            {
                auto [guestProcess, read] = BindGuestPort(bindSpec, true);

                ValidateLocalhostRelayTraffic(AF_INET6, read.get());
                VerifyNotBoundLoopback(1234, false);
                ValidateLocalhostRelayTraffic(AF_INET6, read.get());
            }

            VerifyNotBoundLoopback(1234, true);
        }
    }

    WSL2_TEST_METHOD(NatLocalhostRelayNoIpv6)
    {
        WslConfigChange config(LxssGenerateTestConfig({.kernelCommandLine = L"ipv6.disable=1"}));
        WslKeepAlive keepAlive;

        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"test -f /proc/net/tcp6"), 1L);
        ValidateLocalhostRelayTraffic(AF_INET);
    }

    static void TestNonRootNamespaceEphemeralBind()
    {
        // Get the forwarding state.
        auto [oldIpForwardState, _1] = LxsstuLaunchWslAndCaptureOutput(L"cat /proc/sys/net/ipv4/ip_forward", 0);
        std::wstring restoreIpForwardCommand = std::format(L"sysctl -w net.ipv4.ip_forward={}", oldIpForwardState.c_str());

        // Ensure the ephemeral port range configured in the non-root networking namespace does not
        // overlap with the ephemeral port range in the root networking namespace (use the 300 ports
        // preceding the root networking namespace ephemeral port range).
        auto [start, _2] = LxsstuLaunchWslAndCaptureOutput(L"cat /proc/sys/net/ipv4/ip_local_port_range | cut -f1", 0);
        start.pop_back();
        int ephemeralRangeStart = std::stoi(start);

        int ephemeralRangeEnd = ephemeralRangeStart - 1;
        ephemeralRangeStart = ephemeralRangeEnd - 299;
        VERIFY_IS_GREATER_THAN(ephemeralRangeStart, 1024);
        VERIFY_IS_LESS_THAN_OR_EQUAL(ephemeralRangeEnd, UINT16_MAX);
        const std::wstring ephemeralRangeCommand =
            std::format(L"ip netns exec testns sysctl -w net.ipv4.ip_local_port_range=\"{} {}\"", ephemeralRangeStart, ephemeralRangeEnd);

        // Clean up the below configurations.
        auto revertConfig = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&restoreIpForwardCommand] {
            LxsstuLaunchWsl(restoreIpForwardCommand.c_str());
            LxsstuLaunchWsl(L"--system --user root nft flush chain nat POSTROUTING");
            LxsstuLaunchWsl(L"ip link delete veth-test-br");
            LxsstuLaunchWsl(L"ip link delete testbridge");
            LxsstuLaunchWsl(L"ip netns delete testns");
        });

        // Set up a networking namespace and provide it external network access via a bridge, veth
        // pair, SRCNAT iptables rule and forwarding.
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip netns add testns"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(ephemeralRangeCommand.c_str()), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link add testbridge type bridge"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link add veth-test type veth peer name veth-test-br"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link set veth-test netns testns"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link set veth-test-br master testbridge"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip -n testns link set veth-test up"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link set veth-test-br up"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link set testbridge up"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip -n testns addr add 192.168.15.2/24 dev veth-test"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip addr add 192.168.15.1/24 dev testbridge"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip -n testns route add default via 192.168.15.1 dev veth-test"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"--system --user root nft add table nat"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"--system --user root nft \"add chain nat POSTROUTING { type nat hook postrouting priority srcnat; }\""), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"--system --user root nft add rule nat POSTROUTING ip saddr 192.168.15.0/24 oif != testbridge masquerade"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"sysctl -w net.ipv4.ip_forward=1"), 0);

        // Verify we have connectivity from the networking namespace when using ephemeral port selection.
        auto [output, warnings] =
            LxsstuLaunchWslAndCaptureOutput(L"ip netns exec testns socat -dd tcp-connect:bing.com:80 create:/tmp/nonexistent", 1);
        LogInfo("output %s", output.c_str());
        LogInfo("warnings %s", warnings.c_str());
        VERIFY_ARE_NOT_EQUAL(warnings.find(L"starting data transfer loop"), std::string::npos);
    }

    WSL2_TEST_METHOD(NatNonRootNamespaceEphemeralBind)
    {
        // Because the test creates a new network namespace, the resolv.conf from the root network namespace
        // is copied in the resolv.conf of the new network namespace. The DNS tunneling listener running in the root namespace
        // needs to be accessible from the new namespace, so it can't use a 127* IP.
        WslConfigChange config(LxssGenerateTestConfig({
            .guiApplications = true,
            .dnsTunneling = true,
            .dnsTunnelingIpAddress = L"10.255.255.254",
        }));

        // Configure the root namespace ephemeral port range so we can guarantee a valid,
        // non-overlapping ephemeral port range in the non-root namespace using the very simple port
        // range selection logic in TestNonRootNamespaceEphemeralBind.
        auto [originalRange, _] = LxsstuLaunchWslAndCaptureOutput(L"cat /proc/sys/net/ipv4/ip_local_port_range", 0);
        std::wstring restoreEphemeralPortRangeCommand =
            std::format(L"sysctl -w net.ipv4.ip_local_port_range=\"{}\"", originalRange.c_str());
        auto revertEphemeralPortRange = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&restoreEphemeralPortRangeCommand] {
            LxsstuLaunchWsl(restoreEphemeralPortRangeCommand.c_str());
        });

        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"sysctl -w net.ipv4.ip_local_port_range=\"60400 60700\""), 0);

        TestNonRootNamespaceEphemeralBind();
    }

    enum class FirewallObjects
    {
        Required,
        NotRequired
    };

    static void ValidateInitialFirewallState(FirewallObjects expectHyperVFirewallObjects)
    {
        // Verify that we have an initially working connection.
        // This also ensures that WSL is started to allow for
        // validating the initial Hyper-V port state
        GuestClient(L"tcp-connect:bing.com:80");

        if (expectHyperVFirewallObjects == FirewallObjects::Required)
        {
            // Query for Hyper-V objects. At least one Hyper-V port is expected
            auto [out, err] = LxsstuLaunchPowershellAndCaptureOutput(L"Get-NetFirewallHyperVPort");
            LogInfo("out:[%ls] err:[%ls]", out.c_str(), err.c_str());
            VERIFY_IS_TRUE(!out.empty());
        }
    }

    static auto AddFirewallRule(const FirewallRule& rule)
    {
        try
        {
            std::wstring cmdPrefix;
            if (rule.Type == FirewallType::HyperV)
            {
                cmdPrefix = L"New-NetFirewallHyperVRule -VmCreatorId " + rule.VmCreatorId + L" -RemotePorts " + rule.RemotePorts;
            }
            else
            {
                cmdPrefix = L"New-NetFirewallRule -Protocol TCP -RemotePort " + rule.RemotePorts;
            }

            auto [out, _] = LxsstuLaunchPowershellAndCaptureOutput(
                cmdPrefix + L" -Name " + rule.Name + L" -DisplayName " + rule.Name + L" -Action " + rule.Action +
                L" -Direction Outbound");

            LogInfo("AddRule output:\r\n%ls", FixLineEndings(out).c_str());

            // output what, if any, Hyper-V Firewall rules were created in response to the above
            auto [query_output, __] = LxsstuLaunchPowershellAndCaptureOutput(L"Get-NetFirewallHyperVRule -Name " + rule.Name);
            LogInfo("Get-NetFirewallHyperVRule output:\r\n%ls", FixLineEndings(query_output).c_str());
        }
        CATCH_LOG()

        return wil::scope_exit([rule]() {
            try
            {
                LogInfo("Removing the test rule %ls\n", rule.Name.c_str());
                std::wstring cmdPrefix;
                if (rule.Type == FirewallType::HyperV)
                {
                    cmdPrefix = L"Remove-NetFirewallHyperVRule";
                }
                else
                {
                    cmdPrefix = L"Remove-NetFirewallRule";
                }
                LxsstuLaunchPowershellAndCaptureOutput(cmdPrefix + L" -Name " + rule.Name);
            }
            CATCH_LOG()
        });
    }

    enum class FirewallTestConnectivity
    {
        Allowed,
        Blocked
    };

    static auto AddFirewallRuleAndValidateTraffic(const FirewallRule& rule, FirewallTestConnectivity expectedConnectivityAfterRule)
    {
        LogInfo(
            "Validating ruleType=[%ls] name=[%ls] and expectedConnectivity=[%ls]",
            (rule.Type == FirewallType::Host) ? L"Host" : L"HyperV",
            rule.Name.c_str(),
            expectedConnectivityAfterRule == FirewallTestConnectivity::Allowed ? L"Allowed" : L"Blocked");

        // Add rule and verify the connection is allowed/blocked as expected
        auto firewallRuleCleanup = AddFirewallRule(rule);

        GuestClient(L"tcp-connect:bing.com:80,connect-timeout=5", expectedConnectivityAfterRule);
        return firewallRuleCleanup;
    }

    static auto ConfigureFirewallEnabled(FirewallType firewallType, bool settingValue, std::wstring vmCreatorId = L"")
    {
        LogInfo(
            "Configure FirewallEnabled for Type=[%ls] enabled=[%ls]",
            (firewallType == FirewallType::Host) ? L"Host" : L"HyperV",
            settingValue ? L"True" : L"False");
        try
        {
            std::wstring prefix;
            if (firewallType == FirewallType::HyperV)
            {
                prefix = L"Set-NetFirewallHyperVProfile -VmCreatorId " + vmCreatorId;
            }
            else
            {
                prefix = L"Set-NetFirewallProfile";
            }
            LxsstuLaunchPowershellAndCaptureOutput(prefix + L" -Profile Public -Enabled " + (settingValue ? L"True" : L"False"));
            LxsstuLaunchPowershellAndCaptureOutput(prefix + L" -Profile Private -Enabled " + (settingValue ? L"True" : L"False"));
            LxsstuLaunchPowershellAndCaptureOutput(prefix + L" -Profile Domain -Enabled " + (settingValue ? L"True" : L"False"));
        }
        CATCH_LOG()

        return wil::scope_exit([vmCreatorId, firewallType]() {
            try
            {
                std::wstring prefix;
                if (firewallType == FirewallType::HyperV)
                {
                    prefix = L"Set-NetFirewallHyperVProfile -VmCreatorId " + vmCreatorId;
                }
                else
                {
                    prefix = L"Set-NetFirewallProfile";
                }

                LxsstuLaunchPowershellAndCaptureOutput(prefix + L" -Profile Public -Enabled NotConfigured");
                LxsstuLaunchPowershellAndCaptureOutput(prefix + L" -Profile Private -Enabled NotConfigured");
                LxsstuLaunchPowershellAndCaptureOutput(prefix + L" -Profile Domain -Enabled NotConfigured");
            }
            CATCH_LOG()
        });
    }

    static auto ConfigureHyperVFirewallLoopbackEnabled(bool settingValue, std::wstring vmCreatorId)
    {
        LogInfo("Configuring LoopbackEnabled=[%d]", settingValue);
        try
        {
            LxsstuLaunchPowershellAndCaptureOutput(
                L"Set-NetFirewallHyperVVMSetting -VmCreatorId " + vmCreatorId + L" -LoopbackEnabled " + (settingValue ? L"True" : L"False"));
        }
        CATCH_LOG()

        return wil::scope_exit([vmCreatorId]() {
            try
            {
                LxsstuLaunchPowershellAndCaptureOutput(
                    L"Set-NetFirewallHyperVVMSetting -VmCreatorId " + vmCreatorId + L" -LoopbackEnabled NotConfigured");
            }
            CATCH_LOG()
        });
    }

    static void FirewallRuleBlockedTests(FirewallTestConnectivity expectedConnectivity)
    {
        // Adding a block rule should result in traffic being blocked
        FirewallRule blockRule = {FirewallType::Host, L"WSLTestBlockRule", c_firewallTrafficTestPort, c_firewallRuleActionBlock};
        AddFirewallRuleAndValidateTraffic(blockRule, expectedConnectivity);

        // Adding both an allow and block rule should result in traffic being blocked
        FirewallRule allowRule = {FirewallType::Host, L"WSLTestAllowRule", c_firewallTrafficTestPort, c_firewallRuleActionAllow};
        auto allowRuleCleanup = AddFirewallRuleAndValidateTraffic(allowRule, FirewallTestConnectivity::Allowed);
        AddFirewallRuleAndValidateTraffic(blockRule, expectedConnectivity);
        allowRuleCleanup.reset();

        // Adding a block rule should result in traffic being blocked
        FirewallRule hyperVBlockRule = {
            FirewallType::HyperV, L"WSLTestBlockRuleHyperV", c_firewallTrafficTestPort, c_firewallRuleActionBlock, c_wslVmCreatorId};
        AddFirewallRuleAndValidateTraffic(hyperVBlockRule, expectedConnectivity);

        // Adding both an allow and block rule should result in traffic being blocked
        FirewallRule hyperVAllowRule = {
            FirewallType::HyperV, L"WSLTestAllowRuleHyperV", c_firewallTrafficTestPort, c_firewallRuleActionAllow, c_wslVmCreatorId};
        auto hyperVAllowRuleCleanup = AddFirewallRuleAndValidateTraffic(hyperVAllowRule, FirewallTestConnectivity::Allowed);
        AddFirewallRuleAndValidateTraffic(hyperVBlockRule, expectedConnectivity);
        hyperVAllowRuleCleanup.reset();

        // Adding a rule with vm creator 'any' should result in traffic being blocked
        FirewallRule anyHyperVBlockRule = {
            FirewallType::HyperV, L"WSLTestBlockRuleHyperVAny", c_firewallTrafficTestPort, c_firewallRuleActionBlock, c_wslVmCreatorId};
        AddFirewallRuleAndValidateTraffic(hyperVBlockRule, expectedConnectivity);
    }

    WSL2_TEST_METHOD(NatFirewallRulesExpectedBlock)
    {
        HYPERV_FIREWALL_TEST_ONLY();
        WslConfigChange config(LxssGenerateTestConfig({.firewall = true}));

        ValidateInitialFirewallState(FirewallObjects::Required);
        FirewallRuleBlockedTests(FirewallTestConnectivity::Blocked);
    }

    WSL2_TEST_METHOD(NatFirewallRulesExpectedBlockFirewallDisabled)
    {
        HYPERV_FIREWALL_TEST_ONLY();
        SKIP_TEST_UNSTABLE();

        WslConfigChange config(LxssGenerateTestConfig({.firewall = false}));

        ValidateInitialFirewallState(FirewallObjects::NotRequired);
        FirewallRuleBlockedTests(FirewallTestConnectivity::Allowed);
    }

    WSL2_TEST_METHOD(NatFirewallRulesExpectedBlockFirewallDisabledByPolicy)
    {
        HYPERV_FIREWALL_TEST_ONLY();

        RegistryKeyChange<DWORD> change(
            HKEY_LOCAL_MACHINE, wsl::windows::policies::c_registryKey, wsl::windows::policies::c_allowCustomFirewallUserSetting, 0);

        // the user tries to disable Hyper-V FW in the config file, but the admin disabled user control
        WslConfigChange config(LxssGenerateTestConfig({.firewall = false}));

        ValidateInitialFirewallState(FirewallObjects::NotRequired);
        FirewallRuleBlockedTests(FirewallTestConnectivity::Blocked);
    }

    static void FirewallRuleAllowedTests(FirewallTestConnectivity expectedConnectivity)
    {
        // A host rule with different IP address should not affect traffic
        FirewallRule differentIPRule = {FirewallType::Host, L"WSLTestDifferentIPRule", c_firewallTestOtherPort, c_firewallRuleActionBlock};
        AddFirewallRuleAndValidateTraffic(differentIPRule, expectedConnectivity);

        // A host rule with action allow should not affect traffic
        FirewallRule allowRule = {FirewallType::Host, L"WSLTestAllowRule", c_firewallTrafficTestPort, c_firewallRuleActionAllow};
        AddFirewallRuleAndValidateTraffic(allowRule, expectedConnectivity);

        // A hyperv- rule with a different VM creator ID should not affect this traffic
        FirewallRule differentVmCreatorRule = {
            FirewallType::HyperV, L"WSLTestDifferentVMCreatorIdRule", c_firewallTrafficTestPort, c_firewallRuleActionBlock, c_wsaVmCreatorId};
        AddFirewallRuleAndValidateTraffic(differentVmCreatorRule, expectedConnectivity);

        // A hyper-v rule with a different IP address should not affect this traffic
        FirewallRule differentIPHyperVRule = {
            FirewallType::HyperV, L"WSLTestDifferentIPRuleHyperV", c_firewallTestOtherPort, c_firewallRuleActionBlock, c_wslVmCreatorId};
        AddFirewallRuleAndValidateTraffic(differentIPHyperVRule, expectedConnectivity);

        // A hyper-v rule with action allow should not affect traffic
        FirewallRule allowHyperVRule = {
            FirewallType::HyperV, L"WSLTestAllowRuleHyperV", c_firewallTrafficTestPort, c_firewallRuleActionAllow, c_wslVmCreatorId};
        AddFirewallRuleAndValidateTraffic(allowHyperVRule, expectedConnectivity);
    }

    WSL2_TEST_METHOD(NatFirewallRulesExpectedAllow)
    {
        HYPERV_FIREWALL_TEST_ONLY();
        WslConfigChange config(LxssGenerateTestConfig({.firewall = true}));

        ValidateInitialFirewallState(FirewallObjects::Required);
        FirewallRuleAllowedTests(FirewallTestConnectivity::Allowed);
    }

    WSL2_TEST_METHOD(NatFirewallRulesExpectedAllowFirewallDisabled)
    {
        HYPERV_FIREWALL_TEST_ONLY();
        SKIP_TEST_UNSTABLE();

        WslConfigChange config(LxssGenerateTestConfig({.firewall = false}));

        ValidateInitialFirewallState(FirewallObjects::NotRequired);
        FirewallRuleAllowedTests(FirewallTestConnectivity::Allowed);
    }

    static void FirewallSettingEnabledTests(bool isHyperVFirewallEnabled)
    {
        // Configure Firewall disabled
        auto hostDisabledCleanup = ConfigureFirewallEnabled(FirewallType::Host, false);

        // Add host block rule, which is expected to be enforced
        FirewallRule blockRule = {FirewallType::Host, L"WSLTestBlockRule", c_firewallTrafficTestPort, c_firewallRuleActionBlock, c_wslVmCreatorId};
        AddFirewallRuleAndValidateTraffic(blockRule, FirewallTestConnectivity::Allowed);
        blockRule.Type = FirewallType::HyperV;
        // Add hyper-v block rule, which is expected to be enforced
        AddFirewallRuleAndValidateTraffic(blockRule, FirewallTestConnectivity::Allowed);
        hostDisabledCleanup.reset();

        // Configure Hyper-V firewall disabled
        auto hyperVDisabledCleanup = ConfigureFirewallEnabled(FirewallType::HyperV, false, c_wslVmCreatorId);
        // Add host block rule, which is expected to be enforced
        blockRule.Type = FirewallType::Host;
        AddFirewallRuleAndValidateTraffic(blockRule, FirewallTestConnectivity::Allowed);
        // Add hyper-v block rule, which is expected to be enforced
        blockRule.Type = FirewallType::HyperV;
        AddFirewallRuleAndValidateTraffic(blockRule, FirewallTestConnectivity::Allowed);
        hyperVDisabledCleanup.reset();

        // host rules are propagated only if Hyper-V Firewall is enabled
        // Configure conflicting policy for host and hyper-v (hyper-v policy takes precedence)
        auto conflictingHostEnabledCleanup = ConfigureFirewallEnabled(FirewallType::Host, true);
        // Add host block rule, which is expected to be enforced
        blockRule.Type = FirewallType::Host;
        AddFirewallRuleAndValidateTraffic(
            blockRule, isHyperVFirewallEnabled ? FirewallTestConnectivity::Blocked : FirewallTestConnectivity::Allowed);
        // Add hyper-v block rule, which is expected to be enforced
        blockRule.Type = FirewallType::HyperV;
        AddFirewallRuleAndValidateTraffic(
            blockRule, isHyperVFirewallEnabled ? FirewallTestConnectivity::Blocked : FirewallTestConnectivity::Allowed);

        // Configure hyper-v disabled
        auto conflictingHyperVDisabledCleanup = ConfigureFirewallEnabled(FirewallType::HyperV, false, c_wslVmCreatorId);
        // Add host block rule, which is expected to be NOT enforced (firewall is disabled)
        blockRule.Type = FirewallType::Host;
        AddFirewallRuleAndValidateTraffic(blockRule, FirewallTestConnectivity::Allowed);
        // Add hyper-v block rule, which is expected to be NOT enforced (firewall is disabled)
        blockRule.Type = FirewallType::HyperV;
        AddFirewallRuleAndValidateTraffic(blockRule, FirewallTestConnectivity::Allowed);
        conflictingHostEnabledCleanup.reset();
        conflictingHyperVDisabledCleanup.reset();

        // Configure conflicting policy for host and hyper-v (hyper-v policy takes precedence)
        auto conflictingHyperVEnabledCleanup = ConfigureFirewallEnabled(FirewallType::HyperV, true, c_wslVmCreatorId);
        // Add host block rule, which is expected to be enforced
        blockRule.Type = FirewallType::Host;
        AddFirewallRuleAndValidateTraffic(
            blockRule, isHyperVFirewallEnabled ? FirewallTestConnectivity::Blocked : FirewallTestConnectivity::Allowed);
        // Add hyper-v block rule, which is expected to be enforced
        blockRule.Type = FirewallType::HyperV;
        AddFirewallRuleAndValidateTraffic(
            blockRule, isHyperVFirewallEnabled ? FirewallTestConnectivity::Blocked : FirewallTestConnectivity::Allowed);
        // Configure host firewall disabled. Hyper-V firewall is still expected to be enforced, but host firewall rules will not be
        auto conflictingHostDisabledCleanup = ConfigureFirewallEnabled(FirewallType::Host, false);
        // Add host block rule, which is NOT expected to be enforced (host firewall disabled)
        blockRule.Type = FirewallType::Host;
        AddFirewallRuleAndValidateTraffic(blockRule, FirewallTestConnectivity::Allowed);
        // Add hyper-v block rule, which is expected to be enforced (hyper-v firewall still enabled)
        blockRule.Type = FirewallType::HyperV;
        AddFirewallRuleAndValidateTraffic(
            blockRule, isHyperVFirewallEnabled ? FirewallTestConnectivity::Blocked : FirewallTestConnectivity::Allowed);
    }

    WSL2_TEST_METHOD(NatFirewallRulesEnabledSetting)
    {
        HYPERV_FIREWALL_TEST_ONLY();
        WslConfigChange config(LxssGenerateTestConfig({.firewall = true}));

        ValidateInitialFirewallState(FirewallObjects::Required);
        FirewallSettingEnabledTests(true);
    }

    WSL2_TEST_METHOD(NatFirewallRulesEnabledSettingFirewallDisabled)
    {
        HYPERV_FIREWALL_TEST_ONLY();
        SKIP_TEST_UNSTABLE();
        WslConfigChange config(LxssGenerateTestConfig({.firewall = false}));

        ValidateInitialFirewallState(FirewallObjects::NotRequired);
        FirewallSettingEnabledTests(false);
    }

    /* Network Tests Helper Methods */

    static GUID QueryAdapterId()
    {
        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(
            L"readlink /sys/class/net/eth0 | grep -o -E '[[:xdigit:]]{8}(-[[:xdigit:]]{4}){3}-[[:xdigit:]]{12}'", 0);
        out.pop_back();

        const auto guid = wsl::shared::string::ToGuid(out);
        VERIFY_IS_TRUE(guid.has_value());

        return guid.value();
    }

    static void RunGns(const std::string& input, const std::optional<GUID>& adapter = {}, const std::optional<LX_MESSAGE_TYPE>& messageType = {}, int expectedErrorCode = 0)
    {
        constexpr auto InheritOnReadHandle = true;
        constexpr auto DoNotEnableInheritOnWriteHandle = false;
        SECURITY_ATTRIBUTES attributes = {sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        auto [read, write] =
            CreateSubprocessPipe(InheritOnReadHandle, DoNotEnableInheritOnWriteHandle, static_cast<DWORD>(input.size()), &attributes);

        THROW_IF_WIN32_BOOL_FALSE(WriteFile(write.get(), input.data(), static_cast<DWORD>(input.size()), nullptr, nullptr));
        write.reset();

        LogInfo("GNS Input: '%S'", input.c_str());
        const auto adapterArg =
            adapter.has_value() ? L"--adapter " + wsl::shared::string::GuidToString<wchar_t>(adapter.value()) + std::wstring(L" ") : L"";
        const auto messageTypeArg =
            messageType.has_value() ? L"--msg_type " + std::to_wstring(static_cast<int>(messageType.value())) + std::wstring(L" ") : L"";
        LxsstuLaunchWslAndCaptureOutput(L"/gns " + adapterArg + messageTypeArg, expectedErrorCode, read.get());
    }

    template <typename T>
    void RunGns(T& input, ModifyRequestType action, GuestEndpointResourceType type)
    {
        ModifyGuestEndpointSettingRequest<T> request;
        request.RequestType = action;
        request.ResourceType = type;
        request.Settings = input;

        RunGns(wsl::shared::ToJson(request), AdapterId, LxGnsMessageNotification);
    }

    template <typename T>
    void RunGns(T& input, const LX_MESSAGE_TYPE messageType)
    {
        RunGns(wsl::shared::ToJson(input), AdapterId, messageType);
    }

    template <typename T>
    void SendDeviceSettingsRequest(std::wstring targetDevice, T& input, ModifyRequestType action, GuestEndpointResourceType type)
    {
        wsl::shared::hns::ModifyGuestEndpointSettingRequest<T> request;
        request.targetDeviceName = targetDevice;
        request.RequestType = action;
        request.ResourceType = type;
        request.Settings = input;

        RunGns(request, LxGnsMessageDeviceSettingRequest);
    }

    // Convert Unix line endings (\n) to Windows line endings (\r\n) for proper console display
    static std::wstring FixLineEndings(const std::wstring& input)
    {
        std::wstring output;
        for (size_t i = 0; i < input.length(); ++i)
        {
            if (input[i] == L'\n')
            {
                output += L"\r\n";
            }
            else if (input[i] != L'\r')
            {
                output += input[i];
            }
        }

        return output;
    }

    static RoutingTableState GetRoutingTableState(std::wstring& out, std::wregex& defaultRoutePattern, std::wregex& routePattern)
    {
        RoutingTableState state;
        std::wsmatch match;

        std::wistringstream input(out);
        std::wstring line;
        while (std::getline(input, line) && !line.empty())
        {
            if (std::regex_search(line, match, defaultRoutePattern) && match.size() >= 3)
            {
                if (state.DefaultRoute.has_value())
                {
                    continue;
                }

                state.DefaultRoute = {{match.str(1), match.str(2), {}, match.size() > 4 && match[4].matched ? std::stoi(match.str(4)) : 0}};
            }
            else if (std::regex_search(line, match, routePattern) && match.size() >= 4)
            {
                state.Routes.emplace_back(Route{
                    match.str(2), match.str(3), {match.str(1)}, match.size() > 5 && match[5].matched ? std::stoi(match.str(5)) : 0});
            }
        }

        return state;
    }

    static RoutingTableState GetIpv4RoutingTableState()
    {
        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"ip route show");
        LogInfo("Ip route output:\r\n%ls", FixLineEndings(out).c_str());

        // The (?:.*(metric N))? skip tokens that precede the metric (e.g. "proto kernel",
        // "scope link");
        std::wregex defaultRoutePattern(L"default via ([0-9,.]+) dev ([a-zA-Z0-9]*)(?:.*(metric ([0-9]+)))?");
        std::wregex routePattern(L"([0-9,.,/]+) via ([0-9,.]+) dev ([a-zA-Z0-9]*)(?:.*(metric ([0-9]+)))?");

        return GetRoutingTableState(out, defaultRoutePattern, routePattern);
    }

    static void WaitForIpv6DefaultRoute()
    {
        const auto timeout = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (std::chrono::steady_clock::now() < timeout)
        {
            auto state = GetIpv6RoutingTableState();
            if (state.DefaultRoute.has_value())
            {
                return;
            }

            LogInfo("Waiting for IPv6 default route...");
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }

        VERIFY_FAIL(L"Timed out waiting for IPv6 default route");
    }

    static RoutingTableState GetIpv6RoutingTableState()
    {
        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"ip -6 route show");
        LogInfo("Ip -6 route output:\r\n%ls", FixLineEndings(out).c_str());

        RoutingTableState state;
        // The (?:.*(metric N))? skip tokens that precede the metric (e.g. "proto kernel",
        // "scope link");
        std::wregex defaultRoutePattern(L"default via ([a-f,A-F,0-9,:]+) dev ([a-zA-Z0-9]*)(?:.*(metric ([0-9]+)))?");
        std::wregex routePattern(L"([a-f,A-F,0-9,:,/]+) via ([a-f,A-F,0-9,:]+) dev ([a-zA-Z0-9]*)(?:.*(metric ([0-9]+)))?");

        return GetRoutingTableState(out, defaultRoutePattern, routePattern);
    }

    static InterfaceState GetInterfaceState(const std::wstring& name, const std::wstring& expectedWarnings = L"")
    {
        // Sample output from "ip addr show":
        // 4: eth0: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 1500 qdisc mq state UP group default qlen 1000
        // link/ether 00:12:34:56:78:9A brd ff:ff:ff:ff:ff:ff
        // inet 172.17.123.249/20 brd 172.17.127.255 scope global eth0
        // valid_lft forever preferred_lft forever
        // inet6 2001::1:2:3:4/64 scope global
        // valid_lft forever preferred_lft 0sec
        auto [out, warnings] = LxsstuLaunchWslAndCaptureOutput(L"ip addr show " + name);
        LogInfo("ip addr show output:\r\n%ls", FixLineEndings(out).c_str());

        if (expectedWarnings.empty())
        {
            VERIFY_IS_TRUE(warnings.empty());
        }
        else
        {
            if (!PathMatchSpec(warnings.c_str(), expectedWarnings.c_str()))
            {
                LogError("Warning '%ls' didn't match pattern '%ls'", warnings.c_str(), expectedWarnings.c_str());
                VERIFY_FAIL();
            }
        }

        std::wistringstream input(out);

        std::wstring line;

        InterfaceState state = {name};

        // Drop first two lines
        VERIFY_IS_TRUE(std::getline(input, line).good());
        VERIFY_IS_TRUE(std::getline(input, line).good());

        // Read the address lines
        while (std::getline(input, line).good())
        {
            std::wregex v4Pattern(L"inet ([0-9,.]+)\\/([0-9]+) brd ([0-9,.]+) scope global .*" + name);
            std::wregex v6Pattern(L"inet6 ([a-f,A-F,0-9,:]+)\\/([0-9]+) scope global");
            std::wregex v4LocalPattern(L"inet 169.254.([0-9,.]+)\\/([0-9]+) brd 169.254.255.255 scope link");
            std::wregex v6LocalPattern(L"inet6 ([a-f,A-F,0-9,:]+)\\/([0-9]+) scope link");
            std::wregex v4LoopbackPattern(L"inet 127.0.0.1/8 scope host");
            std::wregex v6LoopbackPattern(L"inet6 ::1/128 scope host");
            std::wregex deprecatedPattern(L"deprecated");

            std::wsmatch match, preferredStateMatch;
            if (std::regex_search(line, match, v4Pattern) && match.size() == 4)
            {
                bool preferred = !std::regex_search(line, preferredStateMatch, deprecatedPattern);
                state.V4Addresses.emplace_back(IpAddress{match.str(1), (uint8_t)std::stoul(match.str(2)), preferred});
            }
            else if (std::regex_search(line, match, v6Pattern) && match.size() == 3)
            {
                bool preferred = !std::regex_search(line, preferredStateMatch, deprecatedPattern);
                state.V6Addresses.emplace_back(IpAddress{match.str(1), (uint8_t)std::stoul(match.str(2)), preferred});
            }
            else if (std::regex_search(line, match, v4LocalPattern) && match.size() == 3)
            {
                LogInfo("Skipping ipv4 link local address");
            }
            else if (std::regex_search(line, match, v6LocalPattern) && match.size() == 3)
            {
                LogInfo("Skipping ipv6 link local address");
            }
            else if (std::regex_search(line, match, v4LoopbackPattern) && match.size() == 1)
            {
                LogInfo("Skipping ipv4 loopback");
            }
            else if (std::regex_search(line, match, v6LoopbackPattern) && match.size() == 1)
            {
                LogInfo("Skipping ipv6 loopback");
            }
            else
            {
                LogInfo("Ip addr output:\r\n%ls", FixLineEndings(out).c_str());
                LogInfo("Current line: \"%ls\"", line.c_str());
                VERIFY_FAIL(L"Failed to extract interface state");
            }

            // Skip the lifetimes line
            VERIFY_IS_TRUE(std::getline(input, line).good());
        }

        out = LxsstuLaunchWslAndCaptureOutput(L"cat /sys/class/net/" + name + L"/operstate").first;
        state.Up = false;
        if (out == L"up\n")
        {
            state.Up = true;
        }
        else if ((out != L"down\n") && ((name.substr(0, 4).compare(L"wlan") != 0) && (name != L"lo")))
        {
            LogInfo("Unexpected operstate: '%s'", out.c_str());
            VERIFY_FAIL();
        }

        out = LxsstuLaunchWslAndCaptureOutput(L"cat /sys/class/net/" + name + L"/mtu").first;
        state.Mtu = std::stoi(out);

        auto routingTableState = GetIpv4RoutingTableState();
        if (routingTableState.DefaultRoute.has_value())
        {
            state.Gateway = routingTableState.DefaultRoute->Via;
        }

        auto v6RoutingTableState = GetIpv6RoutingTableState();
        if (v6RoutingTableState.DefaultRoute.has_value())
        {
            state.V6Gateway = v6RoutingTableState.DefaultRoute->Via;
        }

        return state;
    }

    static std::vector<InterfaceState> GetAllInterfaceStates()
    {
        // Result output is a list of interface names with newline as the delimiter
        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"ip -brief link show | awk -F '[@ ]' '{print $1}'");
        LogInfo("parsed ip link output:\r\n%ls", FixLineEndings(out).c_str());

        std::wistringstream input(out);

        std::vector<InterfaceState> interfaceStates;
        std::wstring line;

        while (std::getline(input, line).good())
        {
            interfaceStates.push_back(GetInterfaceState(line));
        }

        return interfaceStates;
    }

    void TestCase(const std::vector<InterfaceState>& interfaceStates)
    {
        for (const auto& state : interfaceStates)
        {
            if (state.Rename)
            {
                wsl::shared::hns::HNSEndpoint endpoint;
                endpoint.ID = AdapterId;
                endpoint.PortFriendlyName = state.Name;
                RunGns(wsl::shared::ToJson(endpoint));
            }

            // Remove existing addresses not in goal state
            auto currentInterfaceState = GetInterfaceState(state.Name);
            for (auto it = currentInterfaceState.V4Addresses.begin(); it != currentInterfaceState.V4Addresses.end(); ++it)
            {
                if (std::find(state.V4Addresses.begin(), state.V4Addresses.end(), *it) == state.V4Addresses.end())
                {
                    wsl::shared::hns::IPAddress address;
                    address.Address = it->Address;
                    address.OnLinkPrefixLength = it->PrefixLength;
                    address.Family = AF_INET;
                    SendDeviceSettingsRequest(state.Name, address, ModifyRequestType::Remove, GuestEndpointResourceType::IPAddress);
                }
            }

            for (auto it = currentInterfaceState.V6Addresses.begin(); it != currentInterfaceState.V6Addresses.end(); ++it)
            {
                if (std::find(state.V4Addresses.begin(), state.V4Addresses.end(), *it) == state.V4Addresses.end())
                {
                    wsl::shared::hns::IPAddress address;
                    address.Address = it->Address;
                    address.OnLinkPrefixLength = it->PrefixLength;
                    address.Family = AF_INET6;
                    SendDeviceSettingsRequest(state.Name, address, ModifyRequestType::Remove, GuestEndpointResourceType::IPAddress);
                }
            }

            // Add or update addresses
            for (auto it = state.V4Addresses.begin(); it != state.V4Addresses.end(); ++it)
            {
                wsl::shared::hns::IPAddress address;
                address.Address = it->Address;
                address.OnLinkPrefixLength = it->PrefixLength;
                address.Family = AF_INET;
                address.PreferredLifetime = 0xFFFFFFFF;
                bool updateAddress =
                    (std::find(currentInterfaceState.V4Addresses.begin(), currentInterfaceState.V4Addresses.end(), *it) !=
                     currentInterfaceState.V4Addresses.end());
                SendDeviceSettingsRequest(
                    state.Name, address, updateAddress ? ModifyRequestType::Update : ModifyRequestType::Add, GuestEndpointResourceType::IPAddress);

                Route prefixRoute{LX_INIT_UNSPECIFIED_ADDRESS, L"eth0", it->GetPrefix()};
                if (!RouteExists(prefixRoute))
                {
                    // Add the prefix route for the newly added/updated address
                    wsl::shared::hns::Route route;
                    route.NextHop = prefixRoute.Via;
                    route.DestinationPrefix = prefixRoute.Prefix.value();
                    route.Family = AF_INET;
                    SendDeviceSettingsRequest(state.Name, route, ModifyRequestType::Add, GuestEndpointResourceType::Route);
                }
            }

            for (auto it = state.V6Addresses.begin(); it != state.V6Addresses.end(); ++it)
            {
                wsl::shared::hns::IPAddress address;
                address.Address = it->Address;
                address.OnLinkPrefixLength = it->PrefixLength;
                address.Family = AF_INET6;
                address.PreferredLifetime = 0xFFFFFFFF;
                bool updateAddress =
                    (std::find(currentInterfaceState.V6Addresses.begin(), currentInterfaceState.V6Addresses.end(), *it) !=
                     currentInterfaceState.V6Addresses.end());
                SendDeviceSettingsRequest(
                    state.Name, address, updateAddress ? ModifyRequestType::Update : ModifyRequestType::Add, GuestEndpointResourceType::IPAddress);

                Route prefixRoute{LX_INIT_UNSPECIFIED_V6_ADDRESS, L"eth0", it->GetPrefix()};
                if (!RouteExists(prefixRoute))
                {
                    // Add the prefix route for the newly added/updated address
                    wsl::shared::hns::Route route;
                    route.NextHop = prefixRoute.Via;
                    route.DestinationPrefix = prefixRoute.Prefix.value();
                    route.Family = AF_INET6;
                    SendDeviceSettingsRequest(state.Name, route, ModifyRequestType::Add, GuestEndpointResourceType::Route);
                }
            }

            if (state.Gateway.has_value())
            {
                // Gateway is part of the default route's identity, so a change is applied as remove + add.
                if (currentInterfaceState.Gateway.has_value() && currentInterfaceState.Gateway != state.Gateway)
                {
                    wsl::shared::hns::Route oldRoute;
                    oldRoute.NextHop = currentInterfaceState.Gateway.value();
                    oldRoute.DestinationPrefix = LX_INIT_DEFAULT_ROUTE_PREFIX;
                    oldRoute.Family = AF_INET;
                    SendDeviceSettingsRequest(state.Name, oldRoute, ModifyRequestType::Remove, GuestEndpointResourceType::Route);
                }

                wsl::shared::hns::Route route;
                route.NextHop = state.Gateway.value();
                route.DestinationPrefix = LX_INIT_DEFAULT_ROUTE_PREFIX;
                route.Family = AF_INET;
                SendDeviceSettingsRequest(state.Name, route, ModifyRequestType::Add, GuestEndpointResourceType::Route);
            }

            if (state.V6Gateway.has_value())
            {
                // Gateway is part of the default route's identity, so a change is applied as remove + add.
                if (currentInterfaceState.V6Gateway.has_value() && currentInterfaceState.V6Gateway != state.V6Gateway)
                {
                    wsl::shared::hns::Route oldRoute;
                    oldRoute.NextHop = currentInterfaceState.V6Gateway.value();
                    oldRoute.DestinationPrefix = LX_INIT_DEFAULT_ROUTE_V6_PREFIX;
                    oldRoute.Family = AF_INET6;
                    SendDeviceSettingsRequest(state.Name, oldRoute, ModifyRequestType::Remove, GuestEndpointResourceType::Route);
                }

                wsl::shared::hns::Route route;
                route.NextHop = state.V6Gateway.value();
                route.DestinationPrefix = LX_INIT_DEFAULT_ROUTE_V6_PREFIX;
                route.Family = AF_INET6;
                SendDeviceSettingsRequest(state.Name, route, ModifyRequestType::Add, GuestEndpointResourceType::Route);
            }
        }

        // Validate that the addresses and routes are in the final goal state
        const auto& expectedInterfaceState = interfaceStates.back();

        auto interfaceState = GetInterfaceState(expectedInterfaceState.Name);
        for (auto it = expectedInterfaceState.V4Addresses.begin(); it != expectedInterfaceState.V4Addresses.end(); ++it)
        {
            VERIFY_IS_TRUE(
                std::find(interfaceState.V4Addresses.begin(), interfaceState.V4Addresses.end(), *it) != interfaceState.V4Addresses.end());
        }

        if (expectedInterfaceState.Gateway.has_value())
        {
            VERIFY_ARE_EQUAL(expectedInterfaceState.Gateway, interfaceState.Gateway);
        }

        for (auto it = expectedInterfaceState.V6Addresses.begin(); it != expectedInterfaceState.V6Addresses.end(); ++it)
        {
            VERIFY_IS_TRUE(
                std::find(interfaceState.V6Addresses.begin(), interfaceState.V6Addresses.end(), *it) != interfaceState.V6Addresses.end());
        }

        if (expectedInterfaceState.V6Gateway.has_value())
        {
            VERIFY_ARE_EQUAL(expectedInterfaceState.V6Gateway, interfaceState.V6Gateway);
        }
    }

    static bool RouteExists(const Route& route)
    {
        auto v4State = GetIpv4RoutingTableState();
        if (std::find(v4State.Routes.begin(), v4State.Routes.end(), route) != v4State.Routes.end())
        {
            return true;
        }

        auto v6State = GetIpv6RoutingTableState();
        return std::find(v6State.Routes.begin(), v6State.Routes.end(), route) != v6State.Routes.end();
    }

    // Reads from the file until the substring is found, a timeout is reached, or ReadFile returns an error
    // Returns true on success, false otherwise
    static bool FindSubstring(wil::unique_handle& file, const std::string& substr, std::string& output)
    {
        char buffer[256];
        DWORD bytesRead;
        const wil::unique_handle readFileThread(OpenThread(THREAD_ALL_ACCESS, false, GetCurrentThreadId()));
        VERIFY_IS_NOT_NULL(readFileThread.get());
        const wil::unique_handle event(CreateEvent(nullptr, FALSE, FALSE, nullptr));
        VERIFY_ARE_NOT_EQUAL(event.get(), INVALID_HANDLE_VALUE);

        // ReadFile will block, so cancel the syscall if it is taking too long
        const auto watchdogThread = std::async(std::launch::async, [&] {
            if (WaitForSingleObject(event.get(), 30000) == WAIT_TIMEOUT)
            {
                LogInfo("Canceling synchronous IO", GetTickCount());
                CancelSynchronousIo(readFileThread.get());
            }
        });

        do
        {
            if (!ReadFile(file.get(), buffer, sizeof(buffer) - 1, &bytesRead, nullptr))
            {
                LogInfo("ReadFile failed with %d", GetLastError());
                break;
            }

            buffer[bytesRead] = '\0';
            output += std::string(buffer);

            if (output.find(substr) != std::string::npos)
            {
                break;
            }
        } while (true);

        SetEvent(event.get());
        watchdogThread.wait();

        // Convert narrow string output to wide string for logging, and fix line endings
        std::wstring wideOutput;
        wideOutput.reserve(output.length());
        for (char c : output)
        {
            if (c == '\n')
            {
                wideOutput += L'\r';
                wideOutput += L'\n';
            }
            else if (c != '\r')
            {
                wideOutput += static_cast<wchar_t>(static_cast<unsigned char>(c));
            }
        }
        LogInfo("output=\r\n%ls", wideOutput.c_str());

        return (output.find(substr) != std::string::npos);
    }

    static std::wstring CreateSocatString(const SOCKADDR_INET& si, int protocol, bool listen)
    {
        return std::wstring(((protocol == IPPROTO_TCP) ? L"TCP" : L"UDP")) + std::wstring(((si.si_family == AF_INET) ? L"4" : L"6")) +
               std::wstring(L"-") + std::wstring((listen) ? L"LISTEN:" : ((IPPROTO_TCP) ? L"CONNECT:" : L"SENDTO:")) +
               std::wstring(
                   (listen) ? std::to_wstring(ntohs(SS_PORT(&si))) + std::wstring(L",bind=") +
                                  wsl::windows::common::string::SockAddrInetToWstring(si)
                            : wsl::windows::common::string::SockAddrInetToWstring(si) + std::wstring(L":") +
                                  std::to_wstring(ntohs(SS_PORT(&si))));
    }

    struct GuestListener
    {
        GuestListener(const SOCKADDR_INET& addr, int protocol)
        {
            THROW_IF_WIN32_BOOL_FALSE(CreatePipe(&readPipe, &writePipe, nullptr, 0));
            THROW_IF_WIN32_BOOL_FALSE(SetHandleInformation(writePipe.get(), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT));

            const auto wslCmd = L"socat -dd " + CreateSocatString(addr, protocol, true) + L" STDOUT";
            auto cmd = LxssGenerateWslCommandLine(wslCmd.data());

            process = unique_kill_process(LxsstuStartProcess(cmd.data(), nullptr, nullptr, writePipe.get()));
            writePipe.reset();

            std::string output;
            THROW_HR_IF(E_FAIL, !NetworkTests::FindSubstring(readPipe, "listening on", output));
        }

        // Start a listener in a different network namespace
        GuestListener(const SOCKADDR_INET& addr, int protocol, const std::wstring& namespaceName)
        {
            THROW_IF_WIN32_BOOL_FALSE(CreatePipe(&readPipe, &writePipe, nullptr, 0));
            THROW_IF_WIN32_BOOL_FALSE(SetHandleInformation(writePipe.get(), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT));

            const auto wslCmd =
                L"ip netns exec " + namespaceName + L" socat -dd " + CreateSocatString(addr, protocol, true) + L" STDOUT";
            auto cmd = LxssGenerateWslCommandLine(wslCmd.data());

            process = unique_kill_process(LxsstuStartProcess(cmd.data(), nullptr, nullptr, writePipe.get()));
            writePipe.reset();

            std::string output;
            THROW_HR_IF(E_FAIL, !NetworkTests::FindSubstring(readPipe, "listening on", output));
        }

        void AcceptConnection()
        {
            std::string output;
            VERIFY_IS_TRUE(NetworkTests::FindSubstring(readPipe, "starting data transfer loop", output));
        }

        wil::unique_handle dmesgFile;
        unique_kill_process dmesg;
        unique_kill_process process;
        wil::unique_handle readPipe;
        wil::unique_handle writePipe;
    };

    struct GuestClient
    {
        GuestClient(const SOCKADDR_INET& addr, int protocol) : GuestClient(CreateSocatString(addr, protocol, false))
        {
        }

        GuestClient(const std::wstring& socatString, FirewallTestConnectivity expectedSuccess = FirewallTestConnectivity::Allowed)
        {
            const auto expectSuccess = expectedSuccess == FirewallTestConnectivity::Allowed;
            const auto wslCmd = L"echo A | socat -dd " + socatString + L" STDIN";
            auto cmd = LxssGenerateWslCommandLine(wslCmd.data());
            const auto* connectionString = expectSuccess ? "starting data transfer loop" : "Connection timed out";
            bool valueFound = false;
            for (int i = 0; i < 3; ++i)
            {
                wil::unique_handle readPipe;
                wil::unique_handle writePipe;
                THROW_IF_WIN32_BOOL_FALSE(CreatePipe(&readPipe, &writePipe, nullptr, 0));
                THROW_IF_WIN32_BOOL_FALSE(SetHandleInformation(writePipe.get(), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT));

                unique_kill_process process = unique_kill_process(LxsstuStartProcess(cmd.data(), nullptr, nullptr, writePipe.get()));
                writePipe.reset();

                std::string output;
                valueFound = FindSubstring(readPipe, connectionString, output);

                if (expectSuccess && !valueFound && (output.find("Temporary failure") != std::string::npos))
                {
                    LogWarning("Temporary failure - retrying up to 3 times");
                    continue;
                }

                break;
            }

            VERIFY_IS_TRUE(valueFound, (expectSuccess) ? "Verifying connection succeeded" : "Verifying connection failed");
        }
    };

    static std::wstring GetGelNicDeviceName()
    {
        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"ip route get from 127.0.0.1 127.0.0.1 | awk 'FNR <= 1 {print $7}'");
        out.pop_back();
        return out;
    }

    static DWORD GetBestInterfaceIndex(ADDRESS_FAMILY family)
    {
        DWORD bestIndex = 0;
        if (family == AF_INET)
        {
            SOCKADDR_IN dest{};
            dest.sin_family = AF_INET;
            InetPtonW(AF_INET, L"8.8.8.8", &dest.sin_addr);
            VERIFY_ARE_EQUAL(NO_ERROR, GetBestInterfaceEx(reinterpret_cast<SOCKADDR*>(&dest), &bestIndex));
        }
        else
        {
            SOCKADDR_IN6 dest{};
            dest.sin6_family = AF_INET6;
            InetPtonW(AF_INET6, L"2001:4860:4860::8888", &dest.sin6_addr);
            VERIFY_ARE_EQUAL(NO_ERROR, GetBestInterfaceEx(reinterpret_cast<SOCKADDR*>(&dest), &bestIndex));
        }

        return bestIndex;
    }

    static bool HostHasInternetConnectivity(ADDRESS_FAMILY family)
    {
        using ABI::Windows::Foundation::Collections::IVectorView;
        using ABI::Windows::Networking::Connectivity::ConnectionProfile;
        using ABI::Windows::Networking::Connectivity::INetworkAdapter;
        using ABI::Windows::Networking::Connectivity::INetworkInformationStatics;
        using ABI::Windows::Networking::Connectivity::NetworkConnectivityLevel;

        // Get adapter addresses info.
        const auto adapterAddresses = GetAdapterAddresses(family);

        // Get connection profile info.
        const auto roInit = wil::RoInitialize();
        const auto networkInformationStatics =
            wil::GetActivationFactory<INetworkInformationStatics>(RuntimeClass_Windows_Networking_Connectivity_NetworkInformation);
        THROW_HR_IF_NULL_MSG(E_OUTOFMEMORY, networkInformationStatics.get(), "null INetworkInformationStatics");
        wil::com_ptr<IVectorView<ConnectionProfile*>> connectionList;
        THROW_IF_FAILED(networkInformationStatics->GetConnectionProfiles(&connectionList));

        // If we find a connection profile marked as having internet access and the associated
        // adapter has a <family> unicast address and a <family> default gateway, then conclude the
        // host has <family> internet connectivity.
        for (const auto& connectionProfile : wil::get_range(connectionList.get()))
        {
            NetworkConnectivityLevel connectivityLevel{};
            CONTINUE_IF_FAILED(connectionProfile->GetNetworkConnectivityLevel(&connectivityLevel));
            if (connectivityLevel != NetworkConnectivityLevel::NetworkConnectivityLevel_InternetAccess)
            {
                continue;
            }

            wil::com_ptr<INetworkAdapter> networkAdapter;
            CONTINUE_IF_FAILED(connectionProfile->get_NetworkAdapter(&networkAdapter));

            GUID interfaceGuid{};
            CONTINUE_IF_FAILED(networkAdapter->get_NetworkAdapterId(&interfaceGuid));

            NET_LUID interfaceLuid{};
            CONTINUE_IF_FAILED_WIN32(ConvertInterfaceGuidToLuid(&interfaceGuid, &interfaceLuid));

            for (auto* adapter = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(adapterAddresses.data()); adapter != nullptr;
                 adapter = adapter->Next)
            {
                if (interfaceLuid.Value == adapter->Luid.Value && adapter->FirstUnicastAddress != nullptr && adapter->FirstGatewayAddress != nullptr)
                {
                    return true;
                }
            }
        }

        return false;
    }

    static bool HostHasIpv6DnsServers()
    {
        ULONG bufferSize = 0;
        constexpr ULONG flags = GAA_FLAG_SKIP_FRIENDLY_NAME | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_INCLUDE_GATEWAYS;
        std::vector<BYTE> buffer;
        ULONG result = GetAdaptersAddresses(AF_INET6, flags, nullptr, nullptr, &bufferSize);
        while (result == ERROR_BUFFER_OVERFLOW)
        {
            buffer.resize(bufferSize);
            result = GetAdaptersAddresses(AF_INET6, flags, nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()), &bufferSize);
        }

        if (result != NO_ERROR)
        {
            return false;
        }

        DWORD bestIndex = 0;
        SOCKADDR_IN6 dest{};
        dest.sin6_family = AF_INET6;
        InetPtonW(AF_INET6, L"2001:4860:4860::8888", &dest.sin6_addr);

        if (GetBestInterfaceEx(reinterpret_cast<SOCKADDR*>(&dest), &bestIndex) != NO_ERROR)
        {
            return false;
        }

        for (auto* adapter = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data()); adapter != nullptr; adapter = adapter->Next)
        {
            if (adapter->IfIndex != bestIndex)
            {
                continue;
            }

            for (auto* dns = adapter->FirstDnsServerAddress; dns != nullptr; dns = dns->Next)
            {
                if (dns->Address.lpSockaddr->sa_family == AF_INET6)
                {
                    return true;
                }
            }
        }

        return false;
    }

    static std::vector<BYTE> GetAdapterAddresses(ADDRESS_FAMILY family)
    {
        constexpr ULONG flags =
            (GAA_FLAG_SKIP_FRIENDLY_NAME | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS);
        ULONG bufferSize = 0;
        std::vector<BYTE> buffer;
        ULONG result = GetAdaptersAddresses(family, flags, nullptr, nullptr, &bufferSize);
        while (result == ERROR_BUFFER_OVERFLOW)
        {
            buffer.resize(bufferSize);
            result = GetAdaptersAddresses(family, flags, nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()), &bufferSize);
        }

        VERIFY_WIN32_SUCCEEDED(result);

        return buffer;
    }

    static void WaitForNATStateInLinux()
    {
        Stopwatch<std::chrono::seconds> Watchdog(std::chrono::seconds(30));

        // NAT only supports IPv4 connectivity
        // wait for the host to have v4 connectivity
        do
        {
            if (HostHasInternetConnectivity(AF_INET))
            {
                break;
            }

            LogInfo("Waiting for Windows network connectivity...");
        } while (Sleep(1000), !Watchdog.IsExpired());
        VERIFY_IS_FALSE(Watchdog.IsExpired());

        // reset the watchdog
        Watchdog = Stopwatch{std::chrono::seconds(30)};

        do
        {
            // Count how many interfaces have v4 connectivity, as defined by having a gateway and at least 1 preferred address.
            int interfacesWithV4Connectivity = 0;

            // Get all interface info from the VM.
            for (const auto& i : GetAllInterfaceStates())
            {
                if (i.Gateway.has_value())
                {
                    for (const auto& j : i.V4Addresses)
                    {
                        if (j.Preferred)
                        {
                            interfacesWithV4Connectivity++;
                            break;
                        }
                    }
                }
            }

            // Consider mirroring to be complete if we have the same v4 connectivity in the VM as the host.
            if (interfacesWithV4Connectivity > 0)
            {
                break;
            }

            LogInfo("Waiting for NAT state...");
        } while (Sleep(1000), !Watchdog.IsExpired());
        VERIFY_IS_FALSE(Watchdog.IsExpired());
    }

    WSL2_TEST_METHOD(ConnectivityCheckTestNATDefaultSuccess)
    {
        WslConfigChange config(LxssGenerateTestConfig());
        WaitForNATStateInLinux();

        const auto coInit = wil::CoInitializeEx();
        const wil::com_ptr<INetworkListManager> networkListManager = wil::CoCreateInstance<NetworkListManager, INetworkListManager>();
        VERIFY_IS_NOT_NULL(networkListManager.get());
        NLM_CONNECTIVITY hostConnectivity{};
        VERIFY_SUCCEEDED(networkListManager->GetConnectivity(&hostConnectivity));

        // Windows
        const wsl::shared::conncheck::ConnCheckResult hostResult =
            wsl::shared::conncheck::CheckConnection("www.msftconnecttest.com", "ipv6.msftconnecttest.com", "80");

        if (hostConnectivity & NLM_CONNECTIVITY_IPV4_INTERNET)
        {
            VERIFY_ARE_EQUAL(wsl::shared::conncheck::ConnCheckStatus::Success, hostResult.Ipv4Status);
        }
        else
        {
            // one of the 2 expected runtime failures
            VERIFY_IS_TRUE(
                hostResult.Ipv4Status == wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo ||
                hostResult.Ipv4Status == wsl::shared::conncheck::ConnCheckStatus::FailureSocketConnect);
        }
        if (hostConnectivity & NLM_CONNECTIVITY_IPV6_INTERNET)
        {
            VERIFY_ARE_EQUAL(wsl::shared::conncheck::ConnCheckStatus::Success, hostResult.Ipv4Status);
        }
        else
        {
            // one of the 2 expected runtime failures (sometimes v6 name resolution will fail, depending on the configuration)
            VERIFY_IS_TRUE(
                hostResult.Ipv6Status == wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo ||
                hostResult.Ipv6Status == wsl::shared::conncheck::ConnCheckStatus::FailureSocketConnect);
        }

        // www.msftconnecttest.com will always fail IPv6 name resolution - it doesn't have any AAAA records registered for it
        const int expectedErrorCode = static_cast<int>(hostResult.Ipv4Status) |
                                      (static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo) << 16);
        LogInfo("RunGns(www.msftconnecttest.com, 0x%x)", expectedErrorCode);
        // TODO: pass 'expectedErrorCode' instead of 1, once the pipeline is fixed from running Init back to wsl.exe
        // it returns 1 (static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::Success)
        // as that's the lowest 16 bit value (unknown where the upper 16 bits are trimmed)
        // if ManualConnectivityValidation is set true, one can confirm from the stdout captured that the correct result was determined and returned by init.
        constexpr auto testErrorCode =
            ManualConnectivityValidation ? expectedErrorCode : static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::Success);
        RunGns("www.msftconnecttest.com", AdapterId, LxGnsMessageConnectTestRequest, testErrorCode);
    }

    WSL2_TEST_METHOD(ConnectivityCheckTestNATNameResolutionFailure)
    {
        WslConfigChange config(LxssGenerateTestConfig());
        WaitForNATStateInLinux();

        // Windows
        const wsl::shared::conncheck::ConnCheckResult result =
            wsl::shared::conncheck::CheckConnection("asdlkfadsf.bbcxzncvb", nullptr, "80");

        VERIFY_ARE_EQUAL(wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo, result.Ipv4Status);
        VERIFY_ARE_EQUAL(wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo, result.Ipv6Status);

        constexpr int expectedErrorCode = static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo) |
                                          (static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo) << 16);
        LogInfo("RunGns(asdlkfadsf.bbcxzncvb, 0x%x)", expectedErrorCode);
        // TODO: pass 'expectedErrorCode' instead of 1, once the pipeline is fixed from running Init back to wsl.exe
        // it returns 2 (static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo))
        // as that's the lowest 16 bit value (unknown where the upper 16 bits are trimmed)
        // if temporarily change this back to expectedErrorCode, one can confirm from the stdout captured that the correct result was determined and returned by init.
        constexpr auto testErrorCode = ManualConnectivityValidation
                                           ? expectedErrorCode
                                           : static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo);
        RunGns("asdlkfadsf.bbcxzncvb", AdapterId, LxGnsMessageConnectTestRequest, testErrorCode);
    }

    WSL2_TEST_METHOD(ConnectivityCheckTestNATNameResolvesButConnectivityFails)
    {
        WslConfigChange config(LxssGenerateTestConfig());
        WaitForNATStateInLinux();

        const auto* ncsiDnsOnlyName = "dns.msftncsi.com";
        // v4 and v6 should succeed to resolve the name, but fail to connect,
        // as this NCSI name is registered in global DNS, but there's not HTTP endpoint for it

        // Windows
        const wsl::shared::conncheck::ConnCheckResult result =
            wsl::shared::conncheck::CheckConnection(ncsiDnsOnlyName, nullptr, "80");

        VERIFY_ARE_EQUAL(wsl::shared::conncheck::ConnCheckStatus::FailureSocketConnect, result.Ipv4Status);
        // v6 name resolution might fail, depending on the configuration
        VERIFY_IS_TRUE(
            (wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo == result.Ipv6Status) ||
            (wsl::shared::conncheck::ConnCheckStatus::FailureSocketConnect == result.Ipv6Status));

        constexpr int expectedErrorCode = static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureSocketConnect) |
                                          (static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureSocketConnect) << 16);
        LogInfo("RunGns(%hs, 0x%x)", ncsiDnsOnlyName, expectedErrorCode);
        // TODO: pass 'expectedErrorCode' instead of 1, once the pipeline is fixed from running Init back to wsl.exe
        // it returns 4 (static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureSocketConnect))
        // as that's the lowest 16 bit value (unknown where the upper 16 bits are trimmed)
        // if ManualConnectivityValidation is set true, one can confirm from the stdout captured that the correct result was determined and returned by init.
        constexpr auto testErrorCode = ManualConnectivityValidation
                                           ? expectedErrorCode
                                           : static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureSocketConnect);
        RunGns(ncsiDnsOnlyName, AdapterId, LxGnsMessageConnectTestRequest, testErrorCode);
    }

    TEST_METHOD(HttpProxyTracksChangesWithoutNetworkingMode)
    {
        WINHTTP_PROXY_TEST_ONLY();
        VERIFY_SUCCEEDED(HttpProxyStateTracker::s_LoadWinHttpProxyMethods());

        ScopedWindowsProxySettings originalSettings;
        SetHttpProxySettings(c_httpProxyLocalhostv4, L"", L"", true);

        wil::unique_handle userToken;
        VERIFY_WIN32_BOOL_SUCCEEDED(OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &userToken));
        HttpProxyStateTracker tracker(10000, userToken.get());

        const auto verifyProxy = [&](const std::string& expectedProxy) {
            std::optional<HttpProxySettings> settings;
            Stopwatch<std::chrono::seconds> watchdog(std::chrono::seconds(30));
            do
            {
                settings = tracker.WaitForInitialProxySettings();
                if (settings && settings->Proxy == expectedProxy && settings->SecureProxy == expectedProxy)
                {
                    break;
                }
            } while (Sleep(100), !watchdog.IsExpired());

            VERIFY_IS_TRUE(settings.has_value());
            VERIFY_ARE_EQUAL(expectedProxy, settings->Proxy);
            VERIFY_ARE_EQUAL(expectedProxy, settings->SecureProxy);
        };

        verifyProxy(wsl::shared::string::WideToMultiByte(c_httpProxyLocalhostv4));

        SetHttpProxySettings(c_httpProxyString2, L"", L"", true);
        verifyProxy(wsl::shared::string::WideToMultiByte(c_httpProxyString2));

        ClearHttpProxySettings(true);
        verifyProxy("");
    }

    TEST_METHOD(HttpProxyRestoredAfterNatFallback)
    {
        WINHTTP_PROXY_TEST_ONLY();
        VERIFY_SUCCEEDED(HttpProxyStateTracker::s_LoadWinHttpProxyMethods());

        auto restoreProxySettings = wil::scope_exit([&] { ClearHttpProxySettings(true); });
        SetHttpProxySettings(c_httpProxyLocalhostv4, c_httpProxyBypassString, L"", true);

        wil::unique_handle userToken;
        VERIFY_WIN32_BOOL_SUCCEEDED(OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &userToken));
        HttpProxyStateTracker tracker(10000, userToken.get(), wsl::core::NetworkingMode::Nat, true);

        auto settings = tracker.WaitForInitialProxySettings();
        VERIFY_IS_TRUE(settings.has_value());
        VERIFY_IS_TRUE(settings->Proxy.empty());
        VERIFY_IS_TRUE(settings->SecureProxy.empty());
        VERIFY_IS_TRUE(settings->ProxyBypasses.empty());
        VERIFY_IS_TRUE(settings->ProxyBypassesComma.empty());
        VERIFY_IS_TRUE(settings->UnsupportedProxyDropReason == UnsupportedProxyReason::LoopbackNotSupported);

        tracker.ConfigureNetworkingMode(wsl::core::NetworkingMode::Consomme, true);

        settings = tracker.WaitForInitialProxySettings();
        const auto expectedProxy = wsl::shared::string::WideToMultiByte(c_httpProxyLocalhostv4);
        const auto expectedBypass = wsl::shared::string::WideToMultiByte(c_httpProxyBypassString);
        VERIFY_IS_TRUE(settings.has_value());
        VERIFY_ARE_EQUAL(expectedProxy, settings->Proxy);
        VERIFY_ARE_EQUAL(expectedProxy, settings->SecureProxy);
        VERIFY_ARE_EQUAL(size_t{1}, settings->ProxyBypasses.size());
        VERIFY_ARE_EQUAL(expectedBypass, settings->ProxyBypasses.front());
        VERIFY_ARE_EQUAL(expectedBypass, settings->ProxyBypassesComma);
        VERIFY_IS_TRUE(settings->UnsupportedProxyDropReason == UnsupportedProxyReason::Supported);
    }

private:
    static std::vector<gsl::byte> MakeBytes(std::initializer_list<uint8_t> values)
    {
        std::vector<gsl::byte> bytes;
        bytes.reserve(values.size());
        for (const uint8_t value : values)
        {
            bytes.push_back(static_cast<gsl::byte>(value));
        }

        return bytes;
    }

    static std::vector<gsl::byte> WrapTcpDnsMessage(const std::vector<gsl::byte>& dnsMessage)
    {
        std::vector<gsl::byte> framed;
        framed.reserve(2 + dnsMessage.size());
        framed.push_back(static_cast<gsl::byte>((dnsMessage.size() >> 8) & 0xFF));
        framed.push_back(static_cast<gsl::byte>(dnsMessage.size() & 0xFF));
        framed.insert(framed.end(), dnsMessage.begin(), dnsMessage.end());
        return framed;
    }
};

class GnsCallbackResultTests
{
    WSL_TEST_CLASS(GnsCallbackResultTests)

    TEST_METHOD(GnsCallbackSuccessfulTransportAndLinuxResultSucceeds)
    {
        VERIFY_SUCCEEDED(wsl::core::networking::GetGnsCallbackResult(LxGnsMessageDeviceSettingRequest, S_OK, 0));
    }

    TEST_METHOD(GnsCallbackSuccessfulTransportAndLinuxFailureFails)
    {
        VERIFY_ARE_EQUAL(E_FAIL, wsl::core::networking::GetGnsCallbackResult(LxGnsMessageDeviceSettingRequest, S_OK, -1));
    }

    TEST_METHOD(GnsCallbackTransportFailureFails)
    {
        VERIFY_ARE_EQUAL(E_ABORT, wsl::core::networking::GetGnsCallbackResult(LxGnsMessageDeviceSettingRequest, E_ABORT, 0));
    }

    TEST_METHOD(GnsCallbackConnectTestBusinessResultSucceeds)
    {
        VERIFY_SUCCEEDED(wsl::core::networking::GetGnsCallbackResult(LxGnsMessageConnectTestRequest, S_OK, -1));
    }

    TEST_METHOD(GnsCallbackConnectTestTransportFailureFails)
    {
        VERIFY_ARE_EQUAL(E_ABORT, wsl::core::networking::GetGnsCallbackResult(LxGnsMessageConnectTestRequest, E_ABORT, -1));
    }
};

class MirroredTests
{
    WSL_TEST_CLASS(MirroredTests)

    std::optional<WslConfigChange> m_config;
    GUID AdapterId;

    TEST_CLASS_SETUP(TestClassSetup)
    {
        VERIFY_ARE_EQUAL(LxsstuInitialize(false), TRUE);

        if (LxsstuVmMode() && !IsMirroredNetworkingSupported())
        {
            LogSkipped("Mirrored networking not supported on this OS. Skipping test class...");
            return true;
        }

        // Build the Linux unit tests used by the port tracking tests.
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(LXSST_TESTS_INSTALL_COMMAND_LINE), (DWORD)0);

        if (LxsstuVmMode())
        {
            m_config.emplace(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));

            AdapterId = NetworkTests::QueryAdapterId();
            VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ln -f -s /init /gns"), (DWORD)0);
        }

        return true;
    }

    TEST_CLASS_CLEANUP(TestClassCleanup)
    {
        m_config.reset();

        VERIFY_NO_THROW(LxsstuUninitialize(false));

        return true;
    }

    WSL2_TEST_METHOD(MirroredRepairRejectsActiveWsl2)
    {
        MIRRORED_NETWORKING_TEST_ONLY();
        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WslKeepAlive workload(nullptr, LXSS_DISTRO_NAME_TEST_L);
        WaitForMirroredStateInLinux();
        VERIFY_IS_TRUE(wsl::windows::common::install::IsServiceBusy());

        const auto maintenance = OpenNetworkMaintenance();
        const auto before = GetNetworkInventory();
        VERIFY_IS_TRUE(std::ranges::any_of(before, [](const auto& entry) {
            const auto& [id, endpoints] = entry;
            const auto network = wsl::core::networking::OpenNetwork(id);
            const auto properties = wsl::core::networking::QueryNetworkProperties(network.get());
            return !endpoints.empty() && wsl::windows::common::networkrepair::IsRepairTarget(properties.first);
        }));

        ULONG removed = 1;
        HRESULT operationResult = E_UNEXPECTED;
        VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_BUSY), maintenance->ResetMirroredNetworks(&removed, &operationResult));
        VERIFY_ARE_EQUAL(0UL, removed);
        VERIFY_IS_TRUE(before == GetNetworkInventory());
        VERIFY_IS_TRUE(wsl::windows::common::install::IsServiceBusy());
    }

    WSL2_TEST_METHOD(DnsTunneling)
    {
        DNS_TUNNELING_TEST_ONLY();
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored, .dnsTunneling = true}));
        WaitForMirroredStateInLinux();

        NetworkTests::VerifyDnsTunneling(c_dnsTunnelingDefaultIp);
    }

    WSL2_TEST_METHOD(DnsTunnelingWithSpecificIp)
    {
        DNS_TUNNELING_TEST_ONLY();
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig(
            {.networkingMode = wsl::core::NetworkingMode::Mirrored, .dnsTunneling = true, .dnsTunnelingIpAddress = L"10.255.255.1"}));
        WaitForMirroredStateInLinux();

        NetworkTests::VerifyDnsTunneling(L"10.255.255.1");
    }

    WSL2_TEST_METHOD(DnsTunnelingVerifySuffixes)
    {
        DNS_TUNNELING_TEST_ONLY();
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored, .dnsTunneling = true}));
        WaitForMirroredStateInLinux();

        NetworkTests::VerifyDnsSuffixes();
    }

    WSL2_TEST_METHOD(WithoutTunnelingVerifySuffixes)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored, .dnsTunneling = false}));
        WaitForMirroredStateInLinux();

        NetworkTests::VerifyDnsSuffixes();
    }

    WSL2_TEST_METHOD(HttpProxyVerifyConfigDisabled)
    {
        MIRRORED_NETWORKING_TEST_ONLY();
        WINHTTP_PROXY_TEST_ONLY();
        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored, .autoProxy = false}));
        WaitForMirroredStateInLinux();

        auto restoreProxySettings = wil::scope_exit([&] { NetworkTests::ClearHttpProxySettings(true); });
        NetworkTests::SetHttpProxySettings(NetworkTests::c_httpProxyString, L"", L"", true);
        NetworkTests::VerifyHttpProxyEnvVariables(L"", L"", L"");
    }

    WSL2_TEST_METHOD(HttpProxySimple)
    {
        MIRRORED_NETWORKING_TEST_ONLY();
        WINHTTP_PROXY_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored, .autoProxy = true}));
        WaitForMirroredStateInLinux();
        NetworkTests::VerifyHttpProxySimple();
    }

    WSL2_TEST_METHOD(HttpProxySimpleMachineScope)
    {
        MIRRORED_NETWORKING_TEST_ONLY();
        WINHTTP_PROXY_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored, .autoProxy = true}));
        WaitForMirroredStateInLinux();

        // verify with machine scope
        NetworkTests::VerifyHttpProxySimple(false);
    }

    WSL2_TEST_METHOD(NoHttpProxyConfigured)
    {
        MIRRORED_NETWORKING_TEST_ONLY();
        WINHTTP_PROXY_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored, .autoProxy = true}));
        WaitForMirroredStateInLinux();
        NetworkTests::VerifyNoHttpProxyConfigured();
    }

    WSL2_TEST_METHOD(HttpProxyWithBypassesConfigured)
    {
        MIRRORED_NETWORKING_TEST_ONLY();
        WINHTTP_PROXY_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored, .autoProxy = true}));
        WaitForMirroredStateInLinux();
        NetworkTests::VerifyHttpProxyWithBypassesConfigured();
    }

    WSL2_TEST_METHOD(HttpProxyChange)
    {
        MIRRORED_NETWORKING_TEST_ONLY();
        WINHTTP_PROXY_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored, .autoProxy = true}));
        WaitForMirroredStateInLinux();
        NetworkTests::VerifyHttpProxyChange();
    }

    WSL2_TEST_METHOD(HttpProxyAndWslEnv)
    {
        MIRRORED_NETWORKING_TEST_ONLY();
        WINHTTP_PROXY_TEST_ONLY();
        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored, .autoProxy = true}));
        WaitForMirroredStateInLinux();
        NetworkTests::VerifyHttpProxyAndWslEnv();
    }

    WSL2_TEST_METHOD(HttpProxyFilterByNetworkConfiguration)
    {
        MIRRORED_NETWORKING_TEST_ONLY();
        WINHTTP_PROXY_TEST_ONLY();
        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored, .autoProxy = true}));

        NetworkTests::VerifyHttpProxyFilterByNetworkConfigurationMirrored();
    }

    WSL2_TEST_METHOD(HttpProxyPac)
    {
        MIRRORED_NETWORKING_TEST_ONLY();
        WINHTTP_PROXY_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored, .autoProxy = true}));
        WaitForMirroredStateInLinux();
        NetworkTests::VerifyHttpProxyPac();
    }

    WSL2_TEST_METHOD(SmokeTest)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        // Verify that we have a working connection
        NetworkTests::GuestClient(L"tcp-connect:bing.com:80");
    }

    WSL2_TEST_METHOD(InternetConnectivityV4)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        if (!NetworkTests::HostHasInternetConnectivity(AF_INET))
        {
            LogSkipped("Host does not have IPv4 internet connectivity. Skipping...");
            return;
        }

        NetworkTests::GuestClient(L"tcp4-connect:bing.com:80");
    }

    WSL2_TEST_METHOD(InternetConnectivityV6)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        if (!NetworkTests::HostHasInternetConnectivity(AF_INET6))
        {
            LogSkipped("Host does not have IPv6 internet connectivity. Skipping...");
            return;
        }

        NetworkTests::GuestClient(L"tcp6-connect:bing.com:80");
    }

    WSL2_TEST_METHOD(HostRouteMirroringV4)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        if (!NetworkTests::HostHasInternetConnectivity(AF_INET))
        {
            LogSkipped("Host does not have IPv4 internet connectivity. Skipping...");
            return;
        }

        VerifyHostRouteMirroring(AF_INET);
    }

    WSL2_TEST_METHOD(HostRouteMirroringV6)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        if (!NetworkTests::HostHasInternetConnectivity(AF_INET6))
        {
            LogSkipped("Host does not have IPv6 internet connectivity. Skipping...");
            return;
        }

        VerifyHostRouteMirroring(AF_INET6);
    }

    WSL2_TEST_METHOD(LoopbackLocal)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored, .hostAddressLoopback = true}));
        WaitForMirroredStateInLinux();

        std::vector<NetworkTests::InterfaceState> interfaceStates = NetworkTests::GetAllInterfaceStates();

        // Verify loopback connectivity on assigned unicast addresses
        for (auto i = interfaceStates.begin(); i != interfaceStates.end(); ++i)
        {
            for (auto j = i->V4Addresses.begin(); j != i->V4Addresses.end(); ++j)
            {
                // The IP used for DNS tunneling is not intended for guest<->host communication
                if (j->Address != c_dnsTunnelingDefaultIp)
                {
                    NetworkTests::VerifyLoopbackConnectivity(j->Address);
                }
            }
            for (auto j = i->V6Addresses.begin(); j != i->V6Addresses.end(); ++j)
            {
                // TODO: enable when v6 loopback is supported
                // VerifyLoopbackConnectivity(j->Address);
            }
        }
    }

    WSL2_TEST_METHOD(LoopbackExplicit)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        // Verify loopback connectivity on loopback addresses
        NetworkTests::VerifyLoopbackConnectivity(L"127.0.0.1");
        // TODO: enable when v6 loopback is supported
        // VerifyLoopbackConnectivity(L"::1");
    }

    WSL2_TEST_METHOD(LoopbackSystemd)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        // Write a .conf file to conflict with loopback settings.
#define CONFIG_FILE_PATH L"/etc/sysctl.d/MirroredLoopbackSystemd.conf"
        auto revertConfigFile = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [] {
            const std::wstring deleteConfigFileCmd(L"-u root -e rm " CONFIG_FILE_PATH);
            LxsstuLaunchWsl(deleteConfigFileCmd.data());
        });
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"echo \"net.ipv4.conf.*.rp_filter=2\" > " CONFIG_FILE_PATH), static_cast<DWORD>(0));

        // Enable systemd which will apply the .conf file.
        auto revertSystemd = EnableSystemd();

        // Verify the settings configured in the systemd hardening logic.
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"sysctl net.ipv4.conf.all.rp_filter | grep -w 0"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"sysctl net.ipv4.conf." TEXT(LX_INIT_LOOPBACK_DEVICE_NAME) L".rp_filter | grep -w 0"), 0);

        // Verify an E2E loopback scenario.
        NetworkTests::VerifyLoopbackGuestToHost(L"127.0.0.1", IPPROTO_TCP);
    }

    WSL2_TEST_METHOD(GuestPortCantBeBoundByHost)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        {
            auto guestProcess = NetworkTests::BindGuestPort(L"TCP4-LISTEN:1234", true);
            NetworkTests::BindHostPort(1234, SOCK_STREAM, IPPROTO_TCP, false);
        }

        {
            auto guestProcess = NetworkTests::BindGuestPort(L"UDP4-LISTEN:1234", true);
            NetworkTests::BindHostPort(1234, SOCK_DGRAM, IPPROTO_UDP, false);
        }
    }

    WSL2_TEST_METHOD(GuestPortIsReleased)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        // Make sure the VM doesn't time out
        WslKeepAlive keepAlive;

        {
            auto guestProcess = NetworkTests::BindGuestPort(L"TCP4-LISTEN:1234", true);
            NetworkTests::BindHostPort(1234, SOCK_STREAM, IPPROTO_TCP, false);
        }

        const wil::unique_socket listenSocket(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
        VERIFY_IS_TRUE(!!listenSocket);

        SOCKADDR_IN Address{};
        Address.sin_family = AF_INET;
        Address.sin_port = htons(1234);

        const auto timeout = std::chrono::steady_clock::now() + std::chrono::minutes(2);

        bool bound = false;
        while (!bound && std::chrono::steady_clock::now() < timeout)
        {
            bound = bind(listenSocket.get(), reinterpret_cast<SOCKADDR*>(&Address), sizeof(Address)) != SOCKET_ERROR;
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }

        VERIFY_IS_TRUE(bound);
    }

    WSL2_TEST_METHOD(HostPortCantBeBoundByGuest)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        WslKeepAlive keepAlive;

        // Short-lived guest binds can retain their host reservation until the port tracker's 60-second timeout.
        {
            auto hostPort = NetworkTests::BindHostPort(1234, SOCK_STREAM, IPPROTO_TCP, true, false, false, std::chrono::minutes(2));
            NetworkTests::BindGuestPort(L"TCP4-LISTEN:1234", false);
        }

        {
            auto hostPort = NetworkTests::BindHostPort(1234, SOCK_DGRAM, IPPROTO_UDP, true, false, false, std::chrono::minutes(2));
            NetworkTests::BindGuestPort(L"UDP4-LISTEN:1234", false);
        }
    }

    WSL2_TEST_METHOD(UdpBindDoesNotPreventTcpBind)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        auto tcpPort = NetworkTests::BindGuestPort(L"TCP4-LISTEN:1234", true);
        auto udpPort = NetworkTests::BindGuestPort(L"UDP4-LISTEN:1234", true);
    }

    WSL2_TEST_METHOD(HostUdpBindDoesNotPreventGuestTcpBind)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        auto udpPort = NetworkTests::BindHostPort(2345, SOCK_DGRAM, IPPROTO_UDP, true);
        auto tcpPort = NetworkTests::BindGuestPort(L"TCP4-LISTEN:2345", true);
    }

    WSL2_TEST_METHOD(MultipleGuestBindOnSameTuple)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        auto bind1 = NetworkTests::BindGuestPort(L"TCP4-LISTEN:1234,bind=127.0.0.1", true);
        {
            auto bind2 = NetworkTests::BindGuestPort(L"TCP6-LISTEN:1234,bind=::1", true);

            // Allow time for this second bind to be viewed as "in use" by the init port tracker
            // before closing the socket. If the socket is closed before the init port tracker sees
            // that the port allocation was in use, then the init port tracker will hold onto the
            // allocation for a considerable amount of time (through the duration of this test case)
            // before releasing it.
            std::this_thread::sleep_for(std::chrono::seconds(3));
        }

        // Allow time for the init port tracker to detect the second port allocation as no longer in
        // use and perform its cleanup of the second port allocation.
        const auto timeout = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < timeout)
        {
            // {TCP, 1234} should still be reserved for the guest from the first bind.
            auto hostPort = NetworkTests::BindHostPort(1234, SOCK_STREAM, IPPROTO_TCP, false);
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }

    WSL2_TEST_METHOD(EphemeralBind)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        auto tcpPort = NetworkTests::BindGuestPort(L"TCP4-LISTEN:0", true);
        auto udpPort = NetworkTests::BindGuestPort(L"UDP4-LISTEN:0", true);
    }

    WSL2_TEST_METHOD(PortZeroBindIsTracked)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        // Skip port-release verification in mirrored mode. The host reserves a contiguous
        // ephemeral port range via HcnReserveGuestNetworkServicePortRange that no Windows
        // process can bind for the lifetime of the VM. Port-0 binds resolve to ports within
        // this range, so even after the guest releases the port the host still cannot bind
        // it — the range-level reservation remains, making release unverifiable.
        NetworkTests::VerifyPortZeroBindIsTracked(false);

        NetworkTests::VerifyPortZeroBindFromThreadIsTracked(false);
    }

    WSL2_TEST_METHOD(ListenWithoutBindIsTracked)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        // See PortZeroBindIsTracked above for why release verification is skipped in mirrored mode.
        NetworkTests::VerifyListenWithoutBindIsTracked(false);
    }

    WSL2_TEST_METHOD(AcceptedConnectionPortTracking)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        NetworkTests::VerifyAcceptedConnectionPortTracking();
    }

    WSL2_TEST_METHOD(MirroredReusePortOnGuest)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        WslKeepAlive keepAlive;

        // Verify that when guest has two binds on the same port (with reuseport) and the first
        // bind is released, the port remains allocated to the guest because the second bind is
        // still active. This validates the relaxed port+protocol matching in mirrored mode.
        {
            auto [guestLocal, read1] = NetworkTests::BindGuestPort(L"TCP4-LISTEN:1234,bind=127.0.0.1,reuseport", true);

            auto guestWild = NetworkTests::BindGuestPort(L"TCP4-LISTEN:1234,bind=0.0.0.0,reuseport", true);

            // Release the first bind (127.0.0.1)
            guestLocal.reset();
            read1.reset();

            // Wait > 60 seconds so that the port tracker's deallocation logic kicks in.
            // See c_bind_timeout_seconds in GnsPortTracker.cpp
            std::this_thread::sleep_for(std::chrono::seconds(90));

            // The host tries to bind on 127.0.0.1 (matching the released guest bind). This should
            // still fail because the second guest bind (0.0.0.0) is still active and the mirrored
            // mode port tracker matches by port+protocol, not the full allocation tuple.
            NetworkTests::BindHostPort(1234, SOCK_STREAM, IPPROTO_TCP, false, false, true);
        }

        // Both binds are now released. Verify the port is eventually released.
        wsl::shared::retry::RetryWithTimeout<void>(
            [&]() {
                wil::unique_socket sock(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
                THROW_LAST_ERROR_IF(!sock);

                SOCKADDR_IN addr{};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(1234);
                addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                THROW_HR_IF(E_FAIL, bind(sock.get(), reinterpret_cast<SOCKADDR*>(&addr), sizeof(addr)) == SOCKET_ERROR);
            },
            std::chrono::seconds(1),
            std::chrono::minutes(2));
    }

    WSL2_TEST_METHOD(PortZeroRebindSucceeds)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        NetworkTests::VerifyPortZeroRebindSucceeds();
    }

    WSL2_TEST_METHOD(ExplicitEphemeralBind)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        // Get ephemeral port range
        auto [start, err1] = LxsstuLaunchWslAndCaptureOutput(L"cat /proc/sys/net/ipv4/ip_local_port_range | cut -f1", 0);
        start.pop_back();
        const auto ephemeralRangeStart = std::stoi(start);

        auto [end, err2] = LxsstuLaunchWslAndCaptureOutput(L"cat /proc/sys/net/ipv4/ip_local_port_range | cut -f2", 0);
        end.pop_back();
        const auto ephemeralRangeEnd = std::stoi(end);

        // Walk the ephemeral port range and verify we can bind to at least one port (some might be already taken, but the test
        // assumes there should be at least one free).
        bool canBindTcp = false;
        bool canBindUdp = false;

        for (int port = ephemeralRangeStart; port <= ephemeralRangeEnd; port++)
        {
            auto [tcpListener, tcpSuccess, read] = NetworkTests::BindGuestPortHelper(L"TCP4-LISTEN:" + std::to_wstring(port));
            if (tcpSuccess)
            {
                canBindTcp = true;
                break;
            }
        }

        for (int port = ephemeralRangeStart; port <= ephemeralRangeEnd; port++)
        {
            auto [udpListener, udpSuccess, read] = NetworkTests::BindGuestPortHelper(L"UDP4-LISTEN:" + std::to_wstring(port));
            if (udpSuccess)
            {
                canBindUdp = true;
                break;
            }
        }

        VERIFY_IS_TRUE(canBindTcp);
        VERIFY_IS_TRUE(canBindUdp);
    }

    static std::pair<int, int> QueryHostEphemeralRange(LPCWSTR ProtocolSettingCmdlet)
    {
        const auto startQuery =
            std::wstring(L"(") + ProtocolSettingCmdlet +
            L" | Where-Object { $_.DynamicPortRangeStartPort -gt 0 } | Select-Object -First 1).DynamicPortRangeStartPort";
        auto [startStr, _1] = LxsstuLaunchPowershellAndCaptureOutput(startQuery, 0);
        const auto start = std::stoi(startStr);

        const auto countQuery =
            std::wstring(L"(") + ProtocolSettingCmdlet +
            L" | Where-Object { $_.DynamicPortRangeNumberOfPorts -gt 0 } | Select-Object -First 1).DynamicPortRangeNumberOfPorts";
        auto [countStr, _2] = LxsstuLaunchPowershellAndCaptureOutput(countQuery, 0);
        const auto count = std::stoi(countStr);

        return {start, count};
    }

    static void SetHostEphemeralRange(LPCWSTR Protocol, int Start, int NumberOfPorts)
    {
        // Note: setting the range for v4 also sets the same range for v6, so we only need to set one of them.
        auto cmd = std::format(L"netsh int ipv4 set dynamicportrange {} startport={} numberofports={}", Protocol, Start, NumberOfPorts);
        VERIFY_ARE_EQUAL(LxsstuRunCommand(cmd.data()), 0L);
    }

    // Attempt every host-ephemeral port from the guest and verify exactly the service-enforced cap
    // (half of the host ephemeral range size) can be reserved.
    static void VerifyHostEphemeralRangeCap(int Protocol, int HostEphemeralStart, int HostEphemeralEnd, int Cap)
    {
        WslKeepAlive keepAlive;

        auto [guestStartStr, err1] = LxsstuLaunchWslAndCaptureOutput(L"cat /proc/sys/net/ipv4/ip_local_port_range | cut -f1", 0);
        guestStartStr.pop_back();
        const auto guestStart = std::stoi(guestStartStr);

        auto [guestEndStr, err2] = LxsstuLaunchWslAndCaptureOutput(L"cat /proc/sys/net/ipv4/ip_local_port_range | cut -f2", 0);
        guestEndStr.pop_back();
        const auto guestEnd = std::stoi(guestEndStr);

        const int overlapStart = std::max(HostEphemeralStart, guestStart);
        const int overlapEnd = std::min(HostEphemeralEnd, guestEnd);
        const int overlap = (overlapStart <= overlapEnd) ? (overlapEnd - overlapStart + 1) : 0;

        const int expectedSuccesses = Cap - overlap;
        VERIFY_IS_GREATER_THAN(expectedSuccesses, 0);

        // Repeat the pattern a couple of times: verify the cap, release every socket, then verify the
        // reservations drain and the full capacity becomes available again.
        constexpr int c_cycles = 2;

        for (int cycle = 0; cycle < c_cycles; cycle++)
        {
            // Bind every candidate from one guest process so the test does not launch wsl.exe once per port.
            std::wstring perlCommand = L"perl -MSocket -MErrno=EADDRINUSE -e '";
            perlCommand += L"$|=1;";
            perlCommand += L"my @sockets;";
            perlCommand += L"my $candidate=0;";
            perlCommand +=
                L"for my $port (" + std::to_wstring(HostEphemeralStart) + L".." + std::to_wstring(HostEphemeralEnd) + L"){";
            perlCommand += L"next if $port>=" + std::to_wstring(guestStart) + L" && $port<=" + std::to_wstring(guestEnd) + L";";
            perlCommand += L"my $family=(($candidate++ % 2)==0) ? AF_INET : AF_INET6;";
            perlCommand += L"socket(my $socket,$family," + std::wstring(Protocol == IPPROTO_TCP ? L"SOCK_STREAM" : L"SOCK_DGRAM") +
                           L",0) or die \"socket port=$port: $!\\n\";";
            perlCommand +=
                L"my $address=$family==AF_INET ? sockaddr_in($port,INADDR_ANY) : "
                L"Socket::sockaddr_in6($port,Socket::inet_pton(AF_INET6,\"::\"));";
            perlCommand += L"if(bind($socket,$address)){";
            perlCommand += L"push @sockets,$socket;";
            perlCommand += L"}elsif($!{EADDRINUSE}){}else{die \"bind port=$port: $!\\n\";}";
            perlCommand += L"}";
            perlCommand += L"print \"successes=\",scalar(@sockets),\"\\nready\\n\";";
            perlCommand += L"while(1){sleep 1000}'";

            auto cmd = LxssGenerateWslCommandLine(perlCommand.data());
            auto [readPipe, writePipe] = CreateSubprocessPipe(false, true);
            NetworkTests::unique_kill_process process(LxsstuStartProcess(cmd.data(), nullptr, writePipe.get(), writePipe.get()));
            writePipe.reset();

            std::string output;
            VERIFY_IS_TRUE(NetworkTests::FindSubstring(readPipe, "ready", output));

            constexpr std::string_view c_successPrefix = "successes=";
            const auto successOffset = output.find(c_successPrefix);
            THROW_HR_IF(E_FAIL, successOffset == std::string::npos);
            const auto successEnd = output.find('\n', successOffset);
            THROW_HR_IF(E_FAIL, successEnd == std::string::npos);
            const auto successes =
                std::stoi(output.substr(successOffset + c_successPrefix.size(), successEnd - successOffset - c_successPrefix.size()));
            VERIFY_ARE_EQUAL(expectedSuccesses, successes, L"Expected exactly the service-enforced number of reservations");

            // Release every reservation so usage drops back below the cap.
            process.reset();

            // The Linux port tracker only releases a reservation c_bind_timeout_seconds (60s) after the
            // socket is closed (see GnsPortTracker.cpp), so wait for the reservations to drain before the
            // next iteration reserves the same ports again.
            if (cycle + 1 < c_cycles)
            {
                std::this_thread::sleep_for(std::chrono::seconds(90));
            }
        }
    }

    WSL2_TEST_METHOD(GuestBindToHostEphemeralRangeCapped)
    {
        MIRRORED_NETWORKING_TEST_ONLY();
        SKIP_TEST_UNSTABLE();

        // The service caps the number of host-ephemeral ports the guest can reserve at half the host
        // ephemeral range size, so it cannot exhaust the host's ephemeral ports. Shrink the host
        // TCP/UDP ephemeral ranges to the smallest allowed size (255 ports) so the cap is a small,
        // deterministic number (255 / 2 = 127), then verify the guest is denied once it reaches it.
        constexpr int c_ephemeralRangeSize = 255;
        constexpr int c_expectedCap = c_ephemeralRangeSize / 2;

        // Save the current host ephemeral ranges so they can be restored at the end of the test.
        int originalTcpStart = 0, originalTcpCount = 0, originalUdpStart = 0, originalUdpCount = 0;
        std::tie(originalTcpStart, originalTcpCount) = QueryHostEphemeralRange(L"Get-NetTCPSetting");
        std::tie(originalUdpStart, originalUdpCount) = QueryHostEphemeralRange(L"Get-NetUDPSetting");

        auto restoreRanges = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] {
            SetHostEphemeralRange(L"tcp", originalTcpStart, originalTcpCount);
            SetHostEphemeralRange(L"udp", originalUdpStart, originalUdpCount);
        });

        // Use a low start port so the small host ephemeral window is less likely to overlap the
        // guest's reserved ephemeral range, which HNS assigns from the high port space.
        constexpr int c_hostEphemeralStart = 10000;
        constexpr int c_hostEphemeralEnd = c_hostEphemeralStart + c_ephemeralRangeSize - 1;
        SetHostEphemeralRange(L"tcp", c_hostEphemeralStart, c_ephemeralRangeSize);
        SetHostEphemeralRange(L"udp", c_hostEphemeralStart, c_ephemeralRangeSize);

        // Force a restart of WSL so that it queries the new host ephemeral ranges.
        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        RestartWslService();

        WaitForMirroredStateInLinux();

        // TCP and UDP are capped independently, but each cap is shared by IPv4 and IPv6.
        VerifyHostEphemeralRangeCap(IPPROTO_TCP, c_hostEphemeralStart, c_hostEphemeralEnd, c_expectedCap);
        VerifyHostEphemeralRangeCap(IPPROTO_UDP, c_hostEphemeralStart, c_hostEphemeralEnd, c_expectedCap);
    }

    WSL2_TEST_METHOD(NonRootNamespaceEphemeralBind)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        // Because the test creates a new network namespace, the resolv.conf from the root network namespace
        // is copied in the resolv.conf of the new network namespace. The DNS tunneling listener running in the root namespace
        // needs to be accessible from the new namespace, so it can't use a 127* IP
        m_config->Update(LxssGenerateTestConfig(
            {.guiApplications = true, .networkingMode = wsl::core::NetworkingMode::Mirrored, .dnsTunneling = true, .dnsTunnelingIpAddress = L"10.255.255.254"}));
        WaitForMirroredStateInLinux();

        NetworkTests::TestNonRootNamespaceEphemeralBind();
    }

    // Verifies that in mirrored mode, Windows can connect to a listener running in a Linux network namespace different from
    // the Linux root network namespace.
    WSL2_TEST_METHOD(PortForwardingToNonRootNamespace)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig(
            {.guiApplications = true, .networkingMode = wsl::core::NetworkingMode::Mirrored, .hostAddressLoopback = true}));
        WaitForMirroredStateInLinux();

        // We list the IPv4 addresses mirrored in Linux and use the first one we find in the test
        std::vector<NetworkTests::InterfaceState> interfaceStates = NetworkTests::GetAllInterfaceStates();
        std::wstring ipAddress;

        for (auto i = interfaceStates.begin(); i != interfaceStates.end(); ++i)
        {
            for (auto j = i->V4Addresses.begin(); j != i->V4Addresses.end(); ++j)
            {
                // The IP used for DNS tunneling is not intended for guest<->host communication
                if (j->Address != c_dnsTunnelingDefaultIp)
                {
                    ipAddress = j->Address;
                    break;
                }
            }
        }

        // Get the forwarding state.
        auto [oldIpForwardState, _1] = LxsstuLaunchWslAndCaptureOutput(L"cat /proc/sys/net/ipv4/ip_forward", 0);
        std::wstring restoreIpForwardCommand = std::format(L"sysctl -w net.ipv4.ip_forward={}", oldIpForwardState.c_str());

        // Clean up the below configurations.
        auto revertConfig = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&restoreIpForwardCommand] {
            LxsstuLaunchWsl(restoreIpForwardCommand.c_str());
            LxsstuLaunchWsl(L"--system --user root nft flush chain nat POSTROUTING");
            LxsstuLaunchWsl(L"--system --user root nft flush chain nat PREROUTING");
            LxsstuLaunchWsl(L"ip link delete veth-test-br");
            LxsstuLaunchWsl(L"ip link delete testbridge");
            LxsstuLaunchWsl(L"ip netns delete testns");
        });

        // Set up a networking namespace and provide it external network access via a bridge, veth
        // pair, SRCNAT iptables rule and forwarding.
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip netns add testns"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link add testbridge type bridge"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link add veth-test type veth peer name veth-test-br"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link set veth-test netns testns"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link set veth-test-br master testbridge"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip -n testns link set veth-test up"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link set veth-test-br up"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link set testbridge up"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip -n testns addr add 192.168.15.2/24 dev veth-test"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip addr add 192.168.15.1/24 dev testbridge"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip -n testns route add default via 192.168.15.1 dev veth-test"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"--system --user root nft add table nat"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"--system --user root nft \"add chain nat POSTROUTING { type nat hook postrouting priority srcnat; }\""), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"--system --user root nft add rule nat POSTROUTING ip saddr 192.168.15.0/24 oif != testbridge masquerade"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"sysctl -w net.ipv4.ip_forward=1"), 0);

        // Add rule for port forwarding traffic with destination port 8080 to port 80 in the new namespace
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"--system --user root nft \"add chain nat PREROUTING { type nat hook prerouting priority dstnat; }\""), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"--system --user root nft add rule nat PREROUTING tcp dport 8080 dnat to 192.168.15.2:80"), 0);

        // Start listeners in root namespace on port 8080 and new namespace on port 80
        SOCKADDR_INET rootListenerAddr = wsl::windows::common::string::StringToSockAddrInet(L"0.0.0.0");
        SS_PORT(&rootListenerAddr) = htons(8080);
        NetworkTests::GuestListener rootListener(rootListenerAddr, IPPROTO_TCP);

        SOCKADDR_INET namespaceListenerAddr = wsl::windows::common::string::StringToSockAddrInet(L"0.0.0.0");
        SS_PORT(&namespaceListenerAddr) = htons(80);
        NetworkTests::GuestListener namespaceListener(namespaceListenerAddr, IPPROTO_TCP, L"testns");

        // Verify Windows can connect to port 8080
        SOCKADDR_INET serverAddr = wsl::windows::common::string::StringToSockAddrInet(ipAddress);
        SS_PORT(&serverAddr) = htons(8080);

        wil::unique_socket clientSocket(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
        VERIFY_ARE_NOT_EQUAL(clientSocket.get(), INVALID_SOCKET);

        VERIFY_ARE_EQUAL(connect(clientSocket.get(), reinterpret_cast<SOCKADDR*>(&serverAddr), sizeof(serverAddr)), 0);
    }

    WSL2_TEST_METHOD(LinuxNonRootNamespaceConnectToWindowsHost)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig(
            {.guiApplications = true, .networkingMode = wsl::core::NetworkingMode::Mirrored, .hostAddressLoopback = true}));
        WaitForMirroredStateInLinux();

        // We list the IPv4 addresses mirrored in Linux and use the first one we find in the test
        std::vector<NetworkTests::InterfaceState> interfaceStates = NetworkTests::GetAllInterfaceStates();
        std::wstring ipAddress;

        for (auto i = interfaceStates.begin(); i != interfaceStates.end(); ++i)
        {
            for (auto j = i->V4Addresses.begin(); j != i->V4Addresses.end(); ++j)
            {
                // The IP used for DNS tunneling is not intended for guest<->host communication
                if (j->Address != c_dnsTunnelingDefaultIp)
                {
                    ipAddress = j->Address;
                    break;
                }
            }
        }

        // Get the forwarding state.
        auto [oldIpForwardState, _1] = LxsstuLaunchWslAndCaptureOutput(L"cat /proc/sys/net/ipv4/ip_forward", 0);
        std::wstring restoreIpForwardCommand = std::format(L"sysctl -w net.ipv4.ip_forward={}", oldIpForwardState.c_str());

        // Clean up the below configurations.
        auto revertConfig = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&restoreIpForwardCommand] {
            LxsstuLaunchWsl(restoreIpForwardCommand.c_str());
            LxsstuLaunchWsl(L"--system --user root nft flush chain nat POSTROUTING");
            LxsstuLaunchWsl(L"ip link delete veth-test-br");
            LxsstuLaunchWsl(L"ip link delete testbridge");
            LxsstuLaunchWsl(L"ip netns delete testns");
        });

        // Set up a networking namespace and provide it external network access via a bridge, veth
        // pair, SRCNAT iptables rule and forwarding.
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip netns add testns"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link add testbridge type bridge"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link add veth-test type veth peer name veth-test-br"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link set veth-test netns testns"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link set veth-test-br master testbridge"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip -n testns link set veth-test up"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link set veth-test-br up"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link set testbridge up"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip -n testns addr add 192.168.15.2/24 dev veth-test"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip addr add 192.168.15.1/24 dev testbridge"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip -n testns route add default via 192.168.15.1 dev veth-test"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"--system --user root nft add table nat"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"--system --user root nft \"add chain nat POSTROUTING { type nat hook postrouting priority srcnat; }\""), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"--system --user root nft add rule nat POSTROUTING ip saddr 192.168.15.0/24 oif != testbridge masquerade"), 0);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"sysctl -w net.ipv4.ip_forward=1"), 0);

        // Create a listener on the Windows host on port 1234
        SOCKADDR_INET addr = wsl::windows::common::string::StringToSockAddrInet(ipAddress);
        SS_PORT(&addr) = htons(1234);

        const wil::unique_socket listenSocket(socket(addr.si_family, SOCK_STREAM, IPPROTO_TCP));
        VERIFY_ARE_NOT_EQUAL(listenSocket.get(), INVALID_SOCKET);
        VERIFY_ARE_NOT_EQUAL(bind(listenSocket.get(), reinterpret_cast<SOCKADDR*>(&addr), sizeof(addr)), SOCKET_ERROR);
        VERIFY_ARE_NOT_EQUAL(listen(listenSocket.get(), SOMAXCONN), SOCKET_ERROR);

        // Verify the new network namespace can connect to the Windows host listener
        auto [output, warnings] = LxsstuLaunchWslAndCaptureOutput(
            L"ip netns exec testns socat -dd tcp-connect:" + ipAddress + L":1234 create:/tmp/nonexistent", 1);
        LogInfo("output %s", output.c_str());
        LogInfo("warnings %s", warnings.c_str());
        VERIFY_ARE_NOT_EQUAL(warnings.find(L"starting data transfer loop"), std::string::npos);
    }

    WSL2_TEST_METHOD(ResolvConf)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"cat /etc/resolv.conf", 0);
        const std::wregex pattern(L"(.|\n)*nameserver [0-9\\. ]+(.|\n)*", std::regex::extended);

        VERIFY_IS_TRUE(std::regex_match(out, pattern));
    }

    WSL2_TEST_METHOD(NetworkSettings)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        struct NetworkSetting
        {
            const std::wstring Path;
            const std::wstring ExpectedValue;
        };

        std::vector<NetworkSetting> settings{
            {L"/proc/sys/net/ipv6/conf/all/accept_ra", L"0\n"},
            {L"/proc/sys/net/ipv6/conf/default/accept_ra", L"0\n"},
            {L"/proc/sys/net/ipv6/conf/all/dad_transmits", L"0\n"},
            {L"/proc/sys/net/ipv6/conf/default/dad_transmits", L"0\n"},
            {L"/proc/sys/net/ipv6/conf/all/autoconf", L"0\n"},
            {L"/proc/sys/net/ipv6/conf/default/autoconf", L"0\n"},
            {L"/proc/sys/net/ipv6/conf/all/addr_gen_mode", L"1\n"},
            {L"/proc/sys/net/ipv6/conf/default/addr_gen_mode", L"1\n"},
            {L"/proc/sys/net/ipv6/conf/all/use_tempaddr", L"0\n"},
            {L"/proc/sys/net/ipv6/conf/default/use_tempaddr", L"0\n"},
            {L"/proc/sys/net/ipv4/conf/all/arp_filter", L"1\n"},
            {L"/proc/sys/net/ipv4/conf/all/rp_filter", L"0\n"},
        };

        settings.push_back({L"/proc/sys/net/ipv4/conf/" + NetworkTests::GetGelNicDeviceName() + L"/rp_filter", L"0\n"});

        for (const auto& setting : settings)
        {
            auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"cat " + setting.Path);
            LogInfo("%ls", (setting.Path + L" : " + out).c_str());
            VERIFY_ARE_EQUAL(setting.ExpectedValue, out);
        }
    }

    WSL2_TEST_METHOD(FirewallRulesExpectedBlock)
    {
        HYPERV_FIREWALL_TEST_ONLY();
        MIRRORED_NETWORKING_TEST_ONLY();

        SKIP_TEST_UNSTABLE();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        NetworkTests::ValidateInitialFirewallState(NetworkTests::FirewallObjects::Required);
        NetworkTests::FirewallRuleBlockedTests(NetworkTests::FirewallTestConnectivity::Blocked);
    }

    WSL2_TEST_METHOD(FirewallRulesExpectedAllow)
    {
        HYPERV_FIREWALL_TEST_ONLY();
        MIRRORED_NETWORKING_TEST_ONLY();

        SKIP_TEST_UNSTABLE();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        NetworkTests::ValidateInitialFirewallState(NetworkTests::FirewallObjects::Required);
        NetworkTests::FirewallRuleAllowedTests(NetworkTests::FirewallTestConnectivity::Allowed);
    }

    WSL2_TEST_METHOD(FirewallRulesEnabledSetting)
    {
        HYPERV_FIREWALL_TEST_ONLY();
        MIRRORED_NETWORKING_TEST_ONLY();

        SKIP_TEST_UNSTABLE();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        NetworkTests::ValidateInitialFirewallState(NetworkTests::FirewallObjects::Required);
        NetworkTests::FirewallSettingEnabledTests(true);
    }

    WSL2_TEST_METHOD(ConnectivityCheckTestDefaultSuccess)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        SKIP_TEST_UNSTABLE();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        const auto coInit = wil::CoInitializeEx();
        const wil::com_ptr<INetworkListManager> networkListManager = wil::CoCreateInstance<NetworkListManager, INetworkListManager>();
        VERIFY_IS_NOT_NULL(networkListManager.get());
        NLM_CONNECTIVITY hostConnectivity{};
        VERIFY_SUCCEEDED(networkListManager->GetConnectivity(&hostConnectivity));

        // Windows
        const wsl::shared::conncheck::ConnCheckResult hostResult =
            wsl::shared::conncheck::CheckConnection("www.msftconnecttest.com", "ipv6.msftconnecttest.com", "80");

        if (hostConnectivity & NLM_CONNECTIVITY_IPV4_INTERNET)
        {
            VERIFY_ARE_EQUAL(wsl::shared::conncheck::ConnCheckStatus::Success, hostResult.Ipv4Status);
        }
        else
        {
            // one of the 2 expected runtime failures
            VERIFY_IS_TRUE(
                hostResult.Ipv4Status == wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo ||
                hostResult.Ipv4Status == wsl::shared::conncheck::ConnCheckStatus::FailureSocketConnect);
        }

        if (hostConnectivity & NLM_CONNECTIVITY_IPV6_INTERNET)
        {
            VERIFY_ARE_EQUAL(wsl::shared::conncheck::ConnCheckStatus::Success, hostResult.Ipv4Status);
        }
        else
        {
            // one of the 2 expected runtime failures
            VERIFY_IS_TRUE(
                hostResult.Ipv6Status == wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo ||
                hostResult.Ipv6Status == wsl::shared::conncheck::ConnCheckStatus::FailureSocketConnect);
        }

        // www.msftconnecttest.com will always fail IPv6 name resolution - it doesn't have any AAAA records registered for it
        const int expectedErrorCode = static_cast<int>(hostResult.Ipv4Status) |
                                      (static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo) << 16);
        LogInfo("RunGns(www.msftconnecttest.com, 0x%x)", expectedErrorCode);
        // TODO: pass 'expectedErrorCode' instead of 1, once the pipeline is fixed from running Init back to wsl.exe
        // it returns 1 as that's the lowest 16 bit value (unknown where the upper 16 bits are trimmed)
        // if ManualConnectivityValidation is set true, one can confirm from the stdout captured that the correct result was determined and returned by init.
        constexpr auto testErrorCode = ManualConnectivityValidation ? expectedErrorCode : 1;
        NetworkTests::RunGns("www.msftconnecttest.com", AdapterId, LxGnsMessageConnectTestRequest, testErrorCode);
    }

    WSL2_TEST_METHOD(ConnectivityCheckTestNameResolutionFailure)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        // Windows
        const wsl::shared::conncheck::ConnCheckResult result =
            wsl::shared::conncheck::CheckConnection("asdlkfadsf.bbcxzncvb", nullptr, "80");

        VERIFY_ARE_EQUAL(wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo, result.Ipv4Status);
        VERIFY_ARE_EQUAL(wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo, result.Ipv6Status);

        constexpr int expectedErrorCode = static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo) |
                                          (static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo) << 16);
        LogInfo("RunGns(asdlkfadsf.bbcxzncvb, 0x%x)", expectedErrorCode);
        // TODO: pass 'expectedErrorCode' instead of 1, once the pipeline is fixed from running Init back to wsl.exe
        // it returns 2 (static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo))
        // as that's the lowest 16 bit value (unknown where the upper 16 bits are trimmed)
        // if temporarily change this back to expectedErrorCode, one can confirm from the stdout captured that the correct result was determined and returned by init.
        constexpr auto testErrorCode = ManualConnectivityValidation
                                           ? expectedErrorCode
                                           : static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo);
        NetworkTests::RunGns("asdlkfadsf.bbcxzncvb", AdapterId, LxGnsMessageConnectTestRequest, testErrorCode);
    }

    WSL2_TEST_METHOD(ConnectivityCheckTestNameResolvesButConnectivityFails)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        SKIP_TEST_UNSTABLE();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        const auto* ncsiDnsOnlyName = "dns.msftncsi.com";
        // v4 and v6 should succeed to resolve the name, but fail to connect,
        // as this NCSI name is registered in global DNS, but there's not HTTP endpoint for it

        // Windows
        const wsl::shared::conncheck::ConnCheckResult result =
            wsl::shared::conncheck::CheckConnection(ncsiDnsOnlyName, nullptr, "80");

        VERIFY_ARE_EQUAL(wsl::shared::conncheck::ConnCheckStatus::FailureSocketConnect, result.Ipv4Status);
        // v6 name resolution might fail, depending on the configuration
        VERIFY_IS_TRUE(
            (wsl::shared::conncheck::ConnCheckStatus::FailureGetAddrInfo == result.Ipv6Status) ||
            (wsl::shared::conncheck::ConnCheckStatus::FailureSocketConnect == result.Ipv6Status));

        constexpr int expectedErrorCode = static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureSocketConnect) |
                                          (static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureSocketConnect) << 16);
        LogInfo("RunGns(%hs, 0x%x)", ncsiDnsOnlyName, expectedErrorCode);
        // TODO: pass 'expectedErrorCode' instead of 1, once the pipeline is fixed from running Init back to wsl.exe
        // it returns 4 (static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureSocketConnect))
        // as that's the lowest 16 bit value (unknown where the upper 16 bits are trimmed)
        // if ManualConnectivityValidation is set true, one can confirm from the stdout captured that the correct result was determined and returned by init.
        constexpr auto testErrorCode = ManualConnectivityValidation
                                           ? expectedErrorCode
                                           : static_cast<int>(wsl::shared::conncheck::ConnCheckStatus::FailureSocketConnect);
        NetworkTests::RunGns(ncsiDnsOnlyName, AdapterId, LxGnsMessageConnectTestRequest, testErrorCode);
    }

    // Due to VM creation performance requirements, VM creation is allowed to finish even if all
    // networking state has not been mirrored yet. This introduces a race condition between the
    // mirroring of networking state and mirrored mode test case execution that relies on the
    // networking state being mirrored.
    //
    // This routine resolves the race condition by waiting for networking state to be mirrored into
    // the VM. Tracking all mirrored networking state is complicated, so we use a heuristic to
    // simplify: default routes have been observed to be mirrored last, so if they are present in
    // the VM then we consider mirroring to be completed.
    static void WaitForMirroredStateInLinux()
    {
        const bool hostConnectivityV4 = NetworkTests::HostHasInternetConnectivity(AF_INET);
        const bool hostConnectivityV6 = NetworkTests::HostHasInternetConnectivity(AF_INET6);

        Stopwatch<std::chrono::seconds> Watchdog(std::chrono::seconds(30));

        do
        {
            // Count how many interfaces have v4/v6 connectivity, as defined by having a gateway and at least 1 preferred address.
            int interfacesWithV4Connectivity = 0;
            int interfacesWithV6Connectivity = 0;

            // Get all interface info from the VM.
            for (const auto& i : NetworkTests::GetAllInterfaceStates())
            {
                if (i.Gateway.has_value())
                {
                    for (const auto& j : i.V4Addresses)
                    {
                        if (j.Preferred)
                        {
                            interfacesWithV4Connectivity++;
                            break;
                        }
                    }
                }
                if (i.V6Gateway.has_value())
                {
                    for (const auto& j : i.V6Addresses)
                    {
                        if (j.Preferred)
                        {
                            interfacesWithV6Connectivity++;
                            break;
                        }
                    }
                }
            }

            // Consider mirroring to be complete if we have the same v4/v6 connectivity in the VM as the host.
            if ((!hostConnectivityV4 || interfacesWithV4Connectivity > 0) && (!hostConnectivityV6 || interfacesWithV6Connectivity > 0))
            {
                break;
            }

            LogInfo("Waiting for mirrored state...");
        } while (Sleep(1000), !Watchdog.IsExpired());

        VERIFY_IS_FALSE(Watchdog.IsExpired());
    }

    static void AddHostRoute(DWORD ifIndex, const std::wstring& destination, const std::wstring& gateway, int metric)
    {
        LxsstuLaunchPowershellAndCaptureOutput(
            std::format(L"New-NetRoute -InterfaceIndex {} -DestinationPrefix {} -NextHop {} -RouteMetric {} -PolicyStore ActiveStore -Confirm:$false", ifIndex, destination, gateway, metric),
            0);
    }

    static void SetHostRouteMetric(const std::wstring& destination, const std::wstring& gateway, int metric)
    {
        LxsstuLaunchPowershellAndCaptureOutput(
            std::format(L"Set-NetRoute -DestinationPrefix {} -NextHop {} -RouteMetric {} -PolicyStore ActiveStore -Confirm:$false", destination, gateway, metric),
            0);
    }

    static void RemoveHostRoute(const std::wstring& destination)
    {
        // Best-effort cleanup: the route may not exist
        LxsstuLaunchPowershellAndCaptureOutput(
            std::format(L"try {{ Remove-NetRoute -DestinationPrefix {} -PolicyStore ActiveStore -Confirm:$false -ErrorAction SilentlyContinue }} catch {{}}; exit 0", destination),
            0);
    }

    static bool HostRouteExists(const std::wstring& destination)
    {
        auto [out, _] = LxsstuLaunchPowershellAndCaptureOutput(
            std::format(L"@(Get-NetRoute -DestinationPrefix {} -PolicyStore ActiveStore -ErrorAction SilentlyContinue).Count -gt 0", destination),
            0);
        return out.find(L"True") != std::wstring::npos;
    }

    static std::optional<NetworkTests::Route> FindMirroredRoute(
        ADDRESS_FAMILY family, const std::wstring& destination, const std::wstring& gateway, std::optional<int> metric = std::nullopt)
    {
        const auto state = family == AF_INET ? NetworkTests::GetIpv4RoutingTableState() : NetworkTests::GetIpv6RoutingTableState();
        for (const auto& route : state.Routes)
        {
            if (route.Prefix == destination && route.Via == gateway && (!metric.has_value() || route.Metric == metric.value()))
            {
                return route;
            }
        }

        return std::nullopt;
    }

    static bool WaitForMirroredRoute(
        ADDRESS_FAMILY family, const std::wstring& destination, const std::wstring& gateway, bool shouldExist, std::optional<int> metric = std::nullopt)
    {
        Stopwatch<std::chrono::seconds> Watchdog(std::chrono::seconds(10));
        do
        {
            if (FindMirroredRoute(family, destination, gateway, metric).has_value() == shouldExist)
            {
                return true;
            }
        } while (Sleep(1000), !Watchdog.IsExpired());

        return false;
    }

    // Adds a host route using RFC 5737 / RFC 3849 documentation ranges (safe to add without
    // affecting host connectivity), then updates its metric, gateway, and destination, verifying each change mirrors into Linux.
    static void VerifyHostRouteMirroring(ADDRESS_FAMILY family)
    {
        const bool v4 = family == AF_INET;
        const DWORD ifIndex = NetworkTests::GetBestInterfaceIndex(family);

        const std::wstring destinationA = v4 ? L"192.0.2.0/24" : L"2001:db8:1::/64";
        const std::wstring destinationB = v4 ? L"198.51.100.0/24" : L"2001:db8:2::/64";
        const std::wstring gatewayA = v4 ? L"192.0.2.1" : L"2001:db8:1::1";
        const std::wstring gatewayB = v4 ? L"192.0.2.2" : L"2001:db8:1::2";
        constexpr int metricA = 100;
        constexpr int metricB = 500;

        VERIFY_IS_FALSE(HostRouteExists(destinationA));
        VERIFY_IS_FALSE(HostRouteExists(destinationB));

        auto cleanup = wil::scope_exit([&] {
            RemoveHostRoute(destinationA);
            RemoveHostRoute(destinationB);
        });

        AddHostRoute(ifIndex, destinationA, gatewayA, metricA);
        // The mirrored metric is the host route metric plus the interface metric, so its absolute value
        // isn't known up front. Capture the baseline without a metric filter, then assert relative changes.
        VERIFY_IS_TRUE(WaitForMirroredRoute(family, destinationA, gatewayA, true));
        const auto initialRoute = FindMirroredRoute(family, destinationA, gatewayA);
        VERIFY_IS_TRUE(initialRoute.has_value());

        SetHostRouteMetric(destinationA, gatewayA, metricB);
        VERIFY_IS_TRUE(WaitForMirroredRoute(family, destinationA, gatewayA, true, initialRoute->Metric + (metricB - metricA)));

        RemoveHostRoute(destinationA);
        AddHostRoute(ifIndex, destinationA, gatewayB, metricB);
        VERIFY_IS_TRUE(WaitForMirroredRoute(family, destinationA, gatewayB, true));
        VERIFY_IS_TRUE(WaitForMirroredRoute(family, destinationA, gatewayA, false));

        RemoveHostRoute(destinationA);
        AddHostRoute(ifIndex, destinationB, gatewayB, metricB);
        VERIFY_IS_TRUE(WaitForMirroredRoute(family, destinationB, gatewayB, true));
        VERIFY_IS_TRUE(WaitForMirroredRoute(family, destinationA, gatewayB, false));
    }

    WSL2_TEST_METHOD(DnsResolutionBasic)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        NetworkTests::VerifyDnsResolutionBasic();
    }

    WSL2_TEST_METHOD(DnsResolutionDig)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        NetworkTests::VerifyDnsResolutionDig();
    }

    WSL2_TEST_METHOD(DnsResolutionRecordTypes)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        NetworkTests::VerifyDnsResolutionRecordTypes();
    }

    WSL2_TEST_METHOD(MirroredFallbackToNatWhenIpv6Disabled)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        // Set the registry key to disable IPv6 globally on the host.
        RegistryKeyChange<DWORD> disableIpv6(
            HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\Tcpip6\\Parameters", L"DisabledComponents", 0xFF);

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        // Force a restart so we re-evaluate the networking mode with the regkey set.
        WslShutdown();

        // Verify WSL is actually running in NAT mode.
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"wslinfo --networking-mode | grep -iF 'nat'"), 0u);

        // The effective NAT mode must use the selected owner or per-user identity.
        const auto network = wsl::core::networking::OpenNetwork(GetCurrentUserNatNetworkId());
        VERIFY_IS_TRUE(network.get() != nullptr);
    }

    static std::vector<wil::unique_socket> FragmentHostPortRange(int Interval)
    {
        std::vector<wil::unique_socket> sockets;
        for (int port = 1024; port <= UINT16_MAX; port += Interval)
        {
            wil::unique_socket hostSocket(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
            THROW_LAST_ERROR_IF(!hostSocket);

            const int exclusive = 1;
            THROW_LAST_ERROR_IF(
                setsockopt(hostSocket.get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) ==
                SOCKET_ERROR);

            SOCKADDR_IN address{};
            address.sin_family = AF_INET;
            address.sin_port = htons(static_cast<uint16_t>(port));
            address.sin_addr.s_addr = htonl(INADDR_ANY);
            if (bind(hostSocket.get(), reinterpret_cast<const SOCKADDR*>(&address), sizeof(address)) == SOCKET_ERROR)
            {
                continue;
            }

            sockets.emplace_back(std::move(hostSocket));
        }

        return sockets;
    }

    WSL2_TEST_METHOD(EphemeralPortRangeFallback)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WslShutdown();

        auto sockets = FragmentHostPortRange(1024);
        auto shutdown = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [] { WslShutdown(); });

        auto [networkingMode, warnings] = LxsstuLaunchWslAndCaptureOutput(L"wslinfo --networking-mode", 0);
        VERIFY_ARE_EQUAL(wsl::shared::string::Trim(networkingMode), L"mirrored");
        VERIFY_ARE_EQUAL(std::format(L"wsl: {}\r\n", wsl::shared::Localization::MessageMirroredNetworkingReducedPortRange(512, 4096)), warnings);

        auto [range, rangeWarnings] = LxsstuLaunchWslAndCaptureOutput(L"cat /proc/sys/net/ipv4/ip_local_port_range", 0);
        std::wistringstream rangeStream(range);
        int rangeStart = 0;
        int rangeEnd = 0;
        VERIFY_IS_TRUE(static_cast<bool>(rangeStream >> rangeStart >> rangeEnd));
        VERIFY_ARE_EQUAL(rangeEnd - rangeStart + 1, 512);
    }

    WSL2_TEST_METHOD(EphemeralPortRangeAllocationFailure)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WslShutdown();

        auto sockets = FragmentHostPortRange(512);
        auto shutdown = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [] { WslShutdown(); });

        auto [networkingMode, warnings] = LxsstuLaunchWslAndCaptureOutput(L"wslinfo --networking-mode", 0);
        VERIFY_ARE_EQUAL(wsl::shared::string::Trim(networkingMode), L"none");
        const auto expectedWarnings = std::format(
            L"wsl: {}\r\nwsl: {}wsl: {}\r\n",
            wsl::shared::Localization::MessageMirroredNetworkingPortRangeAllocationFailed(512),
            FormatErrorMessage(
                L"An internal error occurred. ", L"CreateInstance/CreateVm/ConfigureNetworking/ERROR_INTERNAL_ERROR"),
            wsl::shared::Localization::MessageNetworkInitializationFailedFallback2(
                ToString(wsl::core::NetworkingMode::Mirrored), ToString(wsl::core::NetworkingMode::None)));
        VERIFY_ARE_EQUAL(expectedWarnings, warnings);
    }

    WSL2_TEST_METHOD(I386BindIsTracked)
    {
        SKIP_TEST_ARM64();
        MIRRORED_NETWORKING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        WaitForMirroredStateInLinux();

        NetworkTests::VerifyI386PortIsTracked(true);
    }

    static std::string CaptureNetworkChange(const std::function<void()>& change)
    {
        auto [readPipe, writePipe] = wsl::windows::common::wslutil::OpenAnonymousPipe(0, true, false);
        VERIFY_WIN32_BOOL_SUCCEEDED(SetHandleInformation(writePipe.get(), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT));

        auto command = LxssGenerateWslCommandLine(L"ip -o monitor label address route");
        NetworkTests::unique_kill_process monitor(LxsstuStartProcess(command.data(), nullptr, writePipe.get(), writePipe.get()));
        writePipe.reset();
        PartialHandleRead events{readPipe.get()};

        const auto waitForMarker = [&] {
            GUID markerId{};
            VERIFY_SUCCEEDED(CoCreateGuid(&markerId));
            const auto markerTable = 10000 + markerId.Data1 % 1000000000;
            const auto markerRoute = std::format(L"unreachable 192.0.2.255/32 table {}", markerTable);
            const auto markerEvent = std::format("table {} ", markerTable);
            VERIFY_NO_THROW(wsl::shared::retry::RetryWithTimeout<void>(
                [&] {
                    VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip -4 route add " + markerRoute), 0u);
                    VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip -4 route del " + markerRoute), 0u);
                    THROW_HR_IF_MSG(
                        E_PENDING,
                        events.GetData().find(markerEvent) == std::string::npos,
                        "The network monitor did not observe the marker route");
                },
                std::chrono::milliseconds(100),
                std::chrono::seconds(10),
                [] { return wil::ResultFromCaughtException() == E_PENDING; }));
        };

        waitForMarker();
        const auto start = events.GetData().size();
        change();
        waitForMarker();
        const auto output = events.GetData().substr(start);
        LogInfo("Network events:\r\n%ls", NetworkTests::FixLineEndings(wsl::shared::string::MultiByteToWide(output)).c_str());
        return output;
    }

    static void SetHostInterfaceMetric(DWORD ifIndex, ADDRESS_FAMILY family, ULONG metric, bool automaticMetric = false)
    {
        const auto metricOptions =
            automaticMetric ? L"-AutomaticMetric Enabled" : std::format(L"-AutomaticMetric Disabled -InterfaceMetric {}", metric);
        LxsstuLaunchPowershellAndCaptureOutput(
            std::format(L"Set-NetIPInterface -InterfaceIndex {} -AddressFamily {} {} -PolicyStore ActiveStore -Confirm:$false -ErrorAction Stop", ifIndex, family == AF_INET ? L"IPv4" : L"IPv6", metricOptions));
    }

    static void VerifyHostInterfaceMetricChange(ADDRESS_FAMILY family)
    {
        const bool v4 = family == AF_INET;
        constexpr int routeMetric = 100;
        constexpr int initialMetric = 30;
        constexpr int higherMetric = 35;
        constexpr int lowerMetric = 25;
        const DWORD ifIndex = NetworkTests::GetBestInterfaceIndex(family);
        const ADDRESS_FAMILY otherFamily = v4 ? AF_INET6 : AF_INET;
        MIB_IPINTERFACE_ROW originalInterface{};
        originalInterface.Family = family;
        originalInterface.InterfaceIndex = ifIndex;
        VERIFY_ARE_EQUAL(GetIpInterfaceEntry(&originalInterface), (ULONG)NO_ERROR);

        MIB_IPINTERFACE_ROW otherInterface{};
        otherInterface.Family = otherFamily;
        otherInterface.InterfaceIndex = ifIndex;
        const auto otherResult = GetIpInterfaceEntry(&otherInterface);
        if (otherResult != ERROR_NOT_FOUND && otherResult != ERROR_FILE_NOT_FOUND)
        {
            VERIFY_WIN32_SUCCEEDED(otherResult);
        }
        const bool adjustOtherMetric = otherResult == NO_ERROR && otherInterface.Metric < higherMetric;
        auto restoreOtherMetric = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] {
            if (adjustOtherMetric)
            {
                SetHostInterfaceMetric(ifIndex, otherFamily, otherInterface.Metric, otherInterface.UseAutomaticMetric);
            }
        });
        auto restoreMetric = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] {
            SetHostInterfaceMetric(ifIndex, family, originalInterface.Metric, originalInterface.UseAutomaticMetric);
        });

        if (adjustOtherMetric)
        {
            SetHostInterfaceMetric(ifIndex, otherFamily, higherMetric);
        }
        SetHostInterfaceMetric(ifIndex, family, initialMetric);

        const std::wstring destination = v4 ? L"192.0.2.0/24" : L"2001:db8:1::/64";
        const std::wstring gateway = v4 ? L"192.0.2.1" : L"2001:db8:1::1";
        VERIFY_IS_FALSE(HostRouteExists(destination));
        auto cleanupRoute = wil::scope_exit([&] { RemoveHostRoute(destination); });
        AddHostRoute(ifIndex, destination, gateway, routeMetric);
        const auto device = wsl::shared::retry::RetryWithTimeout<std::wstring>(
            [&] {
                const auto route = FindMirroredRoute(family, destination, gateway, routeMetric + initialMetric);
                THROW_HR_IF_MSG(E_PENDING, !route, "Waiting for the initial interface metric to be mirrored");
                return route->Device;
            },
            std::chrono::milliseconds(100),
            std::chrono::seconds(10),
            [] { return wil::ResultFromCaughtException() == E_PENDING; });

        const auto [addresses, warnings] =
            LxsstuLaunchWslAndCaptureOutput(std::format(L"ip -{} -o address show dev {}", v4 ? 4 : 6, device), 0);
        VERIFY_IS_FALSE(addresses.empty(), L"The mirrored interface must have an address before changing its metric");
        const auto guestIndex = std::stoul(addresses);

        const auto events = CaptureNetworkChange([&] {
            for (const int metric : {higherMetric, lowerMetric})
            {
                SetHostInterfaceMetric(ifIndex, family, metric);
                VERIFY_IS_TRUE(WaitForMirroredRoute(family, destination, gateway, true, routeMetric + metric));
            }
        });
        VERIFY_ARE_EQUAL(
            std::string::npos,
            events.find(std::format("[ADDR]Deleted {}:", guestIndex)),
            L"A metric-only change must not delete addresses");
    }

    WSL2_TEST_METHOD(InterfaceMetricChangePreservesAddressesV4)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        if (!NetworkTests::HostHasInternetConnectivity(AF_INET))
        {
            LogSkipped("Host does not have IPv4 internet connectivity. Skipping...");
            return;
        }

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        VerifyHostInterfaceMetricChange(AF_INET);
    }

    WSL2_TEST_METHOD(InterfaceMetricChangePreservesAddressesV6)
    {
        MIRRORED_NETWORKING_TEST_ONLY();

        if (!NetworkTests::HostHasInternetConnectivity(AF_INET6))
        {
            LogSkipped("Host does not have IPv6 internet connectivity. Skipping...");
            return;
        }

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Mirrored}));
        VerifyHostInterfaceMetricChange(AF_INET6);
    }
};

class BridgedTests
{
    WSL_TEST_CLASS(BridgedTests)

    std::optional<WslConfigChange> m_config;

    TEST_CLASS_SETUP(TestClassSetup)
    {
        VERIFY_ARE_EQUAL(LxsstuInitialize(false), TRUE);

        if (LxsstuVmMode())
        {
            if (!DefaultSwitchExists())
            {
                LogSkipped("Bridged networking requires the Default Switch. Skipping test class...");
                return true;
            }

            m_config.emplace(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Bridged, .vmSwitch = L"Default Switch"}));
        }

        return true;
    }

    TEST_CLASS_CLEANUP(TestClassCleanup)
    {
        m_config.reset();

        VERIFY_NO_THROW(LxsstuUninitialize(false));

        return true;
    }

    WSL2_TEST_METHOD(Basic)
    {
        WINDOWS_11_TEST_ONLY();

        // There's no way to guarantee that an external switch will work in the test environment
        // So this test just validates that the VM successfully starts.
        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Bridged, .vmSwitch = L"Default Switch"}));

        // Verify that ipv6 is disabled by default.
        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"cat /proc/sys/net/ipv6/conf/all/disable_ipv6");
        VERIFY_ARE_EQUAL(L"1\n", out);
    }

    WSL2_TEST_METHOD(CustomMac)
    {
        WINDOWS_11_TEST_ONLY();

        constexpr auto mac = L"aa:bb:cc:dd:ee:ff";
        m_config->Update(LxssGenerateTestConfig(
            {.networkingMode = wsl::core::NetworkingMode::Bridged, .vmSwitch = L"Default Switch", .macAddress = mac}));

        VERIFY_ARE_EQUAL(mac, GetMacAddress());
    }

    WSL2_TEST_METHOD(CustomMacDashes)
    {
        WINDOWS_11_TEST_ONLY();

        // Note: The SynthNic fails to start if the first byte of the mac address is 0xff.

        std::wstring mac = L"ee-ee-dd-cc-bb-aa";
        m_config->Update(LxssGenerateTestConfig(
            {.networkingMode = wsl::core::NetworkingMode::Bridged, .vmSwitch = L"Default Switch", .macAddress = mac}));

        std::replace(mac.begin(), mac.end(), L'-', L':');
        VERIFY_ARE_EQUAL(mac, GetMacAddress());
    }

    WSL2_TEST_METHOD(Ipv6)
    {
        WINDOWS_11_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig(
            {.networkingMode = wsl::core::NetworkingMode::Bridged, .vmSwitch = L"Default Switch", .ipv6 = true}));

        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"cat /proc/sys/net/ipv6/conf/all/disable_ipv6");
        VERIFY_ARE_EQUAL(L"0\n", out);
    }

    WSL2_TEST_METHOD(SmokeTest)
    {
        WINDOWS_11_TEST_ONLY();

        if (!NetworkTests::HostHasInternetConnectivity(AF_INET) && !NetworkTests::HostHasInternetConnectivity(AF_INET6))
        {
            LogSkipped("Host does not have internet connectivity. Skipping...");
            return;
        }

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Bridged, .vmSwitch = L"Default Switch"}));

        // Verify that we have a working connection
        NetworkTests::GuestClient(L"tcp-connect:bing.com:80");
    }

    WSL2_TEST_METHOD(InternetConnectivityV4)
    {
        WINDOWS_11_TEST_ONLY();

        if (!NetworkTests::HostHasInternetConnectivity(AF_INET))
        {
            LogSkipped("Host does not have IPv4 internet connectivity. Skipping...");
            return;
        }

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Bridged, .vmSwitch = L"Default Switch"}));

        NetworkTests::GuestClient(L"tcp4-connect:bing.com:80");
    }

    WSL2_TEST_METHOD(InternetConnectivityV6)
    {
        WINDOWS_11_TEST_ONLY();

        if (!NetworkTests::HostHasInternetConnectivity(AF_INET6))
        {
            LogSkipped("Host does not have IPv6 internet connectivity. Skipping...");
            return;
        }

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Bridged, .vmSwitch = L"Default Switch"}));

        NetworkTests::GuestClient(L"tcp6-connect:bing.com:80");
    }
};

class ConsommeTests
{
    WSL_TEST_CLASS(ConsommeTests)

    std::optional<WslConfigChange> m_config;

    TEST_CLASS_SETUP(TestClassSetup)
    {
        VERIFY_ARE_EQUAL(LxsstuInitialize(false), TRUE);

        // Build the Linux unit tests used by the port tracking tests.
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(LXSST_TESTS_INSTALL_COMMAND_LINE), (DWORD)0);

        if (LxsstuVmMode())
        {
            m_config.emplace(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));
        }

        return true;
    }

    TEST_CLASS_CLEANUP(TestClassCleanup)
    {
        m_config.reset();

        VERIFY_NO_THROW(LxsstuUninitialize(false));

        return true;
    }

    WSL2_TEST_METHOD(SmokeTest)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        // Verify that we have a working connection
        NetworkTests::GuestClient(L"tcp-connect:bing.com:80");
    }

    WSL2_TEST_METHOD(InternetConnectivityV4)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        if (!NetworkTests::HostHasInternetConnectivity(AF_INET))
        {
            LogSkipped("Host does not have IPv4 internet connectivity. Skipping...");
            return;
        }

        NetworkTests::GuestClient(L"tcp4-connect:bing.com:80");
    }

    WSL2_TEST_METHOD(InternetConnectivityV6)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        if (!NetworkTests::HostHasInternetConnectivity(AF_INET6))
        {
            LogSkipped("Host does not have IPv6 internet connectivity. Skipping...");
            return;
        }

        NetworkTests::WaitForIpv6DefaultRoute();

        NetworkTests::GuestClient(L"tcp6-connect:bing.com:80");
    }

    WSL2_TEST_METHOD(Configuration)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        const auto state = NetworkTests::GetInterfaceState(L"eth0");
        VERIFY_IS_FALSE(state.V4Addresses.empty());
        VERIFY_IS_TRUE(state.Gateway.has_value());

        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"cat /etc/resolv.conf", 0);
        const std::wregex pattern(L"(.|\\n)*nameserver [0-9. ]+(.|\\n)*");

        VERIFY_IS_TRUE(std::regex_match(out, pattern));

        // Verify that /etc/resolv.conf contains a 'search' line if the host has DNS suffixes
        auto [suffixOut, suffixErr] = LxsstuLaunchPowershellAndCaptureOutput(
            L"(@((Get-DnsClientGlobalSetting).SuffixSearchList) + @((Get-DnsClient).ConnectionSpecificSuffix) | Where-Object "
            L"{$_}).Count");
        if (_wtoi(suffixOut.c_str()) > 0)
        {
            VERIFY_IS_TRUE(out.find(L"search ") != std::wstring::npos);
        }
    }

    WSL2_TEST_METHOD(ConfigurationNoIpv6)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme, .kernelCommandLine = L"ipv6.disable=1"}));

        auto [networkingMode, warnings] = LxsstuLaunchWslAndCaptureOutput(L"wslinfo --networking-mode", 0);
        VERIFY_IS_TRUE(warnings.empty());
        VERIFY_ARE_EQUAL(wsl::shared::string::Trim(networkingMode), L"consomme");
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"test -d /proc/sys/net/ipv6"), 1L);

        const auto state = NetworkTests::GetInterfaceState(L"eth0");
        VERIFY_IS_TRUE(state.Up);
        VERIFY_IS_FALSE(state.V4Addresses.empty());
        VERIFY_IS_TRUE(state.V6Addresses.empty());
        VERIFY_IS_TRUE(state.Gateway.has_value());

        const auto loopbackState = NetworkTests::GetInterfaceState(L"loopback0");
        VERIFY_IS_TRUE(loopbackState.Up);
        VERIFY_ARE_EQUAL(loopbackState.V4Addresses.size(), 1u);
        VERIFY_ARE_EQUAL(loopbackState.V4Addresses[0].Address, L"169.254.73.250");
        VERIFY_ARE_EQUAL(loopbackState.V4Addresses[0].PrefixLength, 28u);
        VERIFY_IS_TRUE(loopbackState.V6Addresses.empty());
    }

    WSL2_TEST_METHOD(ValidateMacAddress)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        // eth0 should have wsldevicehost's default client MAC. Update if that default changes.
        VERIFY_ARE_EQUAL(GetMacAddress(L"eth0"), std::wstring(L"00:00:00:00:01:00"));
    }

    WSL2_TEST_METHOD(GuestPortIsReleased)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        // Make sure the VM doesn't time out
        WslKeepAlive keepAlive;

        {
            auto hostPort = NetworkTests::BindHostPort(1234, SOCK_STREAM, IPPROTO_TCP, true, false, false, std::chrono::minutes(2));
            VERIFY_ARE_EQUAL(listen(hostPort.get(), SOMAXCONN), 0);
            VERIFY_ARE_EQUAL(
                LxsstuLaunchWsl(L"perl -MSocket -MErrno=EADDRINUSE -e '"
                                L"socket(my $s,AF_INET,SOCK_STREAM,0) or die \"socket: $!\\n\";"
                                L"bind($s,sockaddr_in(1234,INADDR_ANY)) and die \"bind unexpectedly succeeded\\n\";"
                                L"$!{EADDRINUSE} or die \"expected EADDRINUSE: $!\\n\";"
                                L"my ($port)=sockaddr_in(getsockname($s));"
                                L"$port==0 or die \"failed bind assigned port $port\\n\";'"),
                0L);
        }

        {
            auto guestProcess = NetworkTests::BindGuestPort(L"TCP4-LISTEN:1234", true);
            NetworkTests::BindHostPort(1234, SOCK_STREAM, IPPROTO_TCP, false);
        }

        wsl::shared::retry::RetryWithTimeout<void>(
            [&]() {
                const wil::unique_socket listenSocket(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
                THROW_HR_IF(E_ABORT, !listenSocket);

                SOCKADDR_IN Address{};
                Address.sin_family = AF_INET;
                Address.sin_port = htons(1234);
                THROW_HR_IF(E_FAIL, bind(listenSocket.get(), reinterpret_cast<SOCKADDR*>(&Address), sizeof(Address)) == SOCKET_ERROR);
            },
            std::chrono::seconds(1),
            std::chrono::minutes(2));
    }

    WSL2_TEST_METHOD(LoopbackGuestToHost)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        // Verify guest can connect to host on loopback (TCP only, UDP not supported)
        NetworkTests::VerifyLoopbackGuestToHost(L"127.0.0.1", IPPROTO_TCP);
        NetworkTests::VerifyLoopbackGuestToHost(L"0.0.0.0", IPPROTO_TCP);
        // TODO: enable when v6 loopback is supported
        // NetworkTests::VerifyLoopbackGuestToHost(L"::1", IPPROTO_TCP);
        // NetworkTests::VerifyLoopbackGuestToHost(L"::", IPPROTO_TCP);
    }

    WSL2_TEST_METHOD(UdpBindDoesNotPreventTcpBind)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        auto tcpPort = NetworkTests::BindGuestPort(L"TCP4-LISTEN:1234", true);
        auto udpPort = NetworkTests::BindGuestPort(L"UDP4-LISTEN:1234", true);
    }

    WSL2_TEST_METHOD(HostUdpBindDoesNotPreventGuestTcpBind)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        auto udpPort = NetworkTests::BindHostPort(2345, SOCK_DGRAM, IPPROTO_UDP, true);
        auto tcpPort = NetworkTests::BindGuestPort(L"TCP4-LISTEN:2345", true);
    }

    WSL2_TEST_METHOD(WildcardAndLoopbackRebindAfterClose)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        const auto bindAndClose = [](uint16_t port, std::wstring_view address) {
            auto [listener, read] =
                NetworkTests::BindGuestPort(std::format(L"TCP4-LISTEN:{},bind={},accept-timeout=0.001", port, address), true);
            VERIFY_ARE_EQUAL(WaitForSingleObject(listener.m_process.get(), 30000), WAIT_OBJECT_0);
        };

        bindAndClose(12345, L"0.0.0.0");
        bindAndClose(12345, L"127.0.0.1");

        bindAndClose(12346, L"127.0.0.1");
        bindAndClose(12346, L"0.0.0.0");
    }

    WSL2_TEST_METHOD(GuestOnlyAddressBind)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        WslKeepAlive keepAlive;
        constexpr auto c_ipv4Address = L"192.0.2.1";
        constexpr auto c_ipv6Address = L"2001:db8::1";

        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link add bind-test type bridge"), 0L);

        auto cleanup =
            wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [] { VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link delete bind-test"), 0L); });

        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(std::format(L"ip addr add {}/32 dev bind-test", c_ipv4Address)), 0L);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(std::format(L"ip -6 addr add {}/128 dev bind-test nodad", c_ipv6Address)), 0L);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"ip link set bind-test up"), 0L);

        const std::map<std::wstring, std::wstring> cases = {
            {std::format(L"TCP4-LISTEN:1234,bind={}", c_ipv4Address), std::format(L"TCP4-CONNECT:{}:1234,connect-timeout=5", c_ipv4Address)},
            {std::format(L"UDP4-LISTEN:1234,bind={}", c_ipv4Address), std::format(L"UDP4-SENDTO:{}:1234", c_ipv4Address)},
            {std::format(L"TCP6-LISTEN:1235,bind=[::ffff:{}],ipv6only=0", c_ipv4Address),
             std::format(L"TCP4-CONNECT:{}:1235,connect-timeout=5", c_ipv4Address)},
            {std::format(L"UDP6-LISTEN:1235,bind=[::ffff:{}],ipv6only=0", c_ipv4Address), std::format(L"UDP4-SENDTO:{}:1235", c_ipv4Address)},
            {std::format(L"TCP6-LISTEN:1237,bind=[{}],ipv6only=1", c_ipv6Address),
             std::format(L"TCP6-CONNECT:[{}]:1237,connect-timeout=5", c_ipv6Address)},
            {std::format(L"UDP6-LISTEN:1237,bind=[{}],ipv6only=1", c_ipv6Address), std::format(L"UDP6-SENDTO:[{}]:1237", c_ipv6Address)},
        };

        for (const auto& [bindSpec, connectSpec] : cases)
        {
            auto [process, read] = NetworkTests::BindGuestPort(std::format(L"-u -T5 {}", bindSpec), true);

            VERIFY_ARE_EQUAL(LxsstuLaunchWsl(std::format(L"echo guest-only | socat -T5 -u - {}", connectSpec)), 0L);

            VERIFY_ARE_EQUAL(WaitForSingleObject(process.m_process.get(), 60 * 1000), WAIT_OBJECT_0);
            VERIFY_ARE_EQUAL(ReadToString(read.get()), std::string("guest-only\n"));
        }

        // Validate the binding addresses that the guest doesn't have fails.
        {
            const auto [output, error] = LxsstuLaunchWslAndCaptureOutput(L"socat TCP4-LISTEN:1236,bind=1.1.1.1 STDOUT", 1);
            VERIFY_IS_TRUE(output.empty());
            VERIFY_ARE_NOT_EQUAL(error.find(L"Cannot assign requested address"), std::wstring::npos);
        }
    }

    static auto SetTestEphemeralPortRange()
    {
        auto [originalRange, _] = LxsstuLaunchWslAndCaptureOutput(L"cat /proc/sys/net/ipv4/ip_local_port_range", 0);
        originalRange = wsl::shared::string::Trim(originalRange);

        auto revert = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [originalRange = std::move(originalRange)] {
            VERIFY_ARE_EQUAL(LxsstuLaunchWsl(std::format(L"echo '{}' > /proc/sys/net/ipv4/ip_local_port_range", originalRange)), 0);
        });

        // Keep anonymous guest binds out of the host's ephemeral port range, where an existing host bind
        // would prevent consomme from forwarding the selected port.
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"echo '1234 1239' > /proc/sys/net/ipv4/ip_local_port_range"), 0);

        return revert;
    }

    WSL2_TEST_METHOD(PortZeroBindIsTracked)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        auto revertEphemeralPortRange = SetTestEphemeralPortRange();

        NetworkTests::VerifyPortZeroBindIsTracked();

        NetworkTests::VerifyPortZeroBindFromThreadIsTracked();
    }

    WSL2_TEST_METHOD(ListenWithoutBindIsTracked)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        auto revertEphemeralPortRange = SetTestEphemeralPortRange();

        NetworkTests::VerifyListenWithoutBindIsTracked();
    }

    WSL2_TEST_METHOD(PortZeroRebindSucceeds)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        auto revertEphemeralPortRange = SetTestEphemeralPortRange();

        NetworkTests::VerifyPortZeroRebindSucceeds();
    }

    WSL2_TEST_METHOD(MappedIpv4Forwarding)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));
        WslKeepAlive keepAlive;

        constexpr uint16_t c_port = 1234;
        for (const auto* address : {L"::ffff:127.0.0.1", L"::ffff:0.0.0.0"})
        {
            {
                auto [guestProcess, read] =
                    NetworkTests::BindGuestPort(std::format(L"TCP6-LISTEN:{},bind={},ipv6only=0", c_port, address), true);
                // Note: expect failure.
                NetworkTests::BindHostPort(c_port, SOCK_STREAM, IPPROTO_TCP, false, false, true);
                NetworkTests::ValidateLocalhostRelayTraffic(AF_INET, read.get());
            }

            NetworkTests::VerifyNotBoundLoopback(c_port, false);
            auto hostSocket = NetworkTests::BindHostPort(c_port, SOCK_STREAM, IPPROTO_TCP, true, false, false, std::chrono::minutes(2));
            VERIFY_ARE_EQUAL(listen(hostSocket.get(), SOMAXCONN), 0);
        }
    }

    WSL2_TEST_METHOD(HttpProxySimple)
    {
        CONSOMME_TEST_ONLY();
        WINHTTP_PROXY_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme, .autoProxy = true}));
        NetworkTests::VerifyHttpProxySimple();
    }

    WSL2_TEST_METHOD(HttpProxyLoopback)
    {
        CONSOMME_TEST_ONLY();
        WINHTTP_PROXY_TEST_ONLY();

        const auto config = LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme, .autoProxy = true});
        auto restoreProxySettings = wil::scope_exit([&] { NetworkTests::ClearHttpProxySettings(true); });
        NetworkTests::SetHttpProxySettings(NetworkTests::c_httpProxyLocalhostv4, L"", L"", true);

        for (const bool localhostForwarding : {true, false})
        {
            m_config->Update(config + std::format(L"localhostForwarding={}\n", localhostForwarding));
            NetworkTests::VerifyHttpProxyEnvVariables(localhostForwarding ? NetworkTests::c_httpProxyLocalhostv4 : L"", L"", L"");
        }
    }

    WSL2_TEST_METHOD(ConfigurationV6)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        if (!NetworkTests::HostHasInternetConnectivity(AF_INET6))
        {
            LogSkipped("Host does not have IPv6 internet connectivity. Skipping...");
            return;
        }

        // Wait for the device host to send an IPv6 Router Advertisement
        // before querying the interface state.
        NetworkTests::WaitForIpv6DefaultRoute();

        const auto state = NetworkTests::GetInterfaceState(L"eth0");

        // Verify that the guest has a global IPv6 address assigned
        VERIFY_IS_FALSE(state.V6Addresses.empty());

        // Verify that the guest has an IPv6 default gateway
        VERIFY_IS_TRUE(state.V6Gateway.has_value());

        // Verify the guest IPv6 address matches the host global IPv6 address
        const auto adapterAddresses = NetworkTests::GetAdapterAddresses(AF_INET6);
        DWORD bestIndex = 0;
        SOCKADDR_IN6 dest{};
        dest.sin6_family = AF_INET6;
        InetPtonW(AF_INET6, L"2001:4860:4860::8888", &dest.sin6_addr);
        VERIFY_ARE_EQUAL(NO_ERROR, GetBestInterfaceEx(reinterpret_cast<SOCKADDR*>(&dest), &bestIndex));

        for (auto* adapter = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(adapterAddresses.data()); adapter != nullptr;
             adapter = adapter->Next)
        {
            if (adapter->IfIndex != bestIndex)
            {
                continue;
            }

            for (auto* unicast = adapter->FirstUnicastAddress; unicast != nullptr; unicast = unicast->Next)
            {
                if (unicast->Address.lpSockaddr->sa_family != AF_INET6)
                {
                    continue;
                }

                const auto& sin6 = *reinterpret_cast<SOCKADDR_IN6*>(unicast->Address.lpSockaddr);
                if (IN6_IS_ADDR_LINKLOCAL(&sin6.sin6_addr) || IN6_IS_ADDR_LOOPBACK(&sin6.sin6_addr))
                {
                    continue;
                }

                SOCKADDR_INET hostAddr{};
                hostAddr.Ipv6 = sin6;
                const auto hostAddrString = wsl::windows::common::string::SockAddrInetToWstring(hostAddr);

                // The host address may not be at index 0 due to SLAAC addresses from RA
                bool addressFound = false;
                for (const auto& v6Addr : state.V6Addresses)
                {
                    if (v6Addr.Address == hostAddrString)
                    {
                        addressFound = true;
                        break;
                    }
                }
                VERIFY_IS_TRUE(addressFound);
                break;
            }

            break;
        }
    }

    WSL2_TEST_METHOD(GuestPortIsReleasedV6)
    {
        CONSOMME_TEST_ONLY();
        WINDOWS_11_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        // Make sure the VM doesn't time out
        WslKeepAlive keepAlive;

        {
            auto guestProcess = NetworkTests::BindGuestPort(L"TCP6-LISTEN:1234,bind=::", true);
            NetworkTests::BindHostPort(1234, SOCK_STREAM, IPPROTO_TCP, false, true);
        }

        wsl::shared::retry::RetryWithTimeout<void>(
            [&]() {
                const wil::unique_socket listenSocket(socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP));
                THROW_HR_IF(E_ABORT, !listenSocket);

                SOCKADDR_IN6 Address{};
                Address.sin6_family = AF_INET6;
                Address.sin6_port = htons(1234);
                THROW_HR_IF(E_FAIL, bind(listenSocket.get(), reinterpret_cast<SOCKADDR*>(&Address), sizeof(Address)) == SOCKET_ERROR);
            },
            std::chrono::seconds(1),
            std::chrono::minutes(2));
    }

    WSL2_TEST_METHOD(I386BindIsTracked)
    {
        SKIP_TEST_ARM64();
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));
        NetworkTests::VerifyI386PortIsTracked(true);
    }

    WSL2_TEST_METHOD(I386ListenWithoutBindIsTracked)
    {
        SKIP_TEST_ARM64();
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));
        auto revertEphemeralPortRange = SetTestEphemeralPortRange();
        NetworkTests::VerifyI386PortIsTracked(false);
    }

    WSL2_TEST_METHOD(ConfigurationV6DnsServers)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme}));

        if (!NetworkTests::HostHasInternetConnectivity(AF_INET6))
        {
            LogSkipped("Host does not have IPv6 internet connectivity. Skipping...");
            return;
        }

        if (!NetworkTests::HostHasIpv6DnsServers())
        {
            LogSkipped("Host does not have IPv6 DNS servers configured. Skipping...");
            return;
        }

        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"cat /etc/resolv.conf", 0);

        // Verify that /etc/resolv.conf contains at least one IPv6 nameserver
        const std::wregex v6Pattern(L"(.|\\n)*nameserver [0-9a-fA-F:]+\\n(.|\\n)*");
        VERIFY_IS_TRUE(std::regex_match(out, v6Pattern));
    }

    WSL2_TEST_METHOD(DnsResolutionBasic)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme, .dnsTunneling = false}));
        NetworkTests::VerifyDnsResolutionBasic();
    }

    WSL2_TEST_METHOD(DnsResolutionDig)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme, .dnsTunneling = false}));
        NetworkTests::VerifyDnsResolutionDig();
    }

    WSL2_TEST_METHOD(DnsResolutionRecordTypes)
    {
        CONSOMME_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme, .dnsTunneling = false}));
        NetworkTests::VerifyDnsResolutionRecordTypes();
    }

    WSL2_TEST_METHOD(DnsResolutionBasicDnsTunneling)
    {
        CONSOMME_TEST_ONLY();
        DNS_TUNNELING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme, .dnsTunneling = true}));
        NetworkTests::VerifyDnsResolutionBasic();
    }

    WSL2_TEST_METHOD(DnsResolutionDigDnsTunneling)
    {
        CONSOMME_TEST_ONLY();
        DNS_TUNNELING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme, .dnsTunneling = true}));
        NetworkTests::VerifyDnsResolutionDig();
    }

    WSL2_TEST_METHOD(DnsResolutionRecordTypesDnsTunneling)
    {
        CONSOMME_TEST_ONLY();
        DNS_TUNNELING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme, .dnsTunneling = true}));
        NetworkTests::VerifyDnsResolutionRecordTypes();
    }

    // Verifies that Consomme + dnsTunneling points resolv.conf at the gateway, not the hvsocket listener IP.
    WSL2_TEST_METHOD(DnsTunnelingResolvConfUsesGateway)
    {
        CONSOMME_TEST_ONLY();
        DNS_TUNNELING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme, .dnsTunneling = true}));

        const auto state = NetworkTests::GetInterfaceState(L"eth0");
        VERIFY_IS_TRUE(state.Gateway.has_value());

        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"cat /etc/resolv.conf | grep nameserver | grep -F " + state.Gateway.value()), static_cast<DWORD>(0));

        VERIFY_ARE_NOT_EQUAL(
            LxsstuLaunchWsl(L"cat /etc/resolv.conf | grep nameserver | grep -F " + c_dnsTunnelingDefaultIp), static_cast<DWORD>(0));
    }

    WSL2_TEST_METHOD(DnsTunnelingVerifySuffixes)
    {
        CONSOMME_TEST_ONLY();
        DNS_TUNNELING_TEST_ONLY();

        m_config->Update(LxssGenerateTestConfig({.networkingMode = wsl::core::NetworkingMode::Consomme, .dnsTunneling = true}));
        NetworkTests::VerifyDnsSuffixes();
    }
};
} // namespace NetworkTests
