// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include <future>
#include "Common.h"
#include "InstallGuard.h"
#include "WSLCProcessLauncher.h"
#include "WslInstall.h"
#include "wslc.h"
#include "wslpolicies.h"

using wsl::windows::common::WSLCProcessLauncher;

extern std::wstring g_testDistroPath;

class ServiceBusyEventSecurityTests
{
    WSL_TEST_CLASS(ServiceBusyEventSecurityTests)

    void ValidateServiceBusyEventDescriptors(std::initializer_list<LPCWSTR> descriptors, bool expected)
    {
        auto [serviceSid, serviceSidBuffer] = wsl::windows::common::security::CreateSid(SECURITY_NT_AUTHORITY, SECURITY_LOCAL_SYSTEM_RID);
        for (const auto* sddl : descriptors)
        {
            wil::unique_hlocal_security_descriptor descriptor;
            VERIFY_WIN32_BOOL_SUCCEEDED(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &descriptor, nullptr));
            VERIFY_ARE_EQUAL(expected, wsl::windows::common::install::IsServiceBusyEventDescriptorTrusted(descriptor.get(), serviceSid), sddl);
        }
    }

    TEST_METHOD(BusyEventAllowsAdditionalReaders)
    {
        ValidateServiceBusyEventDescriptors(
            {L"O:SYD:P(A;;0x120002;;;SY)(A;;0x120000;;;BA)",
             L"O:SYD:P(A;;GA;;;OW)(A;;0x120000;;;WD)",
             L"O:SYD:P(D;;0x2;;;BU)(A;;GA;;;OW)(A;;GR;;;WD)"},
            true);
    }

    TEST_METHOD(BusyEventRejectsAdditionalWriters)
    {
        ValidateServiceBusyEventDescriptors(
            {L"O:SYD:P(A;;GA;;;OW)(A;;0x2;;;WD)",
             L"O:SYD:P(A;;GA;;;OW)(A;;WD;;;WD)",
             L"O:SYD:P(A;;GA;;;OW)(A;;WO;;;WD)",
             L"O:SYD:P(A;;GA;;;OW)(A;;GW;;;WD)",
             L"O:SYD:P(A;;GA;;;OW)(A;;GA;;;WD)",
             L"O:SYD:NO_ACCESS_CONTROL"},
            false);
    }

    TEST_METHOD(BusyEventRejectsUnexpectedOwner)
    {
        ValidateServiceBusyEventDescriptors({L"O:BAD:P(A;;GA;;;SY)", L"D:P(A;;GA;;;SY)"}, false);
    }

    TEST_METHOD(BusyEventRejectsMissingDacl)
    {
        ValidateServiceBusyEventDescriptors({L"O:SY"}, false);
    }
};

// Privileged callers must see workloads owned by any user.
// Run these lifecycle tests without unrelated WSL or WSLC workloads.
class MachineWideWorkloadStatusTests
{
    std::optional<wsl::windows::common::filesystem::StagingDirectory> m_wsl1DistroStorage;
    std::wstring m_wsl1DistroName;

    WSL_TEST_CLASS(MachineWideWorkloadStatusTests)

    TEST_CLASS_SETUP(TestClassSetup)
    {
        RestartWslService();
        VERIFY_ARE_EQUAL(TRUE, LxsstuInitialize(FALSE));

        if (LxsstuVmMode() && WslInstall::IsOptionalComponentInstalled(WslInstall::c_optionalFeatureNameWsl))
        {
            RegistryKeyChange<DWORD> wsl1Policy(HKEY_LOCAL_MACHINE, wsl::windows::policies::c_registryKey, wsl::windows::policies::c_allowWSL1, 1);
            m_wsl1DistroStorage.emplace(std::filesystem::temp_directory_path());
            m_wsl1DistroName = std::format(L"workload-status-1-{}", m_wsl1DistroStorage->Path().filename().wstring());
            VERIFY_ARE_EQUAL(
                0u,
                LxsstuLaunchWsl(std::format(
                    L"--import {} \"{}\" \"{}\" --version 1", m_wsl1DistroName, m_wsl1DistroStorage->Path().wstring(), g_testDistroPath)));
        }

        return true;
    }

    TEST_CLASS_CLEANUP(TestClassCleanup)
    {
        WslShutdown();
        if (!m_wsl1DistroName.empty())
        {
            VERIFY_ARE_EQUAL(0u, LxsstuLaunchWsl(std::format(L"--unregister {}", m_wsl1DistroName)));
        }

        LxsstuUninitialize(FALSE);
        return true;
    }

    TEST_METHOD_SETUP(TestMethodSetup)
    {
        WslShutdown();
        VerifyServiceBecomesIdle();
        return true;
    }

    TEST_METHOD_CLEANUP(TestMethodCleanup)
    {
        RestartWslService();
        return true;
    }

    void ValidateRunningWslInstances(bool Wsl1Running, bool Wsl2Running)
    {
        std::optional<RegistryKeyChange<DWORD>> wsl1Policy;
        if (Wsl1Running)
        {
            if (!WslInstall::IsOptionalComponentInstalled(WslInstall::c_optionalFeatureNameWsl))
            {
                LogSkipped("This case requires the WSL1 optional component");
                return;
            }

            wsl1Policy.emplace(HKEY_LOCAL_MACHINE, wsl::windows::policies::c_registryKey, wsl::windows::policies::c_allowWSL1, 1);
        }

        std::optional<WslConfigChange> configuration;
        if (Wsl2Running)
        {
            // Disable idle VM shutdown so the VM-only busy check below does not depend on timing.
            configuration.emplace(LxssGenerateTestConfig({.vmIdleTimeout = -1}));
        }

        std::vector<std::wstring> distroNames;
        auto shutdownOnExit = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, []() { WslShutdown(); });
        std::vector<std::unique_ptr<WslKeepAlive>> instances;
        const auto startDistro = [&](int version) {
            const auto& name = distroNames.emplace_back(version == 1 && LxsstuVmMode() ? m_wsl1DistroName : LXSS_DISTRO_NAME_TEST_L);
            instances.emplace_back(std::make_unique<WslKeepAlive>(nullptr, name));
        };

        if (Wsl1Running)
        {
            startDistro(1);
        }

        if (Wsl2Running)
        {
            startDistro(2);
        }

        VERIFY_ARE_EQUAL(Wsl1Running || Wsl2Running, wsl::windows::common::install::IsServiceBusy());

        instances.clear();
        // Dropping the keep-alives only ends their commands; stop the distributions before checking VM-only activity.
        for (const auto& distro : distroNames)
        {
            VERIFY_ARE_EQUAL(0u, LxsstuLaunchWsl(std::format(L"--terminate {}", distro)));
        }

        // The WSL2 VM remains a workload even after its distributions stop.
        VERIFY_ARE_EQUAL(Wsl2Running, wsl::windows::common::install::IsServiceBusy());
        WslShutdown();
        VERIFY_IS_FALSE(wsl::windows::common::install::IsServiceBusy());
    }

    TEST_METHOD(DetectsNoRunningWslInstances)
    {
        ValidateRunningWslInstances(false, false);
    }

    TEST_METHOD(DetectsOnlyRunningWsl1)
    {
        ValidateRunningWslInstances(true, false);
    }

    WSL2_TEST_METHOD(DetectsOnlyRunningWsl2)
    {
        ValidateRunningWslInstances(false, true);
    }

    WSL2_TEST_METHOD(DetectsRunningWsl1AndWsl2)
    {
        ValidateRunningWslInstances(true, true);
    }

#ifndef WSL_OFFICIAL_BUILD
    static wil::com_ptr<IWslNetworkMaintenance> OpenMaintenanceSession()
    {
        auto maintenance = wil::CoCreateInstance<LxssUserSession, IWslNetworkMaintenance>(CLSCTX_LOCAL_SERVER);
        wsl::windows::common::security::ConfigureForCOMImpersonation(maintenance.get());
        return maintenance;
    }

    void VerifyResetAdmission(bool failRemoval)
    {
        wsl::windows::common::SvcComm workload;
        const auto distro = workload.GetDistributionId(LXSS_DISTRO_NAME_TEST_L);
        const auto competitor = OpenMaintenanceSession();
        wil::unique_event enumerating{wil::EventOptions::ManualReset};
        wil::unique_event continueEnumeration{wil::EventOptions::ManualReset};
        wil::unique_event removing{wil::EventOptions::ManualReset};
        wil::unique_event continueRemoval{wil::EventOptions::ManualReset};

        auto reset = std::async(std::launch::async, [&] {
            const auto com = wil::CoInitializeEx();
            const auto maintenance = OpenMaintenanceSession();
            ULONG removed{};
            HRESULT result = E_UNEXPECTED;
            THROW_IF_FAILED(maintenance->ResetMirroredNetworksForTest(
                enumerating.get(),
                continueEnumeration.get(),
                removing.get(),
                continueRemoval.get(),
                failRemoval,
                &removed,
                &result));
            return std::pair{removed, result};
        });
        auto releaseOnExit = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] {
            continueEnumeration.SetEvent();
            continueRemoval.SetEvent();
        });

        const auto probeReset = [&](bool expectBusy) {
            wil::unique_event entered{wil::EventOptions::ManualReset};
            wil::unique_event proceed{wil::EventOptions::ManualReset};
            proceed.SetEvent();
            ULONG removed = 1;
            HRESULT result = E_UNEXPECTED;
            const auto status = competitor->ResetMirroredNetworksForTest(
                entered.get(), proceed.get(), entered.get(), proceed.get(), FALSE, &removed, &result);
            VERIFY_ARE_EQUAL(expectBusy ? HRESULT_FROM_WIN32(ERROR_BUSY) : S_OK, status);
            VERIFY_ARE_EQUAL(!expectBusy, entered.wait(0));
            VERIFY_ARE_EQUAL(expectBusy ? 0UL : 1UL, removed);
            if (!expectBusy)
            {
                VERIFY_ARE_EQUAL(S_OK, result);
            }
        };

        const auto verifyExclusive = [&] {
            VERIFY_IS_TRUE(wsl::windows::common::install::IsServiceBusy());
            probeReset(true);
            VERIFY_THROWS_SPECIFIC(
                workload.CreateInstance(&distro), wil::ResultException, [](const wil::ResultException& ex) {
                    return ex.GetErrorCode() == HRESULT_FROM_WIN32(ERROR_BUSY);
                });
        };

        VERIFY_IS_TRUE(enumerating.wait(15000));
        VERIFY_IS_FALSE(removing.wait(0));
        verifyExclusive();
        continueEnumeration.SetEvent();
        VERIFY_IS_TRUE(removing.wait(15000));
        verifyExclusive();
        continueRemoval.SetEvent();

        const auto [removed, result] = reset.get();
        VERIFY_ARE_EQUAL(failRemoval ? E_FAIL : S_OK, result);
        VERIFY_ARE_EQUAL(failRemoval ? 0UL : 1UL, removed);
        VERIFY_IS_FALSE(wsl::windows::common::install::IsServiceBusy());
        probeReset(false);
        VERIFY_NO_THROW(workload.CreateInstance(&distro));
        VERIFY_IS_TRUE(wsl::windows::common::install::IsServiceBusy());
    }

    WSL2_TEST_METHOD(MirroredResetReleasesAdmissionAfterSuccess)
    {
        VerifyResetAdmission(false);
    }

    WSL2_TEST_METHOD(MirroredResetReleasesAdmissionAfterFailure)
    {
        VerifyResetAdmission(true);
    }
#endif

    WSL2_TEST_METHOD(ReportsIdleAfterFailedVmStartup)
    {
        RegistryKeyChange<DWORD> kernelPolicy(
            HKEY_LOCAL_MACHINE, wsl::windows::policies::c_registryKey, wsl::windows::policies::c_allowCustomKernelUserSetting, 1);
        const wsl::windows::common::filesystem::StagingDirectory storage(std::filesystem::temp_directory_path());
        const auto kernel = (storage.Path() / L"missing-kernel").wstring();
        WslConfigChange configuration(LxssGenerateTestConfig({.kernel = kernel}));

        VERIFY_ARE_NOT_EQUAL(0u, LxsstuLaunchWsl(L"--exec true"));
        VERIFY_IS_FALSE(wsl::windows::common::install::IsServiceBusy());
    }

    TEST_METHOD(StatusQueryDoesNotStartStoppedService)
    {
        StopWslService();

        VERIFY_IS_FALSE(wsl::windows::common::install::IsServiceBusy());
        VERIFY_IS_FALSE(wsl::windows::common::helpers::IsServiceRunning(L"WslService"));
    }

    TEST_METHOD(UnprivilegedCallersCannotOpenBusyEvent)
    {
        const auto token = GetNonElevatedToken(TokenImpersonation);
        const auto impersonate = wil::impersonate_token(token.get());

        const wil::unique_handle event{OpenEventW(SYNCHRONIZE, FALSE, wsl::windows::common::install::c_serviceBusyEventName)};
        const auto error = GetLastError();
        VERIFY_IS_NULL(event.get());
        VERIFY_ARE_EQUAL(static_cast<DWORD>(ERROR_ACCESS_DENIED), error);
    }

    TEST_METHOD(IdleQueryDoesNotChangeEvent)
    {
        const wil::unique_handle event{OpenEventW(SYNCHRONIZE, FALSE, wsl::windows::common::install::c_serviceBusyEventName)};
        VERIFY_IS_NOT_NULL(event.get());

        VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_TIMEOUT), WaitForSingleObject(event.get(), 0));
        VERIFY_IS_FALSE(wsl::windows::common::install::IsServiceBusy());
        VERIFY_IS_FALSE(wsl::windows::common::install::IsServiceBusy());
        VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_TIMEOUT), WaitForSingleObject(event.get(), 0));
    }

    TEST_METHOD(AdministratorCannotModifyBusyEvent)
    {
        const wil::unique_handle event{OpenEventW(EVENT_MODIFY_STATE, FALSE, wsl::windows::common::install::c_serviceBusyEventName)};
        const auto error = GetLastError();
        VERIFY_IS_NULL(event.get());
        VERIFY_ARE_EQUAL(static_cast<DWORD>(ERROR_ACCESS_DENIED), error);
    }

    wil::unique_handle CreateBogusServiceBusyEvent(LPCWSTR sddl)
    {
        wil::unique_hlocal_security_descriptor descriptor;
        VERIFY_WIN32_BOOL_SUCCEEDED(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &descriptor, nullptr));
        SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor.get(), FALSE};

        StopWslService();

        // Wait for the old service's event to disappear before creating a foreign-owned, signaled event.
        // A zero-access handle keeps it alive even when its DACL denies access to everyone.
        wil::unique_handle bogusEvent;
        wsl::shared::retry::RetryWithTimeout<void>(
            [&]() {
                wil::unique_handle event{CreateEventExW(
                    &attributes, wsl::windows::common::install::c_serviceBusyEventName, CREATE_EVENT_MANUAL_RESET | CREATE_EVENT_INITIAL_SET, 0)};
                THROW_LAST_ERROR_IF(!event);
                THROW_HR_IF(E_PENDING, GetLastError() == ERROR_ALREADY_EXISTS);
                bogusEvent = std::move(event);
            },
            100ms,
            10s,
            []() { return wil::ResultFromCaughtException() == E_PENDING; });

        VERIFY_THROWS_SPECIFIC(wsl::windows::common::install::IsServiceBusy(), wil::ResultException, [](const wil::ResultException& e) {
            return e.GetErrorCode() == E_ACCESSDENIED;
        });

        return bogusEvent;
    }

    void ValidateServiceWithBogusEvent(LPCWSTR sddl)
    {
        const auto bogusEvent = CreateBogusServiceBusyEvent(sddl);

        // The bogus event must not prevent service startup or actual workload execution.
        RestartWslService();
        VERIFY_ARE_EQUAL(0u, LxsstuLaunchWsl(L"--exec true"));
    }

    TEST_METHOD(InaccessibleEventDoesNotBlockService)
    {
        ValidateServiceWithBogusEvent(L"D:P(D;;GA;;;WD)");
    }

    TEST_METHOD(ExternallyWritableEventDoesNotBlockService)
    {
        ValidateServiceWithBogusEvent(L"D:P(A;;GA;;;WD)");
    }

    TAEF_BEGIN_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE(RecoversBusyEventWithActiveWslcSession)
    TEST_METHOD_PROPERTY(L"Ignore[not(@Version=2)]", L"true")
    TEST_METHOD_PROPERTY(L"TestCategory", L"WSLC")
    TAEF_END_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE()
    TEST_METHOD(RecoversBusyEventWithActiveWslcSession)
    {
        for (const auto* sddl : {L"D:P(D;;GA;;;WD)", L"D:P(A;;GA;;;WD)"})
        {
            auto bogusEvent = CreateBogusServiceBusyEvent(sddl);
            RestartWslService();

            wil::com_ptr<IWSLCSessionManager> manager;
            VERIFY_SUCCEEDED(CoCreateInstance(__uuidof(WSLCSessionManager), nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&manager)));
            wsl::windows::common::security::ConfigureForCOMImpersonation(manager.get());

            // A session should start normally even with a bogus event blocking the tracking of busy status
            WSLCSessionSettings settings{};
            settings.DisplayName = L"wsl-workload-status-recovery-first";
            settings.CpuCount = 1;
            settings.MemoryMb = 2048;
            settings.BootTimeoutMs = 30 * 1000;

            wil::com_ptr<IWSLCSession> firstSession;
            VERIFY_SUCCEEDED(manager->CreateSession(&settings, WSLCSessionFlagsNone, nullptr, &firstSession));
            wsl::windows::common::security::ConfigureForCOMImpersonation(firstSession.get());
            auto firstCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { VERIFY_SUCCEEDED(firstSession->Terminate()); });
            VERIFY_ARE_EQUAL(0, WSLCProcessLauncher("/bin/true", {"/bin/true"}).Launch(*firstSession).Wait(10000));

            bogusEvent.reset();

            // After dropping the bogus event, the service should be able to track the busy status
            settings.DisplayName = L"wsl-workload-status-recovery-second";
            wil::com_ptr<IWSLCSession> secondSession;
            VERIFY_SUCCEEDED(manager->CreateSession(&settings, WSLCSessionFlagsNone, nullptr, &secondSession));
            wsl::windows::common::security::ConfigureForCOMImpersonation(secondSession.get());
            auto secondCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { VERIFY_SUCCEEDED(secondSession->Terminate()); });
            VERIFY_ARE_EQUAL(0, WSLCProcessLauncher("/bin/true", {"/bin/true"}).Launch(*secondSession).Wait(10000));

            VERIFY_IS_TRUE(wsl::windows::common::install::IsServiceBusy());
            VERIFY_SUCCEEDED(secondSession->Terminate());
            VERIFY_IS_TRUE(wsl::windows::common::install::IsServiceBusy());
            VERIFY_SUCCEEDED(firstSession->Terminate());
            VerifyServiceBecomesIdle();
        }
    }

    TAEF_BEGIN_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE(IdlePersistentWslcSessionDoesNotKeepServiceBusy)
    TEST_METHOD_PROPERTY(L"Ignore[not(@Version=2)]", L"true")
    TEST_METHOD_PROPERTY(L"TestCategory", L"WSLC")
    TAEF_END_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE()
    TEST_METHOD(IdlePersistentWslcSessionDoesNotKeepServiceBusy)
    {
        wil::com_ptr<IWSLCSessionManager> manager;
        VERIFY_SUCCEEDED(CoCreateInstance(__uuidof(WSLCSessionManager), nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&manager)));
        wsl::windows::common::security::ConfigureForCOMImpersonation(manager.get());

        const wsl::windows::common::filesystem::StagingDirectory storage(std::filesystem::temp_directory_path());
        const auto storagePath = storage.Path().wstring();
        WSLCSessionSettings settings{};
        settings.DisplayName = L"wsl-workload-status-persistent-idle-test";
        settings.StoragePath = storagePath.c_str();
        settings.MaximumStorageSizeMb = 1024 * 20;
        settings.CpuCount = 1;
        settings.MemoryMb = 2048;
        settings.BootTimeoutMs = 30 * 1000;
        settings.IdleTimeoutSec = 600;

        wil::com_ptr<IWSLCSession> session;
        VERIFY_SUCCEEDED(manager->CreateSession(&settings, WSLCSessionFlagsPersistent, nullptr, &session));
        wsl::windows::common::security::ConfigureForCOMImpersonation(session.get());
        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { VERIFY_SUCCEEDED(session->Terminate()); });
        VERIFY_IS_FALSE(wsl::windows::common::install::IsServiceBusy());

        wil::unique_handle terminatedEvent;
        VERIFY_SUCCEEDED(session->GetTerminationEvent(terminatedEvent.put()));
        {
            auto process = WSLCProcessLauncher("/bin/true", {"/bin/true"}).Launch(*session);
            VERIFY_ARE_EQUAL(0, process.Wait(10000));
            VERIFY_IS_TRUE(wsl::windows::common::install::IsServiceBusy());
        }

        BOOL wasAlreadyIdle = TRUE;
        VERIFY_SUCCEEDED(session->TriggerIdleTermination(&wasAlreadyIdle));
        VERIFY_IS_FALSE(wasAlreadyIdle);
        VerifyServiceBecomesIdle();
        VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_TIMEOUT), WaitForSingleObject(terminatedEvent.get(), 0));
    }

    TEST_METHOD(RetainedSignaledEventIsResetAfterRestart)
    {
#ifdef WSL_OFFICIAL_BUILD
        LogSkipped("This test case requires a non-official build");
        return;
#else
        // Get a handle for the event to keep it alive after the service shuts down.
        const wil::unique_handle retainedEvent{OpenEventW(SYNCHRONIZE, FALSE, wsl::windows::common::install::c_serviceBusyEventName)};
        VERIFY_IS_NOT_NULL(retainedEvent.get());

        // Tell the service to signal the event, abandon it, and stop.
        RegistryKeyChange<DWORD> signalOnExit(
            HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Lxss\\Test", L"SignalBusyEventOnExit", 1);
        StopWslService();
        VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_OBJECT_0), WaitForSingleObject(retainedEvent.get(), 0));
        VERIFY_IS_FALSE(wsl::windows::common::helpers::IsServiceRunning(L"WslService"));

        // When the service restarts, it should reset the existing event
        RestartWslService();
        VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_TIMEOUT), WaitForSingleObject(retainedEvent.get(), 0));
        VERIFY_IS_FALSE(wsl::windows::common::install::IsServiceBusy());
#endif
    }

    TEST_METHOD(RetainedEventTracksWorkloadsAfterRestart)
    {
        const wil::unique_handle event{OpenEventW(SYNCHRONIZE, FALSE, wsl::windows::common::install::c_serviceBusyEventName)};
        VERIFY_IS_NOT_NULL(event.get());

        RestartWslService();
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            {
                WslKeepAlive workload;
                VERIFY_IS_TRUE(wsl::windows::common::install::IsServiceBusy());
                VERIFY_IS_TRUE(wsl::windows::common::install::IsServiceBusy());
                VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_OBJECT_0), WaitForSingleObject(event.get(), 0));
            }

            WslShutdown();
            VerifyServiceBecomesIdle();
            VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_TIMEOUT), WaitForSingleObject(event.get(), 0));
        }
    }

    TAEF_BEGIN_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE(TerminatedWslcSessionDoesNotKeepServiceBusy)
    TEST_METHOD_PROPERTY(L"Ignore[not(@Version=2)]", L"true")
    TEST_METHOD_PROPERTY(L"TestCategory", L"WSLC")
    TAEF_END_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE()
    TEST_METHOD(TerminatedWslcSessionDoesNotKeepServiceBusy)
    {
        wil::com_ptr<IWSLCSessionManager> manager;
        VERIFY_SUCCEEDED(CoCreateInstance(__uuidof(WSLCSessionManager), nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&manager)));
        wsl::windows::common::security::ConfigureForCOMImpersonation(manager.get());

        WSLCSessionSettings settings{};
        settings.DisplayName = L"wsl-workload-status-termination-test";
        settings.CpuCount = 1;
        settings.MemoryMb = 2048;
        settings.BootTimeoutMs = 30 * 1000;

        wil::com_ptr<IWSLCSession> session;
        VERIFY_SUCCEEDED(manager->CreateSession(&settings, WSLCSessionFlagsNone, nullptr, &session));
        wsl::windows::common::security::ConfigureForCOMImpersonation(session.get());
        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { VERIFY_SUCCEEDED(session->Terminate()); });
        VERIFY_ARE_EQUAL(0, WSLCProcessLauncher("/bin/true", {"/bin/true"}).Launch(*session).Wait(10000));
        VERIFY_IS_TRUE(wsl::windows::common::install::IsServiceBusy());

        wil::unique_handle hostProcess;
        VERIFY_SUCCEEDED(session->GetProcessHandle(hostProcess.put()));
        VERIFY_SUCCEEDED(session->Terminate());
        // Retaining the terminated session keeps its host alive, but is not a workload.
        VerifyServiceBecomesIdle();
        VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_TIMEOUT), WaitForSingleObject(hostProcess.get(), 0));
    }

    TAEF_BEGIN_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE(DetectsWslcSessionHostExit)
    TEST_METHOD_PROPERTY(L"Ignore[not(@Version=2)]", L"true")
    TEST_METHOD_PROPERTY(L"TestCategory", L"WSLC")
    TAEF_END_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE()
    TEST_METHOD(DetectsWslcSessionHostExit)
    {
        wil::com_ptr<IWSLCSessionManager> manager;
        VERIFY_SUCCEEDED(CoCreateInstance(__uuidof(WSLCSessionManager), nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&manager)));
        wsl::windows::common::security::ConfigureForCOMImpersonation(manager.get());

        WSLCSessionSettings settings{};
        settings.DisplayName = L"wsl-workload-status-host-exit-test";
        settings.CpuCount = 1;
        settings.MemoryMb = 2048;
        settings.BootTimeoutMs = 30 * 1000;

        wil::com_ptr<IWSLCSession> session;
        VERIFY_SUCCEEDED(manager->CreateSession(&settings, WSLCSessionFlagsNone, nullptr, &session));
        wsl::windows::common::security::ConfigureForCOMImpersonation(session.get());
        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { VERIFY_SUCCEEDED(session->Terminate()); });
        VERIFY_ARE_EQUAL(0, WSLCProcessLauncher("/bin/true", {"/bin/true"}).Launch(*session).Wait(10000));
        VERIFY_IS_TRUE(wsl::windows::common::install::IsServiceBusy());

        wil::unique_handle hostProcess;
        wil::unique_handle terminatedEvent;
        VERIFY_SUCCEEDED(session->GetProcessHandle(hostProcess.put()));
        VERIFY_SUCCEEDED(session->GetTerminationEvent(terminatedEvent.put()));

        settings.DisplayName = L"wsl-workload-status-surviving-entry-test";
        wil::com_ptr<IWSLCSession> survivingSession;
        VERIFY_SUCCEEDED(manager->CreateSession(&settings, WSLCSessionFlagsNone, nullptr, &survivingSession));
        wsl::windows::common::security::ConfigureForCOMImpersonation(survivingSession.get());
        auto survivingCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { VERIFY_SUCCEEDED(survivingSession->Terminate()); });
        VERIFY_ARE_EQUAL(0, WSLCProcessLauncher("/bin/true", {"/bin/true"}).Launch(*survivingSession).Wait(10000));
        ULONG survivingId{};
        wil::unique_handle survivingHost;
        VERIFY_SUCCEEDED(survivingSession->GetId(&survivingId));
        VERIFY_SUCCEEDED(survivingSession->GetProcessHandle(survivingHost.put()));

        VERIFY_WIN32_BOOL_SUCCEEDED(TerminateProcess(hostProcess.get(), 1));
        cleanup.release();
        VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_OBJECT_0), WaitForSingleObject(hostProcess.get(), 10000));
        VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_TIMEOUT), WaitForSingleObject(terminatedEvent.get(), 0));

        // Opening the surviving session removes the exited entry and compacts the session vector.
        wil::com_ptr<IWSLCSession> reopenedSession;
        VERIFY_SUCCEEDED(manager->OpenSession(survivingId, reopenedSession.put()));
        VERIFY_IS_TRUE(wsl::windows::common::install::IsServiceBusy());

        VERIFY_WIN32_BOOL_SUCCEEDED(TerminateProcess(survivingHost.get(), 1));
        survivingCleanup.release();
        VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_OBJECT_0), WaitForSingleObject(survivingHost.get(), 10000));
        VerifyServiceBecomesIdle();
    }
};
