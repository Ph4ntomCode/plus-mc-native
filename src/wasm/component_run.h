// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 8, slice 3: executing the component layer.
//
// A component's exported `on-load` is a `canon lift` of a core function, not a
// core function itself. This entry point hosts the linked shape: one nested
// core module whose imports are lowered `plusmc:host` calls (or members of the
// tracked `pumpkin:plugin/*@0.2.0` interfaces), bound back to the module
// through a synthetic instance and its instantiation, with `on-load` /
// `on-enable` / `on-disable` lifted from core aliases of the instance. A UTF-8
// string parameter is a (pointer, length) pair read from the module's memory 0;
// string results, the shim module a general producer emits, the async ABI and
// resources are refused with the piece named.

#pragma once

#include <filesystem>

#include "wasm/runtime.h"

namespace mc::wasm {

// Runs `path` if it is a component in the hosted shape: exactly one core
// module, imports linked through `canon lower` to `plusmc:host`, and
// `on-load` (required) plus `on-enable` and `on-disable` (optional) exported
// as canon lifts of zero-argument core functions. The report has the same
// fields as a core run, so `run_report_text` and `run_report_json` describe
// both.
RunReport run_component(const std::filesystem::path& path, const Limits& limits, Host& host);

} // namespace mc::wasm
