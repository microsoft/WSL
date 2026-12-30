/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    wslutil.cpp

Abstract:

    This file contains helper function definitions.

--*/

#include "precomp.h"
#include "wslutil.h"
#include "WslPluginApi.h"
#include <wincrypt.h>
#include "wslinstallerservice.h"
#include "wslc.h"

#include "ConsoleProgressBar.h"
#include "ExecutionContext.h"
#include "HandleIO.h"
#include "MsiQuery.h"
#include "WslInstall.h"
#include <Dbghelp.h>

using winrt::Windows::Foundation::Uri;
using winrt::Windows::Management::Deployment::DeploymentOptions;
using wsl::shared::Localization;
using wsl::windows::common::Context;
using namespace wsl::windows::common::registry;
using namespace wsl::windows::common::wslutil;

constexpr auto c_latestReleaseUrl = L"https://api.github.com/repos/Microsoft/WSL/releases/latest";
constexpr auto c_releaseListUrl = L"https://api.github.com/repos/Microsoft/WSL/releases";

wsl::windows::common::io::HandleWrapper COMOutputHandle::Release()
{
    const auto type = Type;
    const auto handle = Handle.File;
    Handle.File = nullptr;
    Type = WSLCHandleTypeUnknown;

    if (type == WSLCHandleTypeSocket)
    {
        return wsl::windows::common::io::HandleWrapper{wil::unique_socket{reinterpret_cast<SOCKET>(handle)}};
    }

    return wsl::windows::common::io::HandleWrapper{wil::unique_handle{handle}};
}
constexpr auto c_specificReleaseListUrl = L"https://api.github.com/repos/Microsoft/WSL/releases/tags/";
constexpr auto c_userAgent = L"wsl-install"; // required to use the GitHub API
constexpr auto c_pipePrefix = L"\\\\.\\pipe\\";
constexpr auto c_dockerHubDomain = "docker.io";
constexpr std::string_view c_officialRepositoryPrefix = "library/";

namespace {

#define X(Error) {(Error), L## #Error}
#define X_WIN32(Error) {HRESULT_FROM_WIN32(Error), L## #Error}
#define X_NT(Error) {HRESULT_FROM_NT(Error), L## #Error}

static const std::map<HRESULT, LPCWSTR> g_commonErrors{
    X(WSL_E_DEFAULT_DISTRO_NOT_FOUND),
    X(WSL_E_DISTRO_NOT_FOUND),
    X(WSL_E_WSL1_NOT_SUPPORTED),
    X(WSL_E_VM_MODE_NOT_SUPPORTED),
    X(WSL_E_TOO_MANY_DISKS_ATTACHED),
    X(WSL_E_CONSOLE),
    X(WSL_E_CUSTOM_KERNEL_NOT_FOUND),
    X(WSL_E_USER_NOT_FOUND),
    X(WSL_E_INVALID_USAGE),
    X(WSL_E_EXPORT_FAILED),
    X(WSL_E_IMPORT_FAILED),
    X(WSL_E_TTY_LIMIT),
    X(WSL_E_CUSTOM_SYSTEM_DISTRO_ERROR),
    X(WSL_E_LOWER_INTEGRITY),
    X(WSL_E_HIGHER_INTEGRITY),
    X(WSL_E_FS_UPGRADE_NEEDED),
    X(WSL_E_USER_VHD_ALREADY_ATTACHED),
    X(WSL_E_VM_MODE_INVALID_STATE),
    X(WSL_E_VM_MODE_MOUNT_NAME_ALREADY_EXISTS),
    X(WSL_E_ELEVATION_NEEDED_TO_MOUNT_DISK),
    X(WSL_E_DISK_ALREADY_ATTACHED),
    X(WSL_E_DISK_ALREADY_MOUNTED),
    X(WSL_E_DISK_MOUNT_FAILED),
    X(WSL_E_DISK_UNMOUNT_FAILED),
    X(WSL_E_WSL2_NEEDED),
    X(WSL_E_VM_MODE_INVALID_MOUNT_NAME),
    X(WSL_E_GUI_APPLICATIONS_DISABLED),
    X(WSL_E_DISTRO_ONLY_AVAILABLE_FROM_STORE),
    X(WSL_E_WSL_MOUNT_NOT_SUPPORTED),
    X(WSL_E_WSL_OPTIONAL_COMPONENT_REQUIRED),
    X(WSL_E_VMSWITCH_NOT_FOUND),
    X(WSL_E_WSL_MOUNT_NOT_SUPPORTED),
    X(WSL_E_VMSWITCH_NOT_SET),
    X(WSL_E_INSTALL_PROCESS_FAILED),
    X(WSL_E_OS_NOT_SUPPORTED),
    X(WSL_E_INSTALL_COMPONENT_FAILED),
    X(WSL_E_PLUGIN_REQUIRES_UPDATE),
    X(WSL_E_DISK_MOUNT_DISABLED),
    X(WSL_E_WSL1_DISABLED),
    X(WSL_E_VIRTUAL_MACHINE_PLATFORM_REQUIRED),
    X(WSL_E_LOCAL_SYSTEM_NOT_SUPPORTED),
    X(WSL_E_DISK_CORRUPTED),
    X(WSL_E_DISTRIBUTION_NAME_NEEDED),
    X(WSL_E_INVALID_JSON),
    X(WSL_E_VM_CRASHED),
    X(WSL_E_GITHUB_RATE_LIMITED),
    X(WSL_E_NOT_A_LINUX_DISTRO),
    X(WSLC_E_CONTAINER_DISABLED),
    X(WSLC_E_REGISTRY_BLOCKED_BY_POLICY),
    X(WSLC_E_CONTAINER_PREFIX_AMBIGUOUS),
    X(WSLC_E_CAPABILITY_ADDITIONS_DISABLED),
    X(E_ACCESSDENIED),
    X_WIN32(ERROR_NOT_FOUND),
    X_WIN32(ERROR_VERSION_PARSE_ERROR),
    X(E_INVALIDARG),
    X_WIN32(ERROR_FILE_NOT_FOUND),
    X(WININET_E_CANNOT_CONNECT),
    X(WININET_E_NAME_NOT_RESOLVED),
    X(HTTP_E_STATUS_NOT_FOUND),
    X(HCS_E_SERVICE_NOT_AVAILABLE),
    X_WIN32(ERROR_PATH_NOT_FOUND),
    X(HCS_E_CONNECTION_TIMEOUT),
    X(E_FAIL),
    X(E_UNEXPECTED),
    X(HCN_E_ADDR_INVALID_OR_RESERVED),
    X_WIN32(RPC_S_CALL_FAILED),
    X(RPC_E_DISCONNECTED),
    X_WIN32(ERROR_PIPE_NOT_CONNECTED),
    X_WIN32(ERROR_PIPE_BUSY),
    X_WIN32(ERROR_UNSUPPORTED_TYPE),
    X_WIN32(ERROR_CANCELLED),
    X_WIN32(ERROR_ACCESS_DISABLED_BY_POLICY),
    X_WIN32(HCS_E_HYPERV_NOT_INSTALLED),
    X(E_NOINTERFACE),
    X(REGDB_E_CLASSNOTREG),
    X(CERT_E_UNTRUSTEDROOT),
    X(E_ABORT),
    X_WIN32(ERROR_SERVICE_NOT_ACTIVE),
    X_WIN32(ERROR_SHARING_VIOLATION),
    X_WIN32(ERROR_DISK_REPAIR_DISABLED),
    X(WSL_E_DISTRO_NOT_STOPPED),
    X_WIN32(ERROR_UNHANDLED_EXCEPTION),
    X(TRUST_E_NOSIGNATURE),
    X(TRUST_E_BAD_DIGEST),
    X(E_INVALID_PROTOCOL_FORMAT),
    X_WIN32(ERROR_MOD_NOT_FOUND),
    X_WIN32(ERROR_INSTALL_USEREXIT),
    X_WIN32(ERROR_INSTALL_FAILURE),
    X_WIN32(ERROR_SERVICE_DOES_NOT_EXIST),
    X_WIN32(WSAENOTCONN),
    X_WIN32(ERROR_FILE_EXISTS),
    X_WIN32(ERROR_ALREADY_EXISTS),
    X_WIN32(ERROR_INVALID_NAME),
    X_WIN32(ERROR_NOT_SUPPORTED),
    X_WIN32(ERROR_INVALID_HANDLE),
    X_WIN32(ERROR_INVALID_DATA),
    X(HCS_E_INVALID_JSON),
    X_WIN32(ERROR_INVALID_SECURITY_DESCR),
    X(VM_E_INVALID_STATE),
    X_NT(STATUS_SHUTDOWN_IN_PROGRESS),
    X(WININET_E_TIMEOUT),
    X(WSAEADDRNOTAVAIL),
    X_WIN32(ERROR_BAD_IMPERSONATION_LEVEL),
    X_WIN32(ERROR_NO_DATA),
    X_WIN32(WSAETIMEDOUT),
    X_WIN32(ERROR_OPERATION_ABORTED),
    X_WIN32(WSAECONNREFUSED),
    X_WIN32(ERROR_BAD_PATHNAME),
    X(WININET_E_TIMEOUT),
    X_WIN32(ERROR_INVALID_SID),
    X_WIN32(ERROR_INVALID_STATE),
    X(WSLC_E_IMAGE_NOT_FOUND),
    X(WSLC_E_CONTAINER_NOT_FOUND),
    X(WSLC_E_VOLUME_NOT_FOUND),
    X(WSLC_E_VOLUME_NOT_AVAILABLE),
    X(WSLC_E_CONTAINER_NOT_RUNNING),
    X(WSLC_E_CONTAINER_IS_RUNNING),
    X(WSLC_E_SESSION_RESERVED),
    X(WSLC_E_INVALID_SESSION_NAME),
    X(WSLC_E_NETWORK_NOT_FOUND),
    X(WSLC_E_NETWORK_PREFIX_AMBIGUOUS),
    X(WSLC_E_SESSION_NOT_FOUND),
    X(WSLC_E_VM_NOT_RUNNING),
    X(WSLC_E_CONTAINER_DELETED),
    X(WSLC_E_EVENTS_LOST),
    X(WSLC_E_EVENT_STREAM_FINISHED),
    X(WSLC_E_WU_SEARCH_FAILED),
    X_WIN32(RPC_S_SERVER_UNAVAILABLE),
    X_WIN32(ERROR_ELEVATION_REQUIRED),
    X_WIN32(WSAEACCES),
    X_WIN32(WSAEADDRINUSE),
    X(CO_E_SERVER_EXEC_FAILURE),
    X(E_ILLEGAL_STATE_CHANGE),
    X(E_NOTIMPL),
    X(E_OUTOFMEMORY),
    X(FVE_E_LOCKED_VOLUME),
    X(HCS_E_SYSTEM_ALREADY_STOPPED),
    X(HCS_E_TERMINATED),
    X(HTTP_E_STATUS_BAD_GATEWAY),
    X(HTTP_E_STATUS_FORBIDDEN),
    X(HTTP_E_STATUS_SERVICE_UNAVAIL),
    X(RPC_E_CALL_CANCELED),
    X(WININET_E_CONNECTION_ABORTED),
    X(WININET_E_CONNECTION_RESET),
    X(WININET_E_INVALID_CA),
    X(WININET_E_INVALID_SERVER_RESPONSE),
    X(WININET_E_SECURITY_CHANNEL_ERROR),
    X_WIN32(ERROR_BAD_EXE_FORMAT),
    X_WIN32(ERROR_BAD_INHERITANCE_ACL),
    X_WIN32(ERROR_BAD_NET_NAME),
    X_WIN32(ERROR_COMMITMENT_LIMIT),
    X_WIN32(ERROR_CONNECTION_ABORTED),
    X_WIN32(ERROR_DEVICE_REMOVED),
    X_WIN32(ERROR_DISK_FULL),
    X_WIN32(ERROR_DRIVE_LOCKED),
    X_WIN32(ERROR_FILE_CORRUPT),
    X_WIN32(ERROR_FILE_SYSTEM_LIMITATION),
    X_WIN32(ERROR_GEN_FAILURE),
    X_WIN32(ERROR_INSTALL_ALREADY_RUNNING),
    X_WIN32(ERROR_INSTALL_LOG_FAILURE),
    X_WIN32(ERROR_INSTALL_PACKAGE_OPEN_FAILED),
    X_WIN32(ERROR_INVALID_DRIVE),
    X_WIN32(ERROR_INVALID_FUNCTION),
    X_WIN32(ERROR_LOGON_TYPE_NOT_GRANTED),
    X_WIN32(ERROR_NETNAME_DELETED),
    X_WIN32(ERROR_NO_SUCH_DEVICE),
    X_WIN32(ERROR_NO_SYSTEM_RESOURCES),
    X_WIN32(ERROR_NOT_READY),
    X_WIN32(ERROR_NOT_SAFEBOOT_SERVICE),
    X_WIN32(ERROR_SEM_TIMEOUT),
    X_WIN32(ERROR_SERVICE_DISABLED),
    X_WIN32(ERROR_SHUTDOWN_IN_PROGRESS),
    X_WIN32(ERROR_SUCCESS_REBOOT_INITIATED),
    X_WIN32(ERROR_TIMEOUT),
    X_WIN32(ERROR_UNRECOGNIZED_VOLUME),
    X_WIN32(ERROR_VIRTDISK_PROVIDER_NOT_FOUND),
    X_WIN32(ERROR_VIRTUAL_DISK_LIMITATION),
    X_WIN32(RPC_S_CALL_CANCELLED),
    X_WIN32(RPC_S_CALL_FAILED_DNE),
    X_WIN32(RPC_S_SYSTEM_HANDLE_TYPE_MISMATCH),
    X_WIN32(RPC_S_UNKNOWN_IF),
    X_WIN32(WSAECONNABORTED),
    X_WIN32(WSAECONNRESET),
    X_WIN32(WSAENOBUFS),
    X_WIN32(WSAEOPNOTSUPP),
    X_NT(STATUS_ACCESS_DENIED),
    X_NT(STATUS_CONNECTION_DISCONNECTED),
    X_NT(STATUS_INVALID_PARAMETER),
    X_NT(STATUS_RETRY),
    X_WIN32(ERROR_INTERNAL_ERROR)};

#undef X_NT
#undef X_WIN32
#undef X

#define X(Ctx) {Context::Ctx, L## #Ctx}

static const std::map<Context, LPCWSTR> g_contextStrings{
    X(Empty),
    X(Wsl),
    X(Wslg),
    X(Bash),
    X(WslConfig),
    X(InstallDistro),
    X(Service),
    X(RegisterDistro),
    X(CreateInstance),
    X(AttachDisk),
    X(DetachDisk),
    X(CreateVm),
    X(ParseConfig),
    X(ConfigureNetworking),
    X(ConfigureGpu),
    X(LaunchProcess),
    X(UpdatePackage),
    X(ConfigureDistro),
    X(CreateLxProcess),
    X(EnumerateDistros),
    X(ExportDistro),
    X(GetDefaultDistro),
    X(GetDistroConfiguration),
    X(GetDistroId),
    X(SetDefaultDistro),
    X(SetVersion),
    X(TerminateDistro),
    X(UnregisterDistro),
    X(RegisterLxBus),
    X(MountDisk),
    X(QueryLatestGitHubRelease),
    X(DebugShell),
    X(Plugin),
    X(CallMsi),
    X(Install),
    X(HCS),
    X(HNS),
    X(ReadDistroConfig),
    X(MoveDistro),
    X(VerifyChecksum),
    X(WslC)};

#undef X

DEFINE_ENUM_FLAG_OPERATORS(MINIDUMP_TYPE);

wil::unique_hlocal_string GetWinInetErrorString(HRESULT error)
{
    const wil::unique_hmodule library{LoadLibrary(L"WinInet.dll")};
    if (!library)
    {
        return {};
    }

    wil::unique_hlocal_string message{};
    LOG_HR_IF(
        E_UNEXPECTED,
        FormatMessageW(
            (FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_IGNORE_INSERTS | FORMAT_MESSAGE_MAX_WIDTH_MASK),
            library.get(),
            error - 0x80070000, // Mandatory to correctly resolve the error string
            0,
            wil::out_param_ptr<LPWSTR>(message),
            0,
            nullptr) == 0);

    return message;
}

bool IsWinInetError(HRESULT error)
{
    const DWORD code = error - 0x80070000;

    return code >= INTERNET_ERROR_BASE && code <= INTERNET_ERROR_LAST;
}

constexpr uint16_t EndianSwap(uint16_t value)
{
    return (value & 0xFF00) >> 8 | (value & 0x00FF) << 8;
}

constexpr uint32_t EndianSwap(uint32_t value)
{
    return (value & 0xFF000000) >> 24 | (value & 0x00FF0000) >> 8 | (value & 0x0000FF00) << 8 | (value & 0x000000FF) << 24;
}

constexpr unsigned long EndianSwap(unsigned long value)
{
    return gsl::narrow_cast<unsigned long>(EndianSwap(gsl::narrow_cast<uint32_t>(value)));
}

constexpr bool IsCrashException(DWORD exceptionCode)
{
    switch (exceptionCode)
    {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:
    case EXCEPTION_INVALID_DISPOSITION:
    case EXCEPTION_NONCONTINUABLE_EXCEPTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_STACK_OVERFLOW:
    case 0x40000015: // EXCEPTION_FATAL_APP_EXIT
    case 0xC0000374: // EXCEPTION_HEAP_CORRUPT
    case 0xC0000409: // EXCEPTION_STACK_BUFFER_OVERRUN
    case 0xC0000602: // EXCEPTION_FAIL_FAST
        return true;

    default:
        return false;
    }
}

constexpr GUID EndianSwap(GUID value)
{
    value.Data1 = EndianSwap(value.Data1);
    value.Data2 = EndianSwap(value.Data2);
    value.Data3 = EndianSwap(value.Data3);
    return value;
}

static LONG WINAPI OnException(_EXCEPTION_POINTERS* exception)
{
    if (!IsCrashException(exception->ExceptionRecord->ExceptionCode))
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    try
    {
        static std::atomic<bool> handlingException = false;
        if (handlingException.exchange(true))
        {
            return EXCEPTION_CONTINUE_SEARCH; // Don't keep trying if we crash during exception handling.
        }

        auto resetFlag = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() { handlingException.store(false); });

        // Collect a crash dump if enabled.
        auto image = std::filesystem::path(wil::GetModuleFileNameW<std::wstring>()).filename();

        auto lxssKey = wsl::windows::common::registry::OpenLxssMachineKey(KEY_READ);
        auto crashFolder = wsl::windows::common::registry::ReadOptionalString(lxssKey.get(), nullptr, c_crashFolderKeyName);

        std::optional<std::filesystem::path> dumpPath;
        if (crashFolder.has_value())
        {
            dumpPath = std::filesystem::path(crashFolder.value()) / std::format(L"{}.{}.dmp", image.native(), GetCurrentProcessId());
        }

        // The crash handler can run before telemetry initialization.
        if (g_hTraceLoggingProvider != nullptr)
        {
            WSL_LOG(
                "ProcessCrash",
                TraceLoggingValue(image.c_str(), "Process"),
                TraceLoggingValue(dumpPath.has_value() ? dumpPath->native().c_str() : L"<none>", "DumpPath"));
        }

        if (!dumpPath.has_value())
        {
            return EXCEPTION_CONTINUE_SEARCH;
        }

        auto dumpFile = wil::create_new_file(dumpPath->c_str(), GENERIC_WRITE, FILE_SHARE_READ);
        THROW_LAST_ERROR_IF(!dumpFile);

        MINIDUMP_EXCEPTION_INFORMATION exceptionInfo{};
        exceptionInfo.ThreadId = GetCurrentThreadId();
        exceptionInfo.ExceptionPointers = exception;

        THROW_IF_WIN32_BOOL_FALSE(MiniDumpWriteDump(
            GetCurrentProcess(),
            GetCurrentProcessId(),
            dumpFile.get(),
            MiniDumpWithDataSegs | MiniDumpWithFullMemory | MiniDumpWithProcessThreadData | MiniDumpWithHandleData |
                MiniDumpWithPrivateReadWriteMemory | MiniDumpWithUnloadedModules | MiniDumpWithFullMemoryInfo |
                MiniDumpWithThreadInfo | MiniDumpWithTokenInformation | MiniDumpWithPrivateWriteCopyMemory | MiniDumpWithCodeSegs,
            &exceptionInfo,
            nullptr,
            nullptr));
    }
    catch (...)
    {
        if (g_hTraceLoggingProvider != nullptr)
        {
            LOG_CAUGHT_EXCEPTION();
        }
        else
        {
            OutputDebugStringW(L"WSL crash dump collection failed before telemetry initialization.\n");
        }
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

std::regex BuildImageReferenceRegex()
{
    // See: https://github.com/containers/image/blob/main/docker/reference/regexp.go

    std::string alphaNum = "[a-z0-9]+";
    std::string separator = "(?:[._]|__|[-]*)";
    std::string domainComponent = "(?:[a-zA-Z0-9]|[a-zA-Z0-9][a-zA-Z0-9-]*[a-zA-Z0-9])";
    std::string tag = "[\\w][\\w.-]{0,127}";
    std::string digest = "[A-Za-z][A-Za-z0-9]*(?:[-_+.][A-Za-z][A-Za-z0-9]*)*[:][[:xdigit:]]{32,}";

    auto group = [](const auto& exp) { return std::format("(?:{})", exp); };
    auto optional = [&group](const auto& exp) { return group(exp) + "?"; };
    auto repeated = [&group](const auto& exp) { return group(exp) + "+"; };
    auto capture = [](const auto& exp) { return std::format("({})", exp); };

    auto nameComponent = alphaNum + optional(repeated(separator + alphaNum));
    auto domain = domainComponent + optional(repeated("\\." + domainComponent)) + optional(":[0-9]+");
    auto namePat = optional(domain + "\\/") + nameComponent + optional(repeated("\\/" + nameComponent));

    return std::regex("^" + capture(namePat) + optional(":" + capture(tag)) + optional("@" + capture(digest)) + "$");
}

void ThrowIfGitHubRateLimited(winrt::Windows::Web::Http::HttpStatusCode statusCode)
{
    if (statusCode != winrt::Windows::Web::Http::HttpStatusCode::Forbidden && statusCode != winrt::Windows::Web::Http::HttpStatusCode::TooManyRequests)
    {
        return;
    }

    WSL_LOG("GitHubRateLimited", TraceLoggingValue(static_cast<uint32_t>(statusCode), "statusCode"));

    THROW_HR_WITH_USER_ERROR(WSL_E_GITHUB_RATE_LIMITED, Localization::MessageGitHubRateLimited());
}

void ThrowIfGitHubRateLimited(const winrt::Windows::Web::Http::HttpResponseMessage& response)
{
    ThrowIfGitHubRateLimited(response.StatusCode());
}

} // namespace

template <typename TInterface>
wil::com_ptr<TInterface> wsl::windows::common::wslutil::CoGetCallContext()
{
    wil::com_ptr<TInterface> context;
    const HRESULT hr = ::CoGetCallContext(IID_PPV_ARGS(&context));
    THROW_HR_IF(hr, FAILED(hr) && (hr != RPC_E_CALL_COMPLETE));

    return context;
}

void wsl::windows::common::wslutil::CoInitializeSecurity()
{
    THROW_IF_FAILED(CoInitializeSecurity(
        nullptr, -1, nullptr, nullptr, RPC_C_AUTHN_LEVEL_DEFAULT, RPC_C_IMP_LEVEL_IMPERSONATE, NULL, EOAC_STATIC_CLOAKING, 0));
}

void wsl::windows::common::wslutil::ConfigureCrashHandler()
{
    if constexpr (!wsl::shared::OfficialBuild)
    {
        AddVectoredExceptionHandler(1, OnException);
    }
}

void wsl::windows::common::wslutil::ConfigureCrt()
{
    // _CALL_REPORTFAULT will cause the process to actually crash instead of just exiting.
    _set_abort_behavior(_CALL_REPORTFAULT, _CALL_REPORTFAULT);
}

// Copied from the terminal repository:
// https://github.com/microsoft/terminal/blob/52262b05fa0a97d2d3a0fce0990840ffc0fa53f1/src/types/utils.cpp#L926
GUID wsl::windows::common::wslutil::CreateV5Uuid(const GUID& namespaceGuid, const std::span<const std::byte> name)
{
    // v5 uuid generation happens over values in network byte order, so let's enforce that
    auto correctEndianNamespaceGuid{EndianSwap(namespaceGuid)};

    wil::unique_bcrypt_hash hash;
    THROW_IF_NTSTATUS_FAILED(BCryptCreateHash(BCRYPT_SHA1_ALG_HANDLE, &hash, nullptr, 0, nullptr, 0, 0));

    // According to N4713 8.2.1.11 [basic.lval], accessing the bytes underlying an object
    // through unsigned char or char pointer *is defined*.
    THROW_IF_NTSTATUS_FAILED(BCryptHashData(hash.get(), reinterpret_cast<PUCHAR>(&correctEndianNamespaceGuid), sizeof(GUID), 0));
    // BCryptHashData is ill-specified in that it leaves off "const" qualification for pbInput
    THROW_IF_NTSTATUS_FAILED(
        BCryptHashData(hash.get(), reinterpret_cast<PUCHAR>(const_cast<std::byte*>(name.data())), gsl::narrow<ULONG>(name.size()), 0));

    std::array<uint8_t, 20> buffer;
    THROW_IF_NTSTATUS_FAILED(BCryptFinishHash(hash.get(), buffer.data(), gsl::narrow<ULONG>(buffer.size()), 0));

    buffer.at(6) = (buffer.at(6) & 0x0F) | 0x50; // set the uuid version to 5
    buffer.at(8) = (buffer.at(8) & 0x3F) | 0x80; // set the variant to 2 (RFC4122)

    // We're using memcpy here pursuant to N4713 6.7.2/3 [basic.types],
    // "...the underlying bytes making up the object can be copied into an array
    // of char or unsigned char...array is copied back into the object..."
    // std::copy may compile down to ::memcpy for these types, but using it might
    // contravene the standard and nobody's got time for that.
    GUID newGuid{0};
    ::memcpy_s(&newGuid, sizeof(GUID), buffer.data(), sizeof(GUID));
    return EndianSwap(newGuid);
}

std::wstring wsl::windows::common::wslutil::DownloadFile(std::wstring_view Url, std::wstring Filename, bool reportProgress)
{
    wsl::windows::common::ConsoleProgressBar progressBar;
    auto progress = [&](auto current, auto total) {
        if (reportProgress)
        {
            progressBar.Print(current, total);
        }
        return true;
    };

    auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
        if (reportProgress)
        {
            progressBar.Clear();
        }
    });

    return DownloadFileImpl(Url, Filename, progress);
}

std::wstring wsl::windows::common::wslutil::DownloadFileImpl(
    std::wstring_view Url, std::wstring Filename, const std::function<void(uint64_t, uint64_t)>& Progress)
{
    const auto lastSlash = Url.find_last_of('/');
    THROW_HR_IF(E_INVALIDARG, lastSlash == std::wstring::npos);

    if (Filename.empty())
    {
        Filename = Url.substr(lastSlash + 1);
    }

    // GetFolderFromPathAsync won't work if the folder is hidden or system.
    auto downloadFolderPath = std::filesystem::temp_directory_path();
    auto filenameStem = std::filesystem::path(Filename).stem().wstring();
    auto filenameExtension = std::filesystem::path(Filename).extension().wstring();
    std::wstring filePath{};

    winrt::Windows::Storage::Streams::IRandomAccessStream outputStream{};
    for (int suffix = 1; outputStream == nullptr; suffix++)
    {
        if (suffix == 1)
        {
            filePath = (downloadFolderPath / Filename).wstring();
        }
        else
        {
            filePath = (downloadFolderPath / std::format(L"{} ({}){}", filenameStem, suffix, filenameExtension)).wstring();
        }
        try
        {
            outputStream = winrt::Windows::Storage::Streams::FileRandomAccessStream::OpenAsync(
                               filePath,
                               winrt::Windows::Storage::FileAccessMode::ReadWrite,
                               winrt::Windows::Storage::StorageOpenOptions::None,
                               winrt::Windows::Storage::Streams::FileOpenDisposition::CreateNew)
                               .get();
        }
        catch (...)
        {
            if (wil::ResultFromCaughtException() != HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS))
            {
                throw;
            }
        }
    }

    auto deleteFileOnFailure = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] {
        outputStream.Close();
        std::error_code ec;
        std::filesystem::remove(filePath, ec);
    });

    // By default downloaded files are cached in %appdata%/local/packages/{package-family}/AC/InetCache .
    // Disable caching since there's no reason to keep local copies of .msixbundle files.
    const winrt::Windows::Web::Http::Filters::HttpBaseProtocolFilter filter;
    filter.CacheControl().WriteBehavior(winrt::Windows::Web::Http::Filters::HttpCacheWriteBehavior::NoCache);

    const winrt::Windows::Web::Http::HttpClient client(filter);
    client.DefaultRequestHeaders().Append(L"Accept", L"application/octet-stream");
    client.DefaultRequestHeaders().Append(L"User-Agent", c_userAgent);
    const auto asyncResponse = client.GetInputStreamAsync(winrt::Windows::Foundation::Uri(Url));

    std::atomic<uint64_t> totalBytes;
    asyncResponse.Progress(
        [&](const winrt::Windows::Foundation::IAsyncOperationWithProgress<winrt::Windows::Storage::Streams::IInputStream, winrt::Windows::Web::Http::HttpProgress>&,
            const winrt::Windows::Web::Http::HttpProgress& progress) {
            if (progress.TotalBytesToReceive)
            {
                totalBytes = progress.TotalBytesToReceive.GetUInt64();
            }
        });

    auto download = winrt::Windows::Storage::Streams::RandomAccessStream::CopyAsync(asyncResponse.get(), outputStream);

    download.Progress([&](const auto& _, uint64_t progress) {
        if (totalBytes != 0)
        {
            Progress(progress, totalBytes);
        }
    });

    download.get();
    deleteFileOnFailure.release();

    return filePath;
}

std::wstring wsl::windows::common::wslutil::DownloadGitHubReleaseAsset(const GitHubReleaseAsset& Asset, bool reportProgress)
{
    try
    {
        return DownloadFile(Asset.url, Asset.name, reportProgress);
    }
    catch (...)
    {
        const auto result = wil::ResultFromCaughtException();
        if (FAILED(result) && HRESULT_FACILITY(result) == FACILITY_HTTP)
        {
            ThrowIfGitHubRateLimited(static_cast<winrt::Windows::Web::Http::HttpStatusCode>(HRESULT_CODE(result)));
        }

        throw;
    }
}

[[nodiscard]] HANDLE wsl::windows::common::wslutil::DuplicateHandle(_In_ HANDLE Handle, _In_ std::optional<DWORD> DesiredAccess, _In_ BOOL InheritHandle)
{
    HANDLE newHandle;
    THROW_IF_WIN32_BOOL_FALSE(::DuplicateHandle(
        GetCurrentProcess(), Handle, GetCurrentProcess(), &newHandle, DesiredAccess.value_or(0), InheritHandle, DesiredAccess.has_value() ? 0 : DUPLICATE_SAME_ACCESS));

    return newHandle;
}

[[nodiscard]] HANDLE wsl::windows::common::wslutil::DuplicateHandleFromCallingProcess(_In_ HANDLE Handle, _In_ std::optional<DWORD> DesiredAccess)
{
    const wil::unique_handle caller = OpenCallingProcess(PROCESS_DUP_HANDLE);
    THROW_LAST_ERROR_IF(!caller);

    HANDLE newHandle;
    THROW_IF_WIN32_BOOL_FALSE(::DuplicateHandle(
        caller.get(), Handle, GetCurrentProcess(), &newHandle, DesiredAccess.value_or(0), FALSE, DesiredAccess.has_value() ? 0 : DUPLICATE_SAME_ACCESS));

    return newHandle;
}

[[nodiscard]] HANDLE wsl::windows::common::wslutil::DuplicateHandleToCallingProcess(_In_ HANDLE Handle, _In_ std::optional<DWORD> DesiredAccess)
{
    const wil::unique_handle caller = OpenCallingProcess(PROCESS_DUP_HANDLE);
    THROW_LAST_ERROR_IF(!caller);

    HANDLE newHandle;
    THROW_IF_WIN32_BOOL_FALSE(::DuplicateHandle(
        GetCurrentProcess(), Handle, caller.get(), &newHandle, DesiredAccess.value_or(0), FALSE, DesiredAccess.has_value() ? 0 : DUPLICATE_SAME_ACCESS));

    return newHandle;
}

void wsl::windows::common::wslutil::EnforceFileLimit(LPCWSTR Path, size_t Limit, const std::function<bool(const std::filesystem::directory_entry&)>& pred)
{
    if (Limit <= 0)
    {
        return;
    }

    std::map<std::filesystem::file_time_type, std::filesystem::path> files;
    for (auto const& e : std::filesystem::directory_iterator{Path})
    {
        if (pred(e))
        {
            files.emplace(e.last_write_time(), e.path());
        }
    }

    if (files.size() < Limit)
    {
        return;
    }

    auto fileToRemove = files.begin()->second.c_str();

    WSL_LOG(
        "File limit exceeded, deleting oldest file", TraceLoggingValue(Path, "Folder"), TraceLoggingValue(fileToRemove, "File"));

    LOG_IF_WIN32_BOOL_FALSE(DeleteFile(fileToRemove));
}

std::wstring wsl::windows::common::wslutil::ErrorCodeToString(HRESULT Error)
{
    std::wstringstream output;
    const auto resultString = g_commonErrors.find(Error);
    if (resultString != g_commonErrors.end())
    {
        output << resultString->second;
    }
    else
    {
        output << L"0x" << std::hex << Error;
    }

    return output.str();
}

wsl::windows::common::ErrorStrings wsl::windows::common::wslutil::ErrorToString(const Error& error)
{
    ErrorStrings errorStrings{.Source = error.Source};

    if (error.Message.has_value())
    {
        errorStrings.Message = error.Message.value();
    }
    else
    {
        errorStrings.Message = GetErrorString(error.Code);
    }

    std::wstringstream errorCode;
    bool first = true;
    const std::bitset<64> bits(error.Context);
    for (auto i = 0; i < bits.size(); i++)
    {
        if (bits[i])
        {
            auto context = static_cast<Context>(1ull << i);
            auto it = g_contextStrings.find(context);
            if (first)
            {
                first = false;
            }
            else
            {
                errorCode << L"/";
            }

            if (it == g_contextStrings.end())
            {
                errorCode << L"?(" << context << L")";
            }
            else
            {
                errorCode << it->second;
            }
        }
    }

    errorCode << "/" << ErrorCodeToString(error.Code);

    errorStrings.Code = errorCode.str();

    return errorStrings;
}

[[nodiscard]] HANDLE wsl::windows::common::wslutil::FromCOMInputHandle(WSLCHandle Handle)
{
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE), Handle.Handle.File == nullptr || Handle.Handle.File == INVALID_HANDLE_VALUE);

    switch (Handle.Type)
    {
    case WSLCHandleTypeFile:
        return Handle.Handle.File;
    case WSLCHandleTypePipe:
        return Handle.Handle.Pipe;
    case WSLCHandleTypeSocket:
        return Handle.Handle.Socket;
    default:
        THROW_HR_MSG(E_UNEXPECTED, "Unsupported handle type: %d", Handle.Type);
    }
}

std::wstring wsl::windows::common::wslutil::ConstructPipePath(std::wstring_view PipeName)
{
    return c_pipePrefix + std::wstring(PipeName);
}

std::filesystem::path wsl::windows::common::wslutil::GetBasePath()
{
    auto path = wil::GetModuleFileNameW<std::wstring>(wil::GetModuleInstanceHandle());
    THROW_IF_FAILED(::PathCchRemoveFileSpec(path.data(), path.size()));

    path.resize(std::wcslen(path.c_str()));
    return std::filesystem::path(std::move(path));
}

std::optional<COMErrorInfo> wsl::windows::common::wslutil::GetCOMErrorInfo()
{
    wil::com_ptr<IErrorInfo> errorInfo;
    THROW_IF_FAILED(GetErrorInfo(0, &errorInfo));

    if (!errorInfo)
    {
        return {};
    }

    COMErrorInfo error{};

    THROW_IF_FAILED(errorInfo->GetDescription(&error.Message));
    THROW_IF_FAILED(errorInfo->GetSource(&error.Source));

    return error;
}

std::wstring wsl::windows::common::wslutil::GetDebugShellPipeName(_In_ PSID Sid)
{
    const auto parent = registry::OpenLxssMachineKey();
    const auto [key, hr] = registry::OpenKeyNoThrow(parent.get(), registry::c_debugShellKey, KEY_QUERY_VALUE);
    if (hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND))
    {
        return {};
    }

    THROW_IF_FAILED(hr);
    return registry::ReadString(key.get(), nullptr, SidToString(Sid).get(), L"");
}

std::wstring wsl::windows::common::wslutil::CreateDebugShellPipeName()
{
    GUID random{};
    THROW_IF_NTSTATUS_FAILED(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&random), sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG));

    return ConstructPipePath(L"wsl_debugshell_" + wsl::shared::string::GuidToString<wchar_t>(random));
}

DWORD
wsl::windows::common::wslutil::GetDefaultVersion(void)
{
    DWORD version = LXSS_WSL_VERSION_2;
    const auto hr = [&version] {
        wil::unique_hkey userKey{};
        RETURN_IF_WIN32_ERROR(RegOpenCurrentUser(KEY_READ, &userKey));

        wil::unique_hkey lxssKey{};
        RETURN_IF_WIN32_ERROR(RegOpenKeyEx(userKey.get(), LXSS_REGISTRY_PATH, 0, KEY_READ, &lxssKey));

        DWORD size = sizeof(version);
        RETURN_IF_WIN32_ERROR(RegGetValueW(lxssKey.get(), nullptr, LXSS_WSL_DEFAULT_VERSION, RRF_RT_REG_DWORD, nullptr, &version, &size));

        return S_OK;
    }();

    if (FAILED(hr) && (hr != HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) && (hr != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)))
    {
        THROW_IF_FAILED(hr);
    }

    return version;
}

namespace {

// Returns true if Windows Admin Protection (shadow admin) is enabled on
// this system. The message is shown for both elevated and non-elevated
// callers because either side may be missing the other's distributions.
// Caches the DLL lookup on first call.
bool IsAdminProtectionEnabled()
{
    using ShadowAdminEnabledFn = BOOL(WINAPI)();
    static std::optional<LxssDynamicFunction<ShadowAdminEnabledFn>> s_fn;
    static std::once_flag s_initFlag;

    std::call_once(s_initFlag, []() {
        LxssDynamicFunction<ShadowAdminEnabledFn> fn{DynamicFunctionErrorLogs::None};
        if (SUCCEEDED(fn.load(L"SecurityHealthUdk.dll", "Shield_LUAIsShadowAdminEnabled")))
        {
            s_fn.emplace(std::move(fn));
        }
    });

    return s_fn.has_value() && (*s_fn)();
}

} // anonymous namespace

std::wstring wsl::windows::common::wslutil::GetErrorString(HRESULT result)
{
    ULONG buildNumber = 0;
    std::wstring kbUrl;
    std::wstring errorString;

    switch (result)
    {
    case E_ILLEGAL_STATE_CHANGE:
        return Localization::MessageInvalidState();

    case WSL_E_USER_NOT_FOUND:
        return Localization::MessageUserNotFound();

    case WSL_E_CONSOLE:
        return Localization::MessageInvalidConsole();

    case WSL_E_LOWER_INTEGRITY:
        return Localization::MessageLowerIntegrity();

    case WSL_E_HIGHER_INTEGRITY:
        return Localization::MessageHigherIntegrity();

    case WSL_E_DEFAULT_DISTRO_NOT_FOUND:
        errorString = Localization::MessageNoDefaultDistro();
        break;

    case WSL_E_DISTRO_NOT_FOUND:
        errorString = Localization::MessageDistroNotFound();
        break;

    case WSL_E_DISTRIBUTION_NAME_NEEDED:
        return Localization::MessageDistributionNameNeeded();

    case WSL_E_TOO_MANY_DISKS_ATTACHED:
        return Localization::MessageTooManyDisks();

    case WSL_E_USER_VHD_ALREADY_ATTACHED:
        return Localization::MessageUserVhdAlreadyAttached();

    case WSL_E_VM_MODE_NOT_SUPPORTED:
        return Localization::MessageVmModeNotSupported();

    case HCS_E_HYPERV_NOT_INSTALLED:
        return Localization::MessageEnableVirtualization();

    case WSL_E_VM_MODE_INVALID_STATE:
        return Localization::MessageAlreadyRequestedVersion();

    case WSL_E_WSL2_NEEDED:
        return Localization::MessageWsl2Needed();

    case WSL_E_WSL1_NOT_SUPPORTED:
        return Localization::MessageWsl1NotSupported();

    case WSL_E_DISTRO_ONLY_AVAILABLE_FROM_STORE:
        return Localization::MessageDistroOnlyAvailableFromStore();

    case WSL_E_WSL_MOUNT_NOT_SUPPORTED:
        return Localization::MessageWslMountNotSupportedOnArm();

    case WSL_E_WSL_OPTIONAL_COMPONENT_REQUIRED:
        return Localization::MessageWslOptionalComponentRequired();

    case WSL_E_EXPORT_FAILED:
        return Localization::MessageExportFailed();

    case WSL_E_IMPORT_FAILED:
        return Localization::MessageImportFailed();

    case WSL_E_DISTRO_NOT_STOPPED:
        return Localization::MessageVhdInUse();

    case WSL_E_OS_NOT_SUPPORTED:
        buildNumber = helpers::GetWindowsVersion().BuildNumber;
        if (buildNumber >= helpers::WindowsBuildNumbers::Cobalt)
        {
            kbUrl = L"https://aka.ms/store-wsl-kb-win11";
        }
        else if (buildNumber >= helpers::WindowsBuildNumbers::Iron)
        {
            kbUrl = L"https://aka.ms/store-wsl-kb-winserver2022";
        }
        else if (buildNumber >= helpers::WindowsBuildNumbers::Vibranium)
        {
            kbUrl = L"https://aka.ms/store-wsl-kb-win10";
        }
        else
        {
            // Don't throw from here, the caller might be in a catch block.
            kbUrl = std::format(L"[Unexpected build number: {}]", buildNumber);
        }

        return Localization::MessageOsNotSupported(helpers::GetWindowsVersionString().c_str(), kbUrl.c_str());

    // All the errors below this comment are not supposed to be reachable here (since there's meant to be emitted from the
    // service). But if we somehow hit them here, it's better show something useful to the user.
    case WSL_E_VM_MODE_MOUNT_NAME_ALREADY_EXISTS:
        return Localization::MessageDiskMountNameAlreadyExists();

    case WSL_E_VM_MODE_INVALID_MOUNT_NAME:
        return Localization::MessageDiskMountNameInvalid();

    case WSL_E_ELEVATION_NEEDED_TO_MOUNT_DISK:
        return Localization::MessageElevationNeededToMountDisk();

    case WSL_E_DISK_ALREADY_ATTACHED:
        return Localization::MessageDiskAlreadyAttached(L"");

    case WSL_E_DISK_ALREADY_MOUNTED:
        return Localization::MessageDiskAlreadyMounted();

    case WSL_E_CUSTOM_KERNEL_NOT_FOUND:
        return Localization::MessageCustomKernelNotFound(helpers::GetWslConfigPath().c_str(), L"");

    case WSL_E_CUSTOM_SYSTEM_DISTRO_ERROR:
        return Localization::MessageCustomSystemDistroError(helpers::GetWslConfigPath().c_str());

    case WSL_E_GUI_APPLICATIONS_DISABLED:
        return Localization::GuiApplicationsDisabled(helpers::GetWslConfigPath().c_str());

    case WSL_E_VMSWITCH_NOT_FOUND:
        return Localization::MessageVmSwitchNotFound(L"", L"");

    case WSL_E_VMSWITCH_NOT_SET:
        return Localization::MessageVmSwitchNotSet();

    case WSL_E_DISK_MOUNT_DISABLED:
        return Localization::MessageWSLMountDisabled();

    case WSL_E_VIRTUAL_MACHINE_PLATFORM_REQUIRED:
        return Localization::MessageVirtualMachinePlatformNotInstalled();

    case WSL_E_LOCAL_SYSTEM_NOT_SUPPORTED:
        return Localization::MessageLocalSystemNotSupported();

    case WSL_E_DISK_CORRUPTED:
        return Localization::MessageDiskCorrupted();

    case WSL_E_NOT_A_LINUX_DISTRO:
        return Localization::MessageInvalidDistributionTar();

    case WSLC_E_CONTAINER_DISABLED:
        return Localization::MessageWSLContainerDisabled();

    case WSL_E_INVALID_USAGE:
    {
        const auto* context = wsl::windows::common::ExecutionContext::Current();
        if (context == nullptr)
        {
            // Should be unreachable, but better fallback on something.
            break;
        }

        if (WI_IsFlagSet(context->CurrentContext(), Context::Wsl))
        {
            return wsl::shared::Localization::MessageWslUsage();
        }
        else if (WI_IsFlagSet(context->CurrentContext(), Context::Wslg))
        {
            return wsl::shared::Localization::MessageWslgUsage();
        }
        else if (WI_IsFlagSet(context->CurrentContext(), Context::WslConfig))
        {
            return wsl::shared::Localization::MessageWslconfigUsage();
        }
    }
    }

    if (errorString.empty())
    {
        return GetSystemErrorString(result);
    }

    // If Admin Protection is enabled, prepend an informational message for
    // errors that may be caused by the shadow admin's separate registry hive.
    try
    {
        if (IsAdminProtectionEnabled())
        {
            auto message = Localization::MessageAdminProtectionEnabled();
            message += L"\n\n";
            message += errorString;
            return message;
        }
    }
    CATCH_LOG()

    return errorString;
}

std::optional<std::pair<std::wstring, GitHubReleaseAsset>> wsl::windows::common::wslutil::GetGitHubAssetFromRelease(const GitHubRelease& Release)
{
    auto findAsset = [&Release](LPCWSTR Suffix) {
        for (const auto& asset : Release.assets)
        {
            std::wstring filename(asset.name.size(), '\0');
            std::transform(asset.name.begin(), asset.name.end(), filename.begin(), towlower);

            if (wsl::shared::string::EndsWith<wchar_t>(filename, Suffix))
            {
                return std::make_optional(std::make_pair(Release.name, asset));
            }
        }

        return std::optional<std::pair<std::wstring, GitHubReleaseAsset>>();
    };

    // Look for an MSI package first
    auto asset = findAsset(wsl::shared::Arm64 ? L".arm64.msi" : L".x64.msi");
    if (asset.has_value())
    {
        return asset.value();
    }

    // If none was found, look for an msixbundle
    asset = findAsset(L".msixbundle");

    return asset.value();
}

std::pair<std::wstring, GitHubReleaseAsset> wsl::windows::common::wslutil::GetLatestGitHubRelease(bool preRelease)
{
    ExecutionContext context(Context::QueryLatestGitHubRelease);

    auto registryKey = registry::OpenLxssMachineKey();
    const auto url =
        registry::ReadString(registryKey.get(), nullptr, c_githubUrlOverrideRegistryValue, preRelease ? c_releaseListUrl : c_latestReleaseUrl);
    WSL_LOG("PollLatestGitHubRelease", TraceLoggingValue(url.c_str(), "url"));

    winrt::Windows::Web::Http::HttpClient client;
    client.DefaultRequestHeaders().Append(L"User-Agent", c_userAgent);
    const auto response = client.GetAsync(winrt::Windows::Foundation::Uri(url)).get();
    ThrowIfGitHubRateLimited(response);
    response.EnsureSuccessStatusCode();

    return GetLatestGitHubRelease(preRelease, response.Content().ReadAsStringAsync().get().c_str());
}

std::pair<std::wstring, GitHubReleaseAsset> wsl::windows::common::wslutil::GetLatestGitHubRelease(bool preRelease, LPCWSTR releases)
{
    std::optional<GitHubRelease> parsed{};

    if (preRelease)
    {
        std::optional<std::tuple<uint32_t, uint32_t, uint32_t>> highestVersion;
        for (const auto& e : wsl::shared::FromJson<std::vector<GitHubRelease>>(releases))
        {
            auto version = ParseWslPackageVersion(e.name);
            if (!highestVersion.has_value() || version > highestVersion)
            {
                parsed.emplace(std::move(e));
                highestVersion = version;
            }
        }
    }
    else
    {
        parsed = wsl::shared::FromJson<GitHubRelease>(releases);
    }

    THROW_HR_IF(E_UNEXPECTED, !parsed.has_value());

    // Find the latest release with an msix package asset
    auto asset = GetGitHubAssetFromRelease(parsed.value());
    THROW_HR_IF_MSG(E_UNEXPECTED, !asset.has_value(), "No suitable WSL release found on github");

    return asset.value();
}

GitHubRelease wsl::windows::common::wslutil::GetGitHubReleaseByTag(_In_ const std::wstring& inTag)
{
    ExecutionContext context(Context::QueryLatestGitHubRelease);

    const winrt::Windows::Web::Http::HttpClient client;
    client.DefaultRequestHeaders().Append(L"User-Agent", c_userAgent);
    const auto url = c_specificReleaseListUrl + inTag;
    const auto response = client.GetAsync(winrt::Windows::Foundation::Uri(url)).get();
    ThrowIfGitHubRateLimited(response);
    response.EnsureSuccessStatusCode();

    const auto content = response.Content().ReadAsStringAsync().get();

    return wsl::shared::FromJson<GitHubRelease>(content.c_str());
}

int wsl::windows::common::wslutil::GetLogicalProcessorCount()
{
    std::vector<gsl::byte> buffer;
    PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX information = nullptr;
    DWORD length = 0;
    while (!GetLogicalProcessorInformationEx(RelationProcessorCore, information, &length))
    {
        const DWORD error = GetLastError();
        if (error == ERROR_INSUFFICIENT_BUFFER)
        {
            WI_ASSERT(buffer.size() < length);
            buffer.resize(length);
            information = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data());
        }
        else
        {
            THROW_WIN32_MSG(error, "GetLogicalProcessorInformationEx");
        }
    }

    int processorCount = 0;
    for (size_t offset = 0; offset < buffer.size(); offset += information->Size)
    {
        information = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(&buffer[offset]);
        for (WORD group = 0; group < information->Processor.GroupCount; group += 1)
        {
            processorCount += std::popcount(information->Processor.GroupMask[group].Mask);
        }
    }

    return processorCount;
}

std::optional<std::wstring> wsl::windows::common::wslutil::GetMsiPackagePath()
{
    const auto key = OpenLxssMachineKey(KEY_READ);

    try
    {
        return ReadString(key.get(), L"Msi", L"InstallLocation", nullptr);
    }
    catch (...)
    {
        return {};
    }
}

std::wstring wsl::windows::common::wslutil::GetPackageFamilyName(_In_ HANDLE process)
{
    std::wstring packageFamilyName;
    UINT32 length = 0;
    switch (::GetPackageFamilyName(process, &length, nullptr))
    {
    case APPMODEL_ERROR_NO_PACKAGE:
        break;

    case ERROR_INSUFFICIENT_BUFFER:
        packageFamilyName.resize(length);
        THROW_IF_WIN32_ERROR(::GetPackageFamilyName(process, &length, packageFamilyName.data()));

        break;

    default:
        THROW_LAST_ERROR_MSG("GetPackageFamilyName");
    }

    return packageFamilyName;
}

std::wstring wsl::windows::common::wslutil::GetSystemErrorString(_In_ HRESULT result)
{
    wil::unique_hlocal_string message{};

    // Special treatment for wininet errors
    if (IsWinInetError(result))
    {
        message = GetWinInetErrorString(result);
    }

    if (!message)
    {
        LOG_HR_IF(
            E_UNEXPECTED,
            FormatMessageW(
                (FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS | FORMAT_MESSAGE_MAX_WIDTH_MASK),
                nullptr,
                result,
                0,
                wil::out_param_ptr<LPWSTR>(message),
                0,
                nullptr) == 0);
    }

    if (message)
    {
        return std::wstring{message.get()};
    }

    std::wstringstream stream;
    stream << std::hex << result;
    return std::wstring(L"Error: 0x" + stream.str());
}

std::vector<BYTE> wsl::windows::common::wslutil::HashFile(HANDLE file, DWORD Algorithm)
{
    wil::unique_hcryptprov provider;
    THROW_IF_WIN32_BOOL_FALSE(CryptAcquireContext(&provider, nullptr, MS_ENH_RSA_AES_PROV, PROV_RSA_AES, CRYPT_VERIFYCONTEXT | CRYPT_SILENT));

    wil::unique_hcrypthash hash;
    THROW_IF_WIN32_BOOL_FALSE(CryptCreateHash(provider.get(), Algorithm, 0, 0, &hash));

    constexpr auto bufferSize = 10 * 1024 * 1024; // 10 MB.
    std::vector<char> buffer(bufferSize);

    DWORD readBytes{};
    while (true)
    {
        THROW_IF_WIN32_BOOL_FALSE(ReadFile(file, buffer.data(), bufferSize, &readBytes, nullptr));
        if (readBytes == 0)
        {
            break;
        }

        THROW_IF_WIN32_BOOL_FALSE(CryptHashData(hash.get(), reinterpret_cast<const BYTE*>(buffer.data()), readBytes, 0));
    }

    std::vector<BYTE> fileHash(32);
    DWORD hashSize = static_cast<DWORD>(fileHash.size());

    THROW_IF_WIN32_BOOL_FALSE(CryptGetHashParam(hash.get(), HP_HASHVAL, fileHash.data(), &hashSize, 0));
    THROW_HR_IF(E_UNEXPECTED, hashSize != fileHash.size());

    return fileHash;
}

std::optional<std::tuple<uint32_t, uint32_t, uint32_t>> wsl::windows::common::wslutil::GetInstalledPackageVersion()
{
    std::wstring packageVersion;
    auto result = wil::ResultFromException([&]() {
        auto msiKey = wsl::windows::common::registry::OpenLxssMachineKey(KEY_READ);

        packageVersion = wsl::windows::common::registry::ReadString(msiKey.get(), L"Msi", L"Version");
    });

    if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || result == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND))
    {
        return {};
    }

    THROW_IF_FAILED(result);

    return ParseWslPackageVersion(packageVersion);
}

void wsl::windows::common::wslutil::InitializeWil()
{
    wil::WilInitialize_CppWinRT();

    if constexpr (!wsl::shared::Debug)
    {
        wil::g_fResultFailFastUnknownExceptions = false;
    }
}

bool wsl::windows::common::wslutil::IsConsoleHandle(HANDLE Handle)
{
    DWORD Mode;
    return GetFileType(Handle) == FILE_TYPE_CHAR && GetConsoleMode(Handle, &Mode);
}

bool wsl::windows::common::wslutil::IsInteractiveConsole()
{
    return IsConsoleHandle(GetStdHandle(STD_INPUT_HANDLE));
}

bool wsl::windows::common::wslutil::IsRunningInMsix()
{
    UINT32 dummy{};
    const auto result = GetCurrentPackageId(&dummy, nullptr);

    if (result == NOERROR || result == ERROR_INSUFFICIENT_BUFFER)
    {
        return true;
    }
    else
    {
        // It's safer to return false by default since returning true incorrectly could create an infinity of wsl.exe.
        LOG_HR_IF_MSG(E_UNEXPECTED, result != APPMODEL_ERROR_NO_PACKAGE, "Unexpected error from: %ld", result);
        return false;
    }
}

bool wsl::windows::common::wslutil::IsVhdFile(_In_ const std::filesystem::path& path)
{
    return wsl::windows::common::string::IsPathComponentEqual(path.extension().native(), c_vhdFileExtension) ||
           wsl::windows::common::string::IsPathComponentEqual(path.extension().native(), c_vhdxFileExtension);
}

int wsl::windows::common::wslutil::LaunchElevated(_In_ LPCWSTR CommandLine)
{
    PrintMessage(GetSystemErrorString(HRESULT_FROM_WIN32(ERROR_ELEVATION_REQUIRED)));

    // Add the attach parent process argument to the command line and shell execute an elevated version of wsl.exe.
    std::wstring arguments;
    arguments += WSL_PARENT_CONSOLE_ARG L" ";
    arguments += std::to_wstring(GetCurrentProcessId());
    arguments += L" ";
    arguments += CommandLine;

    const auto path = wil::GetModuleFileNameW<std::wstring>(wil::GetModuleInstanceHandle());
    SHELLEXECUTEINFOW execInfo{};
    execInfo.cbSize = sizeof(execInfo);
    execInfo.fMask = (SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NO_CONSOLE | SEE_MASK_FLAG_NO_UI);
    execInfo.lpFile = path.c_str();
    execInfo.lpVerb = L"runas";
    execInfo.nShow = SW_HIDE;
    execInfo.lpParameters = arguments.c_str();
    THROW_IF_WIN32_BOOL_FALSE(ShellExecuteExW(&execInfo));
    const wil::unique_handle process{execInfo.hProcess};

    // Get the process exit code.
    WI_VERIFY(WaitForSingleObject(process.get(), INFINITE) == WAIT_OBJECT_0);

    DWORD exitCode;
    THROW_IF_WIN32_BOOL_FALSE(GetExitCodeProcess(process.get(), &exitCode));
    return static_cast<int>(exitCode);
}

std::vector<DWORD> wsl::windows::common::wslutil::ListRunningProcesses()
{
    std::vector<DWORD> pids(1024);
    DWORD bytesReturned = 0;
    while (!EnumProcesses(pids.data(), (DWORD)pids.size() * sizeof(DWORD), &bytesReturned))
    {
        THROW_LAST_ERROR_IF(GetLastError() != ERROR_MORE_DATA);

        pids.resize(pids.size() * 2);
    }

    pids.resize(bytesReturned / sizeof(DWORD));

    return pids;
}

wsl::windows::common::wslutil::RepositoryReference wsl::windows::common::wslutil::RepositoryReference::Parse(const std::string& input)
{
    // See: https://github.com/distribution/reference/blob/ff14fafe2236e51c2894ac07d4bdfc778e96d682/normalize.go#L126

    constexpr auto legacyDomain = "index.docker.io";
    constexpr auto localhost = "localhost";

    auto slash = input.find('/');
    if (slash == std::string::npos)
    {
        return RepositoryReference{input, c_dockerHubDomain, std::format("{}{}", c_officialRepositoryPrefix, input)};
    }

    auto domain = input.substr(0, slash);
    auto path = input.substr(slash + 1);

    if (domain == legacyDomain)
    {
        domain = c_dockerHubDomain;
    }
    else if (domain != localhost && domain.find_first_of(".:") == std::string::npos && !std::ranges::any_of(domain, [](unsigned char e) {
                 return std::isupper(e);
             }))
    {
        domain = c_dockerHubDomain;
        path = input;
    }

    if (domain == c_dockerHubDomain && path.find('/') == std::string::npos)
    {
        path = std::format("{}{}", c_officialRepositoryPrefix, path);
    }

    return RepositoryReference{input, std::move(domain), std::move(path)};
}

std::string wsl::windows::common::wslutil::RepositoryReference::GetCanonical() const
{
    return std::format("{}/{}", Server, Path);
}

std::string wsl::windows::common::wslutil::RepositoryReference::GetFamiliar() const
{
    // See: https://github.com/distribution/reference/blob/ff14fafe2236e51c2894ac07d4bdfc778e96d682/normalize.go#L179

    if (Server != c_dockerHubDomain)
    {
        return GetCanonical();
    }

    // Only a single-component official repository drops its prefix, so "library/a/b" stays as is.
    const std::string_view path{Path};
    if (path.starts_with(c_officialRepositoryPrefix) && path.find('/', c_officialRepositoryPrefix.size()) == std::string_view::npos)
    {
        return std::string{path.substr(c_officialRepositoryPrefix.size())};
    }

    return Path;
}

std::pair<wil::unique_hfile, wil::unique_hfile> wsl::windows::common::wslutil::OpenAnonymousPipe(DWORD Size, bool ReadPipeOverlapped, bool WritePipeOverlapped)
{
    // Default to 4096 byte buffer, just like CreatePipe().
    if (Size == 0)
    {
        Size = 4096;
    }

    // Open the pipe device. Performing a relative open against this will
    // create an anonymous pipe.
    const wil::unique_hfile pipeDevice{
        CreateFileW(L"\\\\.\\pipe\\", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr)};

    THROW_LAST_ERROR_IF(!pipeDevice);

    LARGE_INTEGER timeout{};
    timeout.QuadPart = -10 * 1000 * 1000 * 120; // 120 seconds (doesn't actually matter)

    UNICODE_STRING empty{};
    OBJECT_ATTRIBUTES objectAttributes;
    InitializeObjectAttributes(&objectAttributes, &empty, 0, pipeDevice.get(), nullptr);

    IO_STATUS_BLOCK ioStatusBlock{};

    wil::unique_hfile readPipe;
    THROW_IF_NTSTATUS_FAILED(NtCreateNamedPipeFile(
        &readPipe,
        GENERIC_READ | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
        &objectAttributes,
        &ioStatusBlock,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        FILE_CREATE,
        ReadPipeOverlapped ? 0 : FILE_SYNCHRONOUS_IO_NONALERT,
        0,
        0,
        0,
        1,
        Size,
        Size,
        &timeout));

    InitializeObjectAttributes(&objectAttributes, &empty, 0, readPipe.get(), nullptr);

    wil::unique_hfile writePipe;
    THROW_IF_NTSTATUS_FAILED(NtOpenFile(
        &writePipe,
        GENERIC_WRITE | SYNCHRONIZE | FILE_READ_ATTRIBUTES,
        &objectAttributes,
        &ioStatusBlock,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        (WritePipeOverlapped ? 0 : FILE_SYNCHRONOUS_IO_NONALERT) | FILE_NON_DIRECTORY_FILE));

    return {std::move(readPipe), std::move(writePipe)};
}

bool wsl::windows::common::wslutil::IsVirtualMachinePlatformInstalled()
{
    // Note for Windows 11 22H2 and above builds: If hyper-v is installed but VMP platform isn't, HNS and vmcompute are
    // available but calls to HNS will fail if vfpext isn't installed.
    if (!wsl::windows::common::helpers::IsServicePresent(L"HNS") || !wsl::windows::common::helpers::IsServicePresent(L"vmcompute") ||
        (helpers::GetWindowsVersion().BuildNumber >= helpers::WindowsBuildNumbers::Nickel &&
         !wsl::windows::common::helpers::IsServicePresent(L"vfpext")))
    {
        return false;
    }

    try
    {
        return WslInstall::IsOptionalComponentInstalled(WslInstall::c_optionalFeatureNameVmp);
    }
    CATCH_LOG()

    return true;
}

wil::unique_handle wsl::windows::common::wslutil::OpenCallingProcess(_In_ DWORD access)
{
    wil::unique_handle caller{};
    const auto context = wsl::windows::common::wslutil::CoGetCallContext<ICallingProcessInfo>();
    if (context)
    {
        THROW_IF_FAILED(context->OpenCallerProcessHandle(access, &caller));
    }

    return caller;
}

void wsl::windows::common::wslutil::ParseIpv4Address(const char* Address, in_addr& Result)
{
    if (inet_pton(AF_INET, Address, &Result) != 1)
    {
        THROW_HR_WITH_USER_ERROR(E_INVALIDARG, wsl::shared::Localization::MessageInvalidIp(Address));
    }
}

void wsl::windows::common::wslutil::ParseIpv6Address(const char* Address, in_addr6& Result)
{
    if (inet_pton(AF_INET6, Address, &Result) != 1)
    {
        THROW_HR_WITH_USER_ERROR(E_INVALIDARG, wsl::shared::Localization::MessageInvalidIp(Address));
    }
}

std::tuple<uint32_t, uint32_t, uint32_t> wsl::windows::common::wslutil::ParseWslPackageVersion(_In_ const std::wstring& Version)
{
    const std::wregex pattern(L"(\\d+)\\.(\\d+)\\.(\\d+).*");
    std::wsmatch match;
    if (!std::regex_match(Version, match, pattern) || match.size() != 4)
    {
        THROW_HR_MSG(E_UNEXPECTED, "Failed to parse WSL package version: '%ls'", Version.c_str());
    }

    auto get = [&](int position) { return std::stoul(match.str(position)); };

    try
    {
        return std::make_tuple(get(1), get(2), get(3));
    }
    catch (const std::exception& e)
    {
        THROW_HR_MSG(E_UNEXPECTED, "Failed to parse WSL package version: '%ls', %hs", Version.c_str(), e.what());
    }
}

wsl::windows::common::wslutil::ImageReference wsl::windows::common::wslutil::ImageReference::Parse(const std::string& input)
{
    auto reference = TryParse(input);
    if (!reference.has_value())
    {
        THROW_HR_WITH_USER_ERROR(E_INVALIDARG, wsl::shared::Localization::MessageWslcInvalidImage(input.c_str()));
    }

    return std::move(reference.value());
}

std::optional<wsl::windows::common::wslutil::ImageReference> wsl::windows::common::wslutil::ImageReference::TryParse(const std::string& input)
{
    static const auto regex = BuildImageReferenceRegex();
    std::smatch match;
    if (!std::regex_match(input, match, regex))
    {
        return std::nullopt;
    }

    const auto& repo = match[1];
    const auto& tag = match[2];
    const auto& digest = match[3];

    THROW_HR_IF_MSG(E_UNEXPECTED, !repo.matched, "Unexpected regex match. Input: %hs", input.c_str());

    std::optional<std::string> tagValue;
    if (tag.matched)
    {
        tagValue = tag.str();
    }

    std::optional<std::string> digestValue;
    if (digest.matched)
    {
        digestValue = digest.str();
    }

    // Classify the reference the way the Docker CLI does, where a digest takes precedence over a tag.
    EnumReferenceFormat format = EnumReferenceFormatNone;
    if (digestValue.has_value())
    {
        format = EnumReferenceFormatDigest;
    }
    else if (tagValue.has_value())
    {
        format = EnumReferenceFormatTag;
    }

    return ImageReference{RepositoryReference::Parse(repo.str()), std::move(tagValue), std::move(digestValue), format};
}

std::string wsl::windows::common::wslutil::ImageReference::GetCanonical() const
{
    // Mirror the Docker CLI's client-side reference normalization so the result matches `docker pull` exactly.
    // See github.com/distribution/reference (normalize.go, reference.go) and github.com/docker/cli
    // (cli/command/image/pull.go). Docker's canonical string keeps both a tag and a digest when both are present.

    // A tag joins with ':' and a digest with '@'. A name-only reference (no tag and no digest) defaults to ":latest";
    // a digest-only reference is not name-only, so it keeps no tag (matching Docker's TagNameOnly).
    const std::string tag = Tag ? std::format(":{}", *Tag) : (Digest ? "" : ":latest");
    const std::string digest = Digest ? std::format("@{}", *Digest) : "";
    return std::format("{}{}{}", Repository.GetCanonical(), tag, digest);
}

void wsl::windows::common::wslutil::PrintSystemError(_In_ HRESULT result, _Inout_ FILE* const stream)
{
    fwprintf(stream, L"%ls\n", GetSystemErrorString(result).c_str());
}

void wsl::windows::common::wslutil::PrintMessageImpl(_In_ const std::wstring& message, _In_ va_list& args, _Inout_ FILE* const stream)
{
    vfwprintf(stream, message.c_str(), args);
    fputws(L"\n", stream);
}

void wsl::windows::common::wslutil::PrintMessageImpl(_In_ const std::wstring& message, _Inout_ FILE* const stream, ...)
{
    va_list arguments{};
    va_start(arguments, stream);
    auto vaEnd = wil::scope_exit([&arguments] { va_end(arguments); });
    PrintMessageImpl(message, arguments, stream);
}

void wsl::windows::common::wslutil::PrintMessage(_In_ const std::wstring& message, _Inout_ FILE* const stream)
{
    fwprintf(stream, L"%ls\n", message.c_str());
}

std::optional<std::wstring> wsl::windows::common::wslutil::ReadEnvironmentVariable(_In_ LPCWSTR Name)
{
    std::wstring value;
    const HRESULT hr = wil::GetEnvironmentVariableW(Name, value);
    if (hr == HRESULT_FROM_WIN32(ERROR_ENVVAR_NOT_FOUND))
    {
        return std::nullopt;
    }

    THROW_IF_FAILED(hr);
    return value;
}

void wsl::windows::common::wslutil::SetCrtEncoding(int Mode)
{
    // Configure the CRT to manipulate text as the specified mode.
    auto setMode = [](FILE* stream, int Mode) {
        const auto fileNumber = _fileno(stream);
        if (fileNumber >= 0)
        {
            WI_VERIFY(_setmode(fileNumber, Mode) != -1);
        }
    };

    setMode(stdin, Mode);
    setMode(stdout, Mode);
    setMode(stderr, Mode);

    // Set the locale to the current environment's default locale for regional
    // formatting (numeric, time, collation), then override LC_CTYPE to UTF-8
    // so that narrow-to-wide conversions (e.g. %hs in wprintf) correctly decode
    // UTF-8 multi-byte sequences from Linux/container processes.
    WI_VERIFY(_wsetlocale(LC_ALL, L"") != NULL);
    if (Mode == _O_U8TEXT)
    {
        WI_VERIFY(_wsetlocale(LC_CTYPE, L".UTF-8") != NULL);
    }
}

void wsl::windows::common::wslutil::SetThreadDescription(LPCWSTR Name)
{
    LOG_IF_FAILED(::SetThreadDescription(GetCurrentThread(), Name));
}

wil::unique_hlocal_string wsl::windows::common::wslutil::SidToString(_In_ PSID UserSid)
{
    wil::unique_hlocal_string sid;
    THROW_LAST_ERROR_IF(!ConvertSidToStringSid(UserSid, &sid));

    return sid;
}

WSLCHandle wsl::windows::common::wslutil::ToCOMOutputHandle(HANDLE Handle, DWORD Access)
{
    wil::unique_handle duplicatedHandle{DuplicateHandle(Handle, Access)};

    // N.B. COM closes the handle when returning an out parameter.
    // The return value of this method should always be passed to a COM out parameter.
    auto comHandle = ToCOMInputHandle(duplicatedHandle.release());

    return comHandle;
}

WSLCHandle wsl::windows::common::wslutil::ToCOMOutputHandle(HANDLE Handle, DWORD Access, WSLCHandleType Type)
{
    wil::unique_handle duplicatedHandle{DuplicateHandle(Handle, Access)};

    // N.B. COM closes the handle when returning an out parameter.
    // The return value of this method should always be passed to a COM out parameter.
    switch (Type)
    {
    case WSLCHandleTypeFile:
        return WSLCHandle{.Type = WSLCHandleTypeFile, .Handle = {.File = duplicatedHandle.release()}};
    case WSLCHandleTypePipe:
        return WSLCHandle{.Type = WSLCHandleTypePipe, .Handle = {.Pipe = duplicatedHandle.release()}};
    case WSLCHandleTypeSocket:
        return WSLCHandle{.Type = WSLCHandleTypeSocket, .Handle = {.Socket = duplicatedHandle.release()}};
    default:
        THROW_HR_MSG(HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED), "Unsupported handle type: %d", static_cast<int>(Type));
    }
}

WSLCHandle wsl::windows::common::wslutil::ToCOMInputHandle(HANDLE Handle)
{
    auto type = GetFileType(Handle);
    if (type == FILE_TYPE_PIPE)
    {
        int socketType{};
        int len = sizeof(socketType);

        // N.B. FILE_TYPE_PIPE can describe a pipe, a named pipe, or a socket.
        // Check for a named pipe first, since getsockopt() can return success for a named pipe.

        if (GetNamedPipeInfo(Handle, nullptr, nullptr, nullptr, nullptr))
        {
            return WSLCHandle{.Type = WSLCHandleTypePipe, .Handle = {.Pipe = Handle}};
        }
        else if (getsockopt(reinterpret_cast<SOCKET>(Handle), SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&socketType), &len) == 0)
        {
            return WSLCHandle{.Type = WSLCHandleTypeSocket, .Handle = {.Socket = Handle}};
        }
        else
        {
            return WSLCHandle{.Type = WSLCHandleTypePipe, .Handle = {.Pipe = Handle}};
        }
    }
    else if (type == FILE_TYPE_DISK)
    {
        return WSLCHandle{.Type = WSLCHandleTypeFile, .Handle = {.File = Handle}};
    }
    else
    {
        THROW_HR_MSG(HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED), "Unsupported handle type: %d", type);
    }
}

winrt::Windows::Management::Deployment::PackageVolume wsl::windows::common::wslutil::GetSystemVolume()
try
{
    const auto packageManager = winrt::Windows::Management::Deployment::PackageManager();
    const auto volumes = packageManager.FindPackageVolumes();
    for (auto volume : volumes)
    {
        if (volume.IsSystemVolume())
        {
            return volume;
        }
    }

    WSL_LOG("GetSystemVolumeNotFound");
    return nullptr;
}
catch (...)
{
    LOG_CAUGHT_EXCEPTION();
    return nullptr;
}

std::string wsl::windows::common::wslutil::Base64Encode(const std::string& input)
{
    DWORD base64Size = 0;
    THROW_IF_WIN32_BOOL_FALSE(CryptBinaryToStringA(
        reinterpret_cast<const BYTE*>(input.c_str()), static_cast<DWORD>(input.size()), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &base64Size));

    auto buffer = std::make_unique<char[]>(base64Size);
    THROW_IF_WIN32_BOOL_FALSE(CryptBinaryToStringA(
        reinterpret_cast<const BYTE*>(input.c_str()),
        static_cast<DWORD>(input.size()),
        CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
        buffer.get(),
        &base64Size));

    return std::string(buffer.get());
}

std::string wsl::windows::common::wslutil::Base64Decode(const std::string& encoded)
{
    DWORD size = 0;
    THROW_IF_WIN32_BOOL_FALSE(CryptStringToBinaryA(
        encoded.c_str(), static_cast<DWORD>(encoded.size()), CRYPT_STRING_BASE64, nullptr, &size, nullptr, nullptr));

    std::string result(size, '\0');
    THROW_IF_WIN32_BOOL_FALSE(CryptStringToBinaryA(
        encoded.c_str(), static_cast<DWORD>(encoded.size()), CRYPT_STRING_BASE64, reinterpret_cast<BYTE*>(result.data()), &size, nullptr, nullptr));

    result.resize(size);
    return result;
}

std::string wsl::windows::common::wslutil::BuildRegistryAuthHeader(const std::string& username, const std::string& password)
{
    nlohmann::json authJson = {{"username", username}, {"password", password}};
    return Base64Encode(authJson.dump());
}

std::string wsl::windows::common::wslutil::BuildRegistryAuthHeader(const std::string& identityToken)
{
    nlohmann::json authJson = {{"identitytoken", identityToken}};
    return Base64Encode(authJson.dump());
}

std::map<std::string, std::string> wsl::windows::common::wslutil::ParseKeyValuePairs(const KeyValuePair* pairs, ULONG count, LPCSTR reservedKey)
{
    THROW_HR_IF(E_POINTER, count > 0 && pairs == nullptr);

    std::map<std::string, std::string> result;

    for (ULONG i = 0; i < count; i++)
    {
        THROW_HR_IF_NULL_MSG(E_INVALIDARG, pairs[i].Key, "Key at index %lu is null", i);
        THROW_HR_IF_NULL_MSG(E_INVALIDARG, pairs[i].Value, "Value at index %lu is null", i);

        if (reservedKey != nullptr)
        {
            THROW_HR_IF_MSG(E_INVALIDARG, strcmp(pairs[i].Key, reservedKey) == 0, "Key '%hs' is reserved", reservedKey);
        }

        THROW_HR_IF_MSG(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), result.contains(pairs[i].Key), "Duplicate key: '%hs'", pairs[i].Key);

        result[pairs[i].Key] = pairs[i].Value;
    }

    return result;
}

std::map<std::string, std::vector<std::string>> wsl::windows::common::wslutil::ParseKeyMultiValuePairs(const KeyValuePair* pairs, ULONG count)
{
    THROW_HR_IF(E_POINTER, count > 0 && pairs == nullptr);

    std::map<std::string, std::vector<std::string>> result;

    for (ULONG i = 0; i < count; i++)
    {
        THROW_HR_IF_NULL_MSG(E_POINTER, pairs[i].Key, "Key at index %lu is null", i);
        THROW_HR_IF_NULL_MSG(E_POINTER, pairs[i].Value, "Value at index %lu is null", i);

        result[pairs[i].Key].emplace_back(pairs[i].Value);
    }

    return result;
}
