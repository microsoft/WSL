# common/ holds the fixtures and helpers shared by the wsl/ and wslc/ tests, along
# with the unit tests for src/windows/common.
set(SOURCES
    common/COMImplClassUnitTests.cpp
    common/Common.cpp
    common/FilesystemUnitTests.cpp
    common/MountSpecParsingUnitTests.cpp
    common/StringUnitTests.cpp
    common/TestImageRegistry.cpp
    common/ThreadPoolUnitTests.cpp
    common/TimestampUnitTests.cpp
    common/VTSupportUnitTests.cpp
    common/WindowsUpdateTests.cpp
    common/WorkloadStatusTests.cpp
    common/WSLCCredStorageUnitTests.cpp
    common/WSLCE2EHelpers.cpp
    common/WSLCExecutor.cpp
    common/WSLCSettingsUnitTests.cpp
)

set(HEADERS
    common/Common.h
    common/lxsstest.h
    common/TestImageRegistry.h
    common/WSLCCLITestHelpers.h
    common/WSLCE2EHelpers.h
    common/WSLCExecutor.h
)

add_compile_definitions(INLINE_TEST_METHOD_MARKUP)

add_library(wsltests SHARED ${SOURCES} ${HEADERS})

target_sources(wsltests PRIVATE HcsVirtualMachineBackendTests.cpp)
add_dependencies(wsltests initramfs)

add_custom_command(
    TARGET wsltests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${KERNEL_SOURCE_DIR}/bin/${TARGET_PLATFORM}/kernel"
        "$<TARGET_FILE_DIR:wsltests>/kernel"
    VERBATIM)

target_include_directories(wsltests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/common
    ${CMAKE_SOURCE_DIR}/src/linux/plan9
    ${CMAKE_SOURCE_DIR}/src/windows/WslcSDK
    ${CMAKE_BINARY_DIR}/src/windows/WslcSDK/winrt/${TARGET_PLATFORM}/${CMAKE_BUILD_TYPE})
set_property(SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/wsl/NetworkTests.cpp APPEND PROPERTY INCLUDE_DIRECTORIES
    ${CMAKE_SOURCE_DIR}/src/windows/service/exe)
target_link_directories(wsltests PRIVATE ${BIN})
target_precompile_headers(wsltests REUSE_FROM common)
target_link_libraries(wsltests
                      common
                      wslclib
                      wslcsdk
                      ${TAEF_LINK_LIBRARIES}
                      ${COMMON_LINK_LIBRARIES}
                      ${MSI_LINK_LIBRARIES}
                      ${HCS_LINK_LIBRARIES}
                      yaml-cpp
                      ${SERVICE_LINK_LIBRARIES}
                      VirtDisk.lib
                      Wer.lib
                      Dbghelp.lib
                      sfc.lib
                      Crypt32.lib
                      Ncrypt.lib
                      Wininet.lib
                      Winhttp.lib
                      Synchronization.lib)

add_dependencies(wsltests wslserviceidl wslclib wslc wslcsdk wslcsdkwinrtidl)
add_subdirectory(testplugin)
add_subdirectory(wsl)
add_subdirectory(wslc)

# The unload test client must not import wslcsdk.dll.
add_executable(wslcsdkunload WslcSdkUnload.cpp)
target_precompile_headers(wslcsdkunload REUSE_FROM common)
target_include_directories(wslcsdkunload PRIVATE
    ${CMAKE_BINARY_DIR}/src/windows/WslcSDK/winrt/${TARGET_PLATFORM}/${CMAKE_BUILD_TYPE})
target_link_libraries(wslcsdkunload PRIVATE common ${COMMON_LINK_LIBRARIES} ${MSI_LINK_LIBRARIES})
add_dependencies(wslcsdkunload wslcsdk)
add_dependencies(wsltests wslcsdkunload)
set_target_properties(wslcsdkunload PROPERTIES FOLDER windows)

# For prettier source tree browsing
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${SOURCES} ${HEADERS})
