/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ComposeSpec.cpp

Abstract:

    Parses compose YAML files.

--*/

#include "precomp.h"
#include "ComposeSpec.h"
#include <yaml-cpp/yaml.h>

using wsl::shared::Localization;

namespace wsl::windows::service::wslc {

namespace {

    [[noreturn]] void ThrowInvalidComposeFile(std::wstring_view message)
    {
        THROW_HR_WITH_USER_ERROR(E_INVALIDARG, message);
    }

    enum class ComposeMergeMode
    {
        Merge,
        Override,
        Reset,
    };

    ComposeMergeMode GetMergeMode(const YAML::Node& node)
    {
        const auto& tag = node.Tag();
        if (tag == "!reset")
        {
            return ComposeMergeMode::Reset;
        }

        if (tag == "!override")
        {
            return ComposeMergeMode::Override;
        }

        return ComposeMergeMode::Merge;
    }

    std::vector<std::string> ParseComposeStringList(
        const std::filesystem::path& path, const std::string& serviceName, const YAML::Node& node, std::string_view property)
    {
        if (!node)
        {
            return {};
        }

        if (node.IsScalar())
        {
            return {node.as<std::string>()};
        }

        if (!node.IsSequence())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeStringOrListExpected(path.wstring(), std::string{property}, serviceName));
        }

        std::vector<std::string> result;
        result.reserve(node.size());
        for (const auto& value : node)
        {
            if (!value.IsScalar())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeStringListExpected(path.wstring(), std::string{property}, serviceName));
            }

            result.emplace_back(value.as<std::string>());
        }

        return result;
    }

    std::vector<std::string> ParseComposeEnvironment(const std::filesystem::path& path, const std::string& serviceName, const YAML::Node& node)
    {
        if (!node)
        {
            return {};
        }

        if (node.IsSequence())
        {
            return ParseComposeStringList(path, serviceName, node, "environment");
        }

        if (!node.IsMap())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeEnvironmentMapOrListExpected(path.wstring(), serviceName));
        }

        std::vector<std::string> result;
        result.reserve(node.size());
        for (const auto& entry : node)
        {
            if (!entry.first.IsScalar())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeEnvironmentScalarsExpected(path.wstring(), serviceName));
            }

            // ApplyEnvironment removes variables tagged !reset.
            if (GetMergeMode(entry.second) == ComposeMergeMode::Reset)
            {
                continue;
            }

            if (!entry.second.IsScalar() && !entry.second.IsNull())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeEnvironmentScalarsExpected(path.wstring(), serviceName));
            }

            const auto name = entry.first.as<std::string>();
            const auto value = entry.second.IsNull() ? std::string{} : entry.second.as<std::string>();
            result.emplace_back(std::format("{}={}", name, value));
        }

        return result;
    }

    ComposeContainerDefinition::Volume ParseComposeVolume(
        const std::filesystem::path& path, const std::filesystem::path& baseDirectory, const std::string& serviceName, const YAML::Node& node)
    {
        if (!node.IsScalar())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeVolumeShortSyntaxExpected(path.wstring(), serviceName));
        }

        auto value = node.as<std::string>();
        bool readOnly = false;
        if (value.ends_with(":ro") || value.ends_with(":rw"))
        {
            readOnly = value.ends_with(":ro");
            value.resize(value.size() - 3);
        }

        // The final colon separates the Linux destination; Windows source paths can contain a drive colon.
        const auto separator = value.rfind(':');
        if (separator == std::string::npos || separator == 0 || separator + 1 == value.size())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeVolumeFormatInvalid(path.wstring(), value, serviceName));
        }

        auto source = value.substr(0, separator);
        auto destination = value.substr(separator + 1);
        if (!destination.starts_with('/'))
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeVolumeDestinationInvalid(path.wstring(), destination, serviceName));
        }

        const std::filesystem::path sourcePath = wsl::shared::string::MultiByteToWide(source);
        const bool bindMount = sourcePath.is_absolute() || source.starts_with('.') || source.find('/') != std::string::npos ||
                               source.find('\\') != std::string::npos;
        if (!bindMount)
        {
            return {
                .Name = std::move(source),
                .ContainerPath = std::move(destination),
                .ReadOnly = readOnly,
            };
        }

        const auto resolvedPath = sourcePath.is_absolute() ? sourcePath : std::filesystem::absolute(baseDirectory / sourcePath);
        return {
            .HostPath = resolvedPath.lexically_normal().wstring(),
            .ContainerPath = std::move(destination),
            .ReadOnly = readOnly,
        };
    }

    ComposeContainerDefinition::Port ParseComposePort(const std::filesystem::path& path, const std::string& serviceName, const YAML::Node& node)
    {
        if (!node.IsScalar())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposePortsShortSyntaxExpected(path.wstring(), serviceName));
        }

        const auto value = node.as<std::string>();
        const auto separator = value.find(':');
        if (separator == std::string::npos || separator == 0 || separator + 1 == value.size() || separator != value.rfind(':'))
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposePortFormatInvalid(path.wstring(), value, serviceName));
        }

        const auto parsePort = [&](std::string_view text, bool allowZero) {
            uint16_t port{};
            const auto result = std::from_chars(text.data(), text.data() + text.size(), port);
            if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || (!allowZero && port == 0))
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposePortNumberInvalid(path.wstring(), value, serviceName));
            }

            return port;
        };

        return {
            .HostPort = parsePort(std::string_view{value}.substr(0, separator), true),
            .ContainerPort = parsePort(std::string_view{value}.substr(separator + 1), false),
        };
    }

    // A service accumulated across documents. ImageSourcePath identifies the document that last assigned the image,
    // or the document that defined the service if none did, so a missing image is reported against it.
    struct ComposeServiceState
    {
        std::filesystem::path ImageSourcePath;
        ComposeContainerDefinition Definition;
    };

    constexpr std::array<std::string_view, 8> c_supportedServiceProperties{
        "name", "container_name", "image", "environment", "working_dir", "command", "volumes", "ports"};

    std::string_view EnvironmentKey(std::string_view entry)
    {
        return entry.substr(0, entry.find('='));
    }

    std::pair<uint16_t, uint16_t> PortKey(const ComposeContainerDefinition::Port& port)
    {
        return {port.HostPort, port.ContainerPort};
    }

    std::vector<ComposeContainerDefinition::Volume> ParseComposeVolumes(
        const std::filesystem::path& path, const std::filesystem::path& baseDirectory, const std::string& serviceName, const YAML::Node& node)
    {
        if (!node.IsSequence())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeVolumesListExpected(path.wstring(), serviceName));
        }

        std::vector<ComposeContainerDefinition::Volume> result;
        result.reserve(node.size());
        for (const auto& volume : node)
        {
            result.emplace_back(ParseComposeVolume(path, baseDirectory, serviceName, volume));
        }

        return result;
    }

    std::vector<ComposeContainerDefinition::Port> ParseComposePorts(const std::filesystem::path& path, const std::string& serviceName, const YAML::Node& node)
    {
        if (!node.IsSequence())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposePortsListExpected(path.wstring(), serviceName));
        }

        std::vector<ComposeContainerDefinition::Port> result;
        result.reserve(node.size());
        for (const auto& port : node)
        {
            result.emplace_back(ParseComposePort(path, serviceName, port));
        }

        return result;
    }

    // Replaces the target value, or clears it when the node is tagged !reset. A null value keeps the current value.
    // Returns true if the target was assigned.
    template <typename T, typename TParse>
    bool ApplyValue(const YAML::Node& node, T& target, TParse&& parse)
    {
        if (!node)
        {
            return false;
        }

        if (GetMergeMode(node) == ComposeMergeMode::Reset)
        {
            target = T{};
            return true;
        }

        if (node.IsNull())
        {
            return false;
        }

        target = parse(node);
        return true;
    }

    // Adds parsed entries to the target list, replacing any existing entry with the same key.
    // A !override tag clears the list first; a !reset tag only clears it. A null value adds no entries.
    template <typename T, typename TParse, typename TKey>
    void ApplyList(const YAML::Node& node, std::vector<T>& target, TParse&& parse, TKey&& key)
    {
        if (!node)
        {
            return;
        }

        const auto mode = GetMergeMode(node);
        if (mode != ComposeMergeMode::Merge)
        {
            target.clear();
        }

        if (mode == ComposeMergeMode::Reset || node.IsNull())
        {
            return;
        }

        for (auto& entry : parse(node))
        {
            const auto existing = std::ranges::find(target, std::invoke(key, entry), key);
            if (existing != target.end())
            {
                *existing = std::move(entry);
                continue;
            }

            target.emplace_back(std::move(entry));
        }
    }

    // Merges environment entries by name and removes variables tagged !reset.
    void ApplyEnvironment(const std::filesystem::path& path, const std::string& serviceName, const YAML::Node& node, std::vector<std::string>& target)
    {
        ApplyList(
            node,
            target,
            [&](const YAML::Node& environment) { return ParseComposeEnvironment(path, serviceName, environment); },
            [](const std::string& entry) { return EnvironmentKey(entry); });

        if (!node || !node.IsMap() || GetMergeMode(node) == ComposeMergeMode::Reset)
        {
            return;
        }

        for (const auto& entry : node)
        {
            if (GetMergeMode(entry.second) != ComposeMergeMode::Reset)
            {
                continue;
            }

            const auto name = entry.first.as<std::string>();
            std::erase_if(target, [&](const std::string& value) { return EnvironmentKey(value) == name; });
        }
    }

    void ApplyComposeService(
        const std::filesystem::path& path,
        const std::filesystem::path& baseDirectory,
        const std::string& serviceName,
        const YAML::Node& settings,
        ComposeServiceState& state)
    {
        auto& definition = state.Definition;
        for (const auto& setting : settings)
        {
            const auto key = setting.first.as<std::string>();
            if (std::ranges::find(c_supportedServiceProperties, key) == c_supportedServiceProperties.end())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposePropertyUnsupported(path.wstring(), key));
            }
        }

        ApplyValue(settings["name"] ? settings["name"] : settings["container_name"], definition.Name, [&](const YAML::Node& node) {
            auto name = node.as<std::string>();
            if (name.empty())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeServiceNameEmpty(path.wstring(), serviceName));
            }

            return name;
        });

        const bool imageAssigned = ApplyValue(settings["image"], definition.Image, [&](const YAML::Node& node) {
            // An empty image is validated after merging, since a later document can still set the image or remove the service.
            if (!node.IsScalar())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeServiceImageRequired(path.wstring(), serviceName));
            }

            return node.as<std::string>();
        });

        if (imageAssigned)
        {
            state.ImageSourcePath = path;
        }

        ApplyValue(settings["working_dir"], definition.WorkingDirectory, [&](const YAML::Node& node) {
            if (!node.IsScalar() || !node.Scalar().starts_with('/'))
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeWorkingDirectoryInvalid(path.wstring(), serviceName));
            }

            return node.as<std::string>();
        });

        // A null command replaces the current one, restoring the image's default command.
        const auto command = settings["command"];
        if (command && command.IsNull())
        {
            definition.Command.clear();
        }

        ApplyValue(command, definition.Command, [&](const YAML::Node& node) {
            if (node.IsScalar())
            {
                // TODO: Implement proper parsing
                return shared::string::Split(node.as<std::string>(), ' ');
            }

            return ParseComposeStringList(path, serviceName, node, "command");
        });

        ApplyEnvironment(path, serviceName, settings["environment"], definition.Environment);

        ApplyList(
            settings["volumes"],
            definition.Volumes,
            [&](const YAML::Node& node) { return ParseComposeVolumes(path, baseDirectory, serviceName, node); },
            &ComposeContainerDefinition::Volume::ContainerPath);

        ApplyList(
            settings["ports"], definition.Ports, [&](const YAML::Node& node) { return ParseComposePorts(path, serviceName, node); }, PortKey);
    }

    void ParseComposeDocument(const ComposeSpecDocument& document, std::vector<ComposeServiceState>& services)
    {
        const auto& path = document.SourcePath;
        const auto root = YAML::Load(document.Content);

        // A document without content, such as one containing only comments, does not change the project.
        if (root.IsNull())
        {
            return;
        }

        if (!root.IsMap())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeMapExpected(path.wstring()));
        }

        for (const auto& property : root)
        {
            if (!property.first.IsScalar())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposePropertyNameInvalid(path.wstring()));
            }

            const auto key = property.first.as<std::string>();
            if (key == "version")
            {
                if (!property.second.IsScalar())
                {
                    ThrowInvalidComposeFile(Localization::MessageWslcComposeVersionScalarExpected(path.wstring()));
                }

                // The version field is informational metadata.
                continue;
            }

            if (key != "services")
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposePropertyUnsupported(path.wstring(), key));
            }
        }

        const auto servicesNode = root["services"];
        if (!servicesNode)
        {
            return;
        }

        const auto servicesMode = GetMergeMode(servicesNode);
        if (servicesMode != ComposeMergeMode::Merge)
        {
            services.clear();
        }

        if (servicesMode == ComposeMergeMode::Reset)
        {
            return;
        }

        if (!servicesNode.IsMap())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeServicesMapExpected(path.wstring()));
        }

        for (const auto& service : servicesNode)
        {
            if (!service.first.IsScalar())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeServiceMapExpected(path.wstring()));
            }

            const auto serviceName = service.first.as<std::string>();
            const auto mode = GetMergeMode(service.second);
            auto existing = std::ranges::find_if(
                services, [&](const ComposeServiceState& state) { return state.Definition.ServiceName == serviceName; });

            if (mode != ComposeMergeMode::Merge && existing != services.end())
            {
                services.erase(existing);
                existing = services.end();
            }

            if (mode == ComposeMergeMode::Reset)
            {
                continue;
            }

            if (!service.second.IsMap())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeServiceMapExpected(path.wstring()));
            }

            if (existing == services.end())
            {
                existing = services.insert(
                    services.end(), ComposeServiceState{.ImageSourcePath = path, .Definition = {.ServiceName = serviceName}});
            }

            ApplyComposeService(path, document.BaseDirectory, serviceName, service.second, *existing);
        }
    }

} // namespace

ComposeSpec ComposeSpec::Parse(const std::vector<ComposeSpecDocument>& documents)
{
    THROW_HR_IF(E_INVALIDARG, documents.empty());

    // Documents merge in order: later documents override scalars, merge environment and volumes by key, and append ports.
    std::vector<ComposeServiceState> services;

    // An empty project is reported against the document that removed the last service, or the first document if none was defined.
    std::filesystem::path emptyServicesSourcePath = documents.front().SourcePath;
    for (const auto& document : documents)
    {
        const bool hadServices = !services.empty();
        try
        {
            ParseComposeDocument(document, services);
        }
        catch (const YAML::Exception& exception)
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeFileInvalid(
                document.SourcePath.wstring(), wsl::shared::string::MultiByteToWide(exception.what())));
        }

        if (hadServices && services.empty())
        {
            emptyServicesSourcePath = document.SourcePath;
        }
    }

    if (services.empty())
    {
        ThrowInvalidComposeFile(Localization::MessageWslcComposeServicesMapExpected(emptyServicesSourcePath.wstring()));
    }

    ComposeSpec spec;
    spec.Containers.reserve(services.size());
    for (auto& service : services)
    {
        if (service.Definition.Image.empty())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeServiceImageRequired(
                service.ImageSourcePath.wstring(), service.Definition.ServiceName));
        }

        spec.Containers.emplace_back(std::move(service.Definition));
    }

    return spec;
}

} // namespace wsl::windows::service::wslc
