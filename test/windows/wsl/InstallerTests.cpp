/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    InstallerTests.cpp

Abstract:

    This file contains test cases for the installation process.

--*/

#include "precomp.h"
#include <Sfc.h>
#include <msiquery.h>

#include "Common.h"
#include "InstallGuard.h"
#include "registry.hpp"
#include "PluginTests.h"
#include "WSLCProcessLauncher.h"
#include "wslc.h"
#include "wslcsdk.h"

using namespace wsl::windows::common::registry;
using wsl::windows::common::WSLCProcessLauncher;
using unique_msi_handle = wil::unique_any<MSIHANDLE, decltype(MsiCloseHandle), &MsiCloseHandle>;

extern std::wstring g_dumpFolder;
extern std::wstring g_pipelineBuildId;

class InstallerTests
{
    std::wstring m_msixPackagePath;
    std::wstring m_msiPath;
    std::wstring m_msixInstalledPath;
    std::filesystem::path m_installedPath;
    bool m_initialized = false;
    winrt::Windows::Management::Deployment::PackageManager m_packageManager;
    wil::unique_hkey m_lxssKey = wsl::windows::common::registry::OpenLxssMachineKey(KEY_ALL_ACCESS);
    wil::unique_schandle m_scm{OpenSCManagerW(nullptr, SERVICES_ACTIVE_DATABASE, GENERIC_READ | GENERIC_EXECUTE)};

    wil::unique_hfile nulDevice{CreateFileW(
        L"nul", GENERIC_READ, (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE), nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};

    WSL_TEST_CLASS(InstallerTests)

    TEST_CLASS_SETUP(TestClassSetup)
    {
        VERIFY_ARE_EQUAL(LxsstuInitialize(FALSE), TRUE);
        m_initialized = true;

        WEX::Common::String MsixPackagePath;
        WEX::TestExecution::RuntimeParameters::TryGetValue(L"Package", MsixPackagePath);
        m_msixPackagePath = wsl::windows::common::filesystem::GetCanonicalPath(static_cast<std::wstring>(MsixPackagePath)).wstring();
        VERIFY_IS_FALSE(m_msixPackagePath.empty());

        for (const auto& e : m_packageManager.FindPackages(wsl::windows::common::wslutil::c_msixPackageFamilyName))
        {
            VERIFY_IS_TRUE(m_msixInstalledPath.empty());
            m_msixInstalledPath = std::wstring(e.InstalledLocation().Path().c_str());
        }

#ifdef WSL_DEV_THIN_MSI_PACKAGE

        m_msiPath = wsl::windows::common::filesystem::GetCanonicalPath(WSL_DEV_THIN_MSI_PACKAGE).wstring();

#else

        VERIFY_IS_TRUE(IsInstallerMsixInstalled(), L"Installer MSIX absent, can't run the tests");
        m_msiPath = (std::filesystem::temp_directory_path() / L"wsl.msi").wstring();
        VERIFY_IS_TRUE(std::filesystem::copy_file(m_msixInstalledPath + L"\\wsl.msi", m_msiPath, std::filesystem::copy_options::overwrite_existing));
#endif

        auto installPath = wsl::windows::common::wslutil::GetMsiPackagePath();
        VERIFY_IS_TRUE(installPath.has_value());

        m_installedPath = std::move(installPath.value());

        wsl::windows::common::helpers::SetHandleInheritable(nulDevice.get());

        return true;
    }

    TEST_CLASS_CLEANUP(TestClassCleanup)
    {

#ifndef WSL_DEV_THIN_MSI_PACKAGE

        if (!m_msiPath.empty())
        {
            std::filesystem::remove(m_msiPath);
        }

#endif

        if (m_initialized)
        {
            LxsstuUninitialize(FALSE);
        }

        return true;
    }

    DWORD GetWslInstallerServiceState() const
    {
        const wil::unique_schandle service{OpenServiceW(m_scm.get(), L"Wslinstaller", SERVICE_QUERY_STATUS)};
        VERIFY_IS_NOT_NULL(service);

        SERVICE_STATUS status{};
        VERIFY_IS_TRUE(QueryServiceStatus(service.get(), &status));

        return status.dwCurrentState;
    }

    void WaitForInstallerServiceStop()
    {
        DWORD lastState = -1;
        auto pred = [&]() {
            lastState = GetWslInstallerServiceState();
            THROW_HR_IF(E_FAIL, lastState != SERVICE_STOPPED);
        };

        try
        {
            wsl::shared::retry::RetryWithTimeout<void>(pred, std::chrono::milliseconds(100), std::chrono::minutes(2));
        }
        catch (...)
        {
            LogError("InstallerService state: %lu", lastState);
            VERIFY_FAIL("Timed out waiting for the installer service to stop");
        }
    }

    static std::wstring GenerateMsiLogPath()
    {
        // Note: canonical is required because msiexec seems to be unable to deal with symlinks.
        static int counter = 0;
        return std::format(L"{}\\msi-install-{}.txt", std::filesystem::canonical(g_dumpFolder).c_str(), counter++);
    }

    bool IsInstallerMsixInstalled() const
    {
        return std::filesystem::exists(m_msixInstalledPath + L"\\wslinstaller.exe");
    }

    bool IsMsixInstalled() const
    {
        return m_packageManager.FindPackagesForUser(L"", wsl::windows::common::wslutil::c_msixPackageFamilyName).First().HasCurrent();
    }

    static DWORD RunMsiExec(const std::wstring& Args)
    {
        std::wstring commandLine;
        THROW_IF_FAILED(wil::GetSystemDirectoryW(commandLine));
        commandLine += L"\\msiexec.exe " + Args;

        LogInfo("Calling msiexec: %ls", commandLine.c_str());

        // There is a potential race condition given that we have no easy way to know when the msiexec process
        // created by the installer service will release the MSI mutex.
        // If the mutex is still held when we call msiexec, it will fails with ERROR_INSTALL_ALREADY_RUNNING
        // so retry for up to two minutes if we get that error back.

        DWORD exitCode = -1;
        wsl::shared::retry::RetryWithTimeout<void>(
            [&]() {
                exitCode = LxsstuRunCommand(commandLine.data());
                THROW_HR_IF(E_ABORT, exitCode == ERROR_INSTALL_ALREADY_RUNNING);
            },
            std::chrono::seconds(1),
            std::chrono::minutes(2),
            []() { return wil::ResultFromCaughtException() == E_ABORT; });

        return exitCode;
    }

    static void CallMsiExec(const std::wstring& Args)
    {
        auto exitCode = RunMsiExec(Args);
        if (exitCode != ERROR_SUCCESS && exitCode != ERROR_SUCCESS_REBOOT_REQUIRED)
        {
            LogError("msiexec failed with exit code %lu", exitCode);
            VERIFY_FAIL();
        }
    }

    DWORD RunDirectMsiInstall(LPCWSTR Args = L"")
    {
        PrepareForMsiOperation();
        const auto previousUi = MsiSetInternalUI(INSTALLUILEVEL_NONE, nullptr);
        auto restoreUi = wil::scope_exit([&]() { MsiSetInternalUI(previousUi, nullptr); });

        // Call from the test host so CLIENTPROCESSID does not identify an explicit installer.
        const auto args = std::format(L"MSIRESTARTMANAGERCONTROL=Disable {} REBOOT=ReallySuppress", Args);
        return MsiInstallProductW(m_msiPath.c_str(), args.c_str());
    }

    std::wstring GetMsiProductCode() const
    {
        return wsl::windows::common::registry::ReadString(m_lxssKey.get(), L"MSI", L"ProductCode", L"");
    }

    // Release any in-process COM DLLs (e.g. wslserviceproxystub.dll loaded by prior tests)
    // so the Restart Manager doesn't detect the test process as holding files.
    // This avoids install failures on older Server SKUs where the RM has stricter silent-mode behavior.
    static void PrepareForMsiOperation()
    {
        CoFreeUnusedLibrariesEx(0, 0);
    }

    void UninstallMsi()
    {
        PrepareForMsiOperation();
        auto productCode = GetMsiProductCode();
        VERIFY_IS_FALSE(productCode.empty());

        CallMsiExec(std::format(L"/qn /norestart /x \"{}\" /L*V \"{}\"", productCode, GenerateMsiLogPath()));
    }

    void InstallMsi()
    {
        PrepareForMsiOperation();
        CallMsiExec(std::format(L"/qn /norestart /i \"{}\" /L*V \"{}\"", m_msiPath, GenerateMsiLogPath()));
    }

    void InstallMsix() const
    {
        const auto result =
            m_packageManager
                .AddPackageAsync(winrt::Windows::Foundation::Uri{m_msixPackagePath}, nullptr, winrt::Windows::Management::Deployment::DeploymentOptions::None)
                .get();

        VERIFY_ARE_EQUAL(result.ExtendedErrorCode(), S_OK);
    }

    void UninstallMsix() const
    {
        auto result = m_packageManager.DeprovisionPackageForAllUsersAsync(wsl::windows::common::wslutil::c_msixPackageFamilyName).get();
        auto errorCode = result.ExtendedErrorCode();
        if (FAILED(errorCode) && errorCode != HRESULT_FROM_WIN32(ERROR_NOT_FOUND))
        {
            LogError("Error deprovisioning the package: 0x%x, %ls", errorCode, result.ErrorText().c_str());
            VERIFY_FAIL();
        }

        for (const auto& e : m_packageManager.FindPackages(wsl::windows::common::wslutil::c_msixPackageFamilyName))
        {
            // Remove the package for the current user first.
            result = m_packageManager.RemovePackageAsync(e.Id().FullName()).get();
            errorCode = result.ExtendedErrorCode();
            if (FAILED(errorCode) && errorCode != HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND))
            {
                LogError("Error deprovisioning the package: 0x%x, %ls", errorCode, result.ErrorText().c_str());
                VERIFY_FAIL();
            }

            // then remove the package for all users.
            result = m_packageManager
                         .RemovePackageAsync(e.Id().FullName(), winrt::Windows::Management::Deployment::RemovalOptions::RemoveForAllUsers)
                         .get();
            errorCode = result.ExtendedErrorCode();
            if (FAILED(errorCode) && errorCode != HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND))
            {
                LogError("Error deprovisioning the package: 0x%x, %ls", errorCode, result.ErrorText().c_str());
                VERIFY_FAIL();
            }
        }
    }

    bool IsMsiPackageInstalled()
    {
        // Check for wslservice to be installed because MSI installs registry keys before installing services
        return !GetMsiProductCode().empty() && wsl::windows::common::helpers::IsServicePresent(L"wslservice");
    }

    static bool IsMsixInstallerInstalled()
    {
        return wsl::windows::common::helpers::IsServicePresent(L"wslinstaller");
    }

    void WaitForMsiPackageInstall()
    {
        auto pred = [this]() {
            THROW_HR_IF(E_FAIL, !IsMsiPackageInstalled());
            THROW_HR_IF(E_FAIL, IsMsixInstallerInstalled() && GetWslInstallerServiceState() == SERVICE_START_PENDING);
        };

        try
        {
            // It is possible for the 'DeprovisionMsix' stage of the MSI installation to take a long time.
            // On vb_release, up to 7 minutes have been observed. Wait for up to 20 minutes to be safe.
            wsl::shared::retry::RetryWithTimeout<void>(pred, std::chrono::seconds(1), std::chrono::minutes(20));
        }
        catch (...)
        {
            VERIFY_FAIL("Timed out waiting for MSI package installation");
        }
    }

    static void ValidateInstalledVersion(LPCWSTR expectedVersion)
    {
        auto pred = [expectedVersion]() {
            // Validate that we're not using inbox WSL
            auto [output, _] = LxsstuLaunchWslAndCaptureOutput(L"--version");
            if (output.find(expectedVersion) == std::string::npos)
            {
                LogInfo("Package is not installed yet. Output: %ls", output.c_str());
                THROW_HR(E_FAIL);
            }

            LogInfo("Package is properly installed. Output: %ls", output.c_str());
        };

        // Sadly the provisioning of MSIX packages for user accounts isn't synchronous so we need to wait until the package
        // becomes visible.
        try
        {
            wsl::shared::retry::RetryWithTimeout<void>(pred, std::chrono::seconds(1), std::chrono::minutes(2));
        }
        catch (...)
        {
            VERIFY_FAIL("Timed out waiting for MSIX package to be available");
        }
    }

    void ValidatePackageInstalledProperly(LPCWSTR expectedVersion = WIDEN(WSL_PACKAGE_VERSION))
    {
        ValidateInstalledVersion(expectedVersion);

        const auto sharingViolationMessage =
            wsl::windows::common::wslutil::GetSystemErrorString(HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION));
        auto checkInstalled = [sharingViolationMessage]() {
            auto commandLine = LxssGenerateWslCommandLine(L"echo OK");
            auto [output, error, exitCode] = LxsstuLaunchCommandAndCaptureOutputWithResult(commandLine.data());
            if (exitCode != 0 && (output.find(L"Wsl/ERROR_SHARING_VIOLATION") != std::wstring::npos ||
                                  error.find(sharingViolationMessage) != std::wstring::npos))
            {
                THROW_HR(HRESULT_FROM_WIN32(ERROR_RETRY));
            }

            return std::make_pair(exitCode, output);
        };

        // When upgrading from MSIX, wsl.exe might not be available right away. Retry on sharing violations from either
        // the packaged WSL error or the inbox launcher.
        std::wstring output;
        int exitCode = -1;
        try
        {
            std::tie(exitCode, output) = wsl::shared::retry::RetryWithTimeout<std::pair<int, std::wstring>>(
                checkInstalled, std::chrono::seconds(1), std::chrono::minutes(2), []() {
                    return wil::ResultFromCaughtException() == HRESULT_FROM_WIN32(ERROR_RETRY);
                });
        }
        catch (...)
        {
            VERIFY_FAIL("Timed out waiting for WSL to be installed.");
        }

        VERIFY_ARE_EQUAL(exitCode, 0);
        VERIFY_ARE_EQUAL(output, L"OK\n");

        // Check that the installed version is the one we expect
        const auto key = wsl::windows::common::registry::OpenLxssMachineKey();
        const auto version = wsl::windows::common::registry::ReadString(key.get(), L"MSI", L"Version", L"");

        VERIFY_ARE_EQUAL(version, expectedVersion);
        VERIFY_IS_FALSE(GetMsiProductCode().empty());

        constexpr DWORD c_serviceAcgMinBuild = 27841;
        const auto buildNumber = wsl::windows::common::helpers::GetWindowsVersion().BuildNumber;
        if (buildNumber >= c_serviceAcgMinBuild)
        {
            constexpr DWORD c_acgMitigationFlag = 0x800;
            const auto mitigationFlags =
                ReadDword(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\WSLService", L"MitigationFlags", 0);

            VERIFY_ARE_EQUAL(mitigationFlags & c_acgMitigationFlag, c_acgMitigationFlag);

            const WslKeepAlive keepAlive;

            const wil::unique_schandle service{OpenServiceW(m_scm.get(), L"WSLService", SERVICE_QUERY_STATUS)};
            VERIFY_IS_NOT_NULL(service);
            const auto [state, pid] = GetServiceState(service.get());

            VERIFY_ARE_EQUAL(state, static_cast<DWORD>(SERVICE_RUNNING));
            VERIFY_ARE_NOT_EQUAL(pid, 0u);

            const auto privilegeState = wsl::windows::common::security::AcquirePrivilege(SE_DEBUG_NAME);
            const wil::unique_handle process{OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, pid)};
            THROW_LAST_ERROR_IF_NULL(process);

            PROCESS_MITIGATION_DYNAMIC_CODE_POLICY dynamicCodePolicy{};

            VERIFY_WIN32_BOOL_SUCCEEDED(
                GetProcessMitigationPolicy(process.get(), ProcessDynamicCodePolicy, &dynamicCodePolicy, sizeof(dynamicCodePolicy)));

            VERIFY_IS_TRUE(dynamicCodePolicy.ProhibitDynamicCode);
            VERIFY_IS_FALSE(dynamicCodePolicy.AllowThreadOptOut);
            VERIFY_IS_FALSE(dynamicCodePolicy.AllowRemoteDowngrade);
        }
        else
        {
            VERIFY_ARE_EQUAL(
                -1, ReadDword(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\WSLService", L"MitigationFlags", -1));
        }

        // TODO: check wslsupport, wslapi and p9rdr
    }

    void DeleteProductCode() const
    {
        const auto msiKey = wsl::windows::common::registry::OpenKey(m_lxssKey.get(), L"MSI", KEY_ALL_ACCESS);
        wsl::windows::common::registry::DeleteKeyValue(msiKey.get(), L"ProductCode");
    }

    // Queries the MSI database for the sequence number of the given action in InstallExecuteSequence.
    // Returns -1 if the action is not found.
    int GetMsiSequenceNumber(MSIHANDLE database, LPCWSTR action)
    {
        unique_msi_handle view;
        THROW_IF_WIN32_ERROR(MsiDatabaseOpenViewW(database, L"SELECT `Sequence` FROM `InstallExecuteSequence` WHERE `Action` = ?", &view));
        unique_msi_handle rec{MsiCreateRecord(1)};
        THROW_IF_WIN32_ERROR(MsiRecordSetStringW(rec.get(), 1, action));
        THROW_IF_WIN32_ERROR(MsiViewExecute(view.get(), rec.get()));

        MSIHANDLE hResult = 0;
        auto fetchResult = MsiViewFetch(view.get(), &hResult);
        if (fetchResult == ERROR_NO_MORE_ITEMS)
        {
            return -1;
        }

        THROW_IF_WIN32_ERROR(fetchResult);
        unique_msi_handle result{hResult};
        return MsiRecordGetInteger(result.get(), 1);
    }

    void InstallGitHubRelease(const std::wstring& version)
    {
        auto arch = wsl::shared::Arm64 ? L".0.arm64" : L".0.x64";

        std::wstring installerFile;
        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&installerFile]() { DeleteFile(installerFile.c_str()); });

        if (auto found = L"wsl." + version + arch + L".msi"; PathFileExists(found.c_str()))
        {
            installerFile = wsl::windows::common::filesystem::GetCanonicalPath(found);
            cleanup.release();
        }
        else if (auto found = L"Microsoft.WSL_" + version + L".0_x64_ARM64.msixbundle"; PathFileExists(found.c_str()))
        {
            installerFile = wsl::windows::common::filesystem::GetCanonicalPath(found);
            cleanup.release();
        }
        else
        {
            LogInfo("Downloading: %ls", version.c_str());

            VERIFY_IS_TRUE(g_pipelineBuildId.empty()); // Pipeline builds should have the installers already available
            auto release = wsl::windows::common::wslutil::GetGitHubReleaseByTag(version);
            auto asset = wsl::windows::common::wslutil::GetGitHubAssetFromRelease(release);
            VERIFY_IS_TRUE(asset.has_value());

            auto downloadPath = wsl::windows::common::wslutil::DownloadFile(asset->second.url, asset->second.name);
            installerFile = std::move(downloadPath);
        }

        LogInfo("Installing: %ls", installerFile.c_str());
        if (wsl::shared::string::EndsWith<wchar_t>(installerFile, L".msi"))
        {
            PrepareForMsiOperation();
            CallMsiExec(std::format(L"/qn /norestart /i \"{}\" /L*V \"{}\"", installerFile, GenerateMsiLogPath()));
        }
        else
        {
            auto result =
                m_packageManager
                    .AddPackageAsync(winrt::Windows::Foundation::Uri{installerFile}, nullptr, winrt::Windows::Management::Deployment::DeploymentOptions::None)
                    .get();

            VERIFY_SUCCEEDED(result.ExtendedErrorCode());
        }

        ValidateInstalledVersion(version.c_str());
    }

    TEST_METHOD(UpgradeFromWsl130)
    {
        UninstallMsi();
        InstallGitHubRelease(L"1.3.17");

        // Note: we can't use wsl --update here because GitHubUrlOverride was introduced in 2.0.0
        InstallMsi();
        ValidatePackageInstalledProperly();
    }

    TEST_METHOD(UpgradeFromWsl200)
    {
        UninstallMsi();

        // Note: we can't use wsl --update here because wsl 2.0.0 passes REINSTALL=ALL to msiexec
        InstallGitHubRelease(L"2.0.0");
        InstallMsi();
        ValidatePackageInstalledProperly();
    }

    TEST_METHOD(UpgradeFromWsl202)
    {
        UninstallMsi();
        InstallGitHubRelease(L"2.0.2");
        CallWslUpdateViaMsi();
    }

    WSLC_TEST_METHOD(WslcSdkVersionDetection)
    {
        auto restore = wil::scope_exit([this]() { InstallMsi(); });

        UninstallMsi();

        // Validate that the SDK detects that the WSL package is not installed.
        WslcComponentFlags flags{};
        VERIFY_SUCCEEDED(WslcGetMissingComponents(&flags));
        VERIFY_ARE_EQUAL(flags, WSLC_COMPONENT_FLAG_WSL_PACKAGE);

        // Validate that the SDK detects that the installed version of WSL is too old.
        InstallGitHubRelease(L"2.0.2");

        VERIFY_SUCCEEDED(WslcGetMissingComponents(&flags));
        VERIFY_ARE_EQUAL(flags, WSLC_COMPONENT_FLAG_WSL_PACKAGE);

        restore.reset();

        // Validate that the SDK supports the current package.
        VERIFY_SUCCEEDED(WslcGetMissingComponents(&flags));
        VERIFY_ARE_EQUAL(flags, 0);

        // TODO: Add test coverage for a more recent version of the package that doesn't support the SDK, if ever needed.
        // In the meantime, the below block can be commented to manual test this scenario with a manual code change.
        /*VERIFY_SUCCEEDED(WslcGetMissingComponents(&flags));
        VERIFY_ARE_EQUAL(flags, WSLC_COMPONENT_FLAG_SDK_NEEDS_UPDATE);

        WslcSessionSettings sessionSettings{};
        VERIFY_SUCCEEDED(WslcInitSessionSettings(L"should-fail", L"C:\\", &sessionSettings));

        WslcSession session{};
        VERIFY_ARE_EQUAL(WslcCreateSession(&sessionSettings, &session, nullptr), WSLC_E_SDK_UPDATE_NEEDED);*/
    }

    TEST_METHOD(MsrdcPluginKey)
    {
        // Remove the MSI package.
        UninstallMsi();

        // Create a volatile registry key to emulate what the old MSIX would do.
        const auto key = wsl::windows::common::registry::CreateKey(
            HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Terminal Server Client\\Default", KEY_ALL_ACCESS);
        VERIFY_IS_TRUE(!!key);

        wsl::windows::common::registry::DeleteKey(key.get(), L"OptionalAddIns\\WSLDVC_PACKAGE");

        const auto volatileKey =
            wsl::windows::common::registry::CreateKey(key.get(), L"OptionalAddIns\\WSLDVC_PACKAGE", KEY_READ, nullptr, REG_OPTION_VOLATILE);
        VERIFY_IS_TRUE(wsl::windows::common::registry::IsKeyVolatile(volatileKey.get()));

        // Install the MSI.
        InstallMsi();

        // Validate that the key is correctly written to and isn't volatile anymore.
        auto pluginPath = wsl::windows::common::wslutil::GetMsiPackagePath().value_or(L"");
        VERIFY_IS_FALSE(pluginPath.empty());

        pluginPath += L"WSLDVCPlugin.dll";

        const auto pluginKey = wsl::windows::common::registry::OpenKey(
            HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Terminal Server Client\\Default\\OptionalAddIns\\WSLDVC_PACKAGE", KEY_READ);
        const auto value = wsl::windows::common::registry::ReadString(pluginKey.get(), nullptr, L"Name", L"");
        VERIFY_ARE_EQUAL(value, pluginPath);

        VERIFY_IS_FALSE(wsl::windows::common::registry::IsKeyVolatile(pluginKey.get()));
    }

    TEST_METHOD(UninstallingMsiRemovesInstallerMsix)
    {
        UninstallMsi();
        VERIFY_IS_FALSE(IsMsiPackageInstalled());
        VERIFY_IS_FALSE(IsMsixInstalled());

        InstallMsix();
        WaitForMsiPackageInstall();
        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_IS_TRUE(IsMsixInstalled());
        VERIFY_IS_TRUE(IsMsixInstallerInstalled());

        ValidatePackageInstalledProperly();
    }

    TEST_METHOD(InstallingMsiInstallsGluePackage)
    {
        // Remove the MSI package
        UninstallMsi();
        VERIFY_IS_FALSE(IsMsiPackageInstalled());
        VERIFY_IS_FALSE(IsMsixInstalled());

        // Installing it again and validate that the glue package was added
        InstallMsi();
        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_IS_TRUE(IsMsixInstalled());
        VERIFY_IS_FALSE(IsMsixInstallerInstalled());
        ValidatePackageInstalledProperly();

        // Validate that removing it removes the glue package
        UninstallMsi();
        VERIFY_IS_FALSE(IsMsiPackageInstalled());
        VERIFY_IS_FALSE(IsMsixInstalled());

        // Validate that installing the installer gets the MSI installed properly again
        InstallMsix();
        WaitForMsiPackageInstall();
        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_IS_TRUE(IsMsixInstalled());
        VERIFY_IS_TRUE(IsMsixInstallerInstalled());
        ValidatePackageInstalledProperly();
    }

    TEST_METHOD(UpgradeInstallsTheMsiPackage)
    {
        // Remove the MSIX package
        UninstallMsix();
        VERIFY_IS_FALSE(IsMsixInstalled());

        // Validate that upgrading the MSI installs the MSIX again
        InstallMsi();
        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_IS_TRUE(IsMsixInstalled());
        VERIFY_IS_FALSE(IsMsixInstallerInstalled());
        ValidatePackageInstalledProperly();
    }

    TEST_METHOD(MsixInstallerUpgrades)
    {
        // Remove the MSIX package
        UninstallMsix();
        VERIFY_IS_FALSE(IsMsixInstalled());

        // Remove the MSI package
        UninstallMsi();
        VERIFY_IS_FALSE(IsMsiPackageInstalled());
        VERIFY_IS_FALSE(IsMsixInstalled());

        RegistryKeyChange<std::wstring> change(
            HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss\\MSI", L"Version", L"1.0.0");

        DeleteProductCode();
        VERIFY_IS_TRUE(GetMsiProductCode().empty());

        // Validate that upgrading the MSIX upgrades the MSI
        InstallMsix();
        WaitForMsiPackageInstall();
        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_IS_TRUE(IsMsixInstalled());
        VERIFY_IS_TRUE(IsMsixInstallerInstalled());

        // Validate that the version got upgraded
        const auto key = wsl::windows::common::registry::OpenLxssMachineKey();
        const auto versionValue = wsl::windows::common::registry::ReadString(key.get(), L"MSI", L"Version");

        VERIFY_ARE_EQUAL(versionValue, WIDEN(WSL_PACKAGE_VERSION));
    }

    TEST_METHOD(MsixInstallerInstallsWhileWslIsBusy)
    {
#ifdef WSL_OFFICIAL_BUILD
        LogSkipped("This test case requires a non-official build");
        return;
#else
        auto restore = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { InstallMsi(); });

        UninstallMsix();
        UninstallMsi();
        VERIFY_IS_FALSE(IsMsiPackageInstalled());
        VERIFY_IS_FALSE(IsMsixInstalled());

        RegistryKeyChange<std::wstring> busy(HKEY_LOCAL_MACHINE, c_configKey, L"InstallBusy", L"1");
        InstallMsix();
        ValidatePackageInstalledProperly();
        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_IS_TRUE(IsMsixInstalled());
        VERIFY_IS_TRUE(IsMsixInstallerInstalled());
        restore.release();
#endif
    }

    TEST_METHOD(MsixInstallerUpgradesWithLogFile)
    {
        // Remove the MSIX package
        UninstallMsix();
        VERIFY_IS_FALSE(IsMsixInstalled());

        // Remove the MSI package
        UninstallMsi();
        VERIFY_IS_FALSE(IsMsiPackageInstalled());
        VERIFY_IS_FALSE(IsMsixInstalled());

        RegistryKeyChange<std::wstring> version(
            HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss\\MSI", L"Version", L"1.0.0");

        auto logFilePath = std::filesystem::current_path() / "msi-install-logs.txt";

        RegistryKeyChange<std::wstring> logFile(
            HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss\\MSI", L"UpgradeLogFile", logFilePath.c_str());

        auto cleanup =
            wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&logFilePath]() { LOG_IF_WIN32_BOOL_FALSE(DeleteFile(logFilePath.c_str())); });

        DeleteProductCode();
        VERIFY_IS_TRUE(GetMsiProductCode().empty());

        // Validate that upgrading the MSIX upgrades the MSI
        InstallMsix();
        WaitForMsiPackageInstall();
        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_IS_TRUE(IsMsixInstalled());
        VERIFY_IS_TRUE(IsMsixInstallerInstalled());

        // Validate that the version got upgraded
        const auto key = wsl::windows::common::registry::OpenLxssMachineKey();
        const auto versionValue = wsl::windows::common::registry::ReadString(key.get(), L"MSI", L"Version");

        VERIFY_ARE_EQUAL(versionValue, WIDEN(WSL_PACKAGE_VERSION));

        // Validate that the log file exists and is not empty
        VERIFY_IS_TRUE(std::filesystem::exists(logFilePath));
        VERIFY_ARE_NOT_EQUAL(std::filesystem::file_size(logFilePath), 0);
    }

    TEST_METHOD(MsixInstallerDoesntDowngrade)
    {
        // Remove the MSIX package
        UninstallMsix();
        VERIFY_IS_FALSE(IsMsixInstalled());

        RegistryKeyChange<std::wstring> change(
            HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss\\MSI", L"Version", L"999.0.0");

        // Validate that upgrading the MSIX doesn't downgrade the MSI
        InstallMsix();
        WaitForInstallerServiceStop();
        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_IS_TRUE(IsMsixInstalled());
        VERIFY_IS_TRUE(IsMsixInstallerInstalled());

        // Validate that the version dit not get upgrade
        const auto key = wsl::windows::common::registry::OpenLxssMachineKey();
        const auto versionValue = wsl::windows::common::registry::ReadString(key.get(), L"MSI", L"Version");

        VERIFY_ARE_EQUAL(versionValue, L"999.0.0");
    }

    TEST_METHOD(MsixUpgradeManual)
    {
        // Registry key to disable auto upgrade on service start
        RegistryKeyChange<DWORD> change(
            HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss\\MSI", L"AutoUpgradeViaMsix", static_cast<DWORD>(0));

        // Remove the MSI package
        UninstallMsi();
        VERIFY_IS_FALSE(IsMsiPackageInstalled());
        VERIFY_IS_FALSE(IsMsixInstalled());

        // Install the installer MSIX
        InstallMsix();

        // Validate that calling wsl.exe triggers the install
        auto [output, warnings] = LxsstuLaunchWslAndCaptureOutput(L"echo ok");
        VERIFY_ARE_EQUAL(L"ok\n", output);
        VERIFY_ARE_EQUAL(L"WSL is finishing an upgrade...\r\n", warnings);

        ValidatePackageInstalledProperly();
    }

    TEST_METHOD(MsixUpgradeFails)
    {
        // Remove the MSI package
        UninstallMsi();
        VERIFY_IS_FALSE(IsMsiPackageInstalled());
        VERIFY_IS_FALSE(IsMsixInstalled());

        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { InstallMsi(); });

        // Open a handle to wsl.exe in the install directory which will cause the installation to fail.
        //
        // N.B. The file handle will be closed before the cleanup lambda runs.
        std::filesystem::create_directories(m_installedPath);
        wil::unique_hfile fileHandle(::CreateFileW(
            (m_installedPath / WSL_BINARY_NAME).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));

        // Install the installer MSIX
        InstallMsix();

        // Validate that calling wsl.exe triggers the install.
        auto [output, warnings] = LxsstuLaunchWslAndCaptureOutput(L"echo ok", -1, nulDevice.get());
        VERIFY_ARE_EQUAL(
            FormatErrorMessage(
                L"\r\nAnother application has exclusive access to the file 'C:\\Program Files\\WSL\\wsl.exe'.  Please shut "
                L"down all other applications, then click Retry.\r\nUpdate failed (exit code: 1603).",
                L"Wsl/CallMsi/Install/ERROR_INSTALL_FAILURE"),
            output);
    }

    TEST_METHOD(MsiRemoveExistingProductsScheduledInsideTransaction)
    {
        // Verify that RemoveExistingProducts is scheduled between InstallInitialize
        // and InstallFinalize in the MSI sequence table. This is the effect of
        // Schedule="afterInstallInitialize" on <MajorUpgrade> in package.wix.in.

        unique_msi_handle database;
        THROW_IF_WIN32_ERROR(MsiOpenDatabaseW(m_msiPath.c_str(), MSIDBOPEN_READONLY, &database));

        auto installInitialize = GetMsiSequenceNumber(database.get(), L"InstallInitialize");
        auto removeExistingProducts = GetMsiSequenceNumber(database.get(), L"RemoveExistingProducts");
        auto installFinalize = GetMsiSequenceNumber(database.get(), L"InstallFinalize");

        LogInfo("MSI sequence: InstallInitialize=%d, RemoveExistingProducts=%d, InstallFinalize=%d", installInitialize, removeExistingProducts, installFinalize);

        VERIFY_ARE_NOT_EQUAL(-1, installInitialize);
        VERIFY_ARE_NOT_EQUAL(-1, removeExistingProducts);
        VERIFY_ARE_NOT_EQUAL(-1, installFinalize);

        VERIFY_IS_GREATER_THAN(
            removeExistingProducts, installInitialize, L"RemoveExistingProducts must be after InstallInitialize");

        VERIFY_IS_LESS_THAN(removeExistingProducts, installFinalize, L"RemoveExistingProducts must precede InstallFinalize");
    }

    TEST_METHOD(MsiRunningInstanceGuardPrecedesShutdown)
    {
        unique_msi_handle database;
        THROW_IF_WIN32_ERROR(MsiOpenDatabaseW(m_msiPath.c_str(), MSIDBOPEN_READONLY, &database));

        const auto guard = GetMsiSequenceNumber(database.get(), L"CheckForRunningInstances");
        VERIFY_IS_GREATER_THAN(guard, 0);
        VERIFY_IS_LESS_THAN(guard, GetMsiSequenceNumber(database.get(), L"InstallValidate"));
        VERIFY_IS_LESS_THAN(guard, GetMsiSequenceNumber(database.get(), L"RemoveExistingProducts"));
        VERIFY_IS_LESS_THAN(guard, GetMsiSequenceNumber(database.get(), L"StopServices"));
    }

    TEST_METHOD(MsiDetectsWslCli)
    {
        using wsl::windows::common::install::IsExplicitInstallClient;

        const auto application = (m_installedPath / L"wsl.exe").wstring();
        wsl::windows::common::SubProcess process(application.c_str(), L"not-wsl.exe", CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT);
        const auto handle = process.Start();
        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
            THROW_IF_WIN32_BOOL_FALSE(TerminateProcess(handle.get(), 0));
            VERIFY_ARE_EQUAL(WAIT_OBJECT_0, WaitForSingleObject(handle.get(), 10000));
        });

        // Check that a process running wsl.exe is accepted, but not the current test process or invalid PIDs.
        const auto clientPid = std::to_wstring(GetProcessId(handle.get()));
        VERIFY_IS_TRUE(IsExplicitInstallClient(clientPid));
        VERIFY_IS_FALSE(IsExplicitInstallClient(std::to_wstring(GetCurrentProcessId())));
        const std::wstring invalidPids[] = {
            L"", L"0", L"-1", L"4294967296", clientPid + L"abc", L"+" + clientPid, L" " + clientPid, clientPid + L'\0'};
        for (const auto& invalidPid : invalidPids)
        {
            VERIFY_THROWS_SPECIFIC(IsExplicitInstallClient(invalidPid), wil::ResultException, [](const wil::ResultException& e) {
                return e.GetErrorCode() == E_INVALIDARG;
            });
        }

#ifndef WSL_OFFICIAL_BUILD
        // The currently running WSL process should not authorize an installation from this test host.
        RegistryKeyChange<std::wstring> busy(HKEY_LOCAL_MACHINE, c_configKey, L"InstallBusy", L"1");
        const auto previousProductCode = GetMsiProductCode();
        VERIFY_ARE_EQUAL(ERROR_INSTALL_FAILURE, RunDirectMsiInstall());
        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_ARE_EQUAL(previousProductCode, GetMsiProductCode());
        ValidatePackageInstalledProperly();
#endif
    }

    TEST_METHOD(MsiDetectsMsiexec)
    {
        std::wstring systemDirectory;
        THROW_IF_FAILED(wil::GetSystemDirectoryW(systemDirectory));
        const auto application = systemDirectory + L"\\msiexec.exe";
        wsl::windows::common::SubProcess process(application.c_str(), L"not-msiexec.exe", CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT);
        const auto handle = process.Start();
        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
            THROW_IF_WIN32_BOOL_FALSE(TerminateProcess(handle.get(), 0));
            VERIFY_ARE_EQUAL(WAIT_OBJECT_0, WaitForSingleObject(handle.get(), 10000));
        });

        VERIFY_IS_TRUE(wsl::windows::common::install::IsExplicitInstallClient(std::to_wstring(GetProcessId(handle.get()))));
    }

    TEST_METHOD(MsiClientUsesImageNotCommandLineName)
    {
        std::wstring systemDirectory;
        THROW_IF_FAILED(wil::GetSystemDirectoryW(systemDirectory));
        const auto application = systemDirectory + L"\\cmd.exe";
        for (const auto* commandLine : {L"wsl.exe --update", L"msiexec.exe /i wsl.msi"})
        {
            wsl::windows::common::SubProcess process(application.c_str(), commandLine, CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT);
            const auto handle = process.Start();
            auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
                THROW_IF_WIN32_BOOL_FALSE(TerminateProcess(handle.get(), 0));
                VERIFY_ARE_EQUAL(WAIT_OBJECT_0, WaitForSingleObject(handle.get(), 10000));
            });

            VERIFY_IS_FALSE(wsl::windows::common::install::IsExplicitInstallClient(std::to_wstring(GetProcessId(handle.get()))));
        }
    }

    TEST_METHOD(MsiRunningInstanceGuard)
    {
#ifdef WSL_OFFICIAL_BUILD
        LogSkipped("This test case requires a non-official build");
        return;
#else
        auto restore = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { InstallMsi(); });

        UninstallMsi();
        InstallGitHubRelease(L"2.0.2");

        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        const auto previousProductCode = GetMsiProductCode();
        const auto previousVersion = wsl::windows::common::registry::ReadString(m_lxssKey.get(), L"MSI", L"Version", L"");
        VERIFY_IS_FALSE(previousVersion.empty());

        // Installing with the MSI API should fail when WSL is busy
        RegistryKeyChange<std::wstring> busy(HKEY_LOCAL_MACHINE, c_configKey, L"InstallBusy", L"1");
        VERIFY_ARE_EQUAL(ERROR_INSTALL_FAILURE, RunDirectMsiInstall());
        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_ARE_EQUAL(previousProductCode, GetMsiProductCode());
        ValidateInstalledVersion(previousVersion.c_str());
        VERIFY_ARE_EQUAL(previousVersion, wsl::windows::common::registry::ReadString(m_lxssKey.get(), L"MSI", L"Version", L""));

        // Installing with msiexec should succeed even if WSL is busy
        PrepareForMsiOperation();
        CallMsiExec(std::format(L"/qn /norestart /i \"{}\" /L*V \"{}\"", m_msiPath, GenerateMsiLogPath()));
        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_ARE_NOT_EQUAL(previousProductCode, GetMsiProductCode());
        ValidatePackageInstalledProperly();
        restore.release();
#endif
    }

    TEST_METHOD(MsiRunningInstanceGuardCanBeSkipped)
    {
#ifdef WSL_OFFICIAL_BUILD
        LogSkipped("This test case requires a non-official build");
        return;
#else
        RegistryKeyChange<std::wstring> busy(HKEY_LOCAL_MACHINE, c_configKey, L"InstallBusy", L"1");
        const auto previousProductCode = GetMsiProductCode();
        VERIFY_ARE_EQUAL(ERROR_INSTALL_FAILURE, RunDirectMsiInstall(L"SKIPBUSYCHECK=0"));

        const auto exitCode = RunDirectMsiInstall(L"SKIPBUSYCHECK=1");
        VERIFY_IS_TRUE(exitCode == ERROR_SUCCESS || exitCode == ERROR_SUCCESS_REBOOT_REQUIRED);
        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_ARE_EQUAL(previousProductCode, GetMsiProductCode());
        ValidatePackageInstalledProperly();
#endif
    }

    TEST_METHOD(MsiRunningInstanceGuardAllowsIdleAndUnknown)
    {
#ifdef WSL_OFFICIAL_BUILD
        LogSkipped("This test case requires a non-official build");
        return;
#else
        const auto previousProductCode = GetMsiProductCode();
        for (const auto* busy : {L"0", L"error"})
        {
            // Direct installation should proceed when WSL is not busy, or we fail to determine if it is busy.
            RegistryKeyChange<std::wstring> change(HKEY_LOCAL_MACHINE, c_configKey, L"InstallBusy", busy);
            const auto exitCode = RunDirectMsiInstall();
            VERIFY_IS_TRUE(exitCode == ERROR_SUCCESS || exitCode == ERROR_SUCCESS_REBOOT_REQUIRED);
            VERIFY_IS_TRUE(IsMsiPackageInstalled());
            VERIFY_ARE_EQUAL(previousProductCode, GetMsiProductCode());
            ValidatePackageInstalledProperly();
        }
#endif
    }

    TEST_METHOD(MsiRunningInstanceGuardAllowsUninstall)
    {
#ifdef WSL_OFFICIAL_BUILD
        LogSkipped("This test case requires a non-official build");
        return;
#else
        auto restore = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { InstallMsi(); });

        RegistryKeyChange<std::wstring> busy(HKEY_LOCAL_MACHINE, c_configKey, L"InstallBusy", L"1");
        const auto exitCode = RunDirectMsiInstall(L"REMOVE=ALL");
        VERIFY_IS_TRUE(exitCode == ERROR_SUCCESS || exitCode == ERROR_SUCCESS_REBOOT_REQUIRED);
        VERIFY_IS_FALSE(IsMsiPackageInstalled());
#endif
    }

    TEST_METHOD(MsiRunningInstanceGuardWithLiveWorkload)
    {
        WslShutdown();
        auto shutdownOnExit = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, []() {
            WslShutdown();
            VerifyServiceBecomesIdle();
        });
        VerifyServiceBecomesIdle();

        auto [inputRead, inputWrite] = CreateSubprocessPipe(true, false);
        auto [outputRead, outputWrite] = wsl::windows::common::wslutil::OpenAnonymousPipe(0, true, false);
        wsl::windows::common::helpers::SetHandleInheritable(outputWrite.get());
        auto commandLine = LxssGenerateWslCommandLine(L"-e /bin/sh -c \"printf ready; read reply && printf survived\"");
        const auto process = LxsstuStartProcess(commandLine.data(), inputRead.get(), outputWrite.get(), nullptr);
        inputRead.reset();
        outputWrite.reset();
        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
            inputWrite.reset();
            VERIFY_ARE_EQUAL(WAIT_OBJECT_0, WaitForSingleObject(process.get(), 10000));
        });

        PartialHandleRead output{outputRead.get()};
        output.ExpectConsume("ready");
        const auto previousProductCode = GetMsiProductCode();
        const auto exitCode = RunDirectMsiInstall();
        VERIFY_ARE_EQUAL(ERROR_INSTALL_FAILURE, exitCode);
        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_ARE_EQUAL(previousProductCode, GetMsiProductCode());
        ValidatePackageInstalledProperly();

        // Require a reply from the original Linux process, not just a newly started WSL instance.
        DWORD bytesWritten{};
        VERIFY_IS_TRUE(WriteFile(inputWrite.get(), "\n", 1, &bytesWritten, nullptr));
        VERIFY_ARE_EQUAL(1u, bytesWritten);
        output.ExpectConsume("survived");
        VERIFY_ARE_EQUAL(0u, wsl::windows::common::SubProcess::GetExitCode(process.get(), 10000));
    }

    TAEF_BEGIN_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE(MsiRunningInstanceGuardWithLiveWslcSession)
    TEST_METHOD_PROPERTY(L"Ignore[not(@Version=2)]", L"true")
    TEST_METHOD_PROPERTY(L"TestCategory", L"WSLC")
    TAEF_END_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE()
    TEST_METHOD(MsiRunningInstanceGuardWithLiveWslcSession)
    {
        RestartWslService();
        auto shutdownOnExit = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, []() {
            RestartWslService();
            VerifyServiceBecomesIdle();
        });

        wil::com_ptr<IWSLCSessionManager> manager;
        VERIFY_SUCCEEDED(CoCreateInstance(__uuidof(WSLCSessionManager), nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&manager)));
        wsl::windows::common::security::ConfigureForCOMImpersonation(manager.get());
        VerifyServiceBecomesIdle();

        WSLCSessionSettings settings{};
        settings.DisplayName = L"wsl-installer-test";
        settings.CpuCount = 1;
        settings.MemoryMb = 2048;
        settings.BootTimeoutMs = 30 * 1000;

        wil::com_ptr<IWSLCSession> session;
        VERIFY_SUCCEEDED(manager->CreateSession(&settings, WSLCSessionFlagsNone, nullptr, &session));
        wsl::windows::common::security::ConfigureForCOMImpersonation(session.get());
        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { VERIFY_SUCCEEDED(session->Terminate()); });

        auto process = WSLCProcessLauncher("/bin/sleep", {"/bin/sleep", "600"}).Launch(*session);
        VERIFY_IS_TRUE(wsl::windows::common::install::IsServiceBusy());
        const auto previousProductCode = GetMsiProductCode();
        VERIFY_ARE_EQUAL(ERROR_INSTALL_FAILURE, RunDirectMsiInstall());
        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_ARE_EQUAL(previousProductCode, GetMsiProductCode());

        WSLCSessionState state{};
        VERIFY_SUCCEEDED(session->GetState(&state));
        VERIFY_ARE_EQUAL(WSLCSessionStateRunning, state);
        VERIFY_ARE_EQUAL(WslcProcessStateRunning, process.State());
    }

    TEST_METHOD(MsiUpgradeFailureRestoresFiles)
    {
#ifdef WSL_OFFICIAL_BUILD
        WEX::Logging::Log::Comment(L"TestSkipped: This test case requires the test-only WslTestForceInstallFailure CA");
        return;
#else
        // End-to-end rollback test: install an older version, then attempt a major
        // upgrade that fails inside the transaction. Verify the old version's files
        // are restored by MSI rollback.

        UninstallMsi();
        InstallGitHubRelease(L"2.0.2");

        auto restore = wil::scope_exit([this]() { InstallMsi(); });

        VERIFY_IS_TRUE(IsMsiPackageInstalled());

        const auto wslExe = m_installedPath / L"wsl.exe";
        const auto wslService = m_installedPath / L"wslservice.exe";
        const auto systemVhd = m_installedPath / L"system.vhd";

        VERIFY_IS_TRUE(std::filesystem::exists(wslExe), L"wsl.exe must exist before upgrade");
        VERIFY_IS_TRUE(std::filesystem::exists(wslService), L"wslservice.exe must exist before upgrade");
        VERIFY_IS_TRUE(std::filesystem::exists(systemVhd), L"system.vhd must exist before upgrade");

        // Attempt a major upgrade forced to fail after RemoveExistingProducts.
        PrepareForMsiOperation();
        auto msiArgs = std::format(
            L"/qn /norestart /i \"{}\" WSL_TEST_FORCE_INSTALL_FAILURE=1 SKIPVALIDATION=1 "
            L"/L*V \"{}\"",
            m_msiPath,
            GenerateMsiLogPath());
        auto exitCode = RunMsiExec(msiArgs);

        VERIFY_ARE_NOT_EQUAL(0L, exitCode, L"Upgrade should have failed due to forced failure CA");

        // Verify rollback restored the previous installation
        VERIFY_IS_TRUE(IsMsiPackageInstalled(), L"MSI package must still be installed after rollback");
        VERIFY_IS_TRUE(std::filesystem::exists(wslExe), L"wsl.exe must be restored after rollback");
        VERIFY_IS_TRUE(std::filesystem::exists(wslService), L"wslservice.exe must be restored after rollback");
        VERIFY_IS_TRUE(std::filesystem::exists(systemVhd), L"system.vhd must be restored after rollback");
        ValidateInstalledVersion(L"2.0.2");
#endif
    }

    TEST_METHOD(WslUpdateNoNewVersion)
    {
        constexpr auto endpoint = L"http://127.0.0.1:12345/";
        RegistryKeyChange<std::wstring> change(
            HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss", wsl::windows::common::wslutil::c_githubUrlOverrideRegistryValue, endpoint);

        constexpr auto GitHubApiResponse =
            LR"({
                    \"name\": \"1.0.0\",
                    \"created_at\": \"2023-06-14T16:56:30Z\",
                    \"assets\": [
                        {
                            \"url\": \"https://api.github.com/repos/microsoft/WSL/releases/assets/112754644\",
                            \"id\": 112754644,
                            \"name\": \"Microsoft.WSL_1.0.0.0_x64_ARM64.msixbundle\"
                        }
                     ]
                 })";

        UniqueWebServer server(endpoint, GitHubApiResponse);

        auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"--update");
        VERIFY_ARE_EQUAL(
            out, L"Checking for updates.\r\nThe most recent version of Windows Subsystem for Linux is already installed.\r\n");
    }

    TEST_METHOD(WslUpdateGitHubRateLimited)
    {
        constexpr auto endpoint = L"http://127.0.0.1:12345/";
        constexpr auto assetEndpoint = L"http://127.0.0.1:12346/";
        RegistryKeyChange<std::wstring> change(
            HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss", wsl::windows::common::wslutil::c_githubUrlOverrideRegistryValue, endpoint);

        auto verifyRateLimited = [](UINT statusCode, bool expectAssetDownload) {
            // --pre-release does not fall back to Windows Update, so the rate limit error is reported.
            auto [out, _] = LxsstuLaunchWslAndCaptureOutput(L"--update --pre-release", -1);

            const auto context = std::format(L"statusCode: {}, output: {}", statusCode, out);
            if (expectAssetDownload)
            {
                VERIFY_IS_TRUE(
                    out.find(L"Updating Windows Subsystem for Linux to version: 999.0.0.") != std::wstring::npos, context.c_str());
            }
            VERIFY_IS_TRUE(out.find(L"The GitHub API rate limit was reached. Try again later.") != std::wstring::npos, context.c_str());
            VERIFY_IS_TRUE(out.find(L"WSL_E_GITHUB_RATE_LIMITED") != std::wstring::npos, context.c_str());
        };

        for (const auto statusCode : {403u, 429u})
        {
            UniqueWebServer server(endpoint, L"{}", statusCode);
            verifyRateLimited(statusCode, false);
        }

        constexpr auto GitHubApiResponse =
            LR"([{
                    \"name\": \"999.0.0\",
                    \"created_at\": \"2023-06-14T16:56:30Z\",
                    \"assets\": [
                        {
                            \"url\": \"http://127.0.0.1:12346/wsl.999.0.0.0.x64.msi\",
                            \"id\": 1,
                            \"name\": \"wsl.999.0.0.0.x64.msi\"
                        },
                        {
                            \"url\": \"http://127.0.0.1:12346/wsl.999.0.0.0.arm64.msi\",
                            \"id\": 2,
                            \"name\": \"wsl.999.0.0.0.arm64.msi\"
                        }
                     ]
                 }])";

        UniqueWebServer apiServer(endpoint, GitHubApiResponse);
        for (const auto statusCode : {403u, 429u})
        {
            UniqueWebServer assetServer(assetEndpoint, L"{}", statusCode);
            verifyRateLimited(statusCode, true);
        }
    }

    TEST_METHOD(InstallRemovesStaleComRegistration)
    {
        constexpr auto clsid = L"{A9B7A1B9-0671-405C-95F1-E0612CB4CE7E}";

        // Remove the MSI package
        UninstallMsi();
        VERIFY_IS_FALSE(IsMsiPackageInstalled());
        VERIFY_IS_FALSE(IsMsixInstalled());

        // Emulate a leaked packaged COM registration
        auto packagedComClassIndex{wsl::windows::common::registry::OpenKey(
            HKEY_LOCAL_MACHINE, L"SOFTWARE\\Classes\\PackagedCom\\ClassIndex", KEY_CREATE_SUB_KEY | KEY_READ)};

        auto keyExists = [&packagedComClassIndex]() {
            wil::unique_hkey subKey;

            const auto result = RegOpenKeyEx(packagedComClassIndex.get(), clsid, 0, KEY_READ, &subKey);

            return result == NO_ERROR;
        };

        wsl::windows::common::registry::CreateKey(packagedComClassIndex.get(), clsid);

        VERIFY_IS_TRUE(keyExists());

        // Install the package and validate that the registry key was removed.
        InstallMsi();
        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_IS_TRUE(IsMsixInstalled());
        VERIFY_IS_FALSE(IsMsixInstallerInstalled());

        VERIFY_IS_FALSE(keyExists());
        ValidatePackageInstalledProperly();
    }

    TEST_METHOD(InstallRemovesStaleServiceRegistration)
    {
        // Remove the MSI package.
        UninstallMsi();
        VERIFY_IS_FALSE(IsMsiPackageInstalled());
        VERIFY_IS_FALSE(IsMsixInstalled());

        // Emulate a leaked packaged service registration.
        const wil::unique_schandle manager{OpenSCManager(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE)};

        wil::unique_schandle service{CreateService(
            manager.get(),
            L"wslservice",
            L"WSL test service",
            GENERIC_ALL,
            SERVICE_WIN32_OWN_PROCESS,
            SERVICE_DISABLED,
            SERVICE_ERROR_IGNORE,
            L"C:\\windows\\system32\\cmd.exe",
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            nullptr)};

        service.reset();

        wil::unique_hkey key = wsl::windows::common::registry::OpenKey(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services", KEY_WRITE);
        THROW_LAST_ERROR_IF(!key);

        wsl::windows::common::registry::WriteString(key.get(), L"wslservice", L"AppUserModelId", L"Dummy");
        key.reset();

        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
            service.reset(OpenService(manager.get(), L"wslservice", DELETE));
            THROW_LAST_ERROR_IF(!service);

            LOG_IF_WIN32_BOOL_FALSE(DeleteService(service.get()));
        });

        // Install the MSI package. It should delete the wslservice.
        InstallMsi();
        cleanup.release();

        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_IS_TRUE(IsMsixInstalled());

        ValidatePackageInstalledProperly();

        // Validate that the AppUserModelId registry value is gone.
        VERIFY_ARE_EQUAL(wsl::windows::common::registry::ReadString(key.get(), L"wslservice", L"AppUserModelId", L""), L"");
    }

    TEST_METHOD(InstallSetsLspRegistration)
    {
        auto installPath = wsl::windows::common::wslutil::GetMsiPackagePath();
        VERIFY_IS_TRUE(installPath.has_value());

        // Remove the MSI package.
        UninstallMsi();
        VERIFY_IS_FALSE(IsMsiPackageInstalled());
        VERIFY_IS_FALSE(IsMsixInstalled());

        // Validate that LSP flags are not set
        auto getLspFlags = [&installPath](const auto* path) -> std::optional<DWORD> {
            DWORD flags{};
            INT error{};

            if (WSCGetApplicationCategory(path, static_cast<DWORD>(wcslen(path)), nullptr, 0, &flags, &error) == SOCKET_ERROR)
            {
                if (error != WSASERVICE_NOT_FOUND)
                {
                    LogError("WSCGetApplicationCategory failed for: %ls, error: %i", path, error);
                }

                return {};
            }

            return flags;
        };

        const std::vector<LPCWSTR> executables = {
            L"wsl.exe",
            L"wslhost.exe",
            L"wslrelay.exe",
            L"wslg.exe",
            L"wslservice.exe",
            L"wslc.exe",
            L"container.exe",
            L"wslcsession.exe"};

        for (const auto& e : executables)
        {
            auto fullPath = installPath.value() + e;
            VERIFY_ARE_EQUAL(getLspFlags(fullPath.c_str()).value_or(0), 0);
        }

        // Install the package
        InstallMsi();

        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_IS_TRUE(IsMsixInstalled());
        ValidatePackageInstalledProperly();

        // Validate that the LSP flags were correctly set
        for (const auto& e : executables)
        {
            auto fullPath = installPath.value() + e;
            VERIFY_ARE_EQUAL(getLspFlags(fullPath.c_str()).value_or(0), LSP_SYSTEM);
        }
    }

    TEST_METHOD(InstallClearsExplorerState)
    {
        constexpr auto valueName = L"Attributes";

        // Put the explorer in a state where the WSL shortcut is hidden.

        const auto key = wsl::windows::common::registry::CreateKey(
            HKEY_CURRENT_USER,
            LR"(Software\Microsoft\Windows\CurrentVersion\Explorer\CLSID\{B2B4A4D1-2754-4140-A2EB-9A76D9D7CDC6}\ShellFolder)",
            KEY_READ | KEY_WRITE);

        wsl::windows::common::registry::WriteDword(key.get(), nullptr, valueName, SFGAO_NONENUMERATED);

        // Install the package
        InstallMsi();

        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_IS_TRUE(IsMsixInstalled());
        ValidatePackageInstalledProperly();

        // Validate that the installer removed the problematic flag

        VERIFY_ARE_EQUAL(wsl::windows::common::registry::ReadDword(key.get(), nullptr, valueName, 0), 0);
    }

    TEST_METHOD(InstallUnprotectsKeys)
    {
        const auto installPath = wsl::windows::common::wslutil::GetMsiPackagePath();
        VERIFY_IS_TRUE(installPath.has_value());

        constexpr auto keyPath = LR"(SOFTWARE\Microsoft\Windows\CurrentVersion\Explorer\IdListAliasTranslations\WSL)";

        // Create a protected key that the installer will write to
        {
            auto [localAdministratorsSid, adminSidBuffer] =
                wsl::windows::common::security::CreateSid(SECURITY_NT_AUTHORITY, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS);

            EXPLICIT_ACCESS aces[2];
            aces[0].grfAccessMode = SET_ACCESS;
            aces[0].grfAccessPermissions = KEY_READ;
            aces[0].grfInheritance = NO_INHERITANCE;
            BuildTrusteeWithSid(&aces[0].Trustee, localAdministratorsSid);

            aces[1].grfAccessMode = GRANT_ACCESS;
            aces[1].grfAccessPermissions = KEY_ALL_ACCESS;
            aces[1].grfInheritance = NO_INHERITANCE;
            std::wstring trustedInstaller = L"NT Service\\TrustedInstaller";
            BuildTrusteeWithName(&aces[1].Trustee, trustedInstaller.data());

            wsl::windows::common::security::unique_acl newAcl{};
            THROW_IF_WIN32_ERROR(SetEntriesInAcl(2, aces, nullptr, &newAcl));

            SECURITY_DESCRIPTOR newDescriptor{};
            THROW_IF_WIN32_BOOL_FALSE(InitializeSecurityDescriptor(&newDescriptor, SECURITY_DESCRIPTOR_REVISION));
            THROW_IF_WIN32_BOOL_FALSE(SetSecurityDescriptorDacl(&newDescriptor, true, newAcl.get(), false));

            auto restore = wsl::windows::common::security::AcquirePrivileges({SE_BACKUP_NAME, SE_RESTORE_NAME});

            const auto key =
                wsl::windows::common::registry::CreateKey(HKEY_LOCAL_MACHINE, keyPath, KEY_ALL_ACCESS, nullptr, REG_OPTION_BACKUP_RESTORE);
            THROW_IF_WIN32_ERROR(RegSetKeySecurity(key.get(), DACL_SECURITY_INFORMATION, &newDescriptor));
        }

        VERIFY_IS_TRUE(SfcIsKeyProtected(HKEY_LOCAL_MACHINE, keyPath, KEY_WOW64_64KEY));

        // Install the package
        InstallMsi();

        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_IS_TRUE(IsMsixInstalled());
        ValidatePackageInstalledProperly();

        // Verify that key was unprotected.
        VERIFY_IS_FALSE(SfcIsKeyProtected(HKEY_LOCAL_MACHINE, keyPath, KEY_WOW64_64KEY));
    }

    void ValidateDcatRegistration()
    {
        const auto versionValue =
            wsl::windows::common::registry::ReadString(HKEY_LOCAL_MACHINE, WIDEN(DCAT_REGISTRATION_KEY), L"Version");
        VERIFY_ARE_EQUAL(versionValue, WIDEN(WSL_PACKAGE_VERSION));
    }

    TEST_METHOD(InstallerRegistersWithDcat)
    {
        // Uninstalling should remove the registration
        UninstallMsi();
        VERIFY_IS_FALSE(IsMsiPackageInstalled());
        VERIFY_IS_FALSE(IsMsixInstalled());

        VERIFY_ARE_EQUAL(
            wsl::windows::common::registry::OpenKeyNoThrow(HKEY_LOCAL_MACHINE, WIDEN(DCAT_REGISTRATION_KEY), KEY_READ).second,
            HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND));

        // Installing should add the registration
        InstallMsi();
        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_IS_TRUE(IsMsixInstalled());

        ValidateDcatRegistration();
    }

    TEST_METHOD(ServiceRemediatesDcatRegistration)
    {
        // Starting the service should create the registration if it is missing
        StopWslService();
        VERIFY_ARE_EQUAL(wsl::windows::common::registry::DeleteKey(HKEY_LOCAL_MACHINE, WIDEN(DCAT_REGISTRATION_KEY)), true);
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"--list"), 0);
        ValidateDcatRegistration();

        // Starting the service should fix the registration if needed
        StopWslService();
        wsl::windows::common::registry::WriteString(HKEY_LOCAL_MACHINE, WIDEN(DCAT_REGISTRATION_KEY), L"Version", L"1.0.0");
        VERIFY_ARE_EQUAL(LxsstuLaunchWsl(L"--list"), 0);
        ValidateDcatRegistration();
    }

    void CallWslUpdateViaMsi()
    {

#ifdef WSL_DEV_THIN_MSI_PACKAGE

        LogSkipped("This test case cannot run with a thin MSI package");
        return;

#endif

        constexpr auto endpoint = L"http://127.0.0.1:12345/";
        RegistryKeyChange<std::wstring> change(
            HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss", wsl::windows::common::wslutil::c_githubUrlOverrideRegistryValue, endpoint);

        constexpr auto GitHubApiResponse =
            LR"({
                    \"name\": \"999.0.0\",
                    \"created_at\": \"2023-06-14T16:56:30Z\",
                    \"assets\": [
                        {
                            \"url\": \"http://127.0.0.1:12346/wsl.testpackage.x64.msi\",
                            \"id\": 0,
                            \"name\": \"wsl.testpackage.x64.msi\"
                        }
                     ]
                 })";

        UniqueWebServer apiServer(endpoint, GitHubApiResponse);
        UniqueWebServer fileServer(L"http://127.0.0.1:12346/", std::filesystem::path(m_msiPath));

        // DeleteProductCode();
        // TODO: It would be good to remove something to validate that the MSI actually gets installed,
        // but this doesn't work during the tests because the ProductCode is the same so the components
        // don't actually get reinstalled and we can't use REINSTALLMODE because this would skip component removal
        // during upgrade.

        // The MSI upgrade can send a ctrl-c to wsl.exe, so create a new console so the test process doesn't receive the ctrl-c.
        const auto commandLine = LxssGenerateWslCommandLine(L"--update");
        wsl::windows::common::SubProcess process(nullptr, commandLine.data(), CREATE_NEW_CONSOLE);
        process.SetShowWindow(SW_HIDE);
        LogInfo("wsl --update exited with: %lu", process.Run());

        // wsl --update isn't synchronous since wsl.exe will be killed during the installation.
        WaitForMsiPackageInstall();

        ValidatePackageInstalledProperly();
        VERIFY_IS_TRUE(IsMsixInstalled());
        VERIFY_IS_TRUE(!GetMsiProductCode().empty());
    }

    TEST_METHOD(WslUpdateViaMsi)
    {
        CallWslUpdateViaMsi();
    }

    TEST_METHOD(WslUpdateViaMsix)
    {
        constexpr auto endpoint = L"http://127.0.0.1:12345/";
        RegistryKeyChange<std::wstring> change(
            HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss", wsl::windows::common::wslutil::c_githubUrlOverrideRegistryValue, endpoint);

        constexpr auto GitHubApiResponse =
            LR"({
                    \"name\": \"999.0.0\",
                    \"created_at\": \"2023-06-14T16:56:30Z\",
                    \"assets\": [
                        {
                            \"url\": \"http://127.0.0.1:12346/wsl.testpackage.msixbundle\",
                            \"id\": 0,
                            \"name\": \"wsl.testpackage.x64.msixbundle\"
                        }
                     ]
                 })";

        UniqueWebServer apiServer(endpoint, GitHubApiResponse);
        UniqueWebServer fileServer(L"http://127.0.0.1:12346/", std::filesystem::path(m_msixPackagePath));

        UninstallMsix();
        VERIFY_IS_FALSE(IsMsixInstalled());

        const auto installLocation = wsl::windows::common::wslutil::GetMsiPackagePath();
        VERIFY_IS_TRUE(installLocation.has_value());
        auto cmd = installLocation.value() + L"\\wsl.exe --update";
        LxsstuRunCommand(cmd.data()); // Ignore the error code since wsl.exe will be killed by msiexec

        VERIFY_IS_TRUE(IsMsiPackageInstalled());
        VERIFY_IS_TRUE(IsMsixInstalled());
        VERIFY_IS_TRUE(IsMsixInstallerInstalled());
        ValidatePackageInstalledProperly();
    }

    static bool WslSettingsProtocolAssociationExists()
    {
        wil::com_ptr<IEnumAssocHandlers> enumAssocHandlers;
        if (FAILED(SHAssocEnumHandlersForProtocolByApplication(L"wsl-settings", IID_PPV_ARGS(&enumAssocHandlers))))
        {
            return false;
        }

        ULONG elementsReturned;
        wil::com_ptr<IAssocHandler> currentAssoc;
        while (SUCCEEDED(enumAssocHandlers->Next(1, &currentAssoc, &elementsReturned)))
        {
            wil::unique_cotaskmem_string name;
            if (FAILED(currentAssoc->GetName(&name)))
            {
                LogError("Failed to get association name, continuing...");
                continue;
            }

            if (::_wcsicmp(name.get(), L"WSL Settings") != 0)
            {
                return true;
            }
        }

        return false;
    }

    void VerifyWslSettingsProtocolAssociationExistsWithRetry()
    {
        VERIFY_NO_THROW(wsl::shared::retry::RetryWithTimeout<void>(
            [&]() { THROW_HR_IF(E_UNEXPECTED, !WslSettingsProtocolAssociationExists()); }, std::chrono::seconds(1), std::chrono::minutes(2)));
    }

    TEST_METHOD(WslValidateWslSettingsProtocol)
    {
        WSL_SETTINGS_TEST();

        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        VerifyWslSettingsProtocolAssociationExistsWithRetry();

        const auto applications = OpenKey(HKEY_LOCAL_MACHINE, L"Software\\RegisteredApplications", KEY_READ);
        const auto executable = std::format(L"\"{}\"", (m_installedPath / L"wslsettings\\wslsettings.exe").native());
        std::wstring appId;
        std::wstring associationsKey;
        std::wstring commandKey;
        for (const auto& [name, capabilities] : EnumStringValues(applications.get()))
        {
            associationsKey = capabilities + L"\\UrlAssociations";
            const auto progId = ReadOptionalString(HKEY_LOCAL_MACHINE, associationsKey.c_str(), L"wsl-settings");
            if (!progId)
            {
                continue;
            }

            commandKey = std::format(L"Software\\Classes\\{}\\shell\\open\\command", *progId);
            const auto command = ReadOptionalString(HKEY_LOCAL_MACHINE, commandKey.c_str(), nullptr);
            if (command && command->starts_with(executable))
            {
                appId = name;
                break;
            }
        }

        VERIFY_IS_FALSE(appId.empty());

        UninstallMsi();
        auto reinstall = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { InstallMsi(); });
        VERIFY_IS_FALSE(ReadOptionalString(applications.get(), nullptr, appId.c_str()).has_value());
        VERIFY_IS_FALSE(ReadOptionalString(HKEY_LOCAL_MACHINE, associationsKey.c_str(), L"wsl-settings").has_value());
        VERIFY_IS_FALSE(ReadOptionalString(HKEY_LOCAL_MACHINE, commandKey.c_str(), nullptr).has_value());

        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);

        wil::com_ptr<IEnumAssocHandlers> enumAssocHandlers;
        const HRESULT hr = SHAssocEnumHandlersForProtocolByApplication(L"wsl-settings", IID_PPV_ARGS(&enumAssocHandlers));
        if (FAILED(hr))
        {
            VERIFY_ARE_EQUAL(hr, HRESULT_FROM_WIN32(ERROR_NO_ASSOCIATION));
        }
        else
        {
            VERIFY_IS_FALSE(WslSettingsProtocolAssociationExists());
        }

        reinstall.reset();
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        VerifyWslSettingsProtocolAssociationExistsWithRetry();
    }

    TEST_METHOD(MsixUpgradeFailsWhenWindowsInstallerIsBusy)
    {
        RegistryKeyChange<DWORD> change(
            HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss\\MSI", L"AutoUpgradeViaMsix", static_cast<DWORD>(0));

        UninstallMsi();
        VERIFY_IS_FALSE(IsMsiPackageInstalled());
        VERIFY_IS_FALSE(IsMsixInstalled());

        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { InstallMsi(); });

        InstallMsix();

        // MsiBeginTransaction returns a transaction ID, not a closable MSI handle.
        // unique_msi_handle would call MsiCloseHandle, which can close an unrelated handle with the same value.
        // The rollback guard below ends the transaction via MsiEndTransaction.
        MSIHANDLE transactionId{};
        wil::unique_handle ownerChangedEvent;
        VERIFY_ARE_EQUAL(ERROR_SUCCESS, MsiBeginTransactionW(L"Installer contention test", 0, &transactionId, &ownerChangedEvent));
        auto rollback =
            wil::scope_exit_log(WI_DIAGNOSTICS_INFO, []() { LOG_IF_WIN32_ERROR(MsiEndTransaction(MSITRANSACTIONSTATE_ROLLBACK)); });

        auto [output, warnings] = LxsstuLaunchWslAndCaptureOutput(L"--install --no-distribution", -1, nulDevice.get());
        VERIFY_ARE_EQUAL(
            FormatErrorMessage(
                L"WSL installation is blocked because Windows Installer is busy. Wait for other software installations to "
                L"finish, then retry.",
                L"Wsl/CallMsi/Install/ERROR_INSTALL_ALREADY_RUNNING"),
            output);
        VERIFY_ARE_EQUAL(L"WSL is finishing an upgrade...\r\n", warnings);
        VERIFY_IS_FALSE(IsMsiPackageInstalled());
    }
};
