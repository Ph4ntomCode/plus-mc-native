// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 8, slice 3: executing the component layer.
//
// The component binary is walked with the same bounded discipline as the gate:
// every length is checked against the bytes that remain, every vector has a
// fixed ceiling, and an unknown opcode is a refusal rather than a guess.
//
// Two shapes execute:
//
//   * the minimal +MC shape: one core module, no imports, and the lifecycle
//     exported as lifts that name the module's functions directly;
//   * the linked shape: component imports, `canon lower` definitions, a
//     synthetic core instance and a core instantiation whose arguments bind the
//     module's imports to those lowerings. A lower is resolved back to the
//     component import it targets, flattened against the module's core import
//     signature, and handed to the runtime as a `CoreImportBinding`, so the
//     module's foreign import reaches the `plusmc:host` capability it named.
//
// The canonical ABI is hosted for strings in parameters only, with the memory
// option naming the nested module's own memory. A general component producer
// emits a shim module for that (the lowering's memory must exist before the
// importing module is instantiated); this build links one module, so that
// producer shape is refused by name rather than half-run.

#include "wasm/component_run.h"

#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "wasm/component.h"
#include "wasm/module.h"

namespace mc::wasm {
namespace {

constexpr std::uint8_t kComponentHeader[8] = {0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00};
constexpr std::uint32_t kMaxCoreModules = 8;
constexpr std::uint32_t kMaxCanon = 4096;
constexpr std::uint32_t kMaxExports = 4096;
constexpr std::uint32_t kMaxTypes = 4096;
constexpr std::uint32_t kMaxParams = 64;

bool fail(std::string* error, std::string text) {
  *error = std::move(text);
  return false;
}

std::string hex_byte(std::uint8_t byte) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out = "0x";
  out.push_back(kDigits[byte >> 4]);
  out.push_back(kDigits[byte & 0x0f]);
  return out;
}

// A bounds-checked reader over one slice. `position()` and `remaining()` let a
// section header slice its payload before the next header is read.
class Cursor {
public:
  Cursor(const std::uint8_t* data, std::size_t size) : data_(data), size_(size) {}

  bool byte(std::uint8_t* out) {
    if (pos_ >= size_)
      return false;
    *out = data_[pos_++];
    return true;
  }

  bool uleb(std::uint32_t* out) {
    std::uint32_t value = 0;
    int shift = 0;
    for (;;) {
      std::uint8_t part = 0;
      if (!byte(&part))
        return false;
      if (shift >= 32)
        return false;
      value |= static_cast<std::uint32_t>(part & 0x7f) << shift;
      if ((part & 0x80) == 0)
        break;
      shift += 7;
    }
    *out = value;
    return true;
  }

  bool skip(std::size_t count) {
    if (count > size_ - pos_)
      return false;
    pos_ += count;
    return true;
  }

  bool name(std::string* out) {
    std::uint32_t length = 0;
    if (!uleb(&length) || length > size_ - pos_)
      return false;
    out->assign(reinterpret_cast<const char*>(data_ + pos_), length);
    pos_ += length;
    return true;
  }

  bool at_end() const {
    return pos_ >= size_;
  }

  std::size_t position() const {
    return pos_;
  }

  std::size_t remaining() const {
    return size_ - pos_;
  }

private:
  const std::uint8_t* data_;
  std::size_t size_;
  std::size_t pos_ = 0;
};

// A component-level value type: the primitives this host flattens, plus string,
// an owned/borrowed resource handle, and Pumpkin v0.2's `result<_, string>`.
enum class CompValue { I32, I64, F32, F64, String, Handle, ResultString };

struct CompSignature {
  std::vector<CompValue> params;
  bool has_result = false;
  CompValue result = CompValue::I32;
  bool async = false;
};

// A component type definition. Only function and instance types are hosted;
// an instance type records the function members its import promises.
struct CompType {
  bool instance = false;
  bool enum_type = false;
  bool resource = false;
  CompSignature func;
  std::map<std::string, std::uint32_t> members;
};

struct CanonOptions {
  bool async = false;
  bool has_memory = false;
  std::uint32_t memory = 0;
  bool has_realloc = false;
  std::uint32_t realloc = 0;
  bool has_post_return = false;
  std::uint32_t post_return = 0;
};

struct CompFuncEntry {
  enum class Kind { Lift, Alias, Import } kind = Kind::Import;
  std::uint32_t type_index = 0;
  std::uint32_t core_index = 0;
  std::uint32_t instance = 0;
  std::string member;
  CanonOptions options;
};

struct CoreFuncEntry {
  // A core function is either an alias of the module's export, a canon lower,
  // or one of the two canonical built-ins the v0.2 lifecycle uses.
  enum class Kind { Lower, ResourceDrop, TaskReturn } kind = Kind::Lower;
  bool alias = false;
  std::uint32_t component_func = 0;
  CanonOptions options;
  std::uint32_t type_index = 0;
  CompSignature task_result;
  std::uint32_t instance = 0;
  std::string name;
};

struct CoreExportEntry {
  std::string name;
  std::uint8_t sort = 0;
  std::uint32_t index = 0;
};

struct CoreInstanceEntry {
  bool instantiate = false;
  std::uint32_t module = 0;
  std::vector<std::pair<std::string, std::uint32_t>> args;
  std::vector<CoreExportEntry> exports;
};

struct CompInstanceEntry {
  std::string name;
  std::uint32_t type_index = 0;
};

struct CompExportEntry {
  std::string name;
  std::uint8_t sort = 0;
  std::uint32_t index = 0;
  bool core = false;
  std::uint8_t core_sort = 0;
};

struct Shape {
  std::vector<std::vector<std::uint8_t>> modules;
  std::vector<CompType> types;
  std::vector<CompFuncEntry> funcs;
  std::vector<CoreFuncEntry> core_funcs;
  std::vector<std::pair<std::uint32_t, std::string>> core_memories;
  std::vector<CoreInstanceEntry> core_instances;
  std::vector<CompInstanceEntry> instances;
  std::vector<CompExportEntry> exports;
  std::uint32_t imports = 0;
  std::string first_import;
  std::uint32_t lowers = 0;
  std::uint32_t aliases = 0;
  std::uint32_t nested_components = 0;
  std::uint32_t instance_defs = 0;
  std::uint32_t starts = 0;
  std::uint32_t values = 0;

  // A component with no linking definitions: lifts name the module's functions.
  bool minimal() const {
    return aliases == 0 && core_funcs.empty() && core_instances.empty() && instances.empty();
  }
};

const char* sort_name(const CompExportEntry& entry) {
  if (entry.core)
    return "core definition";
  switch (entry.sort) {
  case 0x01:
    return "function";
  case 0x02:
    return "value";
  case 0x03:
    return "type";
  case 0x04:
    return "component";
  case 0x05:
    return "instance";
  default:
    return "unknown sort";
  }
}

bool read_extern_name(Cursor* cursor, std::string* out, std::string* error) {
  std::uint8_t attributes = 0;
  if (!cursor->byte(&attributes))
    return fail(error, "a component name is truncated");
  if (attributes == 0x02)
    return fail(error, "attribute-annotated component names are not hosted");
  if (attributes != 0x00 && attributes != 0x01)
    return fail(error,
                "a component name has an unknown attribute byte " + std::to_string(attributes));
  if (!cursor->name(out))
    return fail(error, "a component name runs past its section");
  return true;
}

bool read_value_type(Cursor* cursor, const std::vector<CompType>& types, CompValue* out,
                     std::string* error) {
  std::uint8_t byte = 0;
  if (!cursor->byte(&byte))
    return fail(error, "a value type is truncated");
  switch (byte) {
  case 0x7f: // bool
  case 0x7e: // s8
  case 0x7d: // u8
  case 0x7c: // s16
  case 0x7b: // u16
  case 0x7a: // s32
  case 0x79: // u32
    *out = CompValue::I32;
    return true;
  case 0x78: // s64
  case 0x77: // u64
    *out = CompValue::I64;
    return true;
  case 0x76:
    *out = CompValue::F32;
    return true;
  case 0x75:
    *out = CompValue::F64;
    return true;
  case 0x73:
    *out = CompValue::String;
    return true;
  default:
    break;
  }
  if (byte == 0x69 || byte == 0x68) { // own / borrow
    std::uint32_t type_index = 0;
    if (!cursor->uleb(&type_index) || type_index >= types.size())
      return fail(error, "a resource handle names an undeclared type");
    if (!types[type_index].resource)
      return fail(error, "a resource handle names component type " + std::to_string(type_index) +
                             ", which is not a resource");
    *out = CompValue::Handle;
    return true;
  }
  if (byte == 0x6a) { // result
    std::uint8_t has_ok = 0;
    if (!cursor->byte(&has_ok))
      return fail(error, "a result type is truncated");
    if (has_ok == 0x01) {
      CompValue ignored = CompValue::I32;
      if (!read_value_type(cursor, types, &ignored, error))
        return false;
      return fail(error, "a result with an ok type is not hosted; Pumpkin v0.2 uses "
                         "result<_, string>");
    }
    if (has_ok != 0x00)
      return fail(error, "a result type has an unknown ok flag");
    std::uint8_t has_error = 0;
    if (!cursor->byte(&has_error))
      return fail(error, "a result type is truncated");
    if (has_error == 0x01) {
      CompValue error_type = CompValue::I32;
      if (!read_value_type(cursor, types, &error_type, error))
        return false;
      if (error_type != CompValue::String)
        return fail(error, "a result error type other than string is not hosted");
      *out = CompValue::ResultString;
      return true;
    }
    if (has_error != 0x00)
      return fail(error, "a result type has an unknown error flag");
    return fail(error, "a result with neither an ok nor an error type is not hosted");
  }
  if (byte < 0x40) {
    const std::uint32_t type_index = byte;
    if (type_index >= types.size())
      return fail(error,
                  "a value type names undeclared component type " + std::to_string(type_index));
    if (types[type_index].resource) {
      *out = CompValue::Handle;
      return true;
    }
    if (!types[type_index].enum_type)
      return fail(error, "a value type names component type " + std::to_string(type_index) +
                             ", which is not an enum or resource; only those are hosted");
    // An enum's canonical representation is its i32 discriminant.
    *out = CompValue::I32;
    return true;
  }
  return fail(error, "value type " + hex_byte(byte) + " is not hosted");
}

bool read_label(Cursor* cursor, std::string* error) {
  std::string label;
  if (!cursor->name(&label))
    return fail(error, "a parameter or result label is truncated");
  return true;
}

// The caller has already consumed the `0x40` function-type opcode.
bool read_component_signature(Cursor* cursor, const std::vector<CompType>& types,
                              CompSignature* out, std::string* error) {
  std::uint32_t params = 0;
  if (!cursor->uleb(&params))
    return fail(error, "a component function type has no parameter count");
  if (params > kMaxParams)
    return fail(error, "a component function type declares " + std::to_string(params) +
                           " parameters, more than this host flattens");
  for (std::uint32_t i = 0; i < params; ++i) {
    if (!read_label(cursor, error))
      return false;
    CompValue value = CompValue::I32;
    if (!read_value_type(cursor, types, &value, error))
      return false;
    out->params.push_back(value);
  }
  std::uint8_t results = 0;
  if (!cursor->byte(&results))
    return fail(error, "a component function type has no result encoding");
  if (results == 0x00) {
    if (!read_value_type(cursor, types, &out->result, error))
      return false;
    out->has_result = true;
    return true;
  }
  if (results != 0x01)
    return fail(error,
                "a component function type has unknown result encoding " + std::to_string(results));
  std::uint32_t count = 0;
  if (!cursor->uleb(&count))
    return fail(error, "a component function result list is truncated");
  if (count > 1)
    return fail(error, "a component function type declares " + std::to_string(count) +
                           " results; multi-value results are not hosted");
  if (count == 1) {
    if (!read_label(cursor, error))
      return false;
    if (!read_value_type(cursor, types, &out->result, error))
      return false;
    out->has_result = true;
  }
  return true;
}

bool read_types(Cursor* section, Shape* shape, std::string* error) {
  std::uint32_t count = 0;
  if (!section->uleb(&count))
    return fail(error, "the type section is truncated");
  if (count > kMaxTypes)
    return fail(error, "the type section declares " + std::to_string(count) + " types");
  for (std::uint32_t i = 0; i < count; ++i) {
    std::uint8_t kind = 0;
    if (!section->byte(&kind))
      return fail(error, "a component type is truncated");
    CompType type;
    if (kind == 0x40) {
      if (!read_component_signature(section, shape->types, &type.func, error))
        return false;
    } else if (kind == 0x43) { // async func
      if (!read_component_signature(section, shape->types, &type.func, error))
        return false;
      type.func.async = true;
    } else if (kind == 0x3f) { // resource(rep i32, dtor?)
      type.resource = true;
      std::uint8_t representation = 0;
      std::uint8_t destructor = 0;
      if (!section->byte(&representation) || representation != 0x7f)
        return fail(error, "a resource type has a non-i32 representation");
      if (!section->byte(&destructor))
        return fail(error, "a resource type has no destructor flag");
      if (destructor == 0x01) {
        std::uint32_t function = 0;
        if (!section->uleb(&function))
          return fail(error, "a resource destructor is truncated");
      } else if (destructor != 0x00) {
        return fail(error, "a resource type has an unknown destructor flag");
      }
    } else if (kind == 0x6d) {
      type.enum_type = true;
      std::uint32_t variants = 0;
      if (!section->uleb(&variants))
        return fail(error, "an enum type is truncated");
      if (variants == 0 || variants > kMaxTypes)
        return fail(error, "an enum type declares " + std::to_string(variants) + " variants");
      for (std::uint32_t v = 0; v < variants; ++v) {
        std::string label;
        if (!section->name(&label))
          return fail(error, "an enum variant label runs past the type section");
      }
    } else if (kind == 0x42) {
      type.instance = true;
      std::uint32_t declarations = 0;
      if (!section->uleb(&declarations))
        return fail(error, "an instance type is truncated");
      for (std::uint32_t d = 0; d < declarations; ++d) {
        std::uint8_t declaration = 0;
        if (!section->byte(&declaration))
          return fail(error, "an instance type declaration is truncated");
        if (declaration != 0x04) {
          return fail(error, "an instance type declaration of kind " + std::to_string(declaration) +
                                 " is not hosted (only function exports are)");
        }
        std::string name;
        if (!read_extern_name(section, &name, error))
          return false;
        std::uint8_t sort = 0;
        if (!section->byte(&sort))
          return fail(error, "instance export " + name + " has no sort");
        if (sort != 0x01) {
          return fail(error, "instance export " + name +
                                 " is not a function; only function exports are hosted");
        }
        std::uint32_t type_index = 0;
        if (!section->uleb(&type_index) || type_index >= shape->types.size())
          return fail(error, "instance export " + name + " names an undeclared type");
        if (shape->types[type_index].instance || shape->types[type_index].resource ||
            shape->types[type_index].enum_type)
          return fail(error, "instance export " + name + " is not a function type");
        if (!type.members.emplace(name, type_index).second)
          return fail(error, "instance type exports " + name + " more than once");
      }
    } else {
      return fail(error, "a component type of kind " + hex_byte(kind) +
                             " is not hosted (only function and instance types are)");
    }
    shape->types.push_back(std::move(type));
  }
  return true;
}

bool read_imports(Cursor* section, Shape* shape, std::string* error) {
  std::uint32_t count = 0;
  if (!section->uleb(&count))
    return fail(error, "the import section is truncated");
  shape->imports += count;
  for (std::uint32_t i = 0; i < count; ++i) {
    std::string name;
    if (!read_extern_name(section, &name, error))
      return false;
    if (shape->first_import.empty())
      shape->first_import = name;
    std::uint8_t sort = 0;
    if (!section->byte(&sort))
      return fail(error, "import " + name + " has no sort");
    if (sort == 0x01) {
      std::uint32_t type_index = 0;
      if (!section->uleb(&type_index) || type_index >= shape->types.size())
        return fail(error, "import " + name + " names an undeclared function type");
      if (shape->types[type_index].instance || shape->types[type_index].resource ||
          shape->types[type_index].enum_type)
        return fail(error, "import " + name + " names component type " +
                               std::to_string(type_index) + ", which is not a function type");
      CompFuncEntry entry;
      entry.kind = CompFuncEntry::Kind::Import;
      entry.type_index = type_index;
      shape->funcs.push_back(std::move(entry));
    } else if (sort == 0x05) {
      std::uint32_t type_index = 0;
      if (!section->uleb(&type_index) || type_index >= shape->types.size())
        return fail(error, "import " + name + " names an undeclared instance type");
      if (!shape->types[type_index].instance)
        return fail(error, "import " + name + " is an instance of a function type");
      shape->instances.push_back({name, type_index});
    } else {
      return fail(error, "import " + name + " is a component item of sort " + std::to_string(sort) +
                             ", not a function or instance");
    }
  }
  return true;
}

bool read_aliases(Cursor* section, Shape* shape, std::string* error) {
  std::uint32_t count = 0;
  if (!section->uleb(&count))
    return fail(error, "the alias section is truncated");
  shape->aliases += count;
  for (std::uint32_t i = 0; i < count; ++i) {
    std::uint8_t sort = 0;
    if (!section->byte(&sort))
      return fail(error, "an alias is truncated");
    std::uint8_t target = 0;
    if (sort == 0x00) {
      std::uint8_t core_sort = 0;
      if (!section->byte(&core_sort) || !section->byte(&target))
        return fail(error, "a core alias is truncated");
      if (target != 0x01)
        return fail(error, "a core alias of target kind " + std::to_string(target) +
                               " is not hosted (outer aliases are not)");
      std::uint32_t instance = 0;
      std::string name;
      if (!section->uleb(&instance) || !section->name(&name))
        return fail(error, "a core alias is truncated");
      if (instance >= shape->core_instances.size())
        return fail(error, "a core alias names core instance " + std::to_string(instance) +
                               ", which is not defined");
      if (core_sort == 0x00) {
        CoreFuncEntry entry;
        entry.alias = true;
        entry.instance = instance;
        entry.name = std::move(name);
        shape->core_funcs.push_back(std::move(entry));
      } else if (core_sort == 0x02) {
        shape->core_memories.emplace_back(instance, std::move(name));
      } else {
        return fail(error, "a core alias of sort " + std::to_string(core_sort) +
                               " is not hosted (only functions and memories are)");
      }
    } else if (sort == 0x01) {
      if (!section->byte(&target))
        return fail(error, "a function alias is truncated");
      if (target != 0x00)
        return fail(error, "a function alias of target kind " + std::to_string(target) +
                               " is not hosted (outer aliases are not)");
      std::uint32_t instance = 0;
      std::string member;
      if (!section->uleb(&instance) || !section->name(&member))
        return fail(error, "a function alias is truncated");
      if (instance >= shape->instances.size())
        return fail(error, "a function alias names instance " + std::to_string(instance) +
                               ", which is not defined");
      const CompInstanceEntry& source = shape->instances[instance];
      const CompType& type = shape->types[source.type_index];
      const auto found = type.members.find(member);
      if (found == type.members.end())
        return fail(error, "aliases " + member + ", which " + source.name + " does not export");
      if (found->second >= shape->types.size())
        return fail(error, "aliases " + member + ", whose type is not declared");
      const CompType& member_type = shape->types[found->second];
      if (member_type.instance || member_type.resource || member_type.enum_type)
        return fail(error, "aliases " + member + " from " + source.name +
                               ", which is not a function");
      CompFuncEntry entry;
      entry.kind = CompFuncEntry::Kind::Alias;
      entry.instance = instance;
      entry.member = member;
      entry.type_index = found->second;
      shape->funcs.push_back(std::move(entry));
    } else {
      return fail(error, "a component alias of sort " + std::to_string(sort) +
                             " is not hosted (only function aliases are)");
    }
  }
  return true;
}

bool read_canon_options(Cursor* section, CanonOptions* out, std::string* error) {
  std::uint32_t count = 0;
  if (!section->uleb(&count))
    return fail(error, "a canonical option list is truncated");
  for (std::uint32_t i = 0; i < count; ++i) {
    std::uint8_t option = 0;
    if (!section->byte(&option))
      return fail(error, "a canonical option is truncated");
    switch (option) {
    case 0x00: // string-encoding=utf8, also the default
      break;
    case 0x01: // utf16
    case 0x02: // latin1+utf16
      return fail(error, "canonical string encoding " + std::to_string(option) +
                             " is not hosted (only utf8)");
    case 0x03: {
      std::uint32_t memory = 0;
      if (!section->uleb(&memory))
        return fail(error, "a memory canonical option is truncated");
      out->has_memory = true;
      out->memory = memory;
      break;
    }
    case 0x04: {
      std::uint32_t realloc = 0;
      if (!section->uleb(&realloc))
        return fail(error, "a realloc canonical option is truncated");
      out->has_realloc = true;
      out->realloc = realloc;
      break;
    }
    case 0x05: {
      std::uint32_t post_return = 0;
      if (!section->uleb(&post_return))
        return fail(error, "a post-return canonical option is truncated");
      out->has_post_return = true;
      out->post_return = post_return;
      break;
    }
    case 0x06:
      out->async = true;
      break;
    case 0x07:
      return fail(error, "the callback canonical option is not hosted");
    default:
      return fail(error, "canonical option " + hex_byte(option) + " is not hosted");
    }
  }
  return true;
}

bool read_canon(Cursor* section, Shape* shape, std::string* error) {
  std::uint32_t count = 0;
  if (!section->uleb(&count))
    return fail(error, "the canon section is truncated");
  if (count > kMaxCanon)
    return fail(error, "the canon section declares " + std::to_string(count) + " entries");
  for (std::uint32_t i = 0; i < count; ++i) {
    std::uint8_t kind = 0;
    if (!section->byte(&kind))
      return fail(error, "a canon entry is truncated");
    if (kind == 0x00 || kind == 0x01) {
      std::uint8_t reserved = 0;
      if (!section->byte(&reserved))
        return fail(error, "a canon entry is truncated");
      if (reserved != 0x00)
        return fail(error, "a canon entry has an unknown sort byte " + std::to_string(reserved));
    }
    if (kind == 0x00) {
      std::uint32_t core_function = 0;
      std::uint32_t type_index = 0;
      CanonOptions options;
      if (!section->uleb(&core_function) || !read_canon_options(section, &options, error) ||
          !section->uleb(&type_index)) {
        return fail(error, error->empty() ? "a canon lift is truncated" : *error);
      }
      if (type_index >= shape->types.size())
        return fail(error, "a canon lift names an undeclared type");
      if (shape->types[type_index].func.async != options.async)
        return fail(error, "the async option on a lift requires an async function type");
      CompFuncEntry entry;
      entry.kind = CompFuncEntry::Kind::Lift;
      entry.core_index = core_function;
      entry.type_index = type_index;
      entry.options = options;
      shape->funcs.push_back(std::move(entry));
    } else if (kind == 0x01) {
      std::uint32_t function = 0;
      if (!section->uleb(&function))
        return fail(error, "a canon lower is truncated");
      CanonOptions options;
      if (!read_canon_options(section, &options, error))
        return false;
      if (function >= shape->funcs.size())
        return fail(error, "canon lower names component function " + std::to_string(function) +
                               ", which is not defined");
      if (options.async)
        return fail(error, "an async canon lower is not hosted; Pumpkin v0.2 imports are "
                           "synchronous in this slice");
      if (options.has_realloc)
        return fail(error, "a canon lower carries a realloc option; a string result needs "
                           "cabi_realloc and post-return, which this build does not host");
      if (options.has_post_return)
        return fail(error, "a canon lower carries a post-return option; that belongs on a lift");
      CoreFuncEntry entry;
      entry.component_func = function;
      entry.options = options;
      shape->core_funcs.push_back(std::move(entry));
      ++shape->lowers;
    } else if (kind == 0x03) { // resource.drop
      std::uint32_t type_index = 0;
      if (!section->uleb(&type_index) || type_index >= shape->types.size() ||
          !shape->types[type_index].resource) {
        return fail(error, "canon resource.drop names an undeclared resource type");
      }
      CoreFuncEntry entry;
      entry.kind = CoreFuncEntry::Kind::ResourceDrop;
      entry.type_index = type_index;
      shape->core_funcs.push_back(std::move(entry));
    } else if (kind == 0x09) { // task.return
      std::uint8_t has_result = 0;
      if (!section->byte(&has_result))
        return fail(error, "task.return has no result encoding");
      CompSignature result;
      if (has_result == 0x00) {
        if (!read_value_type(section, shape->types, &result.result, error))
          return false;
        result.has_result = true;
      } else if (has_result == 0x01) {
        std::uint8_t none = 0;
        if (!section->byte(&none) || none != 0x00)
          return fail(error, "task.return's empty result is malformed");
      } else {
        return fail(error, "task.return has an unknown result encoding");
      }
      CanonOptions options;
      if (!read_canon_options(section, &options, error))
        return false;
      if (!result.has_result || result.result != CompValue::ResultString)
        return fail(error, "task.return must carry result<_, string> in the hosted lifecycle");
      CoreFuncEntry entry;
      entry.kind = CoreFuncEntry::Kind::TaskReturn;
      entry.task_result = result;
      entry.options = options;
      shape->core_funcs.push_back(std::move(entry));
    } else {
      return fail(error, "canon opcode " + std::to_string(kind) +
                             " is not hosted (lift, lower, resource.drop and task.return are)");
    }
  }
  return true;
}

bool read_core_instances(Cursor* section, Shape* shape, std::string* error) {
  std::uint32_t count = 0;
  if (!section->uleb(&count))
    return fail(error, "the core instance section is truncated");
  for (std::uint32_t i = 0; i < count; ++i) {
    std::uint8_t kind = 0;
    if (!section->byte(&kind))
      return fail(error, "a core instance is truncated");
    CoreInstanceEntry entry;
    if (kind == 0x00) {
      entry.instantiate = true;
      if (!section->uleb(&entry.module))
        return fail(error, "a core instantiation is truncated");
      std::uint32_t args = 0;
      if (!section->uleb(&args))
        return fail(error, "a core instantiation has no argument list");
      for (std::uint32_t a = 0; a < args; ++a) {
        std::string name;
        std::uint8_t sort = 0;
        std::uint32_t instance = 0;
        if (!section->name(&name) || !section->byte(&sort) || sort != 0x12 ||
            !section->uleb(&instance)) {
          return fail(error, "a core instantiation argument is not an instance");
        }
        if (instance >= shape->core_instances.size())
          return fail(error, "a core instantiation passes instance " + std::to_string(instance) +
                                 ", which is not defined");
        entry.args.emplace_back(std::move(name), instance);
      }
    } else if (kind == 0x01) {
      std::uint32_t exports = 0;
      if (!section->uleb(&exports))
        return fail(error, "a synthetic core instance has no export list");
      for (std::uint32_t e = 0; e < exports; ++e) {
        CoreExportEntry export_entry;
        if (!section->name(&export_entry.name) || !section->byte(&export_entry.sort) ||
            !section->uleb(&export_entry.index)) {
          return fail(error, "a synthetic core export is truncated");
        }
        entry.exports.push_back(std::move(export_entry));
      }
    } else {
      return fail(error, "core instance kind " + std::to_string(kind) + " is not hosted");
    }
    shape->core_instances.push_back(std::move(entry));
  }
  return true;
}

bool read_exports(Cursor* section, Shape* shape, std::string* error) {
  std::uint32_t count = 0;
  if (!section->uleb(&count))
    return fail(error, "the export section is truncated");
  if (count > kMaxExports)
    return fail(error, "the export section declares " + std::to_string(count) + " entries");
  for (std::uint32_t i = 0; i < count; ++i) {
    CompExportEntry entry;
    if (!read_extern_name(section, &entry.name, error))
      return false;
    std::uint8_t sort = 0;
    if (!section->byte(&sort))
      return fail(error, "export " + entry.name + " has no sort");
    if (sort == 0x00) {
      entry.core = true;
      if (!section->byte(&entry.core_sort))
        return fail(error, "export " + entry.name + " has no core sort");
    } else if (sort > 0x05) {
      return fail(error,
                  "export " + entry.name + " has an unknown sort byte " + std::to_string(sort));
    }
    entry.sort = sort;
    if (!section->uleb(&entry.index))
      return fail(error, "export " + entry.name + " has no index");
    std::uint8_t ascribed = 0;
    if (!section->byte(&ascribed))
      return fail(error, "export " + entry.name + " has no ascribed-type flag");
    if (ascribed == 0x01) {
      std::uint8_t kind = 0;
      if (!section->byte(&kind))
        return fail(error, "export " + entry.name + " has a truncated ascribed type");
      if (kind == 0x02 || kind == 0x03)
        return fail(error, "export " + entry.name +
                               " ascribes a value or type bound, which is not hosted");
      std::uint32_t index = 0;
      if (!section->uleb(&index))
        return fail(error, "export " + entry.name + " has a truncated ascribed type");
    } else if (ascribed != 0x00) {
      return fail(error, "export " + entry.name + " has an unknown ascribed-type flag");
    }
    shape->exports.push_back(std::move(entry));
  }
  return true;
}

bool read_shape(const std::vector<std::uint8_t>& bytes, Shape* shape, std::string* error) {
  if (bytes.size() < sizeof(kComponentHeader) ||
      std::memcmp(bytes.data(), kComponentHeader, sizeof(kComponentHeader)) != 0) {
    return fail(error, "the file is not a component (wrong header)");
  }
  const std::size_t header_size = sizeof(kComponentHeader);
  Cursor cursor(bytes.data() + header_size, bytes.size() - header_size);
  while (!cursor.at_end()) {
    std::uint8_t id = 0;
    std::uint32_t size = 0;
    if (!cursor.byte(&id) || !cursor.uleb(&size))
      return fail(error, "a component section header is truncated");
    if (size > cursor.remaining())
      return fail(error, "component section " + std::to_string(id) + " runs past the file");
    const std::uint8_t* payload = bytes.data() + header_size + cursor.position();
    if (!cursor.skip(size))
      return fail(error, "component section " + std::to_string(id) + " runs past the file");
    Cursor section(payload, size);
    switch (id) {
    case 0: // custom
      break;
    case 1: { // core module
      if (shape->modules.size() >= kMaxCoreModules)
        return fail(error, "the component holds more than " + std::to_string(kMaxCoreModules) +
                               " core modules");
      const std::uint8_t* module = payload;
      std::size_t length = size;
      // The spec embeds the module bytes directly; tolerate a size prefix too.
      if (!(size >= 4 && std::memcmp(payload, "\0asm", 4) == 0)) {
        Cursor prefix(payload, size);
        std::uint32_t declared = 0;
        if (prefix.uleb(&declared) && declared <= prefix.remaining()) {
          module = payload + prefix.position();
          length = declared;
        }
      }
      shape->modules.emplace_back(module, module + length);
      break;
    }
    case 2:
      if (!read_core_instances(&section, shape, error))
        return false;
      break;
    case 3: // core types: no component functions
      break;
    case 4: { // nested components
      std::uint32_t count = 0;
      if (!section.uleb(&count))
        return fail(error, "the nested component section is truncated");
      shape->nested_components += count;
      break;
    }
    case 5: { // component instance definitions
      std::uint32_t count = 0;
      if (!section.uleb(&count))
        return fail(error, "the instance section is truncated");
      shape->instance_defs += count;
      break;
    }
    case 6:
      if (!read_aliases(&section, shape, error))
        return false;
      break;
    case 7:
      if (!read_types(&section, shape, error))
        return false;
      break;
    case 8:
      if (!read_canon(&section, shape, error))
        return false;
      break;
    case 9: {
      std::uint32_t count = 0;
      if (!section.uleb(&count))
        return fail(error, "the start section is truncated");
      shape->starts += count;
      break;
    }
    case 10:
      if (!read_imports(&section, shape, error))
        return false;
      break;
    case 11:
      if (!read_exports(&section, shape, error))
        return false;
      break;
    case 12: {
      std::uint32_t count = 0;
      if (!section.uleb(&count))
        return fail(error, "the value section is truncated");
      shape->values += count;
      break;
    }
    default:
      return fail(error, "unknown component section " + std::to_string(id));
    }
  }
  return true;
}

bool read_file(const std::string& path, std::vector<std::uint8_t>* out, std::string* error) {
  std::ifstream file(path, std::ios::binary);
  if (!file)
    return fail(error, "cannot read " + path);
  file.seekg(0, std::ios::end);
  const std::streamoff size = file.tellg();
  file.seekg(0, std::ios::beg);
  if (size < 0)
    return fail(error, "cannot read " + path);
  out->resize(static_cast<std::size_t>(size));
  if (!out->empty())
    file.read(reinterpret_cast<char*>(out->data()), static_cast<std::streamsize>(out->size()));
  if (!file && !out->empty())
    return fail(error, "cannot read " + path);
  return true;
}

// The nested core module's imports and function exports, read with the same
// bounded discipline as the component. Only MVP function imports are hosted.
struct CoreSignature {
  std::vector<std::uint8_t> params;
  bool has_result = false;
  std::uint8_t result = 0x7f;
};

struct CoreImportInfo {
  std::string module;
  std::string name;
  CoreSignature signature;
};

struct CoreModuleInfo {
  std::vector<CoreImportInfo> imports;
  std::vector<CoreSignature> types;
  std::vector<std::uint32_t> defined_types;
  std::map<std::string, std::uint32_t> functions;
  bool has_memory = false;
  std::uint32_t defined_functions = 0;

  std::uint32_t function_count() const {
    return static_cast<std::uint32_t>(imports.size()) + defined_functions;
  }

  // The declared signature of a function in the module's index space, imports
  // first. The linker uses this to check that a lift names a core function with
  // the canonical shape it is about to call.
  bool signature_of(std::uint32_t index, CoreSignature* out) const {
    if (index < imports.size()) {
      *out = imports[index].signature;
      return true;
    }
    const std::uint32_t defined = index - static_cast<std::uint32_t>(imports.size());
    if (defined >= defined_types.size())
      return false;
    if (defined_types[defined] >= types.size())
      return false;
    *out = types[defined_types[defined]];
    return true;
  }
};

const char* core_value_name(std::uint8_t byte) {
  switch (byte) {
  case 0x7f:
    return "i32";
  case 0x7e:
    return "i64";
  case 0x7d:
    return "f32";
  case 0x7c:
    return "f64";
  default:
    return "?";
  }
}

std::string core_signature_text(const CoreSignature& signature) {
  std::string out = "(";
  for (std::size_t i = 0; i < signature.params.size(); ++i) {
    if (i != 0)
      out += ",";
    out += core_value_name(signature.params[i]);
  }
  out += ")->(";
  if (signature.has_result)
    out += core_value_name(signature.result);
  return out + ")";
}

bool read_core_signature(Cursor* cursor, CoreSignature* out, std::string* error) {
  std::uint8_t opcode = 0;
  if (!cursor->byte(&opcode) || opcode != 0x60)
    return fail(error, "the nested module has a non-function core type");
  std::uint32_t params = 0;
  if (!cursor->uleb(&params))
    return fail(error, "a core function type has no parameter count");
  for (std::uint32_t i = 0; i < params; ++i) {
    std::uint8_t value = 0;
    if (!cursor->byte(&value))
      return fail(error, "a core function parameter is truncated");
    if (value != 0x7f && value != 0x7e && value != 0x7d && value != 0x7c)
      return fail(error, "a core function parameter is not an MVP value type");
    out->params.push_back(value);
  }
  std::uint32_t results = 0;
  if (!cursor->uleb(&results))
    return fail(error, "a core function type has no result count");
  if (results > 1)
    return fail(error, "a core function type has multiple results, which are not hosted");
  if (results == 1) {
    std::uint8_t value = 0;
    if (!cursor->byte(&value))
      return fail(error, "a core function result is truncated");
    if (value != 0x7f && value != 0x7e && value != 0x7d && value != 0x7c)
      return fail(error, "a core function result is not an MVP value type");
    out->has_result = true;
    out->result = value;
  }
  return true;
}

bool read_core_module(const std::vector<std::uint8_t>& bytes, CoreModuleInfo* info,
                      std::string* error) {
  if (bytes.size() < 8 || std::memcmp(bytes.data(), "\0asm", 4) != 0)
    return fail(error, "the nested core module has no wasm header");
  std::vector<CoreSignature> types;
  Cursor cursor(bytes.data() + 8, bytes.size() - 8);
  bool memory_section = false;
  while (!cursor.at_end()) {
    std::uint8_t id = 0;
    std::uint32_t size = 0;
    if (!cursor.byte(&id) || !cursor.uleb(&size))
      return fail(error, "a nested module section header is truncated");
    if (size > cursor.remaining())
      return fail(error, "nested module section " + std::to_string(id) + " runs past the file");
    const std::uint8_t* payload = bytes.data() + 8 + cursor.position();
    if (!cursor.skip(size))
      return fail(error, "a nested module section runs past the file");
    Cursor section(payload, size);
    switch (id) {
    case 1: { // type
      std::uint32_t count = 0;
      if (!section.uleb(&count))
        return fail(error, "the nested module's type section is truncated");
      for (std::uint32_t i = 0; i < count; ++i) {
        CoreSignature signature;
        if (!read_core_signature(&section, &signature, error))
          return false;
        types.push_back(std::move(signature));
      }
      break;
    }
    case 2: { // import
      std::uint32_t count = 0;
      if (!section.uleb(&count))
        return fail(error, "the nested module's import section is truncated");
      for (std::uint32_t i = 0; i < count; ++i) {
        CoreImportInfo import;
        std::uint8_t kind = 0;
        std::uint32_t type_index = 0;
        if (!section.name(&import.module) || !section.name(&import.name) || !section.byte(&kind)) {
          return fail(error, "a nested module import is truncated");
        }
        if (kind != 0)
          return fail(error, "the nested module imports " + import.module + "/" + import.name +
                                 " as a non-function, which the component linker does not host");
        if (!section.uleb(&type_index) || type_index >= types.size())
          return fail(error, "the nested module imports " + import.module + "/" + import.name +
                                 " with an undeclared type");
        import.signature = types[type_index];
        info->imports.push_back(std::move(import));
      }
      break;
    }
    case 3: { // function
      std::uint32_t count = 0;
      if (!section.uleb(&count))
        return fail(error, "the nested module's function section is truncated");
      info->defined_functions = count;
      for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t type_index = 0;
        if (!section.uleb(&type_index) || type_index >= types.size())
          return fail(error, "a nested module function names an undeclared type");
        info->defined_types.push_back(type_index);
      }
      break;
    }
    case 5: { // memory
      std::uint32_t count = 0;
      if (!section.uleb(&count))
        return fail(error, "the nested module's memory section is truncated");
      if (count > 1)
        return fail(error, "the nested module declares multiple memories; the hosted shape has "
                           "one");
      if (count == 1) {
        std::uint8_t flags = 0;
        std::uint32_t minimum = 0;
        if (!section.byte(&flags) || !section.uleb(&minimum))
          return fail(error, "a nested module memory limit is truncated");
        if ((flags & 0x01) != 0) {
          std::uint32_t maximum = 0;
          if (!section.uleb(&maximum))
            return fail(error, "a nested module memory maximum is truncated");
        }
        memory_section = true;
      }
      break;
    }
    case 7: { // export
      std::uint32_t count = 0;
      if (!section.uleb(&count))
        return fail(error, "the nested module's export section is truncated");
      for (std::uint32_t i = 0; i < count; ++i) {
        std::string name;
        std::uint8_t kind = 0;
        std::uint32_t index = 0;
        if (!section.name(&name) || !section.byte(&kind) || !section.uleb(&index))
          return fail(error, "a nested module export is truncated");
        if (kind == 0x00)
          info->functions[name] = index;
        else if (kind == 0x02)
          memory_section = true;
      }
      break;
    }
    default:
      break;
    }
  }
  info->has_memory = memory_section;
  info->types = std::move(types);
  return true;
}

bool flatten_signature(const CompSignature& signature, CoreSignature* out, std::string* error) {
  for (const CompValue value : signature.params) {
    switch (value) {
    case CompValue::I32:
      out->params.push_back(0x7f);
      break;
    case CompValue::I64:
      out->params.push_back(0x7e);
      break;
    case CompValue::F32:
      out->params.push_back(0x7d);
      break;
    case CompValue::F64:
      out->params.push_back(0x7c);
      break;
    case CompValue::String:
      // A string is a (pointer, length) pair in the module's memory.
      out->params.push_back(0x7f);
      out->params.push_back(0x7f);
      break;
    case CompValue::Handle:
      // An owned or borrowed resource is a handle-table index.
      out->params.push_back(0x7f);
      break;
    case CompValue::ResultString:
      return fail(error, "a result value is carried by task.return, not a synchronous "
                         "canonical parameter");
    }
  }
  if (signature.has_result) {
    if (signature.result == CompValue::String) {
      // A lifted string result is one i32: a pointer to a (pointer, length)
      // return area in memory 0. The host reads the pair and calls post-return.
      out->has_result = true;
      out->result = 0x7f;
      return true;
    }
    if (signature.result == CompValue::ResultString)
      return fail(error, "a result<_, string> is carried by task.return, not a synchronous lift");
    out->has_result = true;
    switch (signature.result) {
    case CompValue::I32:
      out->result = 0x7f;
      break;
    case CompValue::I64:
      out->result = 0x7e;
      break;
    case CompValue::F32:
      out->result = 0x7d;
      break;
    case CompValue::F64:
      out->result = 0x7c;
      break;
    case CompValue::Handle:
      out->result = 0x7f;
      break;
    case CompValue::String:
    case CompValue::ResultString:
      break;
    }
  }
  return true;
}

// The core signature of an async lift is its flattened parameters and no core
// result: the value comes back through task.return.
bool flatten_async_params(const CompSignature& signature, CoreSignature* out, std::string* error) {
  CompSignature params_only = signature;
  params_only.has_result = false;
  return flatten_signature(params_only, out, error);
}

bool signature_matches(const CoreSignature& left, const CoreSignature& right) {
  return left.params == right.params && left.has_result == right.has_result &&
         (!left.has_result || left.result == right.result);
}

const char* host_signature(const std::string& name) {
  for (const HostFunctionRef& entry : host_surface()) {
    if (name == entry.name)
      return entry.signature;
  }
  return nullptr;
}

const PinnedMemberRef* pinned_member(const PinnedInterfaceRef& interface_ref,
                                     const std::string& member_name) {
  for (std::size_t i = 0; i < interface_ref.member_count; ++i) {
    if (member_name == interface_ref.members[i].member)
      return &interface_ref.members[i];
  }
  return nullptr;
}

// Resolves a lowered member of a tracked Pumpkin interface to the plusmc:host
// call that carries it. The four backed members are zero-argument primitives;
// everything the table lists as unbacked is refused with the reason, not
// approximated.
bool pumpkin_binding(const std::string& interface_name, const std::string& member_name,
                     const CoreSignature& flattened, std::string* host, std::string* signature,
                     std::string* error) {
  const PinnedInterfaceRef* interface_ref = find_pinned_interface(interface_name);
  if (interface_ref == nullptr) {
    return fail(error, "the component imports " + interface_name +
                           ", which is not in the tracked pumpkin:plugin@0.2.0 interface table");
  }
  const PinnedMemberRef* member = pinned_member(*interface_ref, member_name);
  if (member == nullptr) {
    return fail(error, "the component aliases " + member_name + " from " + interface_name +
                           ", which the tracked table does not list");
  }
  if (member->host == nullptr || member->host[0] == '\0') {
    const std::string_view declared = member->signature;
    std::string why = "no plusmc:host call has a compatible shape";
    if (declared.rfind("async ", 0) == 0)
      why = "the async ABI is not hosted";
    else if (declared.find("text-component") != std::string_view::npos)
      why = "text-component arguments are not hosted";
    else if (declared.find("block-pos") != std::string_view::npos)
      why = "record arguments are not hosted";
    else if (declared.find("string") != std::string_view::npos)
      why = "string arguments need the canonical-ABI string path";
    return fail(error, "the host cannot back " + interface_name + " member " + member_name + " (" +
                           member->signature + "): " + why);
  }
  std::string adapter = member->host;
  if (adapter == "world_weather") {
    if (member_name.find("is-raining") != std::string::npos)
      adapter = "world_is_raining";
    else if (member_name.find("is-thundering") != std::string::npos)
      adapter = "world_is_thundering";
  }
  std::string expected;
  if (adapter == "log_level") {
    // level: level flattens to i32; message: string to (ptr, len).
    expected = "(i32,i32,i32)->()";
  } else if (member->signature == std::string("func() -> u32") ||
             member->signature == std::string("func() -> bool")) {
    expected = "()->(i32)";
  } else if (member->signature == std::string("func() -> u64")) {
    expected = "()->(i64)";
  } else {
    return fail(error, "the tracked member " + interface_name + " " + member_name +
                           " has a shape the linker does not lower");
  }
  if (core_signature_text(flattened) != expected) {
    return fail(error, member_name + " flattens to " + core_signature_text(flattened) +
                           " but its tracked signature is " + expected);
  }
  *host = adapter;
  *signature = expected;
  return true;
}

// Resolves a lift's core function index to a function the module defines. A
// lift names a core alias of the instantiated module; in the minimal shape it
// names the module's function directly.
bool resolve_lift(const Shape& shape, const CoreModuleInfo& module, std::uint32_t module_instance,
                  std::uint32_t core_index, std::uint32_t* function, std::string* error) {
  if (shape.minimal()) {
    *function = core_index;
    return true;
  }
  if (core_index >= shape.core_funcs.size())
    return fail(error, "a canon lift names core function " + std::to_string(core_index) +
                           ", which is not a core alias of the module");
  const CoreFuncEntry& entry = shape.core_funcs[core_index];
  if (!entry.alias)
    return fail(error, "a canon lift names a canon lower, not a core alias of the module");
  if (entry.instance != module_instance)
    return fail(error, "a canon lift aliases core instance " + std::to_string(entry.instance) +
                           ", not the instance that holds the module");
  const auto found = module.functions.find(entry.name);
  if (found == module.functions.end())
    return fail(error, "a canon lift aliases " + entry.name + ", which the module does not export");
  *function = found->second;
  return true;
}

bool link_shape(const Shape& shape, const CoreModuleInfo& module, std::vector<ExportCall>* calls,
                std::vector<CoreImportBinding>* bindings, std::string* error) {
  std::uint32_t module_instance = 0;
  bool has_module_instance = false;
  for (std::uint32_t i = 0; i < shape.core_instances.size(); ++i) {
    if (shape.core_instances[i].instantiate && shape.core_instances[i].module == 0) {
      module_instance = i;
      has_module_instance = true;
      break;
    }
  }

  for (const CoreImportInfo& import : module.imports) {
    std::string host_name = import.name;
    std::string signature;
    if (import.module == kHostNamespace) {
      const char* direct = host_signature(import.name);
      if (direct == nullptr)
        return fail(error, "the module imports " + import.module + "/" + import.name +
                               ", which the host does not provide");
      signature = direct;
    } else if (import.module == "pumpkin:plugin/logging" && import.name == "log") {
      // Pumpkin's logging interface is the one v0.2 host import this slice
      // carries directly: `log(level, message)`. The component-level instance
      // import is not needed to instantiate a module that only calls it.
      signature = "(i32,i32,i32)->()";
      host_name = "pumpkin_log";
    } else {
      if (!has_module_instance)
        return fail(error, "the module imports " + import.module + "/" + import.name +
                               " but the component does not instantiate it");
      const CoreInstanceEntry* provider = nullptr;
      for (const auto& argument : shape.core_instances[module_instance].args) {
        if (argument.first == import.module) {
          provider = &shape.core_instances[argument.second];
          break;
        }
      }
      if (provider == nullptr)
        return fail(error, "the module imports " + import.module + "/" + import.name +
                               " but the component passes no instance for " + import.module);
      if (provider->instantiate)
        return fail(error, "the instance passed for " + import.module +
                               " is a core instantiation, not a synthetic export list");
      const CoreExportEntry* exported = nullptr;
      for (const CoreExportEntry& entry : provider->exports) {
        if (entry.name == import.name) {
          exported = &entry;
          break;
        }
      }
      if (exported == nullptr)
        return fail(error,
                    "the instance passed for " + import.module + " does not export " + import.name);
      if (exported->sort != 0x00)
        return fail(error, import.module + "/" + import.name +
                               " is bound to a core definition "
                               "that is not a function");
      if (exported->index >= shape.core_funcs.size())
        return fail(error, import.module + "/" + import.name +
                               " is bound to a core function that is not defined");
      const CoreFuncEntry& lowered = shape.core_funcs[exported->index];
      if (lowered.alias)
        return fail(error, import.module + "/" + import.name +
                               " is bound to a core alias, not a canonical definition");
      if (lowered.kind == CoreFuncEntry::Kind::ResourceDrop) {
        signature = "(i32)->()";
        host_name = "resource_drop";
      } else if (lowered.kind == CoreFuncEntry::Kind::TaskReturn) {
        if (!lowered.task_result.has_result ||
            lowered.task_result.result != CompValue::ResultString) {
          return fail(error, "task.return is not carrying result<_, string>");
        }
        if (!module.has_memory)
          return fail(error, "task.return carries a string result but the module has no memory");
        signature = "(i32,i32,i32)->()";
        host_name = "task_return";
      } else {
        if (lowered.component_func >= shape.funcs.size())
          return fail(error, "canon lower names an undefined component function");
        const CompFuncEntry& target = shape.funcs[lowered.component_func];
        if (target.kind != CompFuncEntry::Kind::Alias)
          return fail(error, import.module + "/" + import.name +
                                 " is bound to a canon lower of an import that is not an "
                                 "instance member alias");
        if (target.instance >= shape.instances.size())
          return fail(error, "the lowered function aliases an undefined component instance");
        const CompInstanceEntry& source = shape.instances[target.instance];
        if (target.type_index >= shape.types.size())
          return fail(error, "the lowered function has no type");
        const CompSignature& component_signature = shape.types[target.type_index].func;
        CoreSignature flattened;
        if (!flatten_signature(component_signature, &flattened, error))
          return false;
        if (component_signature.has_result && component_signature.result == CompValue::String) {
          return fail(error, target.member +
                                 " returns a string; a lowered string result needs the host to "
                                 "call cabi_realloc, which this build does not host");
        }
        if (!signature_matches(flattened, import.signature)) {
          return fail(error, target.member + " flattens to " + core_signature_text(flattened) +
                                 " but " + import.module + "/" + import.name + " is imported as " +
                                 core_signature_text(import.signature));
        }
        const bool has_string = [&component_signature] {
          for (const CompValue value : component_signature.params) {
            if (value == CompValue::String)
              return true;
          }
          return false;
        }();
        if (has_string && !lowered.options.has_memory)
          return fail(error, "the component lowers " + target.member +
                                 ", which takes a string, without a memory canonical option");
        if (lowered.options.has_memory && lowered.options.memory != 0)
          return fail(error, "the component lowers " + target.member + " against core memory " +
                                 std::to_string(lowered.options.memory) +
                                 "; only the module's memory 0 is hosted");
        if (lowered.options.has_memory && !module.has_memory)
          return fail(error, "the component lowers " + target.member +
                                 " with a memory option but "
                                 "the module has no memory");
        if (source.name == kHostNamespace) {
          if (!known_host_function(target.member))
            return fail(error, "the component lowers " + target.member +
                                   ", which the host does not provide");
          const char* host = host_signature(target.member);
          if (host == nullptr)
            return fail(error, "the component lowers " + target.member +
                                   ", which the host does not provide");
          signature = host;
          host_name = target.member;
        } else {
          std::string host;
          if (!pumpkin_binding(source.name, target.member, flattened, &host, &signature, error))
            return false;
          host_name = std::move(host);
        }
      }
    }
    bindings->push_back({import.module, import.name, host_name, signature});
  }

  std::vector<ExportCall> found;
  for (const CompExportEntry& export_entry : shape.exports) {
    const std::string& name = export_entry.name;
    if (name != "init-plugin" && name != "on-load" && name != "on-enable" && name != "on-disable" &&
        name != "on-unload") {
      continue;
    }
    if (export_entry.core || export_entry.sort != 0x01) {
      return fail(error, "the component exports " + name + " (" + sort_name(export_entry) +
                             "), not a function");
    }
    if (export_entry.index >= shape.funcs.size())
      return fail(error, "the component exports " + name + " as function " +
                             std::to_string(export_entry.index) +
                             ", which does not name a lifted function: it defines " +
                             std::to_string(shape.funcs.size()) + " function(s)");
    const CompFuncEntry& function = shape.funcs[export_entry.index];
    if (function.kind != CompFuncEntry::Kind::Lift)
      return fail(error,
                  "the component exports " + name + " as a function that is not a canon lift");
    if (function.type_index >= shape.types.size())
      return fail(error, "the component exports " + name + " with no type");
    const CompSignature& signature = shape.types[function.type_index].func;
    const CanonOptions& options = function.options;
    const bool v02_lifecycle = (name == "on-load" || name == "on-unload") &&
                               signature.params.size() == 1 &&
                               signature.params[0] == CompValue::Handle && signature.has_result &&
                               signature.result == CompValue::ResultString;
    if (!v02_lifecycle && !signature.params.empty()) {
      return fail(error, "the component exports " + name +
                             " with parameters; only Pumpkin v0.2's owned context handle is "
                             "hosted");
    }
    if (v02_lifecycle && (!signature.async || !options.async)) {
      return fail(error, "the v0.2 lifecycle export " + name +
                             " must be an async lift of an async function type");
    }
    if (!v02_lifecycle && (signature.async || options.async)) {
      return fail(error, "the async lifecycle export " + name +
                             " does not carry the v0.2 context/result<_, string> shape");
    }
    if (name == "init-plugin" && signature.has_result) {
      return fail(error, "init-plugin must not return a value");
    }
    const bool string_result =
        !v02_lifecycle && signature.has_result && signature.result == CompValue::String;
    if (string_result && !module.has_memory) {
      return fail(error, "the lifecycle lift for " + name +
                             " returns a string but the module has no memory");
    }
    if (options.has_memory && (options.memory != 0 || !module.has_memory)) {
      return fail(error, "the lifecycle lift for " + name + " names memory " +
                             std::to_string(options.memory) +
                             "; the hosted shape binds the module's memory 0");
    }
    if (options.has_realloc && options.realloc >= module.function_count()) {
      return fail(error, "the lifecycle lift for " + name + " names realloc function " +
                             std::to_string(options.realloc) +
                             ", which the module does not define");
    }
    if (options.has_post_return && options.post_return >= module.function_count()) {
      return fail(error, "the lifecycle lift for " + name + " names post-return function " +
                             std::to_string(options.post_return) +
                             ", which the module does not define");
    }
    std::uint32_t core_function = 0;
    if (!resolve_lift(shape, module, module_instance, function.core_index, &core_function, error))
      return false;
    CoreSignature actual;
    if (!module.signature_of(core_function, &actual)) {
      return fail(error, "the lifecycle lift for " + name + " names core function " +
                             std::to_string(core_function) + ", which has no declared signature");
    }
    if (!v02_lifecycle && !actual.params.empty()) {
      return fail(error, "the lifecycle entry " + name +
                             " takes parameters; this ABI calls "
                             "it with none");
    }
    CoreSignature expected;
    ExportCall call;
    call.name = name;
    call.function_index = core_function;
    if (v02_lifecycle) {
      if (!flatten_async_params(signature, &expected, error))
        return false;
      call.async = true;
      call.takes_handle = true;
    } else if (string_result) {
      // The core function returns one i32: the (pointer, length) return area.
      expected.has_result = true;
      expected.result = 0x7f;
      call.string_result = true;
      call.has_post_return = options.has_post_return;
      call.post_return = options.post_return;
    } else {
      // The original +MC lifecycle lifts do not require a core result; the
      // machine reads an empty stack as zero. Accept either that shape or an
      // explicit i32, while init-plugin is always ()->().
      expected.has_result = false;
      call.no_result = name == "init-plugin";
    }
    bool matches = signature_matches(actual, expected);
    if (!v02_lifecycle && !string_result && name != "init-plugin") {
      CoreSignature explicit_zero;
      explicit_zero.has_result = true;
      explicit_zero.result = 0x7f;
      matches = matches || signature_matches(actual, explicit_zero);
    }
    if (!matches) {
      return fail(error, "the lifecycle lift for " + name + " expects core signature " +
                             core_signature_text(expected) + " but the module exports " +
                             core_signature_text(actual));
    }
    found.push_back(std::move(call));
  }

  const auto find = [&found](const std::string& name) -> const ExportCall* {
    for (const ExportCall& call : found) {
      if (call.name == name)
        return &call;
    }
    return nullptr;
  };
  const ExportCall* load = find("on-load");
  if (load == nullptr)
    return fail(error, "the component does not export on-load");
  if (load->async) {
    const ExportCall* init = find("init-plugin");
    const ExportCall* unload = find("on-unload");
    if (init == nullptr)
      return fail(error, "the v0.2 component does not export init-plugin");
    if (unload == nullptr)
      return fail(error, "the v0.2 component does not export on-unload");
    calls->push_back(*init);
    calls->push_back(*load);
    calls->push_back(*unload);
  } else {
    if (const ExportCall* init = find("init-plugin"))
      calls->push_back(*init);
    calls->push_back(*load);
    if (const ExportCall* enable = find("on-enable"))
      calls->push_back(*enable);
    if (const ExportCall* disable = find("on-disable"))
      calls->push_back(*disable);
  }
  return true;
}

} // namespace

bool prepare_component(const std::filesystem::path& path, PreparedComponent* out,
                       std::string* error) {
  const PackageReport gate = inspect_wasm(path);
  out->file = gate.module.file;
  out->sha256 = gate.module.sha256;
  out->size = gate.module.size;
  out->bytes.clear();
  out->calls.clear();
  out->bindings.clear();
  if (!gate.ok) {
    *error = gate.error;
    return false;
  }
  if (gate.status != "component") {
    *error = "the module is not a component";
    return false;
  }

  std::vector<std::uint8_t> bytes;
  if (!read_file(gate.module.file, &bytes, error))
    return false;

  Shape shape;
  if (!read_shape(bytes, &shape, error))
    return false;

  if (shape.nested_components > 0) {
    *error = "the component nests " + std::to_string(shape.nested_components) +
             " component(s); the hosted subset is one flat component";
    return false;
  }
  if (shape.instance_defs > 0) {
    *error = "the component defines " + std::to_string(shape.instance_defs) +
             " component instance(s); only core linking is hosted";
    return false;
  }
  if (shape.starts > 0) {
    *error = "the component has a start definition; the hosted subset drives the "
             "lifecycle exports only";
    return false;
  }
  if (shape.values > 0) {
    *error = "the component defines " + std::to_string(shape.values) +
             " value(s); value definitions are not hosted";
    return false;
  }
  if (shape.modules.size() != 1) {
    *error = "the component holds " + std::to_string(shape.modules.size()) +
             " core module(s); the hosted subset runs exactly one";
    return false;
  }

  CoreModuleInfo module;
  if (!read_core_module(shape.modules.front(), &module, error))
    return false;

  if (!link_shape(shape, module, &out->calls, &out->bindings, error))
    return false;

  out->bytes = std::move(shape.modules.front());
  return true;
}

RunReport run_component(const std::filesystem::path& path, const Limits& limits, Host& host) {
  const auto started = std::chrono::steady_clock::now();
  RunReport report;
  report.limits = limits;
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

  PreparedComponent prepared;
  std::string error;
  if (!prepare_component(path, &prepared, &error)) {
    report.file = prepared.file;
    report.sha256 = prepared.sha256;
    report.size = prepared.size;
    report.kind = "component";
    report.error = error;
    return report;
  }

  report = run_core_in_memory(prepared.bytes, prepared.file, prepared.calls, limits, host,
                              prepared.bindings);
  report.file = prepared.file;
  report.sha256 = prepared.sha256;
  report.size = prepared.size;
  report.kind = "component";
  return report;
}

} // namespace mc::wasm
