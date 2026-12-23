// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "UsbDevice.h"
#include "UsbIpTestClient.hpp"
#include "UsbTypes.h"
#include "UsbUxdRegistry.h"
#include "retryshared.h"
#include "stringshared.h"
#include <cfgmgr32.h>
#include <cstring>

#define WSL_GET_USBIP_CLI_OR_SKIP(_cli) \
    const auto _cli = ::wsl::test::usbip::FindClient(); \
    if (!(_cli)) \
    { \
        LogSkipped("usbip-win2 is not installed."); \
        return; \
    }

#define WSL_GET_USBIP_CLI_IF_SUPPORTED_OR_SKIP(_cli) \
    WSL_GET_USBIP_CLI_OR_SKIP(_cli); \
    if (!::wsl::windows::common::usb::uxd::IsSupported()) \
    { \
        LogSkipped("This version of Windows does not support WSL USB redirection."); \
        return; \
    }

using namespace wsl::windows::common;

namespace UsbTests {

class UsbTests
{
    WSL_TEST_CLASS(UsbTests)

    TEST_METHOD(PortIds)
    {
        const usb::PortId port{L"2.1"};
        VERIFY_IS_TRUE((port.Parts == std::vector<uint32_t>{2, 1}));
        VERIFY_ARE_EQUAL(std::wstring(L"2.1"), port.ToString());
        const usb::PortId nested{L"2.1.3.4"};
        VERIFY_IS_TRUE((nested.Parts == std::vector<uint32_t>{2, 1, 3, 4}));
        VERIFY_ARE_EQUAL(std::wstring(L"2.1.3.4"), nested.ToString());
        VERIFY_IS_TRUE(nested == usb::PortId{nested.ToString()});
        VERIFY_IS_TRUE(usb::PortId{L"02.01.003.004"} == nested);
        VERIFY_IS_FALSE(port == nested);
        VERIFY_ARE_EQUAL(999u, usb::PortId{L"1.999"}.Parts.back());
        VERIFY_ARE_EQUAL(1000u, usb::PortId{L"1.1000"}.Parts.back());
        VERIFY_ARE_EQUAL(4294967295u, usb::PortId{L"1.4294967295"}.Parts.back());
        VERIFY_ARE_EQUAL(4294967295u, usb::PortId{L"4294967295.1"}.Parts.front());
        for (const auto* invalid :
             {L"",
              L"2",
              L"2-1",
              L"2:1",
              L"0.1",
              L"1.0",
              L"-1.2",
              L"1..2",
              L"1.2 ",
              L"4294967296.1",
              L".1",
              L"1.",
              L"1.2.",
              L"1.-2",
              L"1.2-3",
              L"1.2.0",
              L"1.4294967296"})
        {
            VERIFY_THROWS(usb::PortId{invalid}, wil::ResultException);
        }
    }

    TEST_METHOD(NestedHubPortIds)
    {
        const usb::Inventory inventory({
            {.InstanceId = L"Root"},
            {.InstanceId = L"Hub", .ParentInstanceId = L"Root", .Port = 2},
            {.InstanceId = L"NestedHub", .ParentInstanceId = L"Hub", .Port = 3},
        });

        const auto rootPort = inventory.GetPortId({.HubInstanceId = L"Root", .Port = 2});
        const auto devicePort = inventory.GetPortId({.HubInstanceId = L"NestedHub", .Port = 4});
        VERIFY_ARE_EQUAL(rootPort.ToString() + L".3.4", devicePort.ToString());
        VERIFY_ARE_EQUAL(std::wstring(L"Root"), inventory.ResolveParentHub(rootPort).InstanceId);
        VERIFY_ARE_EQUAL(std::wstring(L"NestedHub"), inventory.ResolveParentHub(devicePort).InstanceId);
    }

    TEST_METHOD(RootHubNumbering)
    {
        const usb::Hub rootA{.InstanceId = L"RootA"};
        const usb::Hub rootB{.InstanceId = L"RootB"};
        const usb::Hub rootC{.InstanceId = L"RootC"};
        const auto rootNumber = [](const usb::Inventory& inventory, const usb::Hub& root) {
            return inventory.GetPortId({.HubInstanceId = root.InstanceId, .Port = 1}).Parts.front();
        };

        const usb::Inventory initial({rootC, rootB});
        const auto numberB = rootNumber(initial, rootB);
        const auto numberC = rootNumber(initial, rootC);
        VERIFY_ARE_EQUAL(numberB + 1, numberC);

        const usb::Inventory reordered({rootB, rootC});
        VERIFY_ARE_EQUAL(numberB, rootNumber(reordered, rootB));
        VERIFY_ARE_EQUAL(numberC, rootNumber(reordered, rootC));

        const usb::Inventory removed({rootC});
        VERIFY_ARE_EQUAL(numberC, rootNumber(removed, rootC));

        const usb::Inventory added({rootA, rootC});
        VERIFY_ARE_EQUAL(numberC, rootNumber(added, rootC));
        VERIFY_ARE_EQUAL(numberC + 1, rootNumber(added, rootA));

        const usb::Inventory restored({rootA, rootB, rootC});
        VERIFY_ARE_EQUAL(numberB, rootNumber(restored, rootB));
    }

    TEST_METHOD(EnumerateDevices)
    {
        namespace fixture = wsl::test::usbip;
        WSL_GET_USBIP_CLI_OR_SKIP(cli);

        const fixture::Server server;
        const fixture::ScopedImport serial(*cli, server, fixture::Device::Serial);
        const fixture::ScopedImport audio(*cli, server, fixture::Device::Audio);

        const auto inventory = usb::Inventory::Enumerate();
        const auto getPortId = [&](fixture::Device device) {
            const auto instanceId = server.InstanceId(device);
            auto matches = inventory.Devices | std::views::filter([&](const auto& entry) {
                               return wsl::shared::string::IsEqual(entry.InstanceId, instanceId, true);
                           });
            VERIFY_ARE_EQUAL(1, std::ranges::distance(matches), instanceId.c_str());
            return inventory.GetPortId(matches.front());
        };

        const auto serialPort = getPortId(fixture::Device::Serial);
        const auto audioPort = getPortId(fixture::Device::Audio);
        VERIFY_IS_FALSE(serialPort == audioPort);
    }

    WSL2_TEST_METHOD(RedirectAndReleasePort)
    {
        namespace fixture = wsl::test::usbip;
        namespace uxd = usb::uxd;
        WSL_GET_USBIP_CLI_IF_SUPPORTED_OR_SKIP(cli);

        const fixture::Server server;
        const fixture::ScopedImport serial(*cli, server, fixture::Device::Serial);
        const auto instanceId = server.InstanceId(fixture::Device::Serial);
        const auto waitForDevice = [&](const auto& match, const char* state) {
            return wsl::shared::retry::RetryWithTimeout<usb::Device>(
                [&] {
                    auto inventory = usb::Inventory::Enumerate();
                    const auto device = std::ranges::find_if(inventory.Devices, match);
                    THROW_HR_IF_MSG(E_PENDING, device == inventory.Devices.end(), "Waiting for %ls to %hs", instanceId.c_str(), state);
                    return std::move(*device);
                },
                100ms,
                20s,
                [] { return wil::ResultFromCaughtException() == E_PENDING; });
        };
        const auto isSerial = [&](const usb::Device& device) {
            return wsl::shared::string::IsEqual(device.InstanceId, instanceId, true) && !device.IsRedirected() &&
                   !device.Service.empty() && WI_IsFlagSet(device.Status, DN_STARTED) && WI_IsFlagClear(device.Status, DN_HAS_PROBLEM);
        };
        const auto original = waitForDevice(isSerial, "start");
        uxd::ReservationIdentity port{original.HubInstanceId, original.Port};
        VERIFY_SUCCEEDED(CoCreateGuid(&port.Id));
        const auto samePort = [&](const usb::Device& device) {
            return device.Port == port.Port && wsl::shared::string::IsEqual(device.HubInstanceId, port.HubInstanceId, true);
        };
        const auto isWinUSB = [&](const usb::Device& device) { return samePort(device) && device.IsReady(); };

        {
            uxd::CreateMapping(port);
            auto unmap = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] { uxd::RemoveMapping(port); });
            uxd::PublishReservation(port);
            auto release = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] {
                if (uxd::RemoveReservation(port))
                {
                    usb::CyclePort(port.HubInstanceId, port.Port);
                }
            });

            const auto before = uxd::ReadReservation(port);
            VERIFY_IS_TRUE(before.has_value());
            auto otherOwner = port;
            VERIFY_SUCCEEDED(CoCreateGuid(&otherOwner.Id));
            VERIFY_THROWS_SPECIFIC(uxd::RemoveReservation(otherOwner), wil::ResultException, [](const wil::ResultException& error) {
                return error.GetErrorCode() == E_ACCESSDENIED;
            });
            const auto after = uxd::ReadReservation(port);
            VERIFY_IS_TRUE(after.has_value());
            VERIFY_ARE_EQUAL(0, std::memcmp(&*before, &*after, sizeof(*before)));

            usb::CyclePort(port.HubInstanceId, port.Port);
            const auto redirected = waitForDevice(isWinUSB, "switch to WinUSB");
            const auto path = redirected.ProbeWinUsb();
            VERIFY_IS_TRUE(path.has_value());
            const auto token = GetNonElevatedToken(TokenImpersonation);
            const auto owner = wil::get_token_information<TOKEN_USER>(token.get());
            usb::GrantDeviceAccess(*path, owner->User.Sid);

            const auto runAsOwner = wil::impersonate_token(token.get());
            VERIFY_IS_TRUE(redirected.ProbeWinUsb().has_value());
        }

        VERIFY_IS_FALSE(uxd::HasReservation(port));
        const auto restored = waitForDevice(isSerial, "return to Windows");
        VERIFY_IS_TRUE(samePort(restored));
        VERIFY_ARE_EQUAL(original.Service, restored.Service);
        VERIFY_IS_FALSE(uxd::MappingMatches(port));
    }
};

} // namespace UsbTests