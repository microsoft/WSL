# WSLC Tests
#
# Shared fixtures and helpers live in ../common/.

target_sources(wsltests PRIVATE
    WSLCCLIArgumentUnitTests.cpp
    WSLCCLIBuildImageCallbackUnitTests.cpp
    WSLCCLICommandUnitTests.cpp
    WSLCCLIContainerCommandUnitTests.cpp
    WSLCCLIContainerCopyPathUnitTests.cpp
    WSLCCLIEnvironmentOptionsUnitTests.cpp
    WSLCCLIEnvVarParserUnitTests.cpp
    WSLCCLIExecutionUnitTests.cpp
    WSLCCLIImageDigestUnitTests.cpp
    WSLCCLILabelParserUnitTests.cpp
    WSLCCLIMountParserUnitTests.cpp
    WSLCCLIOptionsParserUnitTests.cpp
    WSLCCLIOutputParserUnitTests.cpp
    WSLCCLIParserUnitTests.cpp
    WSLCCLIResourceLimitsParserUnitTests.cpp
    WSLCCLISecretParserUnitTests.cpp
    WSLCCLITableDataUnitTests.cpp
    WSLCCLITerminalUnitTests.cpp
    WSLCCsvSharedUnitTests.cpp
    WSLCE2EAliasTests.cpp
    WSLCE2EContainerAttachTests.cpp
    WSLCE2EContainerCpTests.cpp
    WSLCE2EContainerCreateTests.cpp
    WSLCE2EContainerExecTests.cpp
    WSLCE2EContainerExportTests.cpp
    WSLCE2EContainerInspectTests.cpp
    WSLCE2EContainerKillTests.cpp
    WSLCE2EContainerListTests.cpp
    WSLCE2EContainerLogsTests.cpp
    WSLCE2EContainerPruneTests.cpp
    WSLCE2EContainerRemoveTests.cpp
    WSLCE2EContainerRestartTests.cpp
    WSLCE2EContainerRunTests.cpp
    WSLCE2EContainerStatsTests.cpp
    WSLCE2EContainerStopTests.cpp
    WSLCE2EContainerTests.cpp
    WSLCE2EEventsTests.cpp
    WSLCE2EGlobalTests.cpp
    WSLCE2EImageBuildTests.cpp
    WSLCE2EImageDeleteTests.cpp
    WSLCE2EImageImportTests.cpp
    WSLCE2EImageInspectTests.cpp
    WSLCE2EImageListTests.cpp
    WSLCE2EImagePruneTests.cpp
    WSLCE2EImagePullTests.cpp
    WSLCE2EImagePushTests.cpp
    WSLCE2EImageSaveTests.cpp
    WSLCE2EImageTagTests.cpp
    WSLCE2EImageTests.cpp
    WSLCE2EInspectTests.cpp
    WSLCE2ENetworkCreateTests.cpp
    WSLCE2ENetworkInspectTests.cpp
    WSLCE2ENetworkListTests.cpp
    WSLCE2ENetworkPruneTests.cpp
    WSLCE2ENetworkRemoveTests.cpp
    WSLCE2ENetworkTests.cpp
    WSLCE2EPushPullTests.cpp
    WSLCE2ERegistryTests.cpp
    WSLCE2ESessionEnterTests.cpp
    WSLCE2ESettingsTests.cpp
    WSLCE2ETlsRegistryTests.cpp
    WSLCE2EVolumeCreateTests.cpp
    WSLCE2EVolumeInspectTests.cpp
    WSLCE2EVolumeListTests.cpp
    WSLCE2EVolumePruneTests.cpp
    WSLCE2EVolumeRemoveTests.cpp
    WSLCE2EVolumeTests.cpp
    WSLCE2EWarningTests.cpp
    WSLCPortParserUnitTests.cpp
    WSLCRestartRequestUnitTests.cpp
    WSLCRestartSchedulerUnitTests.cpp
    WslcSdkTests.cpp
    WslcSdkWinRTTests.cpp
    WSLCSharedLockGateUnitTests.cpp
    WSLCTests.cpp
    WSLCVolumeMountUnitTests.cpp

    CommandLineTestCases.h
    ParserTestCases.h
)

# N.B. These sources are compiled into wsltests, which is defined in the parent
# directory. Source file properties are scoped to the directory that sets them,
# so they would be ignored here. The precompiled header comes from the target
# instead, via target_precompile_headers(wsltests REUSE_FROM common).

# Add include directories needed for WSLC tests.
target_include_directories(wsltests PRIVATE
    ${CMAKE_SOURCE_DIR}/test
    ${CMAKE_SOURCE_DIR}/test/windows
    ${CMAKE_SOURCE_DIR}/test/windows/common
    ${CMAKE_SOURCE_DIR}/test/windows/wslc
    ${CMAKE_SOURCE_DIR}/src/windows/wslc/core
    ${CMAKE_SOURCE_DIR}/src/windows/wslc/commands
    ${CMAKE_SOURCE_DIR}/src/windows/wslc/arguments
    ${CMAKE_SOURCE_DIR}/src/windows/wslc/services
    ${CMAKE_SOURCE_DIR}/src/windows/wslc/tasks
)
