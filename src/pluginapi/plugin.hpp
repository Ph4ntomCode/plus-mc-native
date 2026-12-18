#ifndef PLUSMC_PLUGIN_HPP
#define PLUSMC_PLUGIN_HPP

// Optional C++20 conveniences over the unchanged C ABI. No engine linkage.
#include "plugin.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <exception>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace plusmc {
inline bool contains(uint32_t size, size_t offset, size_t bytes) noexcept {
  return offset <= size && bytes <= size - offset;
}
#define PLUSMC_HAS(value, type, field)                                                             \
  ::plusmc::contains((value).struct_size, offsetof(type, field), sizeof((value).field))

class unavailable : public std::runtime_error {
public:
  unavailable() : std::runtime_error("native host feature is unavailable") {}
};

// Zeroed owned copies preserve struct_size, so callers can distinguish a
// missing appended field from a field whose real value is zero.
template <class T> class snapshot {
  T value_{};

public:
  snapshot() {
    value_.struct_size = sizeof(T);
  }
  explicit snapshot(const T& source) {
    std::memcpy(&value_, &source, std::min<size_t>(source.struct_size, sizeof(T)));
    value_.struct_size = std::min<uint32_t>(source.struct_size, sizeof(T));
  }
  const T& get() const noexcept {
    return value_;
  }
  bool has(size_t offset, size_t bytes) const noexcept {
    return contains(value_.struct_size, offset, bytes);
  }
};

struct event_snapshot {
  uint32_t type = 0;
  bool cancelable = false, cancelled = false;
  uint64_t tick = 0;
  std::string player, message, block, previous, item, entity_type, killer_name, damage_type;
  int32_t block_x = 0, block_y = 0, block_z = 0, block_id = -1, face = -1;
  int32_t entity_id = -1, killer_entity_id = -1;
  double entity_x = 0, entity_y = 0, entity_z = 0;
  float damage_amount = 0;
  int32_t damage_attacker_entity_id = -1, damage_direct_entity_id = -1;
  uint32_t struct_size = 0;
  explicit event_snapshot(const pmc_event& source) : struct_size(source.struct_size) {
#define PLUSMC_EVENT_NUMBER(field)                                                                 \
  if (PLUSMC_HAS(source, pmc_event, field))                                                        \
  field = source.field
#define PLUSMC_EVENT_TEXT(field)                                                                   \
  if (PLUSMC_HAS(source, pmc_event, field) && source.field)                                        \
  field = source.field
    PLUSMC_EVENT_NUMBER(type);
    PLUSMC_EVENT_NUMBER(cancelable);
    if (PLUSMC_HAS(source, pmc_event, cancel))
      cancelled = source.cancel != 0;
    PLUSMC_EVENT_NUMBER(tick);
    PLUSMC_EVENT_TEXT(player);
    PLUSMC_EVENT_TEXT(message);
    PLUSMC_EVENT_TEXT(block);
    PLUSMC_EVENT_TEXT(previous);
    PLUSMC_EVENT_TEXT(item);
    PLUSMC_EVENT_TEXT(entity_type);
    PLUSMC_EVENT_TEXT(killer_name);
    PLUSMC_EVENT_NUMBER(block_x);
    PLUSMC_EVENT_NUMBER(block_y);
    PLUSMC_EVENT_NUMBER(block_z);
    PLUSMC_EVENT_NUMBER(block_id);
    PLUSMC_EVENT_NUMBER(face);
    PLUSMC_EVENT_NUMBER(entity_id);
    PLUSMC_EVENT_NUMBER(killer_entity_id);
    PLUSMC_EVENT_NUMBER(entity_x);
    PLUSMC_EVENT_NUMBER(entity_y);
    PLUSMC_EVENT_NUMBER(entity_z);
    PLUSMC_EVENT_TEXT(damage_type);
    PLUSMC_EVENT_NUMBER(damage_amount);
    PLUSMC_EVENT_NUMBER(damage_attacker_entity_id);
    PLUSMC_EVENT_NUMBER(damage_direct_entity_id);
#undef PLUSMC_EVENT_TEXT
#undef PLUSMC_EVENT_NUMBER
  }
};

class context;
class command {
  context* host_;
  pmc_reply* reply_ = nullptr;

public:
  std::string name, player;
  std::vector<std::string> arguments; // includes command name at index zero
  command(context& host, const pmc_command& source);
  void reply(const std::string& message) const; // callback duration only
};
class event {
  context* host_;
  pmc_event* source_;

public:
  event_snapshot value; // safe to copy and retain after this callback
  event(context& host, pmc_event& source) : host_(&host), source_(&source), value(source) {}
  void cancel() noexcept {
    if (value.cancelable && PLUSMC_HAS(*source_, pmc_event, cancel))
      source_->cancel = 1;
  }
  void reply(const std::string& message) const; // callback duration only
};

class context {
  template <class> friend struct entry;
  pmc_host_api api_{};
  std::atomic<bool> active_{true};
  bool callbacks_allowed_ = true;
  struct slot {
    virtual ~slot() = default;
  };
  struct command_slot : slot {
    context* host;
    std::function<void(plusmc::command&)> fn;
  };
  struct event_slot : slot {
    context* host;
    std::function<void(event&)> fn;
  };
  struct task_slot : slot {
    context* host;
    std::function<void()> fn;
  };
  std::mutex slots_mutex_;
  std::list<std::unique_ptr<slot>> slots_;
  template <class S, class F> S* retain(F&& fn) {
    if (!callbacks_allowed_)
      throw std::logic_error("register callbacks in load(), not the constructor");
    auto item = std::make_unique<S>();
    item->host = this;
    item->fn = std::forward<F>(fn);
    auto* result = item.get();
    std::lock_guard<std::mutex> lock(slots_mutex_);
    slots_.push_back(std::move(item));
    return result;
  }
  static void command_call(void* data, pmc_command* source) noexcept {
    auto& item = *static_cast<command_slot*>(data);
    if (!item.host->active_ || !source)
      return;
    try {
      plusmc::command value(*item.host, *source);
      item.fn(value);
    } catch (...) {
      item.host->report_exception();
    }
  }
  static void event_call(void* data, pmc_event* source) noexcept {
    auto& item = *static_cast<event_slot*>(data);
    if (!item.host->active_ || !source)
      return;
    try {
      event value(*item.host, *source);
      item.fn(value);
    } catch (...) {
      item.host->report_exception();
    }
  }
  static void task_call(void* data) noexcept {
    auto& item = *static_cast<task_slot*>(data);
    if (!item.host->active_)
      return;
    try {
      item.fn();
    } catch (...) {
      item.host->report_exception();
    }
  }
  template <class Fn, class... Args> decltype(auto) call(Fn fn, Args&&... args) const {
    if (!fn)
      throw unavailable();
    return fn(api_.host, std::forward<Args>(args)...);
  }

public:
  explicit context(const pmc_host_api* source) {
    if (!source || source->struct_size < offsetof(pmc_host_api, host) + sizeof(source->host) ||
        source->abi_version != PMC_PLUGIN_ABI_VERSION)
      throw unavailable();
    api_.struct_size = std::min<uint32_t>(source->struct_size, sizeof(api_));
    api_.abi_version = source->abi_version;
    api_.host = source->host;
    // Copy complete fields only: memcpy of a truncated table can create a
    // non-null, partially copied function pointer. Missing features stay null.
#define PLUSMC_COPY_API(field)                                                                     \
  if (PLUSMC_HAS(*source, pmc_host_api, field))                                                    \
  api_.field = source->field
    PLUSMC_COPY_API(log);
    PLUSMC_COPY_API(on);
    PLUSMC_COPY_API(command);
    PLUSMC_COPY_API(reply);
    PLUSMC_COPY_API(schedule);
    PLUSMC_COPY_API(cancel);
    PLUSMC_COPY_API(tick_count);
    PLUSMC_COPY_API(server_version);
    PLUSMC_COPY_API(player_get);
    PLUSMC_COPY_API(world_block);
    PLUSMC_COPY_API(world_biome);
    PLUSMC_COPY_API(world_set_block);
    PLUSMC_COPY_API(entities);
    PLUSMC_COPY_API(inventory_get);
    PLUSMC_COPY_API(inventory_set);
    PLUSMC_COPY_API(entity_despawn);
    PLUSMC_COPY_API(entity_damage);
    PLUSMC_COPY_API(entity_teleport);
    PLUSMC_COPY_API(entity_get);
    PLUSMC_COPY_API(data_dir);
    PLUSMC_COPY_API(config_string);
    PLUSMC_COPY_API(config_int);
    PLUSMC_COPY_API(config_bool);
    PLUSMC_COPY_API(schedule_async);
    PLUSMC_COPY_API(command_level);
    PLUSMC_COPY_API(player_op_level);
    PLUSMC_COPY_API(world_time);
    PLUSMC_COPY_API(world_set_time);
    PLUSMC_COPY_API(world_weather);
    PLUSMC_COPY_API(world_set_weather);
    PLUSMC_COPY_API(player_message);
    PLUSMC_COPY_API(broadcast);
    PLUSMC_COPY_API(player_count);
    PLUSMC_COPY_API(player_set_gamemode);
    PLUSMC_COPY_API(player_set_health);
    PLUSMC_COPY_API(player_set_food);
    PLUSMC_COPY_API(entity_find);
    PLUSMC_COPY_API(config_set_string);
    PLUSMC_COPY_API(config_set_int);
    PLUSMC_COPY_API(config_set_bool);
    PLUSMC_COPY_API(permission_register);
    PLUSMC_COPY_API(player_has_permission);
    PLUSMC_COPY_API(command_permission);
    PLUSMC_COPY_API(command_suggestions);
    PLUSMC_COPY_API(command_tree);
    PLUSMC_COPY_API(config_json);
    PLUSMC_COPY_API(config_set_json);
    PLUSMC_COPY_API(inventory_stack_get);
    PLUSMC_COPY_API(inventory_stack_replace);
    PLUSMC_COPY_API(inventory_stack_status);
#undef PLUSMC_COPY_API
  }
  context(const context&) = delete;
  context& operator=(const context&) = delete;
  const pmc_host_api& raw() const noexcept {
    return api_;
  }
  void deactivate() noexcept {
    active_ = false;
  }
  void report_exception() const noexcept {
    try {
      if (api_.log)
        api_.log(api_.host, PMC_LOG_ERROR, "C++ SDK callback exception contained");
    } catch (...) {
    }
  }
  void log(const std::string& message, int level = PMC_LOG_INFO) const {
    call(api_.log, level, message.c_str());
  }
  void reply(pmc_reply* target, const std::string& message) const {
    call(api_.reply, target, message.c_str());
  }
  uint64_t ticks() const {
    return call(api_.tick_count);
  }
  std::string version() const {
    auto p = call(api_.server_version);
    return p ? p : "";
  }
  std::string data_dir() const {
    auto p = call(api_.data_dir);
    return p ? p : "";
  }
  std::optional<std::string> config_string(const std::string& key) const {
    auto p = call(api_.config_string, key.c_str());
    return p ? std::optional<std::string>(p) : std::nullopt;
  }
  int64_t config_int(const std::string& key, int64_t fallback = 0) const {
    return call(api_.config_int, key.c_str(), fallback);
  }
  bool config_bool(const std::string& key, bool fallback = false) const {
    return call(api_.config_bool, key.c_str(), int(fallback)) != 0;
  }
  std::optional<std::string> config_json(const std::string& pointer) const {
    auto p = call(api_.config_json, pointer.c_str());
    return p ? std::optional<std::string>(p) : std::nullopt;
  }
  int set_config_json(const std::string& pointer, const std::string& json) {
    return call(api_.config_set_json, pointer.c_str(), json.c_str());
  }
  int set_config(const std::string& key, const std::string& value) {
    return call(api_.config_set_string, key.c_str(), value.c_str());
  }
  int set_config(const std::string& key, const char* value) {
    if (!value)
      throw std::invalid_argument("null config string");
    return set_config(key, std::string(value));
  }
  int set_config(const std::string& key, int64_t value) {
    return call(api_.config_set_int, key.c_str(), value);
  }
  int set_config(const std::string& key, bool value) {
    return call(api_.config_set_bool, key.c_str(), int(value));
  }
  int on(uint32_t type, std::function<void(event&)> fn) {
    if (!fn)
      throw std::invalid_argument("empty event callback");
    auto* data = retain<event_slot>(std::move(fn));
    return call(api_.on, type, &event_call, data);
  }
  int command(const std::string& name, const std::string& usage,
              std::function<void(plusmc::command&)> fn) {
    if (!fn)
      throw std::invalid_argument("empty command callback");
    auto* data = retain<command_slot>(std::move(fn));
    return call(api_.command, name.c_str(), usage.c_str(), &command_call, data);
  }
  int command_level(const std::string& name, const std::string& usage, int level,
                    std::function<void(plusmc::command&)> fn) {
    if (!fn)
      throw std::invalid_argument("empty command callback");
    auto* data = retain<command_slot>(std::move(fn));
    return call(api_.command_level, name.c_str(), usage.c_str(), level, &command_call, data);
  }
  int command_permission(const std::string& name, const std::string& usage, const std::string& node,
                         std::function<void(plusmc::command&)> fn) {
    if (!fn)
      throw std::invalid_argument("empty command callback");
    auto* data = retain<command_slot>(std::move(fn));
    return call(api_.command_permission, name.c_str(), usage.c_str(), node.c_str(), &command_call,
                data);
  }
  int command_tree(pmc_command_tree tree, std::function<void(plusmc::command&)> fn) {
    if (!fn)
      throw std::invalid_argument("empty command callback");
    auto* data = retain<command_slot>(std::move(fn));
    tree.struct_size = sizeof(tree);
    tree.callback = &command_call;
    tree.plugin_data = data;
    return call(api_.command_tree, &tree);
  }
  uint64_t schedule(uint32_t delay, uint32_t repeat, std::function<void()> fn) {
    if (!fn)
      throw std::invalid_argument("empty task callback");
    auto* data = retain<task_slot>(std::move(fn));
    return call(api_.schedule, delay, repeat, &task_call, data);
  }
  // Subscribe to the per-tick event, matching the Rust `#[on_tick]` attribute
  // and the client SDK's `on_tick`.
  int on_tick(std::function<void()> fn) {
    if (!fn)
      throw std::invalid_argument("empty tick callback");
    return on(PMC_EVENT_TICK, [fn = std::move(fn)](event&) { fn(); });
  }
  uint64_t async(std::function<void()> fn) {
    if (!fn)
      throw std::invalid_argument("empty task callback");
    auto* data = retain<task_slot>(std::move(fn));
    return call(api_.schedule_async, &task_call, data);
  }
  int cancel(uint64_t id) {
    return call(api_.cancel, id);
  }
  std::optional<snapshot<pmc_player>> player(const std::string& name) const {
    pmc_player value{};
    value.struct_size = sizeof(value);
    if (call(api_.player_get, name.c_str(), &value) != 0)
      return std::nullopt;
    return snapshot<pmc_player>(value);
  }
  std::optional<snapshot<pmc_entity>> entity(int32_t id) const {
    pmc_entity value{};
    value.struct_size = sizeof(value);
    if (call(api_.entity_get, id, &value) != 0)
      return std::nullopt;
    return snapshot<pmc_entity>(value);
  }
  std::optional<snapshot<pmc_entity>> entity(const std::string& name) const {
    pmc_entity value{};
    value.struct_size = sizeof(value);
    if (call(api_.entity_find, name.c_str(), &value) != 0)
      return std::nullopt;
    return snapshot<pmc_entity>(value);
  }
  std::optional<snapshot<pmc_item>> inventory(const std::string& name, int32_t slot) const {
    pmc_item value{};
    value.struct_size = sizeof(value);
    if (call(api_.inventory_get, name.c_str(), slot, &value) != 0)
      return std::nullopt;
    return snapshot<pmc_item>(value);
  }
  std::vector<snapshot<pmc_entity>> entities() const {
    struct visit {
      std::vector<snapshot<pmc_entity>> values;
      std::exception_ptr failure;
    } output;
    auto callback = [](void* data, const pmc_entity* value) noexcept {
      auto& out = *static_cast<visit*>(data);
      if (out.failure || !value)
        return;
      try {
        out.values.emplace_back(*value);
      } catch (...) {
        out.failure = std::current_exception();
      }
    };
    if (call(api_.entities, +callback, &output) < 0)
      throw std::runtime_error("entity snapshot lookup failed");
    if (output.failure)
      std::rethrow_exception(output.failure);
    return std::move(output.values);
  }
};

inline command::command(context& host, const pmc_command& source) : host_(&host) {
  if (PLUSMC_HAS(source, pmc_command, name) && source.name)
    name = source.name;
  if (PLUSMC_HAS(source, pmc_command, player) && source.player)
    player = source.player;
  if (PLUSMC_HAS(source, pmc_command, reply))
    reply_ = source.reply;
  if (PLUSMC_HAS(source, pmc_command, argv) && source.argc > 0 && source.argv)
    for (int i = 0; i < source.argc; ++i)
      arguments.emplace_back(source.argv[i] ? source.argv[i] : "");
}
inline void command::reply(const std::string& message) const {
  host_->reply(reply_, message);
}
inline void event::reply(const std::string& message) const {
  host_->reply(PLUSMC_HAS(*source_, pmc_event, reply) ? source_->reply : nullptr, message);
}

// Mod owns its state; the context outlives it. Host retirement drains callbacks
// before on_unload destroys either object. Hooks except load are optional.
template <class Mod> struct entry {
  struct state {
    context host;
    std::optional<Mod> mod;
    state* next_refused = nullptr;
    explicit state(const pmc_host_api* api) : host(api) {
      host.callbacks_allowed_ = false;
      mod.emplace(host);
      host.callbacks_allowed_ = true;
    }
  };
  // A refused load has no on_unload callback. The module-close destructor
  // executes after the host drains/purges every registered callback. Retain
  // failed state until then, including when load queued worker work.
  struct refused_states {
    state* head = nullptr;
    ~refused_states() {
      while (head) {
        auto* item = head;
        head = head->next_refused;
        delete item;
      }
    }
  };
  inline static refused_states refused_;
  static void refuse(state* value) noexcept {
    value->host.deactivate();
    value->next_refused = refused_.head;
    refused_.head = value;
  }
  static int load(const pmc_host_api* api, void** output) noexcept {
    if (!output)
      return -1;
    *output = nullptr;
    state* value = nullptr;
    try {
      value = new state(api);
      if constexpr (requires { value->mod->load(); }) {
        if (value->mod->load() != 0) {
          refuse(value);
          return -1;
        }
      }
      *output = value;
      return 0;
    } catch (...) {
      if (value) {
        value->host.report_exception();
        refuse(value);
      }
      return -1;
    }
  }
  static void enable(void* data) noexcept {
    if (!data)
      return;
    auto& value = *static_cast<state*>(data);
    try {
      if constexpr (requires { value.mod->enable(); })
        value.mod->enable();
    } catch (...) {
      value.host.deactivate();
      value.host.report_exception();
    }
  }
  static void disable(void* data) noexcept {
    if (!data)
      return;
    auto& value = *static_cast<state*>(data);
    value.host.deactivate();
    try {
      if constexpr (requires { value.mod->disable(); })
        value.mod->disable();
    } catch (...) {
      value.host.report_exception();
    }
  }
  static void unload(void* data) noexcept {
    if (!data)
      return;
    auto* value = static_cast<state*>(data);
    value->host.deactivate();
    try {
      if constexpr (requires { value->mod->unload(); })
        value->mod->unload();
    } catch (...) {
      value->host.report_exception();
    }
    delete value; // Mod destructors must be noexcept, as normal C++ ownership requires.
  }
  static pmc_plugin descriptor(const char* name, const char* version, const char* author,
                               const char* description) noexcept {
    return {sizeof(pmc_plugin),
            PMC_PLUGIN_ABI_VERSION,
            name,
            version,
            author,
            description,
            &load,
            &enable,
            &disable,
            &unload};
  }
};
} // namespace plusmc

// High-level one-line callback registration shared with the client SDK header.
// The lambda receives an `event` parameter named `event`.
#ifndef ON_EVENT
#define ON_EVENT(scope, event_type, body) (scope).on((event_type), [&](auto& event) body)
#endif
#ifndef ON_TICK
#define ON_TICK(scope, body) (scope).on_tick([&]() body)
#endif

#endif
