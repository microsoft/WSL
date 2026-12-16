// Copyright (C) Microsoft Corporation. All rights reserved.

//go:build windows && (amd64 || arm64)

package wslc

import (
	"context"
	"errors"
	"net/netip"
	"os"
	"path/filepath"
	"reflect"
	"regexp"
	"runtime"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"testing"
	"time"
	"unsafe"
)

func testSDK(t *testing.T, functions map[string]any) *SDK {
	t.Helper()
	addresses := make(map[string]uintptr)
	for name, fn := range functions {
		addresses[name] = syscall.NewCallback(fn)
	}
	return &SDK{
		invoke: func(name string, args ...uintptr) error {
			t.Helper()
			address, ok := addresses[name]
			if !ok {
				t.Errorf("unexpected native call %s", name)
				return errors.New("unexpected native call")
			}
			hr, _, _ := syscall.SyscallN(address, args...)
			if int32(hr) < 0 {
				return &Error{Operation: name, Code: HRESULT(hr)}
			}
			return nil
		},
		releaseMemory: func(unsafe.Pointer) { t.Error("unexpected native allocation") },
	}
}

func registrySize() int {
	n := 0
	callbackRegistry.all.Range(func(_, _ any) bool { n++; return true })
	return n
}

func TestNativeABI(t *testing.T) {
	// Windows SDK C layouts on both x64 and ARM64, including IN_ADDR's
	// four-byte alignment and the public header's eight-byte opaque buffers.
	for _, test := range []struct {
		name      string
		got, want uintptr
	}{
		{"session settings", unsafe.Sizeof([10]uint64{}), 80},
		{"container settings", unsafe.Sizeof([19]uint64{}), 152},
		{"process settings", unsafe.Sizeof([9]uint64{}), 72},
		{"VHD", unsafe.Sizeof(nativeVHD{}), 32},
		{"port mapping", unsafe.Sizeof(nativePortMapping{}), 16},
		{"volume", unsafe.Sizeof(nativeVolume{}), 24},
		{"named volume", unsafe.Sizeof(nativeNamedVolume{}), 24},
		{"container network", unsafe.Sizeof(nativeContainerNetwork{}), 40},
		{"process callbacks", unsafe.Sizeof(nativeProcessCallbacks{}), 24},
		{"image progress", unsafe.Sizeof(nativeImageProgress{}), 32},
		{"pull options", unsafe.Sizeof(nativePullOptions{}), 32},
		{"push options", unsafe.Sizeof(nativePushOptions{}), 32},
		{"image options", unsafe.Sizeof(nativeImageOptions{}), 16},
		{"tag options", unsafe.Sizeof(nativeTagOptions{}), 24},
		{"image info", unsafe.Sizeof(nativeImageInfo{}), 304},
		{"network settings", unsafe.Sizeof(nativeNetworkSettings{}), 56},
		{"network info", unsafe.Sizeof(nativeNetworkInfo{}), 640},
		{"crash dump", unsafe.Sizeof(nativeCrashDump{}), 32},
		{"network settings IPv4", unsafe.Offsetof(nativeNetworkSettings{}.IPv4Subnet), 16},
		{"network info timestamp", unsafe.Offsetof(nativeNetworkInfo{}.CreatedUnixTime), 584},
		{"network info IPv4", unsafe.Offsetof(nativeNetworkInfo{}.IPv4Subnet), 600},
		{"progress bytes", unsafe.Offsetof(nativeImageProgress{}.CurrentBytes), 16},
	} {
		t.Run(test.name, func(t *testing.T) {
			if test.got != test.want {
				t.Fatalf("ABI layout: got %d, want %d", test.got, test.want)
			}
		})
	}
}

func TestPublicHeaderCoverage(t *testing.T) {
	header, err := os.ReadFile(filepath.Join("..", "wslcsdk.h"))
	if errors.Is(err, os.ErrNotExist) {
		t.Skip("public C header is only present in the WSL source checkout")
	}
	if err != nil {
		t.Fatal(err)
	}
	files, err := filepath.Glob("*_windows.go")
	if err != nil {
		t.Fatal(err)
	}
	var source strings.Builder
	for _, file := range files {
		bytes, err := os.ReadFile(file)
		if err != nil {
			t.Fatal(err)
		}
		source.Write(bytes)
	}
	for _, declaration := range regexp.MustCompile(`STDAPI\s+(Wslc\w+)\s*\(`).FindAllSubmatch(header, -1) {
		name := string(declaration[1])
		if !strings.Contains(source.String(), `"`+name+`"`) {
			t.Errorf("public C API %s is not projected", name)
		}
	}
}

func TestLoadPath(t *testing.T) {
	for _, path := range []string{"wslcsdk.dll", `.\wslcsdk.dll`, `C:wslcsdk.dll`} {
		if _, err := Open(path); err == nil {
			t.Errorf("accepted relative path %q", path)
		}
	}
	if _, err := Open(filepath.Join(t.TempDir(), "missing.dll")); err == nil {
		t.Fatal("loading a missing DLL succeeded")
	}
}

func TestNativeMessageOwnership(t *testing.T) {
	var a arena
	defer a.close()
	message := a.wide("native localized error")
	sdk := testSDK(t, map[string]any{
		"WslcStopContainer": func(_ uintptr, _ uintptr, _ uintptr, out **uint16) uintptr {
			*out = message
			return uintptr(ErrContainerNotRunning)
		},
	})
	freed := false
	sdk.releaseMemory = func(p unsafe.Pointer) {
		if p != unsafe.Pointer(message) {
			t.Error("freed the wrong pointer")
		}
		freed = true
	}
	container := &Container{&resource{sdk: sdk, handle: 1}}
	err := container.Stop(SIGTERM, 5)
	var native *Error
	if !errors.Is(err, ErrContainerNotRunning) || !errors.As(err, &native) || native.Message != "native localized error" || !freed {
		t.Fatalf("lost native error or allocation: %v, freed=%v", err, freed)
	}
}

func TestSessionSettingsAndFlags(t *testing.T) {
	var a arena
	defer a.close()
	settings := SessionSettings{
		Name: "test-session", StoragePath: `C:\test-data`, CPUCount: 3, MemoryMB: 2048, TimeoutMS: 123,
		FeatureFlags: SessionFeatureGPU, HostLoopback: "host.test",
		VHD: &VHDRequirements{SizeBytes: 1 << 35}, CreationFlags: SessionCreationPersistent,
	}
	setValues := make(map[string]uint32)
	functions := map[string]any{
		"WslcInitSessionSettings": func(name, path *uint16, _ *[10]uint64) uintptr {
			if wideString(name) != settings.Name || wideString(path) != settings.StoragePath {
				t.Error("incorrect UTF-16 session settings")
			}
			return 0
		},
		"WslcSetSessionSettingsVhd": func(_ *[10]uint64, vhd *nativeVHD) uintptr {
			if vhd.SizeBytes != 1<<35 {
				t.Error("truncated VHD size")
			}
			return 0
		},
		"WslcSetSessionSettingsHostLoopback": func(_ *[10]uint64, host *byte) uintptr {
			if byteString(host) != "host.test" {
				t.Error("incorrect host loopback")
			}
			return 0
		},
		"WslcCreateSessionWithFlags": func(_ *[10]uint64, flags uintptr, out *uintptr, _ **uint16) uintptr {
			runtime.GC()
			if SessionCreationFlags(flags) != SessionCreationPersistent {
				t.Error("incorrect session flags")
			}
			*out = 42
			return 0
		},
		"WslcReleaseSession": func(handle uintptr) uintptr {
			if handle != 42 {
				t.Error("incorrect session handle")
			}
			return 0
		},
	}
	for _, name := range []string{"WslcSetSessionSettingsCpuCount", "WslcSetSessionSettingsMemory", "WslcSetSessionSettingsTimeout", "WslcSetSessionSettingsFeatureFlags"} {
		functions[name] = func(_ *[10]uint64, value uint32) uintptr {
			setValues[name] = value
			return 0
		}
	}
	sdk := testSDK(t, functions)
	session, err := sdk.CreateSession(settings)
	if err != nil {
		t.Fatal(err)
	}
	if err := session.Close(); err != nil {
		t.Fatal(err)
	}
	for name, want := range map[string]uint32{
		"WslcSetSessionSettingsCpuCount": 3, "WslcSetSessionSettingsMemory": 2048,
		"WslcSetSessionSettingsTimeout": 123, "WslcSetSessionSettingsFeatureFlags": 4,
	} {
		if setValues[name] != want {
			t.Errorf("%s = %d, want %d", name, setValues[name], want)
		}
	}
}

func TestResourceClosePreservesFailedRelease(t *testing.T) {
	before := registrySize()
	token := registerCallback(&ProcessCallbacks{OnExit: func(int32) {}})
	var calls int
	r := &resource{handle: 12, release: "WslcReleaseProcess", callbacks: []uintptr{token}}
	r.sdk = testSDK(t, map[string]any{
		"WslcReleaseProcess": func(uintptr) uintptr {
			calls++
			if calls == 1 {
				return uintptr(0x80070219) // ERROR_INVALID_HANDLE_STATE
			}
			if _, ok := callbackRegistry.all.Load(token); !ok {
				t.Error("callback removed before native release completed")
			}
			return 0
		},
	})
	if err := r.close(); err == nil || r.handle != 12 || registrySize() != before+1 {
		t.Fatal("failed release discarded ownership")
	}
	if err := r.close(); err != nil || r.handle != 0 || registrySize() != before {
		t.Fatalf("retry failed: %v", err)
	}
	if err := r.close(); err != nil || calls != 2 {
		t.Fatalf("close is not idempotent: %v, calls=%d", err, calls)
	}
	if err := r.with(func(uintptr) error { t.Error("used closed handle"); return nil }); !errors.Is(err, ErrClosed) {
		t.Fatalf("closed handle returned %v", err)
	}
}

func TestCloseSerializesWithNativeCall(t *testing.T) {
	entered, finish := make(chan struct{}), make(chan struct{})
	var released atomic.Bool
	r := &resource{handle: 1, release: "WslcReleaseSession"}
	r.sdk = testSDK(t, map[string]any{
		"WslcReleaseSession": func(uintptr) uintptr { released.Store(true); return 0 },
	})
	done := make(chan error, 1)
	go func() {
		done <- r.with(func(uintptr) error { close(entered); <-finish; return nil })
	}()
	<-entered
	closed := make(chan error, 1)
	go func() { closed <- r.close() }()
	if released.Load() {
		t.Fatal("released during an active operation")
	}
	close(finish)
	if err := <-done; err != nil {
		t.Fatal(err)
	}
	if err := <-closed; err != nil || !released.Load() {
		t.Fatalf("release after operation: %v", err)
	}
}

func TestProcessCallbackTrampolines(t *testing.T) {
	before := registrySize()
	var got []byte
	var exit int32
	native, token := processCallbacks(&ProcessCallbacks{
		OnStderr: func(bytes []byte) { got = bytes },
		OnExit:   func(code int32) { exit = code },
	})
	defer unregisterCallbacks([]uintptr{token})
	data := []byte{0, 'a', 0xff}
	syscall.SyscallN(native.Stderr, uintptr(Stderr), uintptr(unsafe.Pointer(&data[0])), uintptr(len(data)), token)
	syscall.SyscallN(native.Exit, uintptr(uint32(0xfffffffe)), token)
	data[1] = 'b'
	if !reflect.DeepEqual(got, []byte{0, 'a', 0xff}) || exit != -2 {
		t.Fatalf("callback copy or signed exit broken: %v, %d", got, exit)
	}
	unregisterCallbacks([]uintptr{token})
	if registrySize() != before {
		t.Fatal("callback registry leaked")
	}
}

func TestProgressCancellationAndCleanup(t *testing.T) {
	before := registrySize()
	cancelled := errors.New("cancel image")
	sdk := testSDK(t, map[string]any{
		"WslcPullSessionImage": func(_ uintptr, options *nativePullOptions, _ **uint16) uintptr {
			var a arena
			defer a.close()
			message := nativeImageProgress{ID: a.text("layer"), Status: ImageProgressDownloading, CurrentBytes: 7, TotalBytes: 9}
			result, _, _ := syscall.SyscallN(options.Callback, uintptr(unsafe.Pointer(&message)), options.Context)
			return result
		},
	})
	session := &Session{&resource{sdk: sdk, handle: 1}}
	calls := 0
	err := session.PullImage(PullImageOptions{URI: "alpine", Progress: func(p ImageProgress) error {
		calls++
		if p.ID != "layer" || p.CurrentBytes != 7 || p.TotalBytes != 9 || p.Status != ImageProgressDownloading {
			t.Errorf("incorrect progress: %+v", p)
		}
		return cancelled
	}})
	if !errors.Is(err, cancelled) || !errors.Is(err, HRESULT(0x80004004)) || calls != 1 || registrySize() != before {
		t.Fatalf("lost cancellation or leaked callback: %v, calls=%d", err, calls)
	}
}

func TestCrashAndInstallTrampolines(t *testing.T) {
	var a arena
	defer a.close()
	var got CrashDumpInfo
	token := registerCallback(func(info CrashDumpInfo) { got = info })
	defer unregisterCallbacks([]uintptr{token})
	native := nativeCrashDump{
		DumpPath: a.wide(`C:\dumps\core`), ProcessName: a.text("worker"), PID: 10, Signal: 11, Timestamp: 1 << 40,
	}
	syscall.SyscallN(crashCallback, uintptr(unsafe.Pointer(&native)), token)
	if got.DumpPath != `C:\dumps\core` || got.ProcessName != "worker" || got.PID != 10 || got.Timestamp != 1<<40 {
		t.Fatalf("incorrect crash dump projection: %+v", got)
	}
	var progress InstallProgress
	token2 := registerCallback(func(info InstallProgress) { progress = info })
	defer unregisterCallbacks([]uintptr{token2})
	syscall.SyscallN(installCallback, uintptr(ComponentWSLPackage), 3, 5, token2)
	if progress.Component != ComponentWSLPackage || progress.ProgressSteps != 3 || progress.TotalSteps != 5 {
		t.Fatalf("incorrect install progress: %+v", progress)
	}
}

func TestNetworkMarshalling(t *testing.T) {
	var a arena
	defer a.close()
	settings := NetworkSettings{
		Name: "test", Flags: NetworkFlagEnableIPv4,
		IPv4Subnet: netip.MustParsePrefix("10.2.0.0/16"), IPv4Gateway: netip.MustParseAddr("10.2.0.1"),
	}
	native, err := marshalNetwork(&a, settings)
	if err != nil {
		t.Fatal(err)
	}
	if native.IPv4Subnet != [4]byte{10, 2, 0, 0} || native.IPv4Gateway != [4]byte{10, 2, 0, 1} || native.IPv4Prefix != 16 {
		t.Fatalf("wrong network byte order: %+v", native)
	}
	for _, test := range []NetworkSettings{
		{IPv4Subnet: netip.MustParsePrefix("::/64")},
		{IPv6Gateway: netip.MustParseAddr("127.0.0.1")},
		{IPv4Subnet: netip.MustParsePrefix("0.0.0.0/0")},
		{IPv6Gateway: netip.MustParseAddr("fe80::1%12")},
		{Name: "bad\x00name"},
	} {
		var arena arena
		_, err := marshalNetwork(&arena, test)
		arena.close()
		if err == nil {
			t.Errorf("accepted invalid network %+v", test)
		}
	}
	socket := a.socketAddress(netip.MustParseAddr("fe80::2%7"))
	raw := unsafe.Slice((*byte)(socket), 128)
	if raw[0] != 23 || raw[24] != 7 || raw[8] != 0xfe || raw[9] != 0x80 || raw[23] != 2 {
		t.Fatalf("incorrect sockaddr_in6: %v", raw[:28])
	}
}

func TestNULRejectedBeforeNativeUse(t *testing.T) {
	sdk := testSDK(t, map[string]any{})
	if _, err := sdk.CreateSession(SessionSettings{Name: "bad\x00name"}); err == nil {
		t.Fatal("embedded NUL accepted")
	}
	session := &Session{&resource{sdk: sdk, handle: 1}}
	if err := session.PullImage(PullImageOptions{URI: "bad\x00image", Progress: func(ImageProgress) error { return nil }}); err == nil {
		t.Fatal("embedded NUL accepted")
	}
}

func TestWaitEvent(t *testing.T) {
	createEvent := kernel32.NewProc("CreateEventW")
	setEvent := kernel32.NewProc("SetEvent")
	handle, _, err := createEvent.Call(0, 1, 0, 0)
	if handle == 0 {
		t.Fatal(err)
	}
	defer syscall.CloseHandle(syscall.Handle(handle))
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	if err := waitEvent(ctx, syscall.Handle(handle)); !errors.Is(err, context.Canceled) {
		t.Fatalf("cancelled wait: %v", err)
	}
	ctx, cancel = context.WithTimeout(context.Background(), time.Millisecond)
	defer cancel()
	if err := waitEvent(ctx, syscall.Handle(handle)); !errors.Is(err, context.DeadlineExceeded) {
		t.Fatalf("expired wait: %v", err)
	}
	if result, _, err := setEvent.Call(handle); result == 0 {
		t.Fatal(err)
	}
	if err := waitEvent(context.Background(), syscall.Handle(handle)); err != nil {
		t.Fatal(err)
	}
}

func TestNativeSDKSettings(t *testing.T) {
	path := os.Getenv("WSLC_SDK_DLL")
	if path == "" {
		t.Skip("set WSLC_SDK_DLL to run read-only native DLL/settings checks")
	}
	sdk, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	again, err := Open(path)
	if err != nil || sdk != again {
		t.Fatal("Open did not reuse the loaded SDK")
	}
	version, err := sdk.Version()
	if err != nil {
		t.Fatal(err)
	}
	t.Logf("runtime version: %+v", version)
	if err := sdk.call("WslcGoProjectionMissingExport"); !errors.Is(err, syscall.Errno(127)) {
		t.Fatalf("missing export did not return a procedure-not-found error: %v", err)
	}
	var a arena
	defer a.close()
	mode := NetworkingBridged
	process := ProcessSettings{
		CommandLine: []string{"/bin/echo", "hello"}, Environment: []string{"KEY=value"}, WorkingDirectory: "/",
		Flags: ProcessFlagStdin, Callbacks: &ProcessCallbacks{OnExit: func(int32) {}},
	}
	_, token, err := a.container(sdk, ContainerSettings{
		ImageName: "alpine", Name: "go-projection-check", HostName: "go-test", DomainName: "test",
		NetworkingMode: &mode, Flags: ContainerFlagAutoRemove, InitProcess: &process,
		PortMappings: []ContainerPortMapping{{WindowsPort: 80, ContainerPort: 8080, WindowsAddress: netip.MustParseAddr("127.0.0.1")}},
		Volumes:      []ContainerVolume{{WindowsPath: os.TempDir(), ContainerPath: "/host", ReadOnly: true}},
		NamedVolumes: []ContainerNamedVolume{{Name: "data", ContainerPath: "/data"}},
	})
	defer unregisterCallbacks([]uintptr{token})
	if err != nil {
		t.Fatal(err)
	}
	// No session/container is created: these operations only marshal settings.
}

func TestConcurrentCallbackRegistrations(t *testing.T) {
	before := registrySize()
	var workers sync.WaitGroup
	for range 20 {
		workers.Add(1)
		go func() {
			defer workers.Done()
			for range 100 {
				_, token := processCallbacks(&ProcessCallbacks{OnExit: func(int32) {}})
				unregisterCallbacks([]uintptr{token})
			}
		}()
	}
	workers.Wait()
	if registrySize() != before {
		t.Fatal("concurrent registrations leaked")
	}
}
