/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    WslSecurity.cpp

Abstract:

    This file contains WSL Core security function definitions.

--*/

#include "precomp.h"
#include "WslSecurity.h"

std::unique_ptr<wsl::windows::common::security::privilege_context> wsl::windows::common::security::AcquirePrivilege(_In_ LPCWSTR privilegeName)
{
    // Open the token of the current process.
    wil::unique_handle token;
    THROW_IF_WIN32_BOOL_FALSE(::OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token));

    auto luid = EnableTokenPrivilege(token.get(), privilegeName);
    return std::make_unique<wsl::windows::common::security::privilege_context>(std::move(token), luid);
}

std::vector<std::unique_ptr<wsl::windows::common::security::privilege_context>> wsl::windows::common::security::AcquirePrivileges(
    _In_ const std::vector<LPCWSTR>& privilegeNames)
{
    std::vector<std::unique_ptr<wsl::windows::common::security::privilege_context>> context;
    for (const auto* name : privilegeNames)
    {
        context.emplace_back(AcquirePrivilege(name));
    }

    return context;
}

void wsl::windows::common::security::ApplyProcessMitigationPolicies()
{
    PROCESS_MITIGATION_DYNAMIC_CODE_POLICY codePolicy{};
    codePolicy.AllowRemoteDowngrade = false;
    codePolicy.AllowThreadOptOut = false;
    codePolicy.ProhibitDynamicCode = true;
    LOG_IF_WIN32_BOOL_FALSE(SetProcessMitigationPolicy(ProcessDynamicCodePolicy, &codePolicy, sizeof(codePolicy)));

    // Note: Enabling PROCESS_MITIGATION_SYSTEM_CALL_DISABLE_POLICY::DisallowWin32kSystemCalls
    // breaks the service initialization logic (CoInitializeSecurity fails).

    PROCESS_MITIGATION_FONT_DISABLE_POLICY fontPolicy{};
    fontPolicy.DisableNonSystemFonts = true;
    LOG_IF_WIN32_BOOL_FALSE(SetProcessMitigationPolicy(ProcessFontDisablePolicy, &fontPolicy, sizeof(fontPolicy)));

    PROCESS_MITIGATION_IMAGE_LOAD_POLICY loadPolicy{};
    loadPolicy.PreferSystem32Images = true;
    LOG_IF_WIN32_BOOL_FALSE(SetProcessMitigationPolicy(ProcessImageLoadPolicy, &loadPolicy, sizeof(loadPolicy)));

    // Note: Enabling PROCESS_MITIGATION_REDIRECTION_TRUST_POLICY::EnforceRedirectionTrust can break MSIX based distributions
    // and should not be enabled.
    // See: https://github.com/microsoft/WSL/issues/41737 .
}

SECURITY_DESCRIPTOR wsl::windows::common::security::CreateSecurityDescriptor(_In_ PSID userSid)
{
    SECURITY_DESCRIPTOR sd{};
    THROW_IF_WIN32_BOOL_FALSE(InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION));
    THROW_IF_WIN32_BOOL_FALSE(SetSecurityDescriptorOwner(&sd, userSid, false));
    return sd;
}

wil::unique_handle wsl::windows::common::security::CreateRestrictedToken(_In_ HANDLE token)
{
    // N.B. These operations must be done while impersonating the user to avoid
    //      accidentally raising the integrity level.
    auto runAsUser = wil::impersonate_token(token);

    // Get the thread token with appropriate access rights.
    wil::unique_handle newToken{};
    THROW_IF_WIN32_BOOL_FALSE(::OpenThreadToken(
        ::GetCurrentThread(), (TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT | TOKEN_ASSIGN_PRIMARY), TRUE, &newToken));

    // Create a restricted token with only the SeChangeNotifyPrivilege privilege.
    wil::unique_handle restrictedToken{};
    THROW_IF_WIN32_BOOL_FALSE(::CreateRestrictedToken(newToken.get(), DISABLE_MAX_PRIVILEGE, 0, NULL, 0, NULL, 0, NULL, &restrictedToken));

    // Drop the token down to medium integrity level.
    auto [sid, sidBuffer] = wsl::windows::common::security::CreateSid(SECURITY_MANDATORY_LABEL_AUTHORITY, SECURITY_MANDATORY_MEDIUM_RID);
    TOKEN_MANDATORY_LABEL tokenLabel{};
    tokenLabel.Label.Attributes = SE_GROUP_INTEGRITY;
    tokenLabel.Label.Sid = sid;
    THROW_IF_WIN32_BOOL_FALSE(::SetTokenInformation(restrictedToken.get(), TokenIntegrityLevel, &tokenLabel, sizeof(tokenLabel)));
    return restrictedToken;
}

void wsl::windows::common::security::ConfigureForCOMImpersonation(IUnknown* Instance)
{
    wil::com_ptr_nothrow<IClientSecurity> clientSecurity;
    THROW_IF_FAILED(Instance->QueryInterface(IID_PPV_ARGS(&clientSecurity)));

    // Get the current proxy blanket settings.
    DWORD authnSvc, authzSvc, authnLvl, capabilities;
    THROW_IF_FAILED(clientSecurity->QueryBlanket(Instance, &authnSvc, &authzSvc, NULL, &authnLvl, NULL, NULL, &capabilities));

    // Make sure that dynamic cloaking is used.
    WI_ClearFlag(capabilities, EOAC_STATIC_CLOAKING);
    WI_SetFlag(capabilities, EOAC_DYNAMIC_CLOAKING);
    THROW_IF_FAILED(clientSecurity->SetBlanket(Instance, authnSvc, authzSvc, NULL, authnLvl, RPC_C_IMP_LEVEL_IMPERSONATE, NULL, capabilities));
}

LUID wsl::windows::common::security::EnableTokenPrivilege(_Inout_ HANDLE token, _In_ LPCWSTR privilegeName)
{
    // Convert privilege name to an LUID.
    LUID luid{};
    THROW_IF_WIN32_BOOL_FALSE(::LookupPrivilegeValueW(nullptr, privilegeName, &luid));

    TOKEN_PRIVILEGES newState{};
    newState.PrivilegeCount = 1;
    newState.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    newState.Privileges[0].Luid = luid;
    THROW_IF_WIN32_BOOL_FALSE(::AdjustTokenPrivileges(token, FALSE, &newState, 0, nullptr, nullptr));

    return luid;
}

std::pair<PSID, std::vector<char>> wsl::windows::common::security::GetAccountSid(_In_ PCWSTR accountName)
{
    DWORD sidSize{};
    DWORD domainNameSize{};
    SID_NAME_USE sidType{};
    THROW_LAST_ERROR_IF(
        !LookupAccountNameW(nullptr, accountName, nullptr, &sidSize, nullptr, &domainNameSize, &sidType) &&
        GetLastError() != ERROR_INSUFFICIENT_BUFFER);

    std::vector<char> buffer(sidSize);
    std::wstring domainName(domainNameSize, L'\0');
    THROW_IF_WIN32_BOOL_FALSE(LookupAccountNameW(nullptr, accountName, buffer.data(), &sidSize, domainName.data(), &domainNameSize, &sidType));

    PSID sid = buffer.data();
    return std::make_pair(sid, std::move(buffer));
}

std::pair<PSID, std::vector<char>> wsl::windows::common::security::GetWslServiceSid()
{
    return wsl::windows::common::security::GetAccountSid(L"NT SERVICE\\WslService");
}

DWORD wsl::windows::common::security::GetUserBasicIntegrityLevel(_In_ HANDLE token)
{
    // Get the integrity level.
    const auto label = wil::get_token_information<TOKEN_MANDATORY_LABEL>(token);
    DWORD BasicIntegrityLevel =
        *GetSidSubAuthority(label->Label.Sid, static_cast<UCHAR>(*::GetSidSubAuthorityCount(label->Label.Sid) - 1));

    // Convert the range of medium integrity level to a single level.
    if ((BasicIntegrityLevel >= SECURITY_MANDATORY_MEDIUM_RID) && (BasicIntegrityLevel < SECURITY_MANDATORY_HIGH_RID))
    {
        BasicIntegrityLevel = SECURITY_MANDATORY_MEDIUM_RID;
    }

    return BasicIntegrityLevel;
}

bool wsl::windows::common::security::IsTokenElevated(_In_ HANDLE token)
{
    return (GetUserBasicIntegrityLevel(token) == SECURITY_MANDATORY_HIGH_RID);
}

wil::unique_handle wsl::windows::common::security::GetUserToken(_In_ TOKEN_TYPE tokenType, _In_ RPC_BINDING_HANDLE handle)
{
    wil::unique_handle contextToken;

    // Start by impersonating the caller and getting their token-user data out.
    {
        std::variant<int, wil::unique_coreverttoself_call, unique_revert_to_self> runAsClient;

        if (handle == nullptr)
        {
            runAsClient = wil::CoImpersonateClient();
        }
        else
        {
            runAsClient = RpcImpersonateCaller(handle);
        }

        THROW_IF_WIN32_BOOL_FALSE(::OpenThreadToken(GetCurrentThread(), TOKEN_DUPLICATE | TOKEN_READ, TRUE, &contextToken));
    }

    wil::unique_handle newToken;
    THROW_IF_WIN32_BOOL_FALSE(::DuplicateTokenEx(
        contextToken.get(),
        TOKEN_DUPLICATE | TOKEN_IMPERSONATE | TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES | TOKEN_ADJUST_DEFAULT,
        nullptr,
        SecurityImpersonation,
        tokenType,
        &newToken));

    // If the token integrity level is system, reduce it to high integrity level. The VM worker process runs at
    // high integrity level and objects created with a higher integrity level token may be inaccessible.
    if (GetUserBasicIntegrityLevel(newToken.get()) == SECURITY_MANDATORY_SYSTEM_RID)
    {
        auto [sid, sidBuffer] = wsl::windows::common::security::CreateSid(SECURITY_MANDATORY_LABEL_AUTHORITY, SECURITY_MANDATORY_HIGH_RID);
        TOKEN_MANDATORY_LABEL tokenLabel{};
        tokenLabel.Label.Attributes = SE_GROUP_INTEGRITY;
        tokenLabel.Label.Sid = sid;
        THROW_IF_WIN32_BOOL_FALSE(::SetTokenInformation(newToken.get(), TokenIntegrityLevel, &tokenLabel, sizeof(tokenLabel)));
    }

    return newToken;
}

bool wsl::windows::common::security::IsTokenLocalSystem(_In_opt_ HANDLE token)
{
    auto [sid, sidBuffer] = wsl::windows::common::security::CreateSid(SECURITY_NT_AUTHORITY, SECURITY_LOCAL_SYSTEM_RID);

    BOOL member{};
    THROW_IF_WIN32_BOOL_FALSE(::CheckTokenMembership(token, sid, &member));

    return member ? true : false;
}

wsl::windows::common::security::unique_revert_to_self wsl::windows::common::security::RpcImpersonateCaller(_In_ RPC_BINDING_HANDLE handle)
{
    THROW_IF_WIN32_ERROR(static_cast<DWORD>(RpcImpersonateClient(handle)));

    return {};
}
