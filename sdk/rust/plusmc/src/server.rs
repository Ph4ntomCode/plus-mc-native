//! Safe server plugin support over the frozen +MC ABI 1.
use crate::server_abi::*;
use std::any::Any;
use std::ffi::{c_char, c_int, c_void, CStr, CString};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, MutexGuard, Weak};

#[derive(Clone, Copy)]
struct HostApi(pmc_host_api);
unsafe impl Send for HostApi {}
unsafe impl Sync for HostApi {}

struct HostInner {
  api: HostApi,
  active: AtomicBool,
  /// Registered callback slots stay at stable heap addresses until the host
  /// has drained every callback and the module unloads.
  keepalive: Mutex<Vec<Box<dyn Any + Send + Sync>>>,
}

/// The host table as seen by one loaded module.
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

fn array_string(value: &[c_char]) -> String {
  let bytes: Vec<u8> = value
    .iter()
    .take_while(|c| **c != 0)
    .map(|c| *c as u8)
    .collect();
  String::from_utf8_lossy(&bytes).into_owned()
}

fn lock<M>(mutex: &Mutex<M>) -> MutexGuard<'_, M> {
  mutex.lock().unwrap_or_else(|poisoned| poisoned.into_inner())
}

fn raw_has<T>(struct_size: u32, offset: usize) -> bool {
  (struct_size as usize) >= offset + std::mem::size_of::<T>()
}

impl Context {
  /// Copy the complete prefix the host advertises. Missing appended function
  /// pointers stay `None`, so a newer plugin cannot call through a short table.
  pub fn from_table(source: *const pmc_host_api) -> Result<Self, String> {
    if source.is_null() {
      return Err("null host table".into());
    }
    let source = unsafe { &*source };
    let floor = std::mem::offset_of!(pmc_host_api, host) + std::mem::size_of::<*mut c_void>();
    if source.abi_version != PMC_PLUGIN_ABI_VERSION {
      return Err(format!(
        "ABI mismatch: plugin uses {}, host offers {}",
        PMC_PLUGIN_ABI_VERSION, source.abi_version
      ));
    }
    if (source.struct_size as usize) < floor || source.host.is_null() {
      return Err("host table is shorter than the ABI 1 prefix".into());
    }
    // The table is a header (two u32 fields) followed only by pointer-sized
    // function fields. Copy whole fields only: a truncated final pointer must
    // stay null instead of becoming a non-null partially copied address.
    let available = (source.struct_size as usize).min(std::mem::size_of::<pmc_host_api>());
    let pointer = std::mem::size_of::<usize>();
    let complete = 8 + ((available - 8) / pointer) * pointer;
    let mut copy: pmc_host_api = unsafe { std::mem::zeroed() };
    unsafe {
      ptr::copy_nonoverlapping(
        source as *const pmc_host_api as *const u8,
        &mut copy as *mut pmc_host_api as *mut u8,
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

  fn table(&self) -> &pmc_host_api {
    &self.inner.api.0
  }

  fn keep<T: Any + Send + Sync + 'static>(&self, value: T) {
    lock(&self.inner.keepalive).push(Box::new(value));
  }

  fn log_c(&self, level: c_int, message: &str) {
    let Some(log) = self.table().log else { return };
    if let Some(text) = to_cstring(message) {
      unsafe { log(self.table().host, level, text.as_ptr()) };
    }
  }

  pub fn log(&self, level: c_int, message: &str) {
    self.log_c(level, message);
  }
  pub fn debug(&self, message: &str) {
    self.log_c(PMC_LOG_DEBUG, message);
  }
  pub fn info(&self, message: &str) {
    self.log_c(PMC_LOG_INFO, message);
  }
  pub fn warn(&self, message: &str) {
    self.log_c(PMC_LOG_WARN, message);
  }
  pub fn error(&self, message: &str) {
    self.log_c(PMC_LOG_ERROR, message);
  }

  fn reply_raw(&self, reply: *mut pmc_reply, message: &str) {
    if reply.is_null() {
      return;
    }
    let Some(reply_fn) = self.table().reply else { return };
    if let Some(text) = to_cstring(message) {
      unsafe { reply_fn(self.table().host, reply, text.as_ptr()) };
    }
  }

  /// Subscribe to one event. The callback receives a context and a live event
  /// wrapper; the wrapper is valid only during the callback. A panic is caught
  /// and logged and never crosses the C ABI boundary.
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
      Err(format!("host refused event registration for type {event_type}"))
    }
  }

  pub fn command<F>(&self, name: &str, usage: &str, callback: F) -> Result<(), String>
  where
    F: Fn(&Context, &mut Command) + Send + Sync + 'static,
  {
    let function = self.table().command.ok_or_else(|| "host has no command registration".to_string())?;
    let name = CString::new(name).map_err(|_| "command name contains NUL".to_string())?;
    let usage = CString::new(usage).map_err(|_| "command usage contains NUL".to_string())?;
    let slot = Box::new(CommandSlot::<F> { host: Arc::downgrade(&self.inner), callback });
    let data = (&*slot as *const CommandSlot<F>) as *mut c_void;
    self.keep(slot);
    let rc = unsafe {
      function(
        self.table().host,
        name.as_ptr(),
        usage.as_ptr(),
        Some(command_trampoline::<F>),
        data,
      )
    };
    if rc == 0 {
      Ok(())
    } else {
      Err(format!("host refused command registration for {}", name.to_string_lossy()))
    }
  }

  pub fn command_level<F>(
    &self,
    name: &str,
    usage: &str,
    op_level: c_int,
    callback: F,
  ) -> Result<(), String>
  where
    F: Fn(&Context, &mut Command) + Send + Sync + 'static,
  {
    let function =
      self.table().command_level.ok_or_else(|| "host has no command_level registration".to_string())?;
    let name = CString::new(name).map_err(|_| "command name contains NUL".to_string())?;
    let usage = CString::new(usage).map_err(|_| "command usage contains NUL".to_string())?;
    let slot = Box::new(CommandSlot::<F> { host: Arc::downgrade(&self.inner), callback });
    let data = (&*slot as *const CommandSlot<F>) as *mut c_void;
    self.keep(slot);
    let rc = unsafe {
      function(
        self.table().host,
        name.as_ptr(),
        usage.as_ptr(),
        op_level,
        Some(command_trampoline::<F>),
        data,
      )
    };
    if rc == 0 {
      Ok(())
    } else {
      Err(format!("host refused command registration for {}", name.to_string_lossy()))
    }
  }

  pub fn command_permission<F>(
    &self,
    name: &str,
    usage: &str,
    permission: &str,
    callback: F,
  ) -> Result<(), String>
  where
    F: Fn(&Context, &mut Command) + Send + Sync + 'static,
  {
    let function = self
      .table()
      .command_permission
      .ok_or_else(|| "host has no command_permission registration".to_string())?;
    let name = CString::new(name).map_err(|_| "command name contains NUL".to_string())?;
    let usage = CString::new(usage).map_err(|_| "command usage contains NUL".to_string())?;
    let permission =
      CString::new(permission).map_err(|_| "permission node contains NUL".to_string())?;
    let slot = Box::new(CommandSlot::<F> { host: Arc::downgrade(&self.inner), callback });
    let data = (&*slot as *const CommandSlot<F>) as *mut c_void;
    self.keep(slot);
    let rc = unsafe {
      function(
        self.table().host,
        name.as_ptr(),
        usage.as_ptr(),
        permission.as_ptr(),
        Some(command_trampoline::<F>),
        data,
      )
    };
    if rc == 0 {
      Ok(())
    } else {
      Err(format!("host refused command registration for {}", name.to_string_lossy()))
    }
  }

  pub fn command_suggestions<F>(&self, name: &str, callback: F) -> Result<(), String>
  where
    F: Fn(&SuggestionRequest) -> Vec<String> + Send + Sync + 'static,
  {
    let function = self
      .table()
      .command_suggestions
      .ok_or_else(|| "host has no command_suggestions registration".to_string())?;
    let name = CString::new(name).map_err(|_| "command name contains NUL".to_string())?;
    let slot =
      Box::new(SuggestionSlot::<F> { host: Arc::downgrade(&self.inner), callback });
    let data = (&*slot as *const SuggestionSlot<F>) as *mut c_void;
    self.keep(slot);
    let rc = unsafe {
      function(
        self.table().host,
        name.as_ptr(),
        Some(suggestion_trampoline::<F>),
        data,
      )
    };
    if rc == 0 {
      Ok(())
    } else {
      Err(format!("host refused suggestion registration for {}", name.to_string_lossy()))
    }
  }

  pub fn command_tree<F>(&self, spec: CommandTree, callback: F) -> Result<(), String>
  where
    F: Fn(&Context, &mut Command) + Send + Sync + 'static,
  {
    let function =
      self.table().command_tree.ok_or_else(|| "host has no command_tree registration".to_string())?;
    if spec.nodes.len() > 256 || spec.aliases.len() > 16 {
      return Err("command tree exceeds the ABI limits".into());
    }
    let name = CString::new(spec.name.as_str()).map_err(|_| "command name contains NUL".to_string())?;
    let permission = match &spec.permission {
      Some(value) => Some(CString::new(value.as_str()).map_err(|_| "permission contains NUL".to_string())?),
      None => None,
    };
    let mut alias_storage = Vec::with_capacity(spec.aliases.len());
    for alias in &spec.aliases {
      alias_storage.push(
        CString::new(alias.as_str()).map_err(|_| "alias contains NUL".to_string())?,
      );
    }
    let mut alias_ptrs: Vec<*const c_char> =
      alias_storage.iter().map(|alias| alias.as_ptr()).collect();
    let mut node_names = Vec::with_capacity(spec.nodes.len());
    for node in &spec.nodes {
      node_names.push(CString::new(node.name.as_str()).map_err(|_| "node name contains NUL".to_string())?);
    }
    let nodes: Vec<pmc_command_node> = spec
      .nodes
      .iter()
      .enumerate()
      .map(|(index, node)| pmc_command_node {
        struct_size: std::mem::size_of::<pmc_command_node>() as u32,
        parent: node.parent,
        r#type: node.node_type,
        name: node_names[index].as_ptr(),
        flags: node.flags,
        min_integer: node.min_integer,
        max_integer: node.max_integer,
        min_decimal: node.min_decimal,
        max_decimal: node.max_decimal,
      })
      .collect();
    let slot = Box::new(CommandSlot::<F> { host: Arc::downgrade(&self.inner), callback });
    let data = (&*slot as *const CommandSlot<F>) as *mut c_void;
    self.keep(slot);
    let tree = pmc_command_tree {
      struct_size: std::mem::size_of::<pmc_command_tree>() as u32,
      name: name.as_ptr(),
      aliases: if alias_ptrs.is_empty() { ptr::null() } else { alias_ptrs.as_mut_ptr() },
      alias_count: alias_ptrs.len() as u32,
      nodes: if nodes.is_empty() { ptr::null() } else { nodes.as_ptr() },
      node_count: nodes.len() as u32,
      flags: spec.flags,
      op_level: spec.op_level,
      permission: permission
        .as_ref()
        .map_or(ptr::null(), |value| value.as_ptr()),
      callback: Some(command_trampoline::<F>),
      plugin_data: data,
    };
    let rc = unsafe { function(self.table().host, &tree) };
    if rc == 0 {
      Ok(())
    } else {
      Err(format!("host refused command tree for {}", name.to_string_lossy()))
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

  pub fn schedule_async<F>(&self, callback: F) -> Result<u64, String>
  where
    F: Fn(&Context) + Send + Sync + 'static,
  {
    let schedule =
      self.table().schedule_async.ok_or_else(|| "host has no worker scheduler".to_string())?;
    let slot = Box::new(TaskSlot::<F> { host: Arc::downgrade(&self.inner), callback });
    let data = (&*slot as *const TaskSlot<F>) as *mut c_void;
    self.keep(slot);
    let id = unsafe { schedule(self.table().host, Some(task_trampoline::<F>), data) };
    if id == 0 {
      Err("host refused async task".into())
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

  pub fn server_version(&self) -> String {
    match self.table().server_version {
      Some(function) => unsafe { cstr(function(self.table().host)).to_owned() },
      None => String::new(),
    }
  }

  pub fn data_dir(&self) -> Option<String> {
    let function = self.table().data_dir?;
    let value = unsafe { cstr(function(self.table().host)) };
    if value.is_empty() {
      None
    } else {
      Some(value.to_owned())
    }
  }

  pub fn player(&self, name: &str) -> Result<PlayerSnapshot, i32> {
    let function = self.table().player_get.ok_or(-1)?;
    let name = to_cstring(name).ok_or(-1)?;
    let mut out = pmc_player {
      struct_size: std::mem::size_of::<pmc_player>() as u32,
      ..unsafe { std::mem::zeroed() }
    };
    let rc = unsafe { function(self.table().host, name.as_ptr(), &mut out) };
    if rc != 0 {
      return Err(rc);
    }
    Ok(PlayerSnapshot::from_raw(&out))
  }

  fn world_string(
    &self,
    function: Option<
      unsafe extern "C" fn(*mut c_void, i32, i32, i32, *mut c_char, u32) -> c_int,
    >,
    x: i32,
    y: i32,
    z: i32,
    capacity: usize,
  ) -> Result<String, i32> {
    let function = function.ok_or(-1)?;
    let capacity = capacity.clamp(1, 1 << 20) as u32;
    let mut buffer = vec![0 as c_char; capacity as usize + 1];
    let rc = unsafe {
      function(self.table().host, x, y, z, buffer.as_mut_ptr(), capacity)
    };
    if rc != 0 {
      return Err(rc);
    }
    Ok(unsafe { cstr(buffer.as_ptr()) }.to_owned())
  }

  pub fn world_block(&self, x: i32, y: i32, z: i32, capacity: usize) -> Result<String, i32> {
    self.world_string(self.table().world_block, x, y, z, capacity)
  }

  pub fn world_biome(&self, x: i32, y: i32, z: i32, capacity: usize) -> Result<String, i32> {
    self.world_string(self.table().world_biome, x, y, z, capacity)
  }

  pub fn world_set_block(&self, x: i32, y: i32, z: i32, state: &str) -> i32 {
    let Some(function) = self.table().world_set_block else { return PMC_BLOCK_WRITE_FAILED };
    let Some(state) = to_cstring(state) else { return PMC_BLOCK_UNKNOWN_STATE };
    unsafe { function(self.table().host, x, y, z, state.as_ptr()) }
  }

  pub fn entities(&self) -> Result<Vec<EntitySnapshot>, i32> {
    let function = self.table().entities.ok_or(-1)?;
    let mut out: Vec<EntitySnapshot> = Vec::new();
    let rc = unsafe {
      function(
        self.table().host,
        Some(entity_visit),
        &mut out as *mut Vec<EntitySnapshot> as *mut c_void,
      )
    };
    if rc < 0 {
      Err(rc)
    } else {
      Ok(out)
    }
  }

  pub fn inventory_get(&self, player: &str, slot: i32) -> Result<ItemSnapshot, i32> {
    let function = self.table().inventory_get.ok_or(-1)?;
    let player = to_cstring(player).ok_or(-1)?;
    let mut out = pmc_item {
      struct_size: std::mem::size_of::<pmc_item>() as u32,
      ..unsafe { std::mem::zeroed() }
    };
    let rc = unsafe { function(self.table().host, player.as_ptr(), slot, &mut out) };
    if rc != 0 {
      return Err(rc);
    }
    Ok(ItemSnapshot::from_raw(&out))
  }

  pub fn inventory_set(&self, player: &str, slot: i32, item: &str, count: i32) -> i32 {
    let Some(function) = self.table().inventory_set else { return PMC_INVENTORY_WRITE_FAILED };
    let (Some(player), Some(item)) = (to_cstring(player), to_cstring(item)) else {
      return PMC_INVENTORY_OUT_OF_RANGE;
    };
    unsafe {
      function(
        self.table().host,
        player.as_ptr(),
        slot,
        item.as_ptr(),
        count,
      )
    }
  }

  pub fn entity_despawn(&self, entity_id: i32) -> i32 {
    match self.table().entity_despawn {
      Some(function) => unsafe { function(self.table().host, entity_id) },
      None => PMC_ENTITY_UNSUPPORTED,
    }
  }

  pub fn entity_damage(&self, entity_id: i32, amount: f32) -> i32 {
    match self.table().entity_damage {
      Some(function) => unsafe { function(self.table().host, entity_id, amount) },
      None => PMC_ENTITY_UNSUPPORTED,
    }
  }

  pub fn entity_teleport(&self, entity_id: i32, x: f64, y: f64, z: f64) -> i32 {
    match self.table().entity_teleport {
      Some(function) => unsafe { function(self.table().host, entity_id, x, y, z) },
      None => PMC_ENTITY_UNSUPPORTED,
    }
  }

  pub fn entity(&self, entity_id: i32) -> Result<EntitySnapshot, i32> {
    let function = self.table().entity_get.ok_or(-1)?;
    let mut out = pmc_entity {
      struct_size: std::mem::size_of::<pmc_entity>() as u32,
      ..unsafe { std::mem::zeroed() }
    };
    let rc = unsafe { function(self.table().host, entity_id, &mut out) };
    if rc != 0 {
      return Err(rc);
    }
    EntitySnapshot::from_raw(&out).ok_or(PMC_ENTITY_INVALID)
  }

  pub fn entity_find(&self, name: &str) -> Result<EntitySnapshot, i32> {
    let function = self.table().entity_find.ok_or(-1)?;
    let name = to_cstring(name).ok_or(-1)?;
    let mut out = pmc_entity {
      struct_size: std::mem::size_of::<pmc_entity>() as u32,
      ..unsafe { std::mem::zeroed() }
    };
    let rc = unsafe { function(self.table().host, name.as_ptr(), &mut out) };
    if rc != 0 {
      return Err(rc);
    }
    EntitySnapshot::from_raw(&out).ok_or(PMC_ENTITY_INVALID)
  }

  pub fn config_string(&self, key: &str) -> Option<String> {
    let function = self.table().config_string?;
    let key = to_cstring(key)?;
    let value = unsafe { function(self.table().host, key.as_ptr()) };
    if value.is_null() {
      None
    } else {
      Some(unsafe { cstr(value) }.to_owned())
    }
  }

  pub fn config_int(&self, key: &str, fallback: i64) -> i64 {
    let Some(function) = self.table().config_int else { return fallback };
    let Some(key) = to_cstring(key) else { return fallback };
    unsafe { function(self.table().host, key.as_ptr(), fallback) }
  }

  pub fn config_bool(&self, key: &str, fallback: bool) -> bool {
    let Some(function) = self.table().config_bool else { return fallback };
    let Some(key) = to_cstring(key) else { return fallback };
    unsafe { function(self.table().host, key.as_ptr(), fallback as c_int) != 0 }
  }

  pub fn config_set_string(&self, key: &str, value: &str) -> i32 {
    let Some(function) = self.table().config_set_string else { return PMC_CONFIG_INVALID };
    let (Some(key), Some(value)) = (to_cstring(key), to_cstring(value)) else {
      return PMC_CONFIG_INVALID;
    };
    unsafe { function(self.table().host, key.as_ptr(), value.as_ptr()) }
  }

  pub fn config_set_int(&self, key: &str, value: i64) -> i32 {
    let Some(function) = self.table().config_set_int else { return PMC_CONFIG_INVALID };
    let Some(key) = to_cstring(key) else { return PMC_CONFIG_INVALID };
    unsafe { function(self.table().host, key.as_ptr(), value) }
  }

  pub fn config_set_bool(&self, key: &str, value: bool) -> i32 {
    let Some(function) = self.table().config_set_bool else { return PMC_CONFIG_INVALID };
    let Some(key) = to_cstring(key) else { return PMC_CONFIG_INVALID };
    unsafe { function(self.table().host, key.as_ptr(), value as c_int) }
  }

  pub fn config_json(&self, pointer: &str) -> Option<String> {
    let function = self.table().config_json?;
    let pointer = to_cstring(pointer)?;
    let value = unsafe { function(self.table().host, pointer.as_ptr()) };
    if value.is_null() {
      None
    } else {
      Some(unsafe { cstr(value) }.to_owned())
    }
  }

  pub fn config_set_json(&self, pointer: &str, json: &str) -> i32 {
    let Some(function) = self.table().config_set_json else { return PMC_CONFIG_INVALID };
    let (Some(pointer), Some(json)) = (to_cstring(pointer), to_cstring(json)) else {
      return PMC_CONFIG_INVALID;
    };
    unsafe { function(self.table().host, pointer.as_ptr(), json.as_ptr()) }
  }

  pub fn player_op_level(&self, name: &str) -> i32 {
    let Some(function) = self.table().player_op_level else { return -1 };
    let Some(name) = to_cstring(name) else { return -1 };
    unsafe { function(self.table().host, name.as_ptr()) }
  }

  pub fn world_time(&self) -> i64 {
    match self.table().world_time {
      Some(function) => unsafe { function(self.table().host) },
      None => -1,
    }
  }

  pub fn world_set_time(&self, ticks: i64) -> i32 {
    match self.table().world_set_time {
      Some(function) => unsafe { function(self.table().host, ticks) },
      None => PMC_WORLD_NO_WORLD,
    }
  }

  pub fn world_weather(&self) -> i32 {
    match self.table().world_weather {
      Some(function) => unsafe { function(self.table().host) },
      None => -1,
    }
  }

  pub fn world_set_weather(&self, weather: i32, duration_ticks: i32) -> i32 {
    match self.table().world_set_weather {
      Some(function) => unsafe { function(self.table().host, weather, duration_ticks) },
      None => PMC_WORLD_NO_WORLD,
    }
  }

  pub fn player_message(&self, player: &str, message: &str) -> i32 {
    let Some(function) = self.table().player_message else { return PMC_MESSAGE_INVALID };
    let (Some(player), Some(message)) = (to_cstring(player), to_cstring(message)) else {
      return PMC_MESSAGE_INVALID;
    };
    unsafe { function(self.table().host, player.as_ptr(), message.as_ptr()) }
  }

  pub fn broadcast(&self, message: &str) -> i32 {
    let Some(function) = self.table().broadcast else { return PMC_MESSAGE_INVALID };
    let Some(message) = to_cstring(message) else { return PMC_MESSAGE_INVALID };
    unsafe { function(self.table().host, message.as_ptr()) }
  }

  pub fn player_count(&self) -> i32 {
    match self.table().player_count {
      Some(function) => unsafe { function(self.table().host) },
      None => 0,
    }
  }

  pub fn player_set_gamemode(&self, player: &str, gamemode: i32) -> i32 {
    let Some(function) = self.table().player_set_gamemode else { return PMC_PLAYER_UNSUPPORTED };
    let Some(player) = to_cstring(player) else { return PMC_PLAYER_INVALID };
    unsafe { function(self.table().host, player.as_ptr(), gamemode) }
  }

  pub fn player_set_health(&self, player: &str, health: f32) -> i32 {
    let Some(function) = self.table().player_set_health else { return PMC_PLAYER_UNSUPPORTED };
    let Some(player) = to_cstring(player) else { return PMC_PLAYER_INVALID };
    unsafe { function(self.table().host, player.as_ptr(), health) }
  }

  pub fn player_set_food(&self, player: &str, food: i32, saturation: f32) -> i32 {
    let Some(function) = self.table().player_set_food else { return PMC_PLAYER_UNSUPPORTED };
    let Some(player) = to_cstring(player) else { return PMC_PLAYER_INVALID };
    unsafe { function(self.table().host, player.as_ptr(), food, saturation) }
  }

  pub fn permission_register(&self, node: &str, default_value: i32) -> i32 {
    let Some(function) = self.table().permission_register else { return -1 };
    let Some(node) = to_cstring(node) else { return -1 };
    unsafe { function(self.table().host, node.as_ptr(), default_value) }
  }

  pub fn player_has_permission(&self, player: &str, node: &str) -> bool {
    let Some(function) = self.table().player_has_permission else { return false };
    let (Some(player), Some(node)) = (to_cstring(player), to_cstring(node)) else {
      return false;
    };
    unsafe { function(self.table().host, player.as_ptr(), node.as_ptr()) != 0 }
  }

  pub fn inventory_stack_get(&self, player: &str, slot: i32) -> Result<StackSnapshot, i32> {
    let function = self.table().inventory_stack_get.ok_or(-1)?;
    let player = to_cstring(player).ok_or(-1)?;
    let mut stack = pmc_item_stack {
      struct_size: std::mem::size_of::<pmc_item_stack>() as u32,
      ..unsafe { std::mem::zeroed() }
    };
    let mut enchantments: [pmc_item_enchantment; 32] = unsafe { std::mem::zeroed() };
    let rc = unsafe {
      function(
        self.table().host,
        player.as_ptr(),
        slot,
        &mut stack,
        enchantments.as_mut_ptr(),
        enchantments.len() as u32,
      )
    };
    if rc != 0 {
      return Err(rc);
    }
    let count = (stack.enchantment_count as usize).min(enchantments.len());
    let enchantments = enchantments[..count]
      .iter()
      .map(|entry| (array_string(&entry.name), entry.level))
      .collect();
    Ok(StackSnapshot {
      item: stack.item,
      count: stack.count,
      damage: stack.damage,
      max_stack_size: stack.max_stack_size,
      name: array_string(&stack.name),
      revision: stack.revision,
      enchantments,
    })
  }

  /// Queue an atomic stack replacement. Returns the ABI result and, when the
  /// host queued the write, its receipt. Check with `inventory_stack_status`.
  pub fn inventory_stack_replace(
    &self,
    player: &str,
    slot: i32,
    stack: &StackSpec,
  ) -> Result<(i32, u64), i32> {
    let function = self.table().inventory_stack_replace.ok_or(-1)?;
    let player = to_cstring(player).ok_or(-1)?;
    if stack.enchantments.len() > 32 {
      return Err(PMC_STACK_INVALID);
    }
    let name_bytes: Vec<u8> =
      stack.name.as_bytes().iter().copied().take_while(|b| *b != 0).take(63).collect();
    let mut raw = pmc_item_stack {
      struct_size: std::mem::size_of::<pmc_item_stack>() as u32,
      item: stack.item,
      count: stack.count,
      damage: stack.damage,
      max_stack_size: stack.max_stack_size,
      name: [0; 64],
      revision: stack.revision,
      enchantment_count: stack.enchantments.len() as u32,
    };
    for (i, byte) in name_bytes.into_iter().enumerate() {
      raw.name[i] = byte as c_char;
    }
    let mut enchantments: [pmc_item_enchantment; 32] = unsafe { std::mem::zeroed() };
    for (index, (enchantment_name, level)) in stack.enchantments.iter().enumerate() {
      let bytes: Vec<u8> = enchantment_name
        .as_bytes()
        .iter()
        .copied()
        .take_while(|b| *b != 0)
        .take(63)
        .collect();
      for (i, byte) in bytes.into_iter().enumerate() {
        enchantments[index].name[i] = byte as c_char;
      }
      enchantments[index].level = *level;
    }
    let mut receipt = 0u64;
    let rc = unsafe {
      function(
        self.table().host,
        player.as_ptr(),
        slot,
        &raw,
        enchantments.as_ptr(),
        stack.enchantments.len() as u32,
        &mut receipt,
      )
    };
    if rc == PMC_STACK_PENDING || rc == PMC_STACK_APPLIED {
      Ok((rc, receipt))
    } else {
      Err(rc)
    }
  }

  pub fn inventory_stack_status(&self, receipt: u64, consume: bool) -> i32 {
    match self.table().inventory_stack_status {
      Some(function) => unsafe {
        function(self.table().host, receipt, consume as c_int)
      },
      None => PMC_STACK_UNKNOWN_RECEIPT,
    }
  }
}

/// One live server event. Valid only for the callback that received it.
pub struct Event {
  raw: *mut pmc_event,
  ctx: Context,
}

impl Event {
  pub fn event_type(&self) -> u32 {
    unsafe { (*self.raw).r#type }
  }
  pub fn tick(&self) -> u64 {
    unsafe { (*self.raw).tick }
  }
  pub fn player(&self) -> &str {
    unsafe { cstr((*self.raw).player) }
  }
  pub fn message(&self) -> &str {
    unsafe { cstr((*self.raw).message) }
  }
  pub fn cancelable(&self) -> bool {
    unsafe { (*self.raw).cancelable != 0 }
  }
  pub fn is_cancelled(&self) -> bool {
    unsafe { (*self.raw).cancel != 0 }
  }
  /// Cancel the event when the host marked it cancelable.
  pub fn cancel(&mut self) {
    if self.cancelable() {
      unsafe { (*self.raw).cancel = 1 };
    }
  }
  pub fn reply(&self, message: &str) {
    let reply = unsafe { (*self.raw).reply };
    self.ctx.reply_raw(reply, message);
  }
  fn field<T>(&self, offset: usize) -> Option<&T> {
    if (unsafe { (*self.raw).struct_size } as usize) >= offset + std::mem::size_of::<T>() {
      Some(unsafe { &*((self.raw as *const u8).add(offset) as *const T) })
    } else {
      None
    }
  }
  pub fn block_x(&self) -> Option<i32> {
    self.field::<i32>(std::mem::offset_of!(pmc_event, block_x)).copied()
  }
  pub fn block_y(&self) -> Option<i32> {
    self.field::<i32>(std::mem::offset_of!(pmc_event, block_y)).copied()
  }
  pub fn block_z(&self) -> Option<i32> {
    self.field::<i32>(std::mem::offset_of!(pmc_event, block_z)).copied()
  }
  pub fn block(&self) -> Option<&str> {
    self
      .field::<*const c_char>(std::mem::offset_of!(pmc_event, block))
      .map(|value| unsafe { cstr(*value) })
  }
  pub fn previous(&self) -> Option<&str> {
    self
      .field::<*const c_char>(std::mem::offset_of!(pmc_event, previous))
      .map(|value| unsafe { cstr(*value) })
  }
  pub fn block_id(&self) -> Option<i32> {
    self.field::<i32>(std::mem::offset_of!(pmc_event, block_id)).copied()
  }
  pub fn item(&self) -> Option<&str> {
    self
      .field::<*const c_char>(std::mem::offset_of!(pmc_event, item))
      .map(|value| unsafe { cstr(*value) })
  }
  pub fn face(&self) -> Option<i32> {
    self.field::<i32>(std::mem::offset_of!(pmc_event, face)).copied()
  }
  pub fn entity_id(&self) -> Option<i32> {
    self.field::<i32>(std::mem::offset_of!(pmc_event, entity_id)).copied()
  }
  pub fn entity_type(&self) -> Option<&str> {
    self
      .field::<*const c_char>(std::mem::offset_of!(pmc_event, entity_type))
      .map(|value| unsafe { cstr(*value) })
  }
  pub fn entity_position(&self) -> Option<(f64, f64, f64)> {
    Some((
      *self.field::<f64>(std::mem::offset_of!(pmc_event, entity_x))?,
      *self.field::<f64>(std::mem::offset_of!(pmc_event, entity_y))?,
      *self.field::<f64>(std::mem::offset_of!(pmc_event, entity_z))?,
    ))
  }
  pub fn killer_entity_id(&self) -> Option<i32> {
    self
      .field::<i32>(std::mem::offset_of!(pmc_event, killer_entity_id))
      .copied()
  }
  pub fn killer_name(&self) -> Option<&str> {
    self
      .field::<*const c_char>(std::mem::offset_of!(pmc_event, killer_name))
      .map(|value| unsafe { cstr(*value) })
  }
  pub fn damage_type(&self) -> Option<&str> {
    self
      .field::<*const c_char>(std::mem::offset_of!(pmc_event, damage_type))
      .map(|value| unsafe { cstr(*value) })
  }
  pub fn damage_amount(&self) -> Option<f32> {
    self.field::<f32>(std::mem::offset_of!(pmc_event, damage_amount)).copied()
  }
  pub fn damage_attacker_entity_id(&self) -> Option<i32> {
    self
      .field::<i32>(std::mem::offset_of!(pmc_event, damage_attacker_entity_id))
      .copied()
  }
  pub fn damage_direct_entity_id(&self) -> Option<i32> {
    self
      .field::<i32>(std::mem::offset_of!(pmc_event, damage_direct_entity_id))
      .copied()
  }
}

/// One live command invocation. Owns copied strings, so it is safe to inspect
/// until the callback returns.
pub struct Command {
  ctx: Context,
  name: String,
  player: String,
  arguments: Vec<String>,
  reply: *mut pmc_reply,
}

impl Command {
  pub fn name(&self) -> &str {
    &self.name
  }
  pub fn player(&self) -> &str {
    &self.player
  }
  /// All command tokens, including the command name at index zero.
  pub fn arguments(&self) -> &[String] {
    &self.arguments
  }
  pub fn reply(&self, message: &str) {
    self.ctx.reply_raw(self.reply, message);
  }
}

struct EventSlot<F> {
  host: Weak<HostInner>,
  callback: F,
}
struct CommandSlot<F> {
  host: Weak<HostInner>,
  callback: F,
}
struct TaskSlot<F> {
  host: Weak<HostInner>,
  callback: F,
}
struct SuggestionSlot<F> {
  host: Weak<HostInner>,
  callback: F,
}

unsafe extern "C" fn event_trampoline<F>(data: *mut c_void, raw: *mut pmc_event)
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
    ctx.error("rust event callback panicked; exception contained");
  }
}

unsafe extern "C" fn command_trampoline<F>(data: *mut c_void, raw: *mut pmc_command)
where
  F: Fn(&Context, &mut Command) + Send + Sync + 'static,
{
  if data.is_null() || raw.is_null() {
    return;
  }
  let slot = &*(data as *const CommandSlot<F>);
  let Some(inner) = slot.host.upgrade() else { return };
  let ctx = Context { inner };
  if !ctx.is_active() {
    return;
  }
  let command = &*raw;
  let mut arguments = Vec::new();
  if command.argc > 0 && !command.argv.is_null() {
    for index in 0..command.argc as usize {
      arguments.push(unsafe { cstr(*command.argv.add(index)) }.to_owned());
    }
  }
  let mut command = Command {
    ctx: ctx.clone(),
    name: unsafe { cstr(command.name) }.to_owned(),
    player: unsafe { cstr(command.player) }.to_owned(),
    arguments,
    reply: command.reply,
  };
  if catch_unwind(AssertUnwindSafe(|| (slot.callback)(&ctx, &mut command))).is_err() {
    ctx.error("rust command callback panicked; exception contained");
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
    ctx.error("rust task callback panicked; exception contained");
  }
}

unsafe extern "C" fn suggestion_trampoline<F>(
  data: *mut c_void,
  request: *const pmc_command_suggestion_request,
  suggestions: *mut pmc_command_suggestion_list,
) -> c_int
where
  F: Fn(&SuggestionRequest) -> Vec<String> + Send + Sync + 'static,
{
  if data.is_null() || request.is_null() {
    return PMC_COMMAND_SUGGESTIONS_ERROR;
  }
  let slot = &*(data as *const SuggestionSlot<F>);
  let Some(inner) = slot.host.upgrade() else {
    return PMC_COMMAND_SUGGESTIONS_ERROR;
  };
  let ctx = Context { inner };
  if !ctx.is_active() {
    return PMC_COMMAND_SUGGESTIONS_ERROR;
  }
  let request = &*request;
  let mut completed = Vec::new();
  if request.completed_count > 0 && !request.completed_arguments.is_null() {
    for index in 0..request.completed_count as usize {
      completed.push(unsafe { cstr(*request.completed_arguments.add(index)) }.to_owned());
    }
  }
  let request = SuggestionRequest {
    player: unsafe { cstr(request.player) }.to_owned(),
    input: unsafe { cstr(request.input) }.to_owned(),
    cursor: request.cursor,
    argument_index: request.argument_index,
    partial: unsafe { cstr(request.partial) }.to_owned(),
    completed_arguments: completed,
  };
  let outcome = catch_unwind(AssertUnwindSafe(|| (slot.callback)(&request)));
  let values = match outcome {
    Ok(values) => values,
    Err(_) => {
      ctx.error("rust suggestion callback panicked; exception contained");
      return PMC_COMMAND_SUGGESTIONS_ERROR;
    }
  };
  if suggestions.is_null() {
    return PMC_COMMAND_SUGGESTIONS_FALLBACK;
  }
  let list = &mut *suggestions;
  let limit = (list.capacity as usize)
    .min(PMC_COMMAND_SUGGESTION_MAX_COUNT as usize)
    .min(values.len());
  let stride = PMC_COMMAND_SUGGESTION_MAX_BYTES as usize;
  let mut count = 0usize;
  for value in values.iter().take(limit) {
    let clean = value.split('\0').next().unwrap_or("");
    let mut end = clean.len().min(stride - 1);
    while !clean.is_char_boundary(end) {
      end -= 1;
    }
    let bytes = &clean.as_bytes()[..end];
    if bytes.is_empty() {
      continue;
    }
    let destination = list.values.as_mut_ptr().add(count * stride);
    for (index, byte) in bytes.iter().enumerate() {
      *destination.add(index) = *byte as c_char;
    }
    *destination.add(bytes.len()) = 0;
    count += 1;
  }
  list.count = count as u32;
  if count == 0 {
    PMC_COMMAND_SUGGESTIONS_FALLBACK
  } else {
    PMC_COMMAND_SUGGESTIONS_HANDLED
  }
}

extern "C" fn entity_visit(data: *mut c_void, entity: *const pmc_entity) {
  if data.is_null() || entity.is_null() {
    return;
  }
  let result = catch_unwind(AssertUnwindSafe(|| {
    if let Some(snapshot) = EntitySnapshot::from_raw(unsafe { &*entity }) {
      unsafe { (*(data as *mut Vec<EntitySnapshot>)).push(snapshot) };
    }
  }));
  let _ = result;
}

#[derive(Clone, Debug)]
pub struct SuggestionRequest {
  pub player: String,
  pub input: String,
  pub cursor: u32,
  pub argument_index: u32,
  pub partial: String,
  pub completed_arguments: Vec<String>,
}

#[derive(Clone, Debug)]
pub struct CommandNode {
  pub parent: u32,
  pub node_type: u32,
  pub name: String,
  pub flags: u32,
  pub min_integer: i64,
  pub max_integer: i64,
  pub min_decimal: f64,
  pub max_decimal: f64,
}

#[derive(Clone, Debug)]
pub struct CommandTree {
  pub name: String,
  pub aliases: Vec<String>,
  pub nodes: Vec<CommandNode>,
  pub flags: u32,
  pub op_level: i32,
  pub permission: Option<String>,
}

#[derive(Clone, Debug)]
pub struct PlayerSnapshot {
  pub struct_size: u32,
  pub name: String,
  pub x: f64,
  pub y: f64,
  pub z: f64,
  pub yaw: f32,
  pub pitch: f32,
  pub gamemode: i32,
  pub health: f32,
  pub entity_id: i32,
  pub vx: f64,
  pub vy: f64,
  pub vz: f64,
}

impl PlayerSnapshot {
  fn from_raw(raw: &pmc_player) -> Self {
    let has_velocity = raw_has::<f64>(raw.struct_size, std::mem::offset_of!(pmc_player, vx))
      && raw_has::<f64>(raw.struct_size, std::mem::offset_of!(pmc_player, vy))
      && raw_has::<f64>(raw.struct_size, std::mem::offset_of!(pmc_player, vz));
    Self {
      struct_size: raw.struct_size,
      name: array_string(&raw.name),
      x: raw.x,
      y: raw.y,
      z: raw.z,
      yaw: raw.yaw,
      pitch: raw.pitch,
      gamemode: raw.gamemode,
      health: raw.health,
      entity_id: raw.entity_id,
      vx: if has_velocity { raw.vx } else { 0.0 },
      vy: if has_velocity { raw.vy } else { 0.0 },
      vz: if has_velocity { raw.vz } else { 0.0 },
    }
  }
}

#[derive(Clone, Debug)]
pub struct EntitySnapshot {
  pub struct_size: u32,
  pub entity_id: i32,
  pub type_id: i32,
  pub r#type: String,
  pub name: String,
  pub x: f64,
  pub y: f64,
  pub z: f64,
  pub health: f32,
  pub age: i32,
  pub vx: f64,
  pub vy: f64,
  pub vz: f64,
  pub yaw: f32,
  pub pitch: f32,
}

impl EntitySnapshot {
  fn from_raw(raw: &pmc_entity) -> Option<Self> {
    let base = std::mem::offset_of!(pmc_entity, age) + std::mem::size_of::<i32>();
    if (raw.struct_size as usize) < base {
      return None;
    }
    let has_velocity = raw_has::<f64>(raw.struct_size, std::mem::offset_of!(pmc_entity, vx))
      && raw_has::<f64>(raw.struct_size, std::mem::offset_of!(pmc_entity, vy))
      && raw_has::<f64>(raw.struct_size, std::mem::offset_of!(pmc_entity, vz));
    let has_facing = raw_has::<f32>(raw.struct_size, std::mem::offset_of!(pmc_entity, yaw))
      && raw_has::<f32>(raw.struct_size, std::mem::offset_of!(pmc_entity, pitch));
    Some(Self {
      struct_size: raw.struct_size,
      entity_id: raw.entity_id,
      type_id: raw.type_id,
      r#type: array_string(&raw.r#type),
      name: array_string(&raw.name),
      x: raw.x,
      y: raw.y,
      z: raw.z,
      health: raw.health,
      age: raw.age,
      vx: if has_velocity { raw.vx } else { 0.0 },
      vy: if has_velocity { raw.vy } else { 0.0 },
      vz: if has_velocity { raw.vz } else { 0.0 },
      yaw: if has_facing { raw.yaw } else { 0.0 },
      pitch: if has_facing { raw.pitch } else { 0.0 },
    })
  }
}

#[derive(Clone, Debug)]
pub struct ItemSnapshot {
  pub struct_size: u32,
  pub item: i32,
  pub count: i32,
  pub damage: i32,
  pub max_stack_size: i32,
  pub name: String,
}

impl ItemSnapshot {
  fn from_raw(raw: &pmc_item) -> Self {
    Self {
      struct_size: raw.struct_size,
      item: raw.item,
      count: raw.count,
      damage: raw.damage,
      max_stack_size: raw.max_stack_size,
      name: array_string(&raw.name),
    }
  }
}

#[derive(Clone, Debug)]
pub struct StackSnapshot {
  pub item: i32,
  pub count: i32,
  pub damage: i32,
  pub max_stack_size: i32,
  pub name: String,
  pub revision: u64,
  pub enchantments: Vec<(String, i32)>,
}

#[derive(Clone, Debug, Default)]
pub struct StackSpec {
  pub item: i32,
  pub count: i32,
  pub damage: i32,
  pub max_stack_size: i32,
  pub name: String,
  pub revision: u64,
  pub enchantments: Vec<(String, i32)>,
}

/// Lifecycle contract implemented by mods. The attribute macro
/// `#[plusmc::server_mod]` generates this implementation from inherent
/// `new`, optional `enable`/`disable`/`unload`, and marked handlers.
pub trait ServerMod: Sized + Send + 'static {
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

struct Runtime<M: ServerMod> {
  ctx: Context,
  module: Arc<Mutex<M>>,
}

static REFUSED: Mutex<Vec<Context>> = Mutex::new(Vec::new());

fn retain_refused(ctx: Context) {
  lock(&REFUSED).push(ctx);
}

/// C ABI entry callbacks used by `export_server_mod!`.
pub mod entry {
  use super::*;

  pub unsafe extern "C" fn load<M: ServerMod>(
    api: *const pmc_host_api,
    plugin_data: *mut *mut c_void,
  ) -> c_int {
    if plugin_data.is_null() {
      return -1;
    }
    *plugin_data = ptr::null_mut();
    let ctx = match Context::from_table(api) {
      Ok(ctx) => ctx,
      Err(error) => {
        if !api.is_null() {
          let table = &*api;
          if table.abi_version == PMC_PLUGIN_ABI_VERSION && table.struct_size >= 16 {
            if let Some(log) = table.log {
              if let Some(message) = to_cstring(&format!("rust plugin refused: {error}")) {
                log(table.host, PMC_LOG_ERROR, message.as_ptr());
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
        *plugin_data = Box::into_raw(runtime) as *mut c_void;
        0
      }
      Ok(Err(error)) => {
        ctx.deactivate();
        ctx.error(&format!("rust plugin load refused: {error}"));
        retain_refused(ctx);
        -1
      }
      Err(_) => {
        ctx.deactivate();
        ctx.error("rust plugin load panicked; refused");
        retain_refused(ctx);
        -1
      }
    }
  }

  pub unsafe extern "C" fn enable<M: ServerMod>(plugin_data: *mut c_void) {
    if plugin_data.is_null() {
      return;
    }
    let runtime = &*(plugin_data as *const Runtime<M>);
    let outcome = catch_unwind(AssertUnwindSafe(|| {
      let mut module = lock(&runtime.module);
      M::enable(&mut module, &runtime.ctx);
    }));
    if outcome.is_err() {
      runtime.ctx.deactivate();
      runtime.ctx.error("rust mod enable panicked; callbacks deactivated");
    }
  }

  pub unsafe extern "C" fn disable<M: ServerMod>(plugin_data: *mut c_void) {
    if plugin_data.is_null() {
      return;
    }
    let runtime = &*(plugin_data as *const Runtime<M>);
    runtime.ctx.deactivate();
    let outcome = catch_unwind(AssertUnwindSafe(|| {
      let mut module = lock(&runtime.module);
      M::disable(&mut module, &runtime.ctx);
    }));
    if outcome.is_err() {
      runtime.ctx.error("rust mod disable panicked; exception contained");
    }
  }

  pub unsafe extern "C" fn unload<M: ServerMod>(plugin_data: *mut c_void) {
    if plugin_data.is_null() {
      return;
    }
    let runtime = Box::from_raw(plugin_data as *mut Runtime<M>);
    runtime.ctx.deactivate();
    let ctx = runtime.ctx.clone();
    let outcome = catch_unwind(AssertUnwindSafe(|| {
      let mut module = lock(&runtime.module);
      M::unload(&mut module, &ctx);
    }));
    if outcome.is_err() {
      ctx.error("rust mod unload panicked; exception contained");
    }
  }
}

/// Wrapper used by generated descriptors so a process-level `pmc_plugin`
/// containing raw pointers can live in a read-only static.
pub struct SyncPlugin(pub pmc_plugin);
unsafe impl Sync for SyncPlugin {}

#[macro_export]
macro_rules! export_server_mod {
  ($ty:ty, $name:expr, $version:expr, $author:expr, $description:expr) => {
    #[doc(hidden)]
    static __PLUSMC_SERVER_DESCRIPTOR: $crate::server::SyncPlugin =
      $crate::server::SyncPlugin($crate::abi::pmc_plugin {
        struct_size: ::core::mem::size_of::<$crate::abi::pmc_plugin>() as u32,
        abi_version: $crate::abi::PMC_PLUGIN_ABI_VERSION,
        name: concat!($name, "\0").as_ptr() as *const ::core::ffi::c_char,
        version: concat!($version, "\0").as_ptr() as *const ::core::ffi::c_char,
        author: concat!($author, "\0").as_ptr() as *const ::core::ffi::c_char,
        description: concat!($description, "\0").as_ptr() as *const ::core::ffi::c_char,
        on_load: ::core::option::Option::Some($crate::server::entry::load::<$ty>),
        on_enable: ::core::option::Option::Some($crate::server::entry::enable::<$ty>),
        on_disable: ::core::option::Option::Some($crate::server::entry::disable::<$ty>),
        on_unload: ::core::option::Option::Some($crate::server::entry::unload::<$ty>),
      });

    #[no_mangle]
    pub extern "C" fn pmc_plugin_entry() -> *const $crate::abi::pmc_plugin {
      &__PLUSMC_SERVER_DESCRIPTOR.0
    }
  };
}
