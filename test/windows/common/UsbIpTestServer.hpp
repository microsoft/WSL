// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include "UsbIpDevices.hpp"
#include <array>
#include <string>
#include <thread>
#include <wil/network.h>

namespace wsl::test::usbip {

class Server
{
public:
    Server();
    ~Server() = default;
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    uint16_t Port() const;
    std::wstring SerialNumber() const;
    std::wstring InstanceId(Device device) const;

    std::string ReserveImport(Device device) const;
    void WithdrawImport(Device device, std::string_view busId) const;

private:
    struct ImportSlot
    {
        std::string ReservedBusId;
        SOCKET Client{INVALID_SOCKET};

        std::string_view BusId(const Profile& profile) const
        {
            return ReservedBusId.empty() ? profile.BusId : std::string_view{ReservedBusId};
        }
    };

    void Serve(SOCKET socket);

    wil::network::unique_wsacleanup_call m_network{wil::network::WSAStartup()};
    wil::unique_socket m_listener;
    mutable wil::srwlock m_importLock;
    _Guarded_by_(m_importLock) mutable std::array<ImportSlot, c_profiles.size()> m_imports {};
    std::string m_serial;
    uint16_t m_port{};
    std::jthread m_acceptor;
};

} // namespace wsl::test::usbip