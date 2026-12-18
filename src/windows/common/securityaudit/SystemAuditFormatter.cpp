// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "securityaudit/SystemAuditFormatter.h"
#include "SecurityAudit.h"
#include "stringshared.h"
#include "wslsecurityaudit.h"
#include <nlohmann/json.hpp>

namespace wsl::windows::common::securityaudit {
namespace {
    const char* SystemSyscallName(LX_SYSTEM_AUDIT_OPERATION operation)
    {
        switch (operation)
        {
        case LX_SYSTEM_AUDIT_OPERATION::InitModule:
            return "init_module";
        case LX_SYSTEM_AUDIT_OPERATION::FinitModule:
            return "finit_module";
        case LX_SYSTEM_AUDIT_OPERATION::SetUid:
            return "setuid";
        case LX_SYSTEM_AUDIT_OPERATION::SetGid:
            return "setgid";
        case LX_SYSTEM_AUDIT_OPERATION::SetResGid:
            return "setresgid";
        case LX_SYSTEM_AUDIT_OPERATION::SetNamespace:
            return "setns";
        case LX_SYSTEM_AUDIT_OPERATION::Unshare:
            return "unshare";
        default:
            THROW_HR(E_INVALIDARG);
        }
    }

    uint32_t SystemAuditAllowedFields(LX_SYSTEM_AUDIT_OPERATION operation)
    {
        switch (operation)
        {
        case LX_SYSTEM_AUDIT_OPERATION::InitModule:
        case LX_SYSTEM_AUDIT_OPERATION::FinitModule:
            return LxSystemAuditResult;
        case LX_SYSTEM_AUDIT_OPERATION::SetNamespace:
        case LX_SYSTEM_AUDIT_OPERATION::Unshare:
            return LxSystemAuditResult | LxSystemAuditNamespace;
        case LX_SYSTEM_AUDIT_OPERATION::SetUid:
        case LX_SYSTEM_AUDIT_OPERATION::SetGid:
        case LX_SYSTEM_AUDIT_OPERATION::SetResGid:
            return LxSystemAuditResult | LxSystemAuditUid | LxSystemAuditGid;
        default:
            THROW_HR(E_INVALIDARG);
        }
    }
} // namespace

static_assert(MSG_KERNEL_MODULE_LOAD <= UINT16_MAX && MSG_PRIVILEGE_TRANSITION <= UINT16_MAX && MSG_NAMESPACE_CHANGE <= UINT16_MAX);

FormattedAuditEvent FormatSystemAudit(gsl::span<gsl::byte> bytes, const AuditAttribution* attribution)
{
    using Json = nlohmann::json;
    using wsl::shared::Localization;
    const auto* event = gslhelpers::try_get_struct<LX_INIT_SYSTEM_AUDIT>(bytes);
    THROW_HR_IF(
        E_INVALIDARG,
        !event || bytes.size() != sizeof(*event) || event->Header.MessageSize != sizeof(*event) ||
            event->Header.MessageType != event->Type);
    THROW_HR_IF(E_INVALIDARG, (event->Fields & ~SystemAuditAllowedFields(event->Operation)) != 0);
    THROW_HR_IF(
        E_INVALIDARG,
        ((event->Fields & LxSystemAuditUid) && event->NewUid == UINT32_MAX) ||
            ((event->Fields & LxSystemAuditGid) && event->NewGid == UINT32_MAX) ||
            ((event->Fields & LxSystemAuditResult) && event->Result == INT64_MIN) ||
            ((event->Fields & LxSystemAuditNamespace) && (event->NamespaceTypes & ~LxSystemAuditNamespaceAll) != 0));

    const auto* syscall = SystemSyscallName(event->Operation);
    Json data{{"schemaVersion", 1}, {"syscall", syscall}};
    AddAttributionJson(data, attribution);
    const auto number = [&](const char* name, uint32_t value, uint32_t unavailable = 0) {
        if (value != unavailable)
        {
            data[name] = value;
        }
    };
    number("pid", event->Pid);
    number("tid", event->Tid);
    number("uid", event->Uid, UINT32_MAX);
    number("euid", event->Euid, UINT32_MAX);
    number("gid", event->Gid, UINT32_MAX);
    number("egid", event->Egid, UINT32_MAX);
    AddNamespaceIdsJson(data, event->PidNamespace, event->MountNamespace, event->NetworkNamespace);
    AddTimestampJson(data, event->TimestampNs);
    if (event->Fields & LxSystemAuditResult)
    {
        THROW_HR_IF(E_INVALIDARG, event->Result < -4095);
        data["result"] = event->Result;
        if (event->Result < 0)
        {
            data["error"] = -event->Result;
        }
    }
    if (event->Fields & LxSystemAuditUid)
    {
        data["newUid"] = event->NewUid;
    }
    if (event->Fields & LxSystemAuditGid)
    {
        data["newGid"] = event->NewGid;
    }
    if (event->Fields & LxSystemAuditNamespace)
    {
        Json nsChange = Json::object();
        Json types = Json::array();
        for (const auto& [flag, name] :
             {std::pair{LxSystemAuditNamespaceCgroup, "cgroup"},
              {LxSystemAuditNamespaceIpc, "ipc"},
              {LxSystemAuditNamespaceNet, "net"},
              {LxSystemAuditNamespaceMount, "mnt"},
              {LxSystemAuditNamespacePid, "pid"},
              {LxSystemAuditNamespaceTime, "time"},
              {LxSystemAuditNamespaceUser, "user"},
              {LxSystemAuditNamespaceUts, "uts"}})
        {
            if ((event->NamespaceTypes & flag) != 0)
            {
                types.push_back(name);
            }
        }
        if (!types.empty())
        {
            nsChange["types"] = std::move(types);
        }
        if (event->OriginMountNamespace != 0)
        {
            nsChange["originMount"] = event->OriginMountNamespace;
        }
        for (const auto& [name, value] :
             {std::pair{"cgroup", event->NewCgroupNamespace},
              {"ipc", event->NewIpcNamespace},
              {"net", event->NewNetNamespace},
              {"mount", event->NewMountNamespace},
              {"pid", event->NewPidNamespace},
              {"time", event->NewTimeNamespace},
              {"user", event->NewUserNamespace},
              {"uts", event->NewUtsNamespace}})
        {
            if (value != 0)
            {
                nsChange[name] = value;
            }
        }
        if (!nsChange.empty())
        {
            data["namespaceChange"] = std::move(nsChange);
        }
    }

    static const Json c_emptyObject = Json::object();
    const auto& namespaces = data.contains("namespaceIds") ? data["namespaceIds"] : c_emptyObject;
    std::wstring body = Localization::MessageSecurityAuditSystemContextDisplay(
        FormatEventField(data, "pid"),
        FormatEventField(data, "tid"),
        FormatEventField(data, "uid"),
        FormatEventField(data, "euid"),
        FormatEventField(data, "gid"),
        FormatEventField(data, "egid"),
        FormatEventField(data, "timestampNs"),
        FormatEventField(namespaces, "pid"),
        FormatEventField(namespaces, "mount"),
        FormatEventField(namespaces, "network"));

    if (const auto attributionDisplay = FormatAttributionDisplay(data); !attributionDisplay.empty())
    {
        body = attributionDisplay + L"\n\n" + body;
    }

    switch (event->Operation)
    {
    case LX_SYSTEM_AUDIT_OPERATION::SetUid:
    case LX_SYSTEM_AUDIT_OPERATION::SetGid:
    case LX_SYSTEM_AUDIT_OPERATION::SetResGid:
        body += L"\n\n" + Localization::MessageSecurityAuditPrivilegeDisplay(
                              FormatEventField(data, "newUid"), FormatEventField(data, "newGid"));
        break;
    case LX_SYSTEM_AUDIT_OPERATION::SetNamespace:
    case LX_SYSTEM_AUDIT_OPERATION::Unshare:
    {
        const auto& nsChange = data.contains("namespaceChange") ? data["namespaceChange"] : c_emptyObject;
        body += L"\n\n" + Localization::MessageSecurityAuditNamespaceDisplay(
                              FormatEventField(nsChange, "types"),
                              FormatEventField(nsChange, "originMount"),
                              FormatEventField(nsChange, "cgroup"),
                              FormatEventField(nsChange, "ipc"),
                              FormatEventField(nsChange, "net"),
                              FormatEventField(nsChange, "mount"),
                              FormatEventField(nsChange, "pid"),
                              FormatEventField(nsChange, "time"),
                              FormatEventField(nsChange, "user"),
                              FormatEventField(nsChange, "uts"));
        break;
    }
    default:
        break;
    }

    body += L"\n\n" +
            Localization::MessageSecurityAuditResultDisplay(FormatEventField(data, "result"), FormatEventField(data, "error"));
    return {SerializeEventJson(data), FormatSyscallEventDisplay(syscall, body)};
}

void ReportSystemAudit(EventSource& source, const LX_INIT_SYSTEM_AUDIT& event, const FormattedAuditEvent& formatted)
{
    DWORD eventId;
    std::wstring description;
    switch (event.Operation)
    {
    case LX_SYSTEM_AUDIT_OPERATION::InitModule:
    case LX_SYSTEM_AUDIT_OPERATION::FinitModule:
        eventId = MSG_KERNEL_MODULE_LOAD;
        description = wsl::shared::Localization::MessageSecurityAuditKernelModuleLoad();
        break;
    case LX_SYSTEM_AUDIT_OPERATION::SetUid:
    case LX_SYSTEM_AUDIT_OPERATION::SetGid:
    case LX_SYSTEM_AUDIT_OPERATION::SetResGid:
        eventId = MSG_PRIVILEGE_TRANSITION;
        description = wsl::shared::Localization::MessageSecurityAuditPrivilegeTransition();
        break;
    case LX_SYSTEM_AUDIT_OPERATION::SetNamespace:
    case LX_SYSTEM_AUDIT_OPERATION::Unshare:
        eventId = MSG_NAMESPACE_CHANGE;
        description = wsl::shared::Localization::MessageSecurityAuditNamespaceChange();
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
