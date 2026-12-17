// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "PluginTests.h"
#include "SecurityAudit.h"
#include "securityaudit/NetworkAuditFormatter.h"
#include "securityaudit/ProcessCreationAuditFormatter.h"
#include "securityaudit/ProcessExecutionAuditFormatter.h"
#include "securityaudit/SystemAuditFormatter.h"
#include "WslSecurity.h"
#include "registry.hpp"
#include "wslpolicies.h"
#include "wslsecurityaudit.h"
#pragma push_macro("_NTDEF_")
#define _NTDEF_
#include <ntsecapi.h>
#pragma pop_macro("_NTDEF_")
#include <regex>
#include <nlohmann/json.hpp>

namespace SecurityAuditTests {
namespace {
    constexpr wchar_t c_source[] = L"Microsoft-Windows-WSL-SecurityAudit";
    using unique_event_log = wil::unique_any<HANDLE, decltype(&CloseEventLog), CloseEventLog>;
    using unique_audit_policy = wil::unique_any<PAUDIT_POLICY_INFORMATION, decltype(&AuditFree), AuditFree>;

    struct AuditEvent
    {
        DWORD id;
        std::vector<std::wstring> strings;
    };

    DWORD LatestSecurityRecord()
    {
        unique_event_log log{OpenEventLogW(nullptr, L"Security")};
        THROW_LAST_ERROR_IF(!log);
        DWORD oldest{};
        DWORD count{};
        THROW_IF_WIN32_BOOL_FALSE(GetOldestEventLogRecord(log.get(), &oldest));
        THROW_IF_WIN32_BOOL_FALSE(GetNumberOfEventLogRecords(log.get(), &count));
        return count == 0 ? 0 : oldest + count - 1;
    }

    std::optional<AuditEvent> FindAuditEvent(DWORD after, uint32_t pid)
    {
        unique_event_log log{OpenEventLogW(nullptr, L"Security")};
        THROW_LAST_ERROR_IF(!log);
        std::vector<BYTE> buffer(64 * 1024);
        for (;;)
        {
            DWORD bytes{};
            DWORD needed{};
            if (!ReadEventLogW(
                    log.get(), EVENTLOG_SEQUENTIAL_READ | EVENTLOG_BACKWARDS_READ, 0, buffer.data(), static_cast<DWORD>(buffer.size()), &bytes, &needed))
            {
                const auto error = GetLastError();
                if (error == ERROR_HANDLE_EOF)
                {
                    return {};
                }
                if (error == ERROR_INSUFFICIENT_BUFFER)
                {
                    buffer.resize(needed);
                    continue;
                }
                THROW_WIN32(error);
            }

            for (DWORD offset = 0; offset < bytes;)
            {
                const auto* record = reinterpret_cast<const EVENTLOGRECORD*>(buffer.data() + offset);
                THROW_HR_IF(E_UNEXPECTED, record->Length < sizeof(*record) || record->Length > bytes - offset);
                if (record->RecordNumber <= after)
                {
                    return {};
                }
                const auto* source = reinterpret_cast<const wchar_t*>(record + 1);
                if (wcscmp(source, c_source) == 0 && record->EventID == MSG_PROCESS_EXECUTED_DETAILS)
                {
                    VERIFY_ARE_EQUAL(static_cast<WORD>(EVENTLOG_AUDIT_SUCCESS), record->EventType);
                    AuditEvent event{record->EventID, {}};
                    const auto* text = reinterpret_cast<const wchar_t*>(reinterpret_cast<const BYTE*>(record) + record->StringOffset);
                    for (WORD index = 0; index < record->NumStrings; ++index)
                    {
                        event.strings.emplace_back(text);
                        text += wcslen(text) + 1;
                    }
                    if (!event.strings.empty() && event.strings.front() == std::to_wstring(pid))
                    {
                        return event;
                    }
                }
                offset += record->Length;
            }
        }
    }

    void VerifyRenderedEvent(const AuditEvent& event, uint32_t pid)
    {
        VERIFY_ARE_EQUAL(size_t{4}, event.strings.size());
        VERIFY_ARE_EQUAL(std::to_wstring(pid), event.strings[0]);
        VERIFY_ARE_EQUAL(wsl::shared::Localization::MessageSecurityAuditProcessExecution(), event.strings[1]);
        const auto details = nlohmann::json::parse(wsl::shared::string::WideToMultiByte(event.strings[2]));
        VERIFY_ARE_EQUAL(1, details.at("schemaVersion").get<int>());
        VERIFY_ARE_EQUAL(pid, details.at("pid").get<uint32_t>());

        const auto key = wsl::windows::common::registry::OpenKey(
            HKEY_LOCAL_MACHINE, std::format(L"SYSTEM\\CurrentControlSet\\Services\\EventLog\\Security\\{}", c_source).c_str(), KEY_READ);
        const auto messageFile = wsl::windows::common::registry::ReadString(key.get(), nullptr, L"EventMessageFile");
        wil::unique_hmodule module{LoadLibraryExW(messageFile.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE)};
        THROW_LAST_ERROR_IF(!module);
        DWORD_PTR arguments[] = {
            reinterpret_cast<DWORD_PTR>(event.strings[0].c_str()),
            reinterpret_cast<DWORD_PTR>(event.strings[1].c_str()),
            reinterpret_cast<DWORD_PTR>(event.strings[2].c_str()),
            reinterpret_cast<DWORD_PTR>(event.strings[3].c_str())};
        wil::unique_hlocal_string rendered;
        THROW_LAST_ERROR_IF(
            FormatMessageW(
                FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_ARGUMENT_ARRAY,
                module.get(),
                event.id,
                0,
                reinterpret_cast<PWSTR>(rendered.put()),
                0,
                reinterpret_cast<va_list*>(arguments)) == 0);
        VERIFY_ARE_EQUAL(event.strings[1] + L"\r\n\r\n" + event.strings[3] + L"\r\n", std::wstring(rendered.get()));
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

        GUID categories[] = {
            wsl::windows::common::securityaudit::c_processCreationAuditSubcategory,
            wsl::windows::common::securityaudit::c_applicationGeneratedAuditSubcategory,
            wsl::windows::common::securityaudit::c_filteringPlatformConnectionAuditSubcategory,
            wsl::windows::common::securityaudit::c_securitySystemExtensionAuditSubcategory,
            wsl::windows::common::securityaudit::c_authorizationPolicyChangeAuditSubcategory};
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

        RegistryKeyChange mountNamespacePolicy(
            HKEY_LOCAL_MACHINE,
            wsl::windows::policies::c_registryKey,
            wsl::windows::policies::c_auditMountNamespaceChanges,
            wsl::windows::policies::c_auditMountNamespaceNone);

        AUDIT_POLICY_INFORMATION policy[] = {original.get()[0], original.get()[1], original.get()[2], original.get()[3], original.get()[4]};
        policy[0].AuditingInformation = processCreation ? POLICY_AUDIT_EVENT_SUCCESS : POLICY_AUDIT_EVENT_NONE;
        policy[1].AuditingInformation = applicationGenerated ? POLICY_AUDIT_EVENT_SUCCESS : POLICY_AUDIT_EVENT_NONE;
        policy[2].AuditingInformation = POLICY_AUDIT_EVENT_NONE;
        policy[3].AuditingInformation = POLICY_AUDIT_EVENT_NONE;
        policy[4].AuditingInformation = POLICY_AUDIT_EVENT_NONE;
        THROW_LAST_ERROR_IF(!AuditSetSystemPolicy(policy, ARRAYSIZE(policy)));

        const bool enabled = processCreation && applicationGenerated;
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

        const auto after = LatestSecurityRecord();
        RestartWslService();
        {
            // The plugin probes the root PID namespace without occupying the watchdog's debug console.
            WslKeepAlive keepAlive;
        }
        StopWslService();
        stop.release();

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
        VERIFY_IS_FALSE(enabled, L"No matching WSL process execution event was written to the Security log");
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

    TEST_METHOD(FormatProcessCreationIncludesAttribution)
    {
        using namespace wsl::windows::common::securityaudit;

        LX_INIT_PROCESS_CREATED event{};
        event.Header.MessageType = event.Type;
        event.Header.MessageSize = sizeof(event);
        event.TimestampNs = 123456789;
        event.ParentPid = 100;
        event.ChildPid = 200;
        event.ChildTid = 201;
        event.PidNamespace = 4026532000;
        event.Uid = 1000;
        event.Gid = 1000;

        AuditAttribution attribution;
        attribution.HostDeviceId = "host-guid-1";
        attribution.WslDeviceId = "vm-guid-2";
        attribution.DistroId = GUID{0x11223344, 0x5566, 0x7788, {0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00}};
        attribution.DistroName = L"Ubuntu";
        attribution.ContainerId = "container-abc";

        const auto jsonText = FormatProcessCreation(gsl::as_writable_bytes(gsl::span{&event, 1}), &attribution);
        const auto json = nlohmann::json::parse(wsl::shared::string::WideToMultiByte(jsonText));
        VERIFY_ARE_EQUAL(std::string("host-guid-1"), json.at("hostDeviceId").get<std::string>());
        VERIFY_ARE_EQUAL(std::string("vm-guid-2"), json.at("wslDeviceId").get<std::string>());
        VERIFY_ARE_EQUAL(std::string("Ubuntu"), json.at("distro").get<std::string>());
        VERIFY_ARE_EQUAL(std::string("container-abc"), json.at("containerId").get<std::string>());
        VERIFY_IS_TRUE(json.contains("distroId"));

        const auto display = FormatProcessCreationDisplay(jsonText);
        VERIFY_IS_TRUE(display.find(L"host-guid-1") != std::wstring::npos);
        VERIFY_IS_TRUE(display.find(L"vm-guid-2") != std::wstring::npos);
        VERIFY_IS_TRUE(display.find(L"Ubuntu") != std::wstring::npos);
        VERIFY_IS_TRUE(display.find(L"container-abc") != std::wstring::npos);
    }

    TEST_METHOD(FormatNetworkBindIncludesLocalPortAndAttribution)
    {
        using namespace wsl::windows::common::securityaudit;

        LX_INIT_NETWORK_AUDIT event{};
        event.Header.MessageType = event.Type;
        event.Header.MessageSize = sizeof(event);
        event.Operation = LX_NETWORK_AUDIT_OPERATION::Bind;
        event.Fields = LxNetworkAuditResult;
        event.TimestampNs = 987654321;
        event.Result = 0;
        event.Pid = 321;
        event.Uid = 1000;
        event.Euid = 1000;
        event.PidNamespace = 4026532001;
        event.Local.Family = 4;
        event.Local.Port = 8080;
        event.Local.Address[0] = 127;
        event.Local.Address[3] = 1;

        AuditAttribution attribution;
        attribution.HostDeviceId = "host-guid-net";
        attribution.WslDeviceId = "vm-guid-net";
        attribution.DistroName = L"Debian";

        const auto jsonText = FormatNetworkAudit(gsl::as_writable_bytes(gsl::span{&event, 1}), &attribution);
        const auto json = nlohmann::json::parse(wsl::shared::string::WideToMultiByte(jsonText));
        VERIFY_ARE_EQUAL(std::string("bind"), json.at("syscall").get<std::string>());
        VERIFY_ARE_EQUAL(std::string("127.0.0.1"), json.at("localIp").get<std::string>());
        VERIFY_ARE_EQUAL(uint32_t{8080}, json.at("localPort").get<uint32_t>());
        VERIFY_ARE_EQUAL(std::string("987654321"), json.at("timestampNs").get<std::string>());
        VERIFY_ARE_EQUAL(std::string("host-guid-net"), json.at("hostDeviceId").get<std::string>());
        VERIFY_ARE_EQUAL(std::string("Debian"), json.at("distro").get<std::string>());

        const auto display = FormatNetworkAuditDisplay(event.Operation, jsonText);
        VERIFY_IS_TRUE(display.find(L"127.0.0.1") != std::wstring::npos);
        VERIFY_IS_TRUE(display.find(L"8080") != std::wstring::npos);
        VERIFY_IS_TRUE(display.find(L"987654321") != std::wstring::npos);
        VERIFY_IS_TRUE(display.find(L"Debian") != std::wstring::npos);
    }

    TEST_METHOD(FormatSystemAuditIncludesContextAndNamespaceChange)
    {
        using namespace wsl::windows::common::securityaudit;

        LX_INIT_SYSTEM_AUDIT event{};
        event.Header.MessageType = event.Type;
        event.Header.MessageSize = sizeof(event);
        event.Operation = LX_SYSTEM_AUDIT_OPERATION::Unshare;
        event.Fields = LxSystemAuditResult | LxSystemAuditComm | LxSystemAuditNamespace;
        event.TimestampNs = 555666777;
        event.Result = -1;
        event.Pid = 444;
        event.Tid = 445;
        event.Uid = 1000;
        event.Euid = 1000;
        event.Gid = 1000;
        event.Egid = 1000;
        event.PidNamespace = 4026532002;
        event.MountNamespace = 4026532003;
        event.NetworkNamespace = 4026532004;
        event.NewUid = UINT32_MAX;
        event.NewGid = UINT32_MAX;
        event.NamespaceTypes = LxSystemAuditNamespaceMount | LxSystemAuditNamespaceNet;
        event.OriginMountNamespace = 4026531840;
        event.NewMountNamespace = 4026532999;
        event.NewNetNamespace = 4026533000;
        strcpy_s(event.Comm, "unshare");

        AuditAttribution attribution;
        attribution.HostDeviceId = "host-guid-sys";
        attribution.WslDeviceId = "vm-guid-sys";
        attribution.DistroName = L"Ubuntu";

        const auto jsonText = FormatSystemAudit(gsl::as_writable_bytes(gsl::span{&event, 1}), &attribution);
        const auto json = nlohmann::json::parse(wsl::shared::string::WideToMultiByte(jsonText));
        VERIFY_ARE_EQUAL(std::string("unshare"), json.at("syscall").get<std::string>());
        VERIFY_ARE_EQUAL(uint32_t{444}, json.at("pid").get<uint32_t>());
        VERIFY_ARE_EQUAL(uint32_t{445}, json.at("tid").get<uint32_t>());
        VERIFY_ARE_EQUAL(std::string("unshare"), json.at("executable").get<std::string>());
        VERIFY_ARE_EQUAL(int64_t{-1}, json.at("result").get<int64_t>());
        VERIFY_ARE_EQUAL(int64_t{1}, json.at("error").get<int64_t>());
        VERIFY_ARE_EQUAL(uint32_t{4026531840}, json.at("namespaceChange").at("originMount").get<uint32_t>());
        VERIFY_ARE_EQUAL(uint32_t{4026532999}, json.at("namespaceChange").at("mount").get<uint32_t>());
        VERIFY_ARE_EQUAL(uint32_t{4026533000}, json.at("namespaceChange").at("net").get<uint32_t>());

        const auto display = FormatSystemAuditDisplay(event.Operation, jsonText);
        VERIFY_IS_TRUE(display.find(L"4026532999") != std::wstring::npos);
        VERIFY_IS_TRUE(display.find(L"4026531840") != std::wstring::npos);
        VERIFY_IS_TRUE(display.find(L"Ubuntu") != std::wstring::npos);
    }

    TEST_METHOD(CategoryPolicyOutcomeFiltering)
    {
        using namespace wsl::windows::common::securityaudit;

        LX_INIT_NETWORK_AUDIT netSuccess{};
        netSuccess.Fields = LxNetworkAuditResult;
        netSuccess.Result = 0;

        LX_INIT_NETWORK_AUDIT netFailure{};
        netFailure.Fields = LxNetworkAuditResult;
        netFailure.Result = -13;

        LX_INIT_NETWORK_AUDIT netUnknown{};

        VERIFY_IS_TRUE(ShouldReportNetworkAudit(LxSecurityAuditNetworkSuccess, netSuccess));
        VERIFY_IS_FALSE(ShouldReportNetworkAudit(LxSecurityAuditNetworkSuccess, netFailure));
        VERIFY_IS_FALSE(ShouldReportNetworkAudit(LxSecurityAuditNetworkSuccess, netUnknown));

        VERIFY_IS_FALSE(ShouldReportNetworkAudit(LxSecurityAuditNetworkFailure, netSuccess));
        VERIFY_IS_TRUE(ShouldReportNetworkAudit(LxSecurityAuditNetworkFailure, netFailure));
        VERIFY_IS_FALSE(ShouldReportNetworkAudit(LxSecurityAuditNetworkFailure, netUnknown));

        const uint32_t netBoth = LxSecurityAuditNetworkSuccess | LxSecurityAuditNetworkFailure;
        VERIFY_IS_TRUE(ShouldReportNetworkAudit(netBoth, netSuccess));
        VERIFY_IS_TRUE(ShouldReportNetworkAudit(netBoth, netFailure));
        VERIFY_IS_TRUE(ShouldReportNetworkAudit(netBoth, netUnknown));

        LX_INIT_SYSTEM_AUDIT nsFailure{};
        nsFailure.Operation = LX_SYSTEM_AUDIT_OPERATION::SetNamespace;
        nsFailure.Fields = LxSystemAuditResult;
        nsFailure.Result = -1;
        VERIFY_IS_FALSE(ShouldReportSystemAudit(LxSecurityAuditNamespaceSuccess, nsFailure));
        VERIFY_IS_TRUE(ShouldReportSystemAudit(LxSecurityAuditNamespaceFailure, nsFailure));

        LX_INIT_SYSTEM_AUDIT modSuccess{};
        modSuccess.Operation = LX_SYSTEM_AUDIT_OPERATION::FinitModule;
        modSuccess.Fields = LxSystemAuditResult;
        modSuccess.Result = 0;
        VERIFY_IS_TRUE(ShouldReportSystemAudit(LxSecurityAuditKernelModuleSuccess, modSuccess));
        VERIFY_IS_FALSE(ShouldReportSystemAudit(LxSecurityAuditPrivilegeSuccess, modSuccess));
    }

    TEST_METHOD(AuditMountNamespacePolicyValues)
    {
        using namespace wsl::windows::policies;

        // Default (not configured) must fail closed / disabled.
        {
            const auto key = OpenPoliciesKey();
            if (!key || !GetPolicyValue(key.get(), c_auditMountNamespaceChanges).has_value())
            {
                VERIFY_ARE_EQUAL(c_auditMountNamespaceNone, GetAuditMountNamespaceChangesPolicy(key.get()));
            }
        }

        for (const DWORD value :
             {c_auditMountNamespaceNone, c_auditMountNamespaceSuccess, c_auditMountNamespaceFailure, c_auditMountNamespaceSuccessAndFailure})
        {
            RegistryKeyChange policy(HKEY_LOCAL_MACHINE, c_registryKey, c_auditMountNamespaceChanges, value);
            const auto key = OpenPoliciesKey();
            VERIFY_ARE_EQUAL(value, GetAuditMountNamespaceChangesPolicy(key.get()));
        }

        // Invalid out-of-range value must fall back to disabled.
        {
            RegistryKeyChange invalid(HKEY_LOCAL_MACHINE, c_registryKey, c_auditMountNamespaceChanges, DWORD{99});
            const auto key = OpenPoliciesKey();
            VERIFY_ARE_EQUAL(c_auditMountNamespaceNone, GetAuditMountNamespaceChangesPolicy(key.get()));
        }
    }
};
} // namespace SecurityAuditTests
