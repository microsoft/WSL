// Copyright (C) Microsoft Corporation. All rights reserved.

//go:build windows && (amd64 || arm64)

package main

import (
	"bytes"
	"context"
	"errors"
	"flag"
	"fmt"
	"os"
	"os/signal"
	"path/filepath"
	"sync"
	"time"

	wslc "github.com/microsoft/WSL/src/windows/WslcSDK/go"
)

func main() {
	dll := flag.String("dll", "", "absolute SDK DLL path (default: beside the executable)")
	storage := flag.String("storage", "", "absolute path to a dedicated session storage directory")
	flag.Parse()
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt)
	defer stop()
	ctx, cancel := context.WithTimeout(ctx, 5*time.Minute)
	defer cancel()
	if err := run(ctx, *dll, *storage); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}

func run(ctx context.Context, dll, storage string) (err error) {
	if !filepath.IsAbs(storage) {
		return errors.New("-storage must be an absolute path to a dedicated directory")
	}
	sdk, err := wslc.Open(dll)
	if err != nil {
		return err
	}
	missing, err := sdk.MissingComponents()
	if err != nil {
		return err
	}
	if missing != wslc.ComponentNone {
		return fmt.Errorf("missing WSL components (flags %#x); install or update WSL before running this example", missing)
	}
	if err := os.MkdirAll(storage, 0700); err != nil {
		return err
	}
	session, err := sdk.CreateSession(wslc.SessionSettings{
		Name: fmt.Sprintf("go-wslc-hello-%d", os.Getpid()), StoragePath: storage, CPUCount: 2, MemoryMB: 1024,
	})
	if err != nil {
		return err
	}
	defer func() { err = errors.Join(err, session.Close()) }()
	defer func() { err = errors.Join(err, session.Terminate()) }()
	err = session.PullImage(wslc.PullImageOptions{
		URI:      "docker.io/library/alpine:latest",
		Progress: func(wslc.ImageProgress) error { return ctx.Err() },
	})
	if err != nil {
		return err
	}
	var mu sync.Mutex
	var stdout, stderr bytes.Buffer
	exited := make(chan int32, 1)
	container, err := session.CreateContainer(wslc.ContainerSettings{
		ImageName: "alpine:latest",
		InitProcess: &wslc.ProcessSettings{
			CommandLine: []string{"/bin/echo", "Hello from Go and WSL Containers!"},
			Callbacks: &wslc.ProcessCallbacks{
				OnStdout: func(data []byte) { mu.Lock(); stdout.Write(data); mu.Unlock() },
				OnStderr: func(data []byte) { mu.Lock(); stderr.Write(data); mu.Unlock() },
				OnExit:   func(code int32) { exited <- code },
			},
		},
	})
	if err != nil {
		return err
	}
	defer func() { err = errors.Join(err, container.Close()) }()
	defer func() { err = errors.Join(err, container.Delete(wslc.DeleteContainerForce)) }()
	if err := container.Start(wslc.ContainerStartAttach); err != nil {
		return err
	}
	select {
	case code := <-exited:
		mu.Lock()
		defer mu.Unlock()
		if _, err := stdout.WriteTo(os.Stdout); err != nil {
			return err
		}
		if _, err := stderr.WriteTo(os.Stderr); err != nil {
			return err
		}
		if code != 0 {
			return fmt.Errorf("container exited with code %d", code)
		}
		return nil
	case <-ctx.Done():
		return ctx.Err()
	}
}
