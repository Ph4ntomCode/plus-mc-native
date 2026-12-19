# PlusMC launcher

On macOS, open `dist/desktop/PlusMC.app`. **Play** opens the PlusMC native client at its title screen. **Multiplayer** takes you straight to the same in-game server list you can reach from the title screen. Neither button joins a server automatically. **Lobby** is the optional social area.

![PlusMC Home with the Twilight woodland background](evidence/launcher-13b/desktop/home.png)

The launcher adapts [OneClient 2.14.1](../launcher/desktop/NOTICE.md) with PlusMC's fox and woodland scenes. **Versions** shows the bundled 26.3 client. Use the Home and Versions buttons, scroll down or up, or press Page Down or Page Up. A short trackpad swipe previews the next page and settles back when released. You can reverse direction during a transition. Escape returns to Home.

## Joining a server

1. Choose **Multiplayer** on Home, or **Play** and then **Play Multiplayer** on the title screen. The launcher hides while the native client runs.
2. Choose **Add Server**, enter a name and address, then choose **Done**. For a one-time visit, use **Direct Connection** instead. The default port is 25565.
3. Select an entry and choose **Join Server**, or double-click it. **Refresh** (F5) checks the saved servers. **Edit** and **Delete** work on the selected entry.
4. Press Escape or **Cancel** to close a dialog or return from the list to the title. **Quit Game** brings the launcher back.

The list uses PlusMC's saved servers. LAN discovery is unavailable and the input fields accept printable ASCII. Joining a world starts a separate PlusMC client process. Singleplayer remains a placeholder.

## Installing server mods

1. If you need to add a server, use **Multiplayer → Add Server**, return to the title screen and choose **Quit Game**.
2. Open **Browse** in the launcher and select a saved server. Confirm the address and choose **Check for mods**. The offer appears in the same window.
3. Obtain the author's public key through a trusted channel. Use **Choose key**, review the offer and choose **Install** or **Update**. If the offer changes, check again before installing.
4. Return to **Home → Multiplayer** to join the server. A required pack must be installed before joining. For an optional pack, the game asks whether to join without it.

Use **Roll back** to restore the previous verified revision or **Remove** to delete the active revision. Both actions ask for confirmation. Renaming a server preserves the key. Changing its address clears the key and pack information.

## Profiles and appearance

Open the profile icon in the upper right or the sliders beside Play. Enter an offline name and choose **Save name**. Use 1–16 ASCII letters, digits or underscores. Select **Autumn** or **Twilight** to change the woodland background. Preferences persist in `~/.plusmc/launcher.toml`.

### Signing in to Minecraft

1. Open **Profile**. If prompted, enter the **Application (client) ID** from the [PlusMC app registration](../launcher/desktop/README.md#online-profiles) and choose **Save ID**. Keep personal profile IDs, passwords and client secrets out of this field.
2. Choose **Sign in with Microsoft** and select your account in the macOS sign-in window. The window closes when Microsoft returns you to PlusMC. If the window is unavailable, choose **Use device code**, then **Copy code** and **Open Microsoft**.
3. Once the Java Edition profile is verified, check the name and **Online** label on Home or Versions. Choose **Multiplayer** to open the server list. The optional Poly+ lobby has a separate connection.
4. **Sign out** returns to your saved offline name. A session that expires while the launcher is open requires another sign-in or an explicit switch to **Use offline mode**. Closing PlusMC ends the session.

## Online lobby

The local package needs a [registered PlusMC application ID](../launcher/desktop/README.md#online-profiles) for Microsoft sign-in. The hosted Poly+ connection has only been tested with a simulated service. Offline play and the in-game list work without a lobby account.

1. Sign in to Minecraft using the steps above.
2. Open **Lobby** on Home or use the people icon. Read **Terms** and **Privacy**. Choose **Accept and connect** to share your presence with Poly+ for this session.
3. Use **Create party**, enter a player name and choose **Invite** or **Add friend**. The lobby also shows requests, invitations and party chat. **Wardrobe** manages Poly+ outfits. The native game does not display Polyfrost cosmetics.
4. **Disconnect** ends the lobby connection. **Profile → Sign out** also clears the online profile. Expired sessions require a new sign-in.

Use the bell to open **Updates → Check for updates**. A configured build verifies a signed PlusMC release and opens the folder containing its installer. Installation is manual. This local build has no production release feed or verification key.

## Finding the game

Install and run Java Edition through your usual launcher first. PlusMC looks for Dawn and the standard Minecraft directories, preferring 26.3. For a custom location, launch from a terminal with `PLUSMC_MINECRAFT_DIR` set to the folder containing `versions` and `assets`.

```sh
PLUSMC_MINECRAFT_DIR="/path/to/minecraft" dist/desktop/PlusMC.app/Contents/MacOS/plusmc-home
```

The game installation must remain available. PlusMC reads the installed profile, jar, index and objects in place. It saves file references, sizes and hashes in `cache.json`. If validation fails, repair the profile in your usual launcher. An old cache or loose jar cannot substitute for the installation. The server mod folder holds separately signed mod content. The launcher scenery and icon are original artwork.

Hosting a server also requires separate [protocol tables](../tools/vanilla-data/README.md). Template structures and fossils use the host's installed 26.2 profile. Joining as a player does not require installing that extra version.

## Build and verify

Use the [project build dependencies](../README.md#build), SDL3, FreeType, libcurl headers, Rust with Cargo, and the macOS developer tools. Run from the repository root. Tests need loopback networking. The packaging command expects a fresh output path and creates a locally signed app. These commands use Cargo's default target directory.

```sh
cmake -S . -B build-13b -G Ninja -DCMAKE_BUILD_TYPE=Release -DPLUSMC_CLIENT_WINDOW=ON
cmake --build build-13b
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy ctest --test-dir build-13b -R '^(launcher.*|asset-.*|client-window|vanilla-assets|vanilla-data-.*|mod-package.*)$' --output-on-failure
cargo build --manifest-path launcher/desktop/Cargo.toml --locked
cargo test --manifest-path launcher/desktop/Cargo.toml --locked
python3 launcher/package_macos.py build-13b dist/desktop/PlusMC.app --desktop launcher/desktop/target/debug/plusmc-home
codesign --verify --deep --strict dist/desktop/PlusMC.app
python3 tools/check_game_resources.py --version 26.3 --bundle dist/desktop/PlusMC.app
```

The app, window and navigation bar share an original 16 × 16 fox. To edit it, change the sprite in `launcher/generate_icon.py` and run `python3 launcher/generate_icon.py` on macOS with Pillow installed. It checks all ten icon slots through the macOS decoder and updates the SDL header and artwork. Rebuild and package to a fresh path after a change.

![Fox at three sizes on dark and light backgrounds](evidence/launcher-13b/fox.png)

Run `./build-13b/plusmc-launcher` for the older standalone SDL interface. See [the desktop verification record](evidence/launcher-13b/desktop/README.md) for screenshots, packaged client checks and limitations.
