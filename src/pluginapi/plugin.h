// +MC native plugin ABI, version 1.
//
// This header is the *only* thing a plugin has to compile against. It is a C
// ABI on purpose: a .so/.dylib built once keeps loading across engine builds
// that share ABI 1, and the compiler/language a plugin is written in does not
// have to match the server's.
//
// Stability: `PMC_PLUGIN_ABI_VERSION` (and the `api` key in the plugin's
// manifest) names this layout. Adding a field to the end of a struct is a
// compatible change when the struct starts with `struct_size`; removing or
// re-ordering one is not, and moves the version. The host reads at most
// `struct_size` bytes of a descriptor and hands the plugin a host table whose
// own `struct_size` a newer host may grow.
//
// Threading contract (the part a plugin cannot discover by itself):
//
//   * `on_load` and `on_enable` run once, on the thread that started the
//     server, before the first event is delivered.
//   * `PMC_EVENT_TICK` and every scheduler callback run on the server's tick
//     loop thread.
//   * `PMC_EVENT_PLAYER_CHAT` and every command callback run on the *session*
//     thread that owns the player's connection. Several players mean several
//     threads: handlers for different players may run concurrently.
//   * `on_disable` and `on_unload` run on the main thread after the tick loop
//     has stopped.
//
// A handler must be quick and must not block (a session thread is also the
// connection's reader). The host serialises its own registries, so the host
// API may be called from any of those threads; a plugin's own state needs its
// own locking where two session threads can reach it. An exception escaping a
// C++ callback is caught by the host, logged, and the plugin stays loaded —
// but it is a bug, not a mechanism.
#ifndef PLUSMC_PLUGIN_H
#define PLUSMC_PLUGIN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Bumped when this layout changes incompatibly. A plugin built against a
// different value is refused at load with a line naming both numbers.
#define PMC_PLUGIN_ABI_VERSION 1u

// The manifest key `api` has to match the host's ABI version.
#define PMC_PLUGIN_MANIFEST_API 1

#if defined(_WIN32)
#define PMC_PLUGIN_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define PMC_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define PMC_PLUGIN_EXPORT
#endif

enum pmc_log_level { PMC_LOG_DEBUG = 0, PMC_LOG_INFO = 1, PMC_LOG_WARN = 2, PMC_LOG_ERROR = 3 };

enum pmc_event_type {
  // After every plugin is loaded and enabled, once per process.
  PMC_EVENT_SERVER_START = 1,
  // Before any plugin is disabled or unloaded, once per process.
  PMC_EVENT_SERVER_STOP = 2,
  // Once per scheduler pump (the tick loop), with `tick` set to the server's
  // tick count. Cheap with no listeners: the host does not build an event.
  PMC_EVENT_TICK = 3,
  // A chat line from a player, before it is relayed to anyone. `player` is the
  // sender's name, `message` the raw text and `reply` a handle that answers the
  // sender. Cancelable: setting `cancel` drops the broadcast (and the log line)
  // for everyone, which is how a plugin implements muted players or a chat
  // filter. A slash command never reaches this event: it is a command.
  PMC_EVENT_PLAYER_CHAT = 10
};

typedef struct pmc_host pmc_host;
// Opaque handle for answering the player (or the console) an event or command
// came from. Pass it back to `pmc_host_api::reply`.
typedef struct pmc_reply pmc_reply;

typedef struct pmc_event {
  // sizeof(pmc_event) as the plugin's header saw it.
  uint32_t struct_size;
  uint32_t type;      // enum pmc_event_type
  int cancelable;     // 1 when `cancel` is honoured for this type
  int cancel;         // handler sets this to 1 to cancel
  const char* player; // may be NULL (server events, scheduler)
  const char* message;
  uint64_t tick;    // PMC_EVENT_TICK: the server's tick count
  pmc_reply* reply; // may be NULL; valid only during the handler
} pmc_event;

typedef struct pmc_command {
  uint32_t struct_size;
  const char* name;        // lower-case, no leading '/'
  int argc;                // number of tokens, argv[0] is the name
  const char* const* argv; // valid only during the handler
  const char* player;      // who typed it
  pmc_reply* reply;
} pmc_command;

typedef void (*pmc_event_fn)(void* plugin_data, pmc_event* event);
typedef void (*pmc_command_fn)(void* plugin_data, pmc_command* command);
typedef void (*pmc_task_fn)(void* plugin_data);

// A player currently in play, as a *snapshot*: the fields are copied under the
// host's own lock, so a player who leaves mid-read cannot dangle a pointer at
// the plugin. `struct_size` is sizeof(pmc_player) as the plugin's header saw
// it; the host fills only the bytes the caller declares.
//
typedef struct pmc_player {
  uint32_t struct_size;
  char name[64]; // NUL-terminated, the server's spelling
  double x, y, z;
  float yaw, pitch; // degrees
  int gamemode;     // 0 survival, 1 creative, 2 adventure, 3 spectator
  float health;
  int32_t entity_id;
} pmc_player;

// The host table a plugin is given in `on_load`. Every function is safe to
// call from the plugin's handlers.
typedef struct pmc_host_api {
  // sizeof(pmc_host_api) as the *host* built it. A plugin only reads fields
  // it knows about, so a host with a larger table stays compatible.
  uint32_t struct_size;
  uint32_t abi_version;
  void* host; // opaque, pass back as the first argument

  // Write a line to the server log. Prefixed with the plugin's name.
  void (*log)(void* host, int level, const char* message);

  // Subscribe to an event type. Allowed while on_load/on_enable runs; returns
  // 0 on success, -1 on an unknown type or when the host is not inside a
  // lifecycle callback. Unsubscribing is by unloading the plugin.
  int (*on)(void* host, uint32_t event_type, pmc_event_fn fn, void* plugin_data);

  // Register a command by its bare name (`greet`, not `/greet`). Built-in
  // commands keep precedence: a plugin is only consulted for a line no
  // built-in accepted. Returns 0 on success, -1 if the name is already taken.
  int (*command)(void* host, const char* name, const char* usage, pmc_command_fn fn,
                 void* plugin_data);

  // Answer the player an event or command came from. `reply` may be NULL (a
  // tick or scheduler callback has no player), in which case nothing is sent;
  // `message` must be NUL-terminated and is copied by the host.
  void (*reply)(void* host, pmc_reply* reply, const char* message);

  // Run `fn` on the tick loop after `delay_ticks` server ticks, and every
  // `repeat_ticks` after that when it is non-zero. A delay of 0 means "the
  // next pump". Returns a non-zero id usable with `cancel`, or 0 on failure.
  uint64_t (*schedule)(void* host, uint32_t delay_ticks, uint32_t repeat_ticks, pmc_task_fn fn,
                       void* plugin_data);
  int (*cancel)(void* host, uint64_t task_id);

  // The current server tick count (monotonic, starts near 0).
  uint64_t (*tick_count)(void* host);

  // The engine version string, e.g. "plusmc 0.6.0 (protocol 776)".
  const char* (*server_version)(void* host);

  // ---- world & player accessors (ABI 1, appended) -------------------------
  //
  // A snapshot of a player currently in play, looked up by name
  // (case-insensitive). `out->struct_size` must be at least
  // `sizeof(pmc_player)` (a larger caller keeps its own value). Returns 0 on
  // success, -1 when no such player is connected or the struct is too small.
  // Safe from any handler thread; the answer is a copy, not a live handle.
  int (*player_get)(void* host, const char* name, pmc_player* out);

  // The canonical state name at a world position, e.g.
  // "minecraft:oak_stairs[facing=east,half=bottom]" (properties in the disk's
  // sorted form). `out` is NUL-terminated and truncated to `capacity` bytes.
  // Returns 0 on success, -1 when the server has no world, -2 when `out` is
  // null or `capacity` is too small for the whole name. The read goes through
  // the world's own load path, like vanilla's `Level.getBlockState`: a column
  // that is not resident may be read from disk or generated, so a position
  // read belongs in a command or an event, not in a per-tick loop over many
  // positions.
  int (*world_block)(void* host, int32_t x, int32_t y, int32_t z, char* out,
                     uint32_t capacity);

  // The biome's registry name at a world position (`minecraft:plains`). Same
  // return values as `world_block`.
  int (*world_biome)(void* host, int32_t x, int32_t y, int32_t z, char* out,
                     uint32_t capacity);
} pmc_host_api;

// What a plugin exports. Fill this in and export `pmc_plugin_entry`; the host
// verifies `abi_version`, keeps `plugin_data` and hands it to every callback.
typedef struct pmc_plugin {
  uint32_t struct_size;
  uint32_t abi_version;
  const char* name;        // must match the manifest's `name`
  const char* version;     // free-form, e.g. "1.2.0"
  const char* author;      // may be NULL
  const char* description; // may be NULL

  // Called once with the host table. Register listeners/commands and allocate
  // `*plugin_data` here. A non-zero return refuses the plugin (the host logs
  // it and unloads the library).
  int (*on_load)(const pmc_host_api* api, void** plugin_data);
  // Called once after every plugin in the directory has loaded, so a plugin
  // may rely on its peers existing (not on their load order).
  void (*on_enable)(void* plugin_data);
  // Called once before unload; release file handles, flush, stop threads.
  void (*on_disable)(void* plugin_data);
  // Called once after on_disable, immediately before the library is closed.
  void (*on_unload)(void* plugin_data);
} pmc_plugin;

// Export this symbol. The loader looks it up with dlsym; the manifest's
// optional `entry` key can name another one.
PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // PLUSMC_PLUGIN_H
