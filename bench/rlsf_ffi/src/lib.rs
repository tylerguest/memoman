// SPDX-License-Identifier: MIT
//! C entry points for benchmarking rlsf from bench/stress.c.
//!
//! Uses the configuration of rlsf's own benchmark (`Tlsf<'_, u16, u16, 12, 16>`):
//! 12 first-level and 16 second-level classes, 16-bit bitmaps.
#![no_std]

use core::{alloc::Layout, ffi::c_void, ptr, ptr::NonNull};
use rlsf::Tlsf;

#[cfg(feature = "large-pool")]
type BenchTlsf = Tlsf<'static, u32, u16, 20, 16>;
#[cfg(not(feature = "large-pool"))]
type BenchTlsf = Tlsf<'static, u16, u16, 12, 16>;

static mut TLSF: BenchTlsf = BenchTlsf::new();

#[no_mangle]
pub extern "C" fn rlsf_bench_control_size() -> usize {
    core::mem::size_of::<BenchTlsf>()
}

/// # Safety
/// `arena` must be valid for `len` bytes and unused by anything else until the
/// next `rlsf_bench_init`.
#[no_mangle]
pub unsafe extern "C" fn rlsf_bench_init(arena: *mut u8, len: usize) -> *mut c_void {
    let tlsf = &mut *ptr::addr_of_mut!(TLSF);
    *tlsf = BenchTlsf::new();
    let block = ptr::slice_from_raw_parts_mut(arena, len);
    let Some(block) = NonNull::new(block) else { return ptr::null_mut(); };
    if tlsf.insert_free_block_ptr(block).is_none() { return ptr::null_mut(); }
    (tlsf as *mut BenchTlsf).cast()
}

/// # Safety
/// `state` must come from `rlsf_bench_init`.
#[no_mangle]
pub unsafe extern "C" fn rlsf_bench_alloc(state: *mut c_void, size: usize, align: usize) -> *mut c_void {
    let tlsf = &mut *state.cast::<BenchTlsf>();
    match Layout::from_size_align(size, align) {
        Ok(layout) => tlsf.allocate(layout).map_or(ptr::null_mut(), |p| p.as_ptr().cast()),
        Err(_) => ptr::null_mut(),
    }
}

/// # Safety
/// `ptr` must come from `rlsf_bench_alloc` on the same state with the same `align`.
#[no_mangle]
pub unsafe extern "C" fn rlsf_bench_free(state: *mut c_void, ptr: *mut c_void, align: usize) {
    if let Some(p) = NonNull::new(ptr.cast::<u8>()) {
        (*state.cast::<BenchTlsf>()).deallocate(p, align);
    }
}

#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    loop {}
}
