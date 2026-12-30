/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    RegistryService.cpp

Abstract:

    This file contains the RegistryService implementation

--*/

#include "RegistryService.h"
#include "wslc_schema.h"
#include <wslutil.h>

using namespace wsl::windows::common::wslutil;
using wsl::windows::common::ExecutionContext;
namespace wslc_schema = wsl::windows::common::wslc_schema;

namespace {

std::string ResolveCredentialKey(const std::string& serverAddress)
{
    auto input = serverAddress;

    // Strip scheme
    if (auto pos = input.find("://"); pos != std::string::npos)
    {
        input = input.substr(pos + 3);
    }

    // Strip path
    if (auto pos = input.find('/'); pos != std::string::npos)
    {
        input = input.substr(0, pos);
    }

    // Map Docker Hub aliases to canonical key.
    if (input == "docker.io" || input == "index.docker.io")
    {
        return wsl::windows::wslc::services::RegistryService::DefaultServer;
    }

    return input;
}
} // namespace

namespace wsl::windows::wslc::services {

// Sentinel username matching Docker's convention for identity-token credentials.
static constexpr auto TokenUsername = "<token>";

void RegistryService::Store(const std::string& serverAddress, const std::string& username, const std::string& secret)
{
    THROW_HR_IF(E_INVALIDARG, serverAddress.empty());
    THROW_HR_IF(E_INVALIDARG, secret.empty());

    auto storage = OpenCredentialStorage();
    storage->Store(ResolveCredentialKey(serverAddress), username, secret);
}

std::string RegistryService::Get(const std::string& serverAddress)
{
    auto storage = OpenCredentialStorage();
    auto key = ResolveCredentialKey(serverAddress);
    auto [username, secret] = storage->Get(key);

    if (username == TokenUsername)
    {
        return BuildRegistryAuthHeader(secret);
    }

    return BuildRegistryAuthHeader(username, secret);
}

void RegistryService::Erase(const std::string& serverAddress)
{
    THROW_HR_IF(E_INVALIDARG, serverAddress.empty());

    auto storage = OpenCredentialStorage();
    storage->Erase(ResolveCredentialKey(serverAddress));
}

std::vector<std::wstring> RegistryService::List()
{
    auto storage = OpenCredentialStorage();
    return storage->List();
}

std::string RegistryService::GetAllAuthConfigs()
try
{
    wslc_schema::RegistryAuthConfigs authConfigs;
    for (auto& [server, credential] : OpenCredentialStorage()->GetAll())
    {
        auto& [username, secret] = credential;
        if (secret.empty())
        {
            continue;
        }

        if (username == TokenUsername)
        {
            authConfigs.auths[server] = {.identitytoken = std::move(secret)};
        }
        else
        {
            authConfigs.auths[server] = {.username = std::move(username), .password = std::move(secret)};
        }
    }

    return authConfigs.auths.empty() ? std::string{} : wsl::shared::ToJson(authConfigs);
}
catch (...)
{
    // An unreadable credential store must not block builds that don't need credentials.
    const auto result = wil::ResultFromCaughtException();
    LOG_CAUGHT_EXCEPTION();

    std::wstring error;
    if (auto* context = ExecutionContext::Current(); context != nullptr && context->ReportedError().has_value())
    {
        error = ErrorToString(context->ReportedError().value()).Message;

        // The failure is handled here, so it must not be reported as the cause of a later error.
        context->ClearError();
    }

    if (error.empty())
    {
        error = GetErrorString(result);
    }

    EMIT_USER_WARNING(wsl::shared::Localization::WSLCCLI_BuildSavedLoginsUnavailable(error));
    return {};
}

std::pair<std::string, std::string> RegistryService::Authenticate(
    wsl::windows::wslc::models::Session& session, const std::string& serverAddress, const std::string& username, const std::string& password)
{
    wil::unique_cotaskmem_ansistring identityToken;
    THROW_IF_FAILED(session.Get()->Authenticate(serverAddress.c_str(), username.c_str(), password.c_str(), &identityToken));

    // If the registry returned an identity token, use it. Otherwise fall back to username/password.
    if (identityToken && strlen(identityToken.get()) > 0)
    {
        return {TokenUsername, identityToken.get()};
    }

    return {username, password};
}

} // namespace wsl::windows::wslc::services
