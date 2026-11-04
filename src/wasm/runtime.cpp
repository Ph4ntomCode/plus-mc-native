// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 8, slice 2: the pinned WASM runtime.
//
// `module.cpp` decides whether a module's imports can be satisfied. This file
// is the other half: it parses the sections the gate only bounds-checks,
// instantiates the module against a sandboxed memory and the `plusmc:host`
// table, and executes its lifecycle exports under hard budgets — instructions,
// memory pages, call depth, wall-clock time, and the bytes a plugin may hand
// the host.
//
// It is an interpreter on purpose: no JIT and no fetched runtime, so a build is
// reproducible and the code a plugin runs is code this repository contains.
// `Host` is the seam a wasmtime backend can replace later without changing the
// ABI a plugin sees.
//
// The interpreter implements the MVP numeric/control/memory subset. Tables,
// reference types, SIMD, threads, exceptions, tail calls, typed `select`,
// bulk memory and multi-value results are refused at load with the feature
// named, and every body is walked once at load so a module outside the subset
// never half-executes. Full static type validation is not performed — that is
// a validator's job, not a sandbox's — so an invalid stack use traps with a
// named reason instead of reading outside the machine.

#include "wasm/runtime.h"

#include "wasm/component_run.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "converter/report_json.h"
#include "wasm/module.h"

namespace mc::wasm {

namespace detail = mc::converter::detail;

namespace {

constexpr std::size_t kPageBytes = 65536;
constexpr std::size_t kMaxNameBytes = 4096;
constexpr std::size_t kMaxTypes = 100000;
constexpr std::size_t kMaxFunctions = 100000;
constexpr std::size_t kMaxLocals = 100000;
constexpr std::size_t kMaxReportedLines = 200;

// ---------------------------------------------------------------------------
// The two ways a run ends early. `Refuse` is a load-time verdict (the module is
// not something this build will host); `Trap` is a fault in a module that was
// hosted; `Budget` is a limit doing its job.
// ---------------------------------------------------------------------------
enum class StopKind { Refuse, Trap, Budget };

struct Stop {
  std::string message;
  StopKind kind = StopKind::Trap;
};

[[noreturn]] void trap(const std::string& message) {
  throw Stop{message, StopKind::Trap};
}

[[noreturn]] void budget(const std::string& message) {
  throw Stop{message, StopKind::Budget};
}

// ---------------------------------------------------------------------------
// Values
// ---------------------------------------------------------------------------

enum class ValType : std::uint8_t { I32 = 0x7f, I64 = 0x7e, F32 = 0x7d, F64 = 0x7c };

const char* valtype_text(ValType type) {
  switch (type) {
  case ValType::I32:
    return "i32";
  case ValType::I64:
    return "i64";
  case ValType::F32:
    return "f32";
  case ValType::F64:
    return "f64";
  }
  return "?";
}

struct Value {
  ValType type = ValType::I32;
  // The value's bytes: the low 32 bits for i32/f32, all 64 for i64/f64.
  std::uint64_t bits = 0;
};

Value make_i32(std::uint32_t value) {
  return Value{ValType::I32, value};
}
Value make_i64(std::uint64_t value) {
  return Value{ValType::I64, value};
}
Value make_f32(float value) {
  std::uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  return Value{ValType::F32, bits};
}
Value make_f64(double value) {
  std::uint64_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  return Value{ValType::F64, bits};
}

std::uint32_t as_u32(const Value& value) {
  return static_cast<std::uint32_t>(value.bits);
}
std::int32_t as_i32(const Value& value) {
  return static_cast<std::int32_t>(as_u32(value));
}
std::uint64_t as_u64(const Value& value) {
  return value.bits;
}
std::int64_t as_i64(const Value& value) {
  return static_cast<std::int64_t>(value.bits);
}
float as_f32(const Value& value) {
  const std::uint32_t bits = as_u32(value);
  float out = 0;
  std::memcpy(&out, &bits, sizeof(out));
  return out;
}
double as_f64(const Value& value) {
  const std::uint64_t bits = value.bits;
  double out = 0;
  std::memcpy(&out, &bits, sizeof(out));
  return out;
}

Value zero_of(ValType type) {
  return Value{type, 0};
}

// ---------------------------------------------------------------------------
// Bounded reader. Every length is checked against what remains; nothing
// allocates from a claim before the claim fits.
// ---------------------------------------------------------------------------

class Reader {
public:
  Reader(const std::uint8_t* data, std::size_t size) : data_(data), size_(size) {}

  bool u8(std::uint8_t* out) {
    if (position_ >= size_)
      return false;
    *out = data_[position_++];
    return true;
  }

  bool u32(std::uint32_t* out) {
    std::uint32_t result = 0;
    for (unsigned shift = 0; shift < 35; shift += 7) {
      std::uint8_t byte = 0;
      if (!u8(&byte))
        return false;
      if (shift == 28 && (byte & 0xf0) != 0)
        return false;
      result |= static_cast<std::uint32_t>(byte & 0x7f) << shift;
      if ((byte & 0x80) == 0) {
        *out = result;
        return true;
      }
    }
    return false;
  }

  bool s64(std::uint64_t* out) {
    std::uint64_t result = 0;
    unsigned shift = 0;
    for (;;) {
      if (shift >= 64)
        return false;
      std::uint8_t byte = 0;
      if (!u8(&byte))
        return false;
      result |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
      shift += 7;
      if ((byte & 0x80) == 0) {
        if (shift < 64 && (byte & 0x40) != 0)
          result |= ~std::uint64_t{0} << shift;
        *out = result;
        return true;
      }
    }
  }

  bool bytes(std::size_t count, const std::uint8_t** out) {
    if (count > remaining())
      return false;
    *out = data_ + position_;
    position_ += count;
    return true;
  }

  bool skip(std::size_t count) {
    if (count > remaining())
      return false;
    position_ += count;
    return true;
  }

  bool name(std::string* out) {
    std::uint32_t length = 0;
    if (!u32(&length) || length > kMaxNameBytes)
      return false;
    const std::uint8_t* start = nullptr;
    if (!bytes(length, &start))
      return false;
    out->assign(reinterpret_cast<const char*>(start), length);
    return true;
  }

  std::size_t remaining() const {
    return size_ - position_;
  }
  std::size_t position() const {
    return position_;
  }
  const std::uint8_t* data() const {
    return data_;
  }
  std::size_t size() const {
    return size_;
  }
  void advance(std::size_t count) {
    position_ += count;
  }

  bool sub(std::uint32_t length, Reader* out) const {
    if (length > remaining())
      return false;
    *out = Reader(data_ + position_, length);
    return true;
  }

private:
  const std::uint8_t* data_;
  std::size_t size_;
  std::size_t position_ = 0;
};

// ---------------------------------------------------------------------------
// The parsed module
// ---------------------------------------------------------------------------

struct FuncType {
  std::vector<ValType> params;
  bool has_result = false;
  ValType result = ValType::I32;
};

struct BlockEnds {
  std::uint32_t start = 0; // offset of the `block`/`loop`/`if` opcode
  std::uint32_t body = 0;  // offset after the block type
  std::uint32_t else_body = 0;
  std::uint32_t end = 0; // offset after the matching `end`
  std::uint8_t kind = 0; // 0 block, 1 loop, 2 if
  bool has_else = false;
  std::size_t arity = 0;
};

struct FuncBody {
  std::uint32_t type_index = 0;
  std::vector<ValType> locals;
  std::size_t body_offset = 0;
  std::size_t body_size = 0;
  std::vector<BlockEnds> blocks;
};

enum class HostId {
  Broadcast,
  ConfigGet,
  ConfigSet,
  EntityFind,
  Log,
  LogLevel,
  PlayerCount,
  PlayerMessage,
  PumpkinLog,
  Reply,
  ResourceDrop,
  TaskReturn,
  WorldGetBlock,
  WorldIsRaining,
  WorldIsThundering,
  WorldSetBlock,
  WorldTime,
  WorldWeather,
};

bool host_id(const std::string& name, HostId* out) {
  static const std::map<std::string, HostId> kIds = {
      {"broadcast", HostId::Broadcast},
      {"config_get", HostId::ConfigGet},
      {"config_set", HostId::ConfigSet},
      {"entity_find", HostId::EntityFind},
      {"log", HostId::Log},
      {"log_level", HostId::LogLevel},
      {"player_count", HostId::PlayerCount},
      {"player_message", HostId::PlayerMessage},
      // Internal component bindings: `pumpkin_log` carries the WIT
      // `log(level, message)` shape, and the two canonical built-ins are bound
      // only when the component linker produced them, never as direct
      // `plusmc:host` imports.
      {"pumpkin_log", HostId::PumpkinLog},
      {"reply", HostId::Reply},
      {"resource_drop", HostId::ResourceDrop},
      {"task_return", HostId::TaskReturn},
      {"world_get_block", HostId::WorldGetBlock},
      // Component-only adapters: the pinned table maps both weather
      // predicates to `world_weather`, and the linker derives the bool here.
      {"world_is_raining", HostId::WorldIsRaining},
      {"world_is_thundering", HostId::WorldIsThundering},
      {"world_set_block", HostId::WorldSetBlock},
      {"world_time", HostId::WorldTime},
      {"world_weather", HostId::WorldWeather},
  };
  const auto it = kIds.find(name);
  if (it == kIds.end())
    return false;
  *out = it->second;
  return true;
}

struct HostImport {
  HostId id = HostId::Log;
  std::string name;
  std::uint32_t type_index = 0;
};

// The result an async export hands back through `task.return`. Pumpkin v0.2
// returns `result<_, string>`, so the machine keeps the error text (if any)
// for the caller to report after the core function returns.
struct TaskResult {
  bool called = false;
  bool ok = true;
  std::string error;
};

struct GlobalDef {
  ValType type = ValType::I32;
  bool mut = false;
  Value value;
};

struct DataSegment {
  std::uint32_t offset = 0;
  std::vector<std::uint8_t> bytes;
};

struct ParsedModule {
  std::vector<std::uint8_t> bytes;
  std::vector<FuncType> types;
  std::vector<HostImport> imports;
  std::vector<FuncBody> funcs;
  std::vector<GlobalDef> globals;
  std::vector<DataSegment> data;
  std::map<std::string, std::uint32_t> functions_by_export;
  bool has_memory = false;
  std::uint32_t memory_min = 0;
  std::uint32_t memory_max = 0;
  bool has_start = false;
  std::uint32_t start = 0;

  std::size_t function_count() const {
    return imports.size() + funcs.size();
  }
};

std::string signature_text(const FuncType& type) {
  std::string out = "(";
  for (std::size_t i = 0; i < type.params.size(); ++i) {
    if (i != 0)
      out += ",";
    out += valtype_text(type.params[i]);
  }
  out += ")->(";
  if (type.has_result)
    out += valtype_text(type.result);
  return out + ")";
}

// The value type byte the MVP subset hosts, or a reason it is refused.
bool parse_valtype(std::uint8_t byte, ValType* out, std::string* error) {
  switch (byte) {
  case 0x7f:
    *out = ValType::I32;
    return true;
  case 0x7e:
    *out = ValType::I64;
    return true;
  case 0x7d:
    *out = ValType::F32;
    return true;
  case 0x7c:
    *out = ValType::F64;
    return true;
  case 0x7b:
    *error = "SIMD (v128) is not hosted";
    return false;
  case 0x70:
  case 0x6f:
    *error = "reference types are not hosted";
    return false;
  default: {
    char text[64];
    std::snprintf(text, sizeof(text), "unknown value type 0x%02x", byte);
    *error = text;
    return false;
  }
  }
}

bool read_block_type(const std::uint8_t* body, std::size_t size, std::size_t* pc,
                     std::size_t* arity, std::string* error) {
  if (*pc >= size) {
    *error = "a block type runs past the body";
    return false;
  }
  const std::uint8_t byte = body[(*pc)++];
  if (byte == 0x40) {
    *arity = 0;
    return true;
  }
  ValType type{};
  if (!parse_valtype(byte, &type, error))
    return false;
  *arity = 1;
  return true;
}

// Reads one LEB128 immediate without leaving the body.
bool body_uleb(const std::uint8_t* body, std::size_t size, std::size_t* pc, std::uint32_t* out) {
  std::uint32_t result = 0;
  for (unsigned shift = 0; shift < 35; shift += 7) {
    if (*pc >= size)
      return false;
    const std::uint8_t byte = body[(*pc)++];
    if (shift == 28 && (byte & 0xf0) != 0)
      return false;
    result |= static_cast<std::uint32_t>(byte & 0x7f) << shift;
    if ((byte & 0x80) == 0) {
      *out = result;
      return true;
    }
  }
  return false;
}

bool body_sleb(const std::uint8_t* body, std::size_t size, std::size_t* pc, std::uint64_t* out) {
  std::uint64_t result = 0;
  unsigned shift = 0;
  for (;;) {
    if (shift >= 64 || *pc >= size)
      return false;
    const std::uint8_t byte = body[(*pc)++];
    result |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
    shift += 7;
    if ((byte & 0x80) == 0) {
      if (shift < 64 && (byte & 0x40) != 0)
        result |= ~std::uint64_t{0} << shift;
      *out = result;
      return true;
    }
  }
}

bool body_skip(const std::uint8_t* /*body*/, std::size_t size, std::size_t* pc, std::size_t count) {
  if (count > size - *pc)
    return false;
  *pc += count;
  return true;
}

// Walks a body once. This is what makes "refused at load" true for the whole
// feature set the runner does not implement: an opcode outside the subset is
// named here, before the module is instantiated, and the block table it builds
// is what branches use at run time (no scan of the body is ever needed to find
// an `else` or an `end`).
bool validate_body(const std::uint8_t* body, std::size_t size, std::vector<BlockEnds>* blocks,
                   std::string* error) {
  std::vector<std::size_t> open;
  std::size_t pc = 0;
  bool closed = false;
  while (pc < size) {
    if (closed) {
      *error = "trailing bytes after the function's final `end`";
      return false;
    }
    const std::size_t at = pc;
    const std::uint8_t opcode = body[pc++];
    std::uint32_t ignored = 0;
    std::uint64_t ignored64 = 0;
    switch (opcode) {
    case 0x00: // unreachable
    case 0x01: // nop
    case 0x05: // else (handled below)
    case 0x0b: // end (handled below)
    case 0x0f: // return
    case 0x1a: // drop
    case 0x1b: // select
      break;
    case 0x02:
    case 0x03:
    case 0x04: {
      std::size_t arity = 0;
      if (!read_block_type(body, size, &pc, &arity, error))
        return false;
      BlockEnds entry;
      entry.start = static_cast<std::uint32_t>(at);
      entry.body = static_cast<std::uint32_t>(pc);
      entry.kind = opcode == 0x02 ? 0 : (opcode == 0x03 ? 1 : 2);
      entry.arity = arity;
      blocks->push_back(entry);
      open.push_back(blocks->size() - 1);
      break;
    }
    case 0x0c: // br
    case 0x0d: // br_if
    case 0x10: // call
    case 0x20: // local.get
    case 0x21: // local.set
    case 0x22: // local.tee
    case 0x23: // global.get
    case 0x24: // global.set
      if (!body_uleb(body, size, &pc, &ignored)) {
        *error = "an instruction immediate runs past the body";
        return false;
      }
      break;
    case 0x0e: { // br_table
      std::uint32_t count = 0;
      if (!body_uleb(body, size, &pc, &count)) {
        *error = "br_table's target count runs past the body";
        return false;
      }
      for (std::uint32_t i = 0; i <= count; ++i) {
        if (!body_uleb(body, size, &pc, &ignored)) {
          *error = "a br_table target runs past the body";
          return false;
        }
      }
      break;
    }
    case 0x11:
      *error = "call_indirect is not hosted (tables are not part of the pinned surface)";
      return false;
    case 0x12:
    case 0x13:
    case 0x14:
    case 0x15:
      *error = "tail calls are not part of the WebAssembly MVP";
      return false;
    case 0x1c:
      *error = "typed select is not part of the WebAssembly MVP";
      return false;
    case 0x25:
    case 0x26:
      *error = "table instructions are not hosted";
      return false;
    case 0x28:
    case 0x29:
    case 0x2a:
    case 0x2b:
    case 0x2c:
    case 0x2d:
    case 0x2e:
    case 0x2f:
    case 0x30:
    case 0x31:
    case 0x32:
    case 0x33:
    case 0x34:
    case 0x35:
    case 0x36:
    case 0x37:
    case 0x38:
    case 0x39:
    case 0x3a:
    case 0x3b:
    case 0x3c:
    case 0x3d:
    case 0x3e: { // load/store: alignment then offset
      std::uint32_t align = 0;
      std::uint32_t offset = 0;
      if (!body_uleb(body, size, &pc, &align) || !body_uleb(body, size, &pc, &offset)) {
        *error = "a memory immediate runs past the body";
        return false;
      }
      break;
    }
    case 0x3f:
    case 0x40: { // memory.size / memory.grow
      if (pc >= size) {
        *error = "a memory instruction runs past the body";
        return false;
      }
      if (body[pc++] != 0) {
        *error = "multi-memory is not hosted";
        return false;
      }
      break;
    }
    case 0x41: // i32.const
    case 0x42: // i64.const
      if (!body_sleb(body, size, &pc, &ignored64)) {
        *error = "an integer constant runs past the body";
        return false;
      }
      break;
    case 0x43: // f32.const
      if (!body_skip(body, size, &pc, 4)) {
        *error = "an f32 constant runs past the body";
        return false;
      }
      break;
    case 0x44: // f64.const
      if (!body_skip(body, size, &pc, 8)) {
        *error = "an f64 constant runs past the body";
        return false;
      }
      break;
    case 0xd0:
    case 0xd1:
    case 0xd2:
      *error = "reference types are not hosted";
      return false;
    case 0xfb:
      *error = "garbage collection types are not hosted";
      return false;
    case 0xfc:
      *error = "unsupported opcode 0xfc (saturating conversions and bulk memory are not hosted)";
      return false;
    case 0xfd:
      *error = "unsupported opcode 0xfd (SIMD is not hosted)";
      return false;
    case 0xfe:
      *error = "unsupported opcode 0xfe (threads and atomics are not hosted)";
      return false;
    default:
      if (opcode >= 0x45 && opcode <= 0xc4)
        break;
      {
        char text[96];
        std::snprintf(text, sizeof(text), "unsupported opcode 0x%02x at offset %zu", opcode, at);
        *error = text;
      }
      return false;
    }

    if (opcode == 0x05) { // else
      if (open.empty()) {
        *error = "`else` without a matching `if`";
        return false;
      }
      BlockEnds& block = (*blocks)[open.back()];
      if (block.kind != 2) {
        *error = "`else` outside an `if`";
        return false;
      }
      if (block.has_else) {
        *error = "an `if` has a second `else`";
        return false;
      }
      block.has_else = true;
      block.else_body = static_cast<std::uint32_t>(pc);
    } else if (opcode == 0x0b) { // end
      if (open.empty()) {
        closed = true;
        continue;
      }
      BlockEnds& block = (*blocks)[open.back()];
      block.end = static_cast<std::uint32_t>(pc);
      if (block.kind == 2 && !block.has_else && block.arity != 0) {
        *error = "an `if` with a result type has no `else` branch";
        return false;
      }
      open.pop_back();
    }
  }
  if (!open.empty()) {
    *error = "a block is not closed";
    return false;
  }
  if (!closed) {
    *error = "the function body does not end with `end`";
    return false;
  }
  return true;
}

bool parse_limits(Reader* reader, std::uint32_t* minimum, bool* has_max, std::uint32_t* maximum,
                  std::string* error) {
  std::uint8_t flags = 0;
  if (!reader->u8(&flags)) {
    *error = "a limits descriptor runs past the section";
    return false;
  }
  if (flags > 1) {
    *error = "64-bit or shared memory limits are not hosted";
    return false;
  }
  if (!reader->u32(minimum)) {
    *error = "a memory minimum runs past the section";
    return false;
  }
  *has_max = flags == 1;
  *maximum = 0;
  if (*has_max && !reader->u32(maximum)) {
    *error = "a memory maximum runs past the section";
    return false;
  }
  if (*has_max && *maximum < *minimum) {
    *error = "a memory maximum is below its minimum";
    return false;
  }
  return true;
}

bool parse_sections(ParsedModule* module, const Limits& limits, std::string* error,
                    const std::vector<CoreImportBinding>* bindings = nullptr) {
  const std::uint8_t* data = module->bytes.data();
  const std::size_t size = module->bytes.size();
  Reader reader(data + 8, size - 8);
  bool seen_start = false;
  std::uint32_t declared_functions = 0;
  bool seen_function_section = false;

  while (reader.remaining() != 0) {
    std::uint8_t id = 0;
    std::uint32_t length = 0;
    if (!reader.u8(&id) || !reader.u32(&length) || length > reader.remaining()) {
      *error = "a section header runs past the file";
      return false;
    }
    Reader payload(nullptr, 0);
    if (!reader.sub(length, &payload)) {
      *error = "a section runs past the file";
      return false;
    }
    reader.advance(length);

    switch (id) {
    case 0: // custom
      break;
    case 1: { // type
      std::uint32_t count = 0;
      if (!payload.u32(&count) || count > kMaxTypes) {
        *error = "the type section has an implausible count";
        return false;
      }
      module->types.reserve(count);
      for (std::uint32_t index = 0; index < count; ++index) {
        std::uint8_t form = 0;
        if (!payload.u8(&form) || form != 0x60) {
          *error = "type " + std::to_string(index) + " is not a function type";
          return false;
        }
        FuncType type;
        std::uint32_t params = 0;
        if (!payload.u32(&params) || params > kMaxTypes) {
          *error = "type " + std::to_string(index) + " has an implausible parameter count";
          return false;
        }
        for (std::uint32_t i = 0; i < params; ++i) {
          std::uint8_t byte = 0;
          ValType parsed{};
          if (!payload.u8(&byte) || !parse_valtype(byte, &parsed, error)) {
            if (error->empty())
              *error = "type " + std::to_string(index) + " has a truncated parameter list";
            return false;
          }
          type.params.push_back(parsed);
        }
        std::uint32_t results = 0;
        if (!payload.u32(&results) || results > 1) {
          *error = "type " + std::to_string(index) +
                   (results > 1 ? " has more than one result (multi-value is not hosted)"
                                : " has a truncated result list");
          return false;
        }
        if (results == 1) {
          std::uint8_t byte = 0;
          ValType parsed{};
          if (!payload.u8(&byte) || !parse_valtype(byte, &parsed, error)) {
            if (error->empty())
              *error = "type " + std::to_string(index) + " has a truncated result";
            return false;
          }
          type.has_result = true;
          type.result = parsed;
        }
        module->types.push_back(std::move(type));
      }
      break;
    }
    case 2: { // import
      std::uint32_t count = 0;
      if (!payload.u32(&count) || count > kMaxFunctions) {
        *error = "the import section has an implausible count";
        return false;
      }
      for (std::uint32_t index = 0; index < count; ++index) {
        std::string namespace_name;
        std::string name;
        std::uint8_t kind = 0;
        if (!payload.name(&namespace_name) || !payload.name(&name) || !payload.u8(&kind)) {
          *error = "import " + std::to_string(index) + " runs past the section";
          return false;
        }
        if (kind != 0) {
          *error = "import " + namespace_name + "/" + name + " is not a function";
          return false;
        }
        std::uint32_t type_index = 0;
        if (!payload.u32(&type_index) || type_index >= module->types.size()) {
          *error = "import " + namespace_name + "/" + name + " names an undeclared type";
          return false;
        }
        const std::string provided = signature_text(module->types[type_index]);
        HostImport import;
        import.type_index = type_index;
        if (bindings != nullptr) {
          // A component's core module imports the functions its `canon lower`
          // definitions produced, under the interface/member names the linker
          // resolved. The linker checked the flattened signature; this table
          // is the runtime's half of that contract.
          const CoreImportBinding* bound = nullptr;
          for (const CoreImportBinding& candidate : *bindings) {
            if (candidate.module == namespace_name && candidate.name == name) {
              bound = &candidate;
              break;
            }
          }
          if (bound == nullptr) {
            *error =
                "import " + namespace_name + "/" + name + " is not bound by the component linker";
            return false;
          }
          if (!host_id(bound->host_function, &import.id)) {
            *error = "the component linker binds " + namespace_name + "/" + name + " to " +
                     bound->host_function + ", which the host does not provide";
            return false;
          }
          if (provided != bound->signature) {
            *error = "import " + namespace_name + "/" + name + " is declared " + provided +
                     " but the component linker binds " + bound->signature;
            return false;
          }
          import.name = bound->host_function;
          module->imports.push_back(std::move(import));
          continue;
        }
        if (namespace_name != kHostNamespace) {
          *error = "import " + namespace_name + "/" + name + " is outside the pinned " +
                   kHostNamespace + " surface";
          return false;
        }
        if (!host_id(name, &import.id)) {
          *error = "import " + namespace_name + "/" + name + " is not provided by the host";
          return false;
        }
        const HostFunctionRef* entry = nullptr;
        for (const HostFunctionRef& candidate : host_surface()) {
          if (name == candidate.name)
            entry = &candidate;
        }
        if (entry == nullptr) {
          *error = "import " + name + " is not provided by the host";
          return false;
        }
        if (provided != entry->signature) {
          *error = "import " + name + " is declared " + provided + " but the host provides " +
                   entry->signature;
          return false;
        }
        import.name = name;
        module->imports.push_back(std::move(import));
      }
      break;
    }
    case 3: { // function
      std::uint32_t count = 0;
      if (!payload.u32(&count) || count > kMaxFunctions) {
        *error = "the function section has an implausible count";
        return false;
      }
      declared_functions = count;
      seen_function_section = true;
      break;
    }
    case 4: { // table
      std::uint32_t count = 0;
      if (!payload.u32(&count)) {
        *error = "the table section has no count";
        return false;
      }
      if (count != 0) {
        *error = "the module defines a table; tables are not hosted";
        return false;
      }
      break;
    }
    case 5: { // memory
      std::uint32_t count = 0;
      if (!payload.u32(&count)) {
        *error = "the memory section has no count";
        return false;
      }
      if (count > 1) {
        *error = "the module declares " + std::to_string(count) +
                 " memories; multi-memory is not hosted";
        return false;
      }
      if (count == 1) {
        bool has_max = false;
        if (!parse_limits(&payload, &module->memory_min, &has_max, &module->memory_max, error))
          return false;
        module->has_memory = true;
        if (!has_max)
          module->memory_max = limits.max_memory_pages;
        if (module->memory_min > limits.max_memory_pages) {
          *error = "the module asks for " + std::to_string(module->memory_min) +
                   " memory pages; the budget is " + std::to_string(limits.max_memory_pages);
          return false;
        }
        if (module->memory_max > limits.max_memory_pages) {
          *error = "the module may grow to " + std::to_string(module->memory_max) +
                   " memory pages; the budget is " + std::to_string(limits.max_memory_pages);
          return false;
        }
      }
      break;
    }
    case 6: { // global
      std::uint32_t count = 0;
      if (!payload.u32(&count) || count > kMaxTypes) {
        *error = "the global section has an implausible count";
        return false;
      }
      for (std::uint32_t index = 0; index < count; ++index) {
        std::uint8_t type_byte = 0;
        std::uint8_t mutability = 0;
        GlobalDef global;
        if (!payload.u8(&type_byte) || !parse_valtype(type_byte, &global.type, error) ||
            !payload.u8(&mutability) || mutability > 1) {
          if (error->empty())
            *error = "global " + std::to_string(index) + " has a malformed type";
          return false;
        }
        global.mut = mutability == 1;
        std::uint8_t opcode = 0;
        if (!payload.u8(&opcode)) {
          *error = "global " + std::to_string(index) + " has no initializer";
          return false;
        }
        std::uint64_t raw = 0;
        std::uint32_t global_index = 0;
        switch (opcode) {
        case 0x41: { // i32.const
          std::uint32_t value = 0;
          std::uint8_t byte = 0;
          std::uint32_t shift = 0;
          bool done = false;
          while (shift < 35) {
            if (!payload.u8(&byte))
              break;
            value |= static_cast<std::uint32_t>(byte & 0x7f) << shift;
            shift += 7;
            if ((byte & 0x80) == 0) {
              done = true;
              break;
            }
          }
          if (!done) {
            *error = "global " + std::to_string(index) + " has a truncated i32 initializer";
            return false;
          }
          if (global.type != ValType::I32) {
            *error = "global " + std::to_string(index) + " is typed " + valtype_text(global.type) +
                     " but has an i32 initializer";
            return false;
          }
          global.value = make_i32(value);
          break;
        }
        case 0x42: {
          std::uint8_t byte = 0;
          std::uint32_t shift = 0;
          bool done = false;
          while (shift < 70) {
            if (!payload.u8(&byte))
              break;
            raw |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
            shift += 7;
            if ((byte & 0x80) == 0) {
              if (shift < 64 && (byte & 0x40) != 0)
                raw |= ~std::uint64_t{0} << shift;
              done = true;
              break;
            }
          }
          if (!done || global.type != ValType::I64) {
            *error = "global " + std::to_string(index) + " has a malformed i64 initializer";
            return false;
          }
          global.value = make_i64(raw);
          break;
        }
        case 0x43: {
          const std::uint8_t* raw_bytes = nullptr;
          if (!payload.bytes(4, &raw_bytes) || global.type != ValType::F32) {
            *error = "global " + std::to_string(index) + " has a malformed f32 initializer";
            return false;
          }
          std::uint32_t bits = 0;
          std::memcpy(&bits, raw_bytes, 4);
          global.value = Value{ValType::F32, bits};
          break;
        }
        case 0x44: {
          const std::uint8_t* raw_bytes = nullptr;
          if (!payload.bytes(8, &raw_bytes) || global.type != ValType::F64) {
            *error = "global " + std::to_string(index) + " has a malformed f64 initializer";
            return false;
          }
          std::uint64_t bits = 0;
          std::memcpy(&bits, raw_bytes, 8);
          global.value = Value{ValType::F64, bits};
          break;
        }
        case 0x23: { // global.get of an earlier immutable global
          if (!payload.u32(&global_index) || global_index >= module->globals.size()) {
            *error = "global " + std::to_string(index) + " references a global that does not exist";
            return false;
          }
          const GlobalDef& source = module->globals[global_index];
          if (source.mut || source.type != global.type) {
            *error =
                "global " + std::to_string(index) + " copies a mutable or differently typed global";
            return false;
          }
          global.value = source.value;
          break;
        }
        default:
          *error = "global " + std::to_string(index) + " uses an unsupported initializer";
          return false;
        }
        std::uint8_t end = 0;
        if (!payload.u8(&end) || end != 0x0b) {
          *error = "global " + std::to_string(index) + " has no initializer end";
          return false;
        }
        module->globals.push_back(global);
      }
      break;
    }
    case 7: { // export
      std::uint32_t count = 0;
      if (!payload.u32(&count) || count > kMaxFunctions) {
        *error = "the export section has an implausible count";
        return false;
      }
      for (std::uint32_t index = 0; index < count; ++index) {
        std::string name;
        std::uint8_t kind = 0;
        std::uint32_t target = 0;
        if (!payload.name(&name) || !payload.u8(&kind) || !payload.u32(&target)) {
          *error = "export " + std::to_string(index) + " runs past the section";
          return false;
        }
        if (kind != 0)
          continue; // a memory or global export is not a lifecycle entry point
        if (!module->functions_by_export.emplace(name, target).second) {
          *error = "the export \"" + name + "\" is declared twice";
          return false;
        }
      }
      break;
    }
    case 8: { // start
      if (!payload.u32(&module->start)) {
        *error = "the start section has no function index";
        return false;
      }
      module->has_start = true;
      seen_start = true;
      break;
    }
    case 9: { // element
      std::uint32_t count = 0;
      if (!payload.u32(&count)) {
        *error = "the element section has no count";
        return false;
      }
      if (count != 0) {
        *error = "the module uses an element segment; tables are not hosted";
        return false;
      }
      break;
    }
    case 10: { // code
      std::uint32_t count = 0;
      if (!payload.u32(&count) || count > kMaxFunctions) {
        *error = "the code section has an implausible count";
        return false;
      }
      if (count != 0 && !seen_function_section) {
        *error = "the code section has bodies but there is no function section";
        return false;
      }
      if (seen_function_section && count != declared_functions) {
        *error = "the function section declares " + std::to_string(declared_functions) +
                 " functions but the code section has " + std::to_string(count);
        return false;
      }
      module->funcs.reserve(count);
      for (std::uint32_t index = 0; index < count; ++index) {
        std::uint32_t body_size = 0;
        Reader body_reader(nullptr, 0);
        if (!payload.u32(&body_size) || !payload.sub(body_size, &body_reader)) {
          *error = "code body " + std::to_string(index) + " runs past the section";
          return false;
        }
        payload.advance(body_size);

        FuncBody function;
        std::uint32_t groups = 0;
        if (!body_reader.u32(&groups) || groups > kMaxLocals) {
          *error = "code body " + std::to_string(index) + " has an implausible local count";
          return false;
        }
        for (std::uint32_t group = 0; group < groups; ++group) {
          std::uint32_t repeats = 0;
          std::uint8_t type_byte = 0;
          ValType type{};
          if (!body_reader.u32(&repeats) || !body_reader.u8(&type_byte) ||
              !parse_valtype(type_byte, &type, error)) {
            if (error->empty())
              *error = "code body " + std::to_string(index) + " has a malformed local declaration";
            return false;
          }
          if (repeats > kMaxLocals || function.locals.size() + repeats > kMaxLocals) {
            *error = "code body " + std::to_string(index) + " declares too many locals";
            return false;
          }
          function.locals.insert(function.locals.end(), repeats, type);
        }
        // `body_reader` is a sub-reader, so its position is relative to the
        // body start while the executor needs an offset into the whole file.
        // Keep both: the absolute offset for `frame.body` and the relative one
        // for validation (whose pointer already starts at the body).
        const std::size_t body_relative = body_reader.position();
        function.body_offset =
            static_cast<std::size_t>(body_reader.data() - module->bytes.data()) + body_relative;
        function.body_size = body_reader.remaining();
        function.type_index = 0;
        if (!validate_body(body_reader.data() + body_relative, function.body_size, &function.blocks,
                           error)) {
          *error = "code body " + std::to_string(index) + ": " + *error;
          return false;
        }
        module->funcs.push_back(std::move(function));
      }
      break;
    }
    case 11: { // data
      std::uint32_t count = 0;
      if (!payload.u32(&count) || count > kMaxTypes) {
        *error = "the data section has an implausible count";
        return false;
      }
      for (std::uint32_t index = 0; index < count; ++index) {
        std::uint8_t flags = 0;
        if (!payload.u8(&flags)) {
          *error = "data segment " + std::to_string(index) + " runs past the section";
          return false;
        }
        if (flags != 0) {
          *error = "data segment " + std::to_string(index) +
                   " is not an active segment in memory 0 (passive segments are not hosted)";
          return false;
        }
        std::uint8_t opcode = 0;
        std::uint32_t offset = 0;
        if (!payload.u8(&opcode) || opcode != 0x41) {
          *error =
              "data segment " + std::to_string(index) + " has an unsupported offset expression";
          return false;
        }
        std::uint8_t byte = 0;
        std::uint32_t shift = 0;
        bool done = false;
        while (shift < 35) {
          if (!payload.u8(&byte))
            break;
          offset |= static_cast<std::uint32_t>(byte & 0x7f) << shift;
          shift += 7;
          if ((byte & 0x80) == 0) {
            done = true;
            break;
          }
        }
        std::uint8_t end = 0;
        if (!done || !payload.u8(&end) || end != 0x0b) {
          *error = "data segment " + std::to_string(index) + " has a malformed offset expression";
          return false;
        }
        std::uint32_t size = 0;
        const std::uint8_t* bytes = nullptr;
        if (!payload.u32(&size) || !payload.bytes(size, &bytes)) {
          *error = "data segment " + std::to_string(index) + " runs past the section";
          return false;
        }
        DataSegment segment;
        segment.offset = offset;
        segment.bytes.assign(bytes, bytes + size);
        module->data.push_back(std::move(segment));
      }
      break;
    }
    case 12: { // data count
      std::uint32_t count = 0;
      if (!payload.u32(&count)) {
        *error = "the data count section has no count";
        return false;
      }
      break;
    }
    case 13: { // tag
      std::uint32_t count = 0;
      if (!payload.u32(&count)) {
        *error = "the tag section has no count";
        return false;
      }
      if (count != 0) {
        *error = "the module uses exception tags; exceptions are not hosted";
        return false;
      }
      break;
    }
    default: {
      char text[64];
      std::snprintf(text, sizeof(text), "unknown section id %u", id);
      *error = text;
      return false;
    }
    }
    (void)seen_start;
  }

  // The function section names each body's type; fill them in now that both
  // sections have been read.
  if (seen_function_section) {
    // Re-read the function section's type indices. The gate has already
    // checked the section order, so it is somewhere before the code section;
    // parsing it a second time is cheaper than holding a second copy.
    Reader again(data + 8, size - 8);
    while (again.remaining() != 0) {
      std::uint8_t id = 0;
      std::uint32_t length = 0;
      if (!again.u8(&id) || !again.u32(&length) || length > again.remaining())
        break;
      Reader payload(nullptr, 0);
      if (!again.sub(length, &payload))
        break;
      again.advance(length);
      if (id != 3)
        continue;
      std::uint32_t count = 0;
      if (!payload.u32(&count))
        break;
      for (std::uint32_t index = 0; index < count && index < module->funcs.size(); ++index) {
        std::uint32_t type_index = 0;
        if (!payload.u32(&type_index))
          break;
        if (type_index >= module->types.size()) {
          *error = "function " + std::to_string(index) + " names an undeclared type";
          return false;
        }
        module->funcs[index].type_index = type_index;
      }
      break;
    }
    if (module->funcs.size() != declared_functions) {
      *error = "the function section declares " + std::to_string(declared_functions) +
               " functions but " + std::to_string(module->funcs.size()) + " bodies were read";
      return false;
    }
  }

  for (const auto& entry : module->functions_by_export) {
    if (entry.second >= module->function_count()) {
      *error = "the export \"" + entry.first + "\" names a function that does not exist";
      return false;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// The machine
// ---------------------------------------------------------------------------

struct Label {
  bool is_loop = false;
  std::size_t height = 0;
  std::size_t branch_arity = 0;
  std::size_t end_arity = 0;
  std::size_t target = 0;
};

struct Frame {
  const FuncBody* function = nullptr;
  const FuncType* type = nullptr;
  const std::uint8_t* body = nullptr;
  std::size_t size = 0;
  std::size_t pc = 0;
  std::size_t stack_base = 0;
  std::vector<Value> locals;
  std::vector<Label> labels;
};

class Machine {
public:
  Machine(const ParsedModule& module, const Limits& limits, Host& host, RunReport* report)
      : module_(module), limits_(limits), host_(host), report_(report) {}

  void set_deadline(std::chrono::steady_clock::time_point deadline) {
    deadline_ = deadline;
  }

  void instantiate() {
    if (module_.has_memory) {
      const std::size_t pages = module_.memory_min;
      memory_.assign(pages * kPageBytes, 0);
      max_pages_ = module_.memory_max;
      report_->peak_pages = static_cast<std::uint32_t>(pages);
    }
    globals_ = module_.globals;
    for (const DataSegment& segment : module_.data) {
      const std::uint64_t end = static_cast<std::uint64_t>(segment.offset) + segment.bytes.size();
      if (end > memory_.size()) {
        throw Stop{"data segment is outside the module's memory", StopKind::Refuse};
      }
      if (!segment.bytes.empty())
        std::memcpy(memory_.data() + segment.offset, segment.bytes.data(), segment.bytes.size());
    }
    if (module_.has_start)
      call_lifecycle(module_.start, false);
  }

  std::int32_t call_lifecycle(std::uint32_t function_index, bool with_argument,
                              std::uint32_t argument = 1) {
    stack_.clear();
    frames_.clear();
    if (with_argument)
      stack_.push_back(make_i32(argument));
    call_index(function_index);
    try {
      execute();
    } catch (...) {
      report_->steps += steps_;
      throw;
    }
    report_->steps += steps_;
    if (stack_.empty())
      return 0;
    const std::int32_t result = as_i32(stack_.back());
    stack_.clear();
    return result;
  }

  // `init-plugin` is synchronous, takes nothing and has no result.
  void call_void(std::uint32_t function_index) {
    stack_.clear();
    frames_.clear();
    call_index(function_index);
    try {
      execute();
    } catch (...) {
      report_->steps += steps_;
      throw;
    }
    report_->steps += steps_;
    stack_.clear();
  }

  // A stackful async lift: the core function takes the flattened parameters,
  // returns no core result, and must call `task.return` before its last thread
  // exits. The caller only supports the synchronous-completion case, which is
  // what a Pumpkin on-load/on-unload with no awaited host call produces.
  bool call_async(std::uint32_t function_index, bool with_handle, std::string* error) {
    stack_.clear();
    frames_.clear();
    task_ = TaskResult{};
    if (with_handle)
      stack_.push_back(make_i32(1));
    call_index(function_index);
    try {
      execute();
    } catch (...) {
      report_->steps += steps_;
      throw;
    }
    report_->steps += steps_;
    if (!task_.called) {
      *error = "the async export returned without calling task.return";
      return false;
    }
    if (!task_.ok) {
      *error = task_.error;
      return false;
    }
    return true;
  }

private:
  TaskResult task_;

  void check_clock() {
    if (std::chrono::steady_clock::now() >= deadline_)
      budget("wall-clock budget exhausted (" + std::to_string(limits_.max_millis) + " ms)");
  }

  Value pop() {
    if (stack_.empty())
      trap("operand stack underflow");
    const Value value = stack_.back();
    stack_.pop_back();
    return value;
  }

  void push(const Value& value) {
    stack_.push_back(value);
  }
  void push_i32(std::uint32_t value) {
    stack_.push_back(make_i32(value));
  }

  std::uint8_t* memory_at(std::uint64_t address, std::uint64_t width) {
    const std::uint64_t end = address + width;
    if (end < address || end > memory_.size())
      trap("out of bounds memory access");
    return memory_.data() + address;
  }

  std::string host_string(std::uint32_t pointer, std::uint32_t length) {
    if (length == 0)
      return {};
    const std::uint8_t* bytes = memory_at(pointer, length);
    host_bytes_ += length;
    if (host_bytes_ > limits_.max_host_bytes)
      budget("host message budget exhausted (" + std::to_string(limits_.max_host_bytes) +
             " bytes)");
    return std::string(reinterpret_cast<const char*>(bytes), length);
  }

public:
  // A lifted string result: the core function returns a pointer to a
  // (pointer, length) pair in memory 0. `memory_at` bounds-checks the pair and
  // `host_string` bounds-checks and charges the bytes it names.
  std::string lift_string(std::uint32_t return_pointer) {
    const std::uint8_t* pair = memory_at(return_pointer, 8);
    const std::uint32_t pointer =
        static_cast<std::uint32_t>(pair[0]) | (static_cast<std::uint32_t>(pair[1]) << 8) |
        (static_cast<std::uint32_t>(pair[2]) << 16) | (static_cast<std::uint32_t>(pair[3]) << 24);
    const std::uint32_t length =
        static_cast<std::uint32_t>(pair[4]) | (static_cast<std::uint32_t>(pair[5]) << 8) |
        (static_cast<std::uint32_t>(pair[6]) << 16) | (static_cast<std::uint32_t>(pair[7]) << 24);
    return host_string(pointer, length);
  }

private:
  void record(std::vector<std::string>* lines, const std::string& prefix, const std::string& text) {
    if (lines->size() >= kMaxReportedLines)
      return;
    lines->push_back(prefix + text);
  }

  // `br`/`br_table`/`return` all need the same stack normalisation.
  void unwind_to(std::size_t height, std::size_t arity) {
    if (arity != 0) {
      if (stack_.size() <= height)
        trap("branch is missing its result value");
      stack_[height] = stack_.back();
    }
    stack_.resize(height + arity);
  }

  void do_return() {
    Frame& frame = frames_.back();
    const bool has_result = frame.type->has_result;
    const std::size_t base = frame.stack_base;
    unwind_to(base, has_result ? 1 : 0);
    frames_.pop_back();
  }

  void call_index(std::uint32_t index) {
    if (index < module_.imports.size()) {
      call_host(index);
      return;
    }
    const std::size_t defined = index - module_.imports.size();
    if (defined >= module_.funcs.size())
      trap("call to a function that does not exist");
    const FuncBody& function = module_.funcs[defined];
    if (function.type_index >= module_.types.size())
      trap("function has no type");
    const FuncType& type = module_.types[function.type_index];
    if (stack_.size() < type.params.size())
      trap("call is missing its arguments");
    const std::size_t base = stack_.size() - type.params.size();

    Frame frame;
    frame.function = &function;
    frame.type = &type;
    frame.body = module_.bytes.data() + function.body_offset;
    frame.size = function.body_size;
    frame.stack_base = base;
    frame.locals.resize(type.params.size() + function.locals.size());
    for (std::size_t i = 0; i < type.params.size(); ++i)
      frame.locals[i] = stack_[base + i];
    for (std::size_t i = 0; i < function.locals.size(); ++i)
      frame.locals[type.params.size() + i] = zero_of(function.locals[i]);
    stack_.resize(base);

    frames_.push_back(std::move(frame));
    if (frames_.size() > limits_.max_call_depth) {
      frames_.pop_back();
      budget("call depth budget exhausted (" + std::to_string(limits_.max_call_depth) + " frames)");
    }
    if (frames_.size() > report_->peak_depth)
      report_->peak_depth = frames_.size();
  }

  void record_host_call(std::string_view name, std::int64_t value) {
    report_->host_calls.push_back(std::string(name) + "=" + std::to_string(value));
  }

  void call_host(std::uint32_t index) {
    const HostImport& import = module_.imports[index];
    const FuncType& type = module_.types[import.type_index];
    std::uint32_t arguments[4] = {};
    const std::size_t count = type.params.size();
    if (count > 4)
      trap("a host import has more parameters than the ABI allows");
    for (std::size_t i = count; i > 0; --i)
      arguments[i - 1] = as_u32(pop());

    switch (import.id) {
    case HostId::Log: {
      const std::string text = host_string(arguments[0], arguments[1]);
      record(&report_->log, "log: ", text);
      host_.log(text);
      return;
    }
    case HostId::LogLevel: {
      const std::int32_t level = static_cast<std::int32_t>(arguments[0]);
      const std::string text = host_string(arguments[1], arguments[2]);
      record(&report_->log, "log: ", text);
      record_host_call("log_level", level);
      host_.log_level(level, text);
      return;
    }
    case HostId::Reply:
    case HostId::PlayerMessage:
    case HostId::Broadcast: {
      const std::string text = host_string(arguments[0], arguments[1]);
      record(&report_->messages, "", text);
      host_.message(text);
      return;
    }
    case HostId::PumpkinLog: {
      // Pumpkin's `log(level, message)`: the level is metadata the server
      // prefix can carry, the message is the UTF-8 pair. Record the level too,
      // so a report can observe the severity the component passed.
      const std::int32_t level = static_cast<std::int32_t>(arguments[0]);
      const std::string text = host_string(arguments[1], arguments[2]);
      record(&report_->log, "log: ", text);
      record_host_call("log_level", level);
      host_.log_level(level, text);
      return;
    }
    case HostId::PlayerCount: {
      const std::int32_t value = host_.player_count();
      record_host_call("player_count", value);
      push_i32(static_cast<std::uint32_t>(value));
      return;
    }
    case HostId::WorldGetBlock:
      push_i32(static_cast<std::uint32_t>(host_.world_get_block(
          static_cast<std::int32_t>(arguments[0]), static_cast<std::int32_t>(arguments[1]),
          static_cast<std::int32_t>(arguments[2]))));
      return;
    case HostId::WorldSetBlock:
      push_i32(static_cast<std::uint32_t>(host_.world_set_block(
          static_cast<std::int32_t>(arguments[0]), static_cast<std::int32_t>(arguments[1]),
          static_cast<std::int32_t>(arguments[2]), static_cast<std::int32_t>(arguments[3]))));
      return;
    case HostId::WorldTime: {
      const std::int64_t value = host_.world_time();
      record_host_call("world_time", value);
      push(make_i64(static_cast<std::uint64_t>(value)));
      return;
    }
    case HostId::WorldWeather: {
      const std::int32_t value = host_.world_weather();
      record_host_call("world_weather", value);
      push_i32(static_cast<std::uint32_t>(value));
      return;
    }
    case HostId::WorldIsRaining: {
      const bool value = host_.world_weather() != 0;
      record_host_call("world_is_raining", value ? 1 : 0);
      push_i32(value ? 1u : 0u);
      return;
    }
    case HostId::WorldIsThundering: {
      const bool value = host_.world_weather() == 2;
      record_host_call("world_is_thundering", value ? 1 : 0);
      push_i32(value ? 1u : 0u);
      return;
    }
    case HostId::EntityFind: {
      const std::string name = host_string(arguments[0], arguments[1]);
      push_i32(static_cast<std::uint32_t>(host_.entity_find(name)));
      return;
    }
    case HostId::ConfigGet: {
      const std::string key = host_string(arguments[0], arguments[1]);
      std::string value;
      const std::int32_t found = host_.config_get(key, &value);
      if (found < 0) {
        push_i32(static_cast<std::uint32_t>(-1));
        return;
      }
      const std::uint32_t capacity = arguments[3];
      if (value.size() > capacity) {
        push_i32(static_cast<std::uint32_t>(-2));
        return;
      }
      if (!value.empty()) {
        std::uint8_t* destination = memory_at(arguments[2], value.size());
        std::memcpy(destination, value.data(), value.size());
      }
      host_bytes_ += value.size();
      if (host_bytes_ > limits_.max_host_bytes)
        budget("host message budget exhausted (" + std::to_string(limits_.max_host_bytes) +
               " bytes)");
      push_i32(static_cast<std::uint32_t>(value.size()));
      return;
    }
    case HostId::ConfigSet: {
      const std::string key = host_string(arguments[0], arguments[1]);
      const std::string value = host_string(arguments[2], arguments[3]);
      push_i32(static_cast<std::uint32_t>(host_.config_set(key, value)));
      return;
    }
    case HostId::TaskReturn: {
      if (task_.called)
        trap("task.return was called twice by one async export");
      if (arguments[0] != 0 && arguments[0] != 1)
        trap("task.return carries an invalid result discriminant");
      task_.called = true;
      task_.ok = arguments[0] == 0;
      if (!task_.ok)
        task_.error = host_string(arguments[1], arguments[2]);
      return;
    }
    case HostId::ResourceDrop:
      // The host owns the context handle; dropping it only ends the borrow.
      return;
    }
  }

  // Reads a load/store's two immediates.
  std::uint32_t memarg(const std::uint8_t* body, std::size_t size, std::size_t* pc) {
    std::uint32_t align = 0;
    std::uint32_t offset = 0;
    if (!body_uleb(body, size, pc, &align) || !body_uleb(body, size, pc, &offset))
      trap("a memory immediate runs past the body");
    return offset;
  }

  void execute();

  const ParsedModule& module_;
  Limits limits_;
  Host& host_;
  RunReport* report_;
  std::vector<std::uint8_t> memory_;
  std::vector<GlobalDef> globals_;
  std::vector<Value> stack_;
  std::vector<Frame> frames_;
  std::chrono::steady_clock::time_point deadline_ = std::chrono::steady_clock::now();
  std::uint64_t steps_ = 0;
  std::uint64_t host_bytes_ = 0;
  std::uint32_t max_pages_ = 0;
};

const BlockEnds* find_block(const std::vector<BlockEnds>& blocks, std::size_t start) {
  const auto it = std::lower_bound(
      blocks.begin(), blocks.end(), start,
      [](const BlockEnds& block, std::size_t value) { return block.start < value; });
  if (it != blocks.end() && it->start == start)
    return &*it;
  return nullptr;
}

// Float helpers with the MVP's exact edge cases.
float wasm_min_f32(float a, float b) {
  if (std::isnan(a) || std::isnan(b))
    return std::numeric_limits<float>::quiet_NaN();
  if (a == 0.0f && b == 0.0f)
    return std::signbit(a) ? a : b;
  return a < b ? a : b;
}
float wasm_max_f32(float a, float b) {
  if (std::isnan(a) || std::isnan(b))
    return std::numeric_limits<float>::quiet_NaN();
  if (a == 0.0f && b == 0.0f)
    return std::signbit(a) ? b : a;
  return a > b ? a : b;
}
double wasm_min_f64(double a, double b) {
  if (std::isnan(a) || std::isnan(b))
    return std::numeric_limits<double>::quiet_NaN();
  if (a == 0.0 && b == 0.0)
    return std::signbit(a) ? a : b;
  return a < b ? a : b;
}
double wasm_max_f64(double a, double b) {
  if (std::isnan(a) || std::isnan(b))
    return std::numeric_limits<double>::quiet_NaN();
  if (a == 0.0 && b == 0.0)
    return std::signbit(a) ? b : a;
  return a > b ? a : b;
}

std::uint32_t clz32(std::uint32_t value) {
  if (value == 0)
    return 32;
#if defined(__GNUC__) || defined(__clang__)
  return static_cast<std::uint32_t>(__builtin_clz(value));
#else
  std::uint32_t count = 0;
  while ((value & 0x80000000u) == 0) {
    value <<= 1;
    ++count;
  }
  return count;
#endif
}

std::uint32_t ctz32(std::uint32_t value) {
  if (value == 0)
    return 32;
#if defined(__GNUC__) || defined(__clang__)
  return static_cast<std::uint32_t>(__builtin_ctz(value));
#else
  std::uint32_t count = 0;
  while ((value & 1u) == 0) {
    value >>= 1;
    ++count;
  }
  return count;
#endif
}

std::uint32_t popcnt32(std::uint32_t value) {
#if defined(__GNUC__) || defined(__clang__)
  return static_cast<std::uint32_t>(__builtin_popcount(value));
#else
  std::uint32_t count = 0;
  while (value != 0) {
    value &= value - 1;
    ++count;
  }
  return count;
#endif
}

std::uint64_t clz64(std::uint64_t value) {
  if (value == 0)
    return 64;
#if defined(__GNUC__) || defined(__clang__)
  return static_cast<std::uint64_t>(__builtin_clzll(value));
#else
  std::uint64_t count = 0;
  while ((value & 0x8000000000000000ull) == 0) {
    value <<= 1;
    ++count;
  }
  return count;
#endif
}

std::uint64_t ctz64(std::uint64_t value) {
  if (value == 0)
    return 64;
#if defined(__GNUC__) || defined(__clang__)
  return static_cast<std::uint64_t>(__builtin_ctzll(value));
#else
  std::uint64_t count = 0;
  while ((value & 1ull) == 0) {
    value >>= 1;
    ++count;
  }
  return count;
#endif
}

std::uint64_t popcnt64(std::uint64_t value) {
#if defined(__GNUC__) || defined(__clang__)
  return static_cast<std::uint64_t>(__builtin_popcountll(value));
#else
  std::uint64_t count = 0;
  while (value != 0) {
    value &= value - 1;
    ++count;
  }
  return count;
#endif
}

std::uint32_t rotl32(std::uint32_t value, std::uint32_t amount) {
  amount &= 31;
  return amount == 0 ? value : (value << amount) | (value >> (32 - amount));
}
std::uint32_t rotr32(std::uint32_t value, std::uint32_t amount) {
  amount &= 31;
  return amount == 0 ? value : (value >> amount) | (value << (32 - amount));
}
std::uint64_t rotl64(std::uint64_t value, std::uint64_t amount) {
  amount &= 63;
  return amount == 0 ? value : (value << amount) | (value >> (64 - amount));
}
std::uint64_t rotr64(std::uint64_t value, std::uint64_t amount) {
  amount &= 63;
  return amount == 0 ? value : (value >> amount) | (value << (64 - amount));
}

std::int32_t trunc_i32(double value) {
  if (std::isnan(value))
    trap("invalid conversion to integer");
  const double truncated = std::trunc(value);
  if (!(truncated >= -2147483648.0 && truncated < 2147483648.0))
    trap("integer overflow in conversion");
  return static_cast<std::int32_t>(truncated);
}
std::uint32_t trunc_u32(double value) {
  if (std::isnan(value))
    trap("invalid conversion to integer");
  const double truncated = std::trunc(value);
  if (!(truncated > -1.0 && truncated < 4294967296.0))
    trap("integer overflow in conversion");
  return static_cast<std::uint32_t>(truncated);
}
std::int64_t trunc_i64(double value) {
  if (std::isnan(value))
    trap("invalid conversion to integer");
  const double truncated = std::trunc(value);
  if (!(truncated >= -9223372036854775808.0 && truncated < 9223372036854775808.0))
    trap("integer overflow in conversion");
  return static_cast<std::int64_t>(truncated);
}
std::uint64_t trunc_u64(double value) {
  if (std::isnan(value))
    trap("invalid conversion to integer");
  const double truncated = std::trunc(value);
  if (!(truncated > -1.0 && truncated < 18446744073709551616.0))
    trap("integer overflow in conversion");
  return static_cast<std::uint64_t>(truncated);
}

void Machine::execute() {
  steps_ = 0;
  while (!frames_.empty()) {
    Frame& frame = frames_.back();
    const std::uint8_t* body = frame.body;
    const std::size_t size = frame.size;
    std::size_t pc = frame.pc;
    if (pc >= size) {
      do_return();
      continue;
    }
    const std::size_t at = pc;
    const std::uint8_t opcode = body[pc++];
    ++steps_;
    if (steps_ > limits_.max_steps)
      budget("step budget exhausted (" + std::to_string(limits_.max_steps) + " instructions)");
    if ((steps_ & 1023) == 0)
      check_clock();

    switch (opcode) {
    case 0x00: // unreachable
      trap("unreachable executed");
    case 0x01: // nop
      break;
    case 0x02: { // block
      const BlockEnds* block = find_block(frame.function->blocks, at);
      if (block == nullptr)
        trap("a block has no matching end");
      // The body starts after the block-type byte, which the loader consumed.
      pc = block->body;
      frame.labels.push_back(Label{false, stack_.size(), block->arity, block->arity, block->end});
      break;
    }
    case 0x03: { // loop
      const BlockEnds* block = find_block(frame.function->blocks, at);
      if (block == nullptr)
        trap("a loop has no matching end");
      pc = block->body;
      frame.labels.push_back(Label{true, stack_.size(), 0, block->arity, block->body});
      break;
    }
    case 0x04: { // if
      const BlockEnds* block = find_block(frame.function->blocks, at);
      if (block == nullptr)
        trap("an `if` has no matching end");
      const std::uint32_t condition = as_u32(pop());
      if (condition != 0) {
        pc = block->body;
        frame.labels.push_back(Label{false, stack_.size(), block->arity, block->arity, block->end});
      } else if (block->has_else) {
        frame.labels.push_back(Label{false, stack_.size(), block->arity, block->arity, block->end});
        pc = block->else_body;
      } else {
        unwind_to(stack_.size(), 0);
        pc = block->end;
      }
      break;
    }
    case 0x05: { // else: the then-branch is done
      if (frame.labels.empty())
        trap("`else` without a label");
      const Label label = frame.labels.back();
      frame.labels.pop_back();
      unwind_to(label.height, label.end_arity);
      pc = label.target;
      break;
    }
    case 0x0b: { // end
      if (frame.labels.empty()) {
        frames_.back().pc = pc;
        do_return();
        continue;
      }
      const Label label = frame.labels.back();
      frame.labels.pop_back();
      unwind_to(label.height, label.end_arity);
      break;
    }
    case 0x0c: { // br
      std::uint32_t depth = 0;
      if (!body_uleb(body, size, &pc, &depth))
        trap("a branch immediate runs past the body");
      if (depth >= frame.labels.size()) {
        frames_.back().pc = pc;
        do_return();
        continue;
      }
      const Label& label = frame.labels[frame.labels.size() - 1 - depth];
      // `br 0` back to the innermost loop is the interpreter's hottest branch.
      // A loop label stays on the label stack and a loop takes no branch
      // arguments, so skip the generic copy-and-resize path.
      if (label.is_loop && depth == 0) {
        unwind_to(label.height, 0);
        pc = label.target;
        break;
      }
      const Label target = label;
      unwind_to(target.height, target.branch_arity);
      frame.labels.resize(frame.labels.size() - (target.is_loop ? depth : depth + 1));
      pc = target.target;
      break;
    }
    case 0x0d: { // br_if
      std::uint32_t depth = 0;
      if (!body_uleb(body, size, &pc, &depth))
        trap("a branch immediate runs past the body");
      if (as_u32(pop()) == 0)
        break;
      if (depth >= frame.labels.size()) {
        frames_.back().pc = pc;
        do_return();
        continue;
      }
      const Label& label = frame.labels[frame.labels.size() - 1 - depth];
      if (label.is_loop && depth == 0) {
        unwind_to(label.height, 0);
        pc = label.target;
        break;
      }
      const Label target = label;
      unwind_to(target.height, target.branch_arity);
      frame.labels.resize(frame.labels.size() - (target.is_loop ? depth : depth + 1));
      pc = target.target;
      break;
    }
    case 0x0e: { // br_table
      std::uint32_t count = 0;
      if (!body_uleb(body, size, &pc, &count))
        trap("br_table's target count runs past the body");
      // Every target is one byte or more, so a count larger than the body is a
      // malformed module rather than something to allocate for.
      if (count > size)
        trap("br_table's target count runs past the body");
      const std::size_t table_start = pc;
      std::uint32_t fallback = 0;
      for (std::uint32_t i = 0; i <= count; ++i) {
        std::uint32_t depth = 0;
        if (!body_uleb(body, size, &pc, &depth))
          trap("a br_table target runs past the body");
        if (i == count)
          fallback = depth;
      }
      const std::uint32_t index = as_u32(pop());
      std::uint32_t selected = fallback;
      if (index < count) {
        std::size_t cursor = table_start;
        for (std::uint32_t i = 0; i <= index; ++i) {
          if (!body_uleb(body, size, &cursor, &selected))
            trap("a br_table target runs past the body");
        }
      }
      if (selected >= frame.labels.size()) {
        frames_.back().pc = pc;
        do_return();
        continue;
      }
      const Label label = frame.labels[frame.labels.size() - 1 - selected];
      unwind_to(label.height, label.branch_arity);
      frame.labels.resize(frame.labels.size() - (label.is_loop ? selected : selected + 1));
      pc = label.target;
      break;
    }
    case 0x0f: // return
      frames_.back().pc = pc;
      do_return();
      continue;
    case 0x10: { // call
      std::uint32_t index = 0;
      if (!body_uleb(body, size, &pc, &index))
        trap("a call immediate runs past the body");
      frames_.back().pc = pc;
      call_index(index);
      continue;
    }
    case 0x1a: // drop
      pop();
      break;
    case 0x1b: { // select
      const std::uint32_t condition = as_u32(pop());
      const Value other = pop();
      const Value first = pop();
      push(condition != 0 ? first : other);
      break;
    }
    case 0x20: { // local.get
      std::uint32_t index = 0;
      if (!body_uleb(body, size, &pc, &index) || index >= frame.locals.size())
        trap("local.get reads a local that does not exist");
      push(frame.locals[index]);
      break;
    }
    case 0x21: { // local.set
      std::uint32_t index = 0;
      if (!body_uleb(body, size, &pc, &index) || index >= frame.locals.size())
        trap("local.set writes a local that does not exist");
      frame.locals[index] = pop();
      break;
    }
    case 0x22: { // local.tee
      std::uint32_t index = 0;
      if (!body_uleb(body, size, &pc, &index) || index >= frame.locals.size())
        trap("local.tee writes a local that does not exist");
      if (stack_.empty())
        trap("operand stack underflow");
      frame.locals[index] = stack_.back();
      break;
    }
    case 0x23: { // global.get
      std::uint32_t index = 0;
      if (!body_uleb(body, size, &pc, &index) || index >= globals_.size())
        trap("global.get reads a global that does not exist");
      push(globals_[index].value);
      break;
    }
    case 0x24: { // global.set
      std::uint32_t index = 0;
      if (!body_uleb(body, size, &pc, &index) || index >= globals_.size())
        trap("global.set writes a global that does not exist");
      if (!globals_[index].mut)
        trap("global.set writes an immutable global");
      globals_[index].value = pop();
      break;
    }
    case 0x28: { // i32.load
      const std::uint32_t offset = memarg(body, size, &pc);
      std::uint32_t value = 0;
      std::memcpy(&value, memory_at(as_u32(pop()) + offset, 4), 4);
      push_i32(value);
      break;
    }
    case 0x29: { // i64.load
      const std::uint32_t offset = memarg(body, size, &pc);
      std::uint64_t value = 0;
      std::memcpy(&value, memory_at(as_u32(pop()) + offset, 8), 8);
      push(make_i64(value));
      break;
    }
    case 0x2a: { // f32.load
      const std::uint32_t offset = memarg(body, size, &pc);
      std::uint32_t bits = 0;
      std::memcpy(&bits, memory_at(as_u32(pop()) + offset, 4), 4);
      push(Value{ValType::F32, bits});
      break;
    }
    case 0x2b: { // f64.load
      const std::uint32_t offset = memarg(body, size, &pc);
      std::uint64_t bits = 0;
      std::memcpy(&bits, memory_at(as_u32(pop()) + offset, 8), 8);
      push(Value{ValType::F64, bits});
      break;
    }
    case 0x2c: { // i32.load8_s
      const std::uint32_t offset = memarg(body, size, &pc);
      const std::uint8_t raw = *memory_at(as_u32(pop()) + offset, 1);
      push_i32(
          static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(raw))));
      break;
    }
    case 0x2d: { // i32.load8_u
      const std::uint32_t offset = memarg(body, size, &pc);
      push_i32(*memory_at(as_u32(pop()) + offset, 1));
      break;
    }
    case 0x2e: { // i32.load16_s
      const std::uint32_t offset = memarg(body, size, &pc);
      std::int16_t value = 0;
      std::memcpy(&value, memory_at(as_u32(pop()) + offset, 2), 2);
      push_i32(static_cast<std::uint32_t>(static_cast<std::int32_t>(value)));
      break;
    }
    case 0x2f: { // i32.load16_u
      const std::uint32_t offset = memarg(body, size, &pc);
      std::uint16_t value = 0;
      std::memcpy(&value, memory_at(as_u32(pop()) + offset, 2), 2);
      push_i32(value);
      break;
    }
    case 0x30: { // i64.load8_s
      const std::uint32_t offset = memarg(body, size, &pc);
      const std::uint8_t raw = *memory_at(as_u32(pop()) + offset, 1);
      push(make_i64(
          static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int8_t>(raw)))));
      break;
    }
    case 0x31: { // i64.load8_u
      const std::uint32_t offset = memarg(body, size, &pc);
      push(make_i64(*memory_at(as_u32(pop()) + offset, 1)));
      break;
    }
    case 0x32: { // i64.load16_s
      const std::uint32_t offset = memarg(body, size, &pc);
      std::int16_t value = 0;
      std::memcpy(&value, memory_at(as_u32(pop()) + offset, 2), 2);
      push(make_i64(static_cast<std::uint64_t>(static_cast<std::int64_t>(value))));
      break;
    }
    case 0x33: { // i64.load16_u
      const std::uint32_t offset = memarg(body, size, &pc);
      std::uint16_t value = 0;
      std::memcpy(&value, memory_at(as_u32(pop()) + offset, 2), 2);
      push(make_i64(value));
      break;
    }
    case 0x34: { // i64.load32_s
      const std::uint32_t offset = memarg(body, size, &pc);
      std::int32_t value = 0;
      std::memcpy(&value, memory_at(as_u32(pop()) + offset, 4), 4);
      push(make_i64(static_cast<std::uint64_t>(static_cast<std::int64_t>(value))));
      break;
    }
    case 0x35: { // i64.load32_u
      const std::uint32_t offset = memarg(body, size, &pc);
      std::uint32_t value = 0;
      std::memcpy(&value, memory_at(as_u32(pop()) + offset, 4), 4);
      push(make_i64(value));
      break;
    }
    case 0x36: { // i32.store
      const std::uint32_t offset = memarg(body, size, &pc);
      const std::uint32_t value = as_u32(pop());
      const std::uint32_t address = as_u32(pop()) + offset;
      std::memcpy(memory_at(address, 4), &value, 4);
      break;
    }
    case 0x37: { // i64.store
      const std::uint32_t offset = memarg(body, size, &pc);
      const std::uint64_t value = as_u64(pop());
      const std::uint32_t address = as_u32(pop()) + offset;
      std::memcpy(memory_at(address, 8), &value, 8);
      break;
    }
    case 0x38: { // f32.store
      const std::uint32_t offset = memarg(body, size, &pc);
      const std::uint32_t value = as_u32(pop());
      const std::uint32_t address = as_u32(pop()) + offset;
      std::memcpy(memory_at(address, 4), &value, 4);
      break;
    }
    case 0x39: { // f64.store
      const std::uint32_t offset = memarg(body, size, &pc);
      const std::uint64_t value = as_u64(pop());
      const std::uint32_t address = as_u32(pop()) + offset;
      std::memcpy(memory_at(address, 8), &value, 8);
      break;
    }
    case 0x3a: { // i32.store8
      const std::uint32_t offset = memarg(body, size, &pc);
      const std::uint8_t value = static_cast<std::uint8_t>(as_u32(pop()));
      const std::uint32_t address = as_u32(pop()) + offset;
      *memory_at(address, 1) = value;
      break;
    }
    case 0x3b: { // i32.store16
      const std::uint32_t offset = memarg(body, size, &pc);
      const std::uint16_t value = static_cast<std::uint16_t>(as_u32(pop()));
      const std::uint32_t address = as_u32(pop()) + offset;
      std::memcpy(memory_at(address, 2), &value, 2);
      break;
    }
    case 0x3c: { // i64.store8
      const std::uint32_t offset = memarg(body, size, &pc);
      const std::uint8_t value = static_cast<std::uint8_t>(as_u64(pop()));
      const std::uint32_t address = as_u32(pop()) + offset;
      *memory_at(address, 1) = value;
      break;
    }
    case 0x3d: { // i64.store16
      const std::uint32_t offset = memarg(body, size, &pc);
      const std::uint16_t value = static_cast<std::uint16_t>(as_u64(pop()));
      const std::uint32_t address = as_u32(pop()) + offset;
      std::memcpy(memory_at(address, 2), &value, 2);
      break;
    }
    case 0x3e: { // i64.store32
      const std::uint32_t offset = memarg(body, size, &pc);
      const std::uint32_t value = static_cast<std::uint32_t>(as_u64(pop()));
      const std::uint32_t address = as_u32(pop()) + offset;
      std::memcpy(memory_at(address, 4), &value, 4);
      break;
    }
    case 0x3f: { // memory.size
      if (pc >= size)
        trap("memory.size runs past the body");
      ++pc;
      push_i32(static_cast<std::uint32_t>(memory_.size() / kPageBytes));
      break;
    }
    case 0x40: { // memory.grow
      if (pc >= size)
        trap("memory.grow runs past the body");
      ++pc;
      const std::uint32_t delta = as_u32(pop());
      const std::uint64_t current = memory_.size() / kPageBytes;
      if (delta > max_pages_ || current + delta > max_pages_) {
        push_i32(0xffffffffu);
        break;
      }
      memory_.resize((current + delta) * kPageBytes, 0);
      if (memory_.size() / kPageBytes > report_->peak_pages)
        report_->peak_pages = static_cast<std::uint32_t>(memory_.size() / kPageBytes);
      push_i32(static_cast<std::uint32_t>(current));
      break;
    }
    case 0x41: { // i32.const
      std::uint64_t raw = 0;
      if (!body_sleb(body, size, &pc, &raw))
        trap("an i32 constant runs past the body");
      push_i32(static_cast<std::uint32_t>(raw));
      break;
    }
    case 0x42: { // i64.const
      std::uint64_t raw = 0;
      if (!body_sleb(body, size, &pc, &raw))
        trap("an i64 constant runs past the body");
      push(make_i64(raw));
      break;
    }
    case 0x43: { // f32.const
      if (size - pc < 4)
        trap("an f32 constant runs past the body");
      std::uint32_t bits = 0;
      std::memcpy(&bits, body + pc, 4);
      pc += 4;
      push(Value{ValType::F32, bits});
      break;
    }
    case 0x44: { // f64.const
      if (size - pc < 8)
        trap("an f64 constant runs past the body");
      std::uint64_t bits = 0;
      std::memcpy(&bits, body + pc, 8);
      pc += 8;
      push(Value{ValType::F64, bits});
      break;
    }
    case 0x45: { // i32.eqz
      push_i32(as_u32(pop()) == 0 ? 1 : 0);
      break;
    }
    case 0x46: { // i32.eq
      const std::uint32_t b = as_u32(pop());
      const std::uint32_t a = as_u32(pop());
      push_i32(a == b ? 1 : 0);
      break;
    }
    case 0x47: { // i32.ne
      const std::uint32_t b = as_u32(pop());
      const std::uint32_t a = as_u32(pop());
      push_i32(a != b ? 1 : 0);
      break;
    }
    case 0x48: { // i32.lt_s
      const std::int32_t b = as_i32(pop());
      const std::int32_t a = as_i32(pop());
      push_i32(a < b ? 1 : 0);
      break;
    }
    case 0x49: { // i32.lt_u
      const std::uint32_t b = as_u32(pop());
      const std::uint32_t a = as_u32(pop());
      push_i32(a < b ? 1 : 0);
      break;
    }
    case 0x4a: { // i32.gt_s
      const std::int32_t b = as_i32(pop());
      const std::int32_t a = as_i32(pop());
      push_i32(a > b ? 1 : 0);
      break;
    }
    case 0x4b: { // i32.gt_u
      const std::uint32_t b = as_u32(pop());
      const std::uint32_t a = as_u32(pop());
      push_i32(a > b ? 1 : 0);
      break;
    }
    case 0x4c: { // i32.le_s
      const std::int32_t b = as_i32(pop());
      const std::int32_t a = as_i32(pop());
      push_i32(a <= b ? 1 : 0);
      break;
    }
    case 0x4d: { // i32.le_u
      const std::uint32_t b = as_u32(pop());
      const std::uint32_t a = as_u32(pop());
      push_i32(a <= b ? 1 : 0);
      break;
    }
    case 0x4e: { // i32.ge_s
      const std::int32_t b = as_i32(pop());
      const std::int32_t a = as_i32(pop());
      push_i32(a >= b ? 1 : 0);
      break;
    }
    case 0x4f: { // i32.ge_u
      const std::uint32_t b = as_u32(pop());
      const std::uint32_t a = as_u32(pop());
      push_i32(a >= b ? 1 : 0);
      break;
    }
    case 0x50: { // i64.eqz
      push_i32(as_u64(pop()) == 0 ? 1 : 0);
      break;
    }
    case 0x51: { // i64.eq
      const std::uint64_t b = as_u64(pop());
      const std::uint64_t a = as_u64(pop());
      push_i32(a == b ? 1 : 0);
      break;
    }
    case 0x52: { // i64.ne
      const std::uint64_t b = as_u64(pop());
      const std::uint64_t a = as_u64(pop());
      push_i32(a != b ? 1 : 0);
      break;
    }
    case 0x53: { // i64.lt_s
      const std::int64_t b = as_i64(pop());
      const std::int64_t a = as_i64(pop());
      push_i32(a < b ? 1 : 0);
      break;
    }
    case 0x54: { // i64.lt_u
      const std::uint64_t b = as_u64(pop());
      const std::uint64_t a = as_u64(pop());
      push_i32(a < b ? 1 : 0);
      break;
    }
    case 0x55: { // i64.gt_s
      const std::int64_t b = as_i64(pop());
      const std::int64_t a = as_i64(pop());
      push_i32(a > b ? 1 : 0);
      break;
    }
    case 0x56: { // i64.gt_u
      const std::uint64_t b = as_u64(pop());
      const std::uint64_t a = as_u64(pop());
      push_i32(a > b ? 1 : 0);
      break;
    }
    case 0x57: { // i64.le_s
      const std::int64_t b = as_i64(pop());
      const std::int64_t a = as_i64(pop());
      push_i32(a <= b ? 1 : 0);
      break;
    }
    case 0x58: { // i64.le_u
      const std::uint64_t b = as_u64(pop());
      const std::uint64_t a = as_u64(pop());
      push_i32(a <= b ? 1 : 0);
      break;
    }
    case 0x59: { // i64.ge_s
      const std::int64_t b = as_i64(pop());
      const std::int64_t a = as_i64(pop());
      push_i32(a >= b ? 1 : 0);
      break;
    }
    case 0x5a: { // i64.ge_u
      const std::uint64_t b = as_u64(pop());
      const std::uint64_t a = as_u64(pop());
      push_i32(a >= b ? 1 : 0);
      break;
    }
    case 0x5b: { // f32.eq
      const float b = as_f32(pop());
      const float a = as_f32(pop());
      push_i32(a == b ? 1 : 0);
      break;
    }
    case 0x5c: { // f32.ne
      const float b = as_f32(pop());
      const float a = as_f32(pop());
      push_i32(a != b ? 1 : 0);
      break;
    }
    case 0x5d: { // f32.lt
      const float b = as_f32(pop());
      const float a = as_f32(pop());
      push_i32(a < b ? 1 : 0);
      break;
    }
    case 0x5e: { // f32.gt
      const float b = as_f32(pop());
      const float a = as_f32(pop());
      push_i32(a > b ? 1 : 0);
      break;
    }
    case 0x5f: { // f32.le
      const float b = as_f32(pop());
      const float a = as_f32(pop());
      push_i32(a <= b ? 1 : 0);
      break;
    }
    case 0x60: { // f32.ge
      const float b = as_f32(pop());
      const float a = as_f32(pop());
      push_i32(a >= b ? 1 : 0);
      break;
    }
    case 0x61: { // f64.eq
      const double b = as_f64(pop());
      const double a = as_f64(pop());
      push_i32(a == b ? 1 : 0);
      break;
    }
    case 0x62: { // f64.ne
      const double b = as_f64(pop());
      const double a = as_f64(pop());
      push_i32(a != b ? 1 : 0);
      break;
    }
    case 0x63: { // f64.lt
      const double b = as_f64(pop());
      const double a = as_f64(pop());
      push_i32(a < b ? 1 : 0);
      break;
    }
    case 0x64: { // f64.gt
      const double b = as_f64(pop());
      const double a = as_f64(pop());
      push_i32(a > b ? 1 : 0);
      break;
    }
    case 0x65: { // f64.le
      const double b = as_f64(pop());
      const double a = as_f64(pop());
      push_i32(a <= b ? 1 : 0);
      break;
    }
    case 0x66: { // f64.ge
      const double b = as_f64(pop());
      const double a = as_f64(pop());
      push_i32(a >= b ? 1 : 0);
      break;
    }
    case 0x67: // i32.clz
      push_i32(clz32(as_u32(pop())));
      break;
    case 0x68: // i32.ctz
      push_i32(ctz32(as_u32(pop())));
      break;
    case 0x69: // i32.popcnt
      push_i32(popcnt32(as_u32(pop())));
      break;
    case 0x6a: { // i32.add
      const std::uint32_t b = as_u32(pop());
      const std::uint32_t a = as_u32(pop());
      push_i32(a + b);
      break;
    }
    case 0x6b: { // i32.sub
      const std::uint32_t b = as_u32(pop());
      const std::uint32_t a = as_u32(pop());
      push_i32(a - b);
      break;
    }
    case 0x6c: { // i32.mul
      const std::uint32_t b = as_u32(pop());
      const std::uint32_t a = as_u32(pop());
      push_i32(a * b);
      break;
    }
    case 0x6d: { // i32.div_s
      const std::int32_t b = as_i32(pop());
      const std::int32_t a = as_i32(pop());
      if (b == 0)
        trap("integer divide by zero");
      if (a == std::numeric_limits<std::int32_t>::min() && b == -1)
        trap("integer overflow");
      push_i32(static_cast<std::uint32_t>(a / b));
      break;
    }
    case 0x6e: { // i32.div_u
      const std::uint32_t b = as_u32(pop());
      const std::uint32_t a = as_u32(pop());
      if (b == 0)
        trap("integer divide by zero");
      push_i32(a / b);
      break;
    }
    case 0x6f: { // i32.rem_s
      const std::int32_t b = as_i32(pop());
      const std::int32_t a = as_i32(pop());
      if (b == 0)
        trap("integer divide by zero");
      push_i32(a == std::numeric_limits<std::int32_t>::min() && b == -1
                   ? 0u
                   : static_cast<std::uint32_t>(a % b));
      break;
    }
    case 0x70: { // i32.rem_u
      const std::uint32_t b = as_u32(pop());
      const std::uint32_t a = as_u32(pop());
      if (b == 0)
        trap("integer divide by zero");
      push_i32(a % b);
      break;
    }
    case 0x71: { // i32.and
      const std::uint32_t b = as_u32(pop());
      const std::uint32_t a = as_u32(pop());
      push_i32(a & b);
      break;
    }
    case 0x72: { // i32.or
      const std::uint32_t b = as_u32(pop());
      const std::uint32_t a = as_u32(pop());
      push_i32(a | b);
      break;
    }
    case 0x73: { // i32.xor
      const std::uint32_t b = as_u32(pop());
      const std::uint32_t a = as_u32(pop());
      push_i32(a ^ b);
      break;
    }
    case 0x74: { // i32.shl
      const std::uint32_t b = as_u32(pop()) & 31u;
      const std::uint32_t a = as_u32(pop());
      push_i32(a << b);
      break;
    }
    case 0x75: { // i32.shr_s
      const std::uint32_t b = as_u32(pop()) & 31u;
      const std::int32_t a = as_i32(pop());
      push_i32(static_cast<std::uint32_t>(a >> b));
      break;
    }
    case 0x76: { // i32.shr_u
      const std::uint32_t b = as_u32(pop()) & 31u;
      const std::uint32_t a = as_u32(pop());
      push_i32(a >> b);
      break;
    }
    case 0x77: { // i32.rotl
      const std::uint32_t b = as_u32(pop());
      const std::uint32_t a = as_u32(pop());
      push_i32(rotl32(a, b));
      break;
    }
    case 0x78: { // i32.rotr
      const std::uint32_t b = as_u32(pop());
      const std::uint32_t a = as_u32(pop());
      push_i32(rotr32(a, b));
      break;
    }
    case 0x79: // i64.clz
      push(make_i64(clz64(as_u64(pop()))));
      break;
    case 0x7a: // i64.ctz
      push(make_i64(ctz64(as_u64(pop()))));
      break;
    case 0x7b: // i64.popcnt
      push(make_i64(popcnt64(as_u64(pop()))));
      break;
    case 0x7c: { // i64.add
      const std::uint64_t b = as_u64(pop());
      const std::uint64_t a = as_u64(pop());
      push(make_i64(a + b));
      break;
    }
    case 0x7d: { // i64.sub
      const std::uint64_t b = as_u64(pop());
      const std::uint64_t a = as_u64(pop());
      push(make_i64(a - b));
      break;
    }
    case 0x7e: { // i64.mul
      const std::uint64_t b = as_u64(pop());
      const std::uint64_t a = as_u64(pop());
      push(make_i64(a * b));
      break;
    }
    case 0x7f: { // i64.div_s
      const std::int64_t b = as_i64(pop());
      const std::int64_t a = as_i64(pop());
      if (b == 0)
        trap("integer divide by zero");
      if (a == std::numeric_limits<std::int64_t>::min() && b == -1)
        trap("integer overflow");
      push(make_i64(static_cast<std::uint64_t>(a / b)));
      break;
    }
    case 0x80: { // i64.div_u
      const std::uint64_t b = as_u64(pop());
      const std::uint64_t a = as_u64(pop());
      if (b == 0)
        trap("integer divide by zero");
      push(make_i64(a / b));
      break;
    }
    case 0x81: { // i64.rem_s
      const std::int64_t b = as_i64(pop());
      const std::int64_t a = as_i64(pop());
      if (b == 0)
        trap("integer divide by zero");
      push(make_i64(a == std::numeric_limits<std::int64_t>::min() && b == -1
                        ? 0ull
                        : static_cast<std::uint64_t>(a % b)));
      break;
    }
    case 0x82: { // i64.rem_u
      const std::uint64_t b = as_u64(pop());
      const std::uint64_t a = as_u64(pop());
      if (b == 0)
        trap("integer divide by zero");
      push(make_i64(a % b));
      break;
    }
    case 0x83: { // i64.and
      const std::uint64_t b = as_u64(pop());
      const std::uint64_t a = as_u64(pop());
      push(make_i64(a & b));
      break;
    }
    case 0x84: { // i64.or
      const std::uint64_t b = as_u64(pop());
      const std::uint64_t a = as_u64(pop());
      push(make_i64(a | b));
      break;
    }
    case 0x85: { // i64.xor
      const std::uint64_t b = as_u64(pop());
      const std::uint64_t a = as_u64(pop());
      push(make_i64(a ^ b));
      break;
    }
    case 0x86: { // i64.shl
      const std::uint64_t b = as_u64(pop()) & 63u;
      const std::uint64_t a = as_u64(pop());
      push(make_i64(a << b));
      break;
    }
    case 0x87: { // i64.shr_s
      const std::uint64_t b = as_u64(pop()) & 63u;
      const std::int64_t a = as_i64(pop());
      push(make_i64(static_cast<std::uint64_t>(a >> b)));
      break;
    }
    case 0x88: { // i64.shr_u
      const std::uint64_t b = as_u64(pop()) & 63u;
      const std::uint64_t a = as_u64(pop());
      push(make_i64(a >> b));
      break;
    }
    case 0x89: { // i64.rotl
      const std::uint64_t b = as_u64(pop());
      const std::uint64_t a = as_u64(pop());
      push(make_i64(rotl64(a, b)));
      break;
    }
    case 0x8a: { // i64.rotr
      const std::uint64_t b = as_u64(pop());
      const std::uint64_t a = as_u64(pop());
      push(make_i64(rotr64(a, b)));
      break;
    }
    case 0x8b: // f32.abs
      push(make_f32(std::fabs(as_f32(pop()))));
      break;
    case 0x8c: // f32.neg
      push(make_f32(-as_f32(pop())));
      break;
    case 0x8d: // f32.ceil
      push(make_f32(std::ceil(as_f32(pop()))));
      break;
    case 0x8e: // f32.floor
      push(make_f32(std::floor(as_f32(pop()))));
      break;
    case 0x8f: // f32.trunc
      push(make_f32(std::trunc(as_f32(pop()))));
      break;
    case 0x90: // f32.nearest
      push(make_f32(std::nearbyint(as_f32(pop()))));
      break;
    case 0x91: // f32.sqrt
      push(make_f32(std::sqrt(as_f32(pop()))));
      break;
    case 0x92: { // f32.add
      const float b = as_f32(pop());
      const float a = as_f32(pop());
      push(make_f32(a + b));
      break;
    }
    case 0x93: { // f32.sub
      const float b = as_f32(pop());
      const float a = as_f32(pop());
      push(make_f32(a - b));
      break;
    }
    case 0x94: { // f32.mul
      const float b = as_f32(pop());
      const float a = as_f32(pop());
      push(make_f32(a * b));
      break;
    }
    case 0x95: { // f32.div
      const float b = as_f32(pop());
      const float a = as_f32(pop());
      push(make_f32(a / b));
      break;
    }
    case 0x96: { // f32.min
      const float b = as_f32(pop());
      const float a = as_f32(pop());
      push(make_f32(wasm_min_f32(a, b)));
      break;
    }
    case 0x97: { // f32.max
      const float b = as_f32(pop());
      const float a = as_f32(pop());
      push(make_f32(wasm_max_f32(a, b)));
      break;
    }
    case 0x98: { // f32.copysign
      const float b = as_f32(pop());
      const float a = as_f32(pop());
      push(make_f32(std::copysign(a, b)));
      break;
    }
    case 0x99: // f64.abs
      push(make_f64(std::fabs(as_f64(pop()))));
      break;
    case 0x9a: // f64.neg
      push(make_f64(-as_f64(pop())));
      break;
    case 0x9b: // f64.ceil
      push(make_f64(std::ceil(as_f64(pop()))));
      break;
    case 0x9c: // f64.floor
      push(make_f64(std::floor(as_f64(pop()))));
      break;
    case 0x9d: // f64.trunc
      push(make_f64(std::trunc(as_f64(pop()))));
      break;
    case 0x9e: // f64.nearest
      push(make_f64(std::nearbyint(as_f64(pop()))));
      break;
    case 0x9f: // f64.sqrt
      push(make_f64(std::sqrt(as_f64(pop()))));
      break;
    case 0xa0: { // f64.add
      const double b = as_f64(pop());
      const double a = as_f64(pop());
      push(make_f64(a + b));
      break;
    }
    case 0xa1: { // f64.sub
      const double b = as_f64(pop());
      const double a = as_f64(pop());
      push(make_f64(a - b));
      break;
    }
    case 0xa2: { // f64.mul
      const double b = as_f64(pop());
      const double a = as_f64(pop());
      push(make_f64(a * b));
      break;
    }
    case 0xa3: { // f64.div
      const double b = as_f64(pop());
      const double a = as_f64(pop());
      push(make_f64(a / b));
      break;
    }
    case 0xa4: { // f64.min
      const double b = as_f64(pop());
      const double a = as_f64(pop());
      push(make_f64(wasm_min_f64(a, b)));
      break;
    }
    case 0xa5: { // f64.max
      const double b = as_f64(pop());
      const double a = as_f64(pop());
      push(make_f64(wasm_max_f64(a, b)));
      break;
    }
    case 0xa6: { // f64.copysign
      const double b = as_f64(pop());
      const double a = as_f64(pop());
      push(make_f64(std::copysign(a, b)));
      break;
    }
    case 0xa7: // i32.wrap_i64
      push_i32(static_cast<std::uint32_t>(as_u64(pop())));
      break;
    case 0xa8: // i32.trunc_f32_s
      push_i32(static_cast<std::uint32_t>(trunc_i32(as_f32(pop()))));
      break;
    case 0xa9: // i32.trunc_f32_u
      push_i32(trunc_u32(as_f32(pop())));
      break;
    case 0xaa: // i32.trunc_f64_s
      push_i32(static_cast<std::uint32_t>(trunc_i32(as_f64(pop()))));
      break;
    case 0xab: // i32.trunc_f64_u
      push_i32(trunc_u32(as_f64(pop())));
      break;
    case 0xac: // i64.extend_i32_s
      push(make_i64(static_cast<std::uint64_t>(static_cast<std::int64_t>(as_i32(pop())))));
      break;
    case 0xad: // i64.extend_i32_u
      push(make_i64(as_u32(pop())));
      break;
    case 0xae: // i64.trunc_f32_s
      push(make_i64(static_cast<std::uint64_t>(trunc_i64(as_f32(pop())))));
      break;
    case 0xaf: // i64.trunc_f32_u
      push(make_i64(trunc_u64(as_f32(pop()))));
      break;
    case 0xb0: // i64.trunc_f64_s
      push(make_i64(static_cast<std::uint64_t>(trunc_i64(as_f64(pop())))));
      break;
    case 0xb1: // i64.trunc_f64_u
      push(make_i64(trunc_u64(as_f64(pop()))));
      break;
    case 0xb2: // f32.convert_i32_s
      push(make_f32(static_cast<float>(as_i32(pop()))));
      break;
    case 0xb3: // f32.convert_i32_u
      push(make_f32(static_cast<float>(as_u32(pop()))));
      break;
    case 0xb4: // f32.convert_i64_s
      push(make_f32(static_cast<float>(as_i64(pop()))));
      break;
    case 0xb5: // f32.convert_i64_u
      push(make_f32(static_cast<float>(as_u64(pop()))));
      break;
    case 0xb6: // f32.demote_f64
      push(make_f32(static_cast<float>(as_f64(pop()))));
      break;
    case 0xb7: // f64.convert_i32_s
      push(make_f64(static_cast<double>(as_i32(pop()))));
      break;
    case 0xb8: // f64.convert_i32_u
      push(make_f64(static_cast<double>(as_u32(pop()))));
      break;
    case 0xb9: // f64.convert_i64_s
      push(make_f64(static_cast<double>(as_i64(pop()))));
      break;
    case 0xba: // f64.convert_i64_u
      push(make_f64(static_cast<double>(as_u64(pop()))));
      break;
    case 0xbb: // f64.promote_f32
      push(make_f64(static_cast<double>(as_f32(pop()))));
      break;
    case 0xbc: { // i32.reinterpret_f32
      const Value value = pop();
      push_i32(as_u32(value));
      break;
    }
    case 0xbd: { // i64.reinterpret_f64
      const Value value = pop();
      push(make_i64(value.bits));
      break;
    }
    case 0xbe: { // f32.reinterpret_i32
      const Value value = pop();
      push(Value{ValType::F32, as_u32(value)});
      break;
    }
    case 0xbf: { // f64.reinterpret_i64
      const Value value = pop();
      push(Value{ValType::F64, value.bits});
      break;
    }
    case 0xc0: // i32.extend8_s
      push_i32(static_cast<std::uint32_t>(static_cast<std::int32_t>(
          static_cast<std::int8_t>(static_cast<std::uint8_t>(as_u32(pop()))))));
      break;
    case 0xc1: // i32.extend16_s
      push_i32(static_cast<std::uint32_t>(
          static_cast<std::int32_t>(static_cast<std::int16_t>(as_u32(pop())))));
      break;
    case 0xc2: // i64.extend8_s
      push(make_i64(static_cast<std::uint64_t>(static_cast<std::int64_t>(
          static_cast<std::int8_t>(static_cast<std::uint8_t>(as_u64(pop())))))));
      break;
    case 0xc3: // i64.extend16_s
      push(make_i64(static_cast<std::uint64_t>(
          static_cast<std::int64_t>(static_cast<std::int16_t>(as_u64(pop()))))));
      break;
    case 0xc4: // i64.extend32_s
      push(make_i64(static_cast<std::uint64_t>(
          static_cast<std::int64_t>(static_cast<std::int32_t>(as_u64(pop()))))));
      break;
    default: {
      char text[64];
      std::snprintf(text, sizeof(text), "unsupported opcode 0x%02x", opcode);
      trap(text);
    }
    }
    frames_.back().pc = pc;
  }
}

// ---------------------------------------------------------------------------
// Entry points
// ---------------------------------------------------------------------------

bool read_bytes(const std::string& path, std::vector<std::uint8_t>* out, std::string* error) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    *error = "cannot read " + path;
    return false;
  }
  file.seekg(0, std::ios::end);
  const std::streamoff size = file.tellg();
  file.seekg(0, std::ios::beg);
  if (size < 0) {
    *error = "cannot read " + path;
    return false;
  }
  out->resize(static_cast<std::size_t>(size));
  if (!out->empty())
    file.read(reinterpret_cast<char*>(out->data()), static_cast<std::streamsize>(out->size()));
  if (!file && !out->empty()) {
    *error = "cannot read " + path;
    return false;
  }
  return true;
}

const char* status_of(const RunReport& report) {
  if (report.ok)
    return "completed";
  if (report.budget_exhausted)
    return "budget";
  if (!report.error.empty())
    return "refused";
  return "trapped";
}

std::string number(std::uint64_t value) {
  return std::to_string(value);
}

} // namespace

struct PreparedModule {
  ParsedModule module;
  std::uint32_t indices[3] = {};
};

constexpr const char* kLifecycleNames[3] = {"pmc_wasm_load", "pmc_wasm_enable", "pmc_wasm_disable"};

bool prepare_module(const std::filesystem::path& path, const Limits& limits, PreparedModule* out,
                    std::string* file, std::string* sha256, std::uint64_t* size,
                    std::string* error) {
  const PackageReport gate = inspect_wasm(path);
  *file = gate.module.file;
  *sha256 = gate.module.sha256;
  *size = gate.module.size;
  if (!gate.ok) {
    *error = gate.error;
    return false;
  }
  if (gate.status == "component") {
    *error = "the module is a component; this build hosts core modules only";
    return false;
  }
  if (gate.status != "hostable") {
    std::string reason = "the module is not hostable";
    for (const std::string& entry : gate.reasons) {
      reason += reason.size() > 0 ? "; " : ": ";
      reason += entry;
    }
    *error = reason;
    return false;
  }
  if (!read_bytes(gate.module.file, &out->module.bytes, error))
    return false;
  if (!parse_sections(&out->module, limits, error)) {
    *error = gate.module.file + ": " + *error;
    return false;
  }

  // The lifecycle contract: three exported entry points, each answering i32.
  for (int i = 0; i < 3; ++i) {
    const auto entry = out->module.functions_by_export.find(kLifecycleNames[i]);
    if (entry == out->module.functions_by_export.end()) {
      *error = gate.module.file + ": the module does not export " + kLifecycleNames[i];
      return false;
    }
    out->indices[i] = entry->second;
    // An imported function cannot be a lifecycle entry point in this ABI (the
    // host does not provide one), so the index names a defined function.
    if (out->indices[i] < out->module.imports.size()) {
      *error = gate.module.file + ": " + kLifecycleNames[i] + " is not a defined function";
      return false;
    }
    const FuncBody& function = out->module.funcs[out->indices[i] - out->module.imports.size()];
    const FuncType& type = out->module.types[function.type_index];
    const std::string expected = i == 0 ? "(i32)->(i32)" : "()->(i32)";
    if (signature_text(type) != expected) {
      *error = gate.module.file + ": " + kLifecycleNames[i] + " is declared " +
               signature_text(type) + " but the lifecycle ABI is " + expected;
      return false;
    }
  }
  return true;
}

RunReport run_module(const std::filesystem::path& path, const Limits& limits, Host& host) {
  const auto started = std::chrono::steady_clock::now();
  RunReport report;
  report.limits = limits;
  // Every return path below reports the wall-clock it took, refusals included.
  struct Timer {
    std::chrono::steady_clock::time_point started;
    RunReport* report;
    ~Timer() {
      report->millis =
          static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - started)
                                         .count());
    }
  } timer{started, &report};

  PreparedModule prepared;
  std::string error;
  if (!prepare_module(path, limits, &prepared, &report.file, &report.sha256, &report.size,
                      &error)) {
    report.error = error;
    return report;
  }
  Machine machine(prepared.module, limits, host, &report);
  machine.set_deadline(started +
                       std::chrono::milliseconds(static_cast<std::int64_t>(limits.max_millis)));
  try {
    machine.instantiate();
    report.load_result = machine.call_lifecycle(prepared.indices[0], true);
    report.ran_load = true;
    if (report.load_result != 0) {
      report.error = report.file + ": pmc_wasm_load returned " + std::to_string(report.load_result);
      return report;
    }
    report.enable_result = machine.call_lifecycle(prepared.indices[1], false);
    report.ran_enable = true;
    if (report.enable_result != 0) {
      report.error =
          report.file + ": pmc_wasm_enable returned " + std::to_string(report.enable_result);
      return report;
    }
    report.disable_result = machine.call_lifecycle(prepared.indices[2], false);
    report.ran_disable = true;
    if (report.disable_result != 0) {
      report.error =
          report.file + ": pmc_wasm_disable returned " + std::to_string(report.disable_result);
      return report;
    }
    report.ok = true;
  } catch (const Stop& stop) {
    if (stop.kind == StopKind::Refuse) {
      report.error = report.file + ": " + stop.message;
    } else {
      report.trap = stop.message;
      report.budget_exhausted = stop.kind == StopKind::Budget;
    }
  } catch (const std::bad_alloc&) {
    report.error = report.file + ": out of memory instantiating the module";
  }
  return report;
}

struct Instance::Impl {
  PreparedModule prepared;
  Limits limits;
  Host* host = nullptr;
  RunReport report;
  std::unique_ptr<Machine> machine;
  // Component lifecycle calls, split at the point a server starts and stops.
  std::vector<ExportCall> start_calls;
  std::vector<ExportCall> stop_calls;
  bool started = false;
  bool stopped = false;

  void note_call(const std::string& name, std::int32_t result) {
    if (name == "on-load" || name == "pmc_wasm_load") {
      report.load_result = result;
      report.ran_load = true;
    } else if (name == "on-enable" || name == "pmc_wasm_enable") {
      report.enable_result = result;
      report.ran_enable = true;
    } else if (name == "on-unload" || name == "on-disable" || name == "pmc_wasm_disable") {
      report.disable_result = result;
      report.ran_disable = true;
    }
  }

  bool call_export(const ExportCall& call, std::string* error) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(static_cast<std::int64_t>(limits.max_millis));
    machine->set_deadline(deadline);
    try {
      if (call.name == "init-plugin") {
        machine->call_void(call.function_index);
        return true;
      }
      if (call.async) {
        std::string async_error;
        if (!machine->call_async(call.function_index, call.takes_handle, &async_error)) {
          *error = call.name + " returned error: " + async_error;
          report.error = report.file + ": " + *error;
          return false;
        }
        note_call(call.name, 0);
        return true;
      }
      std::int32_t result = machine->call_lifecycle(call.function_index, call.takes_handle);
      if (call.string_result) {
        report.returns.push_back(machine->lift_string(static_cast<std::uint32_t>(result)));
        if (call.has_post_return)
          machine->call_lifecycle(call.post_return, true, static_cast<std::uint32_t>(result));
        result = 0;
      }
      note_call(call.name, result);
      if (result != 0) {
        *error = call.name + " returned " + std::to_string(result);
        return false;
      }
      return true;
    } catch (const Stop& stop) {
      if (stop.kind == StopKind::Refuse) {
        report.error = report.file + ": " + stop.message;
      } else {
        report.trap = stop.message;
        report.budget_exhausted = stop.kind == StopKind::Budget;
      }
      *error = stop.message;
      return false;
    } catch (const std::bad_alloc&) {
      *error = "out of memory executing the module";
      return false;
    }
  }

  bool call(std::uint32_t index, bool with_argument, int which, std::string* error) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(static_cast<std::int64_t>(limits.max_millis));
    machine->set_deadline(deadline);
    try {
      const std::int32_t result = machine->call_lifecycle(index, with_argument);
      if (which == 0) {
        report.load_result = result;
        report.ran_load = true;
      } else if (which == 1) {
        report.enable_result = result;
        report.ran_enable = true;
      } else {
        report.disable_result = result;
        report.ran_disable = true;
      }
      if (result != 0) {
        *error = std::string(kLifecycleNames[which]) + " returned " + std::to_string(result);
        return false;
      }
      return true;
    } catch (const Stop& stop) {
      if (stop.kind == StopKind::Refuse) {
        report.error = report.file + ": " + stop.message;
      } else {
        report.trap = stop.message;
        report.budget_exhausted = stop.kind == StopKind::Budget;
      }
      *error = stop.message;
      return false;
    } catch (const std::bad_alloc&) {
      *error = "out of memory executing the module";
      return false;
    }
  }
};

Instance::Instance(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Instance::~Instance() = default;
Instance::Instance(Instance&&) noexcept = default;
Instance& Instance::operator=(Instance&&) noexcept = default;

std::unique_ptr<Instance> Instance::create(const std::filesystem::path& path, const Limits& limits,
                                           Host& host, std::string* error) {
  auto impl = std::make_unique<Impl>();
  impl->limits = limits;
  impl->host = &host;
  impl->report.limits = limits;
  if (!prepare_module(path, limits, &impl->prepared, &impl->report.file, &impl->report.sha256,
                      &impl->report.size, error)) {
    return nullptr;
  }
  impl->machine = std::make_unique<Machine>(impl->prepared.module, limits, host, &impl->report);
  impl->machine->set_deadline(
      std::chrono::steady_clock::now() +
      std::chrono::milliseconds(static_cast<std::int64_t>(limits.max_millis)));
  try {
    impl->machine->instantiate();
  } catch (const Stop& stop) {
    *error = stop.message;
    return nullptr;
  } catch (const std::bad_alloc&) {
    *error = "out of memory instantiating the module";
    return nullptr;
  }
  return std::unique_ptr<Instance>(new Instance(std::move(impl)));
}

std::unique_ptr<Instance> Instance::create_component(const std::filesystem::path& path,
                                                     const Limits& limits, Host& host,
                                                     std::string* error) {
  auto impl = std::make_unique<Impl>();
  impl->limits = limits;
  impl->host = &host;
  impl->report.limits = limits;
  impl->report.kind = "component";

  PreparedComponent component;
  if (!prepare_component(path, &component, error))
    return nullptr;
  impl->report.file = component.file;
  impl->report.sha256 = component.sha256;
  impl->report.size = component.size;

  impl->prepared.module.bytes = std::move(component.bytes);
  if (!parse_sections(&impl->prepared.module, limits, error,
                      component.bindings.empty() ? nullptr : &component.bindings)) {
    *error = component.file + ": " + *error;
    return nullptr;
  }
  for (const ExportCall& call : component.calls) {
    if (call.name == "on-unload" || call.name == "on-disable")
      impl->stop_calls.push_back(call);
    else
      impl->start_calls.push_back(call);
  }

  impl->machine = std::make_unique<Machine>(impl->prepared.module, limits, host, &impl->report);
  impl->machine->set_deadline(
      std::chrono::steady_clock::now() +
      std::chrono::milliseconds(static_cast<std::int64_t>(limits.max_millis)));
  try {
    impl->machine->instantiate();
  } catch (const Stop& stop) {
    *error = stop.message;
    return nullptr;
  } catch (const std::bad_alloc&) {
    *error = "out of memory instantiating the component";
    return nullptr;
  }
  return std::unique_ptr<Instance>(new Instance(std::move(impl)));
}

bool Instance::start(std::string* error) {
  if (impl_->started) {
    *error = "the instance is already started";
    return false;
  }
  if (!impl_->start_calls.empty()) {
    for (const ExportCall& call : impl_->start_calls) {
      if (!impl_->call_export(call, error))
        return false;
    }
    impl_->started = true;
    impl_->report.ok = true;
    return true;
  }
  if (!impl_->call(impl_->prepared.indices[0], true, 0, error))
    return false;
  impl_->started = true;
  if (!impl_->call(impl_->prepared.indices[1], false, 1, error))
    return false;
  impl_->report.ok = true;
  return true;
}

bool Instance::stop(std::string* error) {
  if (!impl_->started || impl_->stopped)
    return true;
  impl_->stopped = true;
  if (!impl_->stop_calls.empty()) {
    bool ok = true;
    for (const ExportCall& call : impl_->stop_calls) {
      if (!impl_->call_export(call, error))
        ok = false;
    }
    return ok;
  }
  return impl_->call(impl_->prepared.indices[2], false, 2, error);
}

const RunReport& Instance::report() const {
  return impl_->report;
}

std::string run_report_text(const RunReport& report) {
  std::string out = "+MC wasm run\n";
  if (!report.file.empty()) {
    out += report.kind + ": " + report.file + "  " + number(report.size) + " bytes  sha256 " +
           report.sha256 + "\n";
  }
  out += std::string("status: ") + status_of(report) + "\n";
  if (!report.error.empty())
    out += "error: " + report.error + "\n";
  if (!report.trap.empty()) {
    out += "trap: " + report.trap;
    if (report.budget_exhausted)
      out += " (budget)";
    out += "\n";
  }
  out += "steps: " + number(report.steps) + "  peak memory: " + number(report.peak_pages) +
         " page(s)  peak depth: " + number(report.peak_depth) +
         "  millis: " + number(report.millis) + "\n";
  out += "lifecycle: ";
  out += report.ran_load ? "load=" + std::to_string(report.load_result) : "load=<not called>";
  out += " ";
  out +=
      report.ran_enable ? "enable=" + std::to_string(report.enable_result) : "enable=<not called>";
  out += " ";
  out += report.ran_disable ? "disable=" + std::to_string(report.disable_result)
                            : "disable=<not called>";
  out += "\n";
  if (!report.host_calls.empty()) {
    out += "host calls:\n";
    for (const std::string& line : report.host_calls)
      out += "  " + line + "\n";
  }
  if (!report.log.empty()) {
    out += "log:\n";
    for (const std::string& line : report.log)
      out += "  " + line + "\n";
  }
  if (!report.messages.empty()) {
    out += "messages:\n";
    for (const std::string& line : report.messages)
      out += "  " + line + "\n";
  }
  if (!report.returns.empty()) {
    out += "returns:\n";
    for (const std::string& line : report.returns)
      out += "  " + line + "\n";
  }
  return out;
}

std::string run_report_json(const RunReport& report) {
  std::string out = "{\"tool\":\"plusmc-wasm\",\"schema\":1,\"mode\":\"run\",\"ok\":";
  out += report.ok ? "true" : "false";
  out += ",\"status\":";
  out += detail::json_quote(status_of(report));
  out += ",\"kind\":" + detail::json_quote(report.kind);
  out += ",\"module\":{\"file\":";
  out += detail::json_quote(report.file);
  out += ",\"sha256\":";
  out += detail::json_quote(report.sha256);
  out += ",\"size\":" + number(report.size) + "}";
  out += ",\"limits\":{\"steps\":" + number(report.limits.max_steps);
  out += ",\"pages\":" + number(report.limits.max_memory_pages);
  out += ",\"depth\":" + number(report.limits.max_call_depth);
  out += ",\"millis\":" + number(report.limits.max_millis);
  out += ",\"host_bytes\":" + number(report.limits.max_host_bytes) + "}";
  out += ",\"steps\":" + number(report.steps);
  out += ",\"peak_pages\":" + number(report.peak_pages);
  out += ",\"peak_depth\":" + number(report.peak_depth);
  out += ",\"budget_exhausted\":";
  out += report.budget_exhausted ? "true" : "false";
  out += ",\"error\":";
  out += detail::json_quote(report.error);
  out += ",\"trap\":";
  out += detail::json_quote(report.trap);
  out += ",\"lifecycle\":{\"load\":{\"ran\":";
  out += report.ran_load ? "true" : "false";
  out += ",\"result\":" + std::to_string(report.load_result) + "},\"enable\":{\"ran\":";
  out += report.ran_enable ? "true" : "false";
  out += ",\"result\":" + std::to_string(report.enable_result) + "},\"disable\":{\"ran\":";
  out += report.ran_disable ? "true" : "false";
  out += ",\"result\":" + std::to_string(report.disable_result) + "}}";
  out += ",\"host_calls\":";
  detail::json_list(&out, report.host_calls);
  out += ",\"log\":";
  detail::json_list(&out, report.log);
  out += ",\"messages\":";
  detail::json_list(&out, report.messages);
  out += ",\"returns\":";
  detail::json_list(&out, report.returns);
  return out + "}\n";
}

RunReport run_core_in_memory(const std::vector<std::uint8_t>& bytes, const std::string& label,
                             const std::vector<ExportCall>& calls, const Limits& limits, Host& host,
                             const std::vector<CoreImportBinding>& bindings) {
  const auto started = std::chrono::steady_clock::now();
  RunReport report;
  report.limits = limits;
  report.file = label;
  struct Timer {
    std::chrono::steady_clock::time_point started;
    RunReport* report;
    ~Timer() {
      report->millis =
          static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - started)
                                         .count());
    }
  } timer{started, &report};

  ParsedModule module;
  module.bytes = bytes;
  std::string error;
  if (!parse_sections(&module, limits, &error, bindings.empty() ? nullptr : &bindings)) {
    report.error = label + ": " + error;
    return report;
  }

  // Resolve and check every call before anything executes, so a component with
  // one bad entry point is refused rather than half-run.
  for (const ExportCall& call : calls) {
    if (call.function_index >= module.function_count()) {
      report.error = label + ": " + call.name + " names a function that does not exist";
      return report;
    }
    if (call.function_index < module.imports.size()) {
      report.error =
          label + ": " + call.name + " is an imported function, not one the module defines";
      return report;
    }
    const FuncBody& function = module.funcs[call.function_index - module.imports.size()];
    const FuncType& type = module.types[function.type_index];
    if (call.string_result) {
      if (call.async || call.takes_handle) {
        report.error = label + ": " + call.name +
                       " is a lifted string result and cannot be async or take a handle";
        return report;
      }
      if (!type.params.empty() || !type.has_result || type.result != ValType::I32) {
        report.error = label + ": " + call.name + " is declared " + signature_text(type) +
                       " but a lifted string result is ()->(i32)";
        return report;
      }
      if (!module.has_memory) {
        report.error = label + ": " + call.name + " returns a string but the module has no memory";
        return report;
      }
      if (call.has_post_return) {
        if (call.post_return >= module.function_count()) {
          report.error =
              label + ": " + call.name + " names a post-return function that does not exist";
          return report;
        }
        if (call.post_return < module.imports.size()) {
          report.error = label + ": " + call.name + " names an imported post-return function";
          return report;
        }
        const FuncBody& post = module.funcs[call.post_return - module.imports.size()];
        const FuncType& post_type = module.types[post.type_index];
        if (post_type.params.size() != 1 || post_type.params[0] != ValType::I32 ||
            post_type.has_result) {
          report.error = label + ": " + call.name + " names a post-return function declared " +
                         signature_text(post_type) + ", not (i32)->()";
          return report;
        }
      }
    } else if (call.async) {
      const std::size_t expected = call.takes_handle ? 1 : 0;
      if (type.params.size() != expected || type.has_result) {
        report.error = label + ": " + call.name + " is not the async " +
                       (call.takes_handle ? "(i32)->()" : "()->()") + " shape (declared " +
                       signature_text(type) + ")";
        return report;
      }
    } else if (call.no_result) {
      if (!type.params.empty() || type.has_result) {
        report.error = label + ": " + call.name + " is declared " + signature_text(type) +
                       " but the constructor hook is ()->()";
        return report;
      }
    } else if (!type.params.empty()) {
      report.error = label + ": " + call.name +
                     " takes parameters; this ABI calls a lifecycle entry with no arguments";
      return report;
    }
  }

  Machine machine(module, limits, host, &report);
  machine.set_deadline(started +
                       std::chrono::milliseconds(static_cast<std::int64_t>(limits.max_millis)));
  try {
    machine.instantiate();
    for (const ExportCall& call : calls) {
      if (call.name == "init-plugin") {
        machine.call_void(call.function_index);
        continue;
      }
      std::int32_t result = 0;
      if (call.async) {
        std::string async_error;
        if (!machine.call_async(call.function_index, call.takes_handle, &async_error)) {
          report.error = label + ": " + call.name + " returned error: " + async_error;
          return report;
        }
      } else {
        result = machine.call_lifecycle(call.function_index, call.takes_handle);
        if (call.string_result) {
          const std::string value = machine.lift_string(static_cast<std::uint32_t>(result));
          report.returns.push_back(value);
          if (call.has_post_return)
            machine.call_lifecycle(call.post_return, true, static_cast<std::uint32_t>(result));
          result = 0;
        }
      }
      if (call.name == "on-load" || call.name == "pmc_wasm_load") {
        report.load_result = result;
        report.ran_load = true;
      } else if (call.name == "on-enable" || call.name == "pmc_wasm_enable") {
        report.enable_result = result;
        report.ran_enable = true;
      } else if (call.name == "on-unload" || call.name == "on-disable" ||
                 call.name == "pmc_wasm_disable") {
        report.disable_result = result;
        report.ran_disable = true;
      }
      if (!call.async && result != 0) {
        report.error = label + ": " + call.name + " returned " + std::to_string(result);
        return report;
      }
    }
    report.ok = true;
  } catch (const Stop& stop) {
    if (stop.kind == StopKind::Refuse) {
      report.error = label + ": " + stop.message;
    } else {
      report.trap = stop.message;
      report.budget_exhausted = stop.kind == StopKind::Budget;
    }
  } catch (const std::bad_alloc&) {
    report.error = label + ": out of memory instantiating the module";
  }
  return report;
}

} // namespace mc::wasm
