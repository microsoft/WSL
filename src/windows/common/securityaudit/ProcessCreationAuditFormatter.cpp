// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "securityaudit/ProcessCreationAuditFormatter.h"
#include "SecurityAudit.h"
#include "lxinitshared.h"
#include "stringshared.h"
#include "wslsecurityaudit.h"
#include <nlohmann/json.hpp>

namespace wsl::windows::common::securityaudit {

static_assert(MSG_PROCESS_CREATED <= UINT16_MAX);

FormattedAuditEvent FormatProcessCreation(gsl::span<gsl::byte> bytes, const AuditAttribution* attribution)
{
    using Json = nlohmann::json;
    const auto* event = gslhelpers::try_get_struct<LX_INIT_PROCESS_CREATED>(bytes);
    THROW_HR_IF(
        E_INVALIDARG,
        !event || bytes.size() != sizeof(*event) || event->Header.MessageSize != sizeof(*event) ||
            event->Header.MessageType != event->Type || event->ChildPid == 0 || event->ChildTid == 0);

    Json data{{"schemaVersion", 1}, {"childPid", event->ChildPid}, {"childTid", event->ChildTid}};
    AddAttributionJson(data, attribution);
    if (event->ParentPid != 0)
    {
        data["parentPid"] = event->ParentPid;
    }
    if (event->Uid != UINT32_MAX)
    {
        data["uid"] = event->Uid;
    }
    if (event->Gid != UINT32_MAX)
    {
        data["gid"] = event->Gid;
    }
    AddNamespaceIdsJson(data, event->PidNamespace, event->MountNamespace, event->NetworkNamespace);
    if (event->CgroupId != 0)
    {
        data["cgroupId"] = std::to_string(event->CgroupId);
    }
    AddTimestampJson(data, event->TimestampNs);

    static const Json c_emptyObject = Json::object();
    const auto& namespaces = data.contains("namespaceIds") ? data["namespaceIds"] : c_emptyObject;
    auto text = wsl::shared::Localization::MessageSecurityAuditProcessCreationDisplay(
        FormatEventField(data, "parentPid"),
        FormatEventField(data, "childPid"),
        FormatEventField(data, "childTid"),
        FormatEventField(data, "timestampNs"),
        FormatEventField(data, "uid"),
        FormatEventField(data, "gid"),
        FormatEventField(data, "cgroupId"),
        FormatEventField(namespaces, "pid"),
        FormatEventField(namespaces, "mount"),
        FormatEventField(namespaces, "network"));
    if (const auto attributionDisplay = FormatAttributionDisplay(data); !attributionDisplay.empty())
    {
        text = attributionDisplay + L"\n\n" + text;
    }
    return {SerializeEventJson(data), NormalizeEventMessage(text)};
}

void ReportProcessCreation(EventSource& source, uint32_t childPid, const FormattedAuditEvent& formatted)
{
    THROW_HR_IF(E_INVALIDARG, childPid == 0);
    std::array<std::wstring, 4> fields{
        std::to_wstring(childPid),
        wsl::shared::Localization::MessageSecurityAuditProcessCreation(),
        formatted.Details,
        formatted.Display};
    source.Report(MSG_PROCESS_CREATED, fields);
}

} // namespace wsl::windows::common::securityaudit
