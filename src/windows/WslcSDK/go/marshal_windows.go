// Copyright (C) Microsoft Corporation. All rights reserved.

//go:build windows && (amd64 || arm64)

package wslc

import (
	"encoding/binary"
	"errors"
	"fmt"
	"net"
	"net/netip"
	"strconv"
	"unsafe"
)

//go:uintptrescapes
func (a *arena) call(s *SDK, name string, args ...uintptr) error {
	if a.err != nil {
		return a.err
	}
	return s.call(name, args...)
}

func nativeBool(value bool) int32 {
	if value {
		return 1
	}
	return 0
}

func (a *arena) vhd(value VHDRequirements) *nativeVHD {
	return pinned(a, &nativeVHD{
		Name: a.text(value.Name), SizeBytes: value.SizeBytes, Type: value.Type,
		Flags: value.Flags, UID: value.UID, GID: value.GID,
	})
}

func (a *arena) ip(address netip.Addr, ipv6 bool) unsafe.Pointer {
	if !address.IsValid() {
		return nil
	}
	if address.Zone() != "" || (ipv6 && !address.Is6()) || (!ipv6 && !address.Is4()) {
		a.err = fmt.Errorf("wslc: invalid IPv%d address %q", map[bool]int{false: 4, true: 6}[ipv6], address)
		return nil
	}
	if ipv6 {
		v := address.As16()
		return unsafe.Pointer(pinned(a, &v))
	}
	v := address.As4()
	return unsafe.Pointer(pinned(a, &v))
}

func (a *arena) network(value ContainerNetwork) nativeContainerNetwork {
	return nativeContainerNetwork{
		Name: a.text(value.Name), Aliases: a.texts(value.Aliases), AliasCount: uint32(len(value.Aliases)),
		IPv4: a.ip(value.IPv4Address, false), IPv6: a.ip(value.IPv6Address, true),
	}
}

func (a *arena) socketAddress(address netip.Addr) unsafe.Pointer {
	if !address.IsValid() {
		return nil
	}
	// SOCKADDR_STORAGE is 128 bytes, aligned to eight bytes.
	storage := pinned(a, new([16]uint64))
	bytes := unsafe.Slice((*byte)(unsafe.Pointer(storage)), 128)
	if address.Is4() {
		binary.LittleEndian.PutUint16(bytes, 2 /* AF_INET */)
		ip := address.As4()
		copy(bytes[4:8], ip[:])
	} else {
		binary.LittleEndian.PutUint16(bytes, 23 /* AF_INET6 */)
		ip := address.As16()
		copy(bytes[8:24], ip[:])
		if zone := address.Zone(); zone != "" {
			index, err := strconv.ParseUint(zone, 10, 32)
			if err != nil {
				iface, lookupErr := net.InterfaceByName(zone)
				if lookupErr != nil {
					a.err = fmt.Errorf("wslc: IPv6 zone %q: %w", zone, lookupErr)
					return nil
				}
				index = uint64(iface.Index)
			}
			binary.LittleEndian.PutUint32(bytes[24:28], uint32(index))
		}
	}
	return unsafe.Pointer(storage)
}

func (a *arena) process(s *SDK, settings ProcessSettings) (*[9]uint64, uintptr, error) {
	native := pinned(a, new([9]uint64))
	p := uintptr(unsafe.Pointer(native))
	if err := a.call(s, "WslcInitProcessSettings", p); err != nil {
		return nil, 0, err
	}
	if settings.WorkingDirectory != "" {
		if err := a.call(s, "WslcSetProcessSettingsWorkingDirectory", p, uintptr(unsafe.Pointer(a.text(settings.WorkingDirectory)))); err != nil {
			return nil, 0, err
		}
	}
	if settings.CommandLine != nil {
		if err := a.call(s, "WslcSetProcessSettingsCmdLine", p, uintptr(unsafe.Pointer(a.texts(settings.CommandLine))), uintptr(len(settings.CommandLine))); err != nil {
			return nil, 0, err
		}
	}
	if settings.Environment != nil {
		if err := a.call(s, "WslcSetProcessSettingsEnvVariables", p, uintptr(unsafe.Pointer(a.texts(settings.Environment))), uintptr(len(settings.Environment))); err != nil {
			return nil, 0, err
		}
	}
	if settings.Flags != 0 {
		if err := a.call(s, "WslcSetProcessSettingsFlags", p, uintptr(settings.Flags)); err != nil {
			return nil, 0, err
		}
	}
	callbacks, token := processCallbacks(settings.Callbacks)
	if token != 0 {
		if err := a.call(s, "WslcSetProcessSettingsCallbacks", p, uintptr(unsafe.Pointer(&callbacks)), token); err != nil {
			unregisterCallbacks([]uintptr{token})
			return nil, 0, err
		}
	}
	return native, token, nil
}

func (a *arena) container(s *SDK, settings ContainerSettings) (*[19]uint64, uintptr, error) {
	native := pinned(a, new([19]uint64))
	p := uintptr(unsafe.Pointer(native))
	if err := a.call(s, "WslcInitContainerSettings", uintptr(unsafe.Pointer(a.text(settings.ImageName))), p); err != nil {
		return nil, 0, err
	}
	for _, field := range []struct{ name, value string }{
		{"WslcSetContainerSettingsName", settings.Name},
		{"WslcSetContainerSettingsHostName", settings.HostName},
		{"WslcSetContainerSettingsDomainName", settings.DomainName},
	} {
		if field.value != "" {
			if err := a.call(s, field.name, p, uintptr(unsafe.Pointer(a.text(field.value)))); err != nil {
				return nil, 0, err
			}
		}
	}
	if settings.NetworkingMode != nil {
		if err := a.call(s, "WslcSetContainerSettingsNetworkingMode", p, uintptr(*settings.NetworkingMode)); err != nil {
			return nil, 0, err
		}
	}
	if settings.Flags != 0 {
		if err := a.call(s, "WslcSetContainerSettingsFlags", p, uintptr(settings.Flags)); err != nil {
			return nil, 0, err
		}
	}
	ports := make([]nativePortMapping, len(settings.PortMappings))
	for i, value := range settings.PortMappings {
		ports[i] = nativePortMapping{value.WindowsPort, value.ContainerPort, value.Protocol, a.socketAddress(value.WindowsAddress)}
	}
	volumes := make([]nativeVolume, len(settings.Volumes))
	for i, value := range settings.Volumes {
		volumes[i] = nativeVolume{a.wide(value.WindowsPath), a.text(value.ContainerPath), nativeBool(value.ReadOnly)}
	}
	namedVolumes := make([]nativeNamedVolume, len(settings.NamedVolumes))
	for i, value := range settings.NamedVolumes {
		namedVolumes[i] = nativeNamedVolume{a.text(value.Name), a.text(value.ContainerPath), nativeBool(value.ReadOnly)}
	}
	networks := make([]nativeContainerNetwork, len(settings.Networks))
	for i, value := range settings.Networks {
		networks[i] = a.network(value)
	}
	for _, field := range []struct {
		name  string
		data  unsafe.Pointer
		count int
		set   bool
	}{
		{"WslcSetContainerSettingsPortMappings", unsafe.Pointer(pinnedSlice(a, ports)), len(ports), settings.PortMappings != nil},
		{"WslcSetContainerSettingsVolumes", unsafe.Pointer(pinnedSlice(a, volumes)), len(volumes), settings.Volumes != nil},
		{"WslcSetContainerSettingsNamedVolumes", unsafe.Pointer(pinnedSlice(a, namedVolumes)), len(namedVolumes), settings.NamedVolumes != nil},
		{"WslcSetContainerSettingsNetworks", unsafe.Pointer(pinnedSlice(a, networks)), len(networks), settings.Networks != nil},
		{"WslcSetContainerSettingsCapabilityAdditions", unsafe.Pointer(a.texts(settings.CapabilityAdditions)), len(settings.CapabilityAdditions), settings.CapabilityAdditions != nil},
		{"WslcSetContainerSettingsCapabilityDrops", unsafe.Pointer(a.texts(settings.CapabilityDrops)), len(settings.CapabilityDrops), settings.CapabilityDrops != nil},
	} {
		if field.set {
			if err := a.call(s, field.name, p, uintptr(field.data), uintptr(field.count)); err != nil {
				return nil, 0, err
			}
		}
	}
	if a.err != nil {
		return nil, 0, a.err
	}
	var token uintptr
	if settings.InitProcess != nil {
		process, callbackToken, err := a.process(s, *settings.InitProcess)
		if err != nil {
			return nil, 0, err
		}
		token = callbackToken
		if err := a.call(s, "WslcSetContainerSettingsInitProcess", p, uintptr(unsafe.Pointer(process))); err != nil {
			unregisterCallbacks([]uintptr{token})
			return nil, 0, err
		}
	}
	return native, token, nil
}

func marshalNetwork(a *arena, settings NetworkSettings) (nativeNetworkSettings, error) {
	native := nativeNetworkSettings{Name: a.text(settings.Name), Flags: settings.Flags}
	for _, field := range []struct {
		prefix  netip.Prefix
		gateway netip.Addr
		ipv6    bool
	}{
		{settings.IPv4Subnet, settings.IPv4Gateway, false},
		{settings.IPv6Subnet, settings.IPv6Gateway, true},
	} {
		if field.prefix.IsValid() {
			if field.prefix.Bits() == 0 {
				return native, errors.New("wslc: /0 is reserved by the SDK to mean no subnet")
			}
			if a.ip(field.prefix.Addr(), field.ipv6) != nil {
				if field.ipv6 {
					native.IPv6Subnet = field.prefix.Addr().As16()
					native.IPv6Prefix = uint8(field.prefix.Bits())
				} else {
					native.IPv4Subnet = field.prefix.Addr().As4()
					native.IPv4Prefix = uint8(field.prefix.Bits())
				}
			}
		}
		if a.ip(field.gateway, field.ipv6) != nil {
			if field.ipv6 {
				native.IPv6Gateway = field.gateway.As16()
			} else {
				native.IPv4Gateway = field.gateway.As4()
			}
		}
	}
	return native, a.err
}

func networkInfo(native nativeNetworkInfo) NetworkInfo {
	result := NetworkInfo{
		ID: byteString(&native.ID[0]), Name: byteString(&native.Name[0]), Driver: byteString(&native.Driver[0]),
		CreatedUnixTime: native.CreatedUnixTime, Flags: native.Flags,
	}
	if native.IPv4Prefix != 0 {
		result.IPv4Subnet = netip.PrefixFrom(netip.AddrFrom4(native.IPv4Subnet), int(native.IPv4Prefix))
	}
	if native.IPv6Prefix != 0 {
		result.IPv6Subnet = netip.PrefixFrom(netip.AddrFrom16(native.IPv6Subnet), int(native.IPv6Prefix))
	}
	if native.IPv4Gateway != [4]byte{} {
		result.IPv4Gateway = netip.AddrFrom4(native.IPv4Gateway)
	}
	if native.IPv6Gateway != [16]byte{} {
		result.IPv6Gateway = netip.AddrFrom16(native.IPv6Gateway)
	}
	return result
}
