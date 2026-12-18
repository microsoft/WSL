// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "SecurityAudit.h"
#include "securityaudit/ProcessCreationAuditFormatter.h"
#include "securityaudit/ProcessExecutionAuditFormatter.h"
#include "securityaudit/NetworkAuditFormatter.h"
#include "securityaudit/SystemAuditFormatter.h"
#include "WslSecurity.h"
#include "registry.hpp"
#include "stringshared.h"
#include "wslpolicies.h"
#include "wslutil.h"
#include "wslsecurityaudit.h"
// precomp.h already supplies winternl's STRING and UNICODE_STRING definitions.
#pragma push_macro("_NTDEF_")
#define _NTDEF_
#include <ntsecapi.h>
#pragma pop_macro("_NTDEF_")
#include <wil/token_helpers.h>
#include <nlohmann/json.hpp>

namespace wsl::windows::common::securityaudit {
namespace {
    constexpr wchar_t c_source[] = L"Microsoft-Windows-WSL-SecurityAudit";

    wil::unique_handle AcquireTokenWithPrivilege(PCWSTR privilege)
    {
        wil::unique_handle processToken;
        THROW_IF_WIN32_BOOL_FALSE(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &processToken));
        wil::unique_handle token;
        THROW_IF_WIN32_BOOL_FALSE(DuplicateTokenEx(
            processToken.get(), TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES | TOKEN_IMPERSONATE, nullptr, SecurityImpersonation, TokenImpersonation, &token));
        security::EnableTokenPrivilege(token.get(), privilege);
        // AdjustTokenPrivileges can return TRUE without assigning the requested privilege.
        THROW_IF_WIN32_ERROR(GetLastError());
        return token;
    }

    void EnsureInstalled()
    {
        static wil::srwlock installLock;
        auto lock = installLock.lock_exclusive();
        auto token = AcquireTokenWithPrivilege(SE_SECURITY_NAME);
        auto impersonation = wil::impersonate_token(token.get());

        std::wstring name(c_source);
        std::wstring path = (wslutil::GetBasePath() / L"wsl.exe").wstring();
        AUTHZ_SOURCE_SCHEMA_REGISTRATION registration{};
        registration.dwFlags = AUTHZ_ALLOW_MULTIPLE_SOURCE_INSTANCES;
        registration.szEventSourceName = name.data();
        registration.szEventMessageFile = path.data();
        if (!AuthzInstallSecurityEventSource(0, &registration))
        {
            const auto error = GetLastError();
            THROW_WIN32_IF(error, error != ERROR_OBJECT_ALREADY_EXISTS);
        }
    }
} // namespace

uint32_t QueryEnabledCategories()
{
    auto self = wil::run_as_self();
    // Both category policy and Object Access -> Application Generated (required by Authz) must be enabled.
    GUID categories[] = {
        c_applicationGeneratedAuditSubcategory,
        c_processCreationAuditSubcategory,
        c_filteringPlatformConnectionAuditSubcategory,
        c_securitySystemExtensionAuditSubcategory,
        c_authorizationPolicyChangeAuditSubcategory};
    wil::unique_any<PAUDIT_POLICY_INFORMATION, decltype(&AuditFree), AuditFree> policy;
    THROW_LAST_ERROR_IF(!AuditQuerySystemPolicy(categories, ARRAYSIZE(categories), &policy));

    if ((policy.get()[0].AuditingInformation & POLICY_AUDIT_EVENT_SUCCESS) == 0)
    {
        return LxSecurityAuditNone;
    }

    uint32_t enabled = LxSecurityAuditNone;
    if ((policy.get()[1].AuditingInformation & POLICY_AUDIT_EVENT_SUCCESS) != 0)
    {
        enabled |= LxSecurityAuditProcessExecution | LxSecurityAuditProcessCreation;
    }
    if ((policy.get()[2].AuditingInformation & POLICY_AUDIT_EVENT_SUCCESS) != 0)
    {
        enabled |= LxSecurityAuditNetworkSuccess;
    }
    if ((policy.get()[2].AuditingInformation & POLICY_AUDIT_EVENT_FAILURE) != 0)
    {
        enabled |= LxSecurityAuditNetworkFailure;
    }
    if ((policy.get()[3].AuditingInformation & POLICY_AUDIT_EVENT_SUCCESS) != 0)
    {
        enabled |= LxSecurityAuditKernelModuleSuccess;
    }
    if ((policy.get()[4].AuditingInformation & POLICY_AUDIT_EVENT_SUCCESS) != 0)
    {
        enabled |= LxSecurityAuditPrivilegeSuccess;
    }

    const auto policiesKey = wsl::windows::policies::OpenPoliciesKey();
    const auto mountNamespacePolicy = wsl::windows::policies::GetAuditMountNamespaceChangesPolicy(policiesKey.get());
    if ((mountNamespacePolicy & wsl::windows::policies::c_auditMountNamespaceSuccess) != 0)
    {
        enabled |= LxSecurityAuditNamespaceSuccess;
    }
    if ((mountNamespacePolicy & wsl::windows::policies::c_auditMountNamespaceFailure) != 0)
    {
        enabled |= LxSecurityAuditNamespaceFailure;
    }

    return enabled;
}

bool Enabled()
{
    return QueryEnabledCategories() != LxSecurityAuditNone;
}

std::optional<std::string> GetHostDeviceId()
try
{
    auto self = wil::run_as_self();
    const auto key = registry::OpenKey(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Cryptography", KEY_READ);
    const auto machineGuid = registry::ReadString(key.get(), nullptr, L"MachineGuid", {});
    if (machineGuid.empty())
    {
        return std::nullopt;
    }
    return wsl::shared::string::WideToMultiByte(machineGuid);
}
catch (...)
{
    LOG_CAUGHT_EXCEPTION();
    return std::nullopt;
}

bool ShouldReportNetworkAudit(uint32_t categories, const LX_INIT_NETWORK_AUDIT& event)
{
    return ShouldAuditNetworkEvent(categories, event);
}

bool ShouldReportSystemAudit(uint32_t categories, const LX_INIT_SYSTEM_AUDIT& event)
{
    return ShouldAuditSystemEvent(categories, event);
}

void AddAttributionJson(nlohmann::json& data, const AuditAttribution* attribution)
{
    if (attribution == nullptr)
    {
        return;
    }
    if (attribution->HostDeviceId && !attribution->HostDeviceId->empty())
    {
        data["hostDeviceId"] = *attribution->HostDeviceId;
    }
    if (attribution->WslDeviceId && !attribution->WslDeviceId->empty())
    {
        data["wslDeviceId"] = *attribution->WslDeviceId;
    }
    if (attribution->DistroId && *attribution->DistroId != GUID{})
    {
        data["distroId"] = wsl::shared::string::GuidToString<char>(*attribution->DistroId);
    }
    if (attribution->DistroName && !attribution->DistroName->empty())
    {
        data["distro"] = wsl::shared::string::WideToMultiByte(*attribution->DistroName);
    }
    if (attribution->ContainerId && !attribution->ContainerId->empty())
    {
        data["containerId"] = *attribution->ContainerId;
    }
}

void AddNamespaceIdsJson(nlohmann::json& data, uint32_t pidNamespace, uint32_t mountNamespace, uint32_t networkNamespace)
{
    for (const auto& [name, value] :
         {std::pair{"pid", pidNamespace}, {"mount", mountNamespace}, {"network", networkNamespace}})
    {
        if (value != 0)
        {
            data["namespaceIds"][name] = value;
        }
    }
}

void AddTimestampJson(nlohmann::json& data, uint64_t timestampNs)
{
    if (timestampNs != 0)
    {
        data["timestampNs"] = std::to_string(timestampNs);
        data["timestampClock"] = "monotonic";
    }
}

std::wstring SerializeEventJson(const nlohmann::json& data)
{
    return wsl::shared::string::MultiByteToWide(EscapeEventParameters(data.dump(-1, ' ', true)));
}

std::wstring FormatAttributionDisplay(const nlohmann::json& data, bool includeDistribution)
{
    if (includeDistribution)
    {
        if (!data.contains("hostDeviceId") && !data.contains("wslDeviceId") && !data.contains("distro") &&
            !data.contains("distroId") && !data.contains("containerId"))
        {
            return {};
        }
        return wsl::shared::Localization::MessageSecurityAuditAttributionDisplay(
            FormatEventField(data, "hostDeviceId"),
            FormatEventField(data, "wslDeviceId"),
            FormatEventField(data, "distro"),
            FormatEventField(data, "distroId"),
            FormatEventField(data, "containerId"));
    }

    if (!data.contains("hostDeviceId") && !data.contains("wslDeviceId") && !data.contains("containerId"))
    {
        return {};
    }
    return wsl::shared::Localization::MessageSecurityAuditDeviceAttributionDisplay(
        FormatEventField(data, "hostDeviceId"), FormatEventField(data, "wslDeviceId"), FormatEventField(data, "containerId"));
}

void Uninstall()
{
    auto token = AcquireTokenWithPrivilege(SE_SECURITY_NAME);
    auto impersonation = wil::impersonate_token(token.get());
    if (!AuthzUninstallSecurityEventSource(0, c_source))
    {
        // Auditing may never have been enabled, so the source may not have been installed.
        const auto error = GetLastError();
        THROW_WIN32_IF(error, error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND);
    }
}

std::string EscapeEventParameters(std::string_view text)
{
    std::string escaped;
    escaped.reserve(text.size());
    for (const char character : text)
    {
        if (character == '%')
        {
            escaped += "\\u0025"; // Prevent Event Viewer parameter-message expansion.
        }
        else
        {
            escaped += character;
        }
    }
    return escaped;
}

std::wstring FormatEventField(const nlohmann::json& object, const char* name)
{
    const auto value = object.find(name);
    if (value == object.end())
    {
        return L"-";
    }
    auto text = value->dump(-1, ' ', true);
    if (value->is_string())
    {
        text = text.substr(1, text.size() - 2);
    }
    return wsl::shared::string::MultiByteToWide(EscapeEventParameters(text));
}

std::wstring NormalizeEventMessage(std::wstring_view text)
{
    std::wstring display;
    for (const auto character : text)
    {
        if (character == L'\r')
        {
            continue;
        }
        if (character == L'\n')
        {
            display += L'\r';
        }
        display += character;
    }
    return display;
}

std::wstring FormatSyscallEventDisplay(std::string_view syscall, std::wstring_view text)
{
    return NormalizeEventMessage(
        wsl::shared::Localization::MessageSecurityAuditSystemCall(wsl::shared::string::MultiByteToWide(std::string(syscall))) +
        L"\n\n" + std::wstring(text));
}

EventSource::EventSource(std::wstring wslcVmId) :
    m_wslcVmId(std::move(wslcVmId)), m_token(AcquireTokenWithPrivilege(SE_AUDIT_NAME))
{
    auto impersonation = wil::impersonate_token(m_token.get());
    EnsureInstalled();
    THROW_IF_WIN32_BOOL_FALSE(AuthzRegisterSecurityEventSource(0, c_source, &m_provider));
}

void EventSource::Close(AUTHZ_SECURITY_EVENT_PROVIDER_HANDLE provider) noexcept
{
    LOG_IF_WIN32_BOOL_FALSE(AuthzUnregisterSecurityEventSource(0, &provider));
}

void EventSource::Report(DWORD eventId, std::span<const std::wstring> fields)
{
    const size_t totalFields = fields.size() + (m_wslcVmId.empty() ? 0 : 1);
    THROW_HR_IF(E_INVALIDARG, eventId > UINT16_MAX || fields.size() < 2 || totalFields > USHRT_MAX);
    std::wstring wslcDisplayField;
    if (!m_wslcVmId.empty())
    {
        wslcDisplayField = fields[1] + L"\r\n" + wsl::shared::Localization::MessageWslcAuditVmId(m_wslcVmId);
    }
    auto impersonation = wil::impersonate_token(m_token.get());
    std::array<AUDIT_PARAM, 8> stackValues{};
    std::vector<AUDIT_PARAM> heapValues;
    AUDIT_PARAM* values = stackValues.data();
    if (totalFields > stackValues.size())
    {
        heapValues.resize(totalFields);
        values = heapValues.data();
    }
    for (size_t index = 0; index < fields.size(); ++index)
    {
        values[index].Type = APT_String;
        values[index].String =
            (index == 1 && !m_wslcVmId.empty()) ? wslcDisplayField.data() : const_cast<PWSTR>(fields[index].c_str());
    }
    if (!m_wslcVmId.empty())
    {
        // Append a machine-readable origin without shifting existing PID, JSON or display insertions.
        values[fields.size()].Type = APT_String;
        values[fields.size()].String = m_wslcVmId.data();
    }
    AUDIT_PARAMS parameters{sizeof(AUDIT_PARAMS), APF_AuditSuccess, static_cast<USHORT>(totalFields), values};
    THROW_IF_WIN32_BOOL_FALSE(AuthzReportSecurityEventFromParams(0, m_provider.get(), eventId, nullptr, &parameters));
}

AuditEventContext GetAuditEventContext(gsl::span<const gsl::byte> bytes)
{
    const auto* header = gslhelpers::try_get_struct<const MESSAGE_HEADER>(bytes);
    if (!header)
    {
        return {};
    }
    switch (header->MessageType)
    {
    case LxInitMessageProcessCreated:
        if (const auto* event = gslhelpers::try_get_struct<const LX_INIT_PROCESS_CREATED>(bytes))
        {
            return {event->PidNamespace, event->CgroupId};
        }
        break;
    case LxInitMessageNetworkAudit:
        if (const auto* event = gslhelpers::try_get_struct<const LX_INIT_NETWORK_AUDIT>(bytes))
        {
            return {event->PidNamespace, event->CgroupId};
        }
        break;
    case LxInitMessageSystemAudit:
        if (const auto* event = gslhelpers::try_get_struct<const LX_INIT_SYSTEM_AUDIT>(bytes))
        {
            return {event->PidNamespace, event->CgroupId};
        }
        break;
    case LxInitMessageProcessExecutedDetails:
        if (const auto* event = gslhelpers::try_get_struct<const LX_INIT_PROCESS_EXECUTED_DETAILS>(bytes))
        {
            return {event->PidNamespace, event->CgroupId};
        }
        break;
    default:
        break;
    }
    return {};
}

void ReportEvent(
    EventSource& source, gsl::span<gsl::byte> bytes, uint32_t categories, bool includeCommandLine, const AuditAttribution* attribution)
{
    const auto* header = gslhelpers::try_get_struct<MESSAGE_HEADER>(bytes);
    THROW_HR_IF(
        E_INVALIDARG,
        !header ||
            (header->MessageType != LxInitMessageProcessCreated && header->MessageType != LxInitMessageProcessExecutedDetails &&
             header->MessageType != LxInitMessageNetworkAudit && header->MessageType != LxInitMessageSystemAudit));

    FormattedAuditEvent formatted;
    bool shouldReport = true;
    try
    {
        switch (header->MessageType)
        {
        case LxInitMessageProcessCreated:
        {
            const auto* event = gslhelpers::try_get_struct<LX_INIT_PROCESS_CREATED>(bytes);
            THROW_HR_IF(E_INVALIDARG, !event);
            if ((categories & LxSecurityAuditProcessCreation) == 0)
            {
                shouldReport = false;
                break;
            }
            formatted = FormatProcessCreation(bytes, attribution);
            break;
        }
        case LxInitMessageNetworkAudit:
        {
            const auto* event = gslhelpers::try_get_struct<LX_INIT_NETWORK_AUDIT>(bytes);
            THROW_HR_IF(E_INVALIDARG, !event);
            if (!ShouldReportNetworkAudit(categories, *event))
            {
                shouldReport = false;
                break;
            }
            formatted = FormatNetworkAudit(bytes, attribution);
            break;
        }
        case LxInitMessageSystemAudit:
        {
            const auto* event = gslhelpers::try_get_struct<LX_INIT_SYSTEM_AUDIT>(bytes);
            THROW_HR_IF(E_INVALIDARG, !event);
            if (!ShouldReportSystemAudit(categories, *event))
            {
                shouldReport = false;
                break;
            }
            formatted = FormatSystemAudit(bytes, attribution);
            break;
        }
        case LxInitMessageProcessExecutedDetails:
        {
            const auto* event = gslhelpers::try_get_struct<LX_INIT_PROCESS_EXECUTED_DETAILS>(bytes);
            THROW_HR_IF(E_INVALIDARG, !event);
            if ((categories & LxSecurityAuditProcessExecution) == 0)
            {
                shouldReport = false;
                break;
            }
            formatted = FormatProcessExecution(bytes, includeCommandLine, attribution);
            break;
        }
        default:
            THROW_HR(E_INVALIDARG);
        }
    }
    catch (const wil::ResultException& error)
    {
        THROW_HR_IF(error.GetErrorCode(), error.GetErrorCode() != E_INVALIDARG);
        LOG_CAUGHT_EXCEPTION();
        return;
    }

    if (!shouldReport)
    {
        return;
    }

    switch (header->MessageType)
    {
    case LxInitMessageProcessCreated:
    {
        const auto* event = gslhelpers::try_get_struct<LX_INIT_PROCESS_CREATED>(bytes);
        ReportProcessCreation(source, event->ChildPid, formatted);
        break;
    }
    case LxInitMessageNetworkAudit:
    {
        const auto* event = gslhelpers::try_get_struct<LX_INIT_NETWORK_AUDIT>(bytes);
        ReportNetworkAudit(source, *event, formatted);
        break;
    }
    case LxInitMessageSystemAudit:
    {
        const auto* event = gslhelpers::try_get_struct<LX_INIT_SYSTEM_AUDIT>(bytes);
        ReportSystemAudit(source, *event, formatted);
        break;
    }
    case LxInitMessageProcessExecutedDetails:
    {
        const auto* event = gslhelpers::try_get_struct<LX_INIT_PROCESS_EXECUTED_DETAILS>(bytes);
        ReportProcessExecutionDetails(source, event->Pid, formatted);
        break;
    }
    default:
        break;
    }
}

QueuedEventWriter::QueuedEventWriter(
    ReportCallback report, size_t maxBytes, std::chrono::milliseconds drainTimeout, ErrorCallback onError) :
    m_report(std::move(report)),
    m_onError(std::move(onError)),
    m_maxBytes(maxBytes),
    m_drainTimeout(drainTimeout),
    m_worker(&QueuedEventWriter::WorkerLoop, this)
{
}

QueuedEventWriter::~QueuedEventWriter()
{
    Stop();
}

size_t QueuedEventWriter::EstimateEventBytes(size_t payloadSize, const AuditAttribution& attribution) noexcept
{
    size_t total = sizeof(PendingEvent) + payloadSize;
    if (attribution.HostDeviceId)
    {
        total += attribution.HostDeviceId->size();
    }
    if (attribution.WslDeviceId)
    {
        total += attribution.WslDeviceId->size();
    }
    if (attribution.DistroName)
    {
        total += attribution.DistroName->size() * sizeof(wchar_t);
    }
    if (attribution.ContainerId)
    {
        total += attribution.ContainerId->size();
    }
    return total;
}

bool QueuedEventWriter::Enqueue(gsl::span<const gsl::byte> bytes, AuditAttribution attribution)
{
    const auto accountedBytes = EstimateEventBytes(bytes.size(), attribution);
    uint64_t dropsToLog = 0;
    {
        std::lock_guard lock{m_mutex};
        if (m_stopping)
        {
            return false;
        }

        if (accountedBytes > m_maxBytes || m_queuedBytes + accountedBytes > m_maxBytes)
        {
            ++m_droppedCount;
            ++m_unreportedDrops;
            const auto now = std::chrono::steady_clock::now();
            if (m_lastDropLog.time_since_epoch().count() == 0 || (now - m_lastDropLog) >= std::chrono::seconds(5))
            {
                dropsToLog = m_unreportedDrops;
                m_unreportedDrops = 0;
                m_lastDropLog = now;
            }
        }
        else
        {
            PendingEvent item;
            item.Bytes.assign(bytes.begin(), bytes.end());
            item.Attribution = std::move(attribution);
            item.AccountedBytes = accountedBytes;
            m_queuedBytes += accountedBytes;
            m_queue.push_back(std::move(item));
            m_cv.notify_one();
            return true;
        }
    }

    if (dropsToLog > 0)
    {
        WSL_LOG("SecurityAuditQueueDroppedEvents", TraceLoggingValue(dropsToLog, "DroppedEvents"));
    }

    return false;
}

void QueuedEventWriter::Stop()
{
    {
        std::lock_guard lock{m_mutex};
        if (!m_stopping)
        {
            m_stopping = true;
            m_drainDeadline = std::chrono::steady_clock::now() + m_drainTimeout;
        }
    }
    m_cv.notify_all();
    if (m_worker.joinable())
    {
        m_worker.join();
    }
}

uint64_t QueuedEventWriter::DroppedCount() const noexcept
{
    std::lock_guard lock{m_mutex};
    return m_droppedCount;
}

size_t QueuedEventWriter::QueuedBytes() const noexcept
{
    std::lock_guard lock{m_mutex};
    return m_queuedBytes;
}

HRESULT QueuedEventWriter::FatalError() const noexcept
{
    std::lock_guard lock{m_mutex};
    return m_fatalError;
}

void QueuedEventWriter::WorkerLoop()
{
    wslutil::SetThreadDescription(L"SecurityAudit - Writer");
    for (;;)
    {
        PendingEvent event;
        {
            std::unique_lock lock{m_mutex};
            m_cv.wait(lock, [&] { return !m_queue.empty() || m_stopping; });
            if (m_queue.empty())
            {
                break;
            }

            if (m_stopping && std::chrono::steady_clock::now() >= m_drainDeadline)
            {
                const auto remaining = m_queue.size();
                m_droppedCount += remaining;
                m_queue.clear();
                m_queuedBytes = 0;
                WSL_LOG(
                    "SecurityAuditQueueDrainTimeout",
                    TraceLoggingValue(remaining, "DroppedEvents"),
                    TraceLoggingValue(m_drainTimeout.count(), "DrainTimeoutMs"));
                break;
            }

            event = std::move(m_queue.front());
            m_queue.pop_front();
            m_queuedBytes -= event.AccountedBytes;
        }

        try
        {
            m_report(gsl::make_span(event.Bytes), event.Attribution);
        }
        catch (...)
        {
            const auto hr = wil::ResultFromCaughtException();
            LOG_CAUGHT_EXCEPTION();
            {
                std::lock_guard lock{m_mutex};
                m_fatalError = hr;
                m_stopping = true;
                m_queue.clear();
                m_queuedBytes = 0;
            }
            if (m_onError)
            {
                try
                {
                    m_onError(hr);
                }
                CATCH_LOG();
            }
            break;
        }
    }

    uint64_t finalDrops = 0;
    {
        std::lock_guard lock{m_mutex};
        finalDrops = m_unreportedDrops;
        m_unreportedDrops = 0;
    }
    if (finalDrops > 0)
    {
        WSL_LOG("SecurityAuditQueueDroppedEvents", TraceLoggingValue(finalDrops, "DroppedEvents"));
    }
}

} // namespace wsl::windows::common::securityaudit
