// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include <authz.h>
#include <gsl/gsl>
#include <guiddef.h>
#include <wil/resource.h>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <nlohmann/json_fwd.hpp>
#include "lxinitshared.h"

namespace wsl::windows::common::securityaudit {

inline constexpr GUID c_processCreationAuditSubcategory{0x0cce922b, 0x69ae, 0x11d9, {0xbe, 0xd3, 0x50, 0x50, 0x54, 0x50, 0x30, 0x30}};
inline constexpr GUID c_applicationGeneratedAuditSubcategory{0x0cce9222, 0x69ae, 0x11d9, {0xbe, 0xd3, 0x50, 0x50, 0x54, 0x50, 0x30, 0x30}};
inline constexpr GUID c_filteringPlatformConnectionAuditSubcategory{
    0x0cce9226, 0x69ae, 0x11d9, {0xbe, 0xd3, 0x50, 0x50, 0x54, 0x50, 0x30, 0x30}};
inline constexpr GUID c_securitySystemExtensionAuditSubcategory{0x0cce9211, 0x69ae, 0x11d9, {0xbe, 0xd3, 0x50, 0x50, 0x54, 0x50, 0x30, 0x30}};
inline constexpr GUID c_authorizationPolicyChangeAuditSubcategory{0x0cce9231, 0x69ae, 0x11d9, {0xbe, 0xd3, 0x50, 0x50, 0x54, 0x50, 0x30, 0x30}};

struct AuditDistribution
{
    GUID Id;
    std::wstring Name;
};

struct AuditAttribution
{
    std::optional<std::string> HostDeviceId;
    std::optional<std::string> WslDeviceId;
    std::optional<GUID> DistroId;
    std::optional<std::wstring> DistroName;
    std::optional<std::string> ContainerId;
};

struct FormattedAuditEvent
{
    std::wstring Details;
    std::wstring Display;
};

uint32_t QueryEnabledCategories();
bool Enabled();
void Uninstall();
std::optional<std::string> GetHostDeviceId();
bool ShouldReportNetworkAudit(uint32_t categories, const LX_INIT_NETWORK_AUDIT& event);
bool ShouldReportSystemAudit(uint32_t categories, const LX_INIT_SYSTEM_AUDIT& event);

void AddAttributionJson(nlohmann::json& data, const AuditAttribution* attribution);
void AddNamespaceIdsJson(nlohmann::json& data, uint32_t pidNamespace, uint32_t mountNamespace, uint32_t networkNamespace);
void AddTimestampJson(nlohmann::json& data, uint64_t timestampNs);
std::wstring SerializeEventJson(const nlohmann::json& data);
std::wstring FormatAttributionDisplay(const nlohmann::json& data, bool includeDistribution = true);

std::string EscapeEventParameters(std::string_view text);
std::wstring FormatEventField(const nlohmann::json& object, const char* name);
std::wstring NormalizeEventMessage(std::wstring_view text);
std::wstring FormatSyscallEventDisplay(std::string_view syscall, std::wstring_view text);

struct AuditEventContext
{
    uint32_t PidNamespace{};
    uint64_t CgroupId{};
};

AuditEventContext GetAuditEventContext(gsl::span<const gsl::byte> bytes);

class EventSource
{
public:
    explicit EventSource(std::wstring wslcVmId = {});
    NON_COPYABLE(EventSource);
    NON_MOVABLE(EventSource);

    void Report(DWORD eventId, std::span<const std::wstring> fields);

private:
    static void Close(AUTHZ_SECURITY_EVENT_PROVIDER_HANDLE provider) noexcept;
    std::wstring m_wslcVmId;
    wil::unique_handle m_token;
    wil::unique_any<AUTHZ_SECURITY_EVENT_PROVIDER_HANDLE, decltype(&Close), Close> m_provider;
};

void ReportEvent(
    EventSource& source,
    gsl::span<gsl::byte> bytes,
    uint32_t categories,
    bool includeCommandLine,
    const AuditAttribution* attribution = nullptr);

class QueuedEventWriter
{
public:
    using ReportCallback = std::function<void(gsl::span<gsl::byte>, const AuditAttribution&)>;
    using ErrorCallback = std::function<void(HRESULT)>;

    static constexpr size_t c_defaultMaxBytes = 16 * 1024 * 1024;
    static constexpr std::chrono::milliseconds c_defaultDrainTimeout{2000};

    explicit QueuedEventWriter(
        ReportCallback report,
        size_t maxBytes = c_defaultMaxBytes,
        std::chrono::milliseconds drainTimeout = c_defaultDrainTimeout,
        ErrorCallback onError = {});
    ~QueuedEventWriter();
    NON_COPYABLE(QueuedEventWriter);
    NON_MOVABLE(QueuedEventWriter);

    bool Enqueue(gsl::span<const gsl::byte> bytes, AuditAttribution attribution);
    void Stop();

    uint64_t DroppedCount() const noexcept;
    size_t QueuedBytes() const noexcept;
    HRESULT FatalError() const noexcept;

private:
    struct PendingEvent
    {
        std::vector<gsl::byte> Bytes;
        AuditAttribution Attribution;
        size_t AccountedBytes{};
    };

    static size_t EstimateEventBytes(size_t payloadSize, const AuditAttribution& attribution) noexcept;
    void WorkerLoop();

    ReportCallback m_report;
    ErrorCallback m_onError;
    size_t m_maxBytes{};
    std::chrono::milliseconds m_drainTimeout{};

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<PendingEvent> m_queue;
    size_t m_queuedBytes{};
    uint64_t m_droppedCount{};
    uint64_t m_unreportedDrops{};
    std::chrono::steady_clock::time_point m_lastDropLog{};
    std::chrono::steady_clock::time_point m_drainDeadline{};
    HRESULT m_fatalError{S_OK};
    bool m_stopping{};
    std::thread m_worker;
};

} // namespace wsl::windows::common::securityaudit
