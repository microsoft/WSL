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
#include <charconv>
#include <cmath>
#include <regex>

using wsl::shared::Localization;

namespace wsl::windows::service::wslc {

namespace {

    [[noreturn]] void ThrowInvalidComposeFile(std::wstring_view message)
    {
        THROW_HR_WITH_USER_ERROR(E_INVALIDARG, message);
    }

    bool IsDigit(char value)
    {
        return value >= '0' && value <= '9';
    }

    // Each '_' must sit between two digits.
    bool HasValidDigitSeparators(std::string_view value)
    {
        for (size_t i = 0; i < value.size(); ++i)
        {
            if (value[i] == '_' && (i == 0 || i + 1 == value.size() || !IsDigit(value[i - 1]) || !IsDigit(value[i + 1])))
            {
                return false;
            }
        }

        return true;
    }

    // Integer literal with an optional sign and 0x, 0o, 0b, or leading-0 octal prefix that fits in [-2^63, 2^64).
    bool IsInteger(std::string_view value)
    {
        bool negative = false;
        if (!value.empty() && (value.front() == '+' || value.front() == '-'))
        {
            negative = value.front() == '-';
            value.remove_prefix(1);
        }

        int base = 10;
        if (value.size() >= 3 && value[0] == '0')
        {
            switch (value[1])
            {
            case 'x':
            case 'X':
                base = 16;
                break;
            case 'o':
            case 'O':
                base = 8;
                break;
            case 'b':
            case 'B':
                base = 2;
                break;
            }
        }

        if (base != 10)
        {
            value.remove_prefix(2);
        }
        else if (value.starts_with('0'))
        {
            base = 8;
        }

        uint64_t magnitude{};
        const auto end = value.data() + value.size();
        const auto [next, error] = std::from_chars(value.data(), end, magnitude, base);
        if (error != std::errc{} || next != end)
        {
            return false;
        }

        return !negative || magnitude <= (uint64_t{1} << 63);
    }

    // Overflowing floats resolve to strings; underflowing floats are still floats.
    bool IsFloat(const std::string& value, const std::regex& syntax)
    {
        return std::regex_match(value, syntax) && !std::isinf(std::strtod(value.c_str(), nullptr));
    }

    // Plain scalars that the Compose reference parser (go-yaml v3) resolves to null, boolean, integer, or float.
    bool IsNonStringPlainScalar(std::string_view value)
    {
        static constexpr std::array<std::string_view, 22> c_reserved{
            "~",    "null", "Null", "NULL", "true", "True",  "TRUE",  "false", "False", "FALSE", ".nan",
            ".NaN", ".NAN", ".inf", ".Inf", ".INF", "+.inf", "+.Inf", "+.INF", "-.inf", "-.Inf", "-.INF"};

        if (value.empty() || std::ranges::find(c_reserved, value) != c_reserved.end())
        {
            return true;
        }

        const auto first = value.front();
        if (first == '.')
        {
            if (!HasValidDigitSeparators(value))
            {
                return false;
            }

            static const std::regex c_fraction{R"(\.[0-9]+([eE][-+]?[0-9]+)?)"};
            std::string fraction{value};
            std::erase(fraction, '_');
            return IsFloat(fraction, c_fraction);
        }

        if (first != '+' && first != '-' && !IsDigit(first))
        {
            return false;
        }

        // Separators are discarded without placement checks when the scalar starts with a sign or digit.
        static const std::regex c_float{R"([-+]?(\.[0-9]+|[0-9]+(\.[0-9]*)?)([eE][-+]?[0-9]+)?)"};
        std::string number{value};
        std::erase(number, '_');
        return IsInteger(number) || IsFloat(number, c_float);
    }

    // True for quoted, block, or !!str-tagged scalars, and for plain scalars that do not resolve to another type.
    bool IsStringScalar(const YAML::Node& node)
    {
        if (!node.IsScalar())
        {
            return false;
        }

        const auto& tag = node.Tag();
        if (tag == "!" || tag == "tag:yaml.org,2002:str")
        {
            return true;
        }

        return tag == "?" && !IsNonStringPlainScalar(node.Scalar());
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
            if (!entry.first.IsScalar() || (!entry.second.IsScalar() && !entry.second.IsNull()))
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

    ComposeSpec ParseComposeFile(const std::filesystem::path& path, const std::filesystem::path& baseDirectory, const std::string& content)
    {
        const auto root = YAML::Load(content);
        if (!root.IsMap())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeMapExpected(path.wstring()));
        }

        std::string declaredProjectName;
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

            if (key == "name")
            {
                if (!IsStringScalar(property.second))
                {
                    ThrowInvalidComposeFile(Localization::MessageWslcComposeNameStringExpected(path.wstring()));
                }

                declaredProjectName = property.second.Scalar();
                continue;
            }

            if (key != "services")
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposePropertyUnsupported(path.wstring(), key));
            }
        }

        const auto services = root["services"];
        if (!services || !services.IsMap() || services.size() == 0)
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeServicesMapExpected(path.wstring()));
        }

        ComposeSpec spec;
        spec.DeclaredProjectName = std::move(declaredProjectName);

        spec.Containers.reserve(services.size());
        for (const auto& service : services)
        {
            if (!service.first.IsScalar() || !service.second.IsMap())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeServiceMapExpected(path.wstring()));
            }

            const auto serviceName = service.first.as<std::string>();
            const auto& settings = service.second;
            for (const auto& setting : settings)
            {
                const auto key = setting.first.as<std::string>();
                if (key != "container_name" && key != "image" && key != "environment" && key != "working_dir" &&
                    key != "command" && key != "volumes" && key != "ports")
                {
                    ThrowInvalidComposeFile(Localization::MessageWslcComposePropertyUnsupported(path.wstring(), key));
                }
            }

            const auto image = settings["image"];
            if (!image || !image.IsScalar())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeServiceImageRequired(path.wstring(), serviceName));
            }

            const auto nameNode = settings["container_name"];
            const auto name = nameNode ? nameNode.as<std::string>() : std::string{};
            if (nameNode && name.empty())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeServiceNameEmpty(path.wstring(), serviceName));
            }

            const auto imageName = image.as<std::string>();
            if (imageName.empty())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeServiceImageEmpty(path.wstring(), serviceName));
            }

            ComposeContainerDefinition definition{
                .ServiceName = serviceName,
                .Name = name,
                .Image = imageName,
                .Environment = ParseComposeEnvironment(path, serviceName, settings["environment"]),
                .HasExplicitName = nameNode.IsDefined(),
            };

            const auto command = settings["command"];
            definition.HasExplicitCommand = command.IsDefined() && !command.IsNull();
            if (command && command.IsScalar())
            {
                // TODO: Implement proper parsing
                definition.Command = shared::string::Split(command.as<std::string>(), ' ');
            }
            else
            {
                definition.Command = ParseComposeStringList(path, serviceName, command, "command");
            }

            const auto workingDirectory = settings["working_dir"];
            if (workingDirectory)
            {
                if (!workingDirectory.IsScalar())
                {
                    ThrowInvalidComposeFile(Localization::MessageWslcComposeWorkingDirectoryInvalid(path.wstring(), serviceName));
                }

                definition.WorkingDirectory = workingDirectory.as<std::string>();
                if (!definition.WorkingDirectory.starts_with('/'))
                {
                    ThrowInvalidComposeFile(Localization::MessageWslcComposeWorkingDirectoryInvalid(path.wstring(), serviceName));
                }
            }

            const auto volumes = settings["volumes"];
            if (volumes)
            {
                if (!volumes.IsSequence())
                {
                    ThrowInvalidComposeFile(Localization::MessageWslcComposeVolumesListExpected(path.wstring(), serviceName));
                }

                definition.Volumes.reserve(volumes.size());
                for (const auto& volume : volumes)
                {
                    definition.Volumes.emplace_back(ParseComposeVolume(path, baseDirectory, serviceName, volume));
                }
            }

            const auto ports = settings["ports"];
            if (ports)
            {
                if (!ports.IsSequence())
                {
                    ThrowInvalidComposeFile(Localization::MessageWslcComposePortsListExpected(path.wstring(), serviceName));
                }

                definition.Ports.reserve(ports.size());
                for (const auto& port : ports)
                {
                    definition.Ports.emplace_back(ParseComposePort(path, serviceName, port));
                }
            }

            spec.Containers.emplace_back(std::move(definition));
        }

        return spec;
    }

} // namespace

ComposeSpec ComposeSpec::Parse(const std::filesystem::path& path, const std::filesystem::path& baseDirectory, const std::string& content)
{
    try
    {
        return ParseComposeFile(path, baseDirectory, content);
    }
    catch (const YAML::Exception& exception)
    {
        ThrowInvalidComposeFile(
            Localization::MessageWslcComposeFileInvalid(path.wstring(), wsl::shared::string::MultiByteToWide(exception.what())));
    }
}

} // namespace wsl::windows::service::wslc
