// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "DnsResolver.h"
#include "SocketChannel.h"
#include "message.h"

using wsl::core::networking::DnsResolver;
using wsl::core::networking::DnsResolverFlags;

namespace {

std::vector<gsl::byte> MakeBytes(std::initializer_list<uint8_t> values)
{
    std::vector<gsl::byte> bytes;
    bytes.reserve(values.size());
    for (const uint8_t value : values)
    {
        bytes.push_back(static_cast<gsl::byte>(value));
    }

    return bytes;
}

std::vector<gsl::byte> WrapTcpDnsMessage(const std::vector<gsl::byte>& dnsMessage)
{
    std::vector<gsl::byte> framed;
    framed.reserve(2 + dnsMessage.size());
    framed.push_back(static_cast<gsl::byte>((dnsMessage.size() >> 8) & 0xFF));
    framed.push_back(static_cast<gsl::byte>(dnsMessage.size() & 0xFF));
    framed.insert(framed.end(), dnsMessage.begin(), dnsMessage.end());
    return framed;
}

std::pair<wil::unique_socket, wil::unique_socket> CreateLoopbackSocketPair()
{
    wil::unique_socket listener{WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED)};
    VERIFY_ARE_NOT_EQUAL(INVALID_SOCKET, listener.get());

    sockaddr_in listenAddr{};
    listenAddr.sin_family = AF_INET;
    listenAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    listenAddr.sin_port = 0;
    VERIFY_ARE_EQUAL(0, bind(listener.get(), reinterpret_cast<const sockaddr*>(&listenAddr), sizeof(listenAddr)));
    VERIFY_ARE_EQUAL(0, listen(listener.get(), 1));

    int addrLen = sizeof(listenAddr);
    VERIFY_ARE_EQUAL(0, getsockname(listener.get(), reinterpret_cast<sockaddr*>(&listenAddr), &addrLen));

    wil::unique_socket client{WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED)};
    VERIFY_ARE_NOT_EQUAL(INVALID_SOCKET, client.get());
    VERIFY_ARE_EQUAL(0, connect(client.get(), reinterpret_cast<const sockaddr*>(&listenAddr), sizeof(listenAddr)));

    wil::unique_socket server{accept(listener.get(), nullptr, nullptr)};
    VERIFY_ARE_NOT_EQUAL(INVALID_SOCKET, server.get());

    return {std::move(client), std::move(server)};
}

} // namespace

namespace DnsResolverUnitTests {
class DnsResolverUnitTests
{
    WSL_TEST_CLASS(DnsResolverUnitTests)

    TEST_METHOD(ProcessDnsRequest_TcpFailureSendsCloseNotificationOverChannel)
    {
        if (FAILED(DnsResolver::LoadDnsResolverMethods()))
        {
            LogSkipped("DnsQueryRaw APIs are not available on this OS version.");
            return;
        }

        const auto lxssKey = wsl::windows::common::registry::OpenLxssMachineKey(KEY_READ);
        const auto constraintName = wsl::windows::common::registry::ReadString(
            lxssKey.get(), nullptr, wsl::core::networking::c_interfaceConstraintKey, L"");
        if (!constraintName.empty())
        {
            LogSkipped("ExternalInterfaceConstraint is configured on this host.");
            return;
        }

        WSADATA wsaData{};
        VERIFY_ARE_EQUAL(0, WSAStartup(MAKEWORD(2, 2), &wsaData));
        auto cleanupWsa = wil::scope_exit([] { WSACleanup(); });

        auto [peerSocket, resolverSocket] = CreateLoopbackSocketPair();
        DnsResolver resolver(std::move(resolverSocket), DnsResolverFlags::None);
        wsl::shared::SocketChannel peerChannel(std::move(peerSocket), "DnsResolverUnitTests");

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
};
} // namespace DnsResolverUnitTests
