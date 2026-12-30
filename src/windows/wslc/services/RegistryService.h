/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    RegistryService.h

Abstract:

    This file contains the RegistryService definition

--*/
#pragma once

#include "ICredentialStorage.h"
#include "SessionModel.h"

namespace wsl::windows::wslc::services {

// High-level registry authentication service.
// Delegates credential persistence to ICredentialStorage (selected via OpenCredentialStorage).
class RegistryService
{
public:
    static void Store(const std::string& serverAddress, const std::string& username, const std::string& secret);
    static std::string Get(const std::string& serverAddress);
    static void Erase(const std::string& serverAddress);
    static std::vector<std::wstring> List();

    // Returns every saved credential as a JSON object mapping server address to auth config, or an
    // empty string when there are no saved credentials.
    static std::string GetAllAuthConfigs();

    static std::pair<std::string, std::string> Authenticate(
        wsl::windows::wslc::models::Session& session, const std::string& serverAddress, const std::string& username, const std::string& password);

    // Default registry server address used when no explicit server is provided.
    static constexpr auto DefaultServer = "https://index.docker.io/v1/";
};

} // namespace wsl::windows::wslc::services
