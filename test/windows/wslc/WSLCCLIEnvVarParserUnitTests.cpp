/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    WSLCCLIEnvVarParserUnitTests.cpp

Abstract:

    This file contains unit tests for WSLC CLI environment variable parsing and validation.

--*/

#include "precomp.h"
#include "Common.h"
#include "WSLCCLITestHelpers.h"
#include "ContainerModel.h"

#include <filesystem>
#include <fstream>

using namespace wsl::windows::wslc;

namespace WSLCCLIEnvVarParserUnitTests {

class WSLCCLIEnvVarParserUnitTests
{
    WSLC_TEST_CLASS(WSLCCLIEnvVarParserUnitTests)

    TEST_METHOD_SETUP(TestMethodSetup)
    {
        EnvTestFile = wsl::windows::common::filesystem::GetTempFilename();
        return true;
    }

    TEST_METHOD_CLEANUP(TestMethodCleanup)
    {
        DeleteFileW(EnvTestFile.c_str());
        return true;
    }

    TEST_METHOD(WSLCCLIEnvVarParser_ValidEnvVars)
    {
        const auto parsed = models::EnvironmentVariable::Parse(L"FOO=bar");
        VERIFY_IS_TRUE(parsed.has_value());
        VERIFY_ARE_EQUAL(L"FOO=bar", parsed.value());
    }

    TEST_METHOD(WSLCCLIEnvVarParser_UsesProcessEnvWhenValueMissing)
    {
        constexpr const auto key = L"WSLC_TEST_ENV_FROM_PROCESS";
        ScopedEnvVariable env(key, L"process_value");

        const auto parsed = models::EnvironmentVariable::Parse(key);
        VERIFY_IS_TRUE(parsed.has_value());
        VERIFY_ARE_EQUAL(L"WSLC_TEST_ENV_FROM_PROCESS=process_value", parsed.value());
    }

    TEST_METHOD(WSLCCLIEnvVarParser_NulloptForWhitespaceOrUnsetVar)
    {
        const auto whitespaceOnly = models::EnvironmentVariable::Parse(L"   \t  ");
        VERIFY_IS_FALSE(whitespaceOnly.has_value());

        ScopedEnvVariable env(L"WSLC_TEST_ENV_UNSET");
        const auto missingFromProcess = models::EnvironmentVariable::Parse(L"WSLC_TEST_ENV_UNSET");
        VERIFY_IS_FALSE(missingFromProcess.has_value());
    }

    TEST_METHOD(WSLCCLIEnvVarParser_InvalidKeysThrow)
    {
        auto verifyThrowsWithMessage = [](const std::wstring& input, const std::wstring& expectedSubstring) {
            try
            {
                (void)models::EnvironmentVariable::Parse(input);
                VERIFY_FAIL(L"Expected exception");
            }
            catch (const wil::ResultException& ex)
            {
                VERIFY_ARE_EQUAL(E_INVALIDARG, ex.GetErrorCode());

                const auto raw = ex.GetFailureInfo().pszMessage;
                std::wstring message = raw ? raw : L"";
                VERIFY_ARE_EQUAL(expectedSubstring, message);
            }
        };

        verifyThrowsWithMessage(L"=value", L"Environment variable key cannot be empty");
        verifyThrowsWithMessage(L"BAD KEY=value", L"Environment variable key 'BAD KEY' cannot contain whitespace");
        verifyThrowsWithMessage(L"BAD\tKEY=value", L"Environment variable key 'BAD\tKEY' cannot contain whitespace");
        verifyThrowsWithMessage(L"BAD\nKEY=value", L"Environment variable key 'BAD\nKEY' cannot contain whitespace");
    }

    TEST_METHOD(WSLCCLIEnvVarParser_ParseFileParsesAndSkipsExpectedLines)
    {
        constexpr const auto key = L"WSLC_TEST_ENV_FROM_FILE";
        ScopedEnvVariable env(key, L"file_process_value");

        std::ofstream file(EnvTestFile);
        VERIFY_IS_TRUE(file.is_open());
        file << "# comment\n";
        file << "\n";
        file << "KEY1=VALUE1\n";
        file << "   KEY2=VALUE2\n";
        file << "WSLC_TEST_ENV_FROM_FILE\n";
        file << "WSLC_TEST_ENV_DOES_NOT_EXIST\n";
        file.close();

        const auto parsed = models::EnvironmentVariable::ParseFile(EnvTestFile.wstring());

        VERIFY_ARE_EQUAL(3U, parsed.size());
        VERIFY_ARE_EQUAL(L"KEY1=VALUE1", parsed[0]);
        VERIFY_ARE_EQUAL(L"KEY2=VALUE2", parsed[1]);
        VERIFY_ARE_EQUAL(L"WSLC_TEST_ENV_FROM_FILE=file_process_value", parsed[2]);
    }

    TEST_METHOD(WSLCCLIEnvVarParser_ParseFileSkipsInitialUtf8Bom)
    {
        const std::vector<std::string> contents = {"KEY=value\n", "# comment\nKEY=value\n", "  # comment\nKEY=value\n"};
        for (const auto& content : contents)
        {
            std::ofstream file(EnvTestFile, std::ios::binary);
            VERIFY_IS_TRUE(file.is_open());
            file << "\xEF\xBB\xBF" << content;
            file.close();

            const auto parsed = models::EnvironmentVariable::ParseFile(EnvTestFile.wstring());

            VERIFY_ARE_EQUAL(1U, parsed.size());
            VERIFY_ARE_EQUAL(L"KEY=value", parsed[0]);
        }
    }

    TEST_METHOD(WSLCCLIEnvVarParser_ParseFileBomOnlyReturnsEmpty)
    {
        for (const auto& bom : {std::string{"\xEF\xBB\xBF"}, std::string{"\xFF\xFE"}})
        {
            std::ofstream file(EnvTestFile, std::ios::binary);
            VERIFY_IS_TRUE(file.is_open());
            file << bom;
            file.close();

            const auto parsed = models::EnvironmentVariable::ParseFile(EnvTestFile.wstring());
            VERIFY_ARE_EQUAL(0U, parsed.size());
        }
    }

    TEST_METHOD(WSLCCLIEnvVarParser_ParseFileDecodesUtf16Bom)
    {
        constexpr std::wstring_view content = L"\uFEFF# comment\r\n  KEY=caf\u00E9\r\nNEXT=\u4E16\u754C\U0001F680";
        std::ofstream file(EnvTestFile, std::ios::binary);
        VERIFY_IS_TRUE(file.is_open());
        file.write(reinterpret_cast<const char*>(content.data()), static_cast<std::streamsize>(content.size() * sizeof(wchar_t)));
        file.close();

        const auto parsed = models::EnvironmentVariable::ParseFile(EnvTestFile.wstring());

        VERIFY_ARE_EQUAL(2U, parsed.size());
        VERIFY_ARE_EQUAL(L"KEY=caf\u00E9", parsed[0]);
        VERIFY_ARE_EQUAL(L"NEXT=\u4E16\u754C\U0001F680", parsed[1]);
    }

    TEST_METHOD(WSLCCLIEnvVarParser_ParseFilePreservesBomOnLaterLine)
    {
        std::ofstream file(EnvTestFile, std::ios::binary);
        VERIFY_IS_TRUE(file.is_open());
        file << "FIRST=value\n\xEF\xBB\xBF"
                "KEY=other\n";
        file.close();

        const auto parsed = models::EnvironmentVariable::ParseFile(EnvTestFile.wstring());

        VERIFY_ARE_EQUAL(2U, parsed.size());
        VERIFY_ARE_EQUAL(L"FIRST=value", parsed[0]);
        VERIFY_ARE_EQUAL(L"\uFEFFKEY=other", parsed[1]);
    }

    TEST_METHOD(WSLCCLIEnvVarParser_ParseFilePreservesBomInValue)
    {
        std::ofstream file(EnvTestFile, std::ios::binary);
        VERIFY_IS_TRUE(file.is_open());
        file << "KEY=\xEF\xBB\xBF\n";
        file << "NEXT=\xEF\xBB\xBF\n";
        file.close();

        const auto parsed = models::EnvironmentVariable::ParseFile(EnvTestFile.wstring());

        VERIFY_ARE_EQUAL(2U, parsed.size());
        VERIFY_ARE_EQUAL(L"KEY=\uFEFF", parsed[0]);
        VERIFY_ARE_EQUAL(L"NEXT=\uFEFF", parsed[1]);
    }

    TEST_METHOD(WSLCCLIEnvVarParser_ParseFileThrowsWhenMissing)
    {
        try
        {
            (void)models::EnvironmentVariable::ParseFile(L"ENV_FILE_NOT_FOUND");
            VERIFY_FAIL(L"Expected exception");
        }
        catch (const wil::ResultException& ex)
        {
            VERIFY_ARE_EQUAL(E_INVALIDARG, ex.GetErrorCode());

            const auto raw = ex.GetFailureInfo().pszMessage;
            std::wstring message = raw ? raw : L"";
            VERIFY_ARE_EQUAL(L"Environment file 'ENV_FILE_NOT_FOUND' cannot be opened for reading", message);
        }
    }

    TEST_METHOD(WSLCCLIEnvVarParser_ExplicitEmptyValueIsValid)
    {
        const auto parsed = models::EnvironmentVariable::Parse(L"FOO=");
        VERIFY_IS_TRUE(parsed.has_value());
        VERIFY_ARE_EQUAL(L"FOO=", parsed.value());
    }

    TEST_METHOD(WSLCCLIEnvVarParser_MultipleEqualsPreservedInValue)
    {
        const auto parsed = models::EnvironmentVariable::Parse(L"FOO=a=b=c");
        VERIFY_IS_TRUE(parsed.has_value());
        VERIFY_ARE_EQUAL(L"FOO=a=b=c", parsed.value());
    }

    TEST_METHOD(WSLCCLIEnvVarParser_EmptyInputReturnsNullopt)
    {
        const auto parsed = models::EnvironmentVariable::Parse(L"");
        VERIFY_IS_FALSE(parsed.has_value());
    }

    TEST_METHOD(WSLCCLIEnvVarParser_UsesProcessEnvWhenValueIsExplicitlyEmpty)
    {
        constexpr const auto key = L"WSLC_TEST_ENV_EMPTY_VALUE";
        ScopedEnvVariable env(key, L"");

        const auto parsed = models::EnvironmentVariable::Parse(key);
        VERIFY_IS_TRUE(parsed.has_value());
        VERIFY_ARE_EQUAL(L"WSLC_TEST_ENV_EMPTY_VALUE=", parsed.value());
    }

    TEST_METHOD(WSLCCLIEnvVarParser_ParseFilePreservesTrailingWhitespaceInValue)
    {
        std::ofstream file(EnvTestFile);
        VERIFY_IS_TRUE(file.is_open());
        file << "KEY=value   \n";
        file.close();

        const auto parsed = models::EnvironmentVariable::ParseFile(EnvTestFile.wstring());

        VERIFY_ARE_EQUAL(1U, parsed.size());
        VERIFY_ARE_EQUAL(L"KEY=value   ", parsed[0]);
    }

    TEST_METHOD(WSLCCLIEnvVarParser_ParseFileThrowsOnInvalidLine)
    {
        try
        {
            std::ofstream file(EnvTestFile);
            VERIFY_IS_TRUE(file.is_open());
            file << "BAD KEY=value\n";
            file.close();

            (void)models::EnvironmentVariable::ParseFile(EnvTestFile.wstring());
            VERIFY_FAIL(L"Expected exception");
        }
        catch (const wil::ResultException& ex)
        {
            VERIFY_ARE_EQUAL(E_INVALIDARG, ex.GetErrorCode());

            const auto raw = ex.GetFailureInfo().pszMessage;
            std::wstring message = raw ? raw : L"";
            VERIFY_ARE_EQUAL(L"Environment variable key 'BAD KEY' cannot contain whitespace", message);
        }
    }

    TEST_METHOD(WSLCCLIEnvVarParser_ParseFileEmptyFileReturnsEmpty)
    {
        std::ofstream file(EnvTestFile);
        VERIFY_IS_TRUE(file.is_open());
        file.close();

        const auto parsed = models::EnvironmentVariable::ParseFile(EnvTestFile.wstring());
        VERIFY_ARE_EQUAL(0U, parsed.size());
    }

private:
    std::filesystem::path EnvTestFile;
};

} // namespace WSLCCLIEnvVarParserUnitTests