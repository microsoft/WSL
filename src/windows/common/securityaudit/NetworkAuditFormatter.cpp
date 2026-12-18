// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "securityaudit/NetworkAuditFormatter.h"
#include "SecurityAudit.h"
#include "stringshared.h"
#include "wslsecurityaudit.h"
#include <ws2tcpip.h>
#include <nlohmann/json.hpp>

namespace wsl::windows::common::securityaudit {
namespace {
    const char* NetworkSyscallName(LX_NETWORK_AUDIT_OPERATION operation)
    {
        switch (operation)
        {
        case LX_NETWORK_AUDIT_OPERATION::Socket:
            return "socket";
        case LX_NETWORK_AUDIT_OPERATION::Connect:
            return "connect";
        case LX_NETWORK_AUDIT_OPERATION::Bind:
            return "bind";
        case LX_NETWORK_AUDIT_OPERATION::Accept:
            return "accept";
        case LX_NETWORK_AUDIT_OPERATION::Accept4:
            return "accept4";
        default:
            THROW_HR(E_INVALIDARG);
        }
    }

    void AddNetworkEndpoint(nlohmann::json& data, const LX_AUDIT_ENDPOINT& endpoint, const char* ipField, const char* portField = nullptr)
    {
        THROW_HR_IF(E_INVALIDARG, endpoint.Family != 0 && endpoint.Family != 4 && endpoint.Family != 6);
        if (endpoint.Family != 0)
        {
            std::array<char, INET6_ADDRSTRLEN> address{};
            THROW_HR_IF(
                E_INVALIDARG, InetNtopA(endpoint.Family == 4 ? AF_INET : AF_INET6, endpoint.Address, address.data(), address.size()) == nullptr);
            data[ipField] = address.data();
        }
        if (portField != nullptr)
        {
            THROW_HR_IF(E_INVALIDARG, endpoint.Port > UINT16_MAX);
            if (endpoint.Port != 0)
            {
                data[portField] = endpoint.Port;
            }
        }
    }
} // namespace

static_assert(MSG_NETWORK_SOCKET <= UINT16_MAX && MSG_NETWORK_CONNECT <= UINT16_MAX && MSG_NETWORK_BIND <= UINT16_MAX);
static_assert(MSG_NETWORK_ACCEPT <= UINT16_MAX);

FormattedAuditEvent FormatNetworkAudit(gsl::span<gsl::byte> bytes, const AuditAttribution* attribution)
{
    using Json = nlohmann::json;
    using wsl::shared::Localization;
    const auto* event = gslhelpers::try_get_struct<LX_INIT_NETWORK_AUDIT>(bytes);
    THROW_HR_IF(
        E_INVALIDARG,
        !event || bytes.size() != sizeof(*event) || event->Header.MessageSize != sizeof(*event) ||
            event->Header.MessageType != event->Type || (event->Fields & ~(LxNetworkAuditResult | LxNetworkAuditProtocol)) != 0);

    const auto* syscall = NetworkSyscallName(event->Operation);
    Json data{{"schemaVersion", 1}, {"syscall", syscall}};
    AddAttributionJson(data, attribution);
    if (event->Pid != 0)
    {
        data["pid"] = event->Pid;
    }
    if (event->Uid != UINT32_MAX)
    {
        data["uid"] = event->Uid;
    }
    if (event->Euid != UINT32_MAX)
    {
        data["euid"] = event->Euid;
    }
    AddNamespaceIdsJson(data, event->PidNamespace, event->MountNamespace, event->NetworkNamespace);
    AddTimestampJson(data, event->TimestampNs);
    if (event->Fields & LxNetworkAuditResult)
    {
        THROW_HR_IF(E_INVALIDARG, event->Result < -4095);
        data["result"] = event->Result;
        if (event->Result < 0)
        {
            data["error"] = -event->Result;
        }
    }
    switch (event->Operation)
    {
    case LX_NETWORK_AUDIT_OPERATION::Socket:
        if (event->Fields & LxNetworkAuditProtocol)
        {
            data["protocol"] = event->Protocol;
        }
        break;
    case LX_NETWORK_AUDIT_OPERATION::Bind:
        AddNetworkEndpoint(data, event->Local, "localIp", "localPort");
        break;
    case LX_NETWORK_AUDIT_OPERATION::Connect:
    case LX_NETWORK_AUDIT_OPERATION::Accept:
    case LX_NETWORK_AUDIT_OPERATION::Accept4:
        AddNetworkEndpoint(data, event->Local, "localIp", "localPort");
        AddNetworkEndpoint(data, event->Remote, "remoteIp", "remotePort");
        break;
    default:
        break;
    }

    static const Json c_emptyObject = Json::object();
    const auto& namespaces = data.contains("namespaceIds") ? data["namespaceIds"] : c_emptyObject;
    std::wstring body;
    if (event->Operation == LX_NETWORK_AUDIT_OPERATION::Socket)
    {
        body = Localization::MessageSecurityAuditNetworkSocketDisplay(
            FormatEventField(data, "pid"),
            FormatEventField(data, "uid"),
            FormatEventField(data, "euid"),
            FormatEventField(data, "timestampNs"),
            FormatEventField(data, "protocol"),
            FormatEventField(namespaces, "pid"),
            FormatEventField(namespaces, "mount"),
            FormatEventField(namespaces, "network"),
            FormatEventField(data, "result"),
            FormatEventField(data, "error"));
    }
    else if (event->Operation == LX_NETWORK_AUDIT_OPERATION::Bind)
    {
        body = Localization::MessageSecurityAuditNetworkBindDisplay(
            FormatEventField(data, "pid"),
            FormatEventField(data, "uid"),
            FormatEventField(data, "euid"),
            FormatEventField(data, "timestampNs"),
            FormatEventField(namespaces, "pid"),
            FormatEventField(namespaces, "mount"),
            FormatEventField(namespaces, "network"),
            FormatEventField(data, "localIp"),
            FormatEventField(data, "localPort"),
            FormatEventField(data, "result"),
            FormatEventField(data, "error"));
    }
    else
    {
        body = Localization::MessageSecurityAuditNetworkEndpointsDisplay(
            FormatEventField(data, "pid"),
            FormatEventField(data, "uid"),
            FormatEventField(data, "euid"),
            FormatEventField(data, "timestampNs"),
            FormatEventField(namespaces, "pid"),
            FormatEventField(namespaces, "mount"),
            FormatEventField(namespaces, "network"),
            FormatEventField(data, "localIp"),
            FormatEventField(data, "localPort"),
            FormatEventField(data, "remoteIp"),
            FormatEventField(data, "remotePort"),
            FormatEventField(data, "result"),
            FormatEventField(data, "error"));
    }
    if (const auto attributionDisplay = FormatAttributionDisplay(data); !attributionDisplay.empty())
    {
        body = attributionDisplay + L"\n\n" + body;
    }
    return {SerializeEventJson(data), FormatSyscallEventDisplay(syscall, body)};
}

void ReportNetworkAudit(EventSource& source, const LX_INIT_NETWORK_AUDIT& event, const FormattedAuditEvent& formatted)
{
    using wsl::shared::Localization;
    DWORD eventId{};
    std::wstring description;
    switch (event.Operation)
    {
    case LX_NETWORK_AUDIT_OPERATION::Socket:
        eventId = MSG_NETWORK_SOCKET;
        description = Localization::MessageSecurityAuditNetworkSocket();
        break;
    case LX_NETWORK_AUDIT_OPERATION::Connect:
        eventId = MSG_NETWORK_CONNECT;
        description = Localization::MessageSecurityAuditNetworkConnect();
        break;
    case LX_NETWORK_AUDIT_OPERATION::Bind:
        eventId = MSG_NETWORK_BIND;
        description = Localization::MessageSecurityAuditNetworkBind();
        break;
    case LX_NETWORK_AUDIT_OPERATION::Accept:
    case LX_NETWORK_AUDIT_OPERATION::Accept4:
        eventId = MSG_NETWORK_ACCEPT;
        description = Localization::MessageSecurityAuditNetworkAccept();
        break;
    default:
        THROW_HR(E_INVALIDARG);
    }
    std::array<std::wstring, 4> fields{
        event.Pid != 0 ? std::to_wstring(event.Pid) : L"",
        std::move(description),
        formatted.Details,
        formatted.Display};
    source.Report(eventId, fields);
}

} // namespace wsl::windows::common::securityaudit
