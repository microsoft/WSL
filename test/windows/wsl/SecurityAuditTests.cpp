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
#include "WSLCContainerLauncher.h"
#include "WSLCProcessLauncher.h"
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

    std::optional<AuditEvent> FindAuditEvent(DWORD after, const std::function<bool(const AuditEvent&)>& matches)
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
                if (wcscmp(source, c_source) == 0)
                {
                    VERIFY_ARE_EQUAL(static_cast<WORD>(EVENTLOG_AUDIT_SUCCESS), record->EventType);
                    AuditEvent event{record->EventID, {}};
                    const auto* text = reinterpret_cast<const wchar_t*>(reinterpret_cast<const BYTE*>(record) + record->StringOffset);
                    for (WORD index = 0; index < record->NumStrings; ++index)
                    {
                        event.strings.emplace_back(text);
                        text += wcslen(text) + 1;
                    }
                    if (matches(event))
                    {
                        return event;
                    }
                }
                offset += record->Length;
            }
        }
    }

    std::optional<AuditEvent> FindAuditEvent(DWORD after, uint32_t pid)
    {
        return FindAuditEvent(after, [pid](const AuditEvent& event) {
            return event.id == MSG_PROCESS_EXECUTED_DETAILS && !event.strings.empty() && event.strings.front() == std::to_wstring(pid);
        });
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

    template <typename Callback>
    void WithAuditPolicy(bool processCreation, bool applicationGenerated, bool networkAndPrivilege, Callback&& callback)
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
        policy[2].AuditingInformation = networkAndPrivilege ? POLICY_AUDIT_EVENT_SUCCESS : POLICY_AUDIT_EVENT_NONE;
        policy[3].AuditingInformation = POLICY_AUDIT_EVENT_NONE;
        policy[4].AuditingInformation = networkAndPrivilege ? POLICY_AUDIT_EVENT_SUCCESS : POLICY_AUDIT_EVENT_NONE;
        THROW_LAST_ERROR_IF(!AuditSetSystemPolicy(policy, ARRAYSIZE(policy)));

        callback();
    }

    void VerifyAuditPolicy(bool processCreation, bool applicationGenerated)
    {
        WithAuditPolicy(processCreation, applicationGenerated, false, [&] {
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
            const auto logFile = std::filesystem::temp_directory_path() /
                                 std::format(L"wsl-audit-{}.log", wsl::shared::string::GuidToString<wchar_t>(id));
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
        });
    }

    void VerifyWslcAuditPolicy(bool processCreation, bool applicationGenerated, std::optional<bool> expectedEnabled = {})
    {
        const bool enabled = expectedEnabled.value_or(processCreation && applicationGenerated);
        WithAuditPolicy(processCreation, applicationGenerated, processCreation && applicationGenerated, [&] {
            using namespace wsl::windows::common;
            WSADATA data{};
            VERIFY_ARE_EQUAL(0, WSAStartup(MAKEWORD(2, 2), &data));
            auto cleanupSockets = wil::scope_exit([] { WSACleanup(); });
            GUID id{};
            VERIFY_SUCCEEDED(CoCreateGuid(&id));
            const auto name = std::format(L"wslc-audit-{}", wsl::shared::string::GuidToString<wchar_t>(id));
            const auto storage = std::filesystem::temp_directory_path() / name;
            VERIFY_IS_TRUE(std::filesystem::create_directory(storage));
            auto cleanupStorage = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] { std::filesystem::remove_all(storage); });

            wil::com_ptr<IWSLCSessionManager> manager;
            VERIFY_SUCCEEDED(CoCreateInstance(__uuidof(WSLCSessionManager), nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&manager)));
            security::ConfigureForCOMImpersonation(manager.get());
            WSLCSessionSettings settings{};
            settings.DisplayName = name.c_str();
            settings.CpuCount = 2;
            settings.MemoryMb = 2048;
            settings.BootTimeoutMs = 30000;
            settings.NetworkingMode = WSLCNetworkingModeNone;
            settings.StoragePath = storage.c_str();
            settings.MaximumStorageSizeMb = 1024 * 10;
            wil::com_ptr<IWSLCSession> session;
            VERIFY_SUCCEEDED(manager->CreateSession(&settings, WSLCSessionFlagsNone, nullptr, &session));
            security::ConfigureForCOMImpersonation(session.get());
            auto terminate = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] { VERIFY_SUCCEEDED(session->Terminate()); });

            const auto after = LatestSecurityRecord();
            std::optional<AuditEvent> ready;
            const auto deadline = std::chrono::steady_clock::now() + (enabled ? 60s : 3s);
            do
            {
                WSLCProcessLauncher launcher("/bin/true", {"/bin/true"});
                auto process = launcher.Launch(*session);
                int pid{};
                VERIFY_SUCCEEDED(process.Get().GetPid(&pid));
                VERIFY_IS_GREATER_THAN(pid, 0);
                VERIFY_ARE_EQUAL(0, process.Wait(30000));
                std::this_thread::sleep_for(250ms);
                ready = FindAuditEvent(after, static_cast<uint32_t>(pid));
                if (ready)
                {
                    break;
                }
            } while (std::chrono::steady_clock::now() < deadline);
            VERIFY_ARE_EQUAL(enabled, ready.has_value());

            const auto collector =
                WSLCProcessLauncher("/bin/sh", {"/bin/sh", "-c", "pgrep -f '^wsl-audit-collector ' >/dev/null"}).Launch(*session).Wait(30000);
            VERIFY_ARE_EQUAL(enabled ? 0 : 1, collector);
            if (!enabled)
            {
                return;
            }

            VERIFY_ARE_EQUAL(size_t{5}, ready->strings.size());
            LoadTestImage(*session, "python:3.12-alpine");
            WSLCContainerLauncher launcher("python:3.12-alpine", "", {"/bin/sleep", "120"}, {}, "none");
            auto container = launcher.Launch(*session);
            WSLCContainerId containerIdBuffer{};
            VERIFY_SUCCEEDED(container.Get().GetId(containerIdBuffer));
            const std::string containerId(containerIdBuffer);
            VERIFY_ARE_EQUAL(size_t{WSLC_CONTAINER_ID_LENGTH}, containerId.size());
            const auto gid = 10000 + (id.Data1 % 50000);
            const std::string script =
                "import os,socket,sys\n"
                "sys.stdin.readline()\n"
                "child=os.fork()\n"
                "if child == 0: os._exit(0)\n"
                "os.waitpid(child,0)\n"
                "os.setgid(" +
                std::to_string(gid) +
                ")\n"
                "server=socket.socket(socket.AF_INET,socket.SOCK_STREAM,socket.IPPROTO_TCP)\n"
                "server.bind(('127.0.0.1',0))\n"
                "server.listen(1)\n"
                "client=socket.socket(socket.AF_INET,socket.SOCK_STREAM,socket.IPPROTO_TCP)\n"
                "client.connect(server.getsockname())\n"
                "accepted,peer=server.accept()\n"
                "print('audit-complete',flush=True)\n";
            const auto containerAfter = LatestSecurityRecord();
            auto process = WSLCProcessLauncher("", {"python", "-c", script}, {}, WSLCProcessFlagsStdin).Launch(container.Get());
            int pid{};
            VERIFY_SUCCEEDED(process.Get().GetPid(&pid));
            VERIFY_IS_GREATER_THAN(pid, 1);
            std::vector<std::unique_ptr<io::OverlappedIOHandle>> input;
            input.emplace_back(std::make_unique<io::WriteHandle>(process.GetStdHandle(WSLCFDStdin), std::vector<char>{'\n'}));
            const auto result = process.WaitAndCaptureOutput(30000, std::move(input));
            VERIFY_ARE_EQUAL(0, result.Code);
            VERIFY_IS_TRUE(result.Output.at(1).find("audit-complete") != std::string::npos);

            for (DWORD eventId :
                 {MSG_PROCESS_EXECUTED_DETAILS, MSG_PROCESS_CREATED, MSG_NETWORK_SOCKET, MSG_NETWORK_BIND, MSG_NETWORK_CONNECT, MSG_NETWORK_ACCEPT, MSG_PRIVILEGE_TRANSITION})
            {
                std::optional<AuditEvent> event;
                const auto eventDeadline = std::chrono::steady_clock::now() + 15s;
                do
                {
                    event = FindAuditEvent(containerAfter, [eventId, pid, gid, &containerId](const AuditEvent& candidate) {
                        if (candidate.id != eventId || candidate.strings.size() != 5)
                        {
                            return false;
                        }
                        const auto fields = nlohmann::json::parse(wsl::shared::string::WideToMultiByte(candidate.strings[2]));
                        if (!fields.contains("wslDeviceId") || fields.value("containerId", "") != containerId)
                        {
                            return false;
                        }
                        if (eventId == MSG_PRIVILEGE_TRANSITION)
                        {
                            return fields.value("syscall", "") == "setgid" && fields.value("newGid", 0u) == gid;
                        }
                        return fields.at(eventId == MSG_PROCESS_CREATED ? "parentPid" : "pid").get<int>() == pid;
                    });
                    if (event)
                    {
                        break;
                    }
                    std::this_thread::sleep_for(100ms);
                } while (std::chrono::steady_clock::now() < eventDeadline);
                LogInfo("WSLC audit event %lu for VM pid %d: %d", eventId, pid, event.has_value());
                VERIFY_IS_TRUE(event.has_value());
            }
        });
    }

    void VerifyWslAuditSetting(bool enabled)
    {
        WslConfigChange config(enabled ? L"[general]\nsecurityAudit=true\n" : L"[general]\nsecurityAudit=false\n");
        WithAuditPolicy(true, true, false, [&] {
            GUID id{};
            VERIFY_SUCCEEDED(CoCreateGuid(&id));
            const auto executable = std::format(
                L"/tmp/wsl-audit-{}", wsl::shared::string::GuidToString<wchar_t>(id, wsl::shared::string::GuidToStringFlags::None));
            const auto expected = wsl::shared::string::WideToMultiByte(executable);
            LxsstuLaunchWslAndCaptureOutput(std::format(L"--exec /bin/sh -c \"cp /bin/true '{}'\"", executable));
            auto cleanup = wil::scope_exit_log(
                WI_DIAGNOSTICS_INFO, [&] { LxsstuLaunchWslAndCaptureOutput(std::format(L"--exec /bin/rm -f {}", executable)); });
            const auto after = LatestSecurityRecord();
            std::optional<AuditEvent> event;
            const auto deadline = std::chrono::steady_clock::now() + (enabled ? 60s : 3s);
            do
            {
                LxsstuLaunchWslAndCaptureOutput(std::format(L"--exec {}", executable));
                std::this_thread::sleep_for(250ms);
                event = FindAuditEvent(after, [&](const AuditEvent& candidate) {
                    if (candidate.id != MSG_PROCESS_EXECUTED_DETAILS || candidate.strings.size() != 4)
                    {
                        return false;
                    }
                    const auto fields = nlohmann::json::parse(wsl::shared::string::WideToMultiByte(candidate.strings[2]));
                    return fields.contains("executablePath") && fields.at("executablePath") == expected;
                });
                if (event)
                {
                    break;
                }
            } while (std::chrono::steady_clock::now() < deadline);
            VERIFY_ARE_EQUAL(enabled, event.has_value());
        });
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

    WSLC_TEST_METHOD(WslcContainerOperationsAreAudited)
    {
        VerifyWslcAuditPolicy(true, true);
    }

    WSLC_TEST_METHOD(WslcProcessCreationPolicyDisabled)
    {
        VerifyWslcAuditPolicy(false, true);
    }

    WSLC_TEST_METHOD(WslcApplicationGeneratedPolicyDisabled)
    {
        VerifyWslcAuditPolicy(true, false);
    }

    WSLC_TEST_METHOD(WslcSecurityAuditSettingDisabled)
    {
        WslConfigChange config(L"[general]\nsecurityAudit=false\n");
        VerifyWslcAuditPolicy(true, true, false);
    }

    WSLC_TEST_METHOD(WslcSecurityAuditPolicyOverridesDisabledSetting)
    {
        const auto policies = wsl::windows::common::registry::OpenKey(HKEY_LOCAL_MACHINE, ROOT_POLICIES_KEY, KEY_CREATE_SUB_KEY, 0);
        VERIFY_IS_TRUE(!!policies);
        const auto wslPolicies = wsl::windows::common::registry::CreateKey(policies.get(), L"WSL");
        VERIFY_IS_TRUE(!!wslPolicies);
        RegistryKeyChange policy(
            HKEY_LOCAL_MACHINE, wsl::windows::policies::c_registryKey, wsl::windows::policies::c_allowSecurityAuditUserSetting, DWORD{0});
        WslConfigChange config(L"[general]\nsecurityAudit=false\n");
        VerifyWslcAuditPolicy(true, true, true);
    }

    WSL2_TEST_METHOD(SecurityAuditSettingControlsWsl)
    {
        VerifyWslAuditSetting(false);
        VerifyWslAuditSetting(true);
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

        const auto formatted = FormatProcessCreation(gsl::as_writable_bytes(gsl::span{&event, 1}), &attribution);
        const auto json = nlohmann::json::parse(wsl::shared::string::WideToMultiByte(formatted.Details));
        VERIFY_ARE_EQUAL(std::string("host-guid-1"), json.at("hostDeviceId").get<std::string>());
        VERIFY_ARE_EQUAL(std::string("vm-guid-2"), json.at("wslDeviceId").get<std::string>());
        VERIFY_ARE_EQUAL(std::string("Ubuntu"), json.at("distro").get<std::string>());
        VERIFY_ARE_EQUAL(std::string("container-abc"), json.at("containerId").get<std::string>());
        VERIFY_IS_TRUE(json.contains("distroId"));

        VERIFY_IS_TRUE(formatted.Display.find(L"host-guid-1") != std::wstring::npos);
        VERIFY_IS_TRUE(formatted.Display.find(L"vm-guid-2") != std::wstring::npos);
        VERIFY_IS_TRUE(formatted.Display.find(L"Ubuntu") != std::wstring::npos);
        VERIFY_IS_TRUE(formatted.Display.find(L"container-abc") != std::wstring::npos);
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

        const auto formatted = FormatNetworkAudit(gsl::as_writable_bytes(gsl::span{&event, 1}), &attribution);
        const auto json = nlohmann::json::parse(wsl::shared::string::WideToMultiByte(formatted.Details));
        VERIFY_ARE_EQUAL(std::string("bind"), json.at("syscall").get<std::string>());
        VERIFY_ARE_EQUAL(std::string("127.0.0.1"), json.at("localIp").get<std::string>());
        VERIFY_ARE_EQUAL(uint32_t{8080}, json.at("localPort").get<uint32_t>());
        VERIFY_ARE_EQUAL(std::string("987654321"), json.at("timestampNs").get<std::string>());
        VERIFY_ARE_EQUAL(std::string("host-guid-net"), json.at("hostDeviceId").get<std::string>());
        VERIFY_ARE_EQUAL(std::string("Debian"), json.at("distro").get<std::string>());

        VERIFY_IS_TRUE(formatted.Display.find(L"127.0.0.1") != std::wstring::npos);
        VERIFY_IS_TRUE(formatted.Display.find(L"8080") != std::wstring::npos);
        VERIFY_IS_TRUE(formatted.Display.find(L"987654321") != std::wstring::npos);
        VERIFY_IS_TRUE(formatted.Display.find(L"Debian") != std::wstring::npos);
    }

    TEST_METHOD(FormatSystemAuditIncludesContextAndNamespaceChange)
    {
        using namespace wsl::windows::common::securityaudit;

        LX_INIT_SYSTEM_AUDIT event{};
        event.Header.MessageType = event.Type;
        event.Header.MessageSize = sizeof(event);
        event.Operation = LX_SYSTEM_AUDIT_OPERATION::Unshare;
        event.Fields = LxSystemAuditResult | LxSystemAuditNamespace;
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

        AuditAttribution attribution;
        attribution.HostDeviceId = "host-guid-sys";
        attribution.WslDeviceId = "vm-guid-sys";
        attribution.DistroName = L"Ubuntu";

        const auto formatted = FormatSystemAudit(gsl::as_writable_bytes(gsl::span{&event, 1}), &attribution);
        const auto json = nlohmann::json::parse(wsl::shared::string::WideToMultiByte(formatted.Details));
        VERIFY_ARE_EQUAL(std::string("unshare"), json.at("syscall").get<std::string>());
        VERIFY_ARE_EQUAL(uint32_t{444}, json.at("pid").get<uint32_t>());
        VERIFY_ARE_EQUAL(uint32_t{445}, json.at("tid").get<uint32_t>());
        VERIFY_ARE_EQUAL(int64_t{-1}, json.at("result").get<int64_t>());
        VERIFY_ARE_EQUAL(int64_t{1}, json.at("error").get<int64_t>());
        VERIFY_ARE_EQUAL(uint32_t{4026531840}, json.at("namespaceChange").at("originMount").get<uint32_t>());
        VERIFY_ARE_EQUAL(uint32_t{4026532999}, json.at("namespaceChange").at("mount").get<uint32_t>());
        VERIFY_ARE_EQUAL(uint32_t{4026533000}, json.at("namespaceChange").at("net").get<uint32_t>());

        VERIFY_IS_TRUE(formatted.Display.find(L"4026532999") != std::wstring::npos);
        VERIFY_IS_TRUE(formatted.Display.find(L"4026531840") != std::wstring::npos);
        VERIFY_IS_TRUE(formatted.Display.find(L"Ubuntu") != std::wstring::npos);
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

    TEST_METHOD(QueuedEventWriterPreservesOrderAndAttribution)
    {
        using namespace wsl::windows::common::securityaudit;

        std::mutex mutex;
        std::vector<uint32_t> seenOrder;
        std::vector<std::wstring> seenDistros;
        {
            QueuedEventWriter writer{[&](gsl::span<gsl::byte> bytes, const AuditAttribution& attribution) {
                VERIFY_ARE_EQUAL(sizeof(uint32_t), bytes.size());
                uint32_t value{};
                memcpy(&value, bytes.data(), sizeof(value));
                std::lock_guard lock{mutex};
                seenOrder.push_back(value);
                seenDistros.push_back(attribution.DistroName.value_or(L""));
            }};

            for (uint32_t i = 0; i < 64; ++i)
            {
                AuditAttribution attribution;
                attribution.DistroName = L"Distro-" + std::to_wstring(i);
                VERIFY_IS_TRUE(writer.Enqueue(gsl::as_bytes(gsl::make_span(&i, 1)), std::move(attribution)));
            }
            writer.Stop();
            VERIFY_ARE_EQUAL(uint64_t{0}, writer.DroppedCount());
            VERIFY_ARE_EQUAL(size_t{0}, writer.QueuedBytes());
        }

        VERIFY_ARE_EQUAL(size_t{64}, seenOrder.size());
        for (uint32_t i = 0; i < 64; ++i)
        {
            VERIFY_ARE_EQUAL(i, seenOrder[i]);
            VERIFY_ARE_EQUAL(L"Distro-" + std::to_wstring(i), seenDistros[i]);
        }
    }

    TEST_METHOD(QueuedEventWriterDropsWhenBoundedCapacityExceeded)
    {
        using namespace wsl::windows::common::securityaudit;

        wil::unique_event firstEntered{wil::EventOptions::ManualReset};
        wil::unique_event releaseWriter{wil::EventOptions::ManualReset};
        std::atomic<uint32_t> reportedCount{0};

        // Hold only a handful of 64-byte events in the queue while the worker is blocked on the first event.
        QueuedEventWriter writer{
            [&](gsl::span<gsl::byte>, const AuditAttribution&) {
                if (reportedCount.fetch_add(1) == 0)
                {
                    firstEntered.SetEvent();
                    releaseWriter.wait(5000);
                }
            },
            /*maxBytes=*/512,
            std::chrono::milliseconds{2000}};

        std::array<gsl::byte, 64> payload{};
        VERIFY_IS_TRUE(writer.Enqueue(payload, AuditAttribution{}));
        VERIFY_IS_TRUE(firstEntered.wait(5000));

        uint32_t enqueuedWhileBlocked = 0;
        uint32_t droppedWhileBlocked = 0;
        for (int i = 0; i < 32; ++i)
        {
            if (writer.Enqueue(payload, AuditAttribution{}))
            {
                ++enqueuedWhileBlocked;
            }
            else
            {
                ++droppedWhileBlocked;
            }
        }

        VERIFY_IS_GREATER_THAN(enqueuedWhileBlocked, uint32_t{0});
        VERIFY_IS_GREATER_THAN(droppedWhileBlocked, uint32_t{0});
        VERIFY_ARE_EQUAL(static_cast<uint64_t>(droppedWhileBlocked), writer.DroppedCount());

        releaseWriter.SetEvent();
        writer.Stop();
        VERIFY_ARE_EQUAL(1 + enqueuedWhileBlocked, reportedCount.load());
        VERIFY_ARE_EQUAL(size_t{0}, writer.QueuedBytes());
    }

    TEST_METHOD(QueuedEventWriterRespectsDrainTimeoutOnStop)
    {
        using namespace wsl::windows::common::securityaudit;

        wil::unique_event firstEntered{wil::EventOptions::ManualReset};
        std::atomic<uint32_t> reportedCount{0};

        QueuedEventWriter writer{
            [&](gsl::span<gsl::byte>, const AuditAttribution&) {
                if (reportedCount.fetch_add(1) == 0)
                {
                    firstEntered.SetEvent();
                }
                Sleep(150);
            },
            /*maxBytes=*/64 * 1024,
            std::chrono::milliseconds{50}};

        std::array<gsl::byte, 32> payload{};
        for (int i = 0; i < 20; ++i)
        {
            VERIFY_IS_TRUE(writer.Enqueue(payload, AuditAttribution{}));
        }
        VERIFY_IS_TRUE(firstEntered.wait(5000));

        const auto start = std::chrono::steady_clock::now();
        writer.Stop();
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();

        VERIFY_IS_LESS_THAN(elapsedMs, 1500LL);
        VERIFY_IS_GREATER_THAN(writer.DroppedCount(), uint64_t{0});
        VERIFY_IS_LESS_THAN(reportedCount.load(), uint32_t{20});
        VERIFY_ARE_EQUAL(size_t{0}, writer.QueuedBytes());
    }

    TEST_METHOD(QueuedEventWriterStopsAndInvokesErrorCallbackOnFatalError)
    {
        using namespace wsl::windows::common::securityaudit;

        wil::unique_event errorReported{wil::EventOptions::ManualReset};
        std::atomic<uint32_t> reportCalls{0};
        std::atomic<uint32_t> errorCalls{0};
        std::atomic<HRESULT> capturedError{S_OK};

        QueuedEventWriter writer{
            [&](gsl::span<gsl::byte>, const AuditAttribution&) {
                reportCalls.fetch_add(1);
                THROW_HR(E_ACCESSDENIED);
            },
            QueuedEventWriter::c_defaultMaxBytes,
            QueuedEventWriter::c_defaultDrainTimeout,
            [&](HRESULT hr) {
                capturedError.store(hr);
                errorCalls.fetch_add(1);
                errorReported.SetEvent();
            }};

        std::array<gsl::byte, 32> payload{};
        VERIFY_IS_TRUE(writer.Enqueue(payload, AuditAttribution{}));
        VERIFY_IS_TRUE(errorReported.wait(5000));

        writer.Stop();
        VERIFY_ARE_EQUAL(uint32_t{1}, reportCalls.load());
        VERIFY_ARE_EQUAL(uint32_t{1}, errorCalls.load());
        VERIFY_ARE_EQUAL(E_ACCESSDENIED, capturedError.load());
        VERIFY_ARE_EQUAL(E_ACCESSDENIED, writer.FatalError());
        VERIFY_ARE_EQUAL(size_t{0}, writer.QueuedBytes());
        VERIFY_IS_FALSE(writer.Enqueue(payload, AuditAttribution{}));
    }
};
} // namespace SecurityAuditTests
