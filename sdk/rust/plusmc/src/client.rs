//! Safe client mod support over the generated client mod ABI 1.
use crate::client_abi::*;
use std::any::Any;
use std::ffi::{c_char, c_int, c_void, CStr, CString};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, MutexGuard, Weak};

struct HostApi(pmc_client_api);
// The generated Rust ABI file intentionally has no helper derives, so the
// wrapper copies the all-scalar table field by field.
impl Clone for HostApi {
  fn clone(&self) -> Self {
    let api = &self.0;
    HostApi(pmc_client_api {
      struct_size: api.struct_size,
      abi_version: api.abi_version,
      host: api.host,
      log: api.log,
      on: api.on,
      schedule: api.schedule,
      cancel: api.cancel,
      tick_count: api.tick_count,
      client_version: api.client_version,
      frame_width: api.frame_width,
      frame_height: api.frame_height,
      frame_rect: api.frame_rect,
      frame_text: api.frame_text,
    })
  }
}
unsafe impl Send for HostApi {}
unsafe impl Sync for HostApi {}

struct HostInner {
  api: HostApi,
  active: AtomicBool,
  keepalive: Mutex<Vec<Box<dyn Any + Send + Sync>>>,
}

/// The host table as seen by one client mod.
#[derive(Clone)]
pub struct Context {
  inner: Arc<HostInner>,
}

fn to_cstring(text: &str) -> Option<CString> {
  let bytes: Vec<u8> =
    text.as_bytes().iter().copied().take_while(|b| *b != 0).collect();
  CString::new(bytes).ok()
}

unsafe fn cstr<'a>(value: *const c_char) -> &'a str {
  if value.is_null() {
    return "";
  }
  CStr::from_ptr(value).to_str().unwrap_or("")
}

fn lock<M>(mutex: &Mutex<M>) -> MutexGuard<'_, M> {
  mutex.lock().unwrap_or_else(|poisoned| poisoned.into_inner())
}

impl Context {
  /// Copy the complete prefix the host advertises. Appended host functions that
  /// the table does not include stay `None`.
  pub fn from_table(source: *const pmc_client_api) -> Result<Self, String> {
    if source.is_null() {
      return Err("null host table".into());
    }
    let source = unsafe { &*source };
    let floor = std::mem::offset_of!(pmc_client_api, host) + std::mem::size_of::<*mut c_void>();
    if source.abi_version != PMC_CLIENT_ABI_VERSION {
      return Err(format!(
        "ABI mismatch: mod uses {}, host offers {}",
        PMC_CLIENT_ABI_VERSION, source.abi_version
      ));
    }
    if (source.struct_size as usize) < floor || source.host.is_null() {
      return Err("client host table is shorter than the ABI 1 prefix".into());
    }
    // Copy complete pointer-sized fields only; a partial appended pointer must
    // remain null rather than become a non-null invalid address.
    let available = (source.struct_size as usize).min(std::mem::size_of::<pmc_client_api>());
    let pointer = std::mem::size_of::<usize>();
    let complete = 8 + ((available - 8) / pointer) * pointer;
    let mut copy: pmc_client_api = unsafe { std::mem::zeroed() };
    unsafe {
      ptr::copy_nonoverlapping(
        source as *const pmc_client_api as *const u8,
        &mut copy as *mut pmc_client_api as *mut u8,
        complete,
      );
    }
    copy.struct_size = complete as u32;
    copy.abi_version = source.abi_version;
    Ok(Self {
      inner: Arc::new(HostInner {
        api: HostApi(copy),
        active: AtomicBool::new(true),
        keepalive: Mutex::new(Vec::new()),
      }),
    })
  }

  pub fn deactivate(&self) {
    self.inner.active.store(false, Ordering::SeqCst);
  }
  pub fn is_active(&self) -> bool {
    self.inner.active.load(Ordering::SeqCst)
  }
  fn table(&self) -> &pmc_client_api {
    &self.inner.api.0
  }
  fn keep<T: Any + Send + Sync + 'static>(&self, value: T) {
    lock(&self.inner.keepalive).push(Box::new(value));
  }

  fn log_c(&self, level: i32, message: &str) {
    let Some(log) = self.table().log else { return };
    if let Some(text) = to_cstring(message) {
      unsafe { log(self.table().host, level, text.as_ptr()) };
    }
  }
  pub fn log(&self, level: i32, message: &str) {
    self.log_c(level, message);
  }
  pub fn debug(&self, message: &str) {
    self.log_c(PMC_CLIENT_LOG_DEBUG as i32, message);
  }
  pub fn info(&self, message: &str) {
    self.log_c(PMC_CLIENT_LOG_INFO as i32, message);
  }
  pub fn warn(&self, message: &str) {
    self.log_c(PMC_CLIENT_LOG_WARN as i32, message);
  }
  pub fn error(&self, message: &str) {
    self.log_c(PMC_CLIENT_LOG_ERROR as i32, message);
  }

  pub fn on<F>(&self, event_type: u32, callback: F) -> Result<(), String>
  where
    F: Fn(&Context, &mut Event) + Send + Sync + 'static,
  {
    let on = self.table().on.ok_or_else(|| "host has no event registration".to_string())?;
    let slot = Box::new(EventSlot::<F> { host: Arc::downgrade(&self.inner), callback });
    let data = (&*slot as *const EventSlot<F>) as *mut c_void;
    self.keep(slot);
    let rc = unsafe { on(self.table().host, event_type, Some(event_trampoline::<F>), data) };
    if rc == 0 {
      Ok(())
    } else {
      Err(format!("host refused client event registration for type {event_type}"))
    }
  }

  pub fn schedule<F>(&self, delay: u32, repeat: u32, callback: F) -> Result<u64, String>
  where
    F: Fn(&Context) + Send + Sync + 'static,
  {
    let schedule =
      self.table().schedule.ok_or_else(|| "host has no scheduler".to_string())?;
    let slot = Box::new(TaskSlot::<F> { host: Arc::downgrade(&self.inner), callback });
    let data = (&*slot as *const TaskSlot<F>) as *mut c_void;
    self.keep(slot);
    let id = unsafe {
      schedule(
        self.table().host,
        delay,
        repeat,
        Some(task_trampoline::<F>),
        data,
      )
    };
    if id == 0 {
      Err("host refused scheduled task".into())
    } else {
      Ok(id)
    }
  }

  pub fn cancel(&self, task_id: u64) -> bool {
    let Some(cancel) = self.table().cancel else { return false };
    unsafe { cancel(self.table().host, task_id) == 0 }
  }

  pub fn tick_count(&self) -> u64 {
    match self.table().tick_count {
      Some(function) => unsafe { function(self.table().host) },
      None => 0,
    }
  }

  pub fn client_version(&self) -> String {
    match self.table().client_version {
      Some(function) => unsafe { cstr(function(self.table().host)).to_owned() },
      None => String::new(),
    }
  }
}

/// One live client event. Valid only for the callback that received it.
pub struct Event {
  raw: *mut pmc_client_event,
  ctx: Context,
}

impl Event {
  pub fn event_type(&self) -> u32 {
    unsafe { (*self.raw).event_type }
  }
  pub fn tick(&self) -> u64 {
    unsafe { (*self.raw).tick }
  }
  pub fn player(&self) -> &str {
    unsafe { cstr((*self.raw).player) }
  }
  pub fn is_world_frame(&self) -> bool {
    self.event_type() == PMC_CLIENT_EVENT_WORLD_FRAME
  }
  pub fn is_menu_frame(&self) -> bool {
    self.event_type() == PMC_CLIENT_EVENT_MENU_FRAME
  }
  /// Opaque frame handle for the draw event. It is present only for the two
  /// frame event types and expires when the callback returns.
  pub fn frame(&self) -> Option<Frame> {
    let frame = unsafe { (*self.raw).frame };
    if frame.is_null() {
      None
    } else {
      Some(Frame { raw: frame, api: self.ctx.inner.api.clone() })
    }
  }
}

/// Opaque graphics/UI surface. Mods can only ask the host to draw through
/// these methods; the surface layout and platform handle stay in the loader.
#[derive(Clone)]
pub struct Frame {
  raw: *mut pmc_client_frame,
  api: HostApi,
}

impl Frame {
  pub fn width(&self) -> i32 {
    match self.api.0.frame_width {
      Some(function) => unsafe { function(self.raw) },
      None => 0,
    }
  }
  pub fn height(&self) -> i32 {
    match self.api.0.frame_height {
      Some(function) => unsafe { function(self.raw) },
      None => 0,
    }
  }
  /// Draw a solid rectangle in 0xAARRGGBB colour. The host clips it to the frame.
  pub fn rect(&self, x: i32, y: i32, width: i32, height: i32, argb: u32) {
    if let Some(function) = self.api.0.frame_rect {
      unsafe { function(self.raw, x, y, width, height, argb) };
    }
  }
  /// Draw UTF-8 text in 0xAARRGGBB colour through the client's built-in font.
  pub fn text(&self, x: i32, y: i32, utf8: &str, argb: u32) {
    let Some(function) = self.api.0.frame_text else { return };
    let Some(text) = to_cstring(utf8) else { return };
    unsafe { function(self.raw, x, y, text.as_ptr(), argb) };
  }
}

struct EventSlot<F> {
  host: Weak<HostInner>,
  callback: F,
}
struct TaskSlot<F> {
  host: Weak<HostInner>,
  callback: F,
}

unsafe extern "C" fn event_trampoline<F>(data: *mut c_void, raw: *mut pmc_client_event)
where
  F: Fn(&Context, &mut Event) + Send + Sync + 'static,
{
  if data.is_null() || raw.is_null() {
    return;
  }
  let slot = &*(data as *const EventSlot<F>);
  let Some(inner) = slot.host.upgrade() else { return };
  let ctx = Context { inner };
  if !ctx.is_active() {
    return;
  }
  let mut event = Event { raw, ctx: ctx.clone() };
  if catch_unwind(AssertUnwindSafe(|| (slot.callback)(&ctx, &mut event))).is_err() {
    ctx.error("rust client event callback panicked; exception contained");
  }
}

unsafe extern "C" fn task_trampoline<F>(data: *mut c_void)
where
  F: Fn(&Context) + Send + Sync + 'static,
{
  if data.is_null() {
    return;
  }
  let slot = &*(data as *const TaskSlot<F>);
  let Some(inner) = slot.host.upgrade() else { return };
  let ctx = Context { inner };
  if !ctx.is_active() {
    return;
  }
  if catch_unwind(AssertUnwindSafe(|| (slot.callback)(&ctx))).is_err() {
    ctx.error("rust client task callback panicked; exception contained");
  }
}

/// Lifecycle contract implemented by client mods. The attribute macro
/// `#[plusmc::client_mod]` generates this implementation from inherent
/// `new`, optional `enable`/`disable`/`unload`, and marked handlers.
pub trait ClientMod: Sized + Send + 'static {
  fn new(ctx: &Context) -> Result<Self, String>;
  fn enable(&mut self, _ctx: &Context) {}
  fn disable(&mut self, _ctx: &Context) {}
  fn unload(&mut self, _ctx: &Context) {}
  #[doc(hidden)]
  fn __plusmc_register(
    module: &Arc<Mutex<Self>>,
    ctx: &Context,
  ) -> Result<(), String>;
}

struct Runtime<M: ClientMod> {
  ctx: Context,
  module: Arc<Mutex<M>>,
}

static REFUSED: Mutex<Vec<Context>> = Mutex::new(Vec::new());

fn retain_refused(ctx: Context) {
  lock(&REFUSED).push(ctx);
}

/// C ABI entry callbacks used by `export_client_mod!`.
pub mod entry {
  use super::*;

  pub unsafe extern "C" fn load<M: ClientMod>(
    api: *const pmc_client_api,
    mod_data: *mut *mut c_void,
  ) -> c_int {
    if mod_data.is_null() {
      return -1;
    }
    *mod_data = ptr::null_mut();
    let ctx = match Context::from_table(api) {
      Ok(ctx) => ctx,
      Err(error) => {
        if !api.is_null() {
          let table = &*api;
          if table.abi_version == PMC_CLIENT_ABI_VERSION && table.struct_size >= 16 {
            if let Some(log) = table.log {
              if let Some(message) = to_cstring(&format!("rust client mod refused: {error}")) {
                log(table.host, PMC_CLIENT_LOG_ERROR as i32, message.as_ptr());
              }
            }
          }
        }
        return -1;
      }
    };
    let outcome = catch_unwind(AssertUnwindSafe(|| -> Result<Arc<Mutex<M>>, String> {
      let module = Arc::new(Mutex::new(M::new(&ctx)?));
      M::__plusmc_register(&module, &ctx)?;
      Ok(module)
    }));
    match outcome {
      Ok(Ok(module)) => {
        let runtime = Box::new(Runtime { ctx, module });
        *mod_data = Box::into_raw(runtime) as *mut c_void;
        0
      }
      Ok(Err(error)) => {
        ctx.deactivate();
        ctx.error(&format!("rust client mod load refused: {error}"));
        retain_refused(ctx);
        -1
      }
      Err(_) => {
        ctx.deactivate();
        ctx.error("rust client mod load panicked; refused");
        retain_refused(ctx);
        -1
      }
    }
  }

  pub unsafe extern "C" fn enable<M: ClientMod>(mod_data: *mut c_void) {
    if mod_data.is_null() {
      return;
    }
    let runtime = &*(mod_data as *const Runtime<M>);
    let outcome = catch_unwind(AssertUnwindSafe(|| {
      let mut module = lock(&runtime.module);
      M::enable(&mut module, &runtime.ctx);
    }));
    if outcome.is_err() {
      runtime.ctx.deactivate();
      runtime.ctx.error("rust client mod enable panicked; callbacks deactivated");
    }
  }

  pub unsafe extern "C" fn disable<M: ClientMod>(mod_data: *mut c_void) {
    if mod_data.is_null() {
      return;
    }
    let runtime = &*(mod_data as *const Runtime<M>);
    runtime.ctx.deactivate();
    let outcome = catch_unwind(AssertUnwindSafe(|| {
      let mut module = lock(&runtime.module);
      M::disable(&mut module, &runtime.ctx);
    }));
    if outcome.is_err() {
      runtime.ctx.error("rust client mod disable panicked; exception contained");
    }
  }

  pub unsafe extern "C" fn unload<M: ClientMod>(mod_data: *mut c_void) {
    if mod_data.is_null() {
      return;
    }
    let runtime = Box::from_raw(mod_data as *mut Runtime<M>);
    runtime.ctx.deactivate();
    let ctx = runtime.ctx.clone();
    let outcome = catch_unwind(AssertUnwindSafe(|| {
      let mut module = lock(&runtime.module);
      M::unload(&mut module, &ctx);
    }));
    if outcome.is_err() {
      ctx.error("rust client mod unload panicked; exception contained");
    }
  }
}

pub struct SyncModule(pub pmc_client_module);
unsafe impl Sync for SyncModule {}

#[macro_export]
macro_rules! export_client_mod {
  ($ty:ty, $name:expr, $version:expr, $author:expr, $description:expr) => {
    #[doc(hidden)]
    static __PLUSMC_CLIENT_DESCRIPTOR: $crate::client::SyncModule =
      $crate::client::SyncModule($crate::abi::pmc_client_module {
        struct_size: ::core::mem::size_of::<$crate::abi::pmc_client_module>() as u32,
        abi_version: $crate::abi::PMC_CLIENT_ABI_VERSION,
        name: concat!($name, "\0").as_ptr() as *const ::core::ffi::c_char,
        version: concat!($version, "\0").as_ptr() as *const ::core::ffi::c_char,
        on_load: ::core::option::Option::Some($crate::client::entry::load::<$ty>),
        on_enable: ::core::option::Option::Some($crate::client::entry::enable::<$ty>),
        on_disable: ::core::option::Option::Some($crate::client::entry::disable::<$ty>),
        on_unload: ::core::option::Option::Some($crate::client::entry::unload::<$ty>),
      });

    #[no_mangle]
    pub extern "C" fn pmc_client_mod_entry() -> *const $crate::abi::pmc_client_module {
      &__PLUSMC_CLIENT_DESCRIPTOR.0
    }
  };
}
