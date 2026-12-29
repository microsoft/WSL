# WSL Tests
#
# Shared fixtures and helpers live in ../common/, along with the unit tests for
# src/windows/common.

target_sources(wsltests PRIVATE
    DrvFsTests.cpp
    InstallerTests.cpp
    MountTests.cpp
    NetworkTests.cpp
    Plan9ProtocolTests.cpp
    Plan9Tests.cpp
    PluginTests.cpp
    PolicyTests.cpp
    SimpleTests.cpp
    UnitTests.cpp

    PluginTests.h
)

# N.B. These sources are compiled into wsltests, which is defined in the parent
# directory. Source file properties are scoped to the directory that sets them,
# so per-source include directories are set there instead. The precompiled header
# comes from the target, via target_precompile_headers(wsltests REUSE_FROM common).

# Add include directories needed for WSL tests.
target_include_directories(wsltests PRIVATE
    ${CMAKE_SOURCE_DIR}/test
    ${CMAKE_SOURCE_DIR}/test/windows
    ${CMAKE_SOURCE_DIR}/test/windows/common
    ${CMAKE_SOURCE_DIR}/test/windows/wsl
)
