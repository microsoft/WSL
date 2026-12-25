// Copyright (C) Microsoft Corporation. All rights reserved.

//go:build windows && (amd64 || arm64)

package wslc

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"sync"
	"syscall"
	"unsafe"
)

// HRESULT is a native SDK result code and supports errors.Is.
type HRESULT uint32

func (h HRESULT) Error() string { return fmt.Sprintf("HRESULT 0x%08X", uint32(h)) }

const (
	ErrImageNotFound               HRESULT = 0x80040601
	ErrContainerPrefixAmbiguous    HRESULT = 0x80040602
	ErrContainerNotFound           HRESULT = 0x80040603
	ErrVolumeNotFound              HRESULT = 0x80040604
	ErrContainerNotRunning         HRESULT = 0x80040605
	ErrContainerIsRunning          HRESULT = 0x80040606
	ErrSessionReserved             HRESULT = 0x80040607
	ErrInvalidSessionName          HRESULT = 0x80040608
	ErrNetworkNotFound             HRESULT = 0x80040609
	ErrWUSearchFailed              HRESULT = 0x8004060A
	ErrSDKUpdateNeeded             HRESULT = 0x8004060B
	ErrContainerDisabled           HRESULT = 0x8004060C
	ErrRegistryBlockedByPolicy     HRESULT = 0x8004060D
	ErrVolumeNotAvailable          HRESULT = 0x8004060E
	ErrSessionNotFound             HRESULT = 0x8004060F
	ErrVMNotRunning                HRESULT = 0x80040610
	ErrEventsLost                  HRESULT = 0x80040611
	ErrEventStreamFinished         HRESULT = 0x80040612
	ErrContainerDeleted            HRESULT = 0x80040613
	ErrCapabilityAdditionsDisabled HRESULT = 0x80040614
	ErrRuntimeUpdateNeeded         HRESULT = 0x80040615
	ErrNetworkPrefixAmbiguous      HRESULT = 0x80040616
)

var ErrClosed = errors.New("wslc: handle is closed")

// Error preserves the failed operation, HRESULT and native localized message.
type Error struct {
	Operation string
	Code      HRESULT
	Message   string
}

func (e *Error) Error() string {
	if e.Message != "" {
		return fmt.Sprintf("%s: %s: %s", e.Operation, e.Code, e.Message)
	}
	return fmt.Sprintf("%s: %s", e.Operation, e.Code)
}

func (e *Error) Unwrap() error { return e.Code }

var (
	kernel32       = syscall.NewLazyDLL("kernel32.dll")
	loadLibraryExW = kernel32.NewProc("LoadLibraryExW")
	loadedSDKs     = struct {
		sync.Mutex
		byPath map[string]*SDK
	}{byPath: make(map[string]*SDK)}
)

// SDK is a loaded native SDK. SDKs and their COM MTA remain loaded for the
// process lifetime; unloading would invalidate handles and callback trampolines.
// An SDK may be shared across goroutines.
type SDK struct {
	dll            *syscall.DLL
	procs          sync.Map
	coInitialize   *syscall.Proc
	coUninitialize *syscall.Proc
	coTaskMemFree  *syscall.Proc
	mtaCookie      uintptr
	// invoke is used by the package's tests in place of a native DLL.
	invoke        func(string, ...uintptr) error
	releaseMemory func(unsafe.Pointer)
}

func loadLibrary(path string, flags uintptr) (*syscall.DLL, error) {
	p, err := syscall.UTF16PtrFromString(path)
	if err != nil {
		return nil, err
	}
	h, _, lastErr := loadLibraryExW.Call(uintptr(unsafe.Pointer(p)), 0, flags)
	if h == 0 {
		return nil, fmt.Errorf("load %q: %w", path, lastErr)
	}
	return &syscall.DLL{Name: path, Handle: syscall.Handle(h)}, nil
}

// Open loads wslcsdk.dll from an absolute path. An empty path selects
// wslcsdk.dll beside the executable (not the current working directory).
// DLL dependencies are resolved only beside the DLL or in System32.
// Reopening the same path returns the existing SDK.
func Open(path string) (*SDK, error) {
	if path == "" {
		exe, err := os.Executable()
		if err != nil {
			return nil, err
		}
		path = filepath.Join(filepath.Dir(exe), "wslcsdk.dll")
	}
	if !filepath.IsAbs(path) {
		return nil, errors.New("wslc: DLL path must be absolute")
	}
	path = filepath.Clean(path)
	loadedSDKs.Lock()
	defer loadedSDKs.Unlock()
	if sdk := loadedSDKs.byPath[path]; sdk != nil {
		return sdk, nil
	}
	ole, err := loadLibrary("ole32.dll", 0x800 /* LOAD_LIBRARY_SEARCH_SYSTEM32 */)
	if err != nil {
		return nil, err
	}
	keepOle := false
	defer func() {
		if !keepOle {
			_ = ole.Release()
		}
	}()
	sdk := &SDK{}
	for name, out := range map[string]**syscall.Proc{
		"CoInitializeEx": &sdk.coInitialize,
		"CoUninitialize": &sdk.coUninitialize,
		"CoTaskMemFree":  &sdk.coTaskMemFree,
	} {
		*out, err = ole.FindProc(name)
		if err != nil {
			return nil, err
		}
	}
	increment, err := ole.FindProc("CoIncrementMTAUsage")
	if err != nil {
		return nil, err
	}
	// LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32.
	sdk.dll, err = loadLibrary(path, 0x100|0x800)
	if err != nil {
		return nil, err
	}
	hr, _, _ := increment.Call(uintptr(unsafe.Pointer(&sdk.mtaCookie)))
	if int32(hr) < 0 {
		_ = sdk.dll.Release()
		return nil, &Error{Operation: "CoIncrementMTAUsage", Code: HRESULT(hr)}
	}
	keepOle = true
	loadedSDKs.byPath[path] = sdk
	return sdk, nil
}

//go:uintptrescapes
func (s *SDK) call(name string, args ...uintptr) error {
	if s.invoke != nil {
		return s.invoke(name, args...)
	}
	var proc *syscall.Proc
	if cached, ok := s.procs.Load(name); ok {
		proc = cached.(*syscall.Proc)
	} else {
		var err error
		proc, err = s.dll.FindProc(name)
		if err != nil {
			return fmt.Errorf("%s is unavailable in this SDK DLL: %w", name, err)
		}
		s.procs.Store(name, proc)
	}
	// A process-lifetime MTA usage cookie keeps COM proxies alive between calls.
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	hr, _, _ := s.coInitialize.Call(0, 0 /* COINIT_MULTITHREADED */)
	if int32(hr) < 0 {
		return &Error{Operation: "CoInitializeEx", Code: HRESULT(hr)}
	}
	defer s.coUninitialize.Call()
	hr, _, _ = proc.Call(args...)
	if int32(hr) < 0 {
		return &Error{Operation: name, Code: HRESULT(hr)}
	}
	return nil
}

//go:uintptrescapes
func (s *SDK) message(name string, args ...uintptr) error {
	var message *uint16
	err := s.call(name, append(args, uintptr(unsafe.Pointer(&message)))...)
	if message != nil {
		defer s.free(unsafe.Pointer(message))
		var nativeError *Error
		if errors.As(err, &nativeError) {
			nativeError.Message = wideString(message)
		}
	}
	return err
}

func (s *SDK) free(p unsafe.Pointer) {
	if p != nil {
		if s.releaseMemory != nil {
			s.releaseMemory(p)
			return
		}
		s.coTaskMemFree.Call(uintptr(p))
	}
}

func byteString(p *byte) string {
	if p == nil {
		return ""
	}
	n := 0
	for *(*byte)(unsafe.Add(unsafe.Pointer(p), n)) != 0 {
		n++
	}
	return string(unsafe.Slice(p, n))
}

func wideString(p *uint16) string {
	if p == nil {
		return ""
	}
	n := 0
	for *(*uint16)(unsafe.Add(unsafe.Pointer(p), n*2)) != 0 {
		n++
	}
	return syscall.UTF16ToString(unsafe.Slice(p, n))
}

// arena pins all inputs borrowed by opaque SDK settings through the final
// create call. Pinning only the opaque buffer would not pin its referents.
type arena struct {
	pins runtime.Pinner
	err  error
}

func (a *arena) close() { a.pins.Unpin() }

func pinned[T any](a *arena, p *T) *T {
	a.pins.Pin(p)
	return p
}

func pinnedSlice[T any](a *arena, values []T) *T {
	if len(values) == 0 {
		return nil
	}
	return pinned(a, &values[0])
}

func (a *arena) text(value string) *byte {
	p, err := syscall.BytePtrFromString(value)
	if err != nil {
		a.err = fmt.Errorf("wslc: string contains NUL: %w", err)
		return nil
	}
	return pinned(a, p)
}

func (a *arena) wide(value string) *uint16 {
	p, err := syscall.UTF16PtrFromString(value)
	if err != nil {
		a.err = fmt.Errorf("wslc: string contains NUL: %w", err)
		return nil
	}
	return pinned(a, p)
}

func (a *arena) texts(values []string) **byte {
	pointers := make([]*byte, len(values))
	for i, value := range values {
		pointers[i] = a.text(value)
	}
	return pinnedSlice(a, pointers)
}

type nativeVHD struct {
	Name      *byte
	SizeBytes uint64
	Type      VHDType
	Flags     VHDRequirementsFlags
	UID, GID  uint32
}

type nativePortMapping struct {
	WindowsPort, ContainerPort uint16
	Protocol                   PortProtocol
	WindowsAddress             unsafe.Pointer
}

type nativeVolume struct {
	WindowsPath   *uint16
	ContainerPath *byte
	ReadOnly      int32
}

type nativeNamedVolume struct {
	Name, ContainerPath *byte
	ReadOnly            int32
}

type nativeContainerNetwork struct {
	Name       *byte
	Aliases    **byte
	AliasCount uint32
	IPv4, IPv6 unsafe.Pointer
}

type nativeProcessCallbacks struct {
	Stdout, Stderr, Exit uintptr
}

type nativeImageProgress struct {
	ID                       *byte
	Status                   ImageProgressStatus
	CurrentBytes, TotalBytes uint64
}

type nativePullOptions struct {
	URI, Callback, Context, Auth uintptr
}

type nativePushOptions struct {
	Image, Auth, Callback, Context uintptr
}

type nativeImageOptions struct {
	Callback, Context uintptr
}

type nativeTagOptions struct {
	Image, Repo, Tag *byte
}

type nativeImageInfo struct {
	Name            [256]byte
	SHA256          [32]byte
	SizeBytes       int64
	CreatedUnixTime uint64
}

type nativeNetworkSettings struct {
	Name                    *byte
	Flags                   NetworkFlags
	IPv4Prefix, IPv6Prefix  uint8
	_                       [2]byte
	IPv4Subnet, IPv4Gateway [4]byte
	IPv6Subnet, IPv6Gateway [16]byte
}

type nativeNetworkInfo struct {
	ID                      [65]byte
	Name, Driver            [256]byte
	CreatedUnixTime         int64
	Flags                   NetworkFlags
	IPv4Prefix, IPv6Prefix  uint8
	_                       [2]byte
	IPv4Subnet, IPv4Gateway [4]byte
	IPv6Subnet, IPv6Gateway [16]byte
}

type nativeCrashDump struct {
	DumpPath    *uint16
	ProcessName *byte
	PID, Signal uint32
	Timestamp   uint64
}
