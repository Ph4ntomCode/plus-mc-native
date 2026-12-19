// SPDX-License-Identifier: GPL-3.0-only
// Adapted from Polyfrost OneClient 2.14.1. See NOTICE.md for provenance.
mod home;
mod lobby;
mod mods;
mod native;
#[cfg(target_os = "macos")]
mod popup;
mod update;
use freya::{
    animation::*,
    elements::image::{AspectRatio, ImageCover, ImageHandle, SamplingMode, image},
    prelude::*,
};
use lobby::{Action, Snapshot};
use native::{Profile, Target};
use std::time::Duration;
use tokio::sync::mpsc::{UnboundedSender, unbounded_channel};
const BRAND: Color = Color::from_rgb(43, 75, 255);
const PAGE: Color = Color::from_rgb(17, 23, 28);
const TEXT: Color = Color::from_rgb(213, 219, 255);
const NAVBAR_HEIGHT: f32 = 80.;
#[derive(Clone, Copy, PartialEq)]
enum Page {
    Home,
    Versions,
    Browse,
    Wardrobe,
    Lobby,
    Profile,
    Updates,
}
#[derive(Clone, Copy, PartialEq)]
struct App {
    page: State<Page>,
    name: State<String>,
    night: State<bool>,
    online: State<Option<Profile>>,
    busy: State<bool>,
    status: State<String>,
    signing_in: State<bool>,
    popup: State<bool>,
    challenge: State<Option<native::Challenge>>,
    expired: State<bool>,
    client_id: State<String>,
    id_draft: State<String>,
    editing_id: State<bool>,
    generation: State<u64>,
    connection: State<Option<UnboundedSender<Action>>>,
    lobby: State<Option<Snapshot>>,
    cancel: State<Option<tokio::task::AbortHandle>>,
    player: State<String>,
    message: State<String>,
    draft: State<String>,
    checking: State<bool>,
    mods: State<mods::Store>,
    confirm: State<Option<mods::Action>>,
    approval_signers: State<Vec<String>>,
    key_draft: State<String>,
}
impl App {
    fn go(mut self, page: Page) {
        if *self.page.peek() == page {
            return;
        }
        self.page.set_if_modified(page);
        if !(self.signing_in)() {
            self.status.set(String::new())
        }
        if page == Page::Browse {
            self.reload_mods(None);
        }
        if page == Page::Wardrobe {
            self.send(Action::Outfits)
        }
    }
    fn identity(self) -> String {
        if (self.signing_in)() {
            return "Finish sign-in in Profile".into();
        }
        if (self.expired)() {
            return "Session expired · Open Profile".into();
        }
        match self.online.read().as_ref() {
            Some(p) => format!("{}  ·  Online", p.name),
            None => format!("{}  ·  Offline", self.name.read().as_str()),
        }
    }
    fn check_expiry(mut self) -> bool {
        if self.online.peek().as_ref().is_some_and(|p| !p.valid()) {
            self.disconnect();
            self.online.set(None);
            self.expired.set(true);
            self.status
                .set("Session expired. Open Profile to sign in again or play offline.".into());
        }
        *self.expired.peek()
    }
    fn can_launch(self) -> bool {
        !(self.busy)() && !(self.signing_in)()
    }
    fn launch(mut self, target: Target) {
        if !self.can_launch() {
            return;
        }
        if self.check_expiry() {
            self.go(Page::Profile);
            return;
        }
        self.busy.set(true);
        self.status.set(String::new());
        let profile = self.online.peek().clone();
        let name = self.name.peek().clone();
        let id = Platform::window_id();
        Platform::get().with_window(id, |window| window.set_visible(false));
        spawn(async move {
            let result = native::run(target, name, profile).await;
            Platform::get().with_window(id, |window| {
                window.set_visible(true);
                window.focus_window()
            });
            self.busy.set(false);
            if let Err(e) = result {
                self.status.set(e)
            }
        });
    }
    fn save(mut self, name: String, night: bool) {
        match native::save(&name, night) {
            Ok(()) => {
                self.name.set(name);
                self.night.set(night);
                self.status.set("Saved".into());
            }
            Err(e) => self.status.set(e),
        }
    }
    fn save_id(mut self) {
        let draft = self.id_draft.peek().clone();
        match native::save_id(&draft) {
            Ok(id) => {
                self.status.set(
                    if id.is_empty() {
                        "Application ID removed"
                    } else {
                        "Application ID saved"
                    }
                    .into(),
                );
                self.id_draft.set(id.clone());
                self.client_id.set(id);
                self.editing_id.set(false);
            }
            Err(e) => self.status.set(e),
        }
    }
    fn sign_in(mut self, popup: bool) {
        if !self.can_launch() || self.online.peek().is_some() {
            return;
        }
        let id = native::managed_id().unwrap_or_else(|| self.client_id.peek().clone());
        if id.is_empty() {
            self.editing_id.set(true);
            return;
        }
        let id = match native::application_id(&id) {
            Ok(id) => id,
            Err(e) => {
                self.status.set(e);
                return;
            }
        };
        self.signing_in.set(true);
        self.popup.set(popup);
        self.status.set(String::new());
        let generation = (self.generation)();
        let (tx, mut rx) = unbounded_channel();
        spawn(async move {
            if (self.generation)() != generation {
                return;
            }
            #[cfg(target_os = "macos")]
            let grant = if popup {
                match popup::authorize(&id).await {
                    _ if (self.generation)() != generation => return,
                    Ok(grant) => Some(grant),
                    Err(e) => {
                        self.signing_in.set(false);
                        self.status.set(e);
                        return;
                    }
                }
            } else {
                None
            };
            #[cfg(not(target_os = "macos"))]
            let grant = None;
            let worker = tokio::task::spawn_blocking(move || native::login(id, tx, grant));
            loop {
                tokio::select! {
                    msg = rx.recv() => {
                        if (self.generation)() != generation { return; }
                        let Some(challenge) = msg else { break; };
                        self.challenge.set(Some(challenge));
                    },
                    _=tokio::time::sleep(Duration::from_millis(300))=>if (self.generation)()!=generation{return}
                }
            }
            let result = worker.await;
            if (self.generation)() != generation {
                return;
            }
            self.signing_in.set(false);
            self.challenge.set(None);
            match result {
                Ok(Ok(p)) => {
                    self.expired.set(false);
                    self.status.set(format!("Signed in as {}", p.name));
                    self.online.set(Some(p));
                }
                Ok(Err(e)) => self.status.set(e),
                Err(_) => self.status.set("Sign-in stopped".into()),
            }
        });
    }
    fn disconnect(mut self) {
        #[cfg(target_os = "macos")]
        if (self.signing_in)() && (self.popup)() {
            unsafe { popup::popup_cancel() };
        }
        let next = (self.generation)() + 1;
        self.generation.set(next);
        if let Some(handle) = self.cancel.write().take() {
            handle.abort()
        }
        self.connection.set(None);
        self.lobby.set(None);
        self.message.set(String::new());
        self.player.set(String::new());
        self.status.set(String::new());
        self.signing_in.set(false);
        self.challenge.set(None);
    }
    fn send(mut self, a: Action) {
        if let Some(tx) = self.connection.peek().as_ref() {
            if tx.send(a).is_err() {
                self.status.set("Lobby disconnected".into());
            }
        }
    }
    fn connect(mut self) {
        if self.check_expiry() || self.connection.read().is_some() {
            return;
        }
        let Some(p) = self.online.peek().clone() else {
            return;
        };
        let generation = (self.generation)();
        let (tx, rx) = unbounded_channel();
        let (out, mut events) = unbounded_channel();
        self.connection.set(Some(tx));
        self.status.set("Connecting to Poly+…".into());
        let worker = tokio::spawn(lobby::connect(p, rx, out));
        self.cancel.set(Some(worker.abort_handle()));
        if (self.page)() == Page::Wardrobe {
            self.send(Action::Outfits)
        }
        spawn(async move {
            while let Some(event) = events.recv().await {
                if (self.generation)() != generation {
                    return;
                }
                match event {
                    lobby::Event::Data(state) => {
                        self.lobby.set(Some(state));
                        self.status.set(String::new())
                    }
                    lobby::Event::Notice(text) => self.status.set(text),
                }
            }
            let result = worker.await;
            if (self.generation)() != generation {
                return;
            }
            self.disconnect();
            if let Ok(Err(e)) = result {
                self.status.set(e)
            } else {
                self.status.set("Disconnected".into())
            }
        });
    }
    fn check(mut self) {
        if (self.checking)() {
            return;
        }
        self.checking.set(true);
        self.status
            .set("Checking for a signed PlusMC release…".into());
        spawn(async move {
            let result = update::check().await;
            self.checking.set(false);
            self.status.set(result.unwrap_or_else(|e| e));
        });
    }
}
fn line(text: impl Into<String>, size: f32) -> impl IntoElement {
    label().text(text.into()).color(TEXT).font_size(size)
}
fn row() -> freya::elements::rect::Rect {
    rect()
        .horizontal()
        .spacing(10.)
        .cross_align(Alignment::Center)
}
fn fill() -> freya::elements::rect::Rect {
    rect().width(Size::fill()).height(Size::fill())
}
fn absolute() -> Position {
    Position::new_absolute().top(0.).left(0.)
}
fn art(handle: ImageHandle) -> impl IntoElement {
    image(handle)
        .width(Size::fill())
        .height(Size::fill())
        .aspect_ratio(AspectRatio::Max)
        .image_cover(ImageCover::Center)
        .sampling_mode(SamplingMode::Nearest)
}
#[derive(PartialEq)]
struct Button {
    text: String,
    primary: bool,
    active: bool,
    nav: bool,
    enabled: bool,
    icon: Option<&'static [u8]>,
    press: EventHandler<Event<PressEventData>>,
}
fn button(text: impl Into<String>, mut action: impl FnMut() + 'static) -> Button {
    Button {
        text: text.into(),
        primary: false,
        active: false,
        nav: false,
        enabled: true,
        icon: None,
        press: EventHandler::new(move |e: Event<PressEventData>| {
            e.prevent_default();
            action()
        }),
    }
}
impl Button {
    fn primary(mut self) -> Self {
        self.primary = true;
        self
    }
    fn enabled(mut self, v: bool) -> Self {
        self.enabled = v;
        self
    }
    fn icon(mut self, v: &'static [u8]) -> Self {
        self.icon = Some(v);
        self
    }
    fn nav(mut self, v: bool) -> Self {
        self.nav = true;
        self.active = v;
        self
    }
}
impl Component for Button {
    fn render(&self) -> impl IntoElement {
        let mut hovering = use_state(|| false);
        let mut pressing = use_state(|| false);
        let id = use_a11y();
        let focus = use_focus(id);
        let focused = focus().is_focused();
        let bg = if self.primary {
            if pressing() {
                Color::from_rgb(56, 86, 255)
            } else if hovering() {
                Color::from_rgb(37, 65, 222)
            } else {
                BRAND
            }
        } else if self.active || pressing() {
            Color::from_argb(48, 255, 255, 255)
        } else if hovering() || focused {
            Color::from_argb(32, 255, 255, 255)
        } else if self.nav {
            Color::TRANSPARENT
        } else {
            Color::from_argb(180, 35, 43, 54)
        };
        let mut el = rect()
            .horizontal()
            .center()
            .background(bg)
            .corner_radius(if self.nav { 10. } else { 8. })
            .a11y_id(id)
            .a11y_focusable(self.enabled)
            .a11y_role(AccessibilityRole::Button)
            .a11y_alt(self.text.clone());
        if self.nav {
            el = el
                .height(Size::px(36.))
                .width(Size::px(if self.icon.is_some() {
                    36.
                } else {
                    self.text.len() as f32 * 10. + 34.
                }));
        } else {
            el = el.padding(Gaps::new_symmetric(
                8.,
                if self.primary { 24. } else { 14. },
            ));
        }
        if self.active || focused {
            el = el.border(
                Border::new()
                    .fill(Color::from_argb(
                        if focused { 220 } else { 45 },
                        255,
                        255,
                        255,
                    ))
                    .width(1.)
                    .alignment(BorderAlignment::Inner),
            )
        }
        if self.enabled {
            el = el
                .on_pointer_down(move |_| pressing.set(true))
                .on_global_pointer_up(move |_| pressing.set(false))
                .on_pointer_over(move |_| hovering.set(true))
                .on_pointer_out(move |_| {
                    hovering.set(false);
                    pressing.set(false)
                })
                .cursor(CursorIcon::Pointer)
                .on_press(self.press.clone())
        } else {
            el = el.opacity(0.5)
        }
        if let Some(svg) = self.icon {
            el.child(
                SvgViewer::new(svg)
                    .width(Size::px(22.))
                    .height(Size::px(22.)),
            )
        } else {
            el.child(
                label()
                    .text(self.text.clone())
                    .font_size(if self.nav || self.primary { 16. } else { 15. })
                    .font_weight(FontWeight::from(450))
                    .color(if self.nav && !self.active && !hovering() {
                        Color::from_argb(205, 255, 255, 255)
                    } else {
                        Color::WHITE
                    }),
            )
        }
    }
}
fn navbar(app: App, fox: ImageHandle) -> impl IntoElement {
    let intro = use_animation(|conf| {
        conf.on_creation(OnCreation::Run);
        AnimNum::new(0., 1.)
            .time(460)
            .ease(Ease::Out)
            .function(Function::Cubic)
    });
    let eased = intro.get().value();
    let size = Platform::get().current_window().root_size;
    let compact = size.read().width <= 1100.;
    let current = (app.page)();
    let mut left = row()
        .width(if compact {
            Size::auto()
        } else {
            Size::flex(1.)
        })
        .spacing(14.)
        .child(
            image(fox)
                .width(Size::px(40.))
                .height(Size::px(40.))
                .sampling_mode(SamplingMode::Nearest),
        );
    if !compact {
        left = left.child(
            label()
                .text("PlusMC")
                .font_weight(FontWeight::BOLD)
                .font_size(28.)
                .color(Color::WHITE),
        )
    }
    let center = row().spacing(4.).children(
        [
            ("Home", Page::Home),
            ("Versions", Page::Versions),
            ("Browse", Page::Browse),
            ("Wardrobe", Page::Wardrobe),
        ]
        .into_iter()
        .map(move |(title, target)| {
            button(title, move || app.go(target))
                .nav(current == target)
                .into_element()
        }),
    );
    let right = row()
        .width(Size::flex(1.))
        .main_align(Alignment::End)
        .spacing(8.)
        .child(
            button("Lobby", move || app.go(Page::Lobby))
                .nav(current == Page::Lobby)
                .icon(include_bytes!("../assets/social.svg")),
        )
        .child(
            button("Updates", move || app.go(Page::Updates))
                .nav(current == Page::Updates)
                .icon(include_bytes!("../assets/bell.svg")),
        )
        .child(
            button("Profile", move || app.go(Page::Profile))
                .nav(current == Page::Profile)
                .icon(include_bytes!("../assets/profile.svg")),
        );
    row()
        .position(absolute())
        .layer(Layer::OverlayLevel(2))
        .height(Size::px(NAVBAR_HEIGHT))
        .width(Size::fill())
        .content(Content::Flex)
        .padding(Gaps::new_symmetric(0., 40.))
        .offset_y((eased - 1.) * NAVBAR_HEIGHT)
        .opacity(eased)
        .spacing(if compact { 32. } else { 0. })
        .child(left)
        .child(center)
        .child(right)
}
fn app() -> impl IntoElement {
    let (name, night, client_id) = use_hook(native::preferences);
    let mut app = App {
        page: use_state(|| Page::Home),
        draft: use_state(|| name.clone()),
        name: use_state(|| name),
        night: use_state(|| night),
        online: use_state(|| None),
        busy: use_state(|| false),
        status: use_state(String::new),
        signing_in: use_state(|| false),
        popup: use_state(|| false),
        challenge: use_state(|| None),
        expired: use_state(|| false),
        id_draft: use_state(|| client_id.clone()),
        client_id: use_state(|| client_id),
        editing_id: use_state(|| false),
        generation: use_state(|| 0),
        connection: use_state(|| None),
        lobby: use_state(|| None),
        cancel: use_state(|| None),
        player: use_state(String::new),
        message: use_state(String::new),
        checking: use_state(|| false),
        mods: use_state(mods::Store::default),
        confirm: use_state(|| None),
        approval_signers: use_state(Vec::new),
        key_draft: use_state(String::new),
    };
    use_hook(move || {
        spawn(async move {
            loop {
                tokio::time::sleep(Duration::from_secs(5)).await;
                app.check_expiry();
            }
        });
    });
    #[cfg(debug_assertions)]
    use_hook(move || {
        if let Some(dir) = std::env::var_os("PLUSMC_SCREENSHOT_DIR") {
            spawn(async move {
                let dir = std::path::PathBuf::from(dir);
                for (page, name) in [
                    (Page::Home, "home"),
                    (Page::Versions, "versions"),
                    (Page::Browse, "browse"),
                    (Page::Wardrobe, "wardrobe"),
                    (Page::Lobby, "lobby"),
                    (Page::Profile, "profile"),
                    (Page::Updates, "updates"),
                    (Page::Home, "alternate"),
                ] {
                    if name == "alternate" {
                        let night = !*app.night.peek();
                        app.night.set(night);
                    }
                    app.go(page);
                    tokio::time::sleep(Duration::from_millis(1400)).await;
                    let snapshot = Platform::get()
                        .current_window()
                        .post_render_callback(|surface| surface.image_snapshot())
                        .await
                        .unwrap();
                    let png = snapshot
                        .encode(None, skia_safe::EncodedImageFormat::PNG, 100)
                        .unwrap();
                    std::fs::write(dir.join(format!("{name}.png")), png.as_bytes()).unwrap();
                }
                if std::env::var_os("PLUSMC_SMOKE_CLIENT").is_some() {
                    for target in [Target::Title, Target::Multiplayer] {
                        app.launch(target);
                        while *app.busy.peek() {
                            tokio::time::sleep(Duration::from_millis(100)).await;
                        }
                        assert!(
                            app.status.peek().is_empty(),
                            "{}",
                            app.status.peek().as_str()
                        );
                    }
                    std::fs::write(
                        dir.join("handoff.txt"),
                        "Title and Multiplayer exited successfully\n",
                    )
                    .unwrap();
                }
                Platform::get().close_window(Platform::window_id());
            });
        }
    });
    let fox = use_hook(|| native::art(None));
    let day = use_hook(|| native::art(Some(false)));
    let night = use_hook(|| native::art(Some(true)));
    let dim_day = use_hook(|| native::dim_art(false));
    let dim_night = use_hook(|| native::dim_art(true));
    let page = (app.page)();
    let home = matches!(page, Page::Home | Page::Versions);
    let scene = if !home {
        if (app.night)() { dim_night } else { dim_day }
    } else if (app.night)() {
        night.clone()
    } else {
        day.clone()
    };
    let bar = navbar(app, fox);
    let mut root = fill()
        .background(PAGE)
        .overflow(Overflow::Clip)
        .on_global_key_down(move |e: Event<KeyboardEventData>| match e.key {
            Key::Named(NamedKey::Escape | NamedKey::PageUp) if page != Page::Home => {
                app.go(Page::Home)
            }
            Key::Named(NamedKey::PageDown) if page == Page::Home => app.go(Page::Versions),
            _ => {}
        })
        .child(fill().position(absolute()).child(art(scene.clone())));
    if home {
        root = root.child(home::Stack { app, scene })
    } else {
        root = root.child(home::panel(app, day, night))
    }
    root = root.child(bar);
    let status = app.status.read().clone();
    if !status.is_empty() {
        root = root.child(
            row()
                .position(Position::new_absolute().bottom(10.).left(48.))
                .layer(Layer::OverlayLevel(3))
                .background(PAGE)
                .padding(10.)
                .corner_radius(8.)
                .child(line(status, 14.))
                .child(button("Dismiss", move || app.status.set(String::new()))),
        )
    }
    root
}
fn main() {
    let rt = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(2)
        .enable_all()
        .build()
        .unwrap();
    let _guard = rt.enter();
    launch(
        LaunchConfig::new()
            .with_font(
                "Poppins",
                include_bytes!("../assets/Poppins-Medium.ttf").as_slice(),
            )
            .with_font(
                "Poppins",
                include_bytes!("../assets/Poppins-SemiBold.ttf").as_slice(),
            )
            .with_font(
                "Poppins",
                include_bytes!("../assets/Poppins-Bold.ttf").as_slice(),
            )
            .with_default_font("Poppins")
            .with_window(
                WindowConfig::new(app)
                    .with_title("PlusMC")
                    .with_size(1200., 760.)
                    .with_min_size(900., 640.)
                    .with_renderer(RendererPreference::Software),
            ),
    );
    rt.shutdown_background();
}
