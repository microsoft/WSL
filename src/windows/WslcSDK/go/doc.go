// Copyright (C) Microsoft Corporation. All rights reserved.

//go:build windows && (amd64 || arm64)

// Package wslc projects the native WSL Containers C SDK into Go.
//
// Open loads an application-distributed wslcsdk.dll. Sessions, containers,
// processes and crash dump subscriptions must be explicitly closed. Close
// releases a client handle; it does not delete containers or terminate sessions.
//
// Native calls initialize COM on the calling OS thread. The SDK keeps the COM
// multithreaded apartment alive for the process lifetime, so handles are usable
// across goroutines. Do not invoke the package from an STA-initialized thread.
//
// Callbacks execute synchronously on native threads. They must return promptly
// and must not call SDK methods, including Close. Send work to another goroutine
// without waiting for it instead. Callback output is copied into Go-owned memory.
//
// The package supports Windows amd64 and arm64 without cgo.
package wslc
