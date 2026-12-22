// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "SecurityAudit.h"
#include "wslsecurityaudit.h"
// precomp.h already supplies winternl's STRING and UNICODE_STRING definitions.
#pragma push_macro("_NTDEF_")
#define _NTDEF_
#include <ntsecapi.h>
#pragma pop_macro("_NTDEF_")
#include <wil/token_helpers.h>

namespace wsl::windows::common::securityaudit {

bool Enabled()
{
    auto self = wil::run_as_self();
    wil::unique_any<PAUDIT_POLICY_INFORMATION, decltype(&AuditFree), AuditFree> policy;
    THROW_LAST_ERROR_IF(!AuditQuerySystemPolicy(&c_processCreationAuditSubcategory, 1, &policy));
    return (policy.get()[0].AuditingInformation & POLICY_AUDIT_EVENT_SUCCESS) != 0;
}

EventSource::EventSource()
{
    THROW_IF_WIN32_ERROR(EventRegister(&WslSecurityAudit, nullptr, nullptr, &m_provider));
}

void EventSource::ProcessExecuted(uint32_t pid)
{
    THROW_HR_IF(E_INVALIDARG, pid == 0);
    // EventWrite also returns success when the provider has no enabled consumer.
    THROW_WIN32_IF(ERROR_INVALID_STATE, !EventEnabled(m_provider.get(), &MSG_PROCESS_EXECUTED));
    const std::wstring fields[] = {
        std::to_wstring(pid),
        wsl::shared::Localization::MessageSecurityAuditProcessExecuted(),
        wsl::shared::Localization::MessageSecurityAuditProcessId()};
    std::array<EVENT_DATA_DESCRIPTOR, ARRAYSIZE(fields)> values{};
    for (size_t index = 0; index < values.size(); ++index)
    {
        const auto& field = fields[index];
        EventDataDescCreate(&values[index], field.c_str(), gsl::narrow<ULONG>((field.size() + 1) * sizeof(wchar_t)));
    }
    THROW_IF_WIN32_ERROR(EventWrite(m_provider.get(), &MSG_PROCESS_EXECUTED, static_cast<ULONG>(values.size()), values.data()));
}

} // namespace wsl::windows::common::securityaudit
