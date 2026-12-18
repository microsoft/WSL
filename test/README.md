# Testing

## Setup

Tests are created and executed using the [Test Authoring and Execution Framework (TAEF)](https://docs.microsoft.com/windows-hardware/drivers/taef/). Once you have successfully built and deployed the WSL application, all you need are the TAEF binaries to begin authoring and running tests. It is best practice to use taef binaries included in the Microsoft.Taef nuget package used to compile the tests. For example: `packages\Microsoft.Taef.10.77.230207002\build\Binaries`

## Executing Tests

Executing tests with TAEF is done by invoking the `TE.exe` binary:

1. Open a command prompt with administrative privileges.
2. Navigate to the subdirectory containing the built test binaries (`bin/<X64|Arm64>/<Debug|Release>/`)
3. Execute the binaries via invoking TE and passing the test dll/s as arguments: `TE.exe test1.dll test2.dll test3.dll`

## Reproducing a failure from CI

Record the first failing phase (deployment, distro setup, test body, or
cleanup), test name, build commit, architecture, configuration, `wsl --version`
and `wsl -l -v`. Include the distro, whether it uses systemd, and any
non-default configuration relevant to the test. Use a disposable test
environment: some tests stop distributions or change their configuration.

1. Deploy the build under test and use the matching test binaries. Use
   `TE.exe <test.dll> /list` to confirm the method is in that build.
2. Run just the failing method. For example, from the build output
   directory containing the generated `test.bat` and `wsltests.dll`:

   ```bat
   .\test.bat /name:*BinfmtSurvivesDistroTermination*
   ```

   Confirm the method ran, rather than being skipped or matching zero tests.
   If it only fails in the suite, rerun with the preceding test and preserve
   the original distro startup order.
3. Compare with a known-good build on the same host and distro. If setup
   timed out, compare the outer job deadline with the inner retry window
   before debugging the test assertion. Note the last successful setup step.
4. For an intermittent failure, capture a [WSL trace](../doc/docs/debugging.md)
   around one reproduction. Record timestamps, exit status and the first
   error. Review traces for private data before sharing.

### Example: Windows executables stop launching in WSL 2

In the affected Linux shell, compare `command -v cmd.exe` with running
`/mnt/c/Windows/System32/cmd.exe /c echo ok` (adjust the mount path if
needed). If the absolute path works, check PATH propagation before debugging
process creation. If it fails, first confirm the file is mounted and
interop is intended to be enabled.

Check `/proc/sys/fs/binfmt_misc/WSLInterop` before and after the failing
transition. A missing registration and an unreachable interop server are
different failures. For the latter, record whether `WSL_INTEROP` is set;
an unset variable alone is not proof of failure because `/init` also tries
parent processes. See [how interop works](../doc/docs/technical-documentation/interop.md).

Use `SystemdBinfmtIsRestored` for startup and `BinfmtSurvivesDistroTermination`
for a peer distro shutting down. Both are in [UnitTests.cpp](windows/wsl/UnitTests.cpp).
For an intentionally disabled configuration, verify the same command succeeds
in the enabled control first. Assert the exit status rather than a localized
shell error message.

### Example: a packaged DLL has no symbols

Check the input selected by [CMake](../CMakeLists.txt) before looking in
the build output. In a normal build `wsldevicehost.dll` comes directly
from `Microsoft.WSL.DeviceHost`; only `wsldevicehost.pdb` is linked into
the output directory for symbol publishing. With `WSL_DEVICEHOST_BIN`
set, the local DLL and IDL are used instead and the package PDB link
is skipped. Do not pair a local binary with a package PDB.

Compare the installed DLL with the selected input for the same architecture.
Check the matching PDB in the publishing input and verify that the debugger
loads symbols for the installed DLL. A successful package build alone does
not confirm symbol availability.

## test.bat Options

The following options are handled by `test.bat` / `run-tests.ps1` before invoking TE.exe:

### **/attachdebugger**

Automatically launches WinDbgX and attaches it to the test host process. Requires [WinDbg](https://aka.ms/windbg) to be installed (`winget install Microsoft.WinDbg`). Under the hood it passes `/waitfordebugger /inproc` to TE.exe so tests run in-process, then attaches WinDbgX directly to `TE.exe`.

`test.bat /attachdebugger /name:*MyTest*`

## Useful **TE.exe** Command Line Parameters for Debugging/Executing Tests

Command Line parameters are passed to `TE.exe` after supplying the target `.dll`:

### **/list**

Lists the individual tests loaded from the test `.dll` passed in:

`TE.exe test1.dll test2.dll /list`

### **/name:\<testname\>**

Specifies a specific test or group of tests, supporting wildcards `*` and `?` to execute (without this, every test will be run on invoke):

`TE.exe test1.dll /name:*HelloWorldTest*`

### **/inproc**

Very useful for debugging via WinDbg, executes tests within the TE.exe process and not the TE.ProcessHost.exe child process:

`TE.exe test1.dll /inproc`

### **/breakOnCreate /breakOnError /breakOnInvoke**

Especially useful for WinDbg debugging when coupled with `/inproc`. They break into the debugger if/on: before instantiating a test class, if a error or test failure is logged, and prior to test method invoking, respectively.

`TE.exe test1.dll /inproc /breakOnCreate /breakOnError /breakOnInvoke`

### **/p:\<paramName\>=\<paramName\>**

Used for passing runtime parameters to test methods, as well as to setup and cleanup methods. Be mindful of the use of quotation marks.

`TE.exe test1.dll /p:"foo=hello" /p:"bar=2"`

These variables can be retrieved in test source code using the following example:

```cpp
    using namespace WEX::Common;
    using namespace WEX::TestExecution;

    String runtimeParamString;
    DWORD fooBar;

    VERIFY_SUCCEEDED(RuntimeParameters::TryGetValue(L"foo", runtimeParamString));
    VERIFY_SUCCEEDED(RuntimeParameters::TryGetValue(L"bar", fooBar));
```

### **/runas:<\RunAsType\>**

Specifies the environment to run the tests in:

`TE.exe *.dll /runas:<System|Elevated|Restricted|LowIL|AppContainer|etc>`

### **/sessionTime:<\value\>**

Specify a timeout for the **TE.exe** execution, which aborts on timeout.

`TE.exe test1.dll /sessionTimeout:0:0:0.5 // [Day.]Hour[:Minute[:Second[.FractionalSeconds]]`

## Creating Tests

A good example for [how to create tests with TAEF](https://docs.microsoft.com/windows-hardware/drivers/taef/authoring-tests-in-c--) can be found in the `/test/SimpleTests.cpp`, `/test/MountTests.cpp`, and `/test/CMakeLists.txt`.

Make sure to locate the TAEF header file the files at `%\Program Files (x86)\Windows Kits\10\Testing\Development\inc\WexTestClass.h`.

Below is a brief overview:

### Writing the Test

For tests that only apply to a specific WSL version, use the version-specific test method macros instead of `TEST_METHOD`:

- `WSL2_TEST_METHOD(Name)` — test only runs on WSL2
- `WSL1_TEST_METHOD(Name)` — test only runs on WSL1
- `WSLC_TEST_METHOD(Name)` — test only runs on WSL2 (for use in WSLC test classes)
- `TEST_METHOD(Name)` — test runs on both WSL1 and WSL2

These macros use TAEF metadata properties to tag tests with their required WSL version.
When tests are run via `run-tests.ps1` or CloudTest, a `/select:` query automatically
filters out tests that don't match the target version—so they don't appear in results at all
(no "skipped" noise).

For example, consider the file below, named `ExampleTest.cpp`:

```cpp
    #include "WexTestClass.h" // this included be used for creating TAEF tests classes

    #include "Common.h" // referring to /test/Common.h, where general utility functions for interacting with WSL in regards to testing reside

    #define INLINE_TEST_METHOD_MARKUP // optional, but defined within the directory cmake build instructions. this is the practice that the preexisting tests use

    namespace ExampleTest
    {
        class ExampleTest
        {
            TEST_CLASS(ExampleTest) // define this as a test class

            // runs on both WSL1 and WSL2
            TEST_METHOD(HelloWorldTest)
            {
                std::wstring outputExpected = L"Linux on Windows Rocks!\n";
                auto [output, __] = LxsstuLaunchWslAndCaptureOutput(L"echo Linux on Windows Rocks!"); // from /test/Common.h
                VERIFY_ARE_EQUAL(output, outputExpected); // TAEF test method that passes if both are equal, and fails otherwise.
            }

            // only runs on WSL2
            WSL2_TEST_METHOD(Wsl2OnlyTest)
            {
                // ...
            }
        };
    } //namespace ExampleTest
```

For more in-depth examples of writing TAEF tests, check out `/tests/MountTests.cpp` and [Advanced Authoring Tests in C++](https://docs.microsoft.com/windows-hardware/drivers/taef/authoring-tests-in-c--#advanced-authoring-tests-in-c).

## Building Tests

### CMake

For examples on how to get your test/s building within the repo, please view `/test/CMakeLists.txt` for the structure of creating add to the `wsltest.dll`. For additional information on how to use CMake, try [CMake Documentation and Community](https://cmake.org/documentation/).

### Building

Follow the same instructions listed at the root of this repository and build the application as you would regularly.

### Executing

See the parts above for how to run your new test, but if nothing went awry, your shiny new test dll should be placed in the binary directory. Try running it with:

`TE.exe exampletest.dll`

## Existing Tests

To run all existing tests: `TE.exe wsltests.dll`

### SimpleTests

Very basic tests focusing on the connection to WSL. Tests examine commands like `wsl echo`, `wsl --user`, and `wsl --cd`.

Run these with: `TE.exe wsltests.dll /name:*SimpleTests*`

### MountTests

Tests focusing on the `wsl --mount` functionality. These tests include things like: `--bare` mounting, mounting disk partitions, mounting FAT partitions, etc.

Run these with: `TE.exe wsltests.dll /name:*MountTests*`
### NetworkTests

Tests focusing on the networking aspects of WSL. These are also used to test certain functionality like WSL configurations related to networking, mirrored networking, flow steering, etc.

Run these with `TE.exe wsltests.dll /name:*NetworkTests*`
### Plan9Tests

Tests that focus on validating the functionality of the Plan 9 filesystem component of WSL, testing filesystem-related operations like the creation, deletion, and I/O of files and directories.

Run these with: `TE.exe wsltests.dll /name:*Plan9Tests*`

### UnitTests

Tests that assess general Linux behavior from within the distribution and the features/changes WSL has made on the Linux side. This includes process creation, signals, sockets, etc.
The individual tests are located under `linux/unit_test/*.c` with the exception of `systemd` tests, which are defined in the `windows/UnitTests.cpp`.

Run all unit tests with: `TE.exe wsltests.dll /name:*UnitTests*`

To run only `systemd` tests, use: `TE.exe wsltests.dll /name:UnitTests::UnitTests::Systemd*`
