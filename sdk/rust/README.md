# Rust native mod SDK

The Rust SDK exposes the same strict C ABI as the C++ SDK. Mods depend only on
this crate; the host owns dynamic loading, operating-system calls, memory
lifetimes and client graphics objects behind opaque pointers.

The workspace contains two crates:

- `plusmc`: safe wrappers for server plugins and client mods, ABI layouts and
  the `export_server_mod!` / `export_client_mod!` entry macros.
- `plusmc-macros`: the `#[on_tick]`, `#[on_event(...)]`, `#[command(...)]`,
  `#[server_mod]` and `#[client_mod]` attributes.

The client ABI is included directly from `sdk/abi/client_abi.rs`, the same
source that generates the C++ header `sdk/include/plusmc/generated/client_abi.h`.
Server layouts mirror the frozen `src/pluginapi/plugin.h` ABI 1 header and are
checked by `cargo test` and by `tests/rust_sdk_test.py` against a C++ oracle.

## Build and test

```sh
cargo test --offline --manifest-path sdk/rust/Cargo.toml --workspace
cargo build --offline --release --manifest-path examples/rust-greeter/Cargo.toml
cargo build --offline --release --manifest-path examples/client-rust/Cargo.toml
python3 tests/rust_sdk_test.py build-fresh/src/plusmc .
```

The last command checks ABI layouts against the C/C++ headers, runs the Rust
tests, scans mod-facing sources for OS loader/header dependencies, validates the
client descriptor, and loads `examples/rust-greeter` in a live server. It then
runs `/rustgreet`, checks join/tick/schedule logs and verifies clean shutdown.

## Writing a server plugin

```rust
use plusmc::prelude::*;
use plusmc::server::{Command, Context, Event};

struct Example { ticks: u64 }

#[plusmc::server_mod]
impl Example {
  fn new(ctx: &Context) -> Result<Self, String> {
    ctx.info("example loaded");
    Ok(Self { ticks: 0 })
  }

  fn enable(&mut self, ctx: &Context) {
    let _ = ctx.schedule(1, 20, |ctx| ctx.info("heartbeat"));
  }

  #[command("hello", "/hello")]
  fn hello(&mut self, _ctx: &Context, command: &mut Command) {
    command.reply("hello from Rust");
  }

  #[on_event(PMC_EVENT_PLAYER_JOIN)]
  fn join(&mut self, ctx: &Context, event: &mut Event) {
    ctx.info(&format!("join: {}", event.player()));
  }

  #[on_tick]
  fn tick(&mut self, _ctx: &Context) {
    self.ticks += 1;
  }
}

plusmc::export_server_mod!(Example, "example", "1.0.0", "+MC", "Example plugin");
```

`new` returns `Result<Self, String>`; a non-zero failure refuses the load and
rolls back registrations. Optional `enable`, `disable` and `unload` methods are
forwarded by the macro. `#[on_event(...)]` takes any `PMC_EVENT_*` constant
(with or without a module path). `#[command("name", "/usage")]` and
`#[command(name = "name", usage = "/usage")]` are both accepted. Callback
panics are caught, logged and never unwind through the C ABI.

The plugin manifest is `+mc-plugin.toml` with `name`, `version`, `api = 1`,
`library = "<module stem>"` and `entry = "pmc_plugin_entry"`.

## Writing a client mod

A client mod uses `#[plusmc::client_mod]`, `#[on_tick]` for client ticks and
`#[on_event(PMC_CLIENT_EVENT_WORLD_FRAME)]` or `PMC_CLIENT_EVENT_MENU_FRAME`
for drawing. `Event::frame()` returns an opaque `Frame` whose `width()`,
`height()`, `rect(...)` and `text(...)` methods call the host's software
surface. Frame handles are valid only during the callback.

```rust
use plusmc::client::{Context, Event};
use plusmc::prelude::*;

struct Hud;
#[plusmc::client_mod]
impl Hud {
  fn new(_ctx: &Context) -> Result<Self, String> { Ok(Self) }
  #[on_event(PMC_CLIENT_EVENT_WORLD_FRAME)]
  fn draw(&mut self, _ctx: &Context, event: &mut Event) {
    if let Some(frame) = event.frame() {
      frame.rect(12, 12, 24, 24, 0xFFFF00FF);
      frame.text(40, 16, "hello", 0xFFFFFFFF);
    }
  }
}
plusmc::export_client_mod!(Hud, "hud", "1.0.0", "+MC", "Example client mod");
```

The client manifest is `+mc-client.toml` with `name`, `version`, `api = 1`,
`kind = "client"`, `library = "<module stem>"` and
`entry = "pmc_client_mod_entry"`.

## Safe ABI rules

- Host tables are copied only up to the advertised `struct_size`, and only
  complete pointer fields are copied. Appended fields missing on an older host
  stay null/`None` and return a clean error.
- Registered callback slots stay alive until unload; the runtime keeps refused
  load state alive until the host drains callbacks.
- Event and command strings from the host are copied or borrowed only for the
  callback. Client frame handles are never stored as live objects.
- Panics in load, enable, callbacks and tasks are caught and logged. A panicking
  enable deactivates callbacks so the host's `void` enable hook cannot leave a
  half-active module.

The SDK compiles as a shared library on Windows (`.dll`), macOS (`.dylib`) and
Linux (`.so`) with the same source and no conditional platform imports.
