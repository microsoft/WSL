// Copyright (C) Microsoft Corporation. All rights reserved.

//go:build windows && (amd64 || arm64)

package wslc

import (
	"context"
	"errors"
	"sync"
	"syscall"
	"time"
	"unsafe"
)

type resource struct {
	mu        sync.RWMutex
	sdk       *SDK
	handle    uintptr
	release   string
	callbacks []uintptr
}

func (r *resource) with(fn func(uintptr) error) error {
	if r == nil {
		return ErrClosed
	}
	r.mu.RLock()
	defer r.mu.RUnlock()
	if r.handle == 0 {
		return ErrClosed
	}
	return fn(r.handle)
}

func (r *resource) close() error {
	if r == nil {
		return nil
	}
	r.mu.Lock()
	defer r.mu.Unlock()
	if r.handle == 0 {
		return nil
	}
	if err := r.sdk.call(r.release, r.handle); err != nil {
		// In particular, native release can reject callback-thread reentrancy.
		// Preserve both ownership and callback roots so the caller can retry.
		return err
	}
	r.handle = 0
	unregisterCallbacks(r.callbacks)
	r.callbacks = nil
	return nil
}

func readValue[T any](r *resource, name string) (T, error) {
	var value T
	err := r.with(func(handle uintptr) error {
		return r.sdk.call(name, handle, uintptr(unsafe.Pointer(&value)))
	})
	return value, err
}

// Session owns a native session reference. Do not copy its contents.
// Closing the session does not explicitly terminate it.
type Session struct{ r *resource }

// Container owns a native container reference. Close does not stop or delete it.
type Container struct{ r *resource }

// Process owns a native process reference. Close does not signal the process.
type Process struct{ r *resource }

// CrashDumpSubscription owns a session crash dump callback registration.
type CrashDumpSubscription struct{ r *resource }

func (s *Session) Close() error               { return s.r.close() }
func (c *Container) Close() error             { return c.r.close() }
func (p *Process) Close() error               { return p.r.close() }
func (s *CrashDumpSubscription) Close() error { return s.r.close() }

func (s *SDK) Version() (Version, error) {
	var version Version
	err := s.call("WslcGetVersion", uintptr(unsafe.Pointer(&version)))
	return version, err
}

func (s *SDK) MissingComponents() (ComponentFlags, error) {
	var components ComponentFlags
	err := s.call("WslcGetMissingComponents", uintptr(unsafe.Pointer(&components)))
	return components, err
}

// Install installs only the requested components. It may require elevation
// and/or a reboot. Progress must return promptly and must not reenter the SDK.
func (s *SDK) Install(components ComponentFlags, options InstallOptions, progress func(InstallProgress)) error {
	var callback, token uintptr
	if progress != nil {
		callback = installCallback
		token = registerCallback(progress)
		defer unregisterCallbacks([]uintptr{token})
	}
	return s.call("WslcInstallWithDependencies", uintptr(components), uintptr(options), callback, token)
}

// CreateSession creates and starts a session, or opens one according to
// settings.CreationFlags. All settings are borrowed only during this call.
func (s *SDK) CreateSession(settings SessionSettings) (*Session, error) {
	var a arena
	defer a.close()
	native := pinned(&a, new([10]uint64))
	p := uintptr(unsafe.Pointer(native))
	if err := a.call(s, "WslcInitSessionSettings", uintptr(unsafe.Pointer(a.wide(settings.Name))), uintptr(unsafe.Pointer(a.wide(settings.StoragePath))), p); err != nil {
		return nil, err
	}
	for _, field := range []struct {
		name  string
		value uint32
	}{
		{"WslcSetSessionSettingsCpuCount", settings.CPUCount},
		{"WslcSetSessionSettingsMemory", settings.MemoryMB},
		{"WslcSetSessionSettingsTimeout", settings.TimeoutMS},
	} {
		if field.value != 0 {
			if err := a.call(s, field.name, p, uintptr(field.value)); err != nil {
				return nil, err
			}
		}
	}
	if settings.FeatureFlags != 0 {
		if err := a.call(s, "WslcSetSessionSettingsFeatureFlags", p, uintptr(settings.FeatureFlags)); err != nil {
			return nil, err
		}
	}
	if settings.VHD != nil {
		if err := a.call(s, "WslcSetSessionSettingsVhd", p, uintptr(unsafe.Pointer(a.vhd(*settings.VHD)))); err != nil {
			return nil, err
		}
	}
	if settings.HostLoopback != "" {
		if err := a.call(s, "WslcSetSessionSettingsHostLoopback", p, uintptr(unsafe.Pointer(a.text(settings.HostLoopback)))); err != nil {
			return nil, err
		}
	}
	var handle uintptr
	var err error
	if settings.CreationFlags == 0 {
		err = s.message("WslcCreateSession", p, uintptr(unsafe.Pointer(&handle)))
	} else {
		err = s.message("WslcCreateSessionWithFlags", p, uintptr(settings.CreationFlags), uintptr(unsafe.Pointer(&handle)))
	}
	if err != nil {
		return nil, err
	}
	return &Session{&resource{sdk: s, handle: handle, release: "WslcReleaseSession"}}, nil
}

func (s *Session) Terminate() error {
	return s.r.with(func(handle uintptr) error {
		return s.r.sdk.call("WslcTerminateSession", handle)
	})
}

// TerminationEvent returns an owned Windows event handle. The caller must
// close it with syscall.CloseHandle. Closing the session does not close it.
func (s *Session) TerminationEvent() (syscall.Handle, error) {
	return readValue[syscall.Handle](s.r, "WslcGetSessionTerminationEvent")
}

func (s *Session) TerminationReason() (SessionTerminationReason, error) {
	return readValue[SessionTerminationReason](s.r, "WslcGetSessionTerminationReason")
}

// Wait waits for termination or context cancellation; it does not terminate
// the session when the context is cancelled.
func (s *Session) Wait(ctx context.Context) (SessionTerminationReason, error) {
	event, err := s.TerminationEvent()
	if err != nil {
		return SessionTerminationUnknown, err
	}
	defer syscall.CloseHandle(event)
	if err := waitEvent(ctx, event); err != nil {
		return SessionTerminationUnknown, err
	}
	return s.TerminationReason()
}

// SubscribeCrashDumps registers a synchronous callback. The subscription must
// be closed before its session. The callback must not reenter the SDK.
func (s *Session) SubscribeCrashDumps(callback func(CrashDumpInfo)) (*CrashDumpSubscription, error) {
	if callback == nil {
		return nil, errors.New("wslc: crash dump callback must not be nil")
	}
	var subscription *CrashDumpSubscription
	err := s.r.with(func(handle uintptr) error {
		token := registerCallback(callback)
		var native uintptr
		err := s.r.sdk.message("WslcRegisterSessionCrashDumpCallback", handle, crashCallback, token, uintptr(unsafe.Pointer(&native)))
		if err != nil {
			unregisterCallbacks([]uintptr{token})
			return err
		}
		subscription = &CrashDumpSubscription{&resource{
			sdk: s.r.sdk, handle: native, release: "WslcReleaseCrashDumpSubscription", callbacks: []uintptr{token},
		}}
		return nil
	})
	return subscription, err
}

func waitEvent(ctx context.Context, event syscall.Handle) error {
	for {
		if err := ctx.Err(); err != nil {
			return err
		}
		timeout := uint32(100)
		if deadline, ok := ctx.Deadline(); ok {
			remaining := time.Until(deadline)
			if remaining <= 0 {
				return context.DeadlineExceeded
			}
			if remaining < 100*time.Millisecond {
				timeout = uint32((remaining + time.Millisecond - 1) / time.Millisecond)
			}
		}
		state, err := syscall.WaitForSingleObject(event, timeout)
		if err != nil {
			return err
		}
		switch state {
		case syscall.WAIT_OBJECT_0:
			return nil
		case syscall.WAIT_TIMEOUT:
		default:
			return errors.New("wslc: unexpected event wait result")
		}
	}
}
