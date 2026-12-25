// SPDX-License-Identifier: GPL-3.0-or-later
//go:build !linux

package main

import "errors"

func serveDiskCmd([]string) error {
	return errors.New("read-only disk image mounts require Linux FUSE")
}
