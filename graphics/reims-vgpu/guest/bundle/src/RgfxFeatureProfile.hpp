// The feature profile the device answers (`featureProfile`, SPI). At device creation Metal reads
// it before anything else and keys three things on it: the device's limits, its GPU families and
// its feature queries. A guest's Metal that has no limits for the profile it reads leaves every
// limit 0 and ends the process at its first check of one. WindowServer is that process, so the
// guest has no desktop.
//
// The device answers the x86 Macs' profile, which the guest's Metal knows, on every host. Under
// macOS 26.7.1 both of the oracle's GPUs answer 10002 (the Radeon Pro 5300M and the UHD 630;
// measured, docs/graphics-kext/dgpu-oracle.md, Q11), and under macOS 12 both of their drivers
// answer 10001 (AMDRadeonX6000's and AppleIntelKBLGraphics' on 12.7.6), which
// 12's Metal has limits for (it has none for the M3 Max's 10: 12.7.6's WindowServer ends at
// device creation under it). macOS 11's Metal is taken to be 12's here: its boots stop in the
// kernel before WindowServer (Graft's to fix).
//
// Which of the two the guest's Metal knows is told by what it has, not by its version: Metal that
// has the MTLArchitecture class (macOS 13 and later) gets 10002, under which 26.7.2 boots to its
// desktop, and Metal without it (macOS 11 and 12) gets 10001. Under 10002, macOS 26's WindowServer
// asks for tiled textures of 6 and 7 levels over a buffer, which the host makes (RgfxBuffer.mm).

#ifndef RGFX_FEATURE_PROFILE_HPP
#define RGFX_FEATURE_PROFILE_HPP

#include <TargetConditionals.h>

#include <cstdint>

namespace rgfx_profile {

// The profile macOS 11 and 12's x86 GPU drivers answer.
constexpr uint64_t kX86Mac12 = 10001;

// The profile macOS 26's x86 GPU drivers answer.
constexpr uint64_t kX86Mac = 10002;

// The profile iOS 27.2.1's own driver answers on the A15 (AGXMetalG14's
// -[AGXG14FamilyDevice featureProfile], read from the iPhone14,7 firmware's shared cache). iOS's
// Metal has limits for the Apple GPUs' profiles alone (0 to 13 in 27.2.1's -[_MTLDevice
// initLimits]) and none for the x86 Macs': under 10002 its initLimits ends the process at
// "_limits.maxColorAttachments > 0" (measured under iDroid, 2026-12-08).
constexpr uint64_t kIPhoneA15 = 9;

// The profile the device answers. On macOS: the x86 Macs' that the guest's Metal knows, 10002
// where it has the MTLArchitecture class, else 10001. On iOS: the A15's.
constexpr uint64_t forGuest(bool metalHasArchitecture)
{
#if TARGET_OS_IPHONE
	return kIPhoneA15;
#else
	return metalHasArchitecture ? kX86Mac : kX86Mac12;
#endif
}

// On an iPhone the device is an A15's to the system's frameworks, as its profile says: they
// pick their paths by the Apple GPU families and the iOS feature sets (MetalPerformanceShaders
// makes no device of its own for one of no Apple family, and ends the process there), which a
// host's answers, a Mac GPU's, never hold. The A15's answers, by raw value: the Apple families
// 1 to 8 (1001 to 1008) and every iOS feature set (0 to 16) yes; the Mac and Mac Catalyst
// families (2001, 2002, 4001, 4002) and the macOS and tvOS feature sets (10000 and up) no.
// False where the A15's answer is the host's own (the Common and Metal families, and any value
// that names nothing here).
constexpr bool iPhoneFamily(int64_t family, bool *answer)
{
#if TARGET_OS_IPHONE
	if (family >= 1001 && family <= 1008)
		return *answer = true, true;
	if ((family >= 1009 && family <= 1999) || (family >= 2001 && family <= 2999) ||
	    (family >= 4001 && family <= 4999))
		return *answer = false, true;
#endif
	return false;
}

constexpr bool iPhoneFeatureSet(uint64_t set, bool *answer)
{
#if TARGET_OS_IPHONE
	return *answer = set <= 16, true;
#else
	return false;
#endif
}

} // namespace rgfx_profile

#endif
