# Frost

Frost is a native PlusMC server mod. It equips five enchanted diamond items with aqua names and server-owned identities. Players can join with an ordinary client. The items use vanilla models and textures.

## Play

1. Join as an operator listed in the server configuration's `ops.json` at level 2 or above. Start with hotbar slot 1 and all four armour slots empty.
2. Run `/frostkit` and wait for “Frost equipped!” The command fills empty slots and leaves matching pieces in place. It refuses unrelated equipment. If your inventory changes during delivery, keep any delivered pieces and retry.
3. Run `/frost status` to check your set, blade, ward and health. Use `/frost ward` before a hit.

| Item | Enchantment | Ability |
| --- | --- | --- |
| Glacier Edge | Sharpness IV | Ice Ward absorbs one eligible hit within 100 ticks. Recharge takes 300 ticks from activation. |
| Rimewalk Boots | Frost Walker II | Cancel fall damage while worn. |
| Permafrost Greaves | Swift Sneak III | Part of the four-piece set. |
| Icebound Cuirass | Protection IV | Part of the four-piece set. |
| Crown of Winter | Respiration III | Part of the four-piece set. |

The full set cancels freezing, standing in fire and burning damage (`freeze`, `in_fire` and `on_fire`). Lava is a separate damage type. Passive protection takes priority and leaves Ice Ward available. The ward skips void and kill damage. Keep Glacier Edge in the first hotbar slot at both activation and impact. ABI 1 does not expose the selected slot. At 20 ticks per second, the ward lasts five seconds with a 15-second recharge. Death or disconnect ends the ward. The cooldown lasts until it expires or the module restarts. Saved equipment survives a graceful server restart.

The server's global command gate applies to all three commands when `ops.json` is populated. Renaming ordinary diamond gear cannot grant abilities. Creative slot replacement can remove the server identity, so equip the kit after editing creative inventory.

## Install a signed build

From the repository root, add these arguments to your usual PlusMC server command. Use the matching host build and public key. Native code runs with the server account's privileges, so trust only a key whose origin you have verified.

~~~sh
build-verify/src/plusmc --data data/vanilla --mods dist/frost \
  --mod-key dist/frost/frost.pub.pem --mods-cache build-verify/frost-cache
~~~

Keep your normal world, configuration and EULA settings. Check the log for `mods: verified org.plusmc.example.frost 1.0.0` and `plugins: enabled frost`. Use a PlusMC build with item variant support and all three inventory stack calls.

## Offer Frost through the launcher

The demo also includes `frost.pmcpack`. Publish only that file on your HTTP(S)
host and pass its absolute URL to `--mods-url`. Add `--mods-required` to require
launcher acknowledgement. Frost runs entirely on the server, so the download
contains just the signed manifest and signature. Keep `frost.pmcmod` private.
Select the matching `frost.pub.pem` in the launcher's Content view after
checking its origin. See [the two-join check](../../docs/evidence/launcher-13b/README.md).

## Rebuild and verify

With the repository configured for native modules and signed packages, use a fresh output directory. The packaging script generates a disposable Ed25519 demo key and discards the private key. Each rebuild needs its own public key. For publication, use a stable signing key and the [distribution guide](../../docs/MOD_DISTRIBUTION.md).

~~~sh
cmake --build build-verify --target plusmc plusmc-mod plusmc-plugin-frost
python3 examples/frost/package.py build-verify/plusmc-mod build-verify/frost.so build-verify/frost-demo
python3 tests/native_frost_test.py build-verify/plusmc-mod build-verify/src/plusmc data/vanilla build-verify/frost.so build-verify/frost-demo/report.json build-verify/frost-demo
~~~

Adjust the module extension and build configuration directory for your platform. The `native-frost` CTest case builds its own temporary package. Both routes run a server, inspect inventory and observer packets, check damage and cooldown behavior, and restart with the same world. The test uses a repository example and protocol clients. It does not verify every vanilla enchantment effect or graphical rendering.
