// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <string_view>

namespace wsl::windows::wslc::services {

// An immutable, operation-local snapshot. Missing registries resolve anonymously, never through saved credentials.
class RegistryAuthFile
{
public:
    static RegistryAuthFile Load(const std::filesystem::path& path);
    static RegistryAuthFile Parse(std::string_view content);

    std::string Resolve(const std::string& serverAddress) const;
    const std::string& DockerConfig() const;

private:
    std::map<std::string, std::string> m_headers;
    std::string m_dockerConfig;
};

} // namespace wsl::windows::wslc::services
