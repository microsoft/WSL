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
#include <optional>
#include <string_view>
#include <utility>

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

    TEST_CLASS_SETUP(TestClassSetup)
    {
        VERIFY_ARE_EQUAL(LxsstuInitialize(FALSE), TRUE);
        return true;
    }

    TEST_CLASS_CLEANUP(TestClassCleanup)
    {
        LxsstuUninitialize(FALSE);
        return true;
    }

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
            const auto original = WaitForSerial(server.InstanceId(fixture::Device::Serial));
            location = original.Location;
            const auto port = usb::Inventory::Enumerate().GetPortId(location);
            reservation = manager.Reserve(owner->User.Sid, port, [&](const GUID& id) {
                manager.Release(owner->User.Sid, id);
                removal.set_value(id);
            });
            VERIFY_IS_TRUE(manager.IsValid(owner->User.Sid, reservation.Id));
            VERIFY_THROWS_SPECIFIC(manager.IsValid(otherSid, reservation.Id), wil::ResultException, accessDenied);
            VERIFY_THROWS_SPECIFIC(manager.Release(otherSid, reservation.Id), wil::ResultException, accessDenied);
            VERIFY_IS_TRUE(IsEqualGUID(reservation.Id, manager.GetReservationId(owner->User.Sid, port)));

            const auto inventory = usb::Inventory::Enumerate();
            const auto listDevice = [&](PSID sid) {
                const auto devices = manager.List(sid, inventory);
                const auto device = std::ranges::find(devices, location, &usb::Manager::DeviceInfo::Location);
                VERIFY_IS_TRUE(device != devices.end());
                return *device;
            };

            const auto owned = listDevice(owner->User.Sid);
            VERIFY_IS_TRUE(owned.CurrentState == usb::Manager::DeviceInfo::State::Reserved);
            VERIFY_IS_TRUE(owned.ReservationId && IsEqualGUID(*owned.ReservationId, reservation.Id));
            VERIFY_ARE_EQUAL(original.Name, owned.Name);
            VERIFY_ARE_EQUAL(original.InstanceId, owned.InstanceId);

            const auto other = listDevice(otherSid);
            VERIFY_IS_TRUE(other.CurrentState == usb::Manager::DeviceInfo::State::Unavailable);
            VERIFY_IS_FALSE(other.ReservationId.has_value());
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

        const auto first = manager.Reserve(owner->User.Sid, port, [](const GUID&) {});
        manager.Release(owner->User.Sid, first.Id, true);
        VERIFY_IS_TRUE(registry::EnumValues(entries.get()).empty());
        VERIFY_IS_FALSE(usb::uxd::HasReservation(device.Location));
        VERIFY_IS_FALSE(usb::uxd::IsMappingValid(first.Id));
        VERIFY_ARE_EQUAL(device.Service, WaitForSerial(instanceId).Service);

        const auto reservation = manager.Reserve(owner->User.Sid, port, [](const GUID&) {});
        const auto name = wsl::shared::string::GuidToString<wchar_t>(reservation.Id);
        VERIFY_IS_TRUE(registry::ReadString(entries.get(), nullptr, name.c_str()).empty());

        const auto orphanId = first.Id;
        registry::WriteString(entries.get(), nullptr, wsl::shared::string::GuidToString<wchar_t>(orphanId).c_str(), L"{}");
        usb::uxd::CreateMapping(orphanId);
        auto unmap = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] { usb::uxd::RemoveMapping(orphanId); });

        manager.Cancel();
        usb::Manager::CleanupReservations(journal.Root.get());
        VERIFY_IS_FALSE(usb::uxd::IsMappingValid(orphanId));
        unmap.release();
        VERIFY_IS_TRUE(registry::EnumValues(entries.get()).empty());
        VERIFY_IS_FALSE(usb::uxd::HasReservation(device.Location));
        VERIFY_IS_FALSE(usb::uxd::IsMappingValid(reservation.Id));
        VERIFY_ARE_EQUAL(device.Service, WaitForSerial(instanceId).Service);
    }

    WSL2_TEST_METHOD(ListDevices)
    {
        WSL_GET_USBIP_CLI_IF_SUPPORTED_OR_SKIP(cli);

        const fixture::Server server;
        const fixture::ScopedImport serial(*cli, server, fixture::Device::Serial);
        const fixture::ScopedImport audio(*cli, server, fixture::Device::Audio);
        const auto token = GetNonElevatedToken();
        const auto serialId = server.InstanceId(fixture::Device::Serial);
        const auto audioId = server.InstanceId(fixture::Device::Audio);

        struct ListedDevice
        {
            std::wstring Port;
            std::wstring State;
        };

        const auto [serialPort, audioPort] = wsl::shared::retry::RetryWithTimeout<std::pair<std::wstring, std::wstring>>(
            [&] {
                const auto [output, error] = LxsstuLaunchWslAndCaptureOutput(L"--usb --list --verbose", 0, nullptr, token.get());
                VERIFY_ARE_EQUAL(L"", error);
                const auto lines = wsl::shared::string::Split(output, L'\n');
                VERIFY_IS_TRUE(!lines.empty() && lines.front().find(L"INSTANCE ID") != std::wstring::npos, output.c_str());

                const auto findListedDevice = [&lines](const std::wstring& instanceId) -> std::optional<ListedDevice> {
                    for (const auto& line : lines)
                    {
                        const auto fields = wsl::shared::string::SplitByMultipleSeparators<wchar_t>(line, L" \t\r");
                        if (fields.size() >= 4 && fields.back() == instanceId)
                        {
                            return ListedDevice{fields.front(), fields[fields.size() - 2]};
                        }
                    }
                    return std::nullopt;
                };

                const auto serialDevice = findListedDevice(serialId);
                const auto audioDevice = findListedDevice(audioId);
                THROW_HR_IF_MSG(
                    E_PENDING,
                    !serialDevice || serialDevice->State != L"Unattached",
                    "Expected USB device %ls to be Unattached, got %ls",
                    serialId.c_str(),
                    serialDevice ? serialDevice->State.c_str() : L"not listed");
                THROW_HR_IF_MSG(
                    E_PENDING,
                    !audioDevice || audioDevice->State != L"Unsupported",
                    "Expected USB device %ls to be Unsupported, got %ls",
                    audioId.c_str(),
                    audioDevice ? audioDevice->State.c_str() : L"not listed");
                return std::pair{serialDevice->Port, audioDevice->Port};
            },
            100ms,
            20s,
            [] { return wil::ResultFromCaughtException() == E_PENDING; });

        const auto [output, error] = LxsstuLaunchWslAndCaptureOutput(L"--usb --list", 0, nullptr, token.get());
        VERIFY_ARE_EQUAL(L"", error);
        VERIFY_IS_TRUE(output.find(L"INSTANCE ID") == std::wstring::npos, output.c_str());
        const auto lines = wsl::shared::string::Split(output, L'\n');
        const auto getPort = [](std::wstring_view line) { return line.substr(0, line.find(L' ')); };
        VERIFY_ARE_EQUAL(1, std::ranges::count(lines, serialPort, getPort));
        VERIFY_ARE_EQUAL(0, std::ranges::count(lines, audioPort, getPort));
    }
};

} // namespace UsbTests