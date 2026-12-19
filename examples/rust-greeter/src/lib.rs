use plusmc::prelude::*;
use plusmc::server::{Command, Context, Event};

struct RustGreeter {
  ticks: u64,
}

#[plusmc::server_mod]
impl RustGreeter {
  fn new(ctx: &Context) -> Result<Self, String> {
    ctx.info("rust-greeter loaded");
    Ok(Self { ticks: 0 })
  }

  fn enable(&mut self, ctx: &Context) {
    ctx.info("rust-greeter enabled");
    let _ = ctx.schedule(1, 20, |ctx| {
      ctx.info(&format!("rust-greeter heartbeat at tick {}", ctx.tick_count()));
    });
  }

  fn disable(&mut self, ctx: &Context) {
    ctx.info("rust-greeter disabled");
  }

  fn unload(&mut self, ctx: &Context) {
    ctx.info("rust-greeter unloaded");
  }

  #[command("rustgreet", "/rustgreet")]
  fn rustgreet(&mut self, ctx: &Context, command: &mut Command) {
    let player = if command.player().is_empty() {
      "console"
    } else {
      command.player()
    };
    ctx.info(&format!("rust-greeter command from {player}"));
    command.reply(&format!("Hello from Rust, {player}!"));
  }

  #[on_event(PMC_EVENT_PLAYER_JOIN)]
  fn join(&mut self, ctx: &Context, event: &mut Event) {
    ctx.info(&format!("rust-greeter join: {}", event.player()));
  }

  #[on_tick]
  fn tick(&mut self, ctx: &Context) {
    self.ticks += 1;
    if self.ticks == 1 {
      ctx.info("rust-greeter first tick");
    }
  }
}

plusmc::export_server_mod!(
  RustGreeter,
  "rust-greeter",
  "1.0.0",
  "+MC",
  "Rust SDK example plugin"
);
