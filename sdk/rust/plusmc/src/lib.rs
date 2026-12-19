//! Safe Rust SDK for +MC native server plugins and client mods.
//!
//! Mod-facing code uses this crate only. It never imports operating-system
//! headers or looks up dynamic loader symbols; the host owns module loading,
//! memory lifetimes and graphics objects behind opaque C ABI handles.
//!
//! The client ABI is defined once in `sdk/abi/client_abi.rs` and included
//! directly so Rust and the generated C++ header cannot drift. The server ABI
//! mirrors the frozen ABI 1 header `src/pluginapi/plugin.h`.
#![allow(non_camel_case_types)]
#![allow(non_snake_case)]
#![allow(clippy::missing_safety_doc)]

#[path = "../../../abi/client_abi.rs"]
pub mod client_abi;
pub mod server_abi;

// Raw ABI definitions under one module for constants used in attributes.
pub mod abi {
  pub use crate::client_abi::*;
  pub use crate::server_abi::*;
}

pub mod client;
pub mod server;

pub use plusmc_macros::{client_mod, command, on_event, on_tick, server_mod};

/// Types and constants used by mod code and by generated macro expansions.
pub mod prelude {
  pub use crate::abi::*;
  pub use crate::{client_mod, command, on_event, on_tick, server_mod};
  pub use crate::{export_client_mod, export_server_mod};
}
