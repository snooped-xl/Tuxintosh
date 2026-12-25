//! The window on Android: the host's own `ANativeWindow`, which a display is drawn into through
//! a Vulkan swapchain over it.
//!
//! An Android process has no window system of its own to open a window through: the host owns
//! what a display is drawn into (a `Surface`'s window, or an `AImageReader`'s, whose images then
//! reach the host as `AHardwareBuffer`s), and gives it to the library before it makes the device
//! ([`set_native_window`], the C API's `rvg_android_set_native_window`). The library takes a
//! reference of its own to it (`ANativeWindow_acquire`). The first display's window to open
//! takes the window given ([`open`]), and lets its reference go once its swapchain and surface
//! are gone, at the window's end; a device made after that one needs a window given again. A
//! display's window that finds none given opens none: the host is told so once (`crate::told`),
//! and the display's presents are answered as a window's are, with nothing drawn.
//!
//! **The render thread.** One thread per window (`reims-vgpu.window`), started at the window's
//! opening. It waits until a draw is asked for ([`Surface::request_draw`]: a present shown, a
//! change of the scanout, the display's panel going off or on) and draws once for the asks that
//! came since its last draw, through a presenter the display's sink makes over the window
//! ([`FrameSink::presenter`](crate::FrameSink::presenter)), which makes the window's Vulkan
//! surface ([`VulkanTarget`]: `vkCreateAndroidSurfaceKHR`), as `crate::present` says: made at the
//! first draw, which the opening asks for, tried again after [`RETRY`] where no image came in
//! time, made again where one ends. Nothing else draws: no timer, and no refresh of a screen.
//! Every call into the `ANativeWindow` but the reads of its size is the Vulkan driver's, on this
//! thread: its buffers' dequeue at the take of an image and their queue at the present.
//!
//! **The size.** The drawable is the window's size in pixels as each draw reads it
//! (`ANativeWindow_getWidth` and `ANativeWindow_getHeight`), a pixel a point, and the image its
//! whole area until the guest sets a scanout, whose mode it then takes, aspect-fit
//! (`crate::geometry::layout`). The host's screens are one screen of the size the window had
//! when it was given, at [`REFRESH_HZ`] ([`host_screens`]).
//!
//! **What it does not do.** It takes no input, draws no cursor of the guest's and asks no
//! question: the host's own window does what it wants of those.
//!
//! This file is what the shared window code asks of an OS's side: the surface a render thread
//! draws on, the window's opening, changes and end, the host's screens and the clock.

use std::ffi::c_void;
use std::ptr::NonNull;
use std::sync::{Arc, Weak, mpsc};
use std::time::Duration;

use ash::vk;
use reims_vgpu_vulkan::core::platform::os::{Clock as _, MonoTime};
use reims_vgpu_vulkan::core::rt::spawn_named;
use reims_vgpu_vulkan::core::sync::{Condvar, Mutex};
use reims_vgpu_vulkan::exit_gate;
use reims_vgpu_vulkan::os::{OsClock, OsThreads};

use crate::geometry::{self, Insets};
use crate::handle::Window;
use crate::present::{Presenting, RETRY, VulkanTarget};
use crate::screens::HostScreen;
use crate::told;

/// The render thread's stack: 8 MiB, as the SDL windows' render threads have
/// (`native/sdl_thread/render.rs`): a presenter's first swapchain is made on it.
const STACK: usize = 8 << 20;

/// The rate the host's one screen runs at, in Hz ([`host_screens`]): the window names none.
const REFRESH_HZ: f64 = 60.0;

// The NDK's `ANativeWindow` calls (`android/native_window.h`), in `libnativewindow.so` from API
// level 26.
#[link(name = "nativewindow")]
unsafe extern "C" {
    /// Takes a reference to `window`.
    fn ANativeWindow_acquire(window: *mut c_void);
    /// Lets a reference to `window` go.
    fn ANativeWindow_release(window: *mut c_void);
    /// `window`'s width in pixels, or a negative number.
    fn ANativeWindow_getWidth(window: *mut c_void) -> i32;
    /// `window`'s height in pixels, or a negative number.
    fn ANativeWindow_getHeight(window: *mut c_void) -> i32;
}

/// The host's `ANativeWindow`, with a reference of the library's own, let go at its drop.
#[derive(Debug)]
struct NativeWindow(NonNull<c_void>);

// SAFETY: an `ANativeWindow` counts its references atomically and serializes its calls itself,
// so any thread may make them; the library's are the reads of its size and its release here,
// and the Vulkan driver's on the window's render thread.
unsafe impl Send for NativeWindow {}

impl NativeWindow {
    /// `window`, with a reference taken (`ANativeWindow_acquire`).
    ///
    /// # Safety
    ///
    /// `window` is a live `ANativeWindow`.
    unsafe fn acquire(window: NonNull<c_void>) -> NativeWindow {
        // SAFETY: the caller's.
        unsafe { ANativeWindow_acquire(window.as_ptr()) };
        NativeWindow(window)
    }

    /// Its size in pixels, width then height; 0 for a side the window does not answer.
    fn pixels(&self) -> (u32, u32) {
        // SAFETY: the window lives while this holds its reference.
        let (width, height) = unsafe {
            (
                ANativeWindow_getWidth(self.0.as_ptr()),
                ANativeWindow_getHeight(self.0.as_ptr()),
            )
        };
        (
            u32::try_from(width).unwrap_or(0),
            u32::try_from(height).unwrap_or(0),
        )
    }
}

impl Drop for NativeWindow {
    fn drop(&mut self) {
        // SAFETY: the reference this took at its make.
        unsafe { ANativeWindow_release(self.0.as_ptr()) };
    }
}

impl VulkanTarget for NativeWindow {
    /// A surface of the window (`vkCreateAndroidSurfaceKHR`, which `get_instance_proc_addr` looks
    /// up on `instance`): `None` where the instance has no such command (its loader lists no
    /// `VK_KHR_android_surface`) or makes none, which is logged.
    fn create_surface(
        &self,
        get_instance_proc_addr: vk::PFN_vkGetInstanceProcAddr,
        instance: vk::Instance,
    ) -> Option<vk::SurfaceKHR> {
        // SAFETY: a live instance's look-up of an instance command by its name.
        let found =
            unsafe { get_instance_proc_addr(instance, c"vkCreateAndroidSurfaceKHR".as_ptr()) };
        let Some(found) = found else {
            log::warn!(
                target: "reims_vgpu_window",
                "the instance has no vkCreateAndroidSurfaceKHR: the window has no Vulkan surface"
            );
            return None;
        };
        // SAFETY: the command the loader answers for the name, whose signature is
        // `vkCreateAndroidSurfaceKHR`'s.
        let create: vk::PFN_vkCreateAndroidSurfaceKHR = unsafe { std::mem::transmute(found) };
        let info = vk::AndroidSurfaceCreateInfoKHR::default().window(self.0.as_ptr());
        let mut surface = vk::SurfaceKHR::null();
        // SAFETY: a valid create info naming the host's live window, which outlives the surface:
        // the render thread lets its reference go after its presenter (`run`), on a live
        // instance.
        let made = unsafe { create(instance, &info, std::ptr::null(), &mut surface) };
        if made == vk::Result::SUCCESS {
            Some(surface)
        } else {
            log::warn!(
                target: "reims_vgpu_window",
                "vkCreateAndroidSurfaceKHR: {made}: the window has no Vulkan surface"
            );
            None
        }
    }
}

/// What the host gave the library ([`set_native_window`]).
struct Given {
    /// The window, until a display's window takes it at its opening ([`open`]).
    window: Option<NativeWindow>,
    /// Its size in pixels as it was given: the host's one screen's ([`host_screens`]).
    pixels: Option<(u32, u32)>,
    /// The display using the host's window, while its render thread lives.
    active: Weak<Window>,
}

/// The window the host gave last, and its size.
static GIVEN: Mutex<Given> = Mutex::new(Given {
    window: None,
    pixels: None,
    active: Weak::new(),
});

/// The host gives `window`, its `ANativeWindow`, for the window of the next display that opens
/// one (the module doc): the library takes a reference of its own to it, and lets go of the one
/// it took to a window given before that no display took. Null gives none, and takes back one
/// given before that no display took.
///
/// # Safety
///
/// `window` is null or a live `ANativeWindow`.
pub unsafe fn set_native_window(window: *mut c_void) {
    // SAFETY: the caller's.
    let window = NonNull::new(window).map(|window| unsafe { NativeWindow::acquire(window) });
    let pixels = window.as_ref().map(NativeWindow::pixels);
    let mut given = GIVEN.lock();
    given.pixels = pixels;
    let before = std::mem::replace(&mut given.window, window);
    drop(given);
    // The release of one no display took, with the lock let go of.
    drop(before);
}

/// Switches the active display to a fresh window and waits for the old Vulkan surface
/// and swapchain to be destroyed. Returns false if the display cannot take it.
///
/// # Safety
///
/// `window` is a live `ANativeWindow`. Call from a host thread outside the renderer.
pub unsafe fn replace_native_window(window: *mut c_void) -> bool {
    let Some(native) = NonNull::new(window) else {
        return false;
    };
    let Some(active) = GIVEN.lock().active.upgrade() else {
        return false;
    };
    let (done, retired) = mpsc::channel();
    let surface = active.surface();
    {
        let mut state = surface.state.lock();
        if state.closed || state.replacement.is_some() {
            return false;
        }
        // SAFETY: the caller's window is live.
        state.replacement = Some(Replacement {
            native: unsafe { NativeWindow::acquire(native) },
            done,
        });
    }
    surface.wake.notify_all();
    retired.recv().is_ok()
}

#[derive(Debug)]
struct Replacement {
    native: NativeWindow,
    done: mpsc::Sender<()>,
}

enum Work {
    Draw,
    Replace(Replacement),
}

/// What the render thread draws with, shared with the window.
#[derive(Debug, Default)]
pub(crate) struct Surface {
    state: Mutex<SurfaceState>,
    wake: Condvar,
}

/// The surface's state.
#[derive(Debug, Default)]
struct SurfaceState {
    /// Something new to show, which no draw took yet.
    dirty: bool,
    /// The window has ended: the render thread ends.
    closed: bool,
    replacement: Option<Replacement>,
}

impl Surface {
    /// A surface with nothing to draw.
    pub(crate) fn new() -> Surface {
        Surface::default()
    }

    /// Changes the state with `f` and wakes the render thread.
    fn update(&self, f: impl FnOnce(&mut SurfaceState)) {
        f(&mut self.state.lock());
        self.wake.notify_all();
    }

    /// A new frame, or a change of what the display shows: it is drawn.
    pub(crate) fn request_draw(&self) {
        self.update(|s| s.dirty = true);
    }

    /// A change of the guest's cursor: the window draws none (the module doc).
    pub(crate) fn request_cursor_draw(&self) {}

    /// The refresh of the window's screen: no draw is paced by it (the module doc).
    pub(crate) fn set_refresh(&self, _refresh: Duration) {}

    /// The window's end: the render thread ends.
    pub(crate) fn close(&self) {
        self.update(|s| {
            s.closed = true;
            s.replacement = None;
        });
    }

    /// Waits for the next draw: whether there is one, false at the window's end. `retry` asks
    /// for the last draw again after [`RETRY`], or as soon as a newer one is asked for.
    fn next(&self, retry: bool) -> Option<Work> {
        let mut state = self.state.lock();
        if retry && !state.closed && !state.dirty && state.replacement.is_none() {
            self.wake.wait_for(&mut state, RETRY);
            state.dirty = true;
        }
        loop {
            if state.closed {
                return None;
            }
            if let Some(next) = state.replacement.take() {
                state.dirty = true;
                return Some(Work::Replace(next));
            }
            if std::mem::take(&mut state.dirty) {
                return Some(Work::Draw);
            }
            self.wake.wait(&mut state);
        }
    }
}

/// Starts `window`'s render thread over the `ANativeWindow` the host gave, which it takes, and
/// asks for its first draw, which makes its swapchain; where the host gave none, or a display's
/// window took it already, opens no window and tells the host so.
pub(crate) fn open(window: &Arc<Window>) {
    let mut given = GIVEN.lock();
    let Some(native) = given.window.take() else {
        told::none(
            "the host gave no ANativeWindow for the display's window \
             (rvg_android_set_native_window), or another display's window took it",
        );
        return;
    };
    given.active = Arc::downgrade(window);
    drop(given);
    window.surface().request_draw();
    let window = Arc::clone(window);
    spawn_named(
        &OsThreads::new(),
        "reims-vgpu.window",
        STACK,
        Box::new(()),
        move || run(&window, native),
    );
}

/// The render thread's body: draws into `native` until the window's end, then lets its
/// presenter go, and with it the swapchain and the surface, and only then its reference to
/// `native`, so the surface always goes before the window under it.
fn run(window: &Window, mut native: NativeWindow) {
    let surface = window.surface();
    let mut presenting = Presenting::new(window.port());
    let mut retry = false;
    while let Some(work) = surface.next(retry) {
        retry = false;
        // A frame is a step of the exit gate's: the process's exit waits for the frame in
        // progress, and the next one parks the thread for good.
        let Some(_step) = exit_gate::step() else {
            exit_gate::stay()
        };
        if let Work::Replace(next) = work {
            // The host can delete the old reader once the last producer has gone.
            drop(presenting);
            drop(std::mem::replace(&mut native, next.native));
            presenting = Presenting::new(window.port());
            let _ = next.done.send(());
            continue;
        }
        if presenting.needs_presenter() {
            // The sink is copied out of the window's lock: none is held while it answers.
            let Some(sink) = window.sink() else {
                continue;
            };
            presenting.make(|| sink.presenter(&native), || None);
        }
        let (width, height) = native.pixels();
        let layout = geometry::layout(
            (f64::from(width), f64::from(height)),
            1.0,
            Insets::default(),
            window.mode(),
        );
        retry = presenting.draw(
            layout.drawable,
            layout.screen_scale,
            layout.pixels,
            None,
            None,
        );
        if presenting.shown() {
            window.set_shown();
        }
    }
    drop(presenting);
    drop(native);
}

/// The guest of window `id` set a mode: the window keeps its size, and its next draw, which the
/// scanout's change asks for, lays the image out for the mode.
pub(crate) fn guest_mode_changed(_id: u64) {}

/// The guest's cursor changed: the window shows none.
pub(crate) fn cursor_changed(_id: u64) {}

/// A drag ended over window `id`: the window has no pointer.
pub(crate) fn pointer_dropped(_id: u64, _at: (u16, u16), _mode: (u16, u16)) {}

/// The close of window `id`: its render thread ends by itself ([`Surface::close`]), and there is
/// nothing else of it.
pub(crate) fn close(_id: u64) {}

/// Now, on the monotonic clock the library's platform reads (`OsClock`).
pub(crate) fn now() -> MonoTime {
    OsClock::new().now_mono()
}

/// The host's screens: one of the size the window the host gave last had when it was given, a
/// pixel a point, at [`REFRESH_HZ`]; none where the host gave no window.
pub(crate) fn host_screens() -> Vec<HostScreen> {
    let pixels = GIVEN.lock().pixels;
    pixels
        .map(|pixels| HostScreen {
            id: 0,
            pixels,
            scale: 1.0,
            refresh_hz: REFRESH_HZ,
            rates_hz: vec![REFRESH_HZ],
        })
        .into_iter()
        .collect()
}
