// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include <authz.h>
#include <gsl/gsl>
#include <guiddef.h>
#include <wil/resource.h>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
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

} // namespace wsl::windows::common::securityaudit
