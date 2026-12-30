// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "RegistryAuthFile.h"
#include "wslutil.h"

#include <set>
#include <vector>

using namespace wsl::shared;
using namespace wsl::windows::common::wslutil;
using namespace wsl::windows::wslc::services;

namespace {

constexpr size_t c_maxAuthFileSize = 1024 * 1024;
// Normalizing plain username/password fields into Docker's base64 auth field can enlarge the wire payload.
constexpr size_t c_maxConfigSize = 2 * c_maxAuthFileSize;
constexpr auto c_dockerHub = "https://index.docker.io/v1/";

void RequireValid(bool valid)
{
    THROW_HR_WITH_USER_ERROR_IF(WSL_E_INVALID_JSON, Localization::WSLCCLI_AuthFileInvalid(), !valid);
}

std::string NormalizeRegistry(std::string server)
{
    std::ranges::transform(server, server.begin(), [](unsigned char ch) {
        return static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch);
    });

    if (server.starts_with("https://"))
    {
        server.erase(0, 8);
    }
    else if (server.starts_with("http://"))
    {
        server.erase(0, 7);
    }

    const auto slash = server.find('/');
    const auto host = server.substr(0, slash);
    RequireValid(!host.empty() && host.find_first_of("\\@?# \t\r\n") == std::string::npos && host.find('\0') == std::string::npos);

    if (host == "docker.io" || host == "index.docker.io" || host == "registry-1.docker.io")
    {
        RequireValid(slash == std::string::npos || server.substr(slash) == "/" || server.substr(slash) == "/v1/");
        return c_dockerHub;
    }

    // Repository-scoped Podman entries are not registry credentials and must not be widened to a whole registry.
    RequireValid(slash == std::string::npos || server.substr(slash) == "/");
    return host;
}

std::string ReadString(const nlohmann::json& object, const char* key)
{
    const auto entry = object.find(key);
    if (entry == object.end())
    {
        return {};
    }

    RequireValid(entry->is_string());
    auto value = entry->get<std::string>();
    RequireValid(value.find('\0') == std::string::npos);
    return value;
}

} // namespace

RegistryAuthFile RegistryAuthFile::Load(const std::filesystem::path& path)
{
    wil::unique_hfile file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file)
    {
        const auto error = HRESULT_FROM_WIN32(GetLastError());
        THROW_HR_WITH_USER_ERROR(error, Localization::MessageWslcFailedToOpenFile(path, GetSystemErrorString(error)));
    }

    FILE_STANDARD_INFO info{};
    THROW_IF_WIN32_BOOL_FALSE(GetFileInformationByHandleEx(file.get(), FileStandardInfo, &info, sizeof(info)));
    RequireValid(!info.Directory && info.EndOfFile.QuadPart > 0 && info.EndOfFile.QuadPart <= static_cast<LONGLONG>(c_maxAuthFileSize));

    std::string content(static_cast<size_t>(info.EndOfFile.QuadPart), '\0');
    DWORD read{};
    THROW_IF_WIN32_BOOL_FALSE(ReadFile(file.get(), content.data(), static_cast<DWORD>(content.size()), &read, nullptr));
    RequireValid(read == content.size());
    return Parse(content);
}

RegistryAuthFile RegistryAuthFile::Parse(std::string_view content)
{
    RequireValid(!content.empty() && content.size() <= c_maxConfigSize);

    // Never include a parser exception or input fragment in diagnostics: either can contain credentials.
    std::vector<std::set<std::string>> objectKeys;
    const auto rejectDuplicateKeys = [&](int, nlohmann::json::parse_event_t event, nlohmann::json& value) {
        switch (event)
        {
        case nlohmann::json::parse_event_t::object_start:
            objectKeys.emplace_back();
            break;
        case nlohmann::json::parse_event_t::key:
            RequireValid(objectKeys.back().insert(value.get<std::string>()).second);
            break;
        case nlohmann::json::parse_event_t::object_end:
            objectKeys.pop_back();
            break;
        default:
            break;
        }

        return true;
    };
    const auto input = nlohmann::json::parse(content, rejectDuplicateKeys, false);
    RequireValid(input.is_object());
    RequireValid(ReadString(input, "credsStore").empty());
    if (const auto helpers = input.find("credHelpers"); helpers != input.end())
    {
        RequireValid(helpers->is_object() && helpers->empty());
    }

    const auto auths = input.find("auths");
    RequireValid(auths != input.end() && auths->is_object());

    RegistryAuthFile result;
    auto configAuths = nlohmann::json::object();
    for (const auto& [server, entry] : auths->items())
    {
        RequireValid(entry.is_object());
        const auto key = NormalizeRegistry(server);
        auto username = ReadString(entry, "username");
        auto password = ReadString(entry, "password");
        const auto identityToken = ReadString(entry, "identitytoken");
        const auto encoded = ReadString(entry, "auth");
        RequireValid(ReadString(entry, "registrytoken").empty());

        if (!encoded.empty())
        {
            std::string decoded;
            const auto decodeResult = wil::ResultFromException([&]() { decoded = Base64Decode(encoded); });
            RequireValid(SUCCEEDED(decodeResult));
            RequireValid(Base64Encode(decoded) == encoded && decoded.find('\0') == std::string::npos);
            const auto separator = decoded.find(':');
            RequireValid(separator != std::string::npos);
            RequireValid(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, decoded.data(), static_cast<int>(decoded.size()), nullptr, 0) > 0);
            username = decoded.substr(0, separator);
            password = decoded.substr(separator + 1);
        }

        nlohmann::json configEntry;
        std::string header;
        if (!identityToken.empty())
        {
            header = BuildRegistryAuthHeader(identityToken);
            configEntry = {{"identitytoken", identityToken}};
        }
        else
        {
            RequireValid(username.find(':') == std::string::npos);
            header = BuildRegistryAuthHeader(username, password);
            configEntry = nlohmann::json::object();
            if (!username.empty() || !password.empty())
            {
                configEntry["auth"] = Base64Encode(username + ":" + password);
            }
        }

        RequireValid(result.m_headers.emplace(key, std::move(header)).second);
        configAuths[key] = std::move(configEntry);
    }

    // Do not forward arbitrary Docker settings, helper commands, or caller-selected filesystem paths.
    result.m_dockerConfig = nlohmann::json{{"auths", std::move(configAuths)}}.dump();
    return result;
}

std::string RegistryAuthFile::Resolve(const std::string& serverAddress) const
{
    const auto entry = m_headers.find(NormalizeRegistry(serverAddress));
    return entry == m_headers.end() ? BuildRegistryAuthHeader("", "") : entry->second;
}

const std::string& RegistryAuthFile::DockerConfig() const
{
    return m_dockerConfig;
}
