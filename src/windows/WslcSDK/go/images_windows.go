// Copyright (C) Microsoft Corporation. All rights reserved.

//go:build windows && (amd64 || arm64)

package wslc

import (
	"errors"
	"syscall"
	"unsafe"
)

func (s *Session) PullImage(options PullImageOptions) error {
	return s.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		progress, state, cleanup := imageCallback(options.Progress)
		defer cleanup()
		native := nativePullOptions{
			URI:      uintptr(unsafe.Pointer(a.text(options.URI))),
			Callback: progress.Callback, Context: progress.Context,
		}
		if options.RegistryAuth != "" {
			native.Auth = uintptr(unsafe.Pointer(a.text(options.RegistryAuth)))
		}
		if a.err != nil {
			return a.err
		}
		err := s.r.sdk.message("WslcPullSessionImage", handle, uintptr(unsafe.Pointer(&native)))
		return errors.Join(err, state.result())
	})
}

func (s *Session) PushImage(options PushImageOptions) error {
	return s.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		progress, state, cleanup := imageCallback(options.Progress)
		defer cleanup()
		native := nativePushOptions{
			Image:    uintptr(unsafe.Pointer(a.text(options.Image))),
			Auth:     uintptr(unsafe.Pointer(a.text(options.RegistryAuth))),
			Callback: progress.Callback, Context: progress.Context,
		}
		if a.err != nil {
			return a.err
		}
		err := s.r.sdk.message("WslcPushSessionImage", handle, uintptr(unsafe.Pointer(&native)))
		return errors.Join(err, state.result())
	})
}

func (s *Session) TagImage(options TagImageOptions) error {
	return s.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		native := nativeTagOptions{a.text(options.Image), a.text(options.Repo), a.text(options.Tag)}
		if a.err != nil {
			return a.err
		}
		return s.r.sdk.message("WslcTagSessionImage", handle, uintptr(unsafe.Pointer(&native)))
	})
}

func (s *Session) DeleteImage(nameOrID string) error {
	return s.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		name := a.text(nameOrID)
		if a.err != nil {
			return a.err
		}
		return s.r.sdk.message("WslcDeleteSessionImage", handle, uintptr(unsafe.Pointer(name)))
	})
}

func (s *Session) ListImages() ([]ImageInfo, error) {
	var images []ImageInfo
	err := s.r.with(func(handle uintptr) error {
		var data *nativeImageInfo
		var count uint32
		err := s.r.sdk.call("WslcListSessionImages", handle, uintptr(unsafe.Pointer(&data)), uintptr(unsafe.Pointer(&count)))
		defer s.r.sdk.free(unsafe.Pointer(data))
		if err != nil {
			return err
		}
		images = make([]ImageInfo, count)
		for i, value := range unsafe.Slice(data, count) {
			images[i] = ImageInfo{
				Name: byteString(&value.Name[0]), SHA256: value.SHA256,
				SizeBytes: value.SizeBytes, CreatedUnixTime: value.CreatedUnixTime,
			}
		}
		return nil
	})
	return images, err
}

// Authenticate returns the base64-encoded credential suitable for RegistryAuth,
// along with whether it contains a server token or the supplied credentials.
// The returned string is sensitive; callers must not log it.
func (s *Session) Authenticate(server, username, password string) (string, IdentityTokenType, error) {
	var result string
	var tokenType IdentityTokenType
	err := s.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		serverPtr, usernamePtr, passwordPtr := a.text(server), a.text(username), a.text(password)
		if a.err != nil {
			return a.err
		}
		var token *byte
		err := s.r.sdk.message("WslcSessionAuthenticate", handle,
			uintptr(unsafe.Pointer(serverPtr)), uintptr(unsafe.Pointer(usernamePtr)), uintptr(unsafe.Pointer(passwordPtr)),
			uintptr(unsafe.Pointer(&token)), uintptr(unsafe.Pointer(&tokenType)))
		defer s.r.sdk.free(unsafe.Pointer(token))
		if err == nil {
			result = byteString(token)
		}
		return err
	})
	return result, tokenType, err
}

// ImportImage imports a root filesystem tar from a borrowed Windows handle.
// The handle must remain open until this method returns.
func (s *Session) ImportImage(imageName string, content syscall.Handle, bytes uint64, progress ImageProgressCallback) error {
	return s.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		name := a.text(imageName)
		if a.err != nil {
			return a.err
		}
		options, state, cleanup := imageCallback(progress)
		defer cleanup()
		err := s.r.sdk.message("WslcImportSessionImage", handle, uintptr(unsafe.Pointer(name)),
			uintptr(content), uintptr(bytes), uintptr(unsafe.Pointer(&options)))
		return errors.Join(err, state.result())
	})
}

func (s *Session) ImportImageFromFile(imageName, path string, progress ImageProgressCallback) error {
	return s.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		name, file := a.text(imageName), a.wide(path)
		if a.err != nil {
			return a.err
		}
		options, state, cleanup := imageCallback(progress)
		defer cleanup()
		err := s.r.sdk.message("WslcImportSessionImageFromFile", handle,
			uintptr(unsafe.Pointer(name)), uintptr(unsafe.Pointer(file)), uintptr(unsafe.Pointer(&options)))
		return errors.Join(err, state.result())
	})
}

// LoadImage loads an image archive from a borrowed Windows handle.
func (s *Session) LoadImage(content syscall.Handle, bytes uint64, progress ImageProgressCallback) error {
	return s.r.with(func(handle uintptr) error {
		options, state, cleanup := imageCallback(progress)
		defer cleanup()
		err := s.r.sdk.message("WslcLoadSessionImage", handle, uintptr(content), uintptr(bytes), uintptr(unsafe.Pointer(&options)))
		return errors.Join(err, state.result())
	})
}

func (s *Session) LoadImageFromFile(path string, progress ImageProgressCallback) error {
	return s.r.with(func(handle uintptr) error {
		var a arena
		defer a.close()
		file := a.wide(path)
		if a.err != nil {
			return a.err
		}
		options, state, cleanup := imageCallback(progress)
		defer cleanup()
		err := s.r.sdk.message("WslcLoadSessionImageFromFile", handle, uintptr(unsafe.Pointer(file)), uintptr(unsafe.Pointer(&options)))
		return errors.Join(err, state.result())
	})
}
