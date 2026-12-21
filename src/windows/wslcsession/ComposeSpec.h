/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ComposeSpec.h

Abstract:

    Defines the parsed representation of a compose file.

--*/

#pragma once

#include "ComposeEnvironment.h"
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace wsl::windows::service::wslc {

struct ComposeContainerDefinition
{
    std::string ServiceName;
    std::string Name;
    std::string Image;
    std::vector<std::string> Command;
    std::vector<std::string> Environment;
    std::string WorkingDirectory;

    struct Volume
    {
        std::optional<std::wstring> HostPath;
        std::string Name;
        std::string ContainerPath;
        bool ReadOnly{};
    };

    struct Port
    {
        uint16_t HostPort{};
        uint16_t ContainerPort{};
    };

    std::vector<Volume> Volumes;
    std::vector<Port> Ports;
};

struct ComposeSpecDocument
{
    std::filesystem::path SourcePath;
    // Relative bind mount sources resolve against this directory.
    std::filesystem::path BaseDirectory;
    std::string Content;
};

struct ComposeSpec
{
    std::vector<ComposeContainerDefinition> Containers;

    // Top-level 'name' property from the last document that declares one; empty when none do.
    std::string DeclaredProjectName;

    std::string ProjectName;

    // Variable references in values are replaced using variables before documents merge.
    static ComposeSpec Parse(const std::vector<ComposeSpecDocument>& documents, const ComposeVariables& variables);
};

} // namespace wsl::windows::service::wslc
