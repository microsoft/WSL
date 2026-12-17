// Copyright (C) Microsoft Corporation. All rights reserved.

//go:build windows && (amd64 || arm64)

package wslc

import (
	"context"
	"os"
	"syscall"
	"unsafe"
)

func (s *Session) CreateContainer(settings ContainerSettings) (*Container, error) {
	var container *Container
	err := s.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		native, token, err := a.container(s.r.sdk, settings)
		if err != nil {
			return err
		}
		var result uintptr
		err = s.r.sdk.message("WslcCreateContainer", handle, uintptr(unsafe.Pointer(native)), uintptr(unsafe.Pointer(&result)))
		if err != nil {
			unregisterCallbacks([]uintptr{token})
			return err
		}
		container = &Container{&resource{
			sdk: s.r.sdk, handle: result, release: "WslcReleaseContainer", callbacks: []uintptr{token},
		}}
		return nil
	})
	return container, err
}

func (s *Session) OpenContainer(nameOrID string) (*Container, error) {
	var container *Container
	err := s.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		name := a.text(nameOrID)
		if a.err != nil {
			return a.err
		}
		var result uintptr
		if err := s.r.sdk.message("WslcOpenContainer", handle, uintptr(unsafe.Pointer(name)), uintptr(unsafe.Pointer(&result))); err != nil {
			return err
		}
		container = &Container{&resource{sdk: s.r.sdk, handle: result, release: "WslcReleaseContainer"}}
		return nil
	})
	return container, err
}

// Start requires ContainerStartAttach when using init process callbacks.
// ContainerStartDeferIOCallbacks postpones delivery until ActivateIOCallbacks.
func (c *Container) Start(flags ContainerStartFlags) error {
	return c.r.with(func(handle uintptr) error {
		return c.r.sdk.message("WslcStartContainer", handle, uintptr(flags))
	})
}

func (c *Container) ActivateIOCallbacks() error {
	return c.r.with(func(handle uintptr) error {
		return c.r.sdk.call("WslcActivateContainerIOCallbacks", handle)
	})
}

// SetInitProcessCallbacks replaces callbacks before Start. It must not be
// called on a running container. Empty callbacks disable callback delivery.
func (c *Container) SetInitProcessCallbacks(callbacks ProcessCallbacks) error {
	if c.r == nil {
		return ErrClosed
	}
	c.r.mu.Lock()
	defer c.r.mu.Unlock()
	if c.r.handle == 0 {
		return ErrClosed
	}
	native, token := processCallbacks(&callbacks)
	err := c.r.sdk.call("WslcSetContainerInitProcessIOCallbacks", c.r.handle, uintptr(unsafe.Pointer(&native)), token)
	if err != nil {
		unregisterCallbacks([]uintptr{token})
		return err
	}
	// The native setter has no effect after start, so retain previous roots
	// until Close even if a caller violates the before-Start precondition.
	c.r.callbacks = append(c.r.callbacks, token)
	return nil
}

func (c *Container) ID() (string, error) {
	var buffer [65]byte
	err := c.r.with(func(handle uintptr) error {
		return c.r.sdk.call("WslcGetContainerID", handle, uintptr(unsafe.Pointer(&buffer[0])))
	})
	if err != nil {
		return "", err
	}
	return byteString(&buffer[0]), nil
}

func (c *Container) State() (ContainerState, error) {
	return readValue[ContainerState](c.r, "WslcGetContainerState")
}

// Inspect returns the native inspection JSON, copied into a Go string.
func (c *Container) Inspect() (string, error) {
	var result string
	err := c.r.with(func(handle uintptr) error {
		var data *byte
		err := c.r.sdk.call("WslcInspectContainer", handle, uintptr(unsafe.Pointer(&data)))
		defer c.r.sdk.free(unsafe.Pointer(data))
		if err == nil {
			result = byteString(data)
		}
		return err
	})
	return result, err
}

// InitProcess returns a separately owned process reference; close it even
// when closing the container. Callbacks remain owned by the container.
func (c *Container) InitProcess() (*Process, error) {
	var process *Process
	err := c.r.with(func(handle uintptr) error {
		var result uintptr
		if err := c.r.sdk.call("WslcGetContainerInitProcess", handle, uintptr(unsafe.Pointer(&result))); err != nil {
			return err
		}
		process = &Process{&resource{sdk: c.r.sdk, handle: result, release: "WslcReleaseProcess"}}
		return nil
	})
	return process, err
}

func (c *Container) Stop(signal Signal, timeoutSeconds uint32) error {
	return c.r.with(func(handle uintptr) error {
		return c.r.sdk.message("WslcStopContainer", handle, uintptr(signal), uintptr(timeoutSeconds))
	})
}

func (c *Container) Delete(flags DeleteContainerFlags) error {
	return c.r.with(func(handle uintptr) error {
		return c.r.sdk.message("WslcDeleteContainer", handle, uintptr(flags))
	})
}

func (c *Container) ConnectNetwork(network ContainerNetwork) error {
	return c.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		native := a.network(network)
		if a.err != nil {
			return a.err
		}
		return c.r.sdk.message("WslcConnectContainerNetwork", handle, uintptr(unsafe.Pointer(&native)))
	})
}

func (c *Container) DisconnectNetwork(nameOrID string) error {
	return c.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		name := a.text(nameOrID)
		if a.err != nil {
			return a.err
		}
		return c.r.sdk.message("WslcDisconnectContainerNetwork", handle, uintptr(unsafe.Pointer(name)))
	})
}

// CreateProcess creates and starts a process inside a running container.
func (c *Container) CreateProcess(settings ProcessSettings) (*Process, error) {
	var process *Process
	err := c.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		native, token, err := a.process(c.r.sdk, settings)
		if err != nil {
			return err
		}
		var result uintptr
		err = c.r.sdk.message("WslcCreateContainerProcess", handle, uintptr(unsafe.Pointer(native)), uintptr(unsafe.Pointer(&result)))
		if err != nil {
			unregisterCallbacks([]uintptr{token})
			return err
		}
		process = &Process{&resource{
			sdk: c.r.sdk, handle: result, release: "WslcReleaseProcess", callbacks: []uintptr{token},
		}}
		return nil
	})
	return process, err
}

func (p *Process) PID() (uint32, error) {
	return readValue[uint32](p.r, "WslcGetProcessPid")
}

func (p *Process) State() (ProcessState, error) {
	return readValue[ProcessState](p.r, "WslcGetProcessState")
}

func (p *Process) ExitCode() (int32, error) {
	return readValue[int32](p.r, "WslcGetProcessExitCode")
}

// ExitEvent returns an owned event handle; close it with syscall.CloseHandle.
// Signalling does not imply output callbacks have finished. Use OnExit for that.
func (p *Process) ExitEvent() (syscall.Handle, error) {
	return readValue[syscall.Handle](p.r, "WslcGetProcessExitEvent")
}

func (p *Process) Signal(signal Signal) error {
	return p.r.with(func(handle uintptr) error {
		return p.r.sdk.call("WslcSignalProcess", handle, uintptr(signal))
	})
}

// IOHandle returns an owned pipe as an os.File. The caller must close it.
// It cannot be used with callbacks. Stdin requires ProcessFlagStdin.
func (p *Process) IOHandle(stream ProcessIOHandle) (*os.File, error) {
	var file *os.File
	err := p.r.with(func(handle uintptr) error {
		var result syscall.Handle
		if err := p.r.sdk.call("WslcGetProcessIOHandle", handle, uintptr(stream), uintptr(unsafe.Pointer(&result))); err != nil {
			return err
		}
		file = os.NewFile(uintptr(result), "wslc-process-pipe")
		return nil
	})
	return file, err
}

// Wait waits for process exit, not callback completion. Cancellation does not
// signal or terminate the process. Use ProcessCallbacks.OnExit to await IO drain.
func (p *Process) Wait(ctx context.Context) (int32, error) {
	event, err := p.ExitEvent()
	if err != nil {
		return 0, err
	}
	defer syscall.CloseHandle(event)
	if err := waitEvent(ctx, event); err != nil {
		return 0, err
	}
	return p.ExitCode()
}
