// Copyright (C) Microsoft Corporation. All rights reserved.

//go:build windows && (amd64 || arm64)

package wslc

import (
	"errors"
	"net/netip"
	"reflect"
	"runtime"
	"syscall"
	"testing"
	"unsafe"
)

// These snapshots deliberately live in pointer-free opaque buffers, just like
// native settings. Only the marshalling arena keeps their referents alive.
type containerSnapshot struct {
	name, host, domain *byte
	ports              *nativePortMapping
	volumes            *nativeVolume
	namedVolumes       *nativeNamedVolume
	networks           *nativeContainerNetwork
	additions, drops   **byte
	process            *[9]uint64
}

type processSnapshot struct {
	directory *byte
	argv, env **byte
	callbacks nativeProcessCallbacks
	context   uintptr
}

func TestContainerBorrowedSettings(t *testing.T) {
	for _, fail := range []bool{false, true} {
		t.Run(map[bool]string{false: "success", true: "creation failure"}[fail], func(t *testing.T) {
			before := registrySize()
			exitCode := int32(-1)
			sdk := testSDK(t, map[string]any{
				"WslcInitContainerSettings": func(image *byte, _ *[19]uint64) uintptr {
					if byteString(image) != "image:test" {
						t.Error("incorrect image")
					}
					return 0
				},
				"WslcSetContainerSettingsName":       func(p *containerSnapshot, name *byte) uintptr { p.name = name; return 0 },
				"WslcSetContainerSettingsHostName":   func(p *containerSnapshot, name *byte) uintptr { p.host = name; return 0 },
				"WslcSetContainerSettingsDomainName": func(p *containerSnapshot, name *byte) uintptr { p.domain = name; return 0 },
				"WslcSetContainerSettingsFlags": func(_ uintptr, flags ContainerFlags) uintptr {
					if flags != ContainerFlagPrivileged {
						t.Error("incorrect container flags")
					}
					return 0
				},
				"WslcSetContainerSettingsPortMappings": func(p *containerSnapshot, values *nativePortMapping, count uint32) uintptr {
					p.ports = values
					if count != 1 {
						t.Error("incorrect ports count")
					}
					return 0
				},
				"WslcSetContainerSettingsVolumes": func(p *containerSnapshot, values *nativeVolume, count uint32) uintptr {
					p.volumes = values
					if count != 1 {
						t.Error("incorrect volumes count")
					}
					return 0
				},
				"WslcSetContainerSettingsNamedVolumes": func(p *containerSnapshot, values *nativeNamedVolume, count uint32) uintptr {
					p.namedVolumes = values
					if count != 1 {
						t.Error("incorrect named volumes count")
					}
					return 0
				},
				"WslcSetContainerSettingsNetworks": func(p *containerSnapshot, values *nativeContainerNetwork, count uint32) uintptr {
					p.networks = values
					if count != 1 {
						t.Error("incorrect network count")
					}
					return 0
				},
				"WslcSetContainerSettingsCapabilityAdditions": func(p *containerSnapshot, values **byte, count uint32) uintptr {
					p.additions = values
					if count != 1 {
						t.Error("incorrect additions count")
					}
					return 0
				},
				"WslcSetContainerSettingsCapabilityDrops": func(p *containerSnapshot, values **byte, count uint32) uintptr {
					p.drops = values
					if count != 1 {
						t.Error("incorrect drops count")
					}
					return 0
				},
				"WslcInitProcessSettings":                func(*[9]uint64) uintptr { return 0 },
				"WslcSetProcessSettingsWorkingDirectory": func(p *processSnapshot, value *byte) uintptr { p.directory = value; return 0 },
				"WslcSetProcessSettingsCmdLine": func(p *processSnapshot, argv **byte, count uintptr) uintptr {
					p.argv = argv
					if count != 2 {
						t.Error("incorrect argv count")
					}
					return 0
				},
				"WslcSetProcessSettingsEnvVariables": func(p *processSnapshot, env **byte, count uintptr) uintptr {
					p.env = env
					if count != 2 {
						t.Error("incorrect environment count")
					}
					return 0
				},
				"WslcSetProcessSettingsFlags": func(_ uintptr, flags ProcessFlags) uintptr {
					if flags != ProcessFlagStdin {
						t.Error("incorrect process flags")
					}
					return 0
				},
				"WslcSetProcessSettingsCallbacks": func(p *processSnapshot, callbacks *nativeProcessCallbacks, context uintptr) uintptr {
					p.callbacks, p.context = *callbacks, context
					return 0
				},
				"WslcSetContainerSettingsInitProcess": func(p *containerSnapshot, process *[9]uint64) uintptr { p.process = process; return 0 },
				"WslcCreateContainer": func(_ uintptr, p *containerSnapshot, out *uintptr, _ **uint16) uintptr {
					runtime.GC()
					if byteString(p.name) != "test" || byteString(p.host) != "host" || byteString(p.domain) != "domain" {
						t.Error("lost container strings")
					}
					if p.ports.WindowsPort != 123 || p.ports.ContainerPort != 456 {
						t.Error("lost port mapping")
					}
					address := unsafe.Slice((*byte)(p.ports.WindowsAddress), 128)
					if address[0] != 2 || !reflect.DeepEqual(address[4:8], []byte{127, 0, 0, 1}) {
						t.Error("incorrect IPv4 sockaddr")
					}
					if wideString(p.volumes.WindowsPath) != `C:\host` || byteString(p.volumes.ContainerPath) != "/host" || p.volumes.ReadOnly != 1 {
						t.Error("lost volume strings or BOOL")
					}
					if byteString(p.namedVolumes.Name) != "data" || byteString(p.namedVolumes.ContainerPath) != "/data" {
						t.Error("lost named volume")
					}
					if byteString(p.networks.Name) != "net" || p.networks.AliasCount != 2 {
						t.Error("lost network")
					}
					aliases := unsafe.Slice(p.networks.Aliases, 2)
					if byteString(aliases[0]) != "one" || byteString(aliases[1]) != "two" {
						t.Error("lost network aliases")
					}
					if *(*[4]byte)(p.networks.IPv4) != [4]byte{10, 0, 0, 2} || *(*[16]byte)(p.networks.IPv6) != netip.MustParseAddr("fd00::2").As16() {
						t.Error("incorrect static addresses")
					}
					if byteString(*p.additions) != "NET_ADMIN" || byteString(*p.drops) != "CHOWN" {
						t.Error("lost capabilities")
					}
					process := (*processSnapshot)(unsafe.Pointer(p.process))
					if byteString(process.directory) != "/work" || byteString(*process.argv) != "/bin/echo" || byteString(unsafe.Slice(process.argv, 2)[1]) != "hello" {
						t.Error("lost process command")
					}
					if byteString(*process.env) != "KEY=one" || byteString(unsafe.Slice(process.env, 2)[1]) != "KEY=two" {
						t.Error("environment order or duplicate lost")
					}
					syscall.SyscallN(process.callbacks.Exit, 7, process.context)
					if fail {
						return uintptr(ErrImageNotFound)
					}
					*out = 42
					return 0
				},
				"WslcReleaseContainer": func(uintptr) uintptr { return 0 },
			})
			session := &Session{&resource{sdk: sdk, handle: 1}}
			container, err := session.CreateContainer(ContainerSettings{
				ImageName: "image:test", Name: "test", HostName: "host", DomainName: "domain", Flags: ContainerFlagPrivileged,
				PortMappings: []ContainerPortMapping{{WindowsPort: 123, ContainerPort: 456, WindowsAddress: netip.MustParseAddr("127.0.0.1")}},
				Volumes:      []ContainerVolume{{WindowsPath: `C:\host`, ContainerPath: "/host", ReadOnly: true}},
				NamedVolumes: []ContainerNamedVolume{{Name: "data", ContainerPath: "/data"}},
				Networks: []ContainerNetwork{{
					Name: "net", Aliases: []string{"one", "two"},
					IPv4Address: netip.MustParseAddr("10.0.0.2"), IPv6Address: netip.MustParseAddr("fd00::2"),
				}},
				CapabilityAdditions: []string{"NET_ADMIN"}, CapabilityDrops: []string{"CHOWN"},
				InitProcess: &ProcessSettings{
					WorkingDirectory: "/work", CommandLine: []string{"/bin/echo", "hello"},
					Environment: []string{"KEY=one", "KEY=two"}, Flags: ProcessFlagStdin,
					Callbacks: &ProcessCallbacks{OnExit: func(code int32) { exitCode = code }},
				},
			})
			if fail {
				if !errors.Is(err, ErrImageNotFound) || container != nil || registrySize() != before {
					t.Fatalf("failed creation leaked state: %v", err)
				}
			} else {
				if err != nil {
					t.Fatal(err)
				}
				if registrySize() != before+1 {
					t.Fatal("callback root did not survive creation")
				}
				if err := container.Close(); err != nil || registrySize() != before {
					t.Fatalf("release leaked callbacks: %v", err)
				}
			}
			if exitCode != 7 {
				t.Fatal("process callback did not reach user code")
			}
		})
	}
}

func TestReturnedDataCopiedAndFreed(t *testing.T) {
	var a arena
	defer a.close()
	image := pinned(&a, &nativeImageInfo{SHA256: [32]byte{1, 2}, SizeBytes: 1 << 40, CreatedUnixTime: 1 << 35})
	copy(image.Name[:], "test-image")
	network := pinned(&a, &nativeNetworkInfo{
		Flags: NetworkFlagEnableIPv6, CreatedUnixTime: 1 << 40,
		IPv6Prefix: 64, IPv6Subnet: netip.MustParseAddr("fd00::").As16(), IPv6Gateway: netip.MustParseAddr("fd00::1").As16(),
	})
	copy(network.Name[:], "test-net")
	inspect, token := a.text(`{"State":"running"}`), a.text("auth-token")
	freed := make(map[unsafe.Pointer]int)
	sdk := testSDK(t, map[string]any{
		"WslcListSessionImages": func(_ uintptr, out **nativeImageInfo, count *uint32) uintptr { *out, *count = image, 1; return 0 },
		"WslcListSessionNetworks": func(_ uintptr, out **nativeNetworkInfo, count *uint32, _ **uint16) uintptr {
			*out, *count = network, 1
			return 0
		},
		"WslcInspectContainer": func(_ uintptr, out **byte) uintptr { *out = inspect; return 0 },
		"WslcSessionAuthenticate": func(_ uintptr, server, username, password *byte, out **byte, kind *IdentityTokenType, _ **uint16) uintptr {
			if byteString(server) != "registry" || byteString(username) != "user" || byteString(password) != "pass" {
				t.Error("incorrect auth inputs")
			}
			*out, *kind = token, IdentityTokenCredentials
			return 0
		},
	})
	sdk.releaseMemory = func(p unsafe.Pointer) { freed[p]++ }
	session := &Session{&resource{sdk: sdk, handle: 1}}
	images, err := session.ListImages()
	if err != nil {
		t.Fatal(err)
	}
	networks, err := session.ListNetworks()
	if err != nil {
		t.Fatal(err)
	}
	container := &Container{&resource{sdk: sdk, handle: 2}}
	json, err := container.Inspect()
	if err != nil {
		t.Fatal(err)
	}
	auth, kind, err := session.Authenticate("registry", "user", "pass")
	if err != nil {
		t.Fatal(err)
	}
	image.Name[0], network.Name[0], *inspect, *token = 'x', 'x', 'x', 'x'
	if images[0].Name != "test-image" || images[0].SizeBytes != 1<<40 || images[0].CreatedUnixTime != 1<<35 || images[0].SHA256[1] != 2 {
		t.Fatalf("incorrect image copy: %+v", images)
	}
	if networks[0].Name != "test-net" || networks[0].IPv6Subnet.String() != "fd00::/64" || networks[0].IPv6Gateway.String() != "fd00::1" {
		t.Fatalf("incorrect network copy: %+v", networks)
	}
	if json != `{"State":"running"}` || auth != "auth-token" || kind != IdentityTokenCredentials {
		t.Fatal("native string result was not copied")
	}
	for _, p := range []unsafe.Pointer{unsafe.Pointer(image), unsafe.Pointer(network), unsafe.Pointer(inspect), unsafe.Pointer(token)} {
		if freed[p] != 1 {
			t.Errorf("returned allocation freed %d times", freed[p])
		}
	}
}

func TestArchiveHandleAndPathMarshalling(t *testing.T) {
	const bytes = uint64(1<<40 + 123)
	const handle = syscall.Handle(123)
	sdk := testSDK(t, map[string]any{
		"WslcImportSessionImage": func(_ uintptr, name *byte, file uintptr, size uint64, options *nativeImageOptions, _ **uint16) uintptr {
			if byteString(name) != "image" || file != uintptr(handle) || size != bytes || *options != (nativeImageOptions{}) {
				t.Error("incorrect handle-based import arguments")
			}
			return 0
		},
		"WslcLoadSessionImage": func(_ uintptr, file uintptr, size uint64, options *nativeImageOptions, _ **uint16) uintptr {
			if file != uintptr(handle) || size != bytes || *options != (nativeImageOptions{}) {
				t.Error("incorrect handle-based load arguments")
			}
			return 0
		},
		"WslcImportSessionImageFromFile": func(_ uintptr, name *byte, path *uint16, _ *nativeImageOptions, _ **uint16) uintptr {
			if byteString(name) != "image" || wideString(path) != `C:\images\rootfs.tar` {
				t.Error("incorrect file import encoding")
			}
			return 0
		},
		"WslcLoadSessionImageFromFile": func(_ uintptr, path *uint16, _ *nativeImageOptions, _ **uint16) uintptr {
			if wideString(path) != `C:\images\image.tar` {
				t.Error("incorrect file load encoding")
			}
			return 0
		},
	})
	session := &Session{&resource{sdk: sdk, handle: 1}}
	for _, err := range []error{
		session.ImportImage("image", handle, bytes, nil), session.LoadImage(handle, bytes, nil),
		session.ImportImageFromFile("image", `C:\images\rootfs.tar`, nil),
		session.LoadImageFromFile(`C:\images\image.tar`, nil),
	} {
		if err != nil {
			t.Fatal(err)
		}
	}
}
