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

uint8_t ByteAt(const std::vector<gsl::byte>& buffer, size_t index)
{
    return std::to_integer<uint8_t>(buffer[index]);
}

// Standard DNS query for "a.example" (type A, class IN) with ID=0x1234, RD=1.
std::vector<gsl::byte> MakeSampleDnsQuery(bool withEdnsOpt = false, uint8_t flagsHi = 0x01)
{
    auto query = MakeBytes({
        0x12,
        0x34, // ID
        flagsHi,
        0x00, // Flags
        0x00,
        0x01, // QDCOUNT = 1
        0x00,
        0x00, // ANCOUNT = 0
        0x00,
        0x00, // NSCOUNT = 0
        0x00,
        static_cast<uint8_t>(withEdnsOpt ? 0x01 : 0x00), // ARCOUNT
        0x01,
        'a',
        0x07,
        'e',
        'x',
        'a',
        'm',
        'p',
        'l',
        'e',
        0x00, // QNAME: a.example.
        0x00,
        0x01, // QTYPE = A
        0x00,
        0x01, // QCLASS = IN
    });

    if (withEdnsOpt)
    {
        // Minimal EDNS0 OPT RR (11 bytes): root name (0), type OPT (41), UDP payload 1232, ext RCODE/flags 0, RDLEN 0.
        const auto opt = MakeBytes({0x00, 0x00, 0x29, 0x04, 0xD0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
        query.insert(query.end(), opt.begin(), opt.end());
    }

    return query;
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

    TEST_METHOD(BuildServFailResponse_UdpQueryPreservesIdOpcodeRdAndQuestion)
    {
        // Opcode=2 (STATUS -> 0x10), AA=1 (0x04), TC=1 (0x02), RD=1 (0x01) -> 0x17.
        const auto query = MakeSampleDnsQuery(false, 0x17);
        const auto response = DnsResolver::BuildServFailResponse(query, IPPROTO_UDP);

        VERIFY_ARE_EQUAL(query.size(), response.size());
        VERIFY_ARE_EQUAL(0x12u, ByteAt(response, 0));
        VERIFY_ARE_EQUAL(0x34u, ByteAt(response, 1));
        // QR=1 (0x80), Opcode=2 (0x10), AA=0, TC=0, RD=1 (0x01) -> 0x91.
        VERIFY_ARE_EQUAL(0x91u, ByteAt(response, 2));
        // RA=1 (0x80), Z=0, RCODE=2 SERVFAIL -> 0x82.
        VERIFY_ARE_EQUAL(0x82u, ByteAt(response, 3));
        // QDCOUNT=1, AN/NS/AR=0.
        VERIFY_ARE_EQUAL(0x00u, ByteAt(response, 4));
        VERIFY_ARE_EQUAL(0x01u, ByteAt(response, 5));
        for (size_t i = 6; i < 12; ++i)
        {
            VERIFY_ARE_EQUAL(0x00u, ByteAt(response, i));
        }

        // Question section matches the query verbatim.
        VERIFY_IS_TRUE(std::equal(query.begin() + 12, query.end(), response.begin() + 12));
    }

    TEST_METHOD(BuildServFailResponse_TcpQueryUpdatesLengthPrefixAndDropsAdditionalRecords)
    {
        const auto queryWithoutOpt = MakeSampleDnsQuery(false);
        const auto queryWithOpt = MakeSampleDnsQuery(true);
        const auto tcpQuery = WrapTcpDnsMessage(queryWithOpt);

        const auto response = DnsResolver::BuildServFailResponse(tcpQuery, IPPROTO_TCP);

        // Additional OPT RR must be stripped and the 2-byte TCP length prefix updated accordingly.
        VERIFY_ARE_EQUAL(2 + queryWithoutOpt.size(), response.size());
        const uint16_t framedLength = static_cast<uint16_t>((ByteAt(response, 0) << 8) | ByteAt(response, 1));
        VERIFY_ARE_EQUAL(queryWithoutOpt.size(), static_cast<size_t>(framedLength));

        VERIFY_ARE_EQUAL(0x12u, ByteAt(response, 2));
        VERIFY_ARE_EQUAL(0x34u, ByteAt(response, 3));
        VERIFY_ARE_EQUAL(0x81u, ByteAt(response, 4));
        VERIFY_ARE_EQUAL(0x82u, ByteAt(response, 5));
        VERIFY_ARE_EQUAL(0x00u, ByteAt(response, 6));
        VERIFY_ARE_EQUAL(0x01u, ByteAt(response, 7));
        // ARCOUNT must be cleared since the OPT record was not copied.
        VERIFY_ARE_EQUAL(0x00u, ByteAt(response, 12));
        VERIFY_ARE_EQUAL(0x00u, ByteAt(response, 13));
        VERIFY_IS_TRUE(std::equal(queryWithoutOpt.begin() + 12, queryWithoutOpt.end(), response.begin() + 14));
    }

    TEST_METHOD(BuildServFailResponse_MalformedQuestionFallsBackToHeaderOnly)
    {
        // Header claims QDCOUNT=1, but QNAME label length (0x20) exceeds the remaining buffer.
        const auto truncatedUdp = MakeBytes({0xAB, 0xCD, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 'a'});
        const auto udpResponse = DnsResolver::BuildServFailResponse(truncatedUdp, IPPROTO_UDP);

        VERIFY_ARE_EQUAL(static_cast<size_t>(12), udpResponse.size());
        VERIFY_ARE_EQUAL(0xABu, ByteAt(udpResponse, 0));
        VERIFY_ARE_EQUAL(0xCDu, ByteAt(udpResponse, 1));
        VERIFY_ARE_EQUAL(0x81u, ByteAt(udpResponse, 2));
        VERIFY_ARE_EQUAL(0x82u, ByteAt(udpResponse, 3));
        // QDCOUNT cleared to 0 for header-only response.
        VERIFY_ARE_EQUAL(0x00u, ByteAt(udpResponse, 4));
        VERIFY_ARE_EQUAL(0x00u, ByteAt(udpResponse, 5));

        const auto tcpResponse = DnsResolver::BuildServFailResponse(WrapTcpDnsMessage(truncatedUdp), IPPROTO_TCP);
        VERIFY_ARE_EQUAL(static_cast<size_t>(14), tcpResponse.size());
        VERIFY_ARE_EQUAL(0x00u, ByteAt(tcpResponse, 0));
        VERIFY_ARE_EQUAL(0x0Cu, ByteAt(tcpResponse, 1));
        VERIFY_ARE_EQUAL(0x00u, ByteAt(tcpResponse, 6));
        VERIFY_ARE_EQUAL(0x00u, ByteAt(tcpResponse, 7));
    }

    TEST_METHOD(BuildServFailResponse_InvalidFramingOrShortPacketReturnsEmpty)
    {
        // Too short for a 12-byte DNS header.
        VERIFY_IS_TRUE(DnsResolver::BuildServFailResponse(MakeBytes({0x00, 0x01, 0x02}), IPPROTO_UDP).empty());
        VERIFY_IS_TRUE(DnsResolver::BuildServFailResponse(MakeBytes({0x00, 0x04, 0x01, 0x02, 0x03, 0x04}), IPPROTO_TCP).empty());

        // TCP length prefix does not match payload size.
        auto badTcp = WrapTcpDnsMessage(MakeSampleDnsQuery(false));
        badTcp[1] = static_cast<gsl::byte>(ByteAt(badTcp, 1) + 1);
        VERIFY_IS_TRUE(DnsResolver::BuildServFailResponse(badTcp, IPPROTO_TCP).empty());

        // Unsupported protocol.
        VERIFY_IS_TRUE(DnsResolver::BuildServFailResponse(MakeSampleDnsQuery(false), IPPROTO_ICMP).empty());
    }

    TEST_METHOD(ProcessDnsRequest_TcpFailureSendsServFailOrCloseSignalOverChannel)
    {
        if (FAILED(DnsResolver::LoadDnsResolverMethods()))
        {
            LogSkipped("DnsQueryRaw APIs are not available on this OS version.");
            return;
        }

        WSADATA wsaData{};
        VERIFY_ARE_EQUAL(0, WSAStartup(MAKEWORD(2, 2), &wsaData));
        auto cleanupWsa = wil::scope_exit([] { WSACleanup(); });

        auto [peerSocket, resolverSocket] = CreateLoopbackSocketPair();
        DnsResolver resolver(std::move(resolverSocket), DnsResolverFlags::None);
        wsl::shared::SocketChannel peerChannel(std::move(peerSocket), "DnsResolverUnitTests");

        auto sendTcpQuery = [&](uint32_t clientId, std::vector<gsl::byte> payload) {
            wsl::shared::MessageWriter<LX_GNS_DNS_TUNNELING_MESSAGE> request(LxGnsMessageDnsTunneling);
            request->DnsClientIdentifier.Protocol = IPPROTO_TCP;
            request->DnsClientIdentifier.DnsClientId = clientId;
            request.WriteSpan(gsl::make_span(payload));
            peerChannel.SendMessage<LX_GNS_DNS_TUNNELING_MESSAGE>(request.Span());
        };

        // 1. Valid TCP DNS header with QDCOUNT=0 causes Windows DnsQueryRaw to fail; DnsResolver must reply with SERVFAIL.
        const auto zeroQuestionQuery =
            WrapTcpDnsMessage(MakeBytes({0x42, 0x42, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}));
        sendTcpQuery(7, zeroQuestionQuery);

        auto [header1, span1] = peerChannel.ReceiveMessageOrClosed<MESSAGE_HEADER>(5000);
        VERIFY_IS_NOT_NULL(header1);
        VERIFY_ARE_EQUAL(LxGnsMessageDnsTunneling, header1->MessageType);
        const auto* msg1 = gslhelpers::try_get_struct<LX_GNS_DNS_TUNNELING_MESSAGE>(span1);
        VERIFY_IS_NOT_NULL(msg1);
        VERIFY_ARE_EQUAL(static_cast<uint16_t>(IPPROTO_TCP), msg1->DnsClientIdentifier.Protocol);
        VERIFY_ARE_EQUAL(7u, msg1->DnsClientIdentifier.DnsClientId);

        const auto dnsReply1 = span1.subspan(offsetof(LX_GNS_DNS_TUNNELING_MESSAGE, Buffer));
        VERIFY_ARE_EQUAL(static_cast<size_t>(14), dnsReply1.size());
        VERIFY_ARE_EQUAL(0x00u, std::to_integer<uint8_t>(dnsReply1[0]));
        VERIFY_ARE_EQUAL(0x0Cu, std::to_integer<uint8_t>(dnsReply1[1]));
        VERIFY_ARE_EQUAL(0x42u, std::to_integer<uint8_t>(dnsReply1[2]));
        VERIFY_ARE_EQUAL(0x42u, std::to_integer<uint8_t>(dnsReply1[3]));
        VERIFY_ARE_EQUAL(0x81u, std::to_integer<uint8_t>(dnsReply1[4]));
        VERIFY_ARE_EQUAL(0x82u, std::to_integer<uint8_t>(dnsReply1[5]));

        // 2. Malformed TCP payload that cannot form a SERVFAIL must yield an empty buffer so DnsServer closes the TCP connection.
        sendTcpQuery(8, MakeBytes({0x00, 0x02, 0xDE, 0xAD}));

        auto [header2, span2] = peerChannel.ReceiveMessageOrClosed<MESSAGE_HEADER>(5000);
        VERIFY_IS_NOT_NULL(header2);
        VERIFY_ARE_EQUAL(LxGnsMessageDnsTunneling, header2->MessageType);
        const auto* msg2 = gslhelpers::try_get_struct<LX_GNS_DNS_TUNNELING_MESSAGE>(span2);
        VERIFY_IS_NOT_NULL(msg2);
        VERIFY_ARE_EQUAL(static_cast<uint16_t>(IPPROTO_TCP), msg2->DnsClientIdentifier.Protocol);
        VERIFY_ARE_EQUAL(8u, msg2->DnsClientIdentifier.DnsClientId);

        const auto dnsReply2 = span2.subspan(offsetof(LX_GNS_DNS_TUNNELING_MESSAGE, Buffer));
        VERIFY_IS_TRUE(dnsReply2.empty());

        resolver.Stop();
    }
};
} // namespace DnsResolverUnitTests
