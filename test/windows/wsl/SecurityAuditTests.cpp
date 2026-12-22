// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "PluginTests.h"
#include "SecurityAudit.h"
#include "WslSecurity.h"
#include "registry.hpp"
#include "wslsecurityaudit.h"
#pragma push_macro("_NTDEF_")
#define _NTDEF_
#include <ntsecapi.h>
#pragma pop_macro("_NTDEF_")
#include <winevt.h>
#include <regex>

namespace SecurityAuditTests {
namespace {
    constexpr wchar_t c_source[] = L"Microsoft-Windows-WSL-SecurityAudit";
    constexpr wchar_t c_channel[] = L"Microsoft-Windows-WSL/SecurityAudit";
    constexpr GUID c_applicationGeneratedAuditSubcategory{0x0cce9222, 0x69ae, 0x11d9, {0xbe, 0xd3, 0x50, 0x50, 0x54, 0x50, 0x30, 0x30}};
    using unique_evt = wil::unique_any<EVT_HANDLE, decltype(&EvtClose), EvtClose>;
    using unique_audit_policy = wil::unique_any<PAUDIT_POLICY_INFORMATION, decltype(&AuditFree), AuditFree>;

    struct AuditEvent
    {
        unique_evt handle;
        DWORD id;
        std::vector<std::wstring> strings;
    };

    unique_evt QueryEvents(PCWSTR channel, PCWSTR filter)
    {
        unique_evt query{EvtQuery(nullptr, channel, filter, EvtQueryChannelPath | EvtQueryReverseDirection)};
        THROW_LAST_ERROR_IF(!query);
        return query;
    }

    unique_evt NextEvent(EVT_HANDLE query)
    {
        unique_evt event;
        DWORD returned{};
        if (!EvtNext(query, 1, &event, INFINITE, 0, &returned))
        {
            THROW_LAST_ERROR_IF(GetLastError() != ERROR_NO_MORE_ITEMS);
        }
        return event;
    }

    std::vector<EVT_VARIANT> RenderValues(EVT_HANDLE event, EVT_RENDER_CONTEXT_FLAGS flags, DWORD& count)
    {
        unique_evt context{EvtCreateRenderContext(0, nullptr, flags)};
        THROW_LAST_ERROR_IF(!context);
        DWORD bytes{};
        THROW_LAST_ERROR_IF(!EvtRender(context.get(), event, EvtRenderEventValues, 0, nullptr, &bytes, &count) && GetLastError() != ERROR_INSUFFICIENT_BUFFER);
        std::vector<EVT_VARIANT> buffer((bytes + sizeof(EVT_VARIANT) - 1) / sizeof(EVT_VARIANT));
        THROW_IF_WIN32_BOOL_FALSE(EvtRender(context.get(), event, EvtRenderEventValues, bytes, buffer.data(), &bytes, &count));
        return buffer;
    }

    uint64_t LatestRecord(PCWSTR channel = c_channel)
    {
        auto query = QueryEvents(channel, L"*");
        auto event = NextEvent(query.get());
        if (!event)
        {
            return 0;
        }
        DWORD count{};
        const auto system = RenderValues(event.get(), EvtRenderContextSystem, count);
        THROW_HR_IF(E_UNEXPECTED, count <= EvtSystemEventRecordId);
        return system[EvtSystemEventRecordId].UInt64Val;
    }

    std::optional<AuditEvent> FindAuditEvent(uint64_t after, const std::function<bool(const AuditEvent&)>& matches)
    {
        auto query =
            QueryEvents(c_channel, std::format(L"*[System[Provider[@Name='{}'] and EventRecordID > {}]]", c_source, after).c_str());
        while (auto handle = NextEvent(query.get()))
        {
            DWORD count{};
            const auto system = RenderValues(handle.get(), EvtRenderContextSystem, count);
            THROW_HR_IF(E_UNEXPECTED, count <= EvtSystemEventID);
            AuditEvent event{std::move(handle), system[EvtSystemEventID].UInt16Val, {}};
            const auto values = RenderValues(event.handle.get(), EvtRenderContextUser, count);
            for (DWORD index = 0; index < count; ++index)
            {
                THROW_HR_IF(E_UNEXPECTED, values[index].Type != EvtVarTypeString);
                event.strings.emplace_back(values[index].StringVal);
            }
            if (matches(event))
            {
                return event;
            }
        }
        return {};
    }

    std::optional<AuditEvent> FindAuditEvent(uint64_t after, uint32_t pid)
    {
        return FindAuditEvent(after, [pid](const AuditEvent& event) {
            return event.id == MSG_PROCESS_EXECUTED.Id && !event.strings.empty() && event.strings.front() == std::to_wstring(pid);
        });
    }

    void VerifyRenderedEvent(const AuditEvent& event, uint32_t pid)
    {
        VERIFY_ARE_EQUAL(size_t{3}, event.strings.size());
        VERIFY_ARE_EQUAL(std::to_wstring(pid), event.strings[0]);
        VERIFY_ARE_EQUAL(wsl::shared::Localization::MessageSecurityAuditProcessExecuted(), event.strings[1]);
        VERIFY_ARE_EQUAL(wsl::shared::Localization::MessageSecurityAuditProcessId(), event.strings[2]);

        unique_evt publisher{EvtOpenPublisherMetadata(nullptr, c_source, nullptr, 0, 0)};
        THROW_LAST_ERROR_IF(!publisher);
        DWORD size{};
        THROW_LAST_ERROR_IF(
            !EvtFormatMessage(publisher.get(), event.handle.get(), 0, 0, nullptr, EvtFormatMessageEvent, 0, nullptr, &size) &&
            GetLastError() != ERROR_INSUFFICIENT_BUFFER);
        std::wstring rendered(size, L'\0');
        THROW_IF_WIN32_BOOL_FALSE(
            EvtFormatMessage(publisher.get(), event.handle.get(), 0, 0, nullptr, EvtFormatMessageEvent, size, rendered.data(), &size));
        VERIFY_IS_TRUE(rendered.starts_with(event.strings[1] + L"\r\n" + event.strings[2] + L" " + event.strings[0]));
    }

    void VerifyAuditPolicy(bool processCreation, bool applicationGenerated)
    {
        wil::unique_handle processToken;
        THROW_IF_WIN32_BOOL_FALSE(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &processToken));
        wil::unique_handle token;
        THROW_IF_WIN32_BOOL_FALSE(DuplicateTokenEx(
            processToken.get(), TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES | TOKEN_IMPERSONATE, nullptr, SecurityImpersonation, TokenImpersonation, &token));
        wsl::windows::common::security::EnableTokenPrivilege(token.get(), SE_SECURITY_NAME);
        // A successful BOOL result does not guarantee that the privilege was assigned.
        THROW_IF_WIN32_ERROR(GetLastError());
        auto impersonation = wil::impersonate_token(token.get());

        GUID categories[] = {wsl::windows::common::securityaudit::c_processCreationAuditSubcategory, c_applicationGeneratedAuditSubcategory};
        unique_audit_policy original;
        THROW_LAST_ERROR_IF(!AuditQuerySystemPolicy(categories, ARRAYSIZE(categories), &original));
        for (size_t index = 0; index < ARRAYSIZE(categories); ++index)
        {
            // Zero means "leave unchanged" to AuditSetSystemPolicy, not "disable auditing".
            if (original.get()[index].AuditingInformation == POLICY_AUDIT_EVENT_UNCHANGED)
            {
                original.get()[index].AuditingInformation = POLICY_AUDIT_EVENT_NONE;
            }
        }
        StopWslService();
        auto restart = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [] { RestartWslService(); });
        auto restore = wil::scope_exit_log(
            WI_DIAGNOSTICS_INFO, [&] { VERIFY_IS_TRUE(AuditSetSystemPolicy(original.get(), ARRAYSIZE(categories)) != FALSE); });

        AUDIT_POLICY_INFORMATION policy[] = {original.get()[0], original.get()[1]};
        policy[0].AuditingInformation = processCreation ? POLICY_AUDIT_EVENT_SUCCESS : POLICY_AUDIT_EVENT_NONE;
        policy[1].AuditingInformation = applicationGenerated ? POLICY_AUDIT_EVENT_SUCCESS : POLICY_AUDIT_EVENT_NONE;
        THROW_LAST_ERROR_IF(!AuditSetSystemPolicy(policy, ARRAYSIZE(policy)));

        const bool enabled = processCreation;
        const size_t probeCount = enabled ? 120 : 12;
        const auto command = std::format(
            L"set -eu\n"
            L"i=0\n"
            L"while [ \"$i\" -lt {} ]; do\n"
            L"  sh -c 'printf \"AUDIT_PID=%s\\n\" \"$$\"; exec /bin/true'\n"
            L"  if pgrep -f '^wsl-audit-collector ' >/dev/null; then printf 'AUDIT_COLLECTING\\n'; fi\n"
            L"  i=$((i + 1))\n"
            L"  sleep 0.25\n"
            L"done\n"
            L"printf 'AUDIT_DONE\\n'\n",
            probeCount);

        GUID id{};
        THROW_IF_FAILED(CoCreateGuid(&id));
        const auto logFile =
            std::filesystem::temp_directory_path() / std::format(L"wsl-audit-{}.log", wsl::shared::string::GuidToString<wchar_t>(id));
        auto deleteLog = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] { std::filesystem::remove(logFile); });
        const auto plugin = std::filesystem::path(wil::GetModuleFileNameW(wil::GetModuleInstanceHandle()).get()).parent_path() /
                            L"testplugin.dll";
        VERIFY_IS_TRUE(std::filesystem::exists(plugin));

        RegistryKeyChange pluginRegistration(
            HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Lxss\\Plugins", L"TestPlugin", plugin.wstring());
        RegistryKeyChange testType(HKEY_LOCAL_MACHINE, c_configKey, c_testType, static_cast<DWORD>(PluginTestType::RunVmCommand));
        RegistryKeyChange pluginLog(HKEY_LOCAL_MACHINE, c_configKey, c_logFile, logFile.wstring());
        RegistryKeyChange vmCommand(HKEY_LOCAL_MACHINE, c_configKey, c_vmCommand, command);
        auto stop = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [] { StopWslService(); });

        const auto securityAfter = LatestRecord(L"Security");
        const auto after = LatestRecord();
        RestartWslService();
        {
            // The plugin probes the root PID namespace without occupying the watchdog's debug console.
            WslKeepAlive keepAlive;
        }
        StopWslService();
        stop.release();

        const auto filter = std::format(L"*[System[Provider[@Name='{}'] and EventRecordID > {}]]", c_source, securityAfter);
        auto security = QueryEvents(L"Security", filter.c_str());
        VERIFY_IS_FALSE(!!NextEvent(security.get()));

        const auto output = wsl::shared::string::ReadFile<char>(logFile.c_str());
        LogInfo("Audit plugin output: %hs", output.c_str());
        VERIFY_IS_TRUE(output.find("AUDIT_DONE") != std::string::npos);
        VERIFY_ARE_EQUAL(enabled, output.find("AUDIT_COLLECTING") != std::string::npos);

        const std::regex pattern("AUDIT_PID=([0-9]+)");
        std::vector<uint32_t> pids;
        for (auto match = std::sregex_iterator(output.begin(), output.end(), pattern); match != std::sregex_iterator(); ++match)
        {
            const auto pid = std::stoull((*match)[1].str());
            VERIFY_IS_TRUE(pid != 0 && pid <= UINT32_MAX);
            pids.push_back(static_cast<uint32_t>(pid));
        }
        VERIFY_ARE_EQUAL(probeCount, pids.size());

        for (const auto pid : pids)
        {
            const auto event = FindAuditEvent(after, pid);
            if (enabled && event)
            {
                VerifyRenderedEvent(*event, pid);
                return;
            }
            VERIFY_IS_FALSE(!enabled && event.has_value());
        }
        VERIFY_IS_FALSE(enabled, L"No matching WSL process execution event was written to the WSL audit channel");
    }
} // namespace

class SecurityAuditTests
{
    WSL_TEST_CLASS(SecurityAuditTests)

    TEST_CLASS_SETUP(TestClassSetup)
    {
        return LxsstuInitialize(FALSE);
    }

    TEST_CLASS_CLEANUP(TestClassCleanup)
    {
        LxsstuUninitialize(FALSE);
        return true;
    }

    WSL2_TEST_METHOD(ProcessExecutionIsAudited)
    {
        VerifyAuditPolicy(true, true);
    }

    WSL2_TEST_METHOD(ProcessCreationPolicyDisabled)
    {
        VerifyAuditPolicy(false, true);
    }

    WSL2_TEST_METHOD(ApplicationGeneratedPolicyDisabled)
    {
        VerifyAuditPolicy(true, false);
    }
};
} // namespace SecurityAuditTests
