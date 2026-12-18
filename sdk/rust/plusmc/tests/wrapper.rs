use plusmc::client::{Context as ClientContext};
use plusmc::prelude::*;
use plusmc::server::{Context, Event};

static LOG_LINES: std::sync::Mutex<Vec<String>> = std::sync::Mutex::new(Vec::new());
static REPLY_LINES: std::sync::Mutex<Vec<String>> = std::sync::Mutex::new(Vec::new());
static REGISTERED: std::sync::Mutex<Option<(unsafe extern "C" fn(*mut std::ffi::c_void, *mut pmc_event), usize)>> =
  std::sync::Mutex::new(None);

unsafe extern "C" fn test_log(_host: *mut std::ffi::c_void, _level: i32, message: *const std::ffi::c_char) {
  LOG_LINES
    .lock()
    .unwrap()
    .push(unsafe { std::ffi::CStr::from_ptr(message) }.to_string_lossy().into_owned());
}

unsafe extern "C" fn test_on(
  _host: *mut std::ffi::c_void,
  _event_type: u32,
  function: pmc_event_fn,
  data: *mut std::ffi::c_void,
) -> i32 {
  *REGISTERED.lock().unwrap() = Some((function.unwrap(), data as usize));
  0
}

unsafe extern "C" fn test_reply(
  _host: *mut std::ffi::c_void,
  _reply: *mut pmc_reply,
  message: *const std::ffi::c_char,
) {
  REPLY_LINES
    .lock()
    .unwrap()
    .push(unsafe { std::ffi::CStr::from_ptr(message) }.to_string_lossy().into_owned());
}

unsafe extern "C" fn test_tick_count(_host: *mut std::ffi::c_void) -> u64 {
  42
}

unsafe extern "C" fn test_version(_host: *mut std::ffi::c_void) -> *const std::ffi::c_char {
  b"plusmc test\0".as_ptr() as *const std::ffi::c_char
}

#[test]
fn host_table_guards_and_callback_trampolines() {
  assert!(Context::from_table(std::ptr::null()).is_err());

  let mut table: pmc_host_api = unsafe { std::mem::zeroed() };
  table.host = 1 as *mut std::ffi::c_void;
  table.abi_version = PMC_PLUGIN_ABI_VERSION;
  table.struct_size = std::mem::offset_of!(pmc_host_api, host) as u32;
  assert!(Context::from_table(&table).is_err());
  table.struct_size = std::mem::size_of::<pmc_host_api>() as u32;
  table.abi_version = PMC_PLUGIN_ABI_VERSION + 1;
  assert!(Context::from_table(&table).is_err());

  table.abi_version = PMC_PLUGIN_ABI_VERSION;
  table.log = Some(test_log);
  table.on = Some(test_on);
  table.reply = Some(test_reply);
  table.tick_count = Some(test_tick_count);
  table.server_version = Some(test_version);
  let ctx = Context::from_table(&table).expect("full ABI 1 table");
  assert_eq!(ctx.tick_count(), 42);
  assert_eq!(ctx.server_version(), "plusmc test");
  assert!(ctx.schedule(1, 0, |_| {}).is_err(), "missing append field must fail cleanly");
  assert_eq!(ctx.config_int("missing", 7), 7);

  ctx
    .on(PMC_EVENT_PLAYER_CHAT, |_ctx, event| {
      assert_eq!(event.event_type(), PMC_EVENT_PLAYER_CHAT);
      assert_eq!(event.player(), "Alice");
      assert_eq!(event.message(), "hello");
      assert!(event.cancelable());
      event.cancel();
      event.reply("muted");
      panic!("contained panic");
    })
    .expect("event registration");
  let (callback, data) = REGISTERED.lock().unwrap().expect("registered callback");
  let mut event: pmc_event = unsafe { std::mem::zeroed() };
  event.struct_size = std::mem::size_of::<pmc_event>() as u32;
  event.r#type = PMC_EVENT_PLAYER_CHAT;
  event.cancelable = 1;
  event.player = b"Alice\0".as_ptr() as *const std::ffi::c_char;
  event.message = b"hello\0".as_ptr() as *const std::ffi::c_char;
  event.reply = 1 as *mut pmc_reply;
  unsafe { callback(data as *mut std::ffi::c_void, &mut event) };
  assert_eq!(event.cancel, 1);
  assert_eq!(REPLY_LINES.lock().unwrap().as_slice(), ["muted"]);
  assert!(
    LOG_LINES
      .lock()
      .unwrap()
      .iter()
      .any(|line| line.contains("panicked; exception contained")),
    "panic must be caught and logged"
  );

  // A complete prefix is accepted; appended fields stay empty, never half-copied.
  let mut prefix: pmc_host_api = unsafe { std::mem::zeroed() };
  prefix.struct_size = (std::mem::offset_of!(pmc_host_api, config_int) + 3) as u32;
  prefix.abi_version = PMC_PLUGIN_ABI_VERSION;
  prefix.host = 1 as *mut std::ffi::c_void;
  let prefix_ctx = Context::from_table(&prefix).expect("complete prefix table");
  assert_eq!(prefix_ctx.config_int("missing", 7), 7);
  prefix.struct_size = (std::mem::offset_of!(pmc_host_api, config_int) + 3) as u32;
  prefix.config_int = Some(partial_config_int);
  let prefix_ctx = Context::from_table(&prefix).expect("prefix ending inside config_int");
  assert_eq!(prefix_ctx.config_int("missing", 7), 7);
  assert_eq!(PARTIAL_CONFIG_CALLS.load(std::sync::atomic::Ordering::SeqCst), 0);
}

#[test]
fn client_table_guards() {
  assert!(ClientContext::from_table(std::ptr::null()).is_err());
  let mut table: pmc_client_api = unsafe { std::mem::zeroed() };
  table.host = 1 as *mut std::ffi::c_void;
  table.abi_version = PMC_CLIENT_ABI_VERSION;
  table.struct_size = 8;
  assert!(ClientContext::from_table(&table).is_err());
  table.struct_size = std::mem::size_of::<pmc_client_api>() as u32;
  table.abi_version = 99;
  assert!(ClientContext::from_table(&table).is_err());
  table.abi_version = PMC_CLIENT_ABI_VERSION;
  let ctx = ClientContext::from_table(&table).expect("valid empty client table");
  assert!(ctx.on(PMC_CLIENT_EVENT_TICK, |_, _| {}).is_err());
  assert!(ctx.schedule(1, 0, |_| {}).is_err());
  assert_eq!(ctx.cancel(5), false);
  assert_eq!(ctx.tick_count(), 0);
}

#[test]
fn unused_event_type_is_imported() {
  // Keep the Event import exercised in this integration test.
  fn _assert_event_type(_: Option<&Event>) {}
}


static PARTIAL_CONFIG_CALLS: std::sync::atomic::AtomicUsize =
  std::sync::atomic::AtomicUsize::new(0);

unsafe extern "C" fn partial_config_int(
  _host: *mut std::ffi::c_void,
  _key: *const std::ffi::c_char,
  fallback: i64,
) -> i64 {
  PARTIAL_CONFIG_CALLS.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
  fallback
}

static CLIENT_ON: std::sync::Mutex<Option<(unsafe extern "C" fn(*mut std::ffi::c_void, *mut pmc_client_event), usize)>> =
  std::sync::Mutex::new(None);
static CLIENT_RECTS: std::sync::Mutex<Vec<(i32, i32, i32, i32, u32)>> = std::sync::Mutex::new(Vec::new());
static CLIENT_TEXTS: std::sync::Mutex<Vec<(i32, i32, String, u32)>> = std::sync::Mutex::new(Vec::new());

unsafe extern "C" fn client_log(
  _host: *mut std::ffi::c_void,
  _level: i32,
  message: *const std::ffi::c_char,
) {
  LOG_LINES
    .lock()
    .unwrap()
    .push(unsafe { std::ffi::CStr::from_ptr(message) }.to_string_lossy().into_owned());
}

unsafe extern "C" fn client_on(
  _host: *mut std::ffi::c_void,
  _event_type: u32,
  function: pmc_client_event_fn,
  data: *mut std::ffi::c_void,
) -> i32 {
  *CLIENT_ON.lock().unwrap() = Some((function.unwrap(), data as usize));
  0
}

unsafe extern "C" fn client_frame_width(frame: *mut pmc_client_frame) -> i32 {
  assert_eq!(frame as usize, 0x1234);
  320
}

unsafe extern "C" fn client_frame_height(frame: *mut pmc_client_frame) -> i32 {
  assert_eq!(frame as usize, 0x1234);
  180
}

unsafe extern "C" fn client_frame_rect(
  frame: *mut pmc_client_frame,
  x: i32,
  y: i32,
  width: i32,
  height: i32,
  argb: u32,
) {
  assert_eq!(frame as usize, 0x1234);
  CLIENT_RECTS.lock().unwrap().push((x, y, width, height, argb));
}

unsafe extern "C" fn client_frame_text(
  frame: *mut pmc_client_frame,
  x: i32,
  y: i32,
  utf8: *const std::ffi::c_char,
  argb: u32,
) {
  assert_eq!(frame as usize, 0x1234);
  let text = unsafe { std::ffi::CStr::from_ptr(utf8) }.to_string_lossy().into_owned();
  CLIENT_TEXTS.lock().unwrap().push((x, y, text, argb));
}

#[test]
fn client_callbacks_forward_opaque_frame_draws() {
  let mut table: pmc_client_api = unsafe { std::mem::zeroed() };
  table.host = 1 as *mut std::ffi::c_void;
  table.abi_version = PMC_CLIENT_ABI_VERSION;
  table.struct_size = std::mem::size_of::<pmc_client_api>() as u32;
  table.log = Some(client_log);
  table.on = Some(client_on);
  table.frame_width = Some(client_frame_width);
  table.frame_height = Some(client_frame_height);
  table.frame_rect = Some(client_frame_rect);
  table.frame_text = Some(client_frame_text);
  table.tick_count = Some(test_tick_count);
  let ctx = ClientContext::from_table(&table).expect("complete client table");
  ctx
    .on(PMC_CLIENT_EVENT_WORLD_FRAME, |_ctx, event| {
      assert!(event.is_world_frame());
      assert_eq!(event.player(), "Alice");
      let frame = event.frame().expect("world frame");
      assert_eq!((frame.width(), frame.height()), (320, 180));
      frame.rect(12, 12, 24, 24, 0xFFFF00FF);
      frame.text(40, 16, "hello", 0xFFFFFFFF);
      panic!("client panic contained");
    })
    .expect("client event registration");
  let (callback, data) = CLIENT_ON.lock().unwrap().expect("client callback");
  let mut event: pmc_client_event = unsafe { std::mem::zeroed() };
  event.struct_size = std::mem::size_of::<pmc_client_event>() as u32;
  event.event_type = PMC_CLIENT_EVENT_WORLD_FRAME;
  event.tick = 9;
  event.player = b"Alice\0".as_ptr() as *const std::ffi::c_char;
  event.frame = 0x1234usize as *mut pmc_client_frame;
  unsafe { callback(data as *mut std::ffi::c_void, &mut event) };
  assert_eq!(
    CLIENT_RECTS.lock().unwrap().as_slice(),
    [(12, 12, 24, 24, 0xFFFF00FF)]
  );
  assert_eq!(
    CLIENT_TEXTS.lock().unwrap().as_slice(),
    [(40, 16, "hello".to_string(), 0xFFFFFFFF)]
  );
  assert!(LOG_LINES
    .lock()
    .unwrap()
    .iter()
    .any(|line| line.contains("client event callback panicked; exception contained")));
}
