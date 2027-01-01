//! Optional Linux scanout into four dedicated, exportable buffers. The caller
//! serializes surface reuse and returns a slot only after its external reader
//! has completed. Ordinary page downloads retain their independent dirty state.

use std::os::fd::OwnedFd;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::mpsc;
use std::time::Duration;

use reims_vgpu_vulkan::core::platform::Platform;
use reims_vgpu_vulkan::core::platform::blit::{BlitCmd, BlitEncoder as _};
use reims_vgpu_vulkan::core::platform::command::{CommandBuffer as _, CommandQueue as _};
use reims_vgpu_vulkan::core::platform::device::GpuDevice as _;
use reims_vgpu_vulkan::core::platform::resource::{Buffer as _, Texture as _};
use reims_vgpu_vulkan::core::platform::types::{CommandBufferStatus, MtlOrigin, MtlSize};
use reims_vgpu_vulkan::core::raise::OnFault;

use super::{ApiPlatform, GraphicsDevice, ShownTexture, decode, entry};

const MIN_DIM: u64 = 320;
const MAX_DIM: u64 = 4095;
const PRIVATE: u64 = 2 << 4;
const ON: OnFault = OnFault::Return;
static SERIAL: AtomicU64 = AtomicU64::new(1);

enum Issue {
    Done,
    Timeout(mpsc::Receiver<bool>),
    Failed,
}

enum Outcome {
    Done(OwnedFd, u64, u64, u64),
    Timeout(mpsc::Receiver<bool>),
    Failed,
}

/// One allocation retained across successful copies. A failed submission
/// permanently retires the slot if its completion cannot be established.
/// A timed-out copy keeps its allocation and is drained on the next call.
#[derive(Default)]
pub(super) enum Slot<P: Platform> {
    #[default]
    Empty,
    Ready {
        queue: P::CommandQueue,
        buffer: P::Buffer,
        serial: u64,
        alloc_bytes: u64,
        pending: Option<mpsc::Receiver<bool>>,
    },
    Retired,
}

impl<P: ApiPlatform> GraphicsDevice<P> {
    /// Copy a completed BGRA8 IOSurface on this device. The result is a fresh
    /// opaque fd, allocation size, buffer offset and allocation serial. An error
    /// requests the existing CPU presentation path. The caller must pin the named
    /// block and exclude CPU writes and reuse through this call. Calling again
    /// for the same slot acknowledges the prior external read.
    pub fn copy_panel(
        &self,
        id: u32,
        block: u64,
        generation: u64,
        width: u32,
        height: u32,
        slot: u32,
    ) -> Result<(OwnedFd, u64, u64, u64), i32> {
        let w = u64::from(width);
        let h = u64::from(height);
        if id == 0 || !(MIN_DIM..=MAX_DIM).contains(&w) || !(MIN_DIM..=MAX_DIM).contains(&h) {
            return Err(1);
        }
        let row = w * 4;
        let bytes = row * h;
        entry::run(|_| {
            let control = self.ending.upgrade().ok_or(2)?;
            let _gate = control.reset_gate.try_read().ok_or(2)?;
            let mut slot = control
                .panel
                .get(usize::try_from(slot).map_err(|_| 1)?)
                .ok_or(1)?
                .try_lock()
                .ok_or(3)?;
            if matches!(*slot, Slot::Retired) {
                return Err(4);
            }
            // A prior copy that timed out may still be using the slot's
            // exportable buffer. Reuse only after its completion is known.
            let previous = if let Slot::Ready { pending, .. } = &mut *slot {
                if let Some(rx) = pending.take() {
                    match rx.try_recv() {
                        Ok(true) => 0,
                        Ok(false) => 1,
                        Err(mpsc::TryRecvError::Empty) => {
                            *pending = Some(rx);
                            2
                        }
                        Err(mpsc::TryRecvError::Disconnected) => 1,
                    }
                } else {
                    0
                }
            } else {
                0
            };
            if previous == 1 {
                *slot = Slot::Retired;
                return Err(14);
            }
            if previous == 2 {
                return Err(3);
            }
            if decode::cpu_generation(&control.region, block) != Some(generation) {
                return Err(5);
            }

            // Resolve the same live plane-zero texture that an ordinary
            // PRESENT_SURFACE would show, never a guess based on dimensions.
            let decoder = control.decoder();
            let frame = decoder.panel_surface(id, w, h, row).ok_or(6)?;
            if frame.span.ok_or(7)?.0 != block {
                return Err(7);
            }
            if !frame.queued {
                return Err(8);
            }
            let texture = &frame.texture;
            if texture.width() != w
                || texture.height() != h
                || texture.depth() != 1
                || texture.array_length() != 1
                || texture.sample_count() != 1
                || texture.mipmap_level_count() != 1
                || texture.texture_type() != 2 // MTLTextureType2D
                || !matches!(texture.pixel_format(), 80 | 81)
            // BGRA8Unorm, sRGB
            {
                return Err(9);
            }
            if !control.presents.panel_ready(&frame.writers) {
                return Err(10);
            }
            if decoder
                .fill_presented(&control.device, id, generation)
                .map_err(|_| 11)?
                .is_some_and(|wait| !wait.done())
            {
                return Err(11);
            }
            let shown = control.presented.first().ok_or(2)?.hold(
                frame.texture,
                frame.view,
                frame.span,
                true,
            );
            drop(decoder);

            let needs_alloc = match &*slot {
                Slot::Empty => true,
                Slot::Ready { alloc_bytes, .. } => *alloc_bytes != bytes,
                Slot::Retired => return Err(4),
            };
            if needs_alloc {
                let queue = control.device.new_command_queue().ok_or(12)?;
                let buffer = control
                    .device
                    .new_exportable_buffer_of_length(ON, bytes, PRIVATE, None)
                    .map_err(|_| 12)?
                    .ok_or(12)?;
                let serial = SERIAL
                    .try_update(Ordering::Relaxed, Ordering::Relaxed, |n| n.checked_add(1))
                    .map_err(|_| 12)?;
                *slot = Slot::Ready {
                    queue,
                    buffer,
                    serial,
                    alloc_bytes: bytes,
                    pending: None,
                };
            }
            let outcome = {
                let Slot::Ready { queue, buffer, serial, .. } = &*slot else {
                    return Err(4);
                };
                let export = buffer.export_memory().map_err(|_| 13)?;
                if !export.dedicated
                    || export.length != bytes
                    || export.offset.checked_add(bytes).ok_or(13)? > export.allocation_size
                {
                    return Err(13);
                }
                match issue::<P>(queue, buffer, shown, w, h, row, bytes) {
                    Issue::Done => Outcome::Done(
                        export.fd,
                        export.allocation_size,
                        export.offset,
                        *serial,
                    ),
                    Issue::Timeout(rx) => Outcome::Timeout(rx),
                    Issue::Failed => Outcome::Failed,
                }
            };
            let (fd, allocation_size, offset, serial) = match outcome {
                Outcome::Done(fd, allocation_size, offset, serial) => {
                    (fd, allocation_size, offset, serial)
                }
                Outcome::Timeout(rx) => {
                    if let Slot::Ready { pending, .. } = &mut *slot {
                        *pending = Some(rx);
                    }
                    return Err(14);
                }
                Outcome::Failed => {
                    *slot = Slot::Retired;
                    return Err(14);
                }
            };
            if decode::cpu_generation(&control.region, block) != Some(generation) {
                return Err(5);
            }
            Ok((fd, allocation_size, offset, serial))
        })
    }
}

fn issue<P: Platform>(
    queue: &P::CommandQueue,
    buffer: &P::Buffer,
    shown: ShownTexture<P>,
    width: u64,
    height: u64,
    row: u64,
    bytes: u64,
) -> Issue {
    let Some(cb) = queue.command_buffer(ON).ok().flatten() else {
        return Issue::Failed;
    };
    let Some(blit) = cb.blit_encoder(ON).ok().flatten() else {
        return Issue::Failed;
    };
    let copy = BlitCmd::CopyTextureToBuffer {
        source_texture: &shown.texture,
        source_slice: 0,
        source_level: 0,
        source_origin: MtlOrigin::default(),
        source_size: MtlSize::new(width, height, 1),
        destination_buffer: buffer,
        destination_offset: 0,
        destination_bytes_per_row: row,
        destination_bytes_per_image: bytes,
    };
    if !matches!(blit.encode(ON, copy), Ok(v) if v.recorded())
        || !matches!(blit.encode(ON, BlitCmd::EndEncoding), Ok(v) if v.recorded())
    {
        return Issue::Failed;
    }
    // The runtime releases its exportable memory to the external queue at
    // completion. Keep the display hold alive even if the caller times out.
    let (tx, rx) = mpsc::sync_channel(1);
    if cb
        .add_completed_handler(
            ON,
            Box::new(move |info| {
                drop(shown);
                let _ = tx.send(info.status == CommandBufferStatus::COMPLETED);
            }),
        )
        .is_err()
        || cb.commit(ON).is_err()
    {
        return Issue::Failed;
    }
    match rx.recv_timeout(Duration::from_millis(350)) {
        Ok(true) => Issue::Done,
        Ok(false) | Err(mpsc::RecvTimeoutError::Disconnected) => Issue::Failed,
        Err(mpsc::RecvTimeoutError::Timeout) => Issue::Timeout(rx),
    }
}
