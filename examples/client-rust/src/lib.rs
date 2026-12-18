use plusmc::client::{Context, Event};
use plusmc::prelude::*;

struct RustHud {
  ticks: u64,
  frames: u64,
}

#[plusmc::client_mod]
impl RustHud {
  fn new(ctx: &Context) -> Result<Self, String> {
    ctx.info("rust-hud loaded");
    Ok(Self { ticks: 0, frames: 0 })
  }

  fn enable(&mut self, ctx: &Context) {
    ctx.info("rust-hud enabled");
    let _ = ctx.schedule(1, 20, |ctx| {
      ctx.info(&format!("rust-hud heartbeat at tick {}", ctx.tick_count()));
    });
  }

  fn disable(&mut self, ctx: &Context) {
    ctx.info("rust-hud disabled");
  }

  fn unload(&mut self, ctx: &Context) {
    ctx.info("rust-hud unloaded");
  }

  #[on_tick]
  fn tick(&mut self, ctx: &Context) {
    self.ticks += 1;
    if self.ticks <= 3 {
      ctx.info(&format!("rust-hud tick {}", self.ticks));
    }
  }

  #[on_event(PMC_CLIENT_EVENT_SERVER_JOIN)]
  fn server_join(&mut self, ctx: &Context, event: &mut Event) {
    ctx.info(&format!("rust-hud server join: {}", event.player()));
  }

  #[on_event(PMC_CLIENT_EVENT_SERVER_LEAVE)]
  fn server_leave(&mut self, ctx: &Context, event: &mut Event) {
    ctx.info(&format!("rust-hud server leave: {}", event.player()));
  }

  #[on_event(PMC_CLIENT_EVENT_WORLD_FRAME)]
  fn draw(&mut self, ctx: &Context, event: &mut Event) {
    if !event.is_world_frame() {
      return;
    }
    self.frames += 1;
    let Some(frame) = event.frame() else { return };
    frame.rect(12, 12, 24, 24, 0xFFFF00FF);
    frame.rect(12, 44, 8, 8, 0xFF00FFFF);
    frame.text(40, 16, "rust-hud", 0xFFFFFFFF);
    if self.frames == 1 {
      ctx.info(&format!(
        "rust-hud first world frame {}x{} at tick {}",
        frame.width(),
        frame.height(),
        event.tick()
      ));
    }
  }
}

plusmc::export_client_mod!(
  RustHud,
  "rust-hud",
  "1.0.0",
  "+MC",
  "Rust client HUD sample"
);
