set(SOURCES
    DistributionRegistration.cpp
    LxssUserCallback.cpp
    LxssUserSession.cpp
    LxssUserSessionFactory.cpp
    LxssIptables.cpp
    LxssHttpProxy.cpp
    LxssInstance.cpp
    PluginManager.cpp
    ServiceMain.cpp
    BridgedNetworking.cpp
    GnsRpcServer.cpp
    GuestTelemetryLogger.cpp
    Lifetime.cpp
    LxssConsoleManager.cpp
    LxssCreateProcess.cpp
    MirroredNetworking.cpp
    WslCoreGuestNetworkService.cpp
    WslCoreInstance.cpp
    WslMirroredNetworking.cpp
    WslCoreTcpIpStateTracking.cpp
    WslCoreVm.cpp
    HcsVirtualMachine.cpp
    WSLCSessionManager.cpp
    WSLCSessionManagerFactory.cpp
    WSLCPluginNotifier.cpp
    main.rc
    ${CMAKE_CURRENT_BINARY_DIR}/../mc/${TARGET_PLATFORM}/${CMAKE_BUILD_TYPE}/wsleventschema.rc
    application.manifest)

set(HEADERS
    ../../inc/comservicehelper.h
    DistributionRegistration.h
    LxssUserCallback.h
    LxssUserSession.h
    LxssUserSessionFactory.h
    LxssIptables.h
    LxssHttpProxy.h
    PluginManager.h
    LxssInstance.h
    BridgedNetworking.h
    GnsRpcServer.h
    GuestTelemetryLogger.h
    IMirroredNetworkManager.h
    Lifetime.h
    LxssConsoleManager.h
    LxssCreateProcess.h
    MirroredNetworking.h
    WslCoreGuestNetworkService.h
    WslCoreInstance.h
    WslMirroredNetworking.h
    WslCoreNetworkEndpoint.h
    WslCoreTcpIpStateTracking.h
    WslCoreVm.h
    HcsVirtualMachine.h
    WSLCSessionManager.h
    WSLCSessionManagerFactory.h
    WSLCPluginNotifier.h)

add_executable(wslservice ${SOURCES} ${HEADERS})
set(WSL_VIRTIOFS_CONTRACT_DIR "" CACHE PATH "Directory containing VirtioFsHostBackendIoctl.h for kernel VirtioFS support")
if(WSL_VIRTIOFS_CONTRACT_DIR)
    if(NOT EXISTS "${WSL_VIRTIOFS_CONTRACT_DIR}/VirtioFsHostBackendIoctl.h")
        message(FATAL_ERROR "WSL_VIRTIOFS_CONTRACT_DIR must contain VirtioFsHostBackendIoctl.h")
    endif()
    target_include_directories(wslservice PRIVATE "${WSL_VIRTIOFS_CONTRACT_DIR}")
    set_property(SOURCE WslCoreVm.cpp APPEND PROPERTY COMPILE_DEFINITIONS WSL_HAS_KERNEL_VIRTIOFS_CONTRACT)
endif()
add_dependencies(wslservice wslserviceidl wslservicemc)
add_compile_definitions(__WRL_CLASSIC_COM__)
add_compile_definitions(__WRL_DISABLE_STATIC_INITIALIZE__)
add_compile_definitions(USE_COM_CONTEXT_DEF=1)
set_target_properties(wslservice PROPERTIES LINK_FLAGS "/merge:minATL=.rdata /include:__minATLObjMap_LxssUserSession_COM /include:__minATLObjMap_WSLCSessionManager_COM")
target_link_libraries(wslservice
                      ${COMMON_LINK_LIBRARIES}
                      ${MSI_LINK_LIBRARIES}
                      ${HCS_LINK_LIBRARIES}
                      ${SERVICE_LINK_LIBRARIES}
                      common
                      configfile
                      legacy_stdio_definitions
                      VirtDisk.lib
                      Winhttp.lib
                      Synchronization.lib
                      yaml-cpp)

target_precompile_headers(wslservice REUSE_FROM common)
set_target_properties(wslservice PROPERTIES FOLDER windows)
