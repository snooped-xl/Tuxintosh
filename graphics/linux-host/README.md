# Tuxintosh Linux GPU host

This Linux x86-64 frontend serves Tuxintosh's existing GPU socket protocol. It runs iDroid's accelerator service against the patched Reims Vulkan backend, with the guest architecture and page size taken from the x86-64 driver. Tuxintosh continues to own display scanout. The host returns the protocol's unsupported status for direct presentation so the kernel can show the framebuffer.

## Build and verify

The optional `kPanelCopy` request is separate from direct presentation. The display kernel still controls the refresh clock. Build both the host and the matching Reims library to enable the [GPU display transport](../../docs/desktop-debugging.md#checking-the-display-transport). The original CPU path remains available for unsupported frames.

Run these commands here after building the matching Reims library and compile helper.

```sh
./build.sh
./smoke.py
./smoke.py --no-surfaces
```

The build reads iDroid revision 0318f3a, Tuxintosh's GPU link header and the matching patched Reims source. Set IDROID, TUXINTOSH and RVG to override their source directories. The script verifies the iDroid source digest before applying edits in the build directory. The original checkouts remain unchanged. Use `./build.sh --object-only` to verify the C++ and ABI before the Rust library is available, then `./build.sh --link-only` to finish without recompiling.

The standalone tests launch their own GPU server on a unique Linux abstract socket. They query a texture, submit a GPU fill through a real command queue, compare 4096 bytes read back from the shared region, and test cached IOSurface memory or the copy fallback. No guest is started. The tests leave their diagnostics in the build/smoke directory. They use a simplified command stream and do not establish whether a macOS installation has a matching, working Metal driver bundle.

## Run

Keep `gpu-host` and `reims-vgpu-compile` in the same bin directory, with the matching `libreims_vgpu.so` in the adjacent lib directory. For example, launch `bin/gpu-host --surface-ram 1024 @unique-name` and wait for its listening message before using `--gpu @unique-name` with the matching kernel. Use a fresh name per launch. Clients must have the server's effective UID. The default uses a sparse 1024 MiB memfd for IOSurfaces. Pass `--surface-ram 0` to test the copy fallback.

Use SIGTERM to stop this host after the guest exits. The server asks Reims to finish pending work, then uses `_exit` as required by the Reims C API when a Vulkan device remains live. Abstract sockets disappear on shutdown. When using a filesystem socket, give it a private directory and have the launcher remove that socket after exit. The server never unlinks a pre-existing path.
