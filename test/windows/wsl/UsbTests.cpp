// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "UsbDevice.h"
#include "UsbIpTestClient.hpp"
#include "UsbManager.h"
#include "UsbTypes.h"
#include "UsbUxdRegistry.h"
#include "registry.hpp"
#include "retryshared.h"
#include "stringshared.h"
#include <cfgmgr32.h>
#include <cstring>
#include <future>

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

namespace fixture = wsl::test::usbip;

namespace {

    usb::Device WaitForDevice(const std::wstring& InstanceId, const auto& Match, const char* State)
    {
        return wsl::shared::retry::RetryWithTimeout<usb::Device>(
            [&] {
                auto inventory = usb::Inventory::Enumerate();
                const auto device = std::ranges::find_if(inventory.Devices, Match);
                THROW_HR_IF_MSG(E_PENDING, device == inventory.Devices.end(), "Waiting for %ls to %hs", InstanceId.c_str(), State);
                return std::move(*device);
            },
            100ms,
            20s,
            [] { return wil::ResultFromCaughtException() == E_PENDING; });
    }

    usb::Device WaitForSerial(const std::wstring& InstanceId)
    {
        return WaitForDevice(
            InstanceId,
            [&](const usb::Device& device) {
                return wsl::shared::string::IsEqual(device.InstanceId, InstanceId, true) && !device.IsRedirected() &&
                       !device.Service.empty() && WI_IsFlagSet(device.Status, DN_STARTED) && WI_IsFlagClear(device.Status, DN_HAS_PROBLEM);
            },
            "start");
    }

    struct TestJournal
    {
        explicit TestJournal(const fixture::Server& Server) :
            Path(std::format(L"{}\\UsbTest-{}", LXSS_REGISTRY_PATH, Server.SerialNumber())),
            Root(registry::CreateKey(HKEY_LOCAL_MACHINE, Path.c_str()))
        {
        }

        ~TestJournal()
        {
            registry::DeleteKey(HKEY_LOCAL_MACHINE, Path.c_str());
        }

        std::wstring Path;
        wil::unique_hkey Root;
    };

} // namespace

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
              L"-1.2",
              L"1..2",
              L"1.2 ",
              L"4294967296.1",
              L".1",
              L"1.",
              L"1.2.",
              L"1.-2",
              L"1.2-3",
              L"1.4294967296"})
        {
            VERIFY_THROWS(usb::PortId{invalid}, wil::ResultException);
        }
    }

    TEST_METHOD(NestedHubPortIds)
    {
        const usb::PortLocation rootLocation{L"Root", 2};
        const usb::Inventory inventory({
            {.InstanceId = L"Root"},
            {.InstanceId = L"Hub", .Location = rootLocation},
            {.InstanceId = L"NestedHub", .Location = usb::PortLocation{L"Hub", 3}},
        });

        const usb::PortLocation deviceLocation{L"NestedHub", 4};
        const auto rootPort = inventory.GetPortId(rootLocation);
        const auto devicePort = inventory.GetPortId(deviceLocation);
        VERIFY_ARE_EQUAL(rootPort.ToString() + L".3.4", devicePort.ToString());
        VERIFY_IS_TRUE(inventory.ResolvePortId(rootPort) == rootLocation);
        VERIFY_IS_TRUE(inventory.ResolvePortId(devicePort) == deviceLocation);
    }

    TEST_METHOD(RootHubNumbering)
    {
        const usb::Hub rootA{.InstanceId = L"RootA"};
        const usb::Hub rootB{.InstanceId = L"RootB"};
        const usb::Hub rootC{.InstanceId = L"RootC"};
        const auto rootNumber = [](const usb::Inventory& inventory, const usb::Hub& root) {
            return inventory.GetPortId({root.InstanceId, 1}).Parts.front();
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
            return inventory.GetPortId(matches.front().Location);
        };

        const auto serialPort = getPortId(fixture::Device::Serial);
        const auto audioPort = getPortId(fixture::Device::Audio);
        VERIFY_IS_FALSE(serialPort == audioPort);
    }

    WSL2_TEST_METHOD(RedirectAndReleasePort)
    {
        namespace uxd = usb::uxd;
        WSL_GET_USBIP_CLI_IF_SUPPORTED_OR_SKIP(cli);

        const fixture::Server server;
        const fixture::ScopedImport serial(*cli, server, fixture::Device::Serial);
        const auto instanceId = server.InstanceId(fixture::Device::Serial);
        const auto original = WaitForSerial(instanceId);
        const auto& location = original.Location;
        GUID id{};
        VERIFY_SUCCEEDED(CoCreateGuid(&id));
        const auto isWinUSB = [&](const usb::Device& device) { return device.Location == location && device.IsReady(); };

        {
            uxd::CreateMapping(id);
            auto unmap = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] { uxd::RemoveMapping(id); });
            uxd::PublishReservation(location, id);
            auto release = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] {
                if (uxd::RemoveReservationIfIdMatches(location, id))
                {
                    usb::CyclePort(location);
                }
            });

            const auto before = uxd::ReadReservation(location);
            VERIFY_IS_TRUE(before.has_value());
            VERIFY_IS_TRUE(uxd::IsMappingValid(id));
            GUID otherId{};
            VERIFY_SUCCEEDED(CoCreateGuid(&otherId));
            VERIFY_IS_FALSE(uxd::RemoveReservationIfIdMatches(location, otherId));
            const auto matches = uxd::FindReservations({otherId, id});
            VERIFY_ARE_EQUAL(size_t{1}, matches.size());
            const auto& [foundLocation, after] = matches.front();
            VERIFY_IS_TRUE(foundLocation == location);
            VERIFY_ARE_EQUAL(0, std::memcmp(&*before, &after, sizeof(after)));

            usb::CyclePort(location);
            const auto redirected = WaitForDevice(instanceId, isWinUSB, "switch to WinUSB");
            const auto path = redirected.ProbeWinUsb();
            VERIFY_IS_TRUE(path.has_value());
            const auto token = GetNonElevatedToken(TokenImpersonation);
            const auto owner = wil::get_token_information<TOKEN_USER>(token.get());
            usb::GrantDeviceAccess(*path, owner->User.Sid);

            const auto runAsOwner = wil::impersonate_token(token.get());
            VERIFY_IS_TRUE(redirected.ProbeWinUsb().has_value());
        }

        VERIFY_IS_FALSE(uxd::HasReservation(location));
        const auto restored = WaitForSerial(instanceId);
        VERIFY_IS_TRUE(restored.Location == location);
        VERIFY_ARE_EQUAL(original.Service, restored.Service);
        VERIFY_IS_FALSE(uxd::IsMappingValid(id));
    }

    WSL2_TEST_METHOD(ReservationOwnershipAndUnplug)
    {
        WSL_GET_USBIP_CLI_IF_SUPPORTED_OR_SKIP(cli);

        const fixture::Server server;
        const TestJournal journal(server);
        const auto owner = wil::get_token_information<TOKEN_USER>();
        BYTE otherSid[SECURITY_MAX_SID_SIZE]{};
        DWORD size = sizeof(otherSid);
        VERIFY_WIN32_BOOL_SUCCEEDED(CreateWellKnownSid(WinLocalServiceSid, nullptr, otherSid, &size));
        const auto accessDenied = [](const wil::ResultException& error) { return error.GetErrorCode() == E_ACCESSDENIED; };

        std::promise<GUID> removal;
        auto removed = removal.get_future();
        usb::Manager manager;
        manager.Start(journal.Root.get());
        usb::PortLocation location;
        usb::DeviceReservation reservation{};
        {
            const fixture::ScopedImport serial(*cli, server, fixture::Device::Serial);
            location = WaitForSerial(server.InstanceId(fixture::Device::Serial)).Location;
            const auto port = usb::Inventory::Enumerate().GetPortId(location);
            reservation = manager.Reserve(owner->User.Sid, port, [&](const GUID& id) {
                manager.Release(owner->User.Sid, id);
                removal.set_value(id);
            });
            VERIFY_IS_FALSE(manager.IsValid(owner->User.Sid, reservation.Id));
            VERIFY_THROWS_SPECIFIC(manager.Commit(otherSid, reservation.Id), wil::ResultException, accessDenied);
            manager.Commit(owner->User.Sid, reservation.Id);
            VERIFY_THROWS_SPECIFIC(manager.Release(otherSid, reservation.Id), wil::ResultException, accessDenied);
            VERIFY_IS_TRUE(manager.IsValid(owner->User.Sid, reservation.Id));
            VERIFY_IS_TRUE(IsEqualGUID(reservation.Id, manager.GetReservationId(owner->User.Sid, port)));
        }

        VERIFY_IS_TRUE(removed.wait_for(20s) == std::future_status::ready);
        VERIFY_IS_TRUE(IsEqualGUID(reservation.Id, removed.get()));
        VERIFY_IS_FALSE(manager.IsValid(owner->User.Sid, reservation.Id));
        VERIFY_IS_FALSE(usb::uxd::HasReservation(location));
        VERIFY_IS_FALSE(usb::uxd::IsMappingValid(reservation.Id));
    }

    WSL2_TEST_METHOD(ReservationRollbackAndRecovery)
    {
        WSL_GET_USBIP_CLI_IF_SUPPORTED_OR_SKIP(cli);

        const fixture::Server server;
        const fixture::ScopedImport serial(*cli, server, fixture::Device::Serial);
        const auto instanceId = server.InstanceId(fixture::Device::Serial);
        const auto device = WaitForSerial(instanceId);
        const auto port = usb::Inventory::Enumerate().GetPortId(device.Location);
        const TestJournal journal(server);
        const auto owner = wil::get_token_information<TOKEN_USER>();
        usb::Manager manager;
        manager.Start(journal.Root.get());
        const auto entries = registry::OpenKey(journal.Root.get(), LXSS_REGISTRY_PATH L"\\Usb", KEY_READ | KEY_WRITE);

        const auto pending = manager.Reserve(owner->User.Sid, port, [](const GUID&) {});
        manager.Release(owner->User.Sid, pending.Id, true);
        VERIFY_IS_TRUE(registry::EnumValues(entries.get()).empty());
        VERIFY_IS_FALSE(usb::uxd::HasReservation(device.Location));
        VERIFY_IS_FALSE(usb::uxd::IsMappingValid(pending.Id));
        VERIFY_ARE_EQUAL(device.Service, WaitForSerial(instanceId).Service);

        const auto active = manager.Reserve(owner->User.Sid, port, [](const GUID&) {});
        manager.Commit(owner->User.Sid, active.Id);
        const auto name = wsl::shared::string::GuidToString<wchar_t>(active.Id);
        VERIFY_IS_TRUE(registry::ReadString(entries.get(), nullptr, name.c_str()).empty());

        const auto orphanId = pending.Id;
        registry::WriteString(entries.get(), nullptr, wsl::shared::string::GuidToString<wchar_t>(orphanId).c_str(), L"{}");
        usb::uxd::CreateMapping(orphanId);
        auto unmap = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] { usb::uxd::RemoveMapping(orphanId); });

        manager.Cancel();
        usb::Manager::CleanupReservations(journal.Root.get());
        VERIFY_IS_FALSE(usb::uxd::IsMappingValid(orphanId));
        unmap.release();
        VERIFY_IS_TRUE(registry::EnumValues(entries.get()).empty());
        VERIFY_IS_FALSE(usb::uxd::HasReservation(device.Location));
        VERIFY_IS_FALSE(usb::uxd::IsMappingValid(active.Id));
        VERIFY_ARE_EQUAL(device.Service, WaitForSerial(instanceId).Service);
    }
};

} // namespace UsbTests