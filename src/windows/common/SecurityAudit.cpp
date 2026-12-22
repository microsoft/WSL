// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "SecurityAudit.h"
#include "securityaudit/ProcessCreationAuditFormatter.h"
#include "securityaudit/ProcessExecutionAuditFormatter.h"
#include "securityaudit/NetworkAuditFormatter.h"
#include "securityaudit/SystemAuditFormatter.h"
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

uint32_t QueryEnabledCategories()
{
    auto self = wil::run_as_self();
    GUID categories[] = {
        c_processCreationAuditSubcategory,
        c_filteringPlatformConnectionAuditSubcategory,
        c_securitySystemExtensionAuditSubcategory,
        c_authorizationPolicyChangeAuditSubcategory};
    wil::unique_any<PAUDIT_POLICY_INFORMATION, decltype(&AuditFree), AuditFree> policy;
    THROW_LAST_ERROR_IF(!AuditQuerySystemPolicy(categories, ARRAYSIZE(categories), &policy));

    uint32_t enabled = LxSecurityAuditNone;
    if ((policy.get()[0].AuditingInformation & POLICY_AUDIT_EVENT_SUCCESS) != 0)
    {
        enabled |= LxSecurityAuditProcessExecution | LxSecurityAuditProcessCreation;
    }
    if ((policy.get()[1].AuditingInformation & POLICY_AUDIT_EVENT_SUCCESS) != 0)
    {
        enabled |= LxSecurityAuditNetworkSuccess;
    }
    if ((policy.get()[1].AuditingInformation & POLICY_AUDIT_EVENT_FAILURE) != 0)
    {
        enabled |= LxSecurityAuditNetworkFailure;
    }
    if ((policy.get()[2].AuditingInformation & POLICY_AUDIT_EVENT_SUCCESS) != 0)
    {
        enabled |= LxSecurityAuditKernelModuleSuccess;
    }
    if ((policy.get()[3].AuditingInformation & POLICY_AUDIT_EVENT_SUCCESS) != 0)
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

EventSource::EventSource(std::wstring wslcVmId) : m_wslcVmId(std::move(wslcVmId))
{
    THROW_IF_WIN32_ERROR(EventRegister(&WslSecurityAudit, nullptr, nullptr, &m_provider));
}

void EventSource::Report(const EVENT_DESCRIPTOR& event, uint32_t pid, std::wstring description, const FormattedAuditEvent& formatted)
{
    // EventWrite also returns success when the provider has no enabled consumer.
    THROW_WIN32_IF(ERROR_INVALID_STATE, !EventEnabled(m_provider.get(), &event));
    const auto vmPid = pid != 0 ? std::to_wstring(pid) : L"";
    if (!m_wslcVmId.empty())
    {
        description += L"\r\n" + wsl::shared::Localization::MessageWslcAuditVmId(m_wslcVmId);
    }
    const std::wstring* fields[] = {&vmPid, &description, &formatted.Details, &formatted.Display, &m_wslcVmId};
    std::array<EVENT_DATA_DESCRIPTOR, ARRAYSIZE(fields)> values{};
    for (size_t index = 0; index < values.size(); ++index)
    {
        const auto& field = *fields[index];
        EventDataDescCreate(&values[index], field.c_str(), gsl::narrow<ULONG>((field.size() + 1) * sizeof(wchar_t)));
    }
    THROW_IF_WIN32_ERROR(EventWrite(m_provider.get(), &event, static_cast<ULONG>(values.size()), values.data()));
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
