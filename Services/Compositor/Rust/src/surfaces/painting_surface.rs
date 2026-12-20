/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! A surface the Compositor paints into, which the core and the C++ around it share by reference counting: a pointer to
//! a `Gfx::PaintingSurface` is the `PaintingSurface` of an `Rc`. The raster data of the surface is C++, and the surface
//! owns it. Only the Compositor's main thread may retain, release or read a surface.

use crate::surfaces::canvas_state::{Edges, round_to_int};
use libgfx_rust::{FloatPoint, FloatSize, IntRect, IntSize};
use std::cell::Cell;
use std::ffi::c_void;
use std::ptr::NonNull;
use std::rc::Rc;

#[repr(u8)]
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum PixelRange {
    Standard,
    Extended,
}

/// What is drawn into a surface starts with: a scale and then a translation, and a clip in pixels of the surface.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct TargetState {
    pub scale_x: f32,
    pub scale_y: f32,
    pub translate_x: f32,
    pub translate_y: f32,
    pub device_clip: IntRect,
}

impl TargetState {
    pub fn new(size: IntSize) -> Self {
        Self {
            scale_x: 1.0,
            scale_y: 1.0,
            translate_x: 0.0,
            translate_y: 0.0,
            device_clip: IntRect::new(0, 0, size.width, size.height),
        }
    }

    /// What is drawn next is scaled and then translated, before what the state already does to it.
    pub fn transformed(mut self, scale: FloatSize, translation: FloatPoint) -> Self {
        self.translate_x += self.scale_x * translation.x;
        self.translate_y += self.scale_y * translation.y;
        self.scale_x *= scale.width;
        self.scale_y *= scale.height;
        self
    }

    pub fn translated(self, x: f32, y: f32) -> Self {
        self.transformed(
            FloatSize {
                width: 1.0,
                height: 1.0,
            },
            FloatPoint { x, y },
        )
    }

    /// Cuts the clip to `rect`, which the scale and the translation of the state map into pixels of the surface. Its
    /// edges then go to the nearest whole pixels, as those of a clip without antialiasing do.
    pub fn clipped(mut self, rect: IntRect) -> Self {
        if self.scale_x == 1.0 && self.scale_y == 1.0 && self.translate_x == 0.0 && self.translate_y == 0.0 {
            self.device_clip = self.device_clip.intersected(rect);
            return self;
        }
        if rect.is_empty() {
            self.device_clip = IntRect::default();
            return self;
        }
        let x = |edge: i32| round_to_int(self.scale_x * edge as f32 + self.translate_x);
        let y = |edge: i32| round_to_int(self.scale_y * edge as f32 + self.translate_y);
        let [left, right] = [x(rect.x), x(rect.x.saturating_add(rect.width))];
        let [top, bottom] = [y(rect.y), y(rect.y.saturating_add(rect.height))];
        self.device_clip = Edges::of(self.device_clip)
            .intersected(Edges {
                left: left.min(right),
                right: left.max(right),
                top: top.min(bottom),
                bottom: top.max(bottom),
            })
            .to_int_rect();
        self
    }
}

pub struct PaintingSurface {
    size: IntSize,
    pixel_range: PixelRange,
    gpu_backend_context: *const c_void,
    raster_data: NonNull<c_void>,
    destroy_raster_data: unsafe extern "C" fn(*mut c_void),
    target_state: Cell<TargetState>,
}

impl PaintingSurface {
    /// What a painting, a clear or a draw into the surface starts with now.
    pub fn target_state(&self) -> TargetState {
        self.target_state.get()
    }

    /// Has what `run` draws into the surface start with `state`.
    pub fn with_target_state<T>(&self, state: TargetState, run: impl FnOnce() -> T) -> T {
        let previous = self.target_state.replace(state);
        let _restore = ak::ScopeGuard::new(|| self.target_state.set(previous));
        run()
    }

    pub fn size(&self) -> IntSize {
        self.size
    }

    pub fn pixel_range(&self) -> PixelRange {
        self.pixel_range
    }

    pub fn shares_backend_with(&self, other: &PaintingSurface) -> bool {
        self.gpu_backend_context == other.gpu_backend_context
    }

    /// Null for a surface in memory.
    pub fn gpu_backend_context(&self) -> *const c_void {
        self.gpu_backend_context
    }

    pub fn as_ffi(self: &Rc<Self>) -> *const PaintingSurface {
        Rc::as_ptr(self)
    }

    /// # Safety
    ///
    /// `surface` must be a live surface, which then has one more owner.
    pub unsafe fn retained_from_ffi(surface: *const PaintingSurface) -> Rc<PaintingSurface> {
        assert!(!surface.is_null(), "the C++ side passes a surface");
        // SAFETY: The caller passes the PaintingSurface of a live Rc.
        unsafe {
            Rc::increment_strong_count(surface);
            Rc::from_raw(surface)
        }
    }

    /// # Safety
    ///
    /// `surface` must be a surface whose one reference the caller hands over, or null.
    pub unsafe fn adopted_from_ffi(surface: *const PaintingSurface) -> Option<Rc<PaintingSurface>> {
        if surface.is_null() {
            return None;
        }
        // SAFETY: The caller hands over one reference to the PaintingSurface of a live Rc.
        Some(unsafe { Rc::from_raw(surface) })
    }

    pub fn into_ffi(surface: Rc<PaintingSurface>) -> *const PaintingSurface {
        Rc::into_raw(surface)
    }
}

impl Drop for PaintingSurface {
    fn drop(&mut self) {
        // SAFETY: The surface owns its raster data, which nothing uses once the last reference is gone.
        unsafe { (self.destroy_raster_data)(self.raster_data.as_ptr()) };
    }
}

/// A new surface whose one reference the caller owns and gives up with `compositor_painting_surface_release()`. It
/// takes over the raster data, which it destroys with `destroy_raster_data` once the last reference is gone. A GPU
/// surface names the backend context it renders with, which surfaces that can be drawn into each other share.
///
/// # Safety
///
/// `raster_data` must be a live raster data that `destroy_raster_data` destroys.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn compositor_painting_surface_create(
    size: IntSize,
    gpu_backend_context: *const c_void,
    pixel_range: PixelRange,
    raster_data: *mut c_void,
    destroy_raster_data: unsafe extern "C" fn(*mut c_void),
) -> *const PaintingSurface {
    let raster_data = NonNull::new(raster_data).expect("the C++ side passes the raster data of the surface");
    PaintingSurface::into_ffi(Rc::new(PaintingSurface {
        size,
        pixel_range,
        gpu_backend_context,
        raster_data,
        destroy_raster_data,
        target_state: Cell::new(TargetState::new(size)),
    }))
}

/// # Safety
///
/// `surface` must be a live surface.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn compositor_painting_surface_retain(surface: *const PaintingSurface) {
    assert!(!surface.is_null(), "the C++ side passes a surface");
    // SAFETY: The caller passes the PaintingSurface of a live Rc.
    unsafe { Rc::increment_strong_count(surface) };
}

/// # Safety
///
/// `surface` must be a live surface of which the caller owns a reference.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn compositor_painting_surface_release(surface: *const PaintingSurface) {
    assert!(!surface.is_null(), "the C++ side passes a surface");
    // SAFETY: The caller gives up one of its references to the PaintingSurface of a live Rc.
    unsafe { Rc::decrement_strong_count(surface) };
}

#[unsafe(no_mangle)]
pub extern "C" fn compositor_painting_surface_raster_data(surface: &PaintingSurface) -> *mut c_void {
    surface.raster_data.as_ptr()
}

/// NB: A C++ function returns Gfx::IntSize in memory rather than in a register on Windows, so the size is written.
#[unsafe(no_mangle)]
pub extern "C" fn compositor_painting_surface_size(surface: &PaintingSurface, size: &mut IntSize) {
    *size = surface.size;
}

#[cfg(test)]
pub mod testing {
    use super::*;
    use std::cell::Cell;

    thread_local! {
        pub static DESTROYED_SKIA_SURFACES: Cell<usize> = const { Cell::new(0) };
    }

    unsafe extern "C" fn count_destroyed_raster_data(_: *mut c_void) {
        DESTROYED_SKIA_SURFACES.with(|count| count.set(count.get() + 1));
    }

    pub fn surface_for_testing(size: IntSize, gpu_backend_context: usize) -> Rc<PaintingSurface> {
        // SAFETY: The raster data is a dangling pointer that only the counting destroy function sees.
        let surface = unsafe {
            compositor_painting_surface_create(
                size,
                gpu_backend_context as *const c_void,
                PixelRange::Standard,
                NonNull::<u8>::dangling().as_ptr().cast(),
                count_destroyed_raster_data,
            )
        };
        // SAFETY: The surface was just made with one reference, which this takes over.
        unsafe { PaintingSurface::adopted_from_ffi(surface) }.expect("a new surface")
    }
}

#[cfg(test)]
mod tests {
    use super::testing::*;
    use super::*;

    #[test]
    fn raster_data_is_destroyed_with_the_last_reference_from_either_side() {
        let before = DESTROYED_SKIA_SURFACES.with(|count| count.get());
        let surface = surface_for_testing(IntSize { width: 4, height: 3 }, 0);
        let pointer = surface.as_ffi();
        // SAFETY: The surface is live, and the reference taken here is given up below.
        unsafe { compositor_painting_surface_retain(pointer) };
        drop(surface);
        assert_eq!(DESTROYED_SKIA_SURFACES.with(|count| count.get()), before);
        // SAFETY: The reference taken above is given up.
        unsafe { compositor_painting_surface_release(pointer) };
        assert_eq!(DESTROYED_SKIA_SURFACES.with(|count| count.get()), before + 1);
    }

    #[test]
    fn surfaces_share_a_backend_by_its_context() {
        let size = IntSize { width: 1, height: 1 };
        let gpu = surface_for_testing(size, 0x10);
        let same_gpu = surface_for_testing(size, 0x10);
        let cpu = surface_for_testing(size, 0);
        assert!(gpu.shares_backend_with(&same_gpu));
        assert!(!gpu.shares_backend_with(&cpu));
    }
}
