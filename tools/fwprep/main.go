// SPDX-License-Identifier: GPL-3.0-or-later

// fwprep prepares the iOS firmware for iDroid: from the IPSW's members the app downloaded
// (app/src/.../FirmwareDownload.java) to the root ikernel boots. It is the one place each
// step is done, on the device and on a computer alike:
//
//	fwprep install -firmware DIR -root DIR -ikernel PATH [-device MODEL]   all of it (what the app runs)
//	fwprep cache [-from SRC | -patch-only] [-ldar] [-nopauth] DIR      the shared cache (cache.go)
//	fwprep registry DEVICETREE OUT.bin                       the IOKit registry (registry.go)
//	fwprep registry -root DIR [DEVICETREE]                   the root's, again if an older fwprep
//	                                                         made it (what the app runs at boot)
//	fwprep data -root DIR -ikernel PATH [-lockscreen]        the Data volume's restore leftovers
//	                                                         (data.go; scripts/prepare-data.sh)
//	fwprep job -root DIR                                      iDroid's own daemons into launchd's
//	                                                         job cache (launchd.go)
//	fwprep ls IMAGE.aea [PATH], extract, decrypt              looking into the images
//	fwprep cacheinfo FILE                                     Tuxintosh: a shared cache's header
//	fwprep intel -root DIR PKG                                Tuxintosh: a root from the Intel installer package
//	fwprep metal -root DIR -bundle PATH [-skip-gva]           Tuxintosh: install the Intel Metal driver
//	fwprep audio -root DIR -driver PATH                       Tuxintosh: install the Intel audio output
//	fwprep app -root DIR IMAGE.dmg|ARCHIVE.xip                Tuxintosh: the applications of a disk image or a .xip archive into the root
//
// Tuxintosh: install and cache take -arch x86_64 for the x86_64 cache (x86_64.go).
//
// Progress goes to stdout, one line at a time, for the app to show:
//
//	step NAME          a step begins
//	progress N TOTAL   how far it is, in the step's own units
package main

import (
	"fmt"
	"os"
)

func main() {
	if len(os.Args) < 2 {
		usage()
	}
	var err error
	switch os.Args[1] {
	case "install":
		err = install(os.Args[2:])
	case "ls":
		err = ls(os.Args[2:])
	case "extract":
		err = extractCmd(os.Args[2:])
	case "cache":
		err = cacheCmd(os.Args[2:])
	case "camera":
		err = cameraCmd(os.Args[2:])
	case "registry":
		err = registryCmd(os.Args[2:])
	case "data":
		err = dataCmd(os.Args[2:])
	case "decrypt":
		err = decryptCmd(os.Args[2:])
	case "job":
		err = jobCmd(os.Args[2:])
	case "cacheinfo": // Tuxintosh
		err = cacheInfoCmd(os.Args[2:])
	case "wallpaper": // Tuxintosh: set a built-in picture in a stopped Intel system
		err = stillPictureCmd(os.Args[2:])
	case "metal": // Tuxintosh: install the Metal driver in a stopped Intel system
		err = metalCmd(os.Args[2:])
	case "audio": // Tuxintosh: install or remove the output driver in a stopped Intel system
		err = intelAudioCmd(os.Args[2:])
	case "host-name": // Tuxintosh: personalize a stopped Intel system
		err = hostNameCmd(os.Args[2:])
	case "host-session": // Tuxintosh: update only an existing Intel login helper
		err = hostSessionCmd(os.Args[2:])
	case "widgets": // Tuxintosh: restore stock chronod widget service in an existing root
		err = widgetsCmd(os.Args[2:])
	case "intel-cloud-jobs": // Tuxintosh: restore only the Intel iCloud service definitions
		err = cloudJobsCmd(os.Args[2:])
	case "intel": // Tuxintosh
		err = intelCmd(os.Args[2:])
	case "simruntime": // Tuxintosh
		err = simruntimeCmd(os.Args[2:])
	case "host-volumes": // Tuxintosh: update the helpers in a stopped Intel system
		err = hostVolumesCmd(os.Args[2:])
	case "serve-dmg": // Tuxintosh: read-only user-space disk images on Linux
		err = serveDiskCmd(os.Args[2:])
	case "open-dmg": // Tuxintosh: isolated Finder staging
		err = openDiskCmd(os.Args[2:])
	case "app": // Tuxintosh
		err = appCmd(os.Args[2:])
	default:
		usage()
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, "fwprep:", err)
		fmt.Println("error", err)
		os.Exit(1)
	}
}

func usage() {
	fmt.Fprintln(os.Stderr, `usage: fwprep install -firmware DIR -root DIR -ikernel PATH [-device MODEL] [-arch x86_64]
       fwprep wallpaper -root DIR -picture NAME.heic
       fwprep metal -root DIR -bundle PATH [-skip-gva]
       fwprep audio -root DIR (-driver PATH | -remove)
       fwprep host-name -root DIR -name NAME
       fwprep host-session -root DIR -session PATH
       fwprep widgets -root DIR
       fwprep ls IMAGE [PATH]
       fwprep extract IMAGE DEST [PATH]
       fwprep decrypt IMAGE.aea OUT
       fwprep cache [-from SRC | -patch-only] [-ldar] [-nopauth] [-arch x86_64] DIR
       fwprep camera ROOT PROVIDER CAPABILITIES.json
       fwprep registry DEVICETREE OUT.bin
       fwprep registry -root DIR [DEVICETREE]
       fwprep data -root DIR -ikernel PATH [-lockscreen]
       fwprep job -root DIR
       fwprep cacheinfo FILE
       fwprep intel-cloud-jobs -root DIR (-apply | -rollback) [-backup DIR]
       fwprep intel -power ROOT [-power-backup DIR]
       fwprep intel -power-rollback ROOT -power-backup DIR
       fwprep intel -root DIR | -ls | -get MEMBER | -system DIR | -cryptex DIR InstallAssistant.pkg
       fwprep app -root DIR | -ls IMAGE.dmg
       fwprep host-volumes -root DIR -cli PATH -opener PATH -backup NEWDIR
       fwprep serve-dmg IMAGE.dmg DISK-ID [hidden]
       fwprep open-dmg IMAGE.dmg NEW-DIRECTORY
       fwprep simruntime -key KEY -root DIR | -unpack DIR | -ls ASSET.aar
       fwprep simruntime -root DIR | -ls IMAGE.dmg`)
	os.Exit(2)
}
