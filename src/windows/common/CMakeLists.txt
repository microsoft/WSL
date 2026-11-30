set(SOURCES
    APICompat.cpp
    ConsoleProgressBar.cpp
    ConsoleProgressIndicator.cpp
    ConsoleState.cpp
    wslc/models/ContainerModel.cpp
    DeviceHostProxy.cpp
    disk.cpp
    Distribution.cpp
    Dmesg.cpp
    DnsResolver.cpp
    DnsTunnelingChannel.cpp
    EventStore.cpp
    ExecutionContext.cpp
    filesystem.cpp
    GnsChannel.cpp
    GnsPortTrackerChannel.cpp
    GuestConnector.cpp
    GuestDeviceManager.cpp
    HandleConsoleProgressBar.cpp
    hcs.cpp
    helpers.cpp
    hvsocket.cpp
    wslc/services/ICredentialStorage.cpp
    wslc/services/FileCredStorage.cpp
    wslc/services/WinCredStorage.cpp
    wslc/cli/InputChannel.cpp
    wslc/cli/OutputChannel.cpp
    wslc/cli/Terminal.cpp
    wslc/cli/TableData.cpp
    wslc/cli/TableRenderer.cpp
    interop.cpp
    HandleIO.cpp
    Localization.cpp
    lxssbusclient.cpp
    lxssclient.cpp
    LxssHttpProxy.cpp
    LxssMessagePort.cpp
    LxssSecurity.cpp
    LxssServerPort.cpp
    MountSpecParsing.cpp
    NatNetworking.cpp
    OpenVmmConsommeNetworking.cpp
    notifications.cpp
    Redirector.cpp
    registry.cpp
    relay.cpp
    RingBuffer.cpp
    socket.cpp
    string.cpp
    SubProcess.cpp
    svccomm.cpp
    timestamp.cpp
    UnixSocketRelay.cpp
    VTSupport.cpp
    vsock.cpp
    WindowsUpdateIntegration.cpp
    WSLCContainerLauncher.cpp
    ConsommeNetworking.cpp
    WSLCProcessLauncher.cpp
    WSLCRestartScheduler.cpp
    WslClient.cpp
    WslCoreConfig.cpp
    WslCoreFilesystem.cpp
    WslCoreFirewallSupport.cpp
    WslCoreHostDnsInfo.cpp
    WslCoreNetworkEndpointSettings.cpp
    WslCoreNetworkingSupport.cpp
    WslInstall.cpp
    WslSecurity.cpp
    VirtualMachineBackend.cpp
    HcsVirtualMachineBackend.cpp
    OpenVmmVirtualMachineBackend.cpp
    SlowOperationWatcher.cpp
    WslTelemetry.cpp
    wslutil.cpp
    install.cpp
    wslc/WSLCProxy.cpp
    wslc/settings/WSLCUserSettings.cpp
    notifications.cpp)

set(HEADERS
    ../../../generated/Localization.h
    APICompat.h
    ../inc/docker_schema.h
    ../inc/wslc_schema.h
    ../inc/lxssbusclient.h
    ../inc/lxssclient.h
    ../inc/LxssDynamicFunction.h
    ../inc/RegistryWatcher.h
    ../inc/traceloggingconfig.h
    ../inc/wdk.h
    ../inc/wsl.h
    ../inc/wslconfig.h
    ../inc/wslhost.h
    ../inc/wslpolicies.h
    ../inc/WslPluginApi.h
    ../inc/wslrelay.h
    ../../shared/inc/CommandLine.h
    ../../shared/inc/defs.h
    ../../shared/inc/hns_schema.h
    ../../shared/inc/JsonUtils.h
    ../../shared/inc/lxfsshares.h
    ../../shared/inc/lxinitshared.h
    ../../shared/inc/message.h
    ../../shared/inc/prettyprintshared.h
    ../../shared/inc/retryshared.h
    ../../shared/inc/SocketChannel.h
    ../../shared/inc/socketshared.h
    ../../shared/inc/stringshared.h
    ConsoleProgressBar.h
    ConsoleProgressIndicator.h
    ConsoleState.h
    COMImplClass.h
    RuntimeClass.h
    wslc/models/ContainerModel.h
    DeviceHostProxy.h
    disk.hpp
    Distribution.h
    Dmesg.h
    DnsResolver.h
    DnsTunnelingChannel.h
    EventStore.h
    ExecutionContext.h
    filesystem.hpp
    GnsChannel.h
    GnsPortTrackerChannel.h
    GuestConnector.h
    GuestDeviceManager.h
    HandleConsoleProgressBar.h
    hcs.hpp
    hcs_schema.h
    helpers.hpp
    hvsocket.hpp
    wslc/services/ICredentialStorage.h
    wslc/services/FileCredStorage.h
    wslc/services/WinCredStorage.h
    wslc/cli/InputChannel.h
    wslc/cli/OutputChannel.h
    wslc/cli/Terminal.h
    wslc/cli/TableData.h
    wslc/cli/TableRenderer.h
    INetworkingEngine.h
    interop.hpp
    HandleIO.h
    LxssHttpProxy.h
    LxssMessagePort.h
    LxssPort.h
    LxssSecurity.h
    LxssServerPort.h
    MountSpecParsing.h
    NatNetworking.h
    OpenVmmConsommeNetworking.h
    notifications.h
    precomp.h
    Redirector.h
    registry.hpp
    relay.hpp
    RingBuffer.h
    socket.hpp
    string.hpp
    Stringify.h
    SubProcess.h
    svccomm.hpp
    timestamp.hpp
    UnixSocketRelay.h
    VTSupport.h
    WindowsUpdateIntegration.h
    WSLCContainerLauncher.h
    WSLCContainerEntry.h
    ConsommeNetworking.h
    WSLCProcessLauncher.h
    WSLCRestartScheduler.h
    WslClient.h
    vsock.hpp
    WslCoreConfig.h
    WslCoreFilesystem.h
    WslCoreFirewallSupport.h
    WslCoreHostDnsInfo.h
    WslCoreMessageQueue.h
    WslCoreNetworkEndpointSettings.h
    WslCoreNetworkingSupport.h
    WslInstall.h
    WslSecurity.h
    IVirtualMachineBackend.h
    HcsVirtualMachineBackend.h
    OpenVmmVirtualMachineBackend.h
    SlowOperationWatcher.h
    WslTelemetry.h
    wslutil.h
    wslc/EnumVariantMap.h
    wslc/WSLCProxy.h
    wslc/settings/WSLCUserSettings.h
    wslc/WSLCSessionDefaults.h
    )

add_library(common STATIC ${SOURCES} ${HEADERS})
add_dependencies(common wslserviceidl wsldevicehostidl localization wslservicemc wslinstalleridl yaml-cpp)

target_precompile_headers(common PRIVATE precomp.h)
set_target_properties(common PROPERTIES FOLDER windows)
target_include_directories(common PUBLIC ${CMAKE_CURRENT_BINARY_DIR}/../service/mc/${TARGET_PLATFORM}/${CMAKE_BUILD_TYPE})

# common calls into HCS, HNS, the IP helper API, the VHD APIs, MSI, WinTrust and
# the config file parser, so anything linking common needs those libraries too.
# PUBLIC propagates them instead of making each consumer restate them.
# yaml-cpp backs WSLCUserSettings, advapi32 the credential manager APIs used by
# WinCredStorage, and Crypt32 the data protection APIs used by FileCredStorage.
target_link_libraries(common PUBLIC ${HCS_LINK_LIBRARIES} ${MSI_LINK_LIBRARIES} VirtDisk.lib configfile yaml-cpp advapi32 Crypt32.lib Winhttp.lib wslopenvmm_client)

# Keep backend imports out of clients that only use common utilities, such as the MSIX launchers.
set_source_files_properties(
    VirtualMachineBackend.cpp
    HcsVirtualMachineBackend.cpp
    OpenVmmVirtualMachineBackend.cpp
    PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
# WSLCUserSettings.cpp uses yaml-cpp headers.
# The per-source include path and definition below only apply when the file is
# compiled on its own, so keep it out of the unity sources.
set_source_files_properties(wslc/settings/WSLCUserSettings.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${yaml-cpp_SOURCE_DIR}/include"
    COMPILE_DEFINITIONS "YAML_CPP_STATIC_DEFINE"
    SKIP_UNITY_BUILD_INCLUSION ON)
