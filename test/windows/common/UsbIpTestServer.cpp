// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "UsbIpTestServer.hpp"
#include "gslhelpers.h"
#include "socket.hpp"
#include <bit>
#include <deque>
#include <memory>
#include <usb.h>

#define THROW_WSA_IF(condition) THROW_IF_WIN32_ERROR((condition) ? static_cast<DWORD>(WSAGetLastError()) : ERROR_SUCCESS)

namespace wsl::test::usbip {
namespace {

    // USB/IP 1.1.1 wire constants: opcodes, request flag, and Linux reply errors (-EPIPE, -ECONNRESET).
    constexpr uint16_t c_version = 0x0111;
    constexpr uint16_t c_list = 0x0005;
    constexpr uint16_t c_import = 0x0003;
    constexpr uint16_t c_request = 0x8000;
    constexpr uint32_t c_submit = 1, c_unlink = 2, c_submitReply = 3, c_unlinkReply = 4;
    constexpr int c_stall = -32, c_cancelled = -104;

    struct Operation
    {
        uint16_t Version, Code;
        uint32_t Status;
    };

    struct Export
    {
        char Path[256], BusId[32];
        uint32_t Bus, Number, Speed;
        uint16_t Vendor, Product, Release;
        uint8_t Class, Subclass, Protocol, Configuration, Configurations, Interfaces;
    };

    struct Transfer
    {
        uint32_t Command, Sequence, DeviceId, Direction, Endpoint;
        uint32_t StatusOrFlags, Length, StartFrame, Packets, Interval;
        USB_DEFAULT_PIPE_SETUP_PACKET Control;

        uint32_t UnlinkTargetSequence() const noexcept
        {
            return StatusOrFlags;
        }
    };

    static_assert(sizeof(Operation) == 8 && sizeof(Export) == 312 && sizeof(Transfer) == 48);
    static_assert(std::endian::native == std::endian::little);

    bool Receive(SOCKET socket, void* buffer, size_t size)
    {
        auto* cursor = static_cast<char*>(buffer);
        while (size != 0)
        {
            const auto count = recv(socket, cursor, gsl::narrow<int>(size), 0);
            THROW_WSA_IF(count == SOCKET_ERROR);
            if (count == 0)
            {
                return false;
            }
            cursor += count;
            size -= count;
        }
        return true;
    }

    void Send(SOCKET socket, const void* buffer, size_t size)
    {
        if (size != 0)
        {
            wsl::windows::common::socket::Send(socket, {static_cast<const gsl::byte*>(buffer), size});
        }
    }

    void ReplyOperation(SOCKET socket, uint16_t code, uint32_t status = 0)
    {
        const Operation reply{htons(c_version), htons(code), htonl(status)};
        Send(socket, &reply, sizeof(reply));
    }

    void Describe(SOCKET socket, const Profile& profile, std::string_view busId, bool list)
    {
        Export info{};
        const auto path = std::format("/sys/devices/virtual/usb1/{}", busId);
        THROW_HR_IF(E_INVALIDARG, busId.size() >= sizeof(info.BusId) || path.size() >= sizeof(info.Path));
        std::ranges::copy(path, info.Path);
        std::ranges::copy(busId, info.BusId);
        info.Bus = htonl(1);
        info.Number = htonl(profile.ProductId);
        info.Speed = htonl(2);
        info.Vendor = htons(c_vendorId);
        info.Product = htons(profile.ProductId);
        info.Release = htons(0x0100);
        info.Class = profile.DeviceClass;
        info.Subclass = profile.DeviceSubclass;
        info.Configuration = info.Configurations = 1;
        info.Interfaces = gsl::narrow<uint8_t>(profile.Interfaces.size());
        Send(socket, &info, sizeof(info));
        if (list)
        {
            Send(socket, profile.Interfaces.data(), profile.Interfaces.size_bytes());
        }
    }

    using Bytes = std::vector<uint8_t>;

    Bytes StringDescriptor(std::string_view text)
    {
        Bytes bytes{gsl::narrow<uint8_t>(2 + 2 * text.size()), USB_STRING_DESCRIPTOR_TYPE};
        for (const auto character : text)
        {
            bytes.push_back(static_cast<uint8_t>(character));
            bytes.push_back(0);
        }
        return bytes;
    }

    std::optional<Bytes> Descriptor(const Profile& profile, const std::string& serial, uint16_t value)
    {
        switch (value)
        {
        case USB_DEVICE_DESCRIPTOR_TYPE << 8:
        {
            const USB_DEVICE_DESCRIPTOR descriptor{
                .bLength = sizeof(USB_DEVICE_DESCRIPTOR),
                .bDescriptorType = USB_DEVICE_DESCRIPTOR_TYPE,
                .bcdUSB = 0x0200,
                .bDeviceClass = profile.DeviceClass,
                .bDeviceSubClass = profile.DeviceSubclass,
                .bDeviceProtocol = 0,
                .bMaxPacketSize0 = 64,
                .idVendor = c_vendorId,
                .idProduct = profile.ProductId,
                .bcdDevice = 0x0100,
                .iManufacturer = 1,
                .iProduct = 2,
                .iSerialNumber = 3,
                .bNumConfigurations = 1};
            const auto bytes = gslhelpers::struct_as_bytes<uint8_t>(descriptor);
            return Bytes{bytes.begin(), bytes.end()};
        }
        case USB_CONFIGURATION_DESCRIPTOR_TYPE << 8:
            return Bytes{profile.Config.begin(), profile.Config.end()};
        case (USB_STRING_DESCRIPTOR_TYPE << 8):
            return Bytes{4, USB_STRING_DESCRIPTOR_TYPE, 0x09, 0x04};
        case (USB_STRING_DESCRIPTOR_TYPE << 8) | 1:
            return StringDescriptor("WSL");
        case (USB_STRING_DESCRIPTOR_TYPE << 8) | 2:
            return StringDescriptor(profile.Name);
        case (USB_STRING_DESCRIPTOR_TYPE << 8) | 3:
            return StringDescriptor(serial);
        default:
            return {};
        }
    }

    class Session
    {
    public:
        Session(SOCKET socket, Device device, const std::string& serial) : m_socket(socket), m_device(device), m_serial(serial)
        {
        }

        void Run()
        {
            Transfer request{};
            while (Receive(m_socket, &request, sizeof(request)))
            {
                if (ntohl(request.Command) == c_unlink)
                {
                    const auto removed = std::erase_if(
                        m_pending, [&](const auto& entry) { return entry.Sequence == request.UnlinkTargetSequence(); });
                    Reply(request.Sequence, c_unlinkReply, removed ? c_cancelled : 0, 0);
                    continue;
                }

                const size_t length = ntohl(request.Length);
                const auto direction = ntohl(request.Direction);
                THROW_HR_IF(E_INVALIDARG, ntohl(request.Command) != c_submit || direction > 1 || (request.Packets != 0 && request.Packets != UINT32_MAX));
                Bytes payload(direction == 0 ? length : 0);
                if (!Receive(m_socket, payload.data(), payload.size()))
                {
                    return;
                }

                const auto endpoint = ntohl(request.Endpoint);
                if (endpoint == 0)
                {
                    auto response = Control(request.Control, direction, payload);
                    if (!response)
                    {
                        Reply(request.Sequence, c_submitReply, c_stall, 0);
                    }
                    else if (direction == 0)
                    {
                        Reply(request.Sequence, c_submitReply, 0, payload.size());
                    }
                    else
                    {
                        response->resize(std::min({response->size(), length, size_t{request.Control.wLength}}));
                        Reply(request.Sequence, c_submitReply, 0, response->size(), *response);
                    }
                }
                else if (m_device == Device::Serial && endpoint == 2 && direction == 0)
                {
                    m_fifo.insert(m_fifo.end(), payload.begin(), payload.end());
                    Reply(request.Sequence, c_submitReply, 0, length);
                    CompleteReads();
                }
                else if (m_device == Device::Serial && direction == 1 && (endpoint == 1 || endpoint == 2))
                {
                    if (length == 0)
                    {
                        Reply(request.Sequence, c_submitReply, 0, 0);
                        continue;
                    }
                    m_pending.push_back({request.Sequence, length, endpoint == 2});
                    CompleteReads();
                }
                else
                {
                    Reply(request.Sequence, c_submitReply, c_stall, 0);
                }
            }
        }

    private:
        struct Pending
        {
            uint32_t Sequence;
            size_t Length;
            bool Bulk;
        };

        void Reply(uint32_t sequence, uint32_t command, int status, size_t length, std::span<const uint8_t> data = {}) const
        {
            Transfer reply{};
            reply.Command = htonl(command);
            reply.Sequence = sequence;
            reply.StatusOrFlags = htonl(static_cast<uint32_t>(status));
            reply.Length = htonl(gsl::narrow<uint32_t>(length));
            Send(m_socket, &reply, sizeof(reply));
            Send(m_socket, data.data(), data.size());
        }

        void CompleteReads()
        {
            for (auto entry = m_pending.begin(); entry != m_pending.end() && !m_fifo.empty();)
            {
                if (!entry->Bulk)
                {
                    ++entry;
                    continue;
                }
                const auto end = m_fifo.begin() + std::min(entry->Length, m_fifo.size());
                const Bytes response(m_fifo.begin(), end);
                Reply(entry->Sequence, c_submitReply, 0, response.size(), response);
                m_fifo.erase(m_fifo.begin(), end);
                entry = m_pending.erase(entry);
            }
        }

        std::optional<Bytes> Control(const USB_DEFAULT_PIPE_SETUP_PACKET& setup, uint32_t direction, const Bytes& payload)
        {
            if (setup.wLength != 0 && setup.bmRequestType.s.Dir != direction)
            {
                return {};
            }

            const auto requestType = setup.bmRequestType.B;
            if (requestType == 0x80 && setup.bRequest == USB_REQUEST_GET_DESCRIPTOR)
            {
                return Descriptor(GetProfile(m_device), m_serial, setup.wValue.W);
            }
            if ((requestType == 0x80 || requestType == 0x81 || requestType == 0x82) && setup.bRequest == USB_REQUEST_GET_STATUS)
            {
                return Bytes{0, 0};
            }
            if (requestType == 0x80 && setup.bRequest == USB_REQUEST_GET_CONFIGURATION)
            {
                return Bytes{m_configuration};
            }
            if (requestType == 0 && setup.bRequest == USB_REQUEST_SET_CONFIGURATION && setup.wValue.W <= 1)
            {
                m_configuration = static_cast<uint8_t>(setup.wValue.W);
                return Bytes{};
            }
            if (requestType == 0x81 && setup.bRequest == USB_REQUEST_GET_INTERFACE)
            {
                return Bytes{0};
            }
            if ((requestType == 1 && setup.bRequest == USB_REQUEST_SET_INTERFACE && setup.wValue.W == 0) ||
                (requestType == 2 && setup.bRequest == USB_REQUEST_CLEAR_FEATURE && setup.wValue.W == 0))
            {
                return Bytes{};
            }
            if (m_device == Device::Serial && setup.wIndex.W == 0)
            {
                if (requestType == 0xa1 && setup.bRequest == 0x21)
                {
                    return Bytes(m_lineCoding.begin(), m_lineCoding.end());
                }
                if (requestType == 0x21 && setup.bRequest == 0x20 && payload.size() == m_lineCoding.size())
                {
                    std::ranges::copy(payload, m_lineCoding.begin());
                    return Bytes{};
                }
                if (requestType == 0x21 && setup.bRequest == 0x22)
                {
                    return Bytes{};
                }
            }
            return {};
        }

        SOCKET m_socket;
        Device m_device;
        const std::string& m_serial;
        uint8_t m_configuration{1};
        std::array<uint8_t, 7> m_lineCoding{0, 0xc2, 1, 0, 0, 0, 8};
        std::deque<uint8_t> m_fifo;
        std::deque<Pending> m_pending;
    };

    struct Connection
    {
        explicit Connection(wil::unique_socket socket) : Socket(std::move(socket))
        {
        }

        ~Connection()
        {
            if (Worker.joinable())
            {
                shutdown(Socket.get(), SD_BOTH);
                CancelIoEx(reinterpret_cast<HANDLE>(Socket.get()), nullptr);
                Worker.join();
            }
        }

        wil::unique_socket Socket;
        std::atomic<bool> Finished{false};
        std::thread Worker;
    };

} // namespace

Server::Server()
{
    GUID id{};
    THROW_IF_FAILED(CoCreateGuid(&id));
    m_serial = std::format("WSL{:08X}{:04X}{:04X}", id.Data1, id.Data2, id.Data3);
    m_listener.reset(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    THROW_WSA_IF(!m_listener);
    const BOOL exclusive = TRUE;
    THROW_WSA_IF(setsockopt(m_listener.get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) == SOCKET_ERROR);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    THROW_WSA_IF(bind(m_listener.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR);
    THROW_WSA_IF(listen(m_listener.get(), SOMAXCONN) == SOCKET_ERROR);
    int size = sizeof(address);
    THROW_WSA_IF(getsockname(m_listener.get(), reinterpret_cast<sockaddr*>(&address), &size) == SOCKET_ERROR);
    m_port = ntohs(address.sin_port);
    m_acceptor = std::jthread([this](std::stop_token stop) {
        try
        {
            std::vector<std::unique_ptr<Connection>> connections;
            auto closeListener = wil::scope_exit([&] { m_listener.reset(); });
            while (!stop.stop_requested())
            {
                std::erase_if(connections, [](const auto& entry) { return entry->Finished.load(); });
                WSAPOLLFD poll{m_listener.get(), POLLRDNORM, 0};
                const auto result = WSAPoll(&poll, 1, 100);
                THROW_WSA_IF(result == SOCKET_ERROR);
                if (!result)
                {
                    continue;
                }
                THROW_HR_IF_MSG(
                    E_UNEXPECTED, poll.revents != POLLRDNORM, "Unexpected USB/IP listener events: %#x", static_cast<unsigned>(poll.revents));
                wil::unique_socket client(accept(m_listener.get(), nullptr, nullptr));
                if (!client)
                {
                    const auto error = WSAGetLastError();
                    if (error == WSAECONNRESET || error == WSAECONNABORTED)
                    {
                        continue;
                    }
                    THROW_WIN32(static_cast<DWORD>(error));
                }
                auto& peer = connections.emplace_back(std::make_unique<Connection>(std::move(client)));
                peer->Worker = std::thread([this, connection = peer.get()] {
                    try
                    {
                        Serve(connection->Socket.get());
                    }
                    CATCH_LOG()
                    connection->Finished.store(true);
                });
            }
        }
        CATCH_LOG()
    });
}

void Server::Serve(SOCKET socket)
{
    Operation op{};
    if (!Receive(socket, &op, sizeof(op)) || ntohs(op.Version) != c_version || op.Status != 0)
    {
        return;
    }
    if (ntohs(op.Code) == (c_request | c_list))
    {
        ReplyOperation(socket, c_list);
        const auto count = htonl(static_cast<uint32_t>(c_profiles.size()));
        Send(socket, &count, sizeof(count));
        for (size_t index = 0; index < c_profiles.size(); ++index)
        {
            const auto& profile = c_profiles[index];
            std::string busId;
            {
                auto lock = m_importLock.lock_shared();
                busId = m_imports[index].BusId(profile);
            }
            Describe(socket, profile, busId, true);
        }
    }
    else if (ntohs(op.Code) == (c_request | c_import))
    {
        std::array<char, 32> bus{};
        if (!Receive(socket, bus.data(), bus.size()))
        {
            return;
        }
        const std::string_view busId(bus.data(), std::ranges::find(bus, '\0') - bus.begin());
        for (size_t index = 0; index < c_profiles.size(); ++index)
        {
            const auto& profile = c_profiles[index];
            auto& slot = m_imports[index];
            {
                auto lock = m_importLock.lock_exclusive();
                if (slot.BusId(profile) != busId || slot.Client != INVALID_SOCKET)
                {
                    continue;
                }
                slot.Client = socket;
            }
            auto release = wil::scope_exit([&] {
                auto lock = m_importLock.lock_exclusive();
                if (slot.Client == socket)
                {
                    slot.Client = INVALID_SOCKET;
                }
            });
            ReplyOperation(socket, c_import);
            Describe(socket, profile, busId, false);
            Session(socket, static_cast<Device>(index), m_serial).Run();
            return;
        }
        ReplyOperation(socket, c_import, 1);
    }
}

uint16_t Server::Port() const
{
    return m_port;
}

std::wstring Server::SerialNumber() const
{
    return {m_serial.begin(), m_serial.end()};
}

std::wstring Server::InstanceId(Device device) const
{
    return std::format(L"USB\\VID_{:04X}&PID_{:04X}\\{}", c_vendorId, GetProfile(device).ProductId, SerialNumber());
}

std::string Server::ReserveImport(Device device) const
{
    GUID id{};
    THROW_IF_FAILED(CoCreateGuid(&id));
    auto busId = std::format("{}-{:08x}{:04x}{:04x}", GetProfile(device).BusId, id.Data1, id.Data2, id.Data3);
    auto lock = m_importLock.lock_exclusive();
    auto& slot = m_imports[static_cast<size_t>(device)];
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_BUSY), !slot.ReservedBusId.empty() || slot.Client != INVALID_SOCKET);
    slot.ReservedBusId = busId;
    return busId;
}

void Server::WithdrawImport(Device device, std::string_view busId) const
{
    auto lock = m_importLock.lock_exclusive();
    auto& slot = m_imports.at(static_cast<size_t>(device));
    if (slot.ReservedBusId == busId)
    {
        slot.ReservedBusId.clear();
        if (slot.Client != INVALID_SOCKET)
        {
            shutdown(std::exchange(slot.Client, INVALID_SOCKET), SD_BOTH);
        }
    }
}

} // namespace wsl::test::usbip