//! Raw server plugin ABI 1, mirroring `src/pluginapi/plugin.h`.
//!
//! Layouts must match the C header byte for byte. `tests/layout.rs` pins the
//! sizes and field offsets, and `tests/rust_sdk_test.py` compares them with a
//! C++ program compiled against the real header.
use std::ffi::{c_char, c_int, c_void};

pub const PMC_PLUGIN_ABI_VERSION: u32 = 1;
pub const PMC_PLUGIN_MANIFEST_API: c_int = 1;

pub const PMC_LOG_DEBUG: c_int = 0;
pub const PMC_LOG_INFO: c_int = 1;
pub const PMC_LOG_WARN: c_int = 2;
pub const PMC_LOG_ERROR: c_int = 3;

pub const PMC_EVENT_SERVER_START: u32 = 1;
pub const PMC_EVENT_SERVER_STOP: u32 = 2;
pub const PMC_EVENT_TICK: u32 = 3;
pub const PMC_EVENT_PLAYER_CHAT: u32 = 10;
pub const PMC_EVENT_PLAYER_JOIN: u32 = 11;
pub const PMC_EVENT_PLAYER_LEAVE: u32 = 12;
pub const PMC_EVENT_BLOCK_PLACE: u32 = 20;
pub const PMC_EVENT_BLOCK_BREAK: u32 = 21;
pub const PMC_EVENT_ITEM_USE_ON: u32 = 30;
pub const PMC_EVENT_ITEM_USE: u32 = 31;
pub const PMC_EVENT_ENTITY_DEATH: u32 = 40;
pub const PMC_EVENT_PLAYER_DEATH: u32 = 41;
pub const PMC_EVENT_PLAYER_DAMAGE: u32 = 42;

pub const PMC_COMMAND_SUGGESTION_MAX_COUNT: u32 = 64;
pub const PMC_COMMAND_SUGGESTION_MAX_BYTES: u32 = 256;

pub const PMC_COMMAND_SUGGESTIONS_ERROR: c_int = -1;
pub const PMC_COMMAND_SUGGESTIONS_FALLBACK: c_int = 0;
pub const PMC_COMMAND_SUGGESTIONS_HANDLED: c_int = 1;

pub const PMC_COMMAND_LITERAL: u32 = 0;
pub const PMC_COMMAND_BOOL: u32 = 1;
pub const PMC_COMMAND_INT32: u32 = 2;
pub const PMC_COMMAND_INT64: u32 = 3;
pub const PMC_COMMAND_FLOAT: u32 = 4;
pub const PMC_COMMAND_DOUBLE: u32 = 5;
pub const PMC_COMMAND_WORD: u32 = 6;
pub const PMC_COMMAND_QUOTED: u32 = 7;
pub const PMC_COMMAND_GREEDY: u32 = 8;

pub const PMC_COMMAND_EXECUTABLE: u32 = 1;
pub const PMC_COMMAND_HAS_MIN: u32 = 2;
pub const PMC_COMMAND_HAS_MAX: u32 = 4;

pub const PMC_STACK_APPLIED: c_int = 0;
pub const PMC_STACK_PENDING: c_int = 1;
pub const PMC_STACK_NO_PLAYER: c_int = -1;
pub const PMC_STACK_INVALID: c_int = -2;
pub const PMC_STACK_UNKNOWN_ITEM: c_int = -3;
pub const PMC_STACK_FAILED: c_int = -4;
pub const PMC_STACK_STALE: c_int = -5;
pub const PMC_STACK_BUFFER_TOO_SMALL: c_int = -6;
pub const PMC_STACK_LIMIT: c_int = -7;
pub const PMC_STACK_CANCELLED: c_int = -8;
pub const PMC_STACK_UNKNOWN_RECEIPT: c_int = -9;

pub const PMC_INVENTORY_OK: c_int = 0;
pub const PMC_INVENTORY_NO_PLAYER: c_int = -1;
pub const PMC_INVENTORY_OUT_OF_RANGE: c_int = -2;
pub const PMC_INVENTORY_UNKNOWN_ITEM: c_int = -3;
pub const PMC_INVENTORY_WRITE_FAILED: c_int = -4;

pub const PMC_ENTITY_OK: c_int = 0;
pub const PMC_ENTITY_NOT_FOUND: c_int = -1;
pub const PMC_ENTITY_UNSUPPORTED: c_int = -2;
pub const PMC_ENTITY_INVALID: c_int = -3;
pub const PMC_ENTITY_REFUSED: c_int = -4;

pub const PMC_BLOCK_OK: c_int = 0;
pub const PMC_BLOCK_NO_WORLD: c_int = -1;
pub const PMC_BLOCK_OUT_OF_RANGE: c_int = -2;
pub const PMC_BLOCK_UNKNOWN_STATE: c_int = -3;
pub const PMC_BLOCK_WRITE_FAILED: c_int = -4;

pub const PMC_WEATHER_CLEAR: c_int = 0;
pub const PMC_WEATHER_RAIN: c_int = 1;
pub const PMC_WEATHER_THUNDER: c_int = 2;

pub const PMC_WORLD_OK: c_int = 0;
pub const PMC_WORLD_NO_WORLD: c_int = -1;
pub const PMC_WORLD_INVALID: c_int = -2;

pub const PMC_MESSAGE_OK: c_int = 0;
pub const PMC_MESSAGE_NO_PLAYER: c_int = -1;
pub const PMC_MESSAGE_INVALID: c_int = -2;

pub const PMC_PLAYER_OK: c_int = 0;
pub const PMC_PLAYER_NO_PLAYER: c_int = -1;
pub const PMC_PLAYER_UNSUPPORTED: c_int = -2;
pub const PMC_PLAYER_INVALID: c_int = -3;
pub const PMC_PLAYER_REFUSED: c_int = -4;

pub const PMC_CONFIG_OK: c_int = 0;
pub const PMC_CONFIG_INVALID: c_int = -1;
pub const PMC_CONFIG_IO: c_int = -2;

pub const PMC_PERMISSION_DEFAULT_DENY: c_int = 0;
pub const PMC_PERMISSION_DEFAULT_ALLOW: c_int = 1;
pub const PMC_PERMISSION_DEFAULT_OPERATOR: c_int = 2;

pub const PMC_PERMISSION_DEFER: c_int = -1;
pub const PMC_PERMISSION_DENY: c_int = 0;
pub const PMC_PERMISSION_ALLOW: c_int = 1;

#[repr(C)]
pub struct pmc_host {
  _private: [u8; 0],
}
#[repr(C)]
pub struct pmc_reply {
  _private: [u8; 0],
}

pub type pmc_event_fn = Option<unsafe extern "C" fn(plugin_data: *mut c_void, event: *mut pmc_event)>;
pub type pmc_command_fn =
  Option<unsafe extern "C" fn(plugin_data: *mut c_void, command: *mut pmc_command)>;
pub type pmc_task_fn = Option<unsafe extern "C" fn(plugin_data: *mut c_void)>;
pub type pmc_entity_fn =
  Option<unsafe extern "C" fn(plugin_data: *mut c_void, entity: *const pmc_entity)>;
pub type pmc_command_suggestions_fn = Option<
  unsafe extern "C" fn(
    plugin_data: *mut c_void,
    request: *const pmc_command_suggestion_request,
    suggestions: *mut pmc_command_suggestion_list,
  ) -> c_int,
>;

#[repr(C)]
pub struct pmc_command_suggestion_request {
  pub struct_size: u32,
  pub player: *const c_char,
  pub input: *const c_char,
  pub cursor: u32,
  pub argument_index: u32,
  pub partial: *const c_char,
  pub completed_count: u32,
  pub completed_arguments: *const *const c_char,
}

#[repr(C)]
pub struct pmc_command_suggestion_list {
  pub struct_size: u32,
  pub capacity: u32,
  pub count: u32,
  pub values: [c_char; (PMC_COMMAND_SUGGESTION_MAX_COUNT * PMC_COMMAND_SUGGESTION_MAX_BYTES) as usize],
}

#[repr(C)]
pub struct pmc_event {
  pub struct_size: u32,
  pub r#type: u32,
  pub cancelable: c_int,
  pub cancel: c_int,
  pub player: *const c_char,
  pub message: *const c_char,
  pub tick: u64,
  pub reply: *mut pmc_reply,
  pub block_x: i32,
  pub block_y: i32,
  pub block_z: i32,
  pub block: *const c_char,
  pub previous: *const c_char,
  pub block_id: i32,
  pub item: *const c_char,
  pub face: i32,
  pub entity_id: i32,
  pub entity_type: *const c_char,
  pub entity_x: f64,
  pub entity_y: f64,
  pub entity_z: f64,
  pub killer_entity_id: i32,
  pub killer_name: *const c_char,
  pub damage_type: *const c_char,
  pub damage_amount: f32,
  pub damage_attacker_entity_id: i32,
  pub damage_direct_entity_id: i32,
}

#[repr(C)]
pub struct pmc_command {
  pub struct_size: u32,
  pub name: *const c_char,
  pub argc: c_int,
  pub argv: *const *const c_char,
  pub player: *const c_char,
  pub reply: *mut pmc_reply,
}

#[repr(C)]
pub struct pmc_command_node {
  pub struct_size: u32,
  pub parent: u32,
  pub r#type: u32,
  pub name: *const c_char,
  pub flags: u32,
  pub min_integer: i64,
  pub max_integer: i64,
  pub min_decimal: f64,
  pub max_decimal: f64,
}

#[repr(C)]
pub struct pmc_command_tree {
  pub struct_size: u32,
  pub name: *const c_char,
  pub aliases: *const *const c_char,
  pub alias_count: u32,
  pub nodes: *const pmc_command_node,
  pub node_count: u32,
  pub flags: u32,
  pub op_level: i32,
  pub permission: *const c_char,
  pub callback: pmc_command_fn,
  pub plugin_data: *mut c_void,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct pmc_player {
  pub struct_size: u32,
  pub name: [c_char; 64],
  pub x: f64,
  pub y: f64,
  pub z: f64,
  pub yaw: f32,
  pub pitch: f32,
  pub gamemode: c_int,
  pub health: f32,
  pub entity_id: i32,
  pub vx: f64,
  pub vy: f64,
  pub vz: f64,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct pmc_entity {
  pub struct_size: u32,
  pub entity_id: i32,
  pub type_id: i32,
  pub r#type: [c_char; 64],
  pub name: [c_char; 64],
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

#[repr(C)]
#[derive(Clone, Copy)]
pub struct pmc_item {
  pub struct_size: u32,
  pub item: i32,
  pub count: i32,
  pub damage: i32,
  pub max_stack_size: i32,
  pub name: [c_char; 64],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct pmc_item_enchantment {
  pub name: [c_char; 64],
  pub level: i32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct pmc_item_stack {
  pub struct_size: u32,
  pub item: i32,
  pub count: i32,
  pub damage: i32,
  pub max_stack_size: i32,
  pub name: [c_char; 64],
  pub revision: u64,
  pub enchantment_count: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct pmc_host_api {
  pub struct_size: u32,
  pub abi_version: u32,
  pub host: *mut c_void,
  pub log: Option<unsafe extern "C" fn(host: *mut c_void, level: c_int, message: *const c_char)>,
  pub on: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      event_type: u32,
      function: pmc_event_fn,
      plugin_data: *mut c_void,
    ) -> c_int,
  >,
  pub command: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      name: *const c_char,
      usage: *const c_char,
      function: pmc_command_fn,
      plugin_data: *mut c_void,
    ) -> c_int,
  >,
  pub reply: Option<
    unsafe extern "C" fn(host: *mut c_void, reply: *mut pmc_reply, message: *const c_char),
  >,
  pub schedule: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      delay_ticks: u32,
      repeat_ticks: u32,
      function: pmc_task_fn,
      plugin_data: *mut c_void,
    ) -> u64,
  >,
  pub cancel: Option<unsafe extern "C" fn(host: *mut c_void, task_id: u64) -> c_int>,
  pub tick_count: Option<unsafe extern "C" fn(host: *mut c_void) -> u64>,
  pub server_version: Option<unsafe extern "C" fn(host: *mut c_void) -> *const c_char>,
  pub player_get: Option<
    unsafe extern "C" fn(host: *mut c_void, name: *const c_char, out: *mut pmc_player) -> c_int,
  >,
  pub world_block: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      x: i32,
      y: i32,
      z: i32,
      out: *mut c_char,
      capacity: u32,
    ) -> c_int,
  >,
  pub world_biome: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      x: i32,
      y: i32,
      z: i32,
      out: *mut c_char,
      capacity: u32,
    ) -> c_int,
  >,
  pub world_set_block: Option<
    unsafe extern "C" fn(host: *mut c_void, x: i32, y: i32, z: i32, state: *const c_char) -> c_int,
  >,
  pub entities: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      function: pmc_entity_fn,
      plugin_data: *mut c_void,
    ) -> c_int,
  >,
  pub inventory_get: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      player: *const c_char,
      slot: i32,
      out: *mut pmc_item,
    ) -> c_int,
  >,
  pub inventory_set: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      player: *const c_char,
      slot: i32,
      item: *const c_char,
      count: i32,
    ) -> c_int,
  >,
  pub entity_despawn:
    Option<unsafe extern "C" fn(host: *mut c_void, entity_id: i32) -> c_int>,
  pub entity_damage:
    Option<unsafe extern "C" fn(host: *mut c_void, entity_id: i32, amount: f32) -> c_int>,
  pub entity_teleport: Option<
    unsafe extern "C" fn(host: *mut c_void, entity_id: i32, x: f64, y: f64, z: f64) -> c_int,
  >,
  pub entity_get: Option<
    unsafe extern "C" fn(host: *mut c_void, entity_id: i32, out: *mut pmc_entity) -> c_int,
  >,
  pub data_dir: Option<unsafe extern "C" fn(host: *mut c_void) -> *const c_char>,
  pub config_string:
    Option<unsafe extern "C" fn(host: *mut c_void, key: *const c_char) -> *const c_char>,
  pub config_int: Option<
    unsafe extern "C" fn(host: *mut c_void, key: *const c_char, fallback: i64) -> i64,
  >,
  pub config_bool: Option<
    unsafe extern "C" fn(host: *mut c_void, key: *const c_char, fallback: c_int) -> c_int,
  >,
  pub schedule_async: Option<
    unsafe extern "C" fn(host: *mut c_void, function: pmc_task_fn, data: *mut c_void) -> u64,
  >,
  pub command_level: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      name: *const c_char,
      usage: *const c_char,
      op_level: c_int,
      function: pmc_command_fn,
      data: *mut c_void,
    ) -> c_int,
  >,
  pub player_op_level:
    Option<unsafe extern "C" fn(host: *mut c_void, name: *const c_char) -> c_int>,
  pub world_time: Option<unsafe extern "C" fn(host: *mut c_void) -> i64>,
  pub world_set_time: Option<unsafe extern "C" fn(host: *mut c_void, ticks: i64) -> c_int>,
  pub world_weather: Option<unsafe extern "C" fn(host: *mut c_void) -> c_int>,
  pub world_set_weather:
    Option<unsafe extern "C" fn(host: *mut c_void, weather: c_int, duration_ticks: i32) -> c_int>,
  pub player_message: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      player: *const c_char,
      message: *const c_char,
    ) -> c_int,
  >,
  pub broadcast:
    Option<unsafe extern "C" fn(host: *mut c_void, message: *const c_char) -> c_int>,
  pub player_count: Option<unsafe extern "C" fn(host: *mut c_void) -> c_int>,
  pub player_set_gamemode: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      player: *const c_char,
      gamemode: c_int,
    ) -> c_int,
  >,
  pub player_set_health: Option<
    unsafe extern "C" fn(host: *mut c_void, player: *const c_char, health: f32) -> c_int,
  >,
  pub player_set_food: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      player: *const c_char,
      food: c_int,
      saturation: f32,
    ) -> c_int,
  >,
  pub entity_find: Option<
    unsafe extern "C" fn(host: *mut c_void, name: *const c_char, out: *mut pmc_entity) -> c_int,
  >,
  pub config_set_string: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      key: *const c_char,
      value: *const c_char,
    ) -> c_int,
  >,
  pub config_set_int: Option<
    unsafe extern "C" fn(host: *mut c_void, key: *const c_char, value: i64) -> c_int,
  >,
  pub config_set_bool:
    Option<unsafe extern "C" fn(host: *mut c_void, key: *const c_char, value: c_int) -> c_int>,
  pub permission_register: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      node: *const c_char,
      default_value: c_int,
    ) -> c_int,
  >,
  pub player_has_permission: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      player: *const c_char,
      node: *const c_char,
    ) -> c_int,
  >,
  pub command_permission: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      name: *const c_char,
      usage: *const c_char,
      node: *const c_char,
      function: pmc_command_fn,
      plugin_data: *mut c_void,
    ) -> c_int,
  >,
  pub command_suggestions: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      name: *const c_char,
      function: pmc_command_suggestions_fn,
      plugin_data: *mut c_void,
    ) -> c_int,
  >,
  pub command_tree:
    Option<unsafe extern "C" fn(host: *mut c_void, tree: *const pmc_command_tree) -> c_int>,
  pub config_json:
    Option<unsafe extern "C" fn(host: *mut c_void, pointer: *const c_char) -> *const c_char>,
  pub config_set_json: Option<
    unsafe extern "C" fn(host: *mut c_void, pointer: *const c_char, json: *const c_char) -> c_int,
  >,
  pub inventory_stack_get: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      player: *const c_char,
      slot: i32,
      out: *mut pmc_item_stack,
      enchantments: *mut pmc_item_enchantment,
      capacity: u32,
    ) -> c_int,
  >,
  pub inventory_stack_replace: Option<
    unsafe extern "C" fn(
      host: *mut c_void,
      player: *const c_char,
      slot: i32,
      stack: *const pmc_item_stack,
      enchantments: *const pmc_item_enchantment,
      count: u32,
      receipt: *mut u64,
    ) -> c_int,
  >,
  pub inventory_stack_status: Option<
    unsafe extern "C" fn(host: *mut c_void, receipt: u64, consume: c_int) -> c_int,
  >,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct pmc_plugin {
  pub struct_size: u32,
  pub abi_version: u32,
  pub name: *const c_char,
  pub version: *const c_char,
  pub author: *const c_char,
  pub description: *const c_char,
  pub on_load:
    Option<unsafe extern "C" fn(api: *const pmc_host_api, plugin_data: *mut *mut c_void) -> c_int>,
  pub on_enable: Option<unsafe extern "C" fn(plugin_data: *mut c_void)>,
  pub on_disable: Option<unsafe extern "C" fn(plugin_data: *mut c_void)>,
  pub on_unload: Option<unsafe extern "C" fn(plugin_data: *mut c_void)>,
}
