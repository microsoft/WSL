// Copyright (C) Microsoft Corporation. All rights reserved.

//go:build windows && (amd64 || arm64)

package wslc

import "net/netip"

type SessionFeatureFlags uint32

const (
	SessionFeatureNone SessionFeatureFlags = 0
	SessionFeatureGPU  SessionFeatureFlags = 4
)

type SessionCreationFlags uint32

const (
	SessionCreationNone             SessionCreationFlags = 0
	SessionCreationPersistent       SessionCreationFlags = 1
	SessionCreationOpenExistingOnly SessionCreationFlags = 2
)

type SessionTerminationReason uint32

const (
	SessionTerminationUnknown SessionTerminationReason = iota
	SessionTerminationShutdown
	SessionTerminationCrashed
)

type ContainerNetworkingMode uint32

const (
	NetworkingNone ContainerNetworkingMode = iota
	NetworkingBridged
)

type ContainerFlags uint32

const (
	ContainerFlagNone       ContainerFlags = 0
	ContainerFlagAutoRemove ContainerFlags = 1
	ContainerFlagGPU        ContainerFlags = 2
	ContainerFlagPrivileged ContainerFlags = 4
)

type ContainerStartFlags uint32

const (
	ContainerStartNone             ContainerStartFlags = 0
	ContainerStartAttach           ContainerStartFlags = 1
	ContainerStartDeferIOCallbacks ContainerStartFlags = 2
)

type DeleteContainerFlags uint32

const (
	DeleteContainerNone  DeleteContainerFlags = 0
	DeleteContainerForce DeleteContainerFlags = 1
)

type ContainerState uint32

const (
	ContainerStateInvalid ContainerState = iota
	ContainerStateCreated
	ContainerStateRunning
	ContainerStateExited
	ContainerStateDeleted
)

type Signal uint32

const (
	SignalNone Signal = 0
	SIGHUP     Signal = 1
	SIGINT     Signal = 2
	SIGQUIT    Signal = 3
	SIGKILL    Signal = 9
	SIGTERM    Signal = 15
)

type ProcessFlags uint32

const (
	ProcessFlagNone  ProcessFlags = 0
	ProcessFlagStdin ProcessFlags = 1
)

type ProcessIOHandle uint32

const (
	Stdin ProcessIOHandle = iota
	Stdout
	Stderr
)

type ProcessState uint32

const (
	ProcessStateUnknown ProcessState = iota
	ProcessStateRunning
	ProcessStateExited
	ProcessStateSignalled
)

type PortProtocol uint32

const (
	TCP PortProtocol = iota
	UDP
)

type VHDType uint32

const (
	VHDDynamic VHDType = iota
	VHDFixed
)

type VHDRequirementsFlags uint32

const (
	VHDFlagNone  VHDRequirementsFlags = 0
	VHDFlagOwner VHDRequirementsFlags = 1
)

type NetworkFlags uint32

const (
	NetworkFlagNone       NetworkFlags = 0
	NetworkFlagEnableIPv4 NetworkFlags = 1
	NetworkFlagEnableIPv6 NetworkFlags = 2
	NetworkFlagInternal   NetworkFlags = 4
)

type ImageProgressStatus uint32

const (
	ImageProgressUnknown ImageProgressStatus = iota
	ImageProgressPulling
	ImageProgressWaiting
	ImageProgressDownloading
	ImageProgressVerifying
	ImageProgressExtracting
	ImageProgressComplete
)

type IdentityTokenType uint32

const (
	IdentityTokenUnknown IdentityTokenType = iota
	IdentityTokenToken
	IdentityTokenCredentials
)

type ComponentFlags uint32

const (
	ComponentNone                   ComponentFlags = 0
	ComponentVirtualMachinePlatform ComponentFlags = 1
	ComponentWSLPackage             ComponentFlags = 2
	ComponentSDKNeedsUpdate         ComponentFlags = 4
)

type InstallOptions uint32

const (
	InstallNone   InstallOptions = 0
	InstallRepair InstallOptions = 1
)

type Version struct {
	Major, Minor, Revision uint32
}

type VHDRequirements struct {
	Name      string
	SizeBytes uint64
	Type      VHDType
	Flags     VHDRequirementsFlags
	UID, GID  uint32
}

// SessionSettings uses the native SDK defaults for zero CPUCount, MemoryMB
// and TimeoutMS. HostLoopback is disabled when empty.
type SessionSettings struct {
	Name, StoragePath  string
	CPUCount, MemoryMB uint32
	TimeoutMS          uint32
	VHD                *VHDRequirements
	FeatureFlags       SessionFeatureFlags
	HostLoopback       string
	CreationFlags      SessionCreationFlags
}

type ContainerPortMapping struct {
	WindowsPort, ContainerPort uint16
	Protocol                   PortProtocol
	// An invalid address uses the SDK's default binding address.
	WindowsAddress netip.Addr
}

type ContainerVolume struct {
	WindowsPath, ContainerPath string
	ReadOnly                   bool
}

type ContainerNamedVolume struct {
	Name, ContainerPath string
	ReadOnly            bool
}

type ContainerNetwork struct {
	Name    string
	Aliases []string
	// Invalid addresses leave address assignment to the runtime.
	IPv4Address, IPv6Address netip.Addr
}

type ContainerSettings struct {
	ImageName, Name, HostName, DomainName string
	InitProcess                           *ProcessSettings
	// NetworkingMode and Networks are mutually exclusive. Nil uses the SDK default.
	NetworkingMode                       *ContainerNetworkingMode
	Flags                                ContainerFlags
	PortMappings                         []ContainerPortMapping
	Volumes                              []ContainerVolume
	NamedVolumes                         []ContainerNamedVolume
	Networks                             []ContainerNetwork
	CapabilityAdditions, CapabilityDrops []string
}

type ProcessSettings struct {
	WorkingDirectory string
	CommandLine      []string
	// Environment contains KEY=value entries, preserving ordering and duplicates.
	Environment []string
	Flags       ProcessFlags
	Callbacks   *ProcessCallbacks
}

// ProcessCallbacks are called synchronously and must not reenter the SDK.
// Registering any callback consumes both output streams. OnExit runs only after
// all output callbacks have finished. The native API may suppress it on Close.
type ProcessCallbacks struct {
	OnStdout func([]byte)
	OnStderr func([]byte)
	OnExit   func(int32)
}

type ImageProgress struct {
	ID                       string
	Status                   ImageProgressStatus
	CurrentBytes, TotalBytes uint64
}

// ImageProgressCallback returns an error to cancel the image operation.
// It must not reenter the SDK.
type ImageProgressCallback func(ImageProgress) error

type PullImageOptions struct {
	URI, RegistryAuth string
	Progress          ImageProgressCallback
}

type PushImageOptions struct {
	Image, RegistryAuth string
	Progress            ImageProgressCallback
}

type TagImageOptions struct {
	Image, Repo, Tag string
}

type ImageInfo struct {
	Name            string
	SHA256          [32]byte
	SizeBytes       int64
	CreatedUnixTime uint64
}

type NetworkSettings struct {
	Name                     string
	Flags                    NetworkFlags
	IPv4Subnet, IPv6Subnet   netip.Prefix
	IPv4Gateway, IPv6Gateway netip.Addr
}

type NetworkInfo struct {
	ID, Name, Driver         string
	CreatedUnixTime          int64
	Flags                    NetworkFlags
	IPv4Subnet, IPv6Subnet   netip.Prefix
	IPv4Gateway, IPv6Gateway netip.Addr
}

type CrashDumpInfo struct {
	DumpPath, ProcessName string
	PID, Signal           uint32
	Timestamp             uint64
}

type InstallProgress struct {
	Component                 ComponentFlags
	ProgressSteps, TotalSteps uint32
}
