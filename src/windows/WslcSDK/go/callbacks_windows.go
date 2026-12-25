// Copyright (C) Microsoft Corporation. All rights reserved.

//go:build windows && (amd64 || arm64)

package wslc

import (
	"sync"
	"sync/atomic"
	"syscall"
	"unsafe"
)

var callbackRegistry = struct {
	next atomic.Uint64
	all  sync.Map
}{}

func registerCallback(value any) uintptr {
	token := uintptr(callbackRegistry.next.Add(1))
	callbackRegistry.all.Store(token, value)
	return token
}

func unregisterCallbacks(tokens []uintptr) {
	for _, token := range tokens {
		callbackRegistry.all.Delete(token)
	}
}

// One trampoline per signature avoids exhausting Go's process-wide callback
// trampoline table when many short-lived resources are created.
var (
	outputCallback   = syscall.NewCallback(dispatchOutput)
	exitCallback     = syscall.NewCallback(dispatchExit)
	progressCallback = syscall.NewCallback(dispatchProgress)
	crashCallback    = syscall.NewCallback(dispatchCrash)
	installCallback  = syscall.NewCallback(dispatchInstall)
)

func dispatchOutput(stream uintptr, data *byte, size, token uintptr) uintptr {
	if value, ok := callbackRegistry.all.Load(token); ok {
		callbacks := value.(*ProcessCallbacks)
		callback := callbacks.OnStdout
		if ProcessIOHandle(stream) == Stderr {
			callback = callbacks.OnStderr
		}
		if callback != nil {
			callback(append([]byte(nil), unsafe.Slice(data, uint32(size))...))
		}
	}
	return 0
}

func dispatchExit(code, token uintptr) uintptr {
	if value, ok := callbackRegistry.all.Load(token); ok {
		if callback := value.(*ProcessCallbacks).OnExit; callback != nil {
			callback(int32(code))
		}
	}
	return 0
}

type progressState struct {
	mu       sync.Mutex
	callback ImageProgressCallback
	err      error
}

func (s *progressState) result() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.err
}

func dispatchProgress(message *nativeImageProgress, token uintptr) uintptr {
	value, ok := callbackRegistry.all.Load(token)
	if !ok {
		return uintptr(0x80004004) // E_ABORT
	}
	state := value.(*progressState)
	state.mu.Lock()
	defer state.mu.Unlock()
	if state.err == nil {
		native := message
		state.err = state.callback(ImageProgress{
			ID: byteString(native.ID), Status: native.Status,
			CurrentBytes: native.CurrentBytes, TotalBytes: native.TotalBytes,
		})
	}
	if state.err != nil {
		return uintptr(0x80004004)
	}
	return 0
}

func dispatchCrash(info *nativeCrashDump, token uintptr) uintptr {
	if value, ok := callbackRegistry.all.Load(token); ok {
		native := info
		value.(func(CrashDumpInfo))(CrashDumpInfo{
			DumpPath: wideString(native.DumpPath), ProcessName: byteString(native.ProcessName),
			PID: native.PID, Signal: native.Signal, Timestamp: native.Timestamp,
		})
	}
	return 0
}

func dispatchInstall(component, progress, total, token uintptr) uintptr {
	if value, ok := callbackRegistry.all.Load(token); ok {
		value.(func(InstallProgress))(InstallProgress{
			Component: ComponentFlags(component), ProgressSteps: uint32(progress), TotalSteps: uint32(total),
		})
	}
	return 0
}

func processCallbacks(callbacks *ProcessCallbacks) (nativeProcessCallbacks, uintptr) {
	var native nativeProcessCallbacks
	if callbacks == nil {
		return native, 0
	}
	// Copy the function values so callers cannot race by modifying their options.
	copy := *callbacks
	if copy.OnStdout == nil && copy.OnStderr == nil && copy.OnExit == nil {
		return native, 0
	}
	token := registerCallback(&copy)
	if copy.OnStdout != nil {
		native.Stdout = outputCallback
	}
	if copy.OnStderr != nil {
		native.Stderr = outputCallback
	}
	if copy.OnExit != nil {
		native.Exit = exitCallback
	}
	return native, token
}

func imageCallback(callback ImageProgressCallback) (nativeImageOptions, *progressState, func()) {
	state := &progressState{callback: callback}
	if callback == nil {
		return nativeImageOptions{}, state, func() {}
	}
	token := registerCallback(state)
	return nativeImageOptions{Callback: progressCallback, Context: token}, state, func() {
		callbackRegistry.all.Delete(token)
	}
}
