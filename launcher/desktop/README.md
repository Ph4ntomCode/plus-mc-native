# PlusMC desktop launcher

The desktop entry point is `plusmc-home`. Follow the [macOS build and packaging guide](../../docs/LAUNCHER_UI.md#build-and-verify) to put it beside the native game and the `plusmc-launch` command-line helper. **Browse** manages signed server packs inside the desktop window. See [NOTICE.md](NOTICE.md) for upstream source and artwork credits.

## Online profiles

1. Use a PlusMC app registration in Microsoft Entra that supports personal Microsoft accounts and has Minecraft access. Under **Authentication**, configure the iOS/macOS platform with bundle ID `dev.plusmc.launcher`. Check that the redirect URI is `msauth.dev.plusmc.launcher://auth`.
2. Under **App registrations → PlusMC → Overview**, copy the **Application (client) ID**. In the launcher, open **Profile**, paste that public ID and choose **Save ID**. Leave out personal profile IDs and client secrets. **Edit application ID** lets you change or remove the saved ID in `~/.plusmc/launcher.toml`.
3. Choose **Sign in with Microsoft**. The macOS authentication window returns to PlusMC automatically through the registered redirect. The launcher uses authorization code flow with PKCE. **Use device code** provides a fallback if device authorization is enabled for the registration.

For managed builds, set `PLUSMC_MICROSOFT_CLIENT_ID` in Cargo's environment while building the desktop launcher, or in the environment of the packaged executable when starting it. The runtime value takes precedence over the build value, and both override the saved preference. A CMake definition alone only configures the separately built C++ launcher.

```sh
PLUSMC_MICROSOFT_CLIENT_ID="<registered PlusMC application ID>" \
  dist/desktop/PlusMC.app/Contents/MacOS/plusmc-home
```

The profile exists for the current session. The launcher passes it through a private pipe to the bundled client and to the pack helper when checking or installing packs online. Local rollback and removal work without sign-in. The game still needs a [local Java Edition installation](../../docs/LAUNCHER_UI.md#finding-the-game).

**Lobby** and **Wardrobe** share an optional Poly+ connection. After the user accepts, the launcher proves the signed-in profile through Mojang's session service. Poly+ receives the player name and a random server ID. The launcher uses the resulting Poly+ token for HTTP and WebSocket requests to `https://plus.polyfrost.org`. Selecting **Disconnect** ends the connection. **Sign out** also drops the profile. The [loopback test](src/lobby_test.rs) exercises the protocol with synthetic accounts. Access to the production service still needs a live test.

## Signed PlusMC releases

The bell opens a manual check for updates. Configure these two variables when compiling the Rust executable. A build without either value reports that no release channel is configured.

| Build variable | Value |
| --- | --- |
| `PLUSMC_UPDATE_URL` | HTTPS URL of the release envelope for this target |
| `PLUSMC_UPDATE_KEY` | Hex encoding of the 32-byte Ed25519 public key |

Keep the private release key outside the launcher and separate from mod signing keys. Serve a JSON envelope of at most 16,384 bytes. Sign the exact UTF-8 bytes of the manifest string before wrapping it in the outer JSON. Whitespace changes inside that string change the signed bytes.

```json
{
  "manifest": "<exact JSON string>",
  "signature": "<hex encoding of the 64-byte Ed25519 signature>"
}
```

The decoded manifest uses these fields. Replace the illustrative URL, size and digest with the values for the published installer.

```json
{
  "product": "plusmc",
  "version": "0.1.1",
  "target": "macos-x86_64",
  "url": "https://example.org/releases/PlusMC.dmg",
  "size": 12345678,
  "sha256": "<64 lowercase hexadecimal digits>"
}
```

Use `macos-aarch64` for an Apple Silicon build. The [verifier](src/update.rs) requires a newer stable version than the launcher's Cargo package version, with no prerelease or build suffix. It rejects extra manifest fields, redirects, cross-origin downloads, and installers outside 1 byte to 512 MiB. The URL path must end in `.dmg`. Only after checking length and SHA-256 does it rename the temporary file to `~/.plusmc/updates/PlusMC-<version>.dmg` and open the folder. The user runs the installer manually.
