// SPDX-License-Identifier: GPL-3.0-or-later

// Tuxintosh: parts of an Intel root for hardware that the guest does not have. fwprep takes
// them out of the place where the system loads them, as pruneMacLaunchd does for the jobs
// of such hardware.
package main

import (
	"os"
	"path/filepath"
)

// The folder of coreaudiod's driver plug-ins, and the folder beside it that holds the ones
// that fwprep took out. coreaudiod loads each bundle of the first folder.
const (
	intelAudioPlugIns         = "System/Library/Audio/Plug-Ins/HAL"
	intelAudioPlugInsDisabled = "System/Library/Audio/Plug-Ins/HAL (disabled by Apfelkern)"
)

// Audio driver plug-ins for hardware that the guest does not have.
//
// BTAudioHALPlugin is the driver of Bluetooth audio. Its daemon bluetoothd does not run
// (macDisabledDaemons). The plug-in asks launchd for com.apple.BTAudioHALPlugin.xpc again
// and again, and sometimes sends a message on a connection that it does not have:
// coreaudiod then stops with an illegal instruction in _xpc_api_misuse.
var intelMissingAudioPlugIns = []string{
	"BTAudioHALPlugin.driver",
}

// The folder of UserEventAgent's plug-ins, and the folder beside it for the ones taken out.
const (
	intelUserEventPlugIns         = "System/Library/UserEventPlugins"
	intelUserEventPlugInsDisabled = "System/Library/UserEventPlugins (disabled by Apfelkern)"
)

// Event plug-ins for hardware that the guest does not have.
//
// BluetoothUserAgent-Plugin waits in its initializer, without a timeout, for the state of
// the controller from bluetoothd (macDisabledDaemons). UserEventAgent loads its plug-ins
// one after the other on its main thread, so in the Aqua session none of the later ones
// loaded: no com.apple.xpc.activity, and no netsvcproxy, for which networkserviceproxy
// waits before it accepts a connection.
var intelMissingUserEventPlugIns = []string{
	"BluetoothUserAgent-Plugin.plugin",
}

// disableMissingIntelHardware moves the plug-ins of missing hardware out of the way. A
// second run finds nothing to move.
func disableMissingIntelHardware(root string) error {
	if err := setPlugInsAside(root, intelAudioPlugIns, intelAudioPlugInsDisabled, intelMissingAudioPlugIns); err != nil {
		return err
	}
	return setPlugInsAside(root, intelUserEventPlugIns, intelUserEventPlugInsDisabled, intelMissingUserEventPlugIns)
}

func setPlugInsAside(root, folder, disabled string, names []string) error {
	for _, name := range names {
		from := filepath.Join(root, folder, name)
		if _, err := os.Stat(from); err != nil {
			continue
		}
		to := filepath.Join(root, disabled, name)
		if err := os.MkdirAll(filepath.Dir(to), 0o755); err != nil {
			return err
		}
		if err := os.RemoveAll(to); err != nil {
			return err
		}
		if err := os.Rename(from, to); err != nil {
			return err
		}
	}
	return nil
}
