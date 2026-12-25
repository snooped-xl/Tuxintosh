// SPDX-License-Identifier: GPL-3.0-or-later

// Apfelkern: the IOKit registry and the identity of the root made from the Intel installer
// (intel.go). An Intel Mac has no device tree in its firmware: the tree that macOS has in
// the IODeviceTree plane is made by the boot loader from EFI. So the registry is written
// here by hand, for one model, after buildMacRegistry (macos.go), which gives the services
// that are not the processor's: IOResources, power, storage, input.
//
// The names of the nodes and properties are what macOS on an Intel Mac shows with
// `ioreg -p IODeviceTree` and `ioreg -c IOPlatformExpertDevice`. The values are made up
// where they name one machine (serial numbers, UUIDs, addresses).
package main

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"math"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"unicode/utf16"
)

// The Intel Mac that the root is: the 13-inch MacBook Pro of 2020 with four ports. It is
// in the list of macOS 26, and its only graphics processor is the Intel one.
const (
	intelModel   = "MacBookPro16,2"
	intelBoardID = "Mac-5F9802EFE386AA28"
	intelSerial  = "C02ILNX0IDRD"
	intelUUID    = "6B0E3C9A-DAC0-4F2A-9C11-DAC000000086"
)

func dtString(s string) []byte { return append([]byte(s), 0) }

// EFI hands text over as UTF-16.
func dtUTF16(s string) []byte {
	var b []byte
	for _, u := range utf16.Encode([]rune(s + "\x00")) {
		b = append(b, byte(u), byte(u>>8))
	}
	return b
}

func dtMake(name string, props []dtProp, children ...*dtNode) *dtNode {
	return &dtNode{props: append([]dtProp{{name: "name", value: dtString(name)}}, props...), children: children}
}

// intelTree is the IODeviceTree plane of the Intel Mac, in the form buildMacRegistry reads.
func intelTree() *dtNode {
	uuid := []byte{0x6B, 0x0E, 0x3C, 0x9A, 0xDA, 0xC0, 0x4F, 0x2A, 0x9C, 0x11, 0xDA, 0xC0, 0x00, 0x00, 0x00, 0x86}
	root := dtMake("device-tree", []dtProp{
		{name: "model", value: dtString(intelModel)},
		{name: "compatible", value: dtString(intelModel)},
		{name: "board-id", value: dtString(intelBoardID)},
		{name: "manufacturer", value: dtString("Apple Inc.")},
		{name: "product-name", value: dtString(intelModel)},
		{name: "version", value: dtString("1.0")},
		{name: "system-type", value: []byte{2}}, // a portable
		{name: "serial-number", value: dtString(intelSerial)},
		{name: "IOPlatformSerialNumber", value: dtString(intelSerial)},
		{name: "clock-frequency", value: u32(1000000000)},
		{name: "#address-cells", value: u32(2)},
		{name: "#size-cells", value: u32(2)},
	},
		dtMake("chosen", []dtProp{
			{name: "boot-args", value: dtString("")},
			{name: "boot-file", value: dtString("")},
			{name: "booter-name", value: dtString("bootbase.efi")},
			// The System volume: its UUID comes from its name in buildMacRegistry (intelDiskLayout).
			{name: "boot-uuid", value: dtString(validUUID(macVolumeUUID("disk0s1s1")))},
			{name: "machine-signature", value: u32(0)},
		},
			dtMake("memory-map", nil),
		),
		dtMake("efi", []dtProp{
			{name: "firmware-abi", value: dtString("EFI64")},
			{name: "firmware-vendor", value: dtUTF16("Apple")},
			{name: "firmware-revision", value: u32(0x0001000A)},
		},
			dtMake("platform", []dtProp{
				{name: "Model", value: dtUTF16(intelModel)},
				{name: "SystemSerialNumber", value: dtUTF16(intelSerial)},
				{name: "system-id", value: uuid},
				{name: "FSBFrequency", value: u64(400000000)},
				{name: "StartupPowerEvents", value: u64(0)},
				{name: "InitialTSC", value: u64(0)},
				{name: "DevicePathsSupported", value: u32(1)},
			}),
			dtMake("runtime-services", nil),
			dtMake("kernel-compatibility", []dtProp{{name: "x86_64", value: u32(1)}}),
		),
		dtMake("options", []dtProp{
			{name: "SystemAudioVolume", value: []byte{0x40}},
			{name: "csr-active-config", value: u32(0)},
			{name: "prev-lang:kbd", value: []byte("en-US:0")},
			{name: "platform-uuid", value: uuid},
		}),
		dtMake("rom", []dtProp{
			{name: "version", value: dtString("2075.100.3.0.3")},
			{name: "vendor", value: dtString("Apple Inc.")},
		}),
	)
	return root
}

// buildIntelRegistry is the registry of the Intel Mac.
func buildIntelRegistry(kernVersion string) *regNode {
	reg := buildMacRegistry(intelTree())
	// The root: what the kernel says of itself.
	reg.props.set("OSKernelCPUType", vU32(0x01000007))
	reg.props.set("OSKernelCPUSubtype", vU32(3))
	if kernVersion != "" {
		reg.props.set("IOKitBuildVersion", vStr(kernVersion))
	}
	// The platform expert: an Intel Mac's has the model's name and the tree's own properties.
	for _, n := range reg.children {
		if n.class != "AppleARMPE" {
			continue
		}
		n.name = intelModel
		n.class = "IOPlatformExpertDevice"
		n.chain = []string{"IOPlatformExpertDevice", "IOService", "IORegistryEntry", "OSObject"}
		n.props = vDict{
			{"IOPlatformSerialNumber", vStr(intelSerial)},
			{"IOPlatformUUID", vStr(intelUUID)},
			{"model", vData(dtString(intelModel))},
			{"compatible", vData(dtString(intelModel))},
			{"board-id", vData(dtString(intelBoardID))},
			{"manufacturer", vData(dtString("Apple Inc."))},
			{"product-name", vData(dtString(intelModel))},
			{"version", vData(dtString("1.0"))},
			{"system-type", vData([]byte{2})},
			{"serial-number", vData(dtString(intelSerial))},
			{"clock-frequency", vData(u32(1000000000))},
			{"IOPolledInterface", vStr("")},
			{"IOBusyInterest", vStr("IOCommand is not serializable")},
		}
		acpi := &regNode{
			name: "AppleACPIPlatformExpert", class: "AppleACPIPlatformExpert",
			chain:  []string{"AppleACPIPlatformExpert", "IOACPIPlatformExpert", "IOPlatformExpert", "IOService", "IORegistryEntry", "OSObject"},
			planes: 1, id: 0x1000000f0,
			props: vDict{
				{"IOClass", vStr("AppleACPIPlatformExpert")},
				{"IOProviderClass", vStr("IOPlatformExpertDevice")},
				{"IONameMatch", vStr("ACPI")},
			},
		}
		n.children = append(n.children, acpi, intelDisplay())
	}
	// The display wrangler: the service the window server finds the displays' power through.
	for _, n := range reg.children {
		if n.class == "IOResources" {
			n.children = append(n.children, &regNode{
				name: "IODisplayWrangler", class: "IODisplayWrangler",
				chain:  []string{"IODisplayWrangler", "IOService", "IORegistryEntry", "OSObject"},
				planes: 1, id: 0x1000000f1,
				props: vDict{
					{"IOClass", vStr("IODisplayWrangler")},
					{"IOProviderClass", vStr("IOResources")},
					{"IOGraphicsPrefsParameters", vDict{}},
				},
			})
			// The service that tells the window server which graphics cards the Mac has.
			n.children = append(n.children, &regNode{
				name: "AppleGPUWrangler", class: "AppleGPUWrangler",
				chain:  []string{"AppleGPUWrangler", "IOService", "IORegistryEntry", "OSObject"},
				planes: 1, id: 0x1000000f2,
				props: vDict{
					{"IOClass", vStr("AppleGPUWrangler")},
					{"IOProviderClass", vStr("IOResources")},
					{"IOUserClientClass", vStr("AppleGPUWranglerClient")},
				},
			})
			// The driver of the file system modules (LiveFS). fskitd ends at its start when
			// the registry does not have it, and diskarbitrationd then waits for fskitd with
			// no time limit.
			n.children = append(n.children, &regNode{
				name: "com_apple_filesystems_lifs", class: "com_apple_filesystems_lifs",
				chain:  []string{"com_apple_filesystems_lifs", "IOService", "IORegistryEntry", "OSObject"},
				planes: 1, id: 0x1000000f5,
				props: vDict{
					{"IOClass", vStr("com_apple_filesystems_lifs")},
					{"IOProviderClass", vStr("IOResources")},
					{"IOUserClientClass", vStr("com_apple_filesystems_lifs_user_client")},
				},
			})
		}
	}
	intelDiskLayout(reg)
	addVolumeGroup(reg)
	nextMinor := uint64(64)
	completeMedia(reg, &nextMinor)
	addDiskDevice(reg)
	return reg
}

// addVolumeGroup gives the System volume and the Data volume the property VolGroupUUID.
// The two volumes of a Mac are one group: the System volume is read-only, and the Data
// volume holds what changes. The installer of macOS (PackageKit) reads the property of the
// System volume. With it, the installer puts the system files of a package under
// /Library/Apple of the Data volume. Without it, the installer moves them into /System,
// and ikernel refuses that as a Mac does.
//
// Every other volume has the zero UUID, which is no group: libAPFS reads the property of
// each volume of a container (APFSContainerVolumeGroupGetVolumes). Without it, the function
// fails, and DiskManagement releases its answer twice, which ends storagekitd.
func addVolumeGroup(n *regNode) {
	if n.class == "AppleAPFSVolume" {
		if bsd, _ := n.props.get("BSD Name"); bsd == value(vStr("disk1s1")) || bsd == value(vStr("disk1s2")) {
			n.props.set("VolGroupUUID", vStr(validUUID(macVolumeUUID("group"))))
		} else {
			n.props.set("VolGroupUUID", vStr("00000000-0000-0000-0000-000000000000"))
		}
	}
	for _, c := range n.children {
		addVolumeGroup(c)
	}
}

// intelContainerDisk is the BSD name of the APFS container disk of an Intel Mac. The
// identity names it (intelIdentityKeys), so that the mount table of ikernel uses its volumes.
const intelContainerDisk = "disk1"

// intelDiskLayout gives the disk the layout of an Intel Mac with APFS. The Mac firmware path
// (buildMacRegistry) has the layout of iDroid: the APFS volumes are disk0s1s1 and so on,
// under the partition, and the container has the BSD name of the partition. An Intel Mac
// has the container as a disk of its own, which is the whole disk of its volumes:
//
//	disk0 (IOMedia) > disk0s1 (IOMedia, the physical store) > AppleAPFSContainerScheme >
//	disk1 (AppleAPFSMedia) > AppleAPFSContainer > disk1s1 ... disk1s6 (AppleAPFSVolume)
//
// storagekitd finds the physical store of a volume two levels above its whole disk. With
// disk0 as the whole disk it found none and tried again without end, which kept
// storagekitd and diskarbitrationd busy. The partition of the iBoot system container is
// of Apple silicon, so it goes. The volumes keep their UUIDs, which macVolumeUUID made
// from the old names: the Preboot volume and the installer know them.
func intelDiskLayout(reg *regNode) {
	var walk func(n *regNode)
	walk = func(n *regNode) {
		if bsd, _ := n.props.get("BSD Name"); n.class == "IOMedia" && bsd == value(vStr("disk0")) {
			var kids []*regNode
			for _, part := range n.children {
				if name, _ := part.props.get("BSD Name"); name == value(vStr("disk0s2")) {
					continue // the iBoot system container
				}
				for i, c := range part.children {
					if c.class == "AppleAPFSContainer" {
						part.children[i] = apfsContainerDisk(c, intelContainerDisk)
					}
				}
				kids = append(kids, part)
			}
			n.children = kids
			return
		}
		for _, c := range n.children {
			walk(c)
		}
	}
	walk(reg)
}

// apfsContainerDisk puts the scheme and the container disk above an AppleAPFSContainer of
// the Mac firmware path, and names its volumes after the container disk.
func apfsContainerDisk(container *regNode, disk string) *regNode {
	content, _ := container.props.get("Content")
	uuid, _ := container.props.get("UUID")
	container.props.del("BSD Name")
	container.props.del("Content")
	rename := func(n *regNode, name string) {
		n.props.set("BSD Name", vStr(name))
	}
	for i, vol := range container.children {
		name := fmt.Sprintf("%ss%d", disk, i+1)
		rename(vol, name)
		for j, snap := range vol.children {
			rename(snap, fmt.Sprintf("%ss%d", name, j+1))
		}
	}
	media := &regNode{
		name: "AppleAPFSMedia", class: "AppleAPFSMedia",
		chain:  []string{"AppleAPFSMedia", "IOMedia", "IOStorage", "IOService", "IORegistryEntry", "OSObject"},
		planes: 1, id: container.id + 0x800,
		props: vDict{
			{"BSD Name", vStr(disk)}, {"Whole", vBool(true)}, {"Leaf", vBool(false)},
			{"Content", content}, {"Content Hint", content}, {"UUID", uuid},
			{"Size", vNum(128 << 30)}, {"Writable", vBool(true)},
		},
		children: []*regNode{container},
	}
	return &regNode{
		name: "AppleAPFSContainerScheme", class: "AppleAPFSContainerScheme",
		chain:  []string{"AppleAPFSContainerScheme", "IOPartitionScheme", "IOStorage", "IOService", "IORegistryEntry", "OSObject"},
		planes: 1, id: container.id + 0x801, children: []*regNode{media},
	}
}

// The registry of the Mac firmware path has the media of the disk, but not what
// diskarbitrationd needs to accept a medium. It reads these properties of each medium and
// drops a medium that lacks one: BSD Name, BSD Major, BSD Minor, BSD Unit, Content,
// Ejectable, Leaf, Preferred Block Size, Removable, Size, Whole and Writable. It also
// needs the property IOMediaIcon on the medium or on a parent, and a parent of the class
// IOBlockStorageDevice. If the medium has the property UUID, the value must be a UUID. With no medium, DADiskCopyDescription gives a program nothing for
// its volume. Xcode does not test for that and stops at its start.

// validUUID makes a volume identifier of macVolumeUUID a UUID. That function gives the
// first group 12 digits, and a UUID has 8 there. diskarbitrationd drops a medium with a
// UUID that it cannot read. The 4 extra digits move to the second group.
func validUUID(id string) string {
	if m := longUUID.FindStringSubmatch(id); m != nil {
		return m[2] + "-" + m[1] + m[3]
	}
	return id
}

var longUUID = regexp.MustCompile(`^([0-9A-F]{4})([0-9A-F]{8})-0000(-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12})$`)

// apfsVolumeContent is the content type of an APFS volume.
const apfsVolumeContent = "41504653-0000-11AA-AA11-00306543ECAC"

// completeMedia gives each medium the properties that it lacks. BSD Unit is the number of
// the disk, which is the number in the BSD name ("disk0s1s2" is of disk 0).
func completeMedia(n *regNode, nextMinor *uint64) {
	isMedium := false
	for _, c := range n.chain {
		isMedium = isMedium || c == "IOMedia"
	}
	if v, _ := n.props.get("BSD Name"); v != nil && isMedium {
		digits := strings.TrimPrefix(string(v.(vStr)), "disk")
		if i := strings.IndexFunc(digits, func(r rune) bool { return r < '0' || r > '9' }); i >= 0 {
			digits = digits[:i]
		}
		if id, _ := n.props.get("UUID"); id != nil {
			n.props.set("UUID", vStr(validUUID(string(id.(vStr)))))
		}
		unit, _ := strconv.ParseUint(digits, 10, 32)
		n.props.set("BSD Unit", vNum(unit))
		defaults := vDict{
			{"BSD Major", vNum(1)}, {"Content", vStr("")}, {"Ejectable", vBool(false)},
			{"Leaf", vBool(len(n.children) == 0)}, {"Preferred Block Size", vNum(4096)},
			{"Removable", vBool(false)}, {"Size", vNum(4 << 30)}, {"Whole", vBool(false)},
			{"Writable", vBool(true)},
		}
		for _, d := range defaults {
			if have, _ := n.props.get(d.k); have == nil {
				n.props.set(d.k, d.v)
			}
		}
		// The file system bundle of APFS matches a volume by its Content Hint. With no
		// match, diskarbitrationd waits for an answer of FSKit, and no other disk gets its turn.
		if have, _ := n.props.get("Content Hint"); have == nil {
			hint := vStr("")
			if c, _ := n.props.get("Content"); c == value(vStr(apfsVolumeContent)) {
				hint = vStr(apfsVolumeContent)
			}
			n.props.set("Content Hint", hint)
		}
		if have, _ := n.props.get("BSD Minor"); have == nil {
			n.props.set("BSD Minor", vNum(*nextMinor))
			*nextMinor++
		}
	}
	for _, c := range n.children {
		completeMedia(c, nextMinor)
	}
}

// addDiskDevice puts the drive and its driver above the medium of the whole disk, as the
// registry of a Mac has them. The drive has the icon and the facts of the connection.
func addDiskDevice(n *regNode) bool {
	for i, c := range n.children {
		if bsd, _ := c.props.get("BSD Name"); c.class == "IOMedia" && bsd == value(vStr("disk0")) {
			driver := &regNode{
				name: "IOBlockStorageDriver", class: "IOBlockStorageDriver",
				chain:  []string{"IOBlockStorageDriver", "IOStorage", "IOService", "IORegistryEntry", "OSObject"},
				planes: 1, id: 0x1000000f4, children: []*regNode{c},
			}
			n.children[i] = &regNode{
				name: "IONVMeBlockStorageDevice", class: "IONVMeBlockStorageDevice",
				chain:  []string{"IONVMeBlockStorageDevice", "IOBlockStorageDevice", "IOService", "IORegistryEntry", "OSObject"},
				planes: 1, id: 0x1000000f3,
				props: vDict{
					{"IOMediaIcon", vDict{
						{"CFBundleIdentifier", vStr("com.apple.iokit.IOStorageFamily")},
						{"IOBundleResourceFile", vStr("Internal.icns")},
					}},
					{"Protocol Characteristics", vDict{
						{"Physical Interconnect", vStr("PCI-Express")},
						{"Physical Interconnect Location", vStr("Internal")},
					}},
					{"Device Characteristics", vDict{
						{"Medium Type", vStr("Solid State")},
						{"Product Name", vStr("APPLE SSD")},
					}},
				},
				children: []*regNode{driver},
			}
			return true
		}
		if addDiskDevice(c) {
			return true
		}
	}
	return false
}

// The size of the screen in pixels, until ikernel takes it from --panel.
const (
	intelScreenWidth  = 1440
	intelScreenHeight = 900
)

// The color primaries of the display: Display P3, the color space of the panels of Mac
// laptops since 2016 and of the pictures of macOS (the wallpapers). With no EDID, ColorSync
// gives the display a profile of its own, and QuartzCore converts each P3 picture into it
// with a range wider than 0 to 1. It keeps such a picture as 16-bit floats, and WindowServer
// converts each of its pixels in software when it draws. The Sonoma wallpaper cost
// WindowServer about 35 seconds of CPU time in each boot that way.
var intelDisplayPrimaries = [8]float64{
	0.680, 0.320, // red x, y
	0.265, 0.690, // green
	0.150, 0.060, // blue
	0.3127, 0.3290, // white (D65)
}

// intelEDID is the EDID 1.4 block of the display, made here from the VESA layout: the
// vendor and product of DisplayVendorID and DisplayProductID, the P3 primaries, and one
// detailed timing for the screen size (CVT, 60 Hz, the pixel clock of IOFBCurrentPixelClock).
func intelEDID() []byte {
	e := make([]byte, 128)
	copy(e, []byte{0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00})
	e[8], e[9] = 0x55, 0xcb // "UNK" in three 5-bit letters
	binary.LittleEndian.PutUint16(e[10:], 0x717)
	e[17] = 2020 - 1990 // year of manufacture
	e[18], e[19] = 1, 4 // EDID 1.4
	e[20] = 0xa5        // digital input, 8 bits for each color, DisplayPort
	e[21], e[22] = 33, 21
	e[23] = 120  // gamma 2.2
	e[24] = 0x02 // the first detailed timing is the preferred mode, not sRGB
	var c [8]uint16
	for i, v := range intelDisplayPrimaries {
		c[i] = uint16(math.Round(v * 1024))
	}
	e[25] = byte((c[0]&3)<<6 | (c[1]&3)<<4 | (c[2]&3)<<2 | c[3]&3)
	e[26] = byte((c[4]&3)<<6 | (c[5]&3)<<4 | (c[6]&3)<<2 | c[7]&3)
	for i := range c {
		e[27+i] = byte(c[i] >> 2)
	}
	for i := 38; i < 54; i += 2 {
		e[i], e[i+1] = 1, 1 // no standard timings
	}
	// The detailed timing: 1440x900, blanking 464x34, sync offset 80x3, sync width 152x6.
	const hActive, hBlank, vActive, vBlank = intelScreenWidth, 464, intelScreenHeight, 34
	d := e[54:72]
	binary.LittleEndian.PutUint16(d, 106500000/10000)
	d[2], d[3], d[4] = byte(hActive&0xff), byte(hBlank&0xff), byte(hActive>>8<<4|hBlank>>8)
	d[5], d[6], d[7] = byte(vActive&0xff), byte(vBlank&0xff), byte(vActive>>8<<4|vBlank>>8)
	d[8], d[9], d[10], d[11] = 80, 152, 3<<4|6, 0
	d[12], d[13], d[14] = 330&0xff, 210, 330>>8<<4|210>>8
	d[17] = 0x1c // digital separate sync, vertical sync positive
	// The name of the display, and two empty descriptors.
	copy(e[72:90], append([]byte{0, 0, 0, 0xfc, 0}, []byte("Apfelkern\n   ")...))
	copy(e[90:95], []byte{0, 0, 0, 0x10, 0})
	copy(e[108:113], []byte{0, 0, 0, 0x10, 0})
	var sum byte
	for _, b := range e[:127] {
		sum += b
	}
	e[127] = -sum
	return e
}

// intelDisplay is the display hardware: a graphics card that has only a frame buffer, with
// no driver for its processor, as a virtual machine with a plain VGA card has. macOS draws
// on such a card with the CPU. The classes are those of IOGraphicsFamily, which Apple
// publishes: a PCI device, the frame buffer that the boot loader's picture gives
// (IONDRVFramebuffer), the connection, the display.
func intelDisplay() *regNode {
	id := uint64(0x1000000e0)
	next := func() uint64 { id++; return id - 1 }
	display := &regNode{
		name: "AppleDisplay", class: "AppleDisplay",
		chain:  []string{"AppleDisplay", "IODisplay", "IOService", "IORegistryEntry", "OSObject"},
		planes: 1, id: next(),
		props: vDict{
			{"IOClass", vStr("AppleDisplay")},
			{"IOProviderClass", vStr("IODisplayConnect")},
			{"DisplayVendorID", vU32(0x756e6b6e)}, // 'unkn'
			{"DisplayProductID", vU32(0x717)},
			{"DisplaySerialNumber", vU32(0)},
			{"IODisplayConnectFlags", vData(u32(0x800))}, // built in
			{"IODisplayPrefsKey", vStr("IOService:/" + intelModel + "/PCI0@0/display@2/IONDRVFramebuffer/display0/AppleDisplay-756e6b6e-717")},
			{"IODisplayEDID", vData(intelEDID())},
			{"IODisplayEDIDOriginal", vData(intelEDID())},
			{"IOPowerManagement", vDict{{"CurrentPowerState", vNum(3)}, {"MaxPowerState", vNum(3)}}},
		},
	}
	connect := &regNode{
		name: "display0", class: "IODisplayConnect",
		chain:  []string{"IODisplayConnect", "IOService", "IORegistryEntry", "OSObject"},
		planes: 1, id: next(), children: []*regNode{display},
		props: vDict{{"IOProviderClass", vStr("IOFramebuffer")}},
	}
	framebuffer := &regNode{
		name: "IONDRVFramebuffer", class: "IONDRVFramebuffer",
		chain:  []string{"IONDRVFramebuffer", "IOFramebuffer", "IOGraphicsDevice", "IOService", "IORegistryEntry", "OSObject"},
		planes: 1, id: next(), children: []*regNode{connect},
		props: vDict{
			{"IOClass", vStr("IONDRVFramebuffer")},
			{"IOProviderClass", vStr("IOPCIDevice")},
			{"IOUserClientClass", vStr("IOFramebufferUserClient")},
			{"IOFBDependentID", vNum(0x1000000e3)},
			{"IOFBDependentIndex", vNum(0)},
			{"IOFramebufferOpenGLIndex", vNum(0)},
			{"IOFBWidth", vU32(intelScreenWidth)},
			{"IOFBHeight", vU32(intelScreenHeight)},
			{"IOFBMemorySize", vNum(intelScreenWidth * intelScreenHeight * 4)},
			{"IOFBCurrentPixelCount", vNum(intelScreenWidth * intelScreenHeight)},
			{"IOFBCurrentPixelClock", vNum(106500000)},
			{"IOFBUIScale", vData(u32(1))},
			{"IOGeneralInterest", vStr("IOCommand is not serializable")},
			{"IOPowerManagement", vDict{{"CurrentPowerState", vNum(2)}, {"MaxPowerState", vNum(2)}}},
		},
	}
	card := &regNode{
		name: "display", class: "IOPCIDevice",
		chain:  []string{"IOPCIDevice", "IOService", "IORegistryEntry", "OSObject"},
		planes: 1, id: next(), children: []*regNode{framebuffer},
		props: vDict{
			{"name", vData(dtString("display"))},
			{"device_type", vData(dtString("display"))},
			{"vendor-id", vData(u32(0x1234))},
			{"device-id", vData(u32(0x1111))},
			{"class-code", vData(u32(0x030000))},
			{"revision-id", vData(u32(2))},
			{"AAPL,boot-display", vData(nil)},
			{"built-in", vData([]byte{0})},
			{"model", vData(dtString("Apfelkern frame buffer"))},
			{"IOName", vStr("display")},
			{"pcidebug", vStr("0:2:0")},
		},
	}
	return &regNode{
		name: "PCI0", class: "IOPCIBridge",
		chain:  []string{"IOPCIBridge", "IOService", "IORegistryEntry", "OSObject"},
		planes: 1, id: next(), children: []*regNode{card},
		props: vDict{{"IOClass", vStr("AppleACPIPCI")}},
	}
}

var darwinVersion = regexp.MustCompile(`Darwin Kernel Version ([0-9]+\.[0-9]+\.[0-9]+): [ -~]*/RELEASE_X86_64`)

// intelKernelVersion is what the XNU of the root says of itself: the text ikernel answers
// kern.version with, and the release in it.
func intelKernelVersion(root string) (version, release string) {
	b, err := os.ReadFile(filepath.Join(root, "System/Library/Kernels/kernel"))
	if err != nil {
		return "", ""
	}
	m := darwinVersion.FindSubmatch(b)
	if m == nil {
		return "", ""
	}
	return string(bytes.TrimRight(m[0], "\x00")), string(m[1])
}

// installIntelRegistry writes the registry and the identity of an Intel root.
func installIntelRegistry(root string) error {
	dir := filepath.Join(root, registryDir)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	dt := intelTree()
	if err := writeIdentity(dir, dt); err != nil {
		return err
	}
	// Apfelkern keys of the identity: the kernel the root was made for, and the disk of its
	// volumes (intelDiskLayout).
	path := filepath.Join(dir, identityFile)
	b, err := os.ReadFile(path)
	if err != nil {
		return err
	}
	version, release := intelKernelVersion(root)
	if version != "" {
		b = append(b, fmt.Sprintf("kern_version=%s\nos_release=%s\n", version, release)...)
	}
	b = append(b, "apfs_container="+intelContainerDisk+"\n"...)
	if err := writeFileAtomic(path, b); err != nil {
		return err
	}
	return writeRegistryAndStamp(dir, nodeValue(buildIntelRegistry(version)), stampFor(dt))
}
