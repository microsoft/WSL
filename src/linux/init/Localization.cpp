/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    Localization.cpp

Abstract:

    This file contains the Linux localization logic.

--*/

#include "Localization.h"

namespace {

std::string FormatLanguage(std::string_view Input)
{
    // Expected format: en_US.UTF-8

    std::string output(Input);
    auto dot = output.find(".");

    if (dot != std::string::npos && dot != 0)
    {
        output = output.substr(0, dot);
    }

    std::replace(output.begin(), output.end(), '_', '-');

    return output;
}

bool IsCLocale(std::string_view locale)
{
    return locale == "C" || locale == "POSIX" || locale.starts_with("C.");
}

std::vector<std::string> GetUserLanguages()
{
    const char* locale = "C";
    for (const auto* variable : {"LC_ALL", "LC_MESSAGES", "LANG"})
    {
        if (const auto* value = getenv(variable); value != nullptr && *value != '\0')
        {
            locale = value;
            break;
        }
    }

    // LANGUAGE is ignored if localization is disabled.
    if (IsCLocale(locale))
    {
        return {};
    }

    const auto* preferences = getenv("LANGUAGE");
    if (preferences == nullptr || *preferences == '\0')
    {
        return {FormatLanguage(locale)};
    }

    std::vector<std::string> languages;
    for (const auto& preference : wsl::shared::string::Split(std::string(preferences), ':'))
    {
        // A C locale in LANGUAGE ignores languages following it.
        if (IsCLocale(preference))
        {
            break;
        }

        languages.emplace_back(FormatLanguage(preference));
    }

    return languages;
}

} // namespace

const char* wsl::shared::Localization::LookupString(const std::vector<std::pair<std::string, const char*>>& strings, Options options)
{
    try
    {
        static const auto languages = GetUserLanguages();
        for (const auto& language : languages)
        {
            for (const auto& e : strings)
            {
                if (wsl::shared::string::IsEqual(e.first, language, true))
                {
                    return e.second;
                }
            }
        }
    }
    catch (...)
    {
        LOG_CAUGHT_EXCEPTION();
    }

    // Default to English is string is not found (English is always the first entry)
    return strings[0].second;
}
