// Copyright (C) Microsoft Corporation. All rights reserved.

//go:build windows && (amd64 || arm64)

package wslc

import "unsafe"

func (s *Session) ListNetworks() ([]NetworkInfo, error) {
	var networks []NetworkInfo
	err := s.r.with(func(handle uintptr) error {
		var data *nativeNetworkInfo
		var count uint32
		err := s.r.sdk.message("WslcListSessionNetworks", handle, uintptr(unsafe.Pointer(&data)), uintptr(unsafe.Pointer(&count)))
		defer s.r.sdk.free(unsafe.Pointer(data))
		if err != nil {
			return err
		}
		networks = make([]NetworkInfo, count)
		for i, value := range unsafe.Slice(data, count) {
			networks[i] = networkInfo(value)
		}
		return nil
	})
	return networks, err
}

func (s *Session) CreateNetwork(settings NetworkSettings) (NetworkInfo, error) {
	var result NetworkInfo
	err := s.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		native, err := marshalNetwork(&a, settings)
		if err != nil {
			return err
		}
		var info nativeNetworkInfo
		if err := s.r.sdk.message("WslcCreateSessionNetwork", handle,
			uintptr(unsafe.Pointer(&native)), uintptr(unsafe.Pointer(&info))); err != nil {
			return err
		}
		result = networkInfo(info)
		return nil
	})
	return result, err
}

func (s *Session) DeleteNetwork(nameOrID string) error {
	return s.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		name := a.text(nameOrID)
		if a.err != nil {
			return a.err
		}
		return s.r.sdk.message("WslcDeleteSessionNetwork", handle, uintptr(unsafe.Pointer(name)))
	})
}

func (s *Session) CreateVHDVolume(options VHDRequirements) error {
	return s.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		native := a.vhd(options)
		if a.err != nil {
			return a.err
		}
		return s.r.sdk.message("WslcCreateSessionVhdVolume", handle, uintptr(unsafe.Pointer(native)))
	})
}

func (s *Session) DeleteVHDVolume(name string) error {
	return s.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		value := a.text(name)
		if a.err != nil {
			return a.err
		}
		return s.r.sdk.message("WslcDeleteSessionVhdVolume", handle, uintptr(unsafe.Pointer(value)))
	})
}
