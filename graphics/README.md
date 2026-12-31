# Graphics

The macOS guest submits Metal work through Reims. The Linux GPU service translates it for Vulkan. The display window presents completed frames through Qt and OpenGL. The host accepts NVIDIA's Vulkan driver or experimental Mesa acceleration through RADV for AMD and ANV for Intel. See the [build instructions](../README.md) for the complete driver and host build.

## Metal memory on Linux

The Linux socket service reserves a sparse address range for the GPU's device-local heaps plus the original 1 GiB of shared space. The reservation is rounded to MiB and capped at 32 GiB for the x86-64 guest address map. Pages are mapped on demand and released to Linux after use. PCI devices keep their original layout. Rebuild the kernel, Reims library and GPU host together.

Private Metal buffers use device-local Vulkan memory first. Shared buffers use CPU-accessible memory on discrete GPUs. A large address range does not add physical VRAM. The driver determines how much memory is available alongside other programs. On devices with `VK_EXT_memory_budget`, a new private allocation can trigger early cleanup of idle resources on a tight heap. The check runs at most four times per second per device. A budget estimate alone cannot reject a request or force a spill to system RAM. The per-buffer Metal limit and the separate IOSurface RAM setting are unchanged.

To check the allocator without using graphics memory, compile and run `tests/region_blocks.cpp` with C++20 and assertions enabled. Run the Linux host smoke tests with and without surfaces to check GPU writes at high offsets. For end-to-end checks, compile `tests/metal_region.m` with ARC, Foundation and Metal. Run it separately with `shared` (88 buffers of 12,943,360 bytes), `private` (2.125 GiB) or `large` (4.25 GiB). Allow extra memory for the desktop and driver. Each run verifies both ends of every buffer, replaces alternate buffers and checks again.

## Texture levels

For ordinary isotropic color samplers with nearest mip filtering, a clamp exactly halfway between two levels selects the lower one on the Apple reference. Vulkan devices can round the other way. The translator moves a bound in the tie interval to a value that selects the intended level. It leaves the space between bounds to the device. Linear mip filtering, integer textures, comparisons and anisotropic sampling keep their existing behavior.

The clamp fix retired six NVIDIA exceptions across two texture tests. The RTX 2070 matched both recordings. A native Metal probe on the single-display launcher also passed 1,344 reference samples and 336 additional boundary and control checks. Border filtering and some other texture cases still show numerical differences. Rebuild the GPU library and compiler together. The pipeline cache version changed to prevent reuse of old compiled sampler state.

## Native glass

For a diagnostic run, set `TUX_REFRESH_BACKDROPS=1` in the Linux environment of the accelerated launcher before booting macOS. This asks WindowServer to redraw the background sampled through native glass. It leaves explicit Core Animation settings in place. The setting applies to the compositor only and requires the accelerated glass path. To restore normal caching, unset the variable and restart the Mac.

Compare the same movement behind a glass panel using a small update and a full redraw. Keep screen position, window focus, scale and refresh rate fixed. Check the colors after motion stops as well as frame delivery during movement. A full redraw is a consistency check on this system. A comparison against Apple hardware is a separate test.

Run `bash tests/check-dual.sh` from the project root to check compositor selection, override precedence and single and dual display behavior. These checks do not start a macOS session.

In a controlled two-window test, refreshing backdrops eliminated stale pixels at four window positions. A separate 1080p launcher test moved a patterned background under regular and clear glass. At a 72 Hz target the window presented 71.2 fresh frames per second with caching and 71.5 with refresh, averaged over two runs each. WindowServer used about 24% and 33% of a single logical CPU respectively. The setting stays optional because of that extra work. This test does not predict frame rates in games.

## Vertex precision

When a Metal shader takes a half-precision vertex attribute, the conversion must round to that precision even when the GPU holds the value in a 32-bit register. Some Vulkan compilers can fold the conversion away. The vertex fetch path now rounds integer and floating-point inputs to nearest even, including ties near zero and overflow. Widening a half input directly to float produces the canonical NaN seen on the Apple reference. A direct read still has access to the original half bits. Rebuild the GPU library and compiler together to refresh cached shaders.

On the RTX 2070, the integer attribute recording matched exactly. The half-format recording matched all values and retained a precision notice. This retired 52 NVIDIA exception entries. Across 34 vertex cases, 22 were exact, two had notices only, three still differed and seven were unsupported. The remaining numerical comparisons involve float, constant-step and instance-step attributes. A separate tessellation suite still reports 55 stale expected refusals on both builds.

The installed single-display launcher ran a native Metal check three times. Each run fed 65,536 components per input path to a vertex shader and read back the output. Signed short, unsigned short and float inputs were read as half, with an ordinary float path as a control. Wrong numbers or NaN classifications fell from 177,130 to zero per run. Three NaN payloads changed on widening as expected. Timings varied across runs, so this measurement establishes correctness only.
