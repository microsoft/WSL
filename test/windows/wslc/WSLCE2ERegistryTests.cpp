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
#include <wslutil.h>

namespace WSLCE2ETests {
using namespace wsl::shared;
using namespace WEX::Logging;

namespace {

    constexpr auto c_username = "wslctest";
    constexpr auto c_password = "password";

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

    WSLC_TEST_METHOD(WSLCE2E_Registry_Login_BuildPullsPrivateBaseImage)
    {
        const auto& testImage = AlpineTestImage();
        TestImageRegistry::Instance().EnsureLoaded(testImage);

        auto session = OpenDefaultElevatedSession();

        auto [registryContainer, registryAddress] = StartLocalRegistry(*session, c_username, c_password, 15014);
        auto registryAddressW = string::MultiByteToWide(registryAddress);

        auto contextDir = std::filesystem::current_path() / "wslc-build-private-base";
        auto removeContextDir = SetupTestDirectory(contextDir);

        constexpr auto builtImage = L"wslc-build-private-base:latest";
        auto registryImageName = TagImageForRegistry(testImage.NameAndTag(), registryAddressW);

        auto cleanup = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&]() {
            RunWslc(std::format(L"image delete --force {}", builtImage));
            RunWslc(std::format(L"image delete --force {}", registryImageName));
            RunWslc(std::format(L"logout {}", registryAddressW));
        });

        auto result = RunWslc(std::format(
            L"login -u {} -p {} {}", string::MultiByteToWide(c_username), string::MultiByteToWide(c_password), registryAddressW));
        result.Verify({.Stdout = Localization::WSLCCLI_LoginSucceeded() + L"\r\n", .Stderr = L"", .ExitCode = 0});

        RunWslcAndVerify(std::format(L"push {}", registryImageName), {.ExitCode = 0});
        RunWslcAndVerify(std::format(L"image delete --force {}", registryImageName), {.ExitCode = 0});

        // The base image only exists in the authenticated registry, so the build must use the saved login to pull it.
        WriteTestFileContent(contextDir / "Dockerfile", std::format("FROM {}\nRUN echo built\n", string::WideToMultiByte(registryImageName)));

        RunWslcAndVerify(std::format(L"build -t {} \"{}\"", builtImage, contextDir.wstring()), {.ExitCode = 0});

        // Without the saved login, the same build is rejected by the registry.
        VerifyLogoutSucceeds(registryAddressW);
        RunWslcAndVerify(std::format(L"image delete --force {}", builtImage), {.ExitCode = 0});

        result = RunWslc(std::format(L"build --no-cache -t {} \"{}\"", builtImage, contextDir.wstring()));
        VERIFY_ARE_NOT_EQUAL(0u, result.ExitCode.value_or(0));
        VERIFY_IS_TRUE(result.Stderr.has_value());
        VERIFY_IS_TRUE(result.Stderr->find(L"401 Unauthorized") != std::wstring::npos);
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
