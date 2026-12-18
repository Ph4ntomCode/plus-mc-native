// +MC client mod ABI, version 1.
//
// This file is the single source of truth for the client mod boundary. The C++
// header `sdk/include/plusmc/generated/client_abi.h` is generated from these
// declarations by `plusmc-mod sync-headers` (and automatically by every
// `plusmc-mod build`). Keep every declaration on one line so the generator can
// read the file without depending on a Rust compiler.

use core::ffi::{c_char, c_void};

pub const PMC_CLIENT_ABI_VERSION: u32 = 1;
pub const PMC_CLIENT_MANIFEST_API: u32 = 1;

pub const PMC_CLIENT_LOG_DEBUG: u32 = 0;
pub const PMC_CLIENT_LOG_INFO: u32 = 1;
pub const PMC_CLIENT_LOG_WARN: u32 = 2;
pub const PMC_CLIENT_LOG_ERROR: u32 = 3;

pub const PMC_CLIENT_EVENT_TICK: u32 = 1;
pub const PMC_CLIENT_EVENT_WORLD_FRAME: u32 = 2;
pub const PMC_CLIENT_EVENT_MENU_FRAME: u32 = 3;
pub const PMC_CLIENT_EVENT_SERVER_JOIN: u32 = 4;
pub const PMC_CLIENT_EVENT_SERVER_LEAVE: u32 = 5;

// Opaque handle. Mods never see the layout of a host object.
#[repr(C)]
pub struct pmc_client_frame {
    _private: [u8; 0],
}

// Callback types. Every pointer is borrowed for the duration of the call.
pub type pmc_client_event_fn = Option<unsafe extern "C" fn(mod_data: *mut c_void, event: *mut pmc_client_event)>;
pub type pmc_client_task_fn = Option<unsafe extern "C" fn(mod_data: *mut c_void)>;
pub type pmc_client_log_fn = Option<unsafe extern "C" fn(host: *mut c_void, level: i32, message: *const c_char)>;
pub type pmc_client_on_fn = Option<unsafe extern "C" fn(host: *mut c_void, event_type: u32, function: pmc_client_event_fn, mod_data: *mut c_void) -> i32>;
pub type pmc_client_schedule_fn = Option<unsafe extern "C" fn(host: *mut c_void, delay: u32, repeat: u32, function: pmc_client_task_fn, mod_data: *mut c_void) -> u64>;
pub type pmc_client_cancel_fn = Option<unsafe extern "C" fn(host: *mut c_void, task_id: u64) -> i32>;
pub type pmc_client_tick_count_fn = Option<unsafe extern "C" fn(host: *mut c_void) -> u64>;
pub type pmc_client_version_fn = Option<unsafe extern "C" fn(host: *mut c_void) -> *const c_char>;
pub type pmc_client_frame_size_fn = Option<unsafe extern "C" fn(frame: *mut pmc_client_frame) -> i32>;
pub type pmc_client_frame_rect_fn = Option<unsafe extern "C" fn(frame: *mut pmc_client_frame, x: i32, y: i32, width: i32, height: i32, argb: u32)>;
pub type pmc_client_frame_text_fn = Option<unsafe extern "C" fn(frame: *mut pmc_client_frame, x: i32, y: i32, utf8: *const c_char, argb: u32)>;
pub type pmc_client_load_fn = Option<unsafe extern "C" fn(api: *const pmc_client_api, mod_data: *mut *mut c_void) -> i32>;
pub type pmc_client_lifecycle_fn = Option<unsafe extern "C" fn(mod_data: *mut c_void)>;

// One client event. `frame` is non-null only for the two frame events and is
// valid only during that callback. `player` is the local player name, or an
// empty string before a server join.
#[repr(C)]
pub struct pmc_client_event {
    pub struct_size: u32,
    pub event_type: u32,
    pub tick: u64,
    pub player: *const c_char,
    pub frame: *mut pmc_client_frame,
}

// The host table copied into each module during on_load. Callers must check
// `struct_size` before using appended fields; appended fields stay null on an
// older host.
#[repr(C)]
pub struct pmc_client_api {
    pub struct_size: u32,
    pub abi_version: u32,
    pub host: *mut c_void,
    pub log: pmc_client_log_fn,
    pub on: pmc_client_on_fn,
    pub schedule: pmc_client_schedule_fn,
    pub cancel: pmc_client_cancel_fn,
    pub tick_count: pmc_client_tick_count_fn,
    pub client_version: pmc_client_version_fn,
    pub frame_width: pmc_client_frame_size_fn,
    pub frame_height: pmc_client_frame_size_fn,
    pub frame_rect: pmc_client_frame_rect_fn,
    pub frame_text: pmc_client_frame_text_fn,
}

// What a module exports as `pmc_client_mod_entry`.
#[repr(C)]
pub struct pmc_client_module {
    pub struct_size: u32,
    pub abi_version: u32,
    pub name: *const c_char,
    pub version: *const c_char,
    pub on_load: pmc_client_load_fn,
    pub on_enable: pmc_client_lifecycle_fn,
    pub on_disable: pmc_client_lifecycle_fn,
    pub on_unload: pmc_client_lifecycle_fn,
}
