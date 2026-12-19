// SPDX-License-Identifier: GPL-3.0-or-later
//
// Optional header-only C++20 wrapper for the +MC client mod ABI.
//
// A client mod includes only this header (or the generated C ABI directly) and
// exports `pmc_client_mod_entry`. Nothing here includes an OS header: dynamic
// loading, opaque host state and frame presentation stay inside plusmc-client's
// loader.
#ifndef PLUSMC_CLIENT_HPP
#define PLUSMC_CLIENT_HPP

#include "generated/client_abi.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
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

namespace plusmc::client {

inline bool contains(std::uint32_t size, std::size_t offset, std::size_t bytes) noexcept {
  return offset <= size && bytes <= static_cast<std::size_t>(size) - offset;
}
#define PLUSMC_CLIENT_HAS(value, type, field)                                                      \
  ::plusmc::client::contains((value).struct_size, offsetof(type, field), sizeof((value).field))

class unavailable : public std::runtime_error {
public:
  unavailable() : std::runtime_error("client host feature is unavailable") {}
};

struct event_snapshot {
  std::uint32_t event_type = 0;
  std::uint64_t tick = 0;
  std::string player;
  bool has_frame = false;
  std::uint32_t struct_size = 0;
  explicit event_snapshot(const pmc_client_event& source) : struct_size(source.struct_size) {
    if (PLUSMC_CLIENT_HAS(source, pmc_client_event, event_type))
      event_type = source.event_type;
    if (PLUSMC_CLIENT_HAS(source, pmc_client_event, tick))
      tick = source.tick;
    if (PLUSMC_CLIENT_HAS(source, pmc_client_event, player) && source.player != nullptr)
      player = source.player;
    if (PLUSMC_CLIENT_HAS(source, pmc_client_event, frame) && source.frame != nullptr)
      has_frame = true;
  }
};

class context;

class frame {
  const pmc_client_api* api_ = nullptr;
  pmc_client_frame* frame_ = nullptr;

public:
  frame() = default;
  frame(const pmc_client_api* api, pmc_client_frame* source) : api_(api), frame_(source) {}

  bool valid() const noexcept {
    return api_ != nullptr && frame_ != nullptr;
  }

  int width() const {
    if (!valid() || api_->frame_width == nullptr)
      throw unavailable();
    return api_->frame_width(frame_);
  }
  int height() const {
    if (!valid() || api_->frame_height == nullptr)
      throw unavailable();
    return api_->frame_height(frame_);
  }
  void rect(int x, int y, int w, int h, std::uint32_t argb) const {
    if (!valid() || api_->frame_rect == nullptr)
      throw unavailable();
    api_->frame_rect(frame_, x, y, w, h, argb);
  }
  void text(int x, int y, const std::string& utf8, std::uint32_t argb = 0xFFFFFFFFu) const {
    if (!valid() || api_->frame_text == nullptr)
      throw unavailable();
    api_->frame_text(frame_, x, y, utf8.c_str(), argb);
  }
};

class event {
  context* host_ = nullptr;
  pmc_client_event* source_ = nullptr;

public:
  event_snapshot value;
  event(context& host, pmc_client_event& source) : host_(&host), source_(&source), value(source) {}

  frame surface() const;
  bool has_frame() const noexcept {
    return value.has_frame;
  }
};

class context {
  template <class> friend struct entry;
  pmc_client_api api_{};
  std::atomic<bool> active_{true};
  bool callbacks_allowed_ = true;
  struct slot {
    virtual ~slot() = default;
  };
  struct event_slot : slot {
    context* host;
    std::function<void(event&)> function;
  };
  struct task_slot : slot {
    context* host;
    std::function<void()> function;
  };
  std::mutex slots_mutex_;
  std::list<std::unique_ptr<slot>> slots_;

  template <class S, class F> S* retain(F&& function) {
    if (!callbacks_allowed_)
      throw std::logic_error("register callbacks in load() or enable(), not the constructor");
    auto item = std::make_unique<S>();
    item->host = this;
    item->function = std::forward<F>(function);
    auto* result = item.get();
    std::lock_guard<std::mutex> lock(slots_mutex_);
    slots_.push_back(std::move(item));
    return result;
  }

  static void event_call(void* data, pmc_client_event* source) noexcept {
    auto& item = *static_cast<event_slot*>(data);
    if (!item.host->active_ || source == nullptr)
      return;
    try {
      event value(*item.host, *source);
      item.function(value);
    } catch (...) {
      item.host->report_exception();
    }
  }
  static void task_call(void* data) noexcept {
    auto& item = *static_cast<task_slot*>(data);
    if (!item.host->active_)
      return;
    try {
      item.function();
    } catch (...) {
      item.host->report_exception();
    }
  }

  template <class Fn, class... Args> decltype(auto) call(Fn fn, Args&&... args) const {
    if (fn == nullptr)
      throw unavailable();
    return fn(api_.host, std::forward<Args>(args)...);
  }

public:
  explicit context(const pmc_client_api* source) {
    if (source == nullptr ||
        source->struct_size < offsetof(pmc_client_api, host) + sizeof(source->host) ||
        source->abi_version != PMC_CLIENT_ABI_VERSION)
      throw unavailable();
    api_.struct_size = std::min<std::uint32_t>(source->struct_size, sizeof(api_));
    api_.abi_version = source->abi_version;
    api_.host = source->host;
#define PLUSMC_COPY_API(field)                                                                     \
  if (PLUSMC_CLIENT_HAS(*source, pmc_client_api, field))                                           \
  api_.field = source->field
    PLUSMC_COPY_API(log);
    PLUSMC_COPY_API(on);
    PLUSMC_COPY_API(schedule);
    PLUSMC_COPY_API(cancel);
    PLUSMC_COPY_API(tick_count);
    PLUSMC_COPY_API(client_version);
    PLUSMC_COPY_API(frame_width);
    PLUSMC_COPY_API(frame_height);
    PLUSMC_COPY_API(frame_rect);
    PLUSMC_COPY_API(frame_text);
#undef PLUSMC_COPY_API
  }
  context(const context&) = delete;
  context& operator=(const context&) = delete;

  const pmc_client_api& raw() const noexcept {
    return api_;
  }
  void deactivate() noexcept {
    active_ = false;
  }
  void report_exception() const noexcept {
    try {
      if (api_.log != nullptr)
        api_.log(api_.host, PMC_CLIENT_LOG_ERROR, "C++ client SDK callback exception contained");
    } catch (...) {
    }
  }

  void log(const std::string& message, int level = PMC_CLIENT_LOG_INFO) const {
    call(api_.log, level, message.c_str());
  }
  int on(std::uint32_t event_type, std::function<void(event&)> function) {
    if (!function)
      throw std::invalid_argument("empty client event callback");
    auto* data = retain<event_slot>(std::move(function));
    return call(api_.on, event_type, &event_call, data);
  }
  int on_tick(std::function<void(event&)> function) {
    return on(PMC_CLIENT_EVENT_TICK, std::move(function));
  }
  int on_tick(std::function<void()> function) {
    if (!function)
      throw std::invalid_argument("empty client tick callback");
    return on(PMC_CLIENT_EVENT_TICK, [function = std::move(function)](event&) { function(); });
  }
  std::uint64_t schedule(std::uint32_t delay, std::uint32_t repeat,
                         std::function<void()> function) {
    if (!function)
      throw std::invalid_argument("empty client task callback");
    auto* data = retain<task_slot>(std::move(function));
    return call(api_.schedule, delay, repeat, &task_call, data);
  }
  int cancel(std::uint64_t task_id) {
    return call(api_.cancel, task_id);
  }
  std::uint64_t ticks() const {
    return call(api_.tick_count);
  }
  std::string version() const {
    auto* text = call(api_.client_version);
    return text != nullptr ? text : "";
  }
};

inline frame event::surface() const {
  if (!value.has_frame || source_ == nullptr || source_->frame == nullptr)
    return {};
  return frame(&host_->raw(), source_->frame);
}

// A mod owns its state; the context outlives it. The loader drains callbacks
// before on_unload deletes the state. Hooks other than load() are optional.
template <class Mod> struct entry {
  struct state {
    context host;
    std::optional<Mod> mod;
    state* next_refused = nullptr;
    explicit state(const pmc_client_api* api) : host(api) {
      host.callbacks_allowed_ = false;
      mod.emplace(host);
      host.callbacks_allowed_ = true;
    }
  };
  struct refused_states {
    state* head = nullptr;
    ~refused_states() {
      while (head != nullptr) {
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
  static int load(const pmc_client_api* api, void** output) noexcept {
    if (output == nullptr)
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
      if (value != nullptr) {
        value->host.report_exception();
        refuse(value);
      }
      return -1;
    }
  }
  static void enable(void* data) noexcept {
    if (data == nullptr)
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
    if (data == nullptr)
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
    if (data == nullptr)
      return;
    auto* value = static_cast<state*>(data);
    value->host.deactivate();
    try {
      if constexpr (requires { value->mod->unload(); })
        value->mod->unload();
    } catch (...) {
      value->host.report_exception();
    }
    delete value;
  }
  static pmc_client_module descriptor(const char* name, const char* version) noexcept {
    return pmc_client_module{sizeof(pmc_client_module),
                             PMC_CLIENT_ABI_VERSION,
                             name,
                             version,
                             &load,
                             &enable,
                             &disable,
                             &unload};
  }
};

} // namespace plusmc::client

// High-level one-line callback registration for both server and client SDK
// headers. The lambda receives an `event` parameter named `event`.
#ifndef ON_EVENT
#define ON_EVENT(scope, event_type, body) (scope).on((event_type), [&](auto& event) body)
#endif
#ifndef ON_TICK
#define ON_TICK(scope, body) (scope).on_tick([&]() body)
#endif

#endif
