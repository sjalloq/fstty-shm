//! Declarations of the C shim in `native/shim.h`.

use std::ffi::{c_char, c_int, c_void};

pub const OK: c_int = 0;
pub const E_NOT_FOUND: c_int = -2;
pub const E_LIBRARY: c_int = -3;
pub const E_BUSY: c_int = -4;
pub const E_NOT_SCOPE: c_int = -5;
pub const E_UNSUPPORTED: c_int = -6;

pub const ENC_BITS: i32 = 1;
pub const ENC_REAL: i32 = 2;
pub const ENC_STRING: i32 = 3;
pub const ENC_EVENT: i32 = 4;
pub const ENC_TOO_WIDE: i32 = 5;
pub const ENC_NO_WIDTH: i32 = 6;

pub const EVENT_ENTER: c_int = 0;
pub const EVENT_VAR: c_int = 1;
pub const EVENT_LEAVE: c_int = 2;
pub const WALK_CONTINUE: c_int = 0;
pub const WALK_SKIP: c_int = 1;
pub const WALK_STOP: c_int = 2;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct ShmVar {
    pub handle: u64,
    pub encoding: i32,
    pub width: u32,
    pub has_range: i32,
    pub msb: i64,
    pub lsb: i64,
    pub type_kind: i32,
}

// Must match the `_Static_assert` on `shm_var` in shim.h.
const _: () = assert!(std::mem::size_of::<ShmVar>() == 48);

#[repr(C)]
pub struct ShmCursor {
    _private: [u8; 0],
}

pub type WalkFn =
    unsafe extern "C" fn(ctx: *mut c_void, event: c_int, name: *const c_char, handle: u64) -> c_int;

unsafe extern "C" {
    pub fn shm_open(path: *const c_char, err: *mut c_char, cap: usize) -> c_int;
    pub fn shm_close(err: *mut c_char, cap: usize) -> c_int;
    pub fn shm_meta(
        first: *mut u64,
        last: *mut u64,
        exponent: *mut i32,
        err: *mut c_char,
        cap: usize,
    ) -> c_int;
    pub fn shm_walk(
        components: *const *const c_char,
        count: usize,
        f: WalkFn,
        ctx: *mut c_void,
        failed_at: *mut usize,
        err: *mut c_char,
        cap: usize,
    ) -> c_int;
    pub fn shm_describe(handle: u64, out: *mut ShmVar, err: *mut c_char, cap: usize) -> c_int;
    pub fn shm_members(
        handle: u64,
        f: WalkFn,
        ctx: *mut c_void,
        err: *mut c_char,
        cap: usize,
    ) -> c_int;
    pub fn shm_identity(handle: u64, key: *mut u64, err: *mut c_char, cap: usize) -> c_int;
    pub fn shm_cursor_open(
        var: *const ShmVar,
        from: u64,
        to: u64,
        out: *mut *mut ShmCursor,
        err: *mut c_char,
        cap: usize,
    ) -> c_int;
    pub fn shm_cursor_read(
        cursor: *mut ShmCursor,
        ticks: *mut u64,
        values: *mut c_void,
        max: usize,
        count: *mut usize,
        done: *mut c_int,
        err: *mut c_char,
        cap: usize,
    ) -> c_int;
    pub fn shm_cursor_close(cursor: *mut ShmCursor, err: *mut c_char, cap: usize) -> c_int;
}
