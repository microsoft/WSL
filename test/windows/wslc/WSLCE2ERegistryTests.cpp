/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    WSLCE2ERegistryTests.cpp

Abstract:

    End-to-end tests for wslc registry login/logout auth flows against a local registry.

--*/

#include "precomp.h"
#include "Common.h"
#include "WSLCExecutor.h"
#include "WSLCE2EHelpers.h"
#include "TestImageRegistry.h"
#include "Argument.h"
#include "RegistryService.h"
#include <wslutil.h>

namespace WSLCE2ETests {
using namespace wsl::shared;
using namespace WEX::Logging;

namespace {

    constexpr auto c_username = "wslctest";
    constexpr auto c_password = "password";

    void WriteAuthFile(const std::filesystem::path& path, const std::map<std::string, std::pair<std::string, std::string>>& credentials)
    {
        auto auths = nlohmann::json::object();
        for (const auto& [server, credential] : credentials)
        {
            auths[server] = {{"auth", wsl::windows::common::wslutil::Base64Encode(credential.first + ":" + credential.second)}};
        }

        WriteTestFileContent(path, nlohmann::json{{"auths", std::move(auths)}}.dump());
    }

    void VerifyAuthFailure(const WSLCExecutionResult& result)
    {
        VERIFY_ARE_EQUAL(1u, result.ExitCode.value_or(0));
        VERIFY_IS_TRUE(result.Stderr.has_value());
        VERIFY_IS_TRUE(result.Stderr->find(L"no basic auth credentials") != std::wstring::npos);
    }

    void VerifyLogoutSucceeds(const std::wstring& registryAddress)
    {
        auto result = RunWslc(std::format(L"logout {}", registryAddress));
        result.Verify({.Stdout = Localization::WSLCCLI_LogoutSucceeded(registryAddress) + L"\r\n", .Stderr = L"", .ExitCode = 0});
    }
} // namespace

class WSLCE2ERegistryTests
{
    WSLC_TEST_CLASS(WSLCE2ERegistryTests)

    WSLC_TEST_METHOD(WSLCE2E_Registry_LoginLogout_PushPull_AuthFlow)
    {
        const auto& testImage = AlpineTestImage();
        TestImageRegistry::Instance().EnsureLoaded(testImage);

        auto session = OpenDefaultElevatedSession();

        {
            auto [registryContainer, registryAddress] = StartLocalRegistry(*session, c_username, c_password, 15001);
            auto registryAddressW = string::MultiByteToWide(registryAddress);

            auto registryImageName = TagImageForRegistry(testImage.NameAndTag(), registryAddressW);

            auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
                RunWslc(std::format(L"image delete --force {}", registryImageName));
                RunWslc(std::format(L"logout {}", registryAddressW));
            });

            // Negative path before login: push and pull should fail.
            auto result = RunWslc(std::format(L"push {}", registryImageName));
            VerifyAuthFailure(result);

            RunWslcAndVerify(std::format(L"image delete --force {}", registryImageName), {.ExitCode = 0});

            result = RunWslc(std::format(L"pull {}", registryImageName));
            VerifyAuthFailure(result);

            // Login and verify that saved credentials are used for push/pull.
            result = RunWslc(std::format(
                L"login -u {} -p {} {}", string::MultiByteToWide(c_username), string::MultiByteToWide(c_password), registryAddressW));
            result.Verify({.Stdout = Localization::WSLCCLI_LoginSucceeded() + L"\r\n", .Stderr = L"", .ExitCode = 0});

            registryImageName = TagImageForRegistry(testImage.NameAndTag(), registryAddressW);
            result = RunWslc(std::format(L"push {}", registryImageName));
            result.Verify({.ExitCode = 0});

            RunWslcAndVerify(std::format(L"image delete --force {}", registryImageName), {.ExitCode = 0});
            result = RunWslc(std::format(L"pull {}", registryImageName));
            result.Verify({.Stderr = L"", .ExitCode = 0});

            // Logout and verify both pull and push fail again.
            VerifyLogoutSucceeds(registryAddressW);

            RunWslcAndVerify(std::format(L"image delete --force {}", registryImageName), {.ExitCode = 0});
            result = RunWslc(std::format(L"pull {}", registryImageName));
            VerifyAuthFailure(result);

            registryImageName = TagImageForRegistry(testImage.NameAndTag(), registryAddressW);
            result = RunWslc(std::format(L"push {}", registryImageName));
            VerifyAuthFailure(result);

            // Negative path for logout command: second logout should fail.
            result = RunWslc(std::format(L"logout {}", registryAddressW));
            VERIFY_ARE_EQUAL(1u, result.ExitCode.value_or(0));
            VERIFY_IS_TRUE(result.Stderr.has_value());
            VERIFY_IS_TRUE(result.Stderr->find(L"Not logged in to") != std::wstring::npos);
        }
    }

    WSLC_TEST_METHOD(WSLCE2E_Registry_AuthFile_PullPushAndSavedLoginIsolation)
    {
        using wsl::windows::wslc::services::RegistryService;
        const auto& testImage = AlpineTestImage();
        TestImageRegistry::Instance().EnsureLoaded(testImage);
        auto session = OpenDefaultElevatedSession();
        auto [registry, address] = StartLocalRegistry(*session, c_username, c_password, 15011);
        const auto addressW = string::MultiByteToWide(address);
        const auto image = TagImageForRegistry(testImage.NameAndTag(), addressW);
        const auto testRoot = std::filesystem::current_path() / L"wslc-e2e-authfile";
        auto directoryCleanup = SetupTestDirectory(testRoot);
        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
            RunWslc(std::format(L"image delete --force {}", image));
            RunWslc(std::format(L"logout {}", addressW));
        });

        RunWslcAndVerify(
            std::format(L"login -u {} -p {} {}", string::MultiByteToWide(c_username), string::MultiByteToWide(c_password), addressW),
            {.ExitCode = 0});
        const auto saved = RegistryService::Get(address);
        const auto authPath = testRoot / L"auth.json";

        // Even while logged in, an explicit empty file must not fall back to the saved identity.
        WriteAuthFile(authPath, {});
        VerifyAuthFailure(RunWslc(std::format(L"push --authfile \"{}\" {}", authPath.wstring(), image)));

        WriteAuthFile(authPath, {{address, {c_username, "incorrect"}}});
        VERIFY_ARE_EQUAL(1u, RunWslc(std::format(L"push --authfile \"{}\" {}", authPath.wstring(), image)).ExitCode.value_or(0));
        VERIFY_ARE_EQUAL(saved, RegistryService::Get(address));

        WriteAuthFile(authPath, {{address, {c_username, c_password}}});
        RunWslcAndVerify(std::format(L"push --authfile \"{}\" {}", authPath.wstring(), image), {.ExitCode = 0});
        RunWslcAndVerify(std::format(L"image delete --force {}", image), {.ExitCode = 0});
        RunWslcAndVerify(std::format(L"pull --authfile \"{}\" {}", authPath.wstring(), image), {.ExitCode = 0});
        VERIFY_ARE_EQUAL(saved, RegistryService::Get(address));
        VerifyLogoutSucceeds(addressW);

        // The operation must not have saved its credentials for the next command.
        VerifyAuthFailure(RunWslc(std::format(L"push {}", image)));
    }

    WSLC_TEST_METHOD(WSLCE2E_Registry_AuthFile_MultiRegistryBuildAndConcurrentIsolation)
    {
        const auto& testImage = AlpineTestImage();
        TestImageRegistry::Instance().EnsureLoaded(testImage);
        auto session = OpenDefaultElevatedSession();
        auto [firstRegistry, firstAddress] = StartLocalRegistry(*session, c_username, c_password, 15012);
        auto [secondRegistry, secondAddress] = StartLocalRegistry(*session, c_username, "second-password", 15013);
        const auto firstImage = TagImageForRegistry(testImage.NameAndTag(), string::MultiByteToWide(firstAddress));
        const auto secondImage = TagImageForRegistry(testImage.NameAndTag(), string::MultiByteToWide(secondAddress));
        const auto firstIsolatedImage = firstImage + L"-isolated";
        const auto secondIsolatedImage = secondImage + L"-isolated";
        const auto testRoot = std::filesystem::current_path() / L"wslc-e2e-authfile-build";
        auto directoryCleanup = SetupTestDirectory(testRoot);
        auto imageCleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
            RunWslc(std::format(L"image delete --force {} {} {} {}", firstImage, secondImage, firstIsolatedImage, secondIsolatedImage));
        });
        const auto goodPath = testRoot / L"good.json";
        const auto badPath = testRoot / L"bad.json";
        WriteAuthFile(goodPath, {{firstAddress, {c_username, c_password}}, {secondAddress, {c_username, "second-password"}}});
        WriteAuthFile(badPath, {{firstAddress, {c_username, "incorrect"}}, {secondAddress, {c_username, "incorrect"}}});
        RunWslcAndVerify(std::format(L"push --authfile \"{}\" {}", goodPath.wstring(), firstImage), {.ExitCode = 0});
        RunWslcAndVerify(std::format(L"push --authfile \"{}\" {}", goodPath.wstring(), secondImage), {.ExitCode = 0});
        for (const auto& [source, target] : {std::pair{firstImage, firstIsolatedImage}, std::pair{secondImage, secondIsolatedImage}})
        {
            RunWslcAndVerify(std::format(L"tag {} {}", source, target), {.ExitCode = 0});
            RunWslcAndVerify(std::format(L"push --authfile \"{}\" {}", goodPath.wstring(), target), {.ExitCode = 0});
        }

        const auto goodContext = testRoot / L"good-context";
        const auto badContext = testRoot / L"bad-context";
        const auto writeContext = [&](const auto& path, const auto& first, const auto& second) {
            std::filesystem::create_directory(path);
            WriteTestFileContent(
                path / L"Dockerfile",
                std::format(
                    "FROM {} AS first\nFROM {}\nCOPY --from=first /etc/alpine-release /registry-a-release\n",
                    string::WideToMultiByte(first),
                    string::WideToMultiByte(second)));
        };
        // Distinct tags prevent BuildKit from coalescing the concurrent registry-resolution requests.
        writeContext(goodContext, firstImage, secondImage);
        writeContext(badContext, firstIsolatedImage, secondIsolatedImage);
        const auto build = [&](const std::filesystem::path& authPath, const std::filesystem::path& context) {
            return RunWslc(std::format(
                L"build --authfile \"{}\" --pull --no-cache --output type=cacheonly \"{}\"", authPath.wstring(), context.wstring()));
        };

        auto goodBuild = std::async(std::launch::async, [&]() { return build(goodPath, goodContext); });
        const auto badBuild = build(badPath, badContext);
        goodBuild.get().Verify({.ExitCode = 0});
        VERIFY_ARE_EQUAL(1u, badBuild.ExitCode.value_or(0));
        const auto error = badBuild.Stderr.value_or(L"");
        VERIFY_IS_TRUE(error.find(L"401 Unauthorized") != std::wstring::npos || error.find(L"unauthorized") != std::wstring::npos);
    }

    WSLC_TEST_METHOD(WSLCE2E_Registry_Login_HelpCommand)
    {
        auto result = RunWslc(L"registry login --help");
        result.Verify({.Stderr = L"", .ExitCode = 0});
        VERIFY_IS_FALSE(result.Stdout.value().empty());
    }

    WSLC_TEST_METHOD(WSLCE2E_Registry_Logout_HelpCommand)
    {
        auto result = RunWslc(L"registry logout --help");
        result.Verify({.Stderr = L"", .ExitCode = 0});
        VERIFY_IS_FALSE(result.Stdout.value().empty());
    }

    WSLC_TEST_METHOD(WSLCE2E_Registry_Login_PasswordAndStdinMutuallyExclusive)
    {
        auto result = RunWslc(L"login -u testuser -p testpass --password-stdin localhost:15099");
        VERIFY_ARE_EQUAL(1u, result.ExitCode.value_or(0));
        VERIFY_IS_TRUE(result.Stderr.has_value());
        VERIFY_IS_TRUE(result.Stderr->find(L"--password and --password-stdin are mutually exclusive") != std::wstring::npos);
    }

    WSLC_TEST_METHOD(WSLCE2E_Registry_Login_PasswordStdinRequiresUsername)
    {
        auto result = RunWslc(L"login --password-stdin localhost:15099");
        VERIFY_ARE_EQUAL(1u, result.ExitCode.value_or(0));
        VERIFY_IS_TRUE(result.Stderr.has_value());
        VERIFY_IS_TRUE(result.Stderr->find(L"Must provide --username with --password-stdin") != std::wstring::npos);
    }

    WSLC_TEST_METHOD(WSLCE2E_Registry_Login_InvalidCredentials)
    {
        auto session = OpenDefaultElevatedSession();

        {
            auto [registryContainer, registryAddress] = StartLocalRegistry(*session, c_username, c_password, 15003);
            auto registryAddressW = string::MultiByteToWide(registryAddress);

            // Login with wrong password should fail.
            {
                auto result =
                    RunWslc(std::format(L"login -u {} -p wrongpassword {}", string::MultiByteToWide(c_username), registryAddressW));
                VERIFY_ARE_EQUAL(1u, result.ExitCode.value_or(0));
                VERIFY_IS_TRUE(result.Stderr.has_value());
                VERIFY_IS_TRUE(result.Stderr->find(L"401 Unauthorized") != std::wstring::npos);
            }

            // Login with wrong username should fail.
            {
                auto result = RunWslc(std::format(L"login -u wronguser -p {} {}", string::MultiByteToWide(c_password), registryAddressW));
                VERIFY_ARE_EQUAL(1u, result.ExitCode.value_or(0));
                VERIFY_IS_TRUE(result.Stderr.has_value());
                VERIFY_IS_TRUE(result.Stderr->find(L"401 Unauthorized") != std::wstring::npos);
            }

            // Login with correct credentials should still succeed after failed attempts.
            {
                auto result = RunWslc(std::format(
                    L"login -u {} -p {} {}", string::MultiByteToWide(c_username), string::MultiByteToWide(c_password), registryAddressW));
                result.Verify({.Stdout = Localization::WSLCCLI_LoginSucceeded() + L"\r\n", .Stderr = L"", .ExitCode = 0});

                VerifyLogoutSucceeds(registryAddressW);
            }
        }
    }

    WSLC_TEST_METHOD(WSLCE2E_Registry_Login_CredentialInputMethods)
    {
        auto session = OpenDefaultElevatedSession();

        {
            auto [registryContainer, registryAddress] = StartLocalRegistry(*session, c_username, c_password, 15002);
            auto registryAddressW = string::MultiByteToWide(registryAddress);
            auto usernameW = string::MultiByteToWide(c_username);
            auto passwordW = string::MultiByteToWide(c_password);

            // Login with -u and -p flags.
            {
                auto result = RunWslc(std::format(L"login -u {} -p {} {}", usernameW, passwordW, registryAddressW));
                result.Verify({.Stdout = Localization::WSLCCLI_LoginSucceeded() + L"\r\n", .Stderr = L"", .ExitCode = 0});

                VerifyLogoutSucceeds(registryAddressW);
            }

            // Login with -u and --password-stdin.
            {
                auto interactive = RunWslcInteractive(std::format(L"login -u {} --password-stdin {}", usernameW, registryAddressW));
                interactive.WriteLine(c_password);
                interactive.CloseStdin();
                auto exitCode = interactive.Wait();
                VERIFY_ARE_EQUAL(0, exitCode, L"Login with --password-stdin should succeed");

                VerifyLogoutSucceeds(registryAddressW);
            }

            // Login with interactive prompts (no flags).
            {
                auto interactive = RunWslcInteractive(std::format(L"login {}", registryAddressW));
                interactive.ExpectStdout("Username: ");
                interactive.WriteLine(c_username);
                interactive.ExpectStdout("Password: ");
                interactive.WriteLine(c_password);
                auto exitCode = interactive.Wait();
                VERIFY_ARE_EQUAL(0, exitCode, L"Interactive login should succeed");

                VerifyLogoutSucceeds(registryAddressW);
            }
        }
    }
};
} // namespace WSLCE2ETests
