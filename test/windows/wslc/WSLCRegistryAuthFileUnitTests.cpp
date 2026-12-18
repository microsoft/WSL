// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "RegistryAuthFile.h"
#include "filesystem.hpp"
#include "wslutil.h"

using namespace wsl::windows::common;
using namespace wsl::windows::common::wslutil;
using namespace wsl::windows::wslc::services;

namespace WSLCRegistryAuthFileUnitTests {

class WSLCRegistryAuthFileUnitTests
{
    WSLC_TEST_CLASS(WSLCRegistryAuthFileUnitTests)

    static std::string Config(const std::string& server, const std::string& username, const std::string& password)
    {
        return nlohmann::json{{"auths", {{server, {{"auth", Base64Encode(username + ":" + password)}}}}}}.dump();
    }

    TEST_METHOD(ResolvesRegistryAliasesPortsAndPasswordsContainingColons)
    {
        const auto file = RegistryAuthFile::Parse(Config("HTTPS://EXAMPLE.COM:5000/", "user", "secret:with:colons"));
        VERIFY_ARE_EQUAL(BuildRegistryAuthHeader("user", "secret:with:colons"), file.Resolve("example.com:5000"));
        VERIFY_ARE_EQUAL(BuildRegistryAuthHeader("", ""), file.Resolve("example.com"));
        VERIFY_ARE_EQUAL(BuildRegistryAuthHeader("", ""), file.Resolve("unlisted.example.com"));

        const auto hub = RegistryAuthFile::Parse(Config("https://index.docker.io/v1/", "hub-user", "secret"));
        for (const auto* server : {"docker.io", "index.docker.io", "registry-1.docker.io"})
        {
            VERIFY_ARE_EQUAL(BuildRegistryAuthHeader("hub-user", "secret"), hub.Resolve(server));
        }
    }

    TEST_METHOD(PreservesIdentityTokensAndStripsUnrelatedDockerSettings)
    {
        const auto file = RegistryAuthFile::Parse(
            R"({"auths":{"registry.example.com":{"identitytoken":"test-token"}},"currentContext":"ignore-me","proxies":{}})");
        VERIFY_ARE_EQUAL(BuildRegistryAuthHeader("test-token"), file.Resolve("registry.example.com"));
        const auto config = nlohmann::json::parse(file.DockerConfig());
        VERIFY_ARE_EQUAL(1u, config.size());
        VERIFY_ARE_EQUAL(std::string{"test-token"}, config["auths"]["registry.example.com"]["identitytoken"].get<std::string>());
    }

    TEST_METHOD(ConvertsPlainCredentialsForBuildAndKeepsMultipleRegistries)
    {
        const auto file = RegistryAuthFile::Parse(
            R"({"auths":{"first.example.com":{"username":"first","password":"one"},"second.example.com":{"auth":"c2Vjb25kOnR3bw=="}}})");
        VERIFY_ARE_EQUAL(BuildRegistryAuthHeader("first", "one"), file.Resolve("first.example.com"));
        VERIFY_ARE_EQUAL(BuildRegistryAuthHeader("second", "two"), file.Resolve("second.example.com"));
        const auto auths = nlohmann::json::parse(file.DockerConfig())["auths"];
        VERIFY_ARE_EQUAL(2u, auths.size());
        VERIFY_ARE_EQUAL(Base64Encode("first:one"), auths["first.example.com"]["auth"].get<std::string>());
        VERIFY_ARE_EQUAL(Base64Encode("second:two"), auths["second.example.com"]["auth"].get<std::string>());

        // A valid source file may grow when plain credentials are normalized for the service boundary.
        const auto large = RegistryAuthFile::Parse(
            nlohmann::json{{"auths", {{"registry.example.com", {{"username", "user"}, {"password", std::string(800 * 1024, 'x')}}}}}}
                .dump());
        const auto forwarded = RegistryAuthFile::Parse(large.DockerConfig());
        VERIFY_ARE_EQUAL(large.Resolve("registry.example.com"), forwarded.Resolve("registry.example.com"));
    }

    TEST_METHOD(EmptyAuthsIsAnExplicitAnonymousContext)
    {
        const auto file = RegistryAuthFile::Parse(R"({"auths":{}})");
        VERIFY_ARE_EQUAL(BuildRegistryAuthHeader("", ""), file.Resolve("private.example.com"));
        VERIFY_IS_TRUE(nlohmann::json::parse(file.DockerConfig())["auths"].empty());
    }

    TEST_METHOD(RejectsMalformedFilesAndUnsupportedCredentialSourcesWithoutLeakingInput)
    {
        for (const auto* content :
             {"",
              R"({"auths":{"password":"sensitive-test-value"})",
              "[]",
              "{}",
              R"({"auths":[]})",
              R"({"auths":{"example.com":null}})",
              R"({"auths":{"example.com":{"auth":5}}})",
              R"({"auths":{"example.com":{"auth":"not-base64!"}}})",
              R"({"auths":{"example.com":{"auth":"bm9jb2xvbg=="}}})",
              R"({"auths":{"example.com":{"auth":"/zp4"}}})",
              R"({"auths":{"example.com":{"username":"invalid:name","password":"sensitive-test-value"}}})",
              R"({"auths":{"example.com":{"identitytoken":"token\u0000suffix"}}})",
              R"({"auths":{"example.com":{"registrytoken":"unsupported"}}})",
              R"({"auths":{},"credsStore":"wincred"})",
              R"({"auths":{},"credHelpers":{"example.com":"helper"}})",
              R"({"auths":{"example.com/team":{"auth":"dTpw"}}})",
              R"({"auths":{"docker.io":{},"https://index.docker.io/v1/":{}}})"})
        {
            VERIFY_THROWS_SPECIFIC(RegistryAuthFile::Parse(content), wil::ResultException, [](const wil::ResultException& exception) {
                return exception.GetErrorCode() == WSL_E_INVALID_JSON &&
                       std::string{exception.what()}.find("sensitive-test-value") == std::string::npos;
            });
        }
    }

    TEST_METHOD(LargeTokensAndIndependentSnapshotsDoNotNeedCredentialStorage)
    {
        const std::string largeToken(8192, 'x');
        const auto first = RegistryAuthFile::Parse(Config("registry.example.com", "first", largeToken));
        const auto second = RegistryAuthFile::Parse(Config("registry.example.com", "second", "other-token"));

        auto concurrent = std::async(std::launch::async, [&]() {
            return first.Resolve("registry.example.com") == BuildRegistryAuthHeader("first", largeToken);
        });
        VERIFY_ARE_EQUAL(BuildRegistryAuthHeader("second", "other-token"), second.Resolve("registry.example.com"));
        VERIFY_IS_TRUE(concurrent.get());
        VERIFY_ARE_EQUAL(BuildRegistryAuthHeader("first", largeToken), first.Resolve("registry.example.com"));
    }

    TEST_METHOD(RejectsDuplicateJsonKeysWithoutLeakingCredentials)
    {
        const auto valid = RegistryAuthFile::Parse(
            R"({"auths":{"first.example.com":{"auth":"dTpw"},"second.example.com":{"auth":"dTpw"}},"ignored":[{"name":"one"},{"name":"two"}]})");
        VERIFY_ARE_EQUAL(BuildRegistryAuthHeader("u", "p"), valid.Resolve("first.example.com"));
        VERIFY_ARE_EQUAL(BuildRegistryAuthHeader("u", "p"), valid.Resolve("second.example.com"));

        for (const auto* content :
             {R"({"auths":{"example.com":{},"example.com":{"password":"sensitive-test-value"}}})",
              R"({"auths":{"example.com":{},"example\u002ecom":{"password":"sensitive-test-value"}}})",
              R"({"auths":{},"auths":{"example.com":{"password":"sensitive-test-value"}}})",
              R"({"auths":{"example.com":{"password":"sensitive-test-value","password":"other"}}})",
              R"({"credsStore":"sensitive-test-value","credsStore":"","auths":{}})"})
        {
            VERIFY_THROWS_SPECIFIC(RegistryAuthFile::Parse(content), wil::ResultException, [](const wil::ResultException& exception) {
                return exception.GetErrorCode() == WSL_E_INVALID_JSON &&
                       std::string{exception.what()}.find("sensitive-test-value") == std::string::npos;
            });
        }
    }

    TEST_METHOD(LoadTakesAReadOnlySnapshotAndRejectsOversizedFiles)
    {
        filesystem::TempFile file(GENERIC_WRITE, FILE_SHARE_READ, CREATE_ALWAYS);
        const auto firstContent = Config("registry.example.com", "first", "one");
        DWORD written{};
        VERIFY_WIN32_BOOL_SUCCEEDED(WriteFile(file.Handle.get(), firstContent.data(), static_cast<DWORD>(firstContent.size()), &written, nullptr));
        file.Handle.reset();

        const auto snapshot = RegistryAuthFile::Load(file.Path);
        const auto secondContent = Config("registry.example.com", "second", "two");
        {
            std::ofstream output(file.Path, std::ios::binary | std::ios::trunc);
            output << secondContent;
            VERIFY_IS_TRUE(output.good());
        }

        VERIFY_ARE_EQUAL(BuildRegistryAuthHeader("first", "one"), snapshot.Resolve("registry.example.com"));
        VERIFY_ARE_EQUAL(BuildRegistryAuthHeader("second", "two"), RegistryAuthFile::Load(file.Path).Resolve("registry.example.com"));
        {
            std::ofstream output(file.Path, std::ios::binary | std::ios::trunc);
            output << std::string(1024 * 1024 + 1, ' ');
            VERIFY_IS_TRUE(output.good());
        }

        VERIFY_THROWS(RegistryAuthFile::Load(file.Path), wil::ResultException);
        VERIFY_THROWS(RegistryAuthFile::Load(file.Path / L"missing"), wil::ResultException);
    }
};

} // namespace WSLCRegistryAuthFileUnitTests
