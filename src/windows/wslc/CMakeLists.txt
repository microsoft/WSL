set(WSLC_SUBDIRS arguments commands core services tasks)
list(TRANSFORM WSLC_SUBDIRS PREPEND ${CMAKE_CURRENT_SOURCE_DIR}/ OUTPUT_VARIABLE WSLC_SUBDIR_PATHS)

set(SOURCES
    arguments/Argument.cpp
    arguments/ArgumentParser.cpp
    arguments/ArgumentValidation.cpp
    arguments/SpecParsing.cpp

    commands/ContainerAttachCommand.cpp
    commands/ContainerCommand.cpp
    commands/ContainerCpCommand.cpp
    commands/ContainerCreateCommand.cpp
    commands/ContainerExecCommand.cpp
    commands/ContainerExportCommand.cpp
    commands/ContainerInspectCommand.cpp
    commands/ContainerKillCommand.cpp
    commands/ContainerListCommand.cpp
    commands/ContainerLogsCommand.cpp
    commands/ContainerPruneCommand.cpp
    commands/ContainerRemoveCommand.cpp
    commands/ContainerRestartCommand.cpp
    commands/ContainerRunCommand.cpp
    commands/ContainerStartCommand.cpp
    commands/ContainerStatsCommand.cpp
    commands/ContainerStopCommand.cpp
    commands/ImageBuildCommand.cpp
    commands/ImageCommand.cpp
    commands/ImageImportCommand.cpp
    commands/ImageInspectCommand.cpp
    commands/ImageListCommand.cpp
    commands/ImageLoadCommand.cpp
    commands/ImagePruneCommand.cpp
    commands/ImagePullCommand.cpp
    commands/ImagePushCommand.cpp
    commands/ImageRemoveCommand.cpp
    commands/ImageSaveCommand.cpp
    commands/ImageTagCommand.cpp
    commands/InspectCommand.cpp
    commands/NetworkCommand.cpp
    commands/NetworkConnectCommand.cpp
    commands/NetworkCreateCommand.cpp
    commands/NetworkDisconnectCommand.cpp
    commands/NetworkInspectCommand.cpp
    commands/NetworkListCommand.cpp
    commands/NetworkPruneCommand.cpp
    commands/NetworkRemoveCommand.cpp
    commands/RegistryCommand.cpp
    commands/RootCommand.cpp
    commands/SessionCommand.cpp
    commands/SessionEnterCommand.cpp
    commands/SessionListCommand.cpp
    commands/SessionRunCommand.cpp
    commands/SessionShellCommand.cpp
    commands/SessionTerminateCommand.cpp
    commands/SettingsCommand.cpp
    commands/SystemCommand.cpp
    commands/SystemEventsCommand.cpp
    commands/SystemInfoCommand.cpp
    commands/VersionCommand.cpp
    commands/VolumeCommand.cpp
    commands/VolumeCreateCommand.cpp
    commands/VolumeInspectCommand.cpp
    commands/VolumeListCommand.cpp
    commands/VolumePruneCommand.cpp
    commands/VolumeRemoveCommand.cpp

    core/CLIExecutionContext.cpp
    core/Command.cpp
    core/EnvironmentOptions.cpp
    core/Invocation.cpp
    core/Main.cpp

    services/BuildImageCallback.cpp
    services/ConsoleService.cpp
    services/ContainerService.cpp
    services/ImageProgressCallback.cpp
    services/ImageService.cpp
    services/NetworkService.cpp
    services/RegistryService.cpp
    services/SessionService.cpp
    services/VolumeService.cpp

    tasks/CommonTasks.cpp
    tasks/ContainerTasks.cpp
    tasks/ImageTasks.cpp
    tasks/InspectTasks.cpp
    tasks/NetworkTasks.cpp
    tasks/RegistryTasks.cpp
    tasks/SessionTasks.cpp
    tasks/VolumeTasks.cpp
)

set(HEADERS
    arguments/ArgMap.h
    arguments/Argument.h
    arguments/ArgumentConvertedTypes.h
    arguments/ArgumentDefinitions.h
    arguments/ArgumentParser.h
    arguments/ArgumentTypes.h
    arguments/ArgumentValidation.h
    arguments/SpecParsing.h

    commands/ContainerCommand.h
    commands/ImageCommand.h
    commands/InspectCommand.h
    commands/NetworkCommand.h
    commands/RegistryCommand.h
    commands/RootCommand.h
    commands/SessionCommand.h
    commands/SettingsCommand.h
    commands/SystemCommand.h
    commands/VersionCommand.h
    commands/VolumeCommand.h

    core/CLIExecutionContext.h
    core/Command.h
    core/EnvironmentOptions.h
    core/Exceptions.h
    core/ExecutionContextData.h
    core/Invocation.h

    services/BuildImageCallback.h
    services/ConsoleService.h
    services/ContainerService.h
    services/ImageModel.h
    services/ImageProgressCallback.h
    services/ImageService.h
    services/InspectModel.h
    services/NetworkModel.h
    services/NetworkService.h
    services/RegistryService.h
    services/SessionModel.h
    services/SessionService.h
    services/VolumeModel.h
    services/VolumeService.h
    services/WarningCallback.h

    tasks/CommonTasks.h
    tasks/ContainerTasks.h
    tasks/ImageTasks.h
    tasks/InspectTasks.h
    tasks/NetworkTasks.h
    tasks/RegistryTasks.h
    tasks/SessionTasks.h
    tasks/Task.h
    tasks/VolumeTasks.h
)

# Object library for WSLC components.
# Used to build the executable and also unit testing components.
add_library(wslclib OBJECT ${SOURCES} ${HEADERS})

target_include_directories(wslclib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${WSLC_SUBDIR_PATHS})

target_link_libraries(wslclib
                      ${COMMON_LINK_LIBRARIES}
                      common)


target_precompile_headers(wslclib REUSE_FROM common)
set_target_properties(wslclib PROPERTIES FOLDER windows)

# Create wslc.exe
# N.B. Linking wslclib (OBJECT library) brings both object files and
# transitive dependencies. Do not also use $<TARGET_OBJECTS:wslclib>.
add_executable(wslc main.rc resource.h)

target_link_libraries(wslc wslclib)

set_target_properties(wslc PROPERTIES FOLDER windows)

# For prettier source tree browsing
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${SOURCES} ${HEADERS})
