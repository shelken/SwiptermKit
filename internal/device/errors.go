package device

import (
	"context"
	"errors"

	"golang.org/x/sys/unix"
)

// The codes and descriptions of com.apple.dt.RemotePairingError (RemotePairing
// 280.60.2, macOS 26C60, 0xeb498..0xec440).
var (
	errPairingCancelled           = wireError{code: -1, errno: unix.ECANCELED, message: "Pairing was cancelled by the requesting client."}
	errPairingRequired            = wireError{code: 2, errno: unix.EACCES, message: "The device must be paired before it can be connected."}
	errDeviceNotFound             = wireError{code: 1000, errno: unix.ENOENT, message: "The specified device was not found."}
	errConnectionFailed           = wireError{code: 1001, errno: unix.ENOTCONN, message: "The system could not connect to this device."}
	errPairingFailed              = wireError{code: 1002, errno: unix.EIO, message: "The system could not pair with this device."}
	errAlreadyPaired              = wireError{code: 1002, errno: unix.EALREADY, message: "The device is already paired."}
	errDeviceRejectedPairing      = wireError{code: 1003, errno: unix.EACCES, message: "The device rejected the request to pair."}
	errInteractivePairingRequired = wireError{code: 1004, errno: unix.EPERM, message: "Non-interactive pairing was requested but is not currently available."}
	errNotBeingPaired             = wireError{code: 1005, errno: unix.EINVAL, message: "The device is not currently being paired."}
	errTunnel                     = wireError{code: 1007, errno: unix.ENOTCONN, message: "An error occurred managing the tunnel to the device."}
	errPairingRecordRemovalFailed = wireError{code: 1013, errno: unix.EIO, message: "Failed to remove the pairing record."}
	errPairingRecordNotFound      = wireError{code: 1014, errno: unix.ENOENT, message: "The specified pairing record was not found."}
	errPairingRecordMissingInfo   = wireError{code: 1018, errno: unix.EINVAL, message: "The pairing record is missing the requested information."}
	errUserRejectedPairing        = wireError{code: 1019, errno: unix.EACCES, message: "The user declined the request to pair."}
	errInvalidInput               = wireError{code: 1023, errno: unix.EINVAL, message: "Invalid input."}
)

type wireError struct {
	code    int
	errno   unix.Errno
	message string
	cause   error
}

func (e *wireError) Error() string {
	if e.cause == nil {
		return e.message
	}
	return e.message + " (" + e.cause.Error() + ")"
}

func (e *wireError) Unwrap() error {
	return e.cause
}

func (e wireError) because(cause error) error {
	if cause != nil {
		if _, described := errors.AsType[*wireError](cause); described || errors.Is(cause, context.Canceled) {
			return cause
		}
	}
	e.cause = cause
	return &e
}

func (e wireError) withErrno(errno unix.Errno, cause error) error {
	e.errno = errno
	e.cause = cause
	return &e
}

func describeError(err error) (described *wireError, underlying string) {
	described, ok := errors.AsType[*wireError](err)
	if !ok {
		fallback := errTunnel
		fallback.cause = err
		described = &fallback
	}
	if described.cause != nil {
		underlying = described.cause.Error()
	}
	return described, underlying
}
