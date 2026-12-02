/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    Common.h

Abstract:

    This file contains common definitions used for testing.

--*/

#pragma once

#include <WexTestClass.h>
#include <LogController.h>
#include <future>
#include <vector>
#include <string>
#include <thread>
#include <stdio.h>
#include <stdlib.h>
#include "precomp.h"
#include "lxsstest.h"
#include "wslutil.h"
#include "WslCoreConfig.h"

using namespace std::chrono_literals;

//
// N.B. This is also defined in 'lxtcommon.h' & 'lxsetup.ps1'. Update those
//      files too, if the distro name changes here.
//
#define LXSS_DISTRO_NAME_TEST "test_distro"
#define LXSS_DISTRO_NAME_TEST_L WIDEN(LXSS_DISTRO_NAME_TEST)

#define LXSST_TESTS_INSTALL_COMMAND_LINE L"/bin/bash -c 'cd /data/test; ./build_tests.sh'"

//
// Test method declaration macros that tag tests with TAEF metadata for version-based selection.
// If the test version doesn't match the version passed to te.exe, the test is ignored.
//
#define WSL1_TEST_METHOD(_name) \
    TAEF_BEGIN_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE(_name) \
    TEST_METHOD_PROPERTY(L"Ignore[not(@Version=1)]", L"true") \
    TAEF_END_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE() \
    TEST_METHOD(_name)

#define WSL2_TEST_METHOD(_name) \
    TAEF_BEGIN_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE(_name) \
    TEST_METHOD_PROPERTY(L"Ignore[not(@Version=2)]", L"true") \
    TAEF_END_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE() \
    TEST_METHOD(_name)

#define OPENVMM_UNSUPPORTED_WSL2_TEST_METHOD(_name) \
    TAEF_BEGIN_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE(_name) \
    TEST_METHOD_PROPERTY(L"Ignore[not(@Version=2)]", L"true") \
    TEST_METHOD_PROPERTY(L"Ignore[@OpenVmm=1]", L"true") \
    TAEF_END_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE() \
    TEST_METHOD(_name)

#define WSLC_TEST_METHOD(_name) \
    TAEF_BEGIN_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE(_name) \
    TEST_METHOD_PROPERTY(L"Ignore[not(@Version=2)]", L"true") \
    TAEF_END_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE() \
    TEST_METHOD(_name)

// WSLC tests that need a feature that WSLC on OpenVMM doesn't support (NAT networking, GPU support, Plan 9 shares or
// aggregate virtio-fs devices), or that inspect HCS-specific state.
#define OPENVMM_UNSUPPORTED_WSLC_TEST_METHOD(_name) \
    TAEF_BEGIN_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE(_name) \
    TEST_METHOD_PROPERTY(L"Ignore[not(@Version=2)]", L"true") \
    TEST_METHOD_PROPERTY(L"Ignore[@OpenVmm=1]", L"true") \
    TAEF_END_TEST_METHOD_PROPERTIES_IN_CLASS_SCOPE() \
    TEST_METHOD(_name)

// macro for skipping tests that are currently failing due to not yet being fully implemented
#define SKIP_TEST_NOT_IMPL() \
    { \
        LogSkipped("This test is skipped; not yet fully implemented"); \
        return; \
    }

#define WINDOWS_11_TEST_ONLY() \
    if (!wsl::windows::common::helpers::IsWindows11OrAbove()) \
    { \
        LogSkipped("This test is only applicable to Windows 11 and above"); \
        return; \
    }

#define WSL_TEST_VERSION_REQUIRED(_version) \
    if (wsl::windows::common::helpers::GetWindowsVersion().BuildNumber < _version) \
    { \
        LogSkipped("This test requires Windows version %u or later", _version); \
        return; \
    }

#define WINHTTP_PROXY_TEST_ONLY() \
    { \
        if (!TryLoadWinhttpProxyMethods()) \
        { \
            LogSkipped("Winhttp proxy APIs not present on this OS. Skipping test..."); \
            return; \
        } \
    }

#define SKIP_TEST_ARM64() \
    { \
        if constexpr (wsl::shared::Arm64) \
        { \
            LogSkipped("This test is skipped for ARM64"); \
            return; \
        } \
    }

#define SKIP_TEST_SERVER() \
    { \
        if (IsWindowsServer()) \
        { \
            LogSkipped("This test is skipped on Windows Server SKUs"); \
            return; \
        } \
    }

#define SKIP_TEST_UNSTABLE() \
    { \
        LogSkipped("This test is skipped because it's unstable"); \
        return; \
    }

#define WSL_SETTINGS_TEST() \
    if constexpr (!WSL_BUILD_WSL_SETTINGS) \
    { \
        LogSkipped("This test is skipped wslsettings wasn't built"); \
        return; \
    }

#define WSL_TEST_CLASS_PROPERTIES \
    TEST_CLASS_PROPERTY(L"BinaryUnderTest", L"LxssManager.dll") \
    TEST_CLASS_PROPERTY(L"BinaryUnderTest", L"LxssManagerProxyStub.dll") \
    TEST_CLASS_PROPERTY(L"BinaryUnderTest", L"wslclient.dll") \
    TEST_CLASS_PROPERTY(L"BinaryUnderTest", L"wslservice.exe") \
    TEST_CLASS_PROPERTY(L"BinaryUnderTest", L"WslServiceProxyStub.dll") \
    TEST_CLASS_PROPERTY(L"BinaryUnderTest", L"wslhost.exe") \
    TEST_CLASS_PROPERTY(L"BinaryUnderTest", L"wslrelay.exe") \
    TEST_CLASS_PROPERTY(L"BinaryUnderTest", L"wslconfig.exe") \
    TEST_CLASS_PROPERTY(L"BinaryUnderTest", L"wsl.exe") \
    TEST_CLASS_PROPERTY(L"BinaryUnderTest", L"wslg.exe") \
    TEST_CLASS_PROPERTY(L"BinaryUnderTest", L"msrdc.exe") \
    TEST_CLASS_PROPERTY(L"BinaryUnderTest", L"msal.wsl.proxy.exe") \
    TEST_CLASS_PROPERTY(L"BinaryUnderTest", L"wslcsession.exe")

#define WSL_TEST_CLASS(_name) \
    BEGIN_TEST_CLASS(_name) \
        WSL_TEST_CLASS_PROPERTIES \
    END_TEST_CLASS()

#define WSL_TEST_CLASS_WITH_PROPERTIES(_name, _properties) \
    BEGIN_TEST_CLASS(_name) \
        WSL_TEST_CLASS_PROPERTIES \
        _properties \
    END_TEST_CLASS()

#define OPENVMM_UNSUPPORTED_TEST_CLASS(_name) \
    BEGIN_TEST_CLASS(_name) \
        WSL_TEST_CLASS_PROPERTIES \
        TEST_CLASS_PROPERTY(L"Ignore[@OpenVmm=1]", L"true") \
    END_TEST_CLASS()

#define WSLC_TEST_CLASS(_name) \
    BEGIN_TEST_CLASS(_name) \
        WSL_TEST_CLASS_PROPERTIES \
        TEST_CLASS_PROPERTY(L"TestCategory", L"WSLC") \
    END_TEST_CLASS()

//
// Tests that drive the OpenVMM backend directly. These only run in the dedicated OpenVMM test pass,
// which uses an image with the Windows Hypervisor Platform enabled.
//
#define OPENVMM_TEST_CLASS(_name) \
    BEGIN_TEST_CLASS(_name) \
        WSL_TEST_CLASS_PROPERTIES \
        TEST_CLASS_PROPERTY(L"TestCategory", L"OpenVMM") \
    END_TEST_CLASS()

//
// Tests whose outcome cannot depend on which virtual machine backend is in use. These are excluded
// from the OpenVMM test pass, where re-running them would only duplicate the main WSL2 pass.
//
#define BACKEND_AGNOSTIC_TEST_CLASS(_name) \
    BEGIN_TEST_CLASS(_name) \
        WSL_TEST_CLASS_PROPERTIES \
        TEST_CLASS_PROPERTY(L"TestCategory", L"BackendAgnostic") \
    END_TEST_CLASS()

//
// RAII Wrapper that prevents the UVM from timing out
//
class WslKeepAlive
{
public:
    WslKeepAlive(HANDLE Token = nullptr, const std::wstring& DistroName = {});

    ~WslKeepAlive();

    WslKeepAlive(const WslKeepAlive&) = delete;
    WslKeepAlive(WslKeepAlive&&) = delete;
    const WslKeepAlive& operator=(WslKeepAlive&&) = delete;
    const WslKeepAlive& operator=(WslKeepAlive&) = delete;

    void Set();

    void Run();

    void Reset();

private:
    wil::unique_handle m_write;
    wil::unique_handle m_read;
    std::thread m_thread;
    std::optional<std::promise<void>> m_running;
    HANDLE m_token = nullptr;
    std::wstring m_distroName;
};

//
// RAII Wrapper for .wslconfig changes
//

class WslConfigChange
{
public:
    WslConfigChange(const std::wstring& Content);

    ~WslConfigChange();
    WslConfigChange(const WslConfigChange&) = delete;
    WslConfigChange(WslConfigChange&& other);
    const WslConfigChange& operator=(WslConfigChange&&) = delete;
    const WslConfigChange& operator=(WslConfigChange&) = delete;

    static std::wstring Update(const std::wstring& Content);

private:
    std::optional<std::wstring> m_originalContent;
};

//
// RAII wrapper for host file change.
//

class HostFileChange
{
public:
    HostFileChange(const std::filesystem::path& Path, const std::string& NewContent);

    ~HostFileChange();

    NON_COPYABLE(HostFileChange);
    NON_MOVABLE(HostFileChange);

    void Update(const std::string& NewContent) const;

private:
    std::filesystem::path m_path;
    std::optional<std::string> m_originalContent;
};

template <typename T>
class RegistryKeyChange
{
public:
    RegistryKeyChange(HKEY Hive, LPCWSTR Key, LPCWSTR Name, const T& Value) : m_hive(Hive), m_key(Key), m_value(Name)
    {
        m_originalValue = Get();

        Set(Value);
    }

    ~RegistryKeyChange()
    {
        if (m_key != nullptr)
        {
            auto key = wsl::windows::common::registry::CreateKey(m_hive, m_key, KEY_ALL_ACCESS);

            if (m_originalValue.has_value())
            {
                Set(m_originalValue.value());
            }
            else
            {
                wsl::windows::common::registry::DeleteKeyValue(key.get(), m_value.c_str());
            }
        }
    }

    wil::unique_hkey OpenKey()
    {
        return wsl::windows::common::registry::CreateKey(m_hive, m_key, KEY_ALL_ACCESS);
    }

    RegistryKeyChange(const RegistryKeyChange&) = delete;
    RegistryKeyChange(RegistryKeyChange&& other) noexcept :
        m_hive(other.m_hive), m_key(other.m_key), m_value(std::move(other.m_value)), m_originalValue(std::move(other.m_originalValue))
    {
        other.m_hive = nullptr;
        other.m_key = nullptr;
    }

    RegistryKeyChange& operator=(RegistryKeyChange&& other)
    {
        if (this != &other)
        {
            m_hive = std::move(other.m_hive);
            m_key = std::move(other.m_key);
            m_value = std::move(other.m_value);
            m_originalValue = std::move(other.m_originalValue);

            other.m_hive = nullptr;
            other.m_key = nullptr;
        }

        return *this;
    }

    const RegistryKeyChange& operator=(RegistryKeyChange&) = delete;

    void Set(const T& Value)
    {
        auto key = wsl::windows::common::registry::CreateKey(m_hive, m_key, KEY_ALL_ACCESS);

        if constexpr (std::is_same_v<std::remove_reference_t<T>, DWORD>)
        {
            wsl::windows::common::registry::WriteDword(key.get(), nullptr, m_value.c_str(), Value);
        }
        else if constexpr (std::is_same_v<std::remove_reference_t<T>, std::wstring>)
        {
            wsl::windows::common::registry::WriteString(key.get(), nullptr, m_value.c_str(), Value.c_str());
        }
        else
        {
            static_assert(sizeof(T) != sizeof(T));
        }
    }

    auto Get() const
    {

        auto key = wsl::windows::common::registry::CreateKey(m_hive, m_key, KEY_ALL_ACCESS);

        if constexpr (std::is_same_v<T, DWORD>)
        {
            DWORD Value = 0;
            DWORD Size = sizeof(Value);
            const auto Result = RegGetValueW(key.get(), nullptr, m_value.c_str(), RRF_RT_REG_DWORD, nullptr, &Value, &Size);
            if (Result == ERROR_SUCCESS)
            {
                WI_ASSERT(Size == sizeof(Value));
                return std::optional<DWORD>{Value};
            }
            else if ((Result == ERROR_PATH_NOT_FOUND) || (Result == ERROR_FILE_NOT_FOUND))
            {
                return std::optional<DWORD>{};
            }
            else
            {
                THROW_NTSTATUS(Result);
            }
        }
        else if constexpr (std::is_same_v<std::remove_reference_t<T>, std::wstring>)
        {
            return wsl::windows::common::registry::ReadOptionalString(key.get(), nullptr, m_value.c_str());
        }
        else
        {
            static_assert(sizeof(T) != sizeof(T));
        }
    }

private:
    HKEY m_hive = nullptr;
    LPCWSTR m_key = nullptr;
    std::wstring m_value;
    std::optional<T> m_originalValue;
};

class ScopedEnvVariable
{
public:
    // Captures any existing value and clears the variable.
    explicit ScopedEnvVariable(const std::wstring& Name);

    // Captures any existing value and sets the variable to Value.
    ScopedEnvVariable(const std::wstring& Name, const std::wstring& Value);

    // Restores the original value.
    ~ScopedEnvVariable();

    NON_COPYABLE(ScopedEnvVariable);
    NON_MOVABLE(ScopedEnvVariable);

    // Sets the variable to a new value.
    void Set(const std::wstring& Value);

    // Clears (unsets) the variable.
    void Clear();

private:
    std::wstring m_name;
    std::optional<std::wstring> m_originalValue;
};

class ScopedWindowsProxySettings
{
public:
    ScopedWindowsProxySettings();
    ~ScopedWindowsProxySettings();

    NON_COPYABLE(ScopedWindowsProxySettings);
    NON_MOVABLE(ScopedWindowsProxySettings);

private:
    DWORD m_flags{};
    wil::unique_hglobal m_proxy;
    wil::unique_hglobal m_bypasses;
    wil::unique_hglobal m_autoconfigUrl;
};

class UniqueWebServer
{
public:
    UniqueWebServer(LPCWSTR Endpoint, LPCWSTR ResponseContent, UINT StatusCode = 200);
    UniqueWebServer(LPCWSTR Endpoint, const std::filesystem::path& path);
    ~UniqueWebServer();
    UniqueWebServer(const UniqueWebServer&) = delete;
    UniqueWebServer(UniqueWebServer&&) = delete;

    UniqueWebServer& operator=(const UniqueWebServer&) = delete;
    UniqueWebServer& operator=(UniqueWebServer&&) = delete;

private:
    wil::unique_handle m_process;
};

class DistroFileChange
{
public:
    DistroFileChange(LPCWSTR Path, bool exists = true, LPCWSTR DistributionName = LXSS_DISTRO_NAME_TEST_L);
    ~DistroFileChange();
    DistroFileChange(const DistroFileChange&) = delete;
    DistroFileChange(DistroFileChange&&) = delete;
    DistroFileChange& operator=(const DistroFileChange&) = delete;
    DistroFileChange& operator=(DistroFileChange&&) = delete;

    void SetContent(LPCWSTR Content);
    void Delete();

private:
    std::optional<std::wstring> m_originalContent;
    LPCWSTR m_path{};
    std::wstring m_distributionName;
};

class PartialHandleRead
{
public:
    NON_COPYABLE(PartialHandleRead);
    NON_MOVABLE(PartialHandleRead);

    PartialHandleRead(wsl::windows::common::io::HandleWrapper Handle);
    ~PartialHandleRead();

    void Expect(const std::string& Expected);
    void ExpectConsume(const std::string& Expected);
    void ExpectClosed(DWORD Timeout = 60 * 1000);
    void Stop();

    std::string ReadBytes(size_t Length);
    std::string ConsumeBytes(size_t Length);

    std::string GetData() const;

private:
    void Run();

    wsl::windows::common::io::HandleWrapper m_handle;
    mutable std::mutex m_mutex;
    wil::unique_event m_exitEvent{wil::EventOptions::ManualReset};
    std::thread m_thread;
    std::string m_data;
};

//
// Structs and enums.
//

typedef struct _LXSS_TEST_LAUNCHER_TEST
{
    ULONG NumberOfErrors;
    ULONG NumberOfPasses;
} LXSS_TEST_LAUNCHER_TEST, *PLXSS_TEST_LAUNCHER_TEST;

typedef enum LXSS_TEST_LAUNCHER_MESSAGE_TYPE
{
    LogInfoMessage,
    LogErrorMessage,
    LogPassMessage
} LXSS_TEST_LAUNCHER_MESSAGE_TYPE,
    *PLXSS_TEST_LAUNCHER_MESSAGE_TYPE;

// from nttpapi.h - need to find a way to include later
typedef LARGE_INTEGER TP_TIMESTAMP, *PTP_TIMESTAMP;

std::pair<wil::unique_handle, wil::unique_handle> CreateSubprocessPipe(
    bool inheritRead, bool inheritWrite, DWORD bufferSize = 0, _In_opt_ SECURITY_ATTRIBUTES* sa = nullptr);

std::pair<DWORD, DWORD> GetServiceState(SC_HANDLE service);

bool WaitForServiceState(SC_HANDLE service, DWORD state, DWORD previousPid);

DWORD
LxsstuLaunchWsl(
    _In_opt_ LPCWSTR Arguments,
    _In_opt_ HANDLE StandardInput = nullptr,
    _In_opt_ HANDLE StandardOutput = nullptr,
    _In_opt_ HANDLE StandardError = nullptr,
    _In_opt_ HANDLE Token = nullptr,
    _In_ DWORD Flags = CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT);

DWORD
LxsstuLaunchWsl(
    _In_opt_ const std::wstring& Arguments,
    _In_opt_ HANDLE StandardInput = nullptr,
    _In_opt_ HANDLE StandardOutput = nullptr,
    _In_opt_ HANDLE StandardError = nullptr,
    _In_opt_ HANDLE Token = nullptr);

std::pair<std::wstring, std::wstring> LxsstuLaunchWslAndCaptureOutput(
    _In_ LPCWSTR Cmd,
    _In_ int ExpectedExitCode = 0,
    _In_opt_ HANDLE StandardInput = nullptr,
    _In_opt_ HANDLE Token = nullptr,
    _In_ DWORD Flags = CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
    _In_ LPCWSTR Entrypoint = WSL_BINARY_NAME);

std::wstring LxssGenerateWslCommandLine(_In_opt_ LPCWSTR Arguments, _In_ LPCWSTR EntryPoint = WSL_BINARY_NAME);

std::pair<std::wstring, std::wstring> LxsstuLaunchWslAndCaptureOutput(
    _In_ const std::wstring& Cmd,
    _In_ int ExpectedExitCode = 0,
    _In_opt_ HANDLE StandardInput = nullptr,
    _In_opt_ HANDLE Token = nullptr,
    _In_ DWORD Flags = CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
    _In_ LPCWSTR EntryPoint = WSL_BINARY_NAME);

std::pair<std::wstring, std::wstring> LxsstuLaunchCommandAndCaptureOutput(
    _In_ LPWSTR Cmd, _In_ LPCSTR StandardInput, _In_opt_ HANDLE Token = nullptr, _In_ DWORD Flags = CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT);

std::tuple<std::wstring, std::wstring, int> LxsstuLaunchCommandAndCaptureOutputWithResult(
    _In_ LPWSTR Cmd,
    _In_opt_ HANDLE StandardInput = nullptr,
    _In_opt_ HANDLE Token = nullptr,
    _In_ DWORD Flags = CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT);

std::pair<std::wstring, std::wstring> LxsstuLaunchCommandAndCaptureOutput(
    _In_ LPWSTR Cmd,
    _In_ int ExpectedExitCode = 0,
    _In_opt_ HANDLE StandardInput = nullptr,
    _In_opt_ HANDLE Token = nullptr,
    _In_ DWORD Flags = CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT);

DWORD
LxsstuRunCommand(
    _In_ LPWSTR Command,
    _In_opt_ HANDLE StandardInput = nullptr,
    _In_opt_ HANDLE StandardOutput = nullptr,
    _In_opt_ HANDLE StandardError = nullptr,
    _In_opt_ HANDLE Token = nullptr,
    _In_ DWORD Flags = CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT);

wil::unique_handle LxsstuStartProcess(
    _In_ LPWSTR Command,
    _In_opt_ HANDLE StandardInput = nullptr,
    _In_opt_ HANDLE StandardOutput = nullptr,
    _In_opt_ HANDLE StandardError = nullptr,
    _In_opt_ HANDLE Token = nullptr,
    _In_ DWORD Flags = CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT);

wil::unique_file FileFromHandle(_Inout_ wil::unique_handle& Handle, _In_ const char* Mode);

BOOL LxsstuInitialize(__in BOOLEAN RunInstanceTests);

BOOL LxsstuVmMode(VOID);

bool LxsstuOpenVmmMode();

std::pair<std::wstring, std::wstring> LxsstuLaunchPowershellAndCaptureOutput(_In_ const std::wstring& Cmd, _In_ int ExpectedExitCode = 0);

VOID LxsstuUninitialize(__in BOOLEAN RunInstanceTests);

void LxssLogKernelOutput();

std::wstring LxsstuGetTestDirectory(VOID);

std::wstring LxsstuGetLxssDirectory(VOID);

VOID LxsstuInstanceTests(VOID);

VOID __stdcall LxsstuWatchdogTimer(_Inout_ PTP_CALLBACK_INSTANCE Instance, _Inout_opt_ PVOID ThreadpoolTimerContext, _Inout_ PTP_TIMER Timer);

std::vector<std::wstring> LxssSplitString(_In_ const std::wstring& string, _In_ const std::wstring& delim = L" ");

void RestartWslService();

wil::unique_handle GetNonElevatedToken(TOKEN_TYPE Type = TokenPrimary);

std::wstring LxssWriteWslConfig(const std::wstring& Content);

enum class DrvFsMode
{
    WSL1,
    Plan9,
    Virtio9p,
    VirtioFs
};

struct TestConfigDefaults
{
    std::optional<size_t> vmIdleTimeout;
    std::optional<bool> safeMode;
    std::optional<bool> guiApplications;
    std::optional<bool> earlyBootLogging;
    std::optional<std::wstring> debugConsoleLogFile;
    std::optional<DrvFsMode> drvFsMode;
    std::optional<bool> virtioFsAggregateShares;
    std::optional<wsl::core::NetworkingMode> networkingMode;
    const std::optional<std::wstring> vmSwitch;
    const std::optional<std::wstring> macAddress;
    std::optional<bool> localhostForwarding;
    bool ipv6 = false;
    std::optional<bool> dnsTunneling;
    std::optional<std::wstring> dnsTunnelingIpAddress;
    std::optional<bool> dnsProxy;
    std::optional<bool> firewall;
    std::optional<bool> autoProxy;
    std::optional<std::wstring> kernel;
    std::optional<std::wstring> kernelCommandLine;
    std::optional<std::wstring> kernelModules;
    std::optional<std::wstring> loadKernelModules;
    std::optional<bool> loadDefaultKernelModules;
    std::optional<std::wstring> systemDistro;
    std::optional<bool> sparse;
    std::optional<bool> hostAddressLoopback;
    int crashDumpCount = 100;
    std::optional<std::wstring> CrashDumpFolder;
    std::optional<bool> isolateDistroCgroup;
    std::optional<bool> nestedVirtualization;
};

std::wstring LxssGenerateTestConfig(TestConfigDefaults Default = {});

NTSTATUS
LxsstuParseLinuxLogFiles(__in PCWSTR LogFileName, __out PBOOL TestPassed);

VOID LxsstuRunTest(_In_ PCWSTR CommandLine, _In_opt_ PCWSTR LogFileName = NULL, _In_opt_ PCWSTR Username = nullptr) noexcept(false);

NTSTATUS
LxsstuParseLogFile(__in HANDLE FileHandle, __in PLXSS_TEST_LAUNCHER_TEST TestRecord);

bool ModuleSetup();

bool ModuleCleanup();

HANDLE
LxssRedirectOutput(_In_ DWORD stream, _In_ const std::wstring& file);

std::pair<HANDLE, HANDLE> UseOriginalStdHandles();

void RestoreTestStdHandles(_In_ const std::pair<HANDLE, HANDLE>& Handles);

void CreateUser(_In_ const std::wstring& Username, _Out_ PULONG Uid, _Out_ PULONG Gid);

bool TryLoadDnsResolverMethods() noexcept;

bool TryLoadWinhttpProxyMethods() noexcept;

bool AreExperimentalNetworkingFeaturesSupported();

bool IsHyperVFirewallSupported() noexcept;

bool IsMirroredNetworkingSupported();

bool WslShutdown();

void TerminateDistribution(LPCWSTR DistributionName = LXSS_DISTRO_NAME_TEST_L);

void VerifyNoVmAccessToVhd(LPCWSTR VhdPath);

std::wstring GetBlockDeviceInWsl(ULONGLONG SizeBytes);

void Trim(std::wstring& string);

inline auto EnableSystemd(const std::string& extraConfig = "", LPCWSTR distroName = LXSS_DISTRO_NAME_TEST_L)
{
    auto config = std::make_unique<DistroFileChange>(L"/etc/wsl.conf", false, distroName);
    config->SetContent(wsl::shared::string::MultiByteToWide("[boot]\nsystemd=true\n" + extraConfig).c_str());
    TerminateDistribution(distroName);

    return wil::scope_exit([config = std::move(config), distroName = std::wstring(distroName)]() mutable {
        config.reset();
        TerminateDistribution(distroName.c_str());
    });
}

std::wstring EscapePath(std::wstring_view Path);

void StopWslService();

std::optional<GUID> GetDistributionId(LPCWSTR Name);
wil::unique_hkey OpenDistributionKey(LPCWSTR Name);

void ValidateOutput(LPCWSTR CommandLine, const std::wstring& ExpectedOutput, const std::wstring& ExpectedWarnings = L"", int ExitCode = -1);

std::string ReadToString(SOCKET Handle);
std::string ReadToString(HANDLE Handle);

// Connects a pair of overlapped TCP sockets via an anonymous bind on the loopback interface.
// Returns {client, server}.
std::pair<wil::unique_socket, wil::unique_socket> MakeSocketPair();

std::wstring ReadFileContent(const std::string& Path);
std::wstring ReadFileContent(const std::wstring& Path);

void WriteFileContent(const std::filesystem::path& Path, std::string_view Content);

void WaitForOutput(wsl::windows::common::io::HandleWrapper handle, std::string_view targetValue, std::chrono::milliseconds timeout = 60s);
inline void WaitForOutput(wil::unique_handle handle, std::string_view targetValue, std::chrono::milliseconds timeout = 60s)
{
    WaitForOutput(wsl::windows::common::io::HandleWrapper{std::move(handle)}, targetValue, timeout);
}

std::string EscapeString(const std::string& Input);

void VerifyPatternMatch(const std::string& Content, const std::string& Pattern);

std::filesystem::path GetTestImagePath(std::string_view imageName);

std::filesystem::path GetInstalledWslToolsPath();

void LoadTestImage(IWSLCSession& session, std::string_view imageName);

void ExpectHttpResponse(LPCWSTR Url, std::optional<int> expectedCode, bool retry = false);

std::optional<std::wstring> GetHostAdapterIpv4();

template <typename T>
void VerifyAreEqualUnordered(const std::vector<T>& expected, const std::vector<T>& actual, const std::source_location& source = std::source_location::current())
{
    std::map<T, size_t> expectedCounts;
    std::map<T, size_t> actualCounts;

    for (const auto& e : expected)
    {
        expectedCounts[e]++;
    }

    for (const auto& e : actual)
    {
        actualCounts[e]++;
    }

    std::wstring error;

    for (const auto& [value, count] : expectedCounts)
    {
        if (actualCounts[value] != count)
        {
            error += std::format(L"Value '{}' expected {} times but was found {} times.\n", value, count, actualCounts[value]);
        }
    }

    for (const auto& [value, count] : actualCounts)
    {
        if (expectedCounts.find(value) == expectedCounts.end())
        {
            error += std::format(L"Unexpected value found: '{}'", value);
        }
    }

    if (!error.empty())
    {
        error += std::format(L"Expected ({} elements):\n", expected.size());
        for (const auto& e : expected)
        {
            error += std::format(L"- {}\n", e);
        }

        error += std::format(L"Actual ({} elements):\n", actual.size());

        for (const auto& e : actual)
        {
            error += std::format(L"- {}\n", e);
        }

        error += std::format(L"Called from: {}", source);

        LogError("VerifyAreEqualUnordered failed: %ls", error.c_str());
        VERIFY_FAIL();
    }
}

void SetPathAccess(const std::filesystem::path& path, DWORD Permissions, ACCESS_MODE Mode);

void WriteSocket(SOCKET Socket, const void* data, size_t size);

void ValidateCOMErrorMessage(const std::optional<std::wstring>& Expected, const std::source_location& Source = std::source_location::current());

void ValidateCOMErrorMessageContains(const std::wstring& ExpectedSubstring);

std::wstring FormatErrorMessage(std::wstring_view message, std::wstring_view errorCode);
