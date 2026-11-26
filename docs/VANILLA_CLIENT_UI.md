# Vanilla client UI reference — 26.3

**Status: research note. No client code was changed for this pass.**

Scope: the native `plusmc-client` menus and HUD. The launcher's own visual system
(`docs/LAUNCHER_UI.md`) is deliberately not part of this document. The target is
Minecraft: Java Edition **26.3** (protocol 777), the version this repository
already targets. 26.4 is snapshot-only and may move again.

The current native title screen is a Beta-era dirt menu. Java Edition replaced
that dirt backdrop with a panorama in Beta 1.8, and the current screen is built
around a 3D wordmark, a panoramic world, three main buttons, a row of icon
buttons, and a split Options/Quit row. It is not four equal full-width buttons
on brown tiles.

Reference screenshot: [Java Edition 26.3 title screen](https://minecraft.wiki/images/Java_Edition_26.3.png)
(854×480, GUI scale 2). Local working copies used for measurement are in the
gitignored `build-buffy/ref-title-26.3.png` and
`build-buffy/current-title-854x480.png`.

## 1. What the 26.3 title screen actually contains

From top to bottom:

1. A panorama of the current update's world, edge to edge, slowly panning.
2. The 3D `MINECRAFT` wordmark, centred near the top, with `JAVA EDITION`
   tucked under its lower-right area.
3. One randomly selected splash line, yellow, tilted, and pulsing.
4. Three full-width buttons: `Singleplayer`, `Multiplayer`,
   `Minecraft Realms`.
5. A centred row of three 20×20 icon buttons: Friends, Language, Accessibility.
6. A split row: `Options...` (left half) and `Quit Game` (right half).
7. Bottom-left version text and bottom-right copyright text. The copyright is
   a clickable plain-text button that opens Credits & Attribution.

The 26.3 ordering and layout are a recent change, not the old 1.21 layout:

- 1.21.11 had `Singleplayer`, `Multiplayer`, `Minecraft Realms`, then Language
  and Accessibility as 20×20 buttons at the far left and right of the
  Options/Quit row. There was no Friends button.
- 26.2 added Friends and moved Language and Accessibility into a centred row
  beneath Realms. The official 26.2 notes describe the Friends button on the
  title screen; the wiki history records the icon-row move.
- 26.3 updated the panorama to the Dappled Forest / Abandoned Camp scene and
  added the small Realms glyph inside the Realms button. The current stable
  screenshot above is the reference.

The first-run **Welcome to Minecraft** screen is separate. It appears when the
player has no onboarding state, and contains `Language...`,
`Accessibility Settings...`, `Narrator`, `Music & Sounds`, and `Continue`. It is
not the normal title screen and should not replace it after first launch.

## 2. Exact layout

### 2.1 GUI scale first

Vanilla works in logical GUI pixels. The auto scale is the largest integer
`s` with:

```
s = max(1, min(floor(window_width / 320), floor(window_height / 240)))
```

The actual window calculation walks scales while
`width / (scale + 1) >= 320` and `height / (scale + 1) >= 240`; the result is
the same formula. There is no arbitrary four-step cap in Java Edition. A 4K
window can reach scale 9; a manual GUI-scale setting can choose any smaller
available value.

Examples:

| Window | Auto scale | Logical size |
|---|---:|---:|
| 320×240 | 1 | 320×240 |
| 640×480 | 2 | 320×240 |
| 854×480 | 2 | 427×240 |
| 960×540 | 2 | 480×270 |
| 1120×760 | 3 | 374×254 |
| 1920×1080 | 4 | 480×270 |
| 3840×2160 | 9 | 427×240 |

The current native client uses `(height + 180) / 360` and a width estimate,
then clamps to 4. At 854×480 that produces scale 1 instead of 2; at 1120×760 it
produces 2 instead of 3. Every position below is therefore wrong at the common
854×480 and 1120×760 sizes. Fix the scale before touching the art.

The 26.3 minimum window is 320×240. Use that as the layout floor.

### 2.2 Title-screen geometry

All values are logical GUI pixels. `W` and `H` are the logical width and height
after the scale is applied. Use integer division for the anchor calculations,
as vanilla does.

| Element | Size | Position |
|---|---:|---|
| Wordmark | 256×44 | `(W/2 - 128, 30)` |
| `JAVA EDITION` / subtitle | 128×14 | `(W/2 - 64, 67)` |
| Splash pivot | — | `(W/2 + 123, 69)`, rotated −20° |
| Singleplayer | 200×20 | `(W/2 - 100, H/4 + 48)` |
| Multiplayer | 200×20 | `(W/2 - 100, H/4 + 72)` |
| Realms | 200×20 | `(W/2 - 100, H/4 + 96)` |
| Icon row | 3 × 20×20, 4px gaps (68 total) | `x = W/2 - 34`, `y = H/4 + 120` |
| Options... | 98×20 | `(W/2 - 100, H/4 + 144)` |
| Quit Game | 98×20 | `(W/2 + 2, H/4 + 144)` |
| Version text | font line | `(2, H - 10)` |
| Copyright text | font line, right aligned | `(W - text_width - 2, H - 10)` |

At the reference 427×240 logical size, the row tops are:

```
wordmark y = 30
subtitle y = 67
splash y = 69
main buttons y = 108, 132, 156
icon row y = 180
options/quit y = 204
footer y = 230
```

That matches the screenshot exactly: at scale 2 the first button's black
border starts at y=216 and the icon row's border starts at y=360.

The icon row is 68 logical pixels wide: three 20-pixel buttons with two
4-pixel gaps. Each icon sprite is 15×15 and centred in its 20×20 button. The
Friends glyph is a 16×16 player head in the same button frame. Buttons are
20 pixels high, not 24; the next row starts 4 pixels below the previous row.

### 2.3 Text and splash mathematics

- The default GUI font has a **9-pixel line height**; a glyph box is about
  8 pixels high. Text is proportional, not a fixed five-pixel advance. A
  letter-space pass and per-glyph advances are visible at menu sizes.
- Text shadow is one logical pixel down and right, at 25% of the text colour.
  For white text that is approximately `#3F3F3F`. Disabled text is `#A0A0A0`.
- Button labels are centred with at least a 2-pixel horizontal margin. Long
  labels scroll rather than overflow.
- The splash is yellow `#FFFF55`. Do not use the current `#FFFF3F`.
- Splash scale is not a fixed font multiplier:

```
phase = 1.8 - abs(sin((now_ms % 1000) / 1000 * 2π)) * 0.1
scale = phase * 100 / (text_width + 32)
```

  It is anchored at `(W/2 + 123, 69)`, rotated −20° around that point, and
  drawn with its normal shadow. It pulses twice per second. The current native
  screen uses −18° and 80% of the width; both are visibly wrong.
- Splash text can be hidden by the player. A native client should copy that
  setting, especially for reduced-motion/accessibility modes.
- The version line is `Minecraft 26.3` in vanilla; the current `in cpp 26.3`
  is a different string in the right place.

### 2.4 Wordmark and footer

The wordmark is an image, not text:

- `textures/gui/title/minecraft.png` — 256×64 texture, rendered as 256×44.
- `textures/gui/title/edition.png` — 128×16 texture, rendered as 128×14.
- The edition graphic overlaps the wordmark by 7 logical pixels: its top is
  `30 + 44 - 7 = 67`.
- The current 26.3 assets are 4× resolution (1024×256 and 512×64) but the
  logical footprint is unchanged.
- There is a 0.01% `Minceraft` easter egg that swaps the wordmark texture. It
  is optional; do not spend the first implementation pass on it.

The footer is two plain text lines at `H - 10`. The copyright is clickable,
underlines on hover/focus, and opens Credits & Attribution. Do not render it as
an inert label if the screen is meant to match vanilla interaction.

## 3. Widget, art, and motion rules

### 3.1 Background

- **Title screen:** panorama only. `TitleScreen.renderBackground` is empty;
  `render` draws the panorama directly. There is no dirt tile and no darkening
  layer on the title in 26.3. The `panorama_overlay.png` asset in 26.3 is a
  1×1 fully transparent image. Do not add a generic 0x3C black wash.
- **Submenus:** panorama, then optional menu blur, then the 32×32
  `menu_background.png` dirt texture. That is why menus inside the game can
  look brown while the title does not.
- **In-game pause:** the world is visible behind a translucent dark gradient,
  not a panorama.

The panorama is six square faces:

- `panorama_0.png` … `panorama_3.png` are the horizontal ring, left to right.
- `panorama_4.png` is above face 0; `panorama_5.png` is below it.
- 26.3 ships 1024×1024 faces. The wiki documents 6 × 1080×1080 resource-pack
  replacements; either is acceptable if the renderer assumes square faces.
- The faces are sampled through an 85-degree perspective camera pitched 10
  degrees up, as `PanoramaRenderer` does. That lowers the horizon in the frame
  and puts the top of a 16:9 window inside the sky cap; the caps' edges line up
  with the ring's top and bottom rows, so the join does not show.
- The camera pans slowly and continuously. The spin is accumulated in degrees:
  `spin += delta * panorama_speed * 0.1`, wrapped at 360. The nominal speed is
  1.0; players can lower it in accessibility settings, and the client honours it
  by reading `panoramaSpeed` from the game directory's `options.txt`.
- The current 26.3 scene is the Dappled Forest / Abandoned Camp panorama. Its
  visual signature is a very large foreground tree, orange/rust poplar leaves,
  blue-grey sky, pale stone, and a small camp. It is not a flat grassy plain.
- For a fallback panorama, generate a deterministic wide pixel-art forest with
  strong foreground/midground/background parallax. Do not reuse the title's
  dirt tile, and do not use a flat four-colour gradient.

### 3.2 Button sprites

Vanilla buttons are nine-sliced 200×20 sprites:

- Normal: `widget/button`, nine-slice border **3**.
- Hover/focus: `widget/button_highlighted`, border **3**.
- Disabled: `widget/button_disabled`, border **1**.

Measured base colours:

| State | Body | Top/left bevel | Bottom/right bevel | Outer border |
|---|---:|---:|---:|---:|
| Normal | `#6F6F6F` | `#AAAAAA` | `#565656` | black |
| Hover/focus | `#757575` | `#AFAFAF` | `#5C5C5C` | white |
| Disabled | `#2C2C2C` | `#2B2B2B` | `#2A2A2A` | black |

The normal and highlighted sprites have a subtle texture noise; a flat fill is
acceptable for a fallback but should keep the 3-pixel edge geometry.

Important: **hover/focus is the highlighted sprite**, not a separate blue tint
or a hand-drawn white inner rectangle. The white edge is already part of the
highlighted texture. The current native client uses a blue hover body
(`#8B93C2`) and a separately drawn white outline. Both should go.

Disabled labels are `#A0A0A0`; active labels are white with a dark shadow.
The cursor becomes a pointing hand over an active widget and a not-allowed
cursor over a disabled one. Clicking plays the UI button click sound once.

### 3.3 Type

- The interface font is Mojang's proportional pixel face (9-pixel line height,
  1-pixel shadow). The menu uses the game's GUI font and its advances.
- Do not anti-alias the text. Do not use a modern UI font for the game menus.
- Headings in submenus are single-line, white, top-centred, and use the same
  font. They are not 24px bold titles in cards.
- No letter-spacing, rounded corners, blur, glass, or soft shadows.

### 3.4 Fade and timing

- A freshly loaded title screen fades in. In vanilla the title fade is
  **2,000 ms**; widgets are fully invisible for the first half of that fade and
  ramp from alpha 0 to 1 over the second half. The logo and splash use the same
  widget alpha.
- Splash pulses on the 1-second clock. Menu panorama motion is continuous.
- A deterministic screenshot test needs a frozen time (`--menu-smoke` should
  use t=0 or a fixed timestamp), otherwise the splash/panorama will change
  every run.
- Do not use the menu fade as an excuse to animate every control; buttons only
  change on hover/focus/press.

### 3.5 Keyboard and mouse

- On the title, Escape does nothing. The game is quit through `Quit Game` or
  the window close button. The current native client quits on Escape; that is
  not vanilla behavior.
- Tab and the arrow keys move focus; Enter/Space activates. A focused button is
  drawn with the highlighted sprite. Mouse hover behaves the same way.
- The first-run Welcome screen always has a selected button so a keyboard-only
  player can continue.
- Tooltips on icon buttons name the action (`Language`, `Accessibility`,
  `Friends`) and are available on hover and focus.
- Submenus return to the title on Escape; the title itself does not.

## 4. The same grammar on the other screens

The title is the most visible screen, but “vanilla” is a system. These rules
should hold everywhere; exact pixel specs are a per-screen follow-up.

| Screen | Background | Structure |
|---|---|---|
| Welcome to Minecraft | Panorama, first-run only | Language, Accessibility, Narrator, Music & Sounds, Continue |
| Select World | Panorama + blur + dirt overlay | Heading, scrollable world list, Create/Cancel footer |
| Create World | Same menu background | Tabs, scrolling options, Create/Cancel |
| Multiplayer | Same | Heading, server list, join/add/edit/delete/refresh footer |
| Add Server | Same | Two labelled text fields, Done/Cancel |
| Options | Same | Two-column button grid plus Done |
| Pause / Game Menu | Live world, dark translucent veil | Vertical buttons; no panorama |
| Inventory / containers | In-world menu background | Fixed-size panel, slot grid, dark tooltip |
| HUD | World | Hotbar, health/hunger/armour/air, XP, crosshair, chat |

HUD constants already confirmed in the vanilla client source:

- Hotbar `182×22`, centred, at `y = H - 22`; nine 20-pixel slots.
- Selection overlay `24×23`, one pixel above and left of the hotbar.
- Crosshair `15×15`, exactly centred.
- Hearts/armour/food/air icons are 9×9 with 8-pixel separation.
- The GUI scale chosen on the title applies to all of these.

### 4.1 Select World and Multiplayer, 26.3

Both are `HeaderAndFooterLayout` screens drawn over the blurred, dimmed
panorama (`0xC0101010`), with no title art and no dirt overlay. Every number
below comes from the 26.3 classes themselves (`SelectWorldScreen`,
`JoinMultiplayerScreen`), and every label from the jar's own `en_us.json`
(except the deliberate Cancel noted below).

Select World — header 49 high, footer 60:

- heading at y=8, then an empty 200×20 search field at y=21. The field is
  focused when the screen opens, and `EditBox` only draws its
  `gui.selectWorld.search` hint ("Search...") while unfocused, so vanilla shows
  a blank box;
- first footer row at `H-52`: `Play Selected World` and `Create New World`,
  150×20 each;
- second row at `H-28`: `Edit`, `Delete`, `Re-Create`, `Cancel`, 71×20 each;
- they sit on a four-column grid (columns 71 wide, 8 apart, rows 4 apart), so
  the left edges are `cx-154` and `cx-154+158` on row 1, and `cx-154`, `+79`,
  `+158`, `+237` on row 2.

Multiplayer — header 33 high, footer 60:

- the heading is centered at y=12; there is no search field in vanilla;
- first row at `H-52`: `Join Server`, `Direct Connection`, `Add Server`,
  100×20 at `cx-154`, `cx-50`, `cx+54`;
- second row at `H-28`: `Edit`, `Delete`, `Refresh`, `Cancel`, 74×20 at
  `cx-154`, `cx-76`, `cx+2`, `cx+80`.

Both rows are 308 logical pixels wide. The lists draw 26.3's
`menu_list_background.png` (16×16 black at alpha 112) across the whole content
rect, plus `header_separator.png` two pixels above its top and
`footer_separator.png` at its bottom; each separator is a two-pixel
white-then-black pair, which is the thin line the game shows.

Text is placed at whole physical pixels and centered with the game's integer
halves. A fractional destination makes the nearest sampler drop a column of a
glyph cell, which reads as thinner, sharper strokes even when the font texture
and advances are exact.

With no worlds and no servers the game enables only what does not need a
selection: `Create New World` + `Cancel`, and `Direct Connection`, `Add Server`,
`Refresh`, `Cancel`.

26.3's `SelectWorldScreen` builds its last footer button from
`CommonComponents.GUI_BACK` (`gui.back` = "Back"); the client labels it
"Cancel" to match the 1.21.11 client the owner is comparing against.

The visual language is flat, pixel-aligned, opaque, and low-contrast grey. The
only strong colour on the title is the yellow splash and the purple Realms
gem beside the news page, both inside a plain grey Realms button. There are no floating cards, gradients behind text, large corner radii,
or modern icon sets.

## 5. Gap between this and the current native client

The current implementation is honest about being a prototype, but it is not
close to the current title screen:

| Area | Current `client/menu.cpp` | 26.3 reference |
|---|---|---|
| Background | deterministic dirt tiles, dark 0x3C wash | moving panorama, no title dim |
| Scale | `(height+180)/360`, width estimate, clamp 4 | `min(floor(w/320), floor(h/240))`, no 4 cap |
| Main buttons | four 200×20 at `H/4+48`, stride 24 | three 200×20 at `H/4+48`, stride 24 |
| Icon row | none | 3 × 20×20 centred at `H/4+120` |
| Bottom row | full-width Options and Quit | 2 × 98×20 at `H/4+144` |
| Logo | 5×7 text at y=12, scale 4 | 256×44 image at y=30 plus 128×14 edition |
| Splash | 80% width, −18°, no pulse | `W/2+123`, y=69, −20°, 1.8→1.7 pulse |
| Button hover | blue `#8B93C2`, hand-drawn white outline | grey `#757575` highlighted sprite with white edge |
| Button edge | 1px bevel | 3px nine-slice edge |
| Labels | fixed pixel widths | proportional font, 9px line |
| Footer | `in cpp 26.3` / `+MC native client` | `Minecraft 26.3` / copyright button |
| Fade | none | 2s fade, 1s widget ramp |
| Escape | quits from title | no-op on title |
| Icons/tooltips | none | Friends, Language, Accessibility |

The current title is effectively a pre-Beta-1.8 dirt menu with a 1.21-style
button column. It cannot be fixed by making the text bigger; the backdrop,
geometry, sprite state, and input model all need to change together.

`docs/PHASE14.md` currently describes the title as “laid out the way the game’s
menu is”. That statement should be corrected when the title is implemented:
it is laid out like an older menu, not like 26.3.

## 6. What +MC should actually ship

There is one mode, and no fallback art. The client reads the user's own client
jar/cache through the prepared asset cache and draws only what it finds there:

- `textures/gui/title/minecraft.png` and `edition.png`;
- `textures/gui/title/background/panorama_0..5.png`;
- `textures/gui/sprites/widget/button*.png`;
- the GUI font and the Language/Accessibility/Friends icon sprites.

This gives the exact 26.3 look without committing or redistributing Mojang
assets. `docs/NATIVE-CLIENT.md` already defines this policy: the cache is built
locally from the player's legal copy.

If the cache is absent, incomplete or fails hash validation, the client does not
draw a substitute menu and does not invent substitute art: the loader names the
missing or mismatched file, tells the player to run `plusmc-client
--prepare-assets` against their own install, and the run exits non-zero. A
generated lookalike would carry exactly the risk the local-cache policy exists to
avoid, so there is no Mode B. The menu is unavailable, not approximated.

Do not commit the downloaded reference textures or the wiki screenshot. They
live under `build-buffy/` only for measurement; that directory is not a shipped
asset source.

### Feature mapping

A vanilla silhouette is not a licence to pretend features exist.

| Vanilla control | +MC choice |
|---|---|
| Singleplayer | Keep the button and show the honest “world renderer not wired yet” state until it works. |
| Multiplayer | Keep; this is the real server list. |
| Minecraft Realms | Either render it disabled with a tooltip (“Realms is not available in +MC”) or replace the third row with a real +MC action and accept a deliberate deviation. Do not make it look clickable and then do nothing. |
| Friends | Same: disabled/tooltip or omit. Do not fake a friends service. |
| Language | Keep the icon; a one-language screen is still better than a dead icon. |
| Accessibility | Keep the icon; expose GUI scale, splash visibility, and reduced motion at minimum. |
| Options... | Keep the split row; a small options screen can follow. |
| Quit Game | Keep; this must remain functional. |
| Copyright | Use +MC's own credits text; keep it clickable and underlined on hover/focus. |

If the goal is a screenshot that matches 26.3 as closely as possible, the
disabled Realms and Friends buttons are the honest way to keep the silhouette.
If the goal is a usable client first, remove the unavailable entries and keep
the same grey widget system. The former is a visual-parity milestone; the
latter is a product milestone.

## 7. Implementation order and acceptance

Do these in order; each step is independently testable.

1. **Fix GUI scale.** Replace the 360/180 formula with the 320/240 auto rule,
   use logical pixels for all geometry, and remove the 4 cap. Add a manual
   scale override later.
2. **Make the title geometry exact.** Three main buttons, icon row, split
   Options/Quit, logo/subtitle footprints, splash pivot, footer. Keep the
   existing input model underneath.
3. **Replace the button renderer.** Nine-slice normal/highlight/disabled,
   measured colours, white highlighted border, text margin and shadow.
4. **Replace the font metrics.** Proportional advances, 9px line, 1px shadow;
   keep the fixed 5×7 table as a glyph source if needed.
5. **Draw the real six-face panorama.** Frozen pose at `--menu-smoke`'s t=0,
   slow pan in interactive mode, no dirt and no full-screen dim. It comes from
   the player's cache; there is no generated panorama.
6. **Add the matching interaction.** No Escape-quit on title, keyboard focus
   order follows the visual order, tooltips on icons, button click sound,
   2s fade.
7. **Only then build the other screens.** Use the same background, widget,
   font, and spacing rules; do not invent a second visual language for
   Multiplayer/Options.

Acceptance checks for the first slice:

- 854×480 uses scale 2; 427×240 logical; first button top 216 px, icon row 360,
  Options 408.
- 1120×760 uses scale 3; a 320×240 window still fits without clipping.
- Three 200×20 main buttons, three 20×20 icons, two 98×20 bottom buttons.
- Logo 256×44 at y=30; edition 128×14 at y=67; splash at the correct pivot and
  angle.
- Hover/focus is the grey highlighted sprite, not blue.
- The title does not quit on Escape; Quit Game still does.
- `--menu-smoke` is byte-identical across runs at a frozen time.
- `--menu-screen select-world|multiplayer` renders the 4.1 geometry at scale 1
  and scale 2, again byte-identical across runs.
- 600 frames of the title at 960×540 take 10.9–11.4 s from a warm start on the
  development iMac, and 3600 frames average 16.76 ms each (≈60 fps against the
  display's refresh) for ≈6.7 ms of CPU a frame. The frame loop paces on
  absolute 16.2 ms deadlines so a present lands inside its own refresh instead
  of slipping to the next one.
- With no assets present a menu run exits non-zero, names the missing file and
  writes no image; it never draws generated art.

## 8. Sources

- [Title Screen — Minecraft Wiki](https://minecraft.wiki/w/Title_Screen)
- [Panorama — Minecraft Wiki](https://minecraft.wiki/w/Panorama)
- [Options — Minecraft Wiki](https://minecraft.wiki/w/Options) (GUI scale
  formula and scale availability)
- [Tutorial: Menu screen (Java Edition)](https://minecraft.wiki/w/Tutorial:Menu_screen_(Java_Edition))
- [Minecraft Java Edition 26.2 release notes](https://www.minecraft.net/en-us/article/minecraft-java-edition-26-2)
  (Friends button; UI changes)
- [Minecraft Java Edition 26.3 release notes](https://www.minecraft.net/en-us/article/minecraft-java-edition-26-3)
  (Dappled Forest panorama; 320×240 minimum window)
- [1.21.11 `TitleScreen.java` source mirror](https://github.com/H1lkaaaGD/Minecraft_1.21.11_Source/blob/main/net/minecraft/client/gui/screens/TitleScreen.java)
  (pre-Friends geometry and fade)
- [1.21.11 `LogoRenderer.java`](https://github.com/H1lkaaaGD/Minecraft_1.21.11_Source/blob/main/net/minecraft/client/gui/components/LogoRenderer.java)
- [1.21.11 `SplashRenderer.java`](https://github.com/H1lkaaaGD/Minecraft_1.21.11_Source/blob/main/net/minecraft/client/gui/components/SplashRenderer.java)
- [1.21.11 `PanoramaRenderer.java`](https://github.com/H1lkaaaGD/Minecraft_1.21.11_Source/blob/main/net/minecraft/client/renderer/PanoramaRenderer.java)
- [1.21.11 `Window.java`](https://github.com/H1lkaaaGD/Minecraft_1.21.11_Source/blob/main/com/mojang/blaze3d/platform/Window.java)
  (auto GUI scale calculation)
- [1.21.11 `AbstractButton.java`](https://github.com/H1lkaaaGD/Minecraft_1.21.11_Source/blob/main/net/minecraft/client/gui/components/AbstractButton.java)
  (button sprites and focus state)
- [1.21.11 `Screen.java`](https://github.com/H1lkaaaGD/Minecraft_1.21.11_Source/blob/main/net/minecraft/client/gui/screens/Screen.java)
  (menu background and blur)
- [26.3 source browser](https://mc-packet-reference.netlify.app/26.x/source/)
  (26.3 decompiled source index; unavailable intermittently during this pass)
- [Minecraft 26.3 GUI button sprite metadata](https://mcasset.cloud/1.21.11/assets/minecraft/textures/gui/sprites/widget/button.png.mcmeta)
  (200×20, nine-slice border 3)
- [Tutorial: Making custom panoramas](https://minecraft.wiki/w/Tutorial:Making_custom_panoramas)
  (six-face order, FOV 90 capture)
