# +MC launcher — UI direction

**Status: design signed off. The native SDL3 Settings slice is in `launcher/`
(`plusmc-launcher`); the Home/server workflow is still prototype-only.**

Preview: [`design/launcher/index.html`](../design/launcher/index.html) — self-contained
HTML/CSS/JS, no build step.

```
?theme=default|shallow-blue   choose the Default or Shallow Blue theme
                              (dawn and horizon remain aliases)
?accent=b49ad9                set a custom UI accent
?view=content                 open a view directly
?prompt=1                     show the content-update prompt
?add=1                        show the add-server dialog
?clean=1                      hide the prototype-only theme switch
```

Screenshots: `design/launcher/preview-default-wide.png`,
`preview-shallow-blue-wide.png`, `preview-default-narrow.png`,
`preview-shallow-blue-narrow.png`, `preview-default-content.png`,
`preview-default-content-narrow.png`, `preview-servers.png`,
`preview-default-prompt.png`, `preview-settings.png`,
`preview-settings-shallow.png`, `preview-settings-custom.png`,
`preview-settings-narrow.png`, `preview-theme-switch.png`.

## 1. What this is, and what it is not

The launcher is a native C++ binary with a server-first workflow. It does not
have accounts, a mod catalogue, a server browser, cosmetics, or custom profile
art today. The design is deliberately built around the real actions:

- keep one profile per `host:port`;
- probe the server, install/update its optional content pack, launch the native
  client;
- keep installed revisions and roll back;
- make the active revision change only after the client exits cleanly.

No custom icons, banners, skins or store items in v1. Every server uses a small
generated pixel cover. The server row reserves the image slot, so custom art can
replace the generated cover later without changing the layout. Profile art is
left out of Settings until a real editor exists, rather than shown as a fake
control.

## 2. Shape

```
┌──────────┬──────────────────────────────────────────────────────────────┐
│ +MC      │ Home / Sundown                   Search ⌘K             ···  │
│          ├───────────────────┬──────────────────────────────────────────┤
│ Home     │ Servers       +   │  ┌────────────────────────────────────┐  │
│ Servers  │ Sundown      31   │  │                                    │  │
│ Content  │ Moss & Stone 44   │  │         pixel scene                 │  │
│ Settings │ The Archive   —   │  │                                    │  │
│          │ + Add server      │  │  Sundown                    [Play] │  │
│          │ 3 profiles · 2 online │ └────────────────────────────────┘  │
│          │                   │  Status · Players · Version · Last played│
│ Alex     │                   │  Content pack 1.3.2 active · 1.4.0 ready│
│          │                   │  Recent activity                         │
└──────────┴───────────────────┴──────────────────────────────────────────┘
```

The persistent server rail replaces a landing-page hero and a separate grid of
server cards. One selected server owns the detail side. This is closer to Prism
than to a one-button console, but the detail side keeps the theme's strong scene
and one obvious Play action.

### Home

- **Server rail:** compact rows with a 30 px generated cover, name, status line
  and latency. Selected row gets a quiet accent bar. Add-server is a row, not a
  giant dashed card.
- **Scene:** one authored pixel landscape, version/address and the only filled
  Play button.
- **Status strip:** four plain columns, not four floating cards.
- **Content strip:** `Sundown Core`, `1.3.2 active`, `1.4.0 available`, with an
  outline Update button and a plain Manage link.
- **Recent:** download/verification, last session, revision activation and key
  verification. This is the audit trail in the product, not a marketing panel.

### Pack moment

The whole prototype describes one moment:

| Surface | State |
|---|---|
| Home | `1.3.2` active; `1.4.0` downloaded, verified, available |
| Content | same; update banner offers `1.4.0`, active facts say `1.3.2` |
| Revisions | `1.3.2` active, `1.2.0` previous, `1.4.0` downloaded but not active |
| Prompt | updating from `1.3.2` to `1.4.0`; primary **Update and play**; secondary **Play without mods**; cancel |
| Note | the active revision stays `1.3.2` until the client exits 0 |

The old contradiction (`Pack ready` + `1.4.0` active + an install prompt) is
gone. A first-time install uses the same dialog with **Install and play**; a
required pack removes the vanilla choice and says the server requires it.

## 3. Themes and Settings

Both themes share the layout, type and information, and change the surface
temperature, accent and scene grading.

- **Default** — warm charcoal and brown-black panels, a coral-orange accent, a
  plum-to-peach sunset, terracotta ridges and a lit cabin window. This is the
  default theme; its internal id remains `dawn`.
- **Shallow Blue** — blue-black and steel panels, an ice-cyan accent, a cold
  dusk sky, a pale moon and blue-grey ridges. Its internal id remains `horizon`.

The switch is a prototype control at the bottom of Home; it is hidden on every
other view and is not part of the proposed product UI. `?clean=1` hides it for
screenshots, and `?theme=` sets the theme directly.

### Settings

Settings is the native end of the prototype: no bordered cards, no icon
headers, and no explanatory paragraph under every section.

- Sections sit directly on the app background, separated by 1 px rules.
- Each row is an inline label/control pair, like macOS System Settings.
- Theme choices are visual mini-mockups with a clear active ring and check.
- An accent row supports five presets (plus a native colour picker in the
  prototype) and an editable hex field in the native slice. **Reset** returns
  to the selected theme's built-in accent. The chosen
  accent is stored locally (the native slice writes it to `launcher.toml`; the
  prototype can also receive `?accent=`).
- Client and cache paths use one joined field plus **Browse…** button, so every
  control column ends on the same right edge.
- Storage has a small usage bar and a **Clear unused** action in the prototype;
  the native slice currently has the cache path picker and leaves usage
  reporting for the content-cache integration.
- Profile art is omitted until it has a real editor, not shown as a fake control.
- The Offline name setting updates the sidebar profile name and avatar initial;
  the collapsed profile chip keeps the name in its tooltip.
- Section headers are brighter and larger than row labels; inputs are darker
  than their surroundings with an inset edge so they read as interactive.
- The prototype-only Home theme switch is hidden on Settings and every other
  view, and `?clean=1` removes it entirely. The browser chrome and traffic
  lights belong to the eventual desktop shell; they are not part of this page.

## 4. Visual system

### Colour

Default:

| Token | Value |
|---|---|
| app | `#0d0a09` |
| panel | `#16110f` |
| line | `#30241f` |
| text / muted | `#f0e8df` / `#a08f84` |
| accent | `#e58a61` |
| scene | plum `#1e1228` → peach `#ffc487` |

Shallow Blue:

| Token | Value |
|---|---|
| app | `#090e12` |
| panel | `#101a21` |
| line | `#20323b` |
| text / muted | `#e7f0f3` / `#91a3ab` |
| accent | `#6fc6d8` |
| scene | navy `#050d17` → pale ice `#a9c9d2` |

Surfaces are opaque. There is no backdrop blur or glass highlight except the
modal scrim. Radii are 6–9 px, not 22–24 px. The scene is the only loud surface.

### Type

- Avenir Next / platform UI face, 9–13 px for metadata and controls, 24 px page
  titles, 33 px server title. Monospace only for addresses, hashes, versions and
  packet-ish details.
- No marketing copy and no greeting. The server name is the heading.
- Micro-labels are sentence case; not every label is an uppercase kicker.

### Motion

150 ms fades and a 5 px modal rise. No bouncing, no glow, no floating cards.
`prefers-reduced-motion` removes transitions.

### Scene

The landscape is inline SVG, not an image: stepped ridges, blocky clouds, a
pixel sun/moon and a small cabin with one lit window. Default and Shallow Blue
swap CSS custom properties only. The scene is deterministic and ships with the
launcher, so there is no external art dependency.

## 5. States to design for

- First run: empty rail with "Add your first server", short host:port hint.
- Offline/probe failed: keep the row, show the last error and Retry/Edit.
- No pack: Play launches directly; content panel says Vanilla.
- Optional pack not installed: Play/Install opens the 3-action prompt.
- Required pack not installed: 2-action prompt; no silent vanilla path.
- Active pack + update: current state in this prototype.
- Failed launch: previous active revision remains; show the failure in Recent
  and in Content.
- Removing the last revision: confirm, then vanilla.

## 6. Implementation path

1. **Static prototype** (this slice): no build step; used to settle hierarchy,
   density, palette and prompt.
2. **Shell decision** (made): keep `plusmc-launch` as the engine and add a
   separate native SDL3 `plusmc-launcher` for the GUI. One stack, no webview
   runtime, and the CLI stays scriptable for tests and server integration.
3. **Settings slice** (landed): the committed Settings layout, theme cards,
   accent presets/hex/reset, offline name, saved preferences and the two native
   paths (§8).
4. **Integration**: JSON output for every action, state read from the profile
   directory, one process per launch, and the same active-marker rule.
5. **Packaging**: `.app`, Windows installer and Linux package are 14E work.

## 7. Open choices

- Default is the shipped default; Shallow Blue is the alternate theme.
- One global accent for both themes (current) or a separate saved accent per
  theme.
- Density: the rail can be hidden for a narrower, one-server window; the
  prototype hides it below 900 px.
- Whether custom profile art is worth the storage/editor work after the first
  launcher release.

## 8. Native Settings slice

`plusmc-launcher` is the new GUI target; `plusmc-launch` remains the headless
engine. The first slice owns only Settings, so the other rail rows are visible
but say they are not wired yet.

```
./build/plusmc-launcher
./build/plusmc-launcher --settings ./launcher.toml
./build/plusmc-launcher --render-smoke settings.ppm
SDL_VIDEODRIVER=dummy ./build/plusmc-launcher --window --frames 2
```

- Preferences live at `~/.plusmc/launcher.toml` (override with `--settings`).
  Theme, custom accent, offline name, client executable and cache path are
  written atomically; a missing file loads defaults, a malformed one is shown
  in the footer and is not overwritten until the user makes a change.
- Theme and accent changes apply immediately and save on the same action. The
  accent is one global override; **Reset** returns to the selected theme's
  built-in accent. `dawn` and `horizon` remain accepted aliases in the file.
- **Browse…** beside the client and cache fields calls SDL's native open-file /
  open-folder dialogs. The callback may run off the UI thread, so its result is
  handed to the main loop through a mutex and applied there.
- The typography uses the platform's UI face (Avenir Next on macOS) through
  FreeType when CMake finds it. Without FreeType the shell falls back to
  `client/pixel_font`, so the target still builds and renders headlessly.
- The scene cards are drawn deterministically in software from the same tokens
  and mini-landscape as the prototype; no external art is loaded.

Headless checks (also registered with CTest):

```
./build/plusmc-launcher-settings-test
python3 tests/launcher_ui_test.py ./build/plusmc-launcher
```

They cover the configuration round trip, both palettes, a custom accent,
byte-identical renders, the dummy-driver window path, the minimum size and the
unusable-driver error. Native dialog interaction itself needs a desktop session
and is not exercised by the headless test.
