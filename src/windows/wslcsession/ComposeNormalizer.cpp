// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "ComposeNormalizer.h"
#include "wslutil.h"
#include <set>

using wsl::shared::Localization;
using wsl::windows::common::wslutil::ValidateName;

namespace wsl::windows::service::wslc {

namespace {

    std::string SanitizeProjectName(std::string_view name)
    {
        std::string result{name};
        std::ranges::transform(result, result.begin(), [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
        std::erase_if(result, [](unsigned char value) { return !std::isalnum(value) && value != '-' && value != '_'; });
        while (!result.empty() && !std::isalnum(static_cast<unsigned char>(result.front())))
        {
            result.erase(result.begin());
        }

        return result;
    }

    std::string NormalizeProjectName(std::string_view name)
    {
        auto result = SanitizeProjectName(name);
        THROW_HR_WITH_USER_ERROR_IF(
            E_INVALIDARG,
            Localization::MessageWslcComposeProjectNameInvalid(std::string{name}, WSLC_MAX_COMPOSE_PROJECT_NAME_LENGTH),
            result.empty() || result.size() > WSLC_MAX_COMPOSE_PROJECT_NAME_LENGTH);
        return result;
    }

    std::string ResolveProjectName(const ComposeDocuments& documents, const ComposeSpec& spec)
    {
        if (documents.ExplicitProjectName.has_value())
        {
            return NormalizeProjectName(*documents.ExplicitProjectName);
        }

        // A declared name that normalizes to an empty string falls back to the project directory.
        if (!SanitizeProjectName(spec.DeclaredProjectName).empty())
        {
            return NormalizeProjectName(spec.DeclaredProjectName);
        }

        auto projectDirectory = documents.ProjectDirectory.lexically_normal();
        if (projectDirectory.filename().empty())
        {
            projectDirectory = projectDirectory.parent_path();
        }

        return NormalizeProjectName(wsl::shared::string::WideToMultiByte(projectDirectory.filename().wstring()));
    }

} // namespace

ComposeSpec ComposeNormalizer::Normalize(const ComposeDocuments& documents, const ComposeProjectSelection& selection)
{
    THROW_HR_IF(E_INVALIDARG, documents.ProjectDirectory.empty());
    THROW_HR_IF(E_INVALIDARG, documents.Documents.size() != 1);
    ValidateSelection(selection);

    const auto& document = documents.Documents.front();
    THROW_HR_IF(E_INVALIDARG, document.SourcePath.empty());
    THROW_HR_IF(E_INVALIDARG, document.BaseDirectory.empty());
    THROW_HR_IF(E_INVALIDARG, document.Content.empty());

    // Interpretation consumes the captured snapshot; source paths provide document context.
    // yaml-cpp detects the document encoding from the original bytes and any byte-order mark.
    const std::string content(reinterpret_cast<const char*>(document.Content.data()), document.Content.size());
    auto spec = ComposeSpec::Parse(document.SourcePath, document.BaseDirectory, content);

    spec.ProjectName = ResolveProjectName(documents, spec);
    ValidateName(DefaultNetworkName(spec.ProjectName).c_str(), WSLC_MAX_NETWORK_NAME_LENGTH);
    std::set<std::string> containerNames;
    for (auto& container : spec.Containers)
    {
        // Each service name is registered as a network alias, including when its container name is explicit.
        THROW_HR_WITH_USER_ERROR_IF(
            E_INVALIDARG,
            Localization::MessageWslcComposeServiceNameInvalid(container.ServiceName),
            container.ServiceName.empty() || !std::ranges::all_of(container.ServiceName, [](unsigned char value) {
                return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') || (value >= '0' && value <= '9') ||
                       value == '.' || value == '_' || value == '-';
            }));

        if (container.Name.empty())
        {
            container.Name = std::format("{}-{}-1", spec.ProjectName, container.ServiceName);
        }

        // Container APIs consume null-terminated names.
        THROW_HR_WITH_USER_ERROR_IF(
            E_INVALIDARG, wsl::shared::Localization::MessageWslcInvalidName(container.Name.c_str()), container.Name.find('\0') != std::string::npos);
        ValidateName(container.Name.c_str(), WSLC_MAX_CONTAINER_NAME_LENGTH);
        THROW_HR_WITH_USER_ERROR_IF(
            E_INVALIDARG,
            wsl::shared::Localization::MessageWslcComposeDuplicateContainerName(container.Name.c_str()),
            !containerNames.insert(container.Name).second);
    }

    std::ranges::sort(spec.Containers, {}, &ComposeContainerDefinition::ServiceName);
    return spec;
}

std::string ComposeNormalizer::DefaultNetworkName(std::string_view projectName)
{
    return std::format("{}_default", projectName);
}

void ComposeNormalizer::ValidateSelection(const ComposeProjectSelection& selection)
{
    THROW_HR_IF(E_NOTIMPL, !selection.Profiles.empty() || !selection.Services.empty() || selection.IncludeDependencies);
}

std::string ComposeNormalizer::ValidateProjectKey(std::string_view projectKey)
{
    THROW_HR_IF(E_INVALIDARG, !IsValidProjectKey(projectKey));
    return std::string{projectKey};
}

bool ComposeNormalizer::IsValidProjectKey(std::string_view projectKey) noexcept
{
    if (projectKey.empty() || projectKey.size() > WSLC_MAX_COMPOSE_PROJECT_NAME_LENGTH ||
        !std::isalnum(static_cast<unsigned char>(projectKey.front())))
    {
        return false;
    }

    return std::ranges::all_of(projectKey, [](unsigned char value) {
        return std::isdigit(value) || std::islower(value) || value == '-' || value == '_';
    });
}

} // namespace wsl::windows::service::wslc
