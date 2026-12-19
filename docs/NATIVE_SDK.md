# Native mod SDK

Native mods are trusted C or C++ shared libraries loaded with `--plugins`, or
signed server packages loaded with `--mods`. Start with the
[authoring guide](NATIVE_SDK_AUTHORING.md), then use the
[API reference](PLUGIN_API.md) and [ABI policy](PLUGIN_ABI_POLICY.md).
The [C ABI header](../src/pluginapi/plugin.h) and
[C++20 wrapper](../src/pluginapi/plugin.hpp) are included for offline reference.

The SDK roadmap covers these concrete deliverables:

| Deliverable | Contract | Verification |
| --- | --- | --- |
| C ABI and host | Prefix-stable ABI 1, copied bounded inputs, lifecycle, dependencies, transactional reload, sync/async scheduling and permission defaults/providers | ABI checker, C11 consumer, contract and lifecycle checks, multiple live modules |
| C++ authoring | Header-only convenience layer, bounded feature checks, exception containment in callback trampolines, installed CMake target and standalone template | Build and run the installed template without engine linkage |
| Command grammar | Copied literal and typed argument trees, numeric bounds, executable nodes, aliases, matching server validation and client grammar | Invalid grammar refusal, parsing, packet tree, permissions, suggestions and lifecycle checks |
| Config | Existing flat scalar TOML plus nested tables/arrays and JSON; exact integers, bounded strict parsing, atomic writes and reload | Round trips, malformed inputs, failed writes and restart persistence |
| Gameplay events | Documented triggers for declared events and cancelable player pre-damage notification | Host envelopes plus live event, cancellation and failure scenarios |
| Item stacks | Item/count, durability, enchantments, bounded snapshots, revision-checked queued writes with observable completion | Stale refusal, owner-session application, menu/equipment synchronization and persistence |
| Server packages | Signed archive validation, dependency planning, isolated installation and rollback, private mod data | Tamper/wrong-host refusal, injected install failures and live restart checks |
| Examples and docs | Standalone template, five seed modules, [Frost](../examples/frost/README.md) and local searchable documentation | Standalone build, example checks and documentation link validation |

The [acceptance matrix](PLUGIN_ACCEPTANCE.md) records ecosystem and platform
evidence. The local historical experiment runs consumers built from two
header generations. The current-header consumer detects missing slots on
the older host and exercises appended JSON calls on the current host.
Published releases and independent mods still need verification.

The gameplay additions cover player damage cancellation, item variants,
durability and enchantments. Selectors, command redirects, arbitrary stack component
blobs, potion/trim components and mob pre-damage interception are future
extensions. The server runs native modules in separate worker processes to
contain crashes and hangs. They retain normal OS privileges. See the
[distribution guide](MOD_DISTRIBUTION.md) for the companion client,
signed catalog and revocation checks.

## Build the documentation site

The documentation builder uses Python's standard library:

```sh
python3 tools/build_native_docs.py --output build/native-sdk-docs
```

Open `build/native-sdk-docs/index.html` locally. Navigation, text search and
the bundled API headers work without a network connection. To share the site,
copy the output directory to a static file host.
