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
            return LxSystemAuditResult | LxSystemAuditComm;
        case LX_SYSTEM_AUDIT_OPERATION::SetNamespace:
        case LX_SYSTEM_AUDIT_OPERATION::Unshare:
            return LxSystemAuditResult | LxSystemAuditComm | LxSystemAuditNamespace;
        case LX_SYSTEM_AUDIT_OPERATION::SetUid:
        case LX_SYSTEM_AUDIT_OPERATION::SetGid:
        case LX_SYSTEM_AUDIT_OPERATION::SetResGid:
            return LxSystemAuditResult | LxSystemAuditUid | LxSystemAuditGid | LxSystemAuditComm;
        default:
            THROW_HR(E_INVALIDARG);
        }
    }
} // namespace

static_assert(MSG_KERNEL_MODULE_LOAD <= UINT16_MAX && MSG_PRIVILEGE_TRANSITION <= UINT16_MAX && MSG_NAMESPACE_CHANGE <= UINT16_MAX);

std::wstring FormatSystemAudit(gsl::span<gsl::byte> bytes, const AuditAttribution* attribution)
{
    using Json = nlohmann::json;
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

    Json data{{"schemaVersion", 1}, {"syscall", SystemSyscallName(event->Operation)}};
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
    for (const auto& [name, value] :
         {std::pair{"pid", event->PidNamespace}, {"mount", event->MountNamespace}, {"network", event->NetworkNamespace}})
    {
        if (value != 0)
        {
            data["namespaceIds"][name] = value;
        }
    }
    if (event->TimestampNs != 0)
    {
        data["timestampNs"] = std::to_string(event->TimestampNs);
        data["timestampClock"] = "monotonic";
    }
    if (event->Fields & LxSystemAuditComm)
    {
        const auto* end = static_cast<const char*>(memchr(event->Comm, '\0', sizeof(event->Comm)));
        THROW_HR_IF(E_INVALIDARG, end == nullptr);
        const std::string comm(event->Comm, end);
        if (!comm.empty())
        {
            try
            {
                Json commJson = comm;
                (void)commJson.dump();
                data["executable"] = std::move(commJson);
            }
            catch (const Json::type_error&)
            {
                LOG_HR_MSG(HRESULT_FROM_WIN32(ERROR_NO_UNICODE_TRANSLATION), "Omitted non-UTF-8 audit field: executable");
                data["invalidFields"].push_back("executable");
            }
        }
    }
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
    return wsl::shared::string::MultiByteToWide(EscapeEventParameters(data.dump(-1, ' ', true)));
}

std::wstring FormatSystemAuditDisplay(LX_SYSTEM_AUDIT_OPERATION operation, std::wstring_view details)
{
    using Json = nlohmann::json;
    using wsl::shared::Localization;
    const auto data = Json::parse(wsl::shared::string::WideToMultiByte(std::wstring(details)));
    THROW_HR_IF(E_INVALIDARG, !data.is_object());
    const auto namespaces = data.value("namespaceIds", Json::object());
    THROW_HR_IF(E_INVALIDARG, !namespaces.is_object());

    std::wstring body = Localization::MessageSecurityAuditSystemContextDisplay(
        FormatEventField(data, "pid"),
        FormatEventField(data, "tid"),
        FormatEventField(data, "executable"),
        FormatEventField(data, "uid"),
        FormatEventField(data, "euid"),
        FormatEventField(data, "gid"),
        FormatEventField(data, "egid"),
        FormatEventField(data, "timestampNs"),
        FormatEventField(namespaces, "pid"),
        FormatEventField(namespaces, "mount"),
        FormatEventField(namespaces, "network"));

    if (const auto attribution = FormatAttributionDisplay(data); !attribution.empty())
    {
        body = attribution + L"\n\n" + body;
    }

    switch (operation)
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
        const auto nsChange = data.value("namespaceChange", Json::object());
        THROW_HR_IF(E_INVALIDARG, !nsChange.is_object());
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
    return FormatSyscallEventDisplay(SystemSyscallName(operation), body);
}

void ReportSystemAudit(EventSource& source, const LX_INIT_SYSTEM_AUDIT& event, std::wstring_view details)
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
        std::wstring(details),
        FormatSystemAuditDisplay(event.Operation, details)};
    source.Report(eventId, fields);
}

} // namespace wsl::windows::common::securityaudit
