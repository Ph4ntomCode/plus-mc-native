// SPDX-License-Identifier: GPL-3.0-only
// OneClient 2.14.1 index.rs, active_cluster_panel.rs and recents_row.rs,
// adapted to a single installed native client and the PlusMC profile store.
use super::*;
use std::time::Instant;
// Closed-form critically damped motion keeps velocity continuous on reversal.
#[derive(Clone, Copy, PartialEq)]
struct Motion {
    position: f32,
    velocity: f32,
}
impl Motion {
    fn step(&mut self, target: f32, dt: f32, speed: f32) -> bool {
        let offset = self.position - target;
        let slope = self.velocity + speed * offset;
        let decay = (-speed * dt).exp();
        self.position = target + (offset + slope * dt) * decay;
        self.velocity = (self.velocity - slope * speed * dt) * decay;
        let done = (self.position - target).abs() < 0.0003 && self.velocity.abs() < 0.005;
        if done {
            self.position = target;
            self.velocity = 0.;
        }
        done
    }
}
#[derive(Clone, Copy, PartialEq)]
struct Drag {
    open: bool,
    distance: f32,
    last: Instant,
}
impl Drag {
    fn current(self, open: bool, now: Instant) -> bool {
        self.open == open && now.duration_since(self.last) < Duration::from_millis(100)
    }
    fn preview(self) -> f32 {
        if self.open {
            1. - self.distance * 0.22
        } else {
            self.distance * 0.22
        }
    }
}
fn scroll_distance(previous: f32, open: bool, delta: f32, h: f32, line: bool) -> f32 {
    let toward = if open { delta } else { -delta };
    if line {
        return if toward > 0. { 1. } else { 0. };
    }
    (previous + toward / (h * 0.12).clamp(64., 110.)).clamp(0., 1.)
}
const CARD_MS: u64 = 460;
const STAGGER_MS: u64 = 85;
fn stagger_eased(progress: f32, index: usize) -> f32 {
    let elapsed = progress * (CARD_MS + STAGGER_MS) as f32;
    let start = index as f32 * STAGGER_MS as f32;
    let local = ((elapsed - start) / CARD_MS as f32).clamp(0., 1.);
    1. - (1. - local).powi(3)
}
#[derive(PartialEq)]
pub struct Stack {
    pub app: App,
    pub scene: ImageHandle,
}
impl Component for Stack {
    fn render(&self) -> impl IntoElement {
        let app = self.app;
        let open = (app.page)() == Page::Versions;
        let mut motion = use_state(|| Motion {
            position: if open { 1. } else { 0. },
            velocity: 0.,
        });
        let mut drag = use_state(|| None::<Drag>);
        let mut driving = use_state(|| false);
        let ticker = use_hook(RenderingTicker::get);
        let previewing = drag.read().is_some();
        use_side_effect_with_deps(&(open, previewing), move |_| {
            if *driving.peek() {
                return;
            }
            driving.set(true);
            let ticker = ticker.clone();
            spawn(async move {
                let mut last = Instant::now();
                loop {
                    Platform::get().current_window().request_redraw();
                    ticker.tick().await;
                    let now = Instant::now();
                    let dt = now.duration_since(last).as_secs_f32();
                    last = now;
                    let open = *app.page.peek() == Page::Versions;
                    let preview = drag.peek().filter(|d| d.current(open, now));
                    if preview.is_none() {
                        drag.set_if_modified(None);
                    }
                    let target = preview.map_or(if open { 1. } else { 0. }, Drag::preview);
                    let mut next = *motion.peek();
                    let done = next.step(target, dt, if preview.is_some() { 44. } else { 18. });
                    motion.set_if_modified(next);
                    if done && preview.is_none() {
                        driving.set(false);
                        break;
                    }
                }
            });
        });
        let size = Platform::get().current_window().root_size;
        let h = size.read().height;
        let y = motion.read().position;
        fill()
            .overflow(Overflow::Clip)
            .on_wheel(move |e: Event<WheelEventData>| {
                if matches!(e.phase, TouchPhase::Cancelled | TouchPhase::Started) {
                    drag.set_if_modified(None);
                    if e.phase == TouchPhase::Cancelled {
                        return;
                    }
                }
                if e.delta_y.abs() > e.delta_x.abs() {
                    let now = Instant::now();
                    let open = *app.page.peek() == Page::Versions;
                    let previous = drag
                        .peek()
                        .filter(|d| d.current(open, now))
                        .map_or(0., |d| d.distance);
                    let distance = scroll_distance(
                        previous,
                        open,
                        e.delta_y as f32,
                        h,
                        e.source == WheelSource::Line,
                    );
                    if distance >= 1. {
                        drag.set_if_modified(None);
                        app.go(if open { Page::Home } else { Page::Versions });
                    } else {
                        drag.set_if_modified((distance > 0.).then_some(Drag {
                            open,
                            distance,
                            last: now,
                        }));
                    }
                }
                if e.phase == TouchPhase::Ended {
                    drag.set_if_modified(None);
                }
            })
            .child(
                rect()
                    .width(Size::fill())
                    .height(Size::percent(200.))
                    .offset_y(-y * h)
                    .child(
                        rect()
                            .width(Size::fill())
                            .height(Size::percent(50.))
                            .overflow(Overflow::Clip)
                            .content(Content::Flex)
                            .padding(48.)
                            .child(
                                rect()
                                    .width(Size::fill())
                                    .height(Size::flex(1.))
                                    .main_align(Alignment::Center)
                                    .child(Hero(app)),
                            )
                            .child(Recents {
                                app,
                                scene: self.scene.clone(),
                            }),
                    )
                    .child(
                        rect()
                            .width(Size::fill())
                            .height(Size::percent(50.))
                            .background(Color::from_argb(225, 17, 23, 28))
                            .padding(Gaps::new(110., 48., 48., 48.))
                            .spacing(24.)
                            .child(heading("Versions"))
                            .child(
                                row()
                                    .child(tile(self.scene.clone(), "26.3", true, move || {
                                        app.go(Page::Home)
                                    }))
                                    .height(Size::px(208.)),
                            )
                            .child(line(
                                format!("PlusMC  ·  Protocol 777  /  {}", app.identity()),
                                16.,
                            ))
                            .child(
                                row()
                                    .child(
                                        button("Play", move || app.launch(Target::Title))
                                            .primary()
                                            .enabled(app.can_launch()),
                                    )
                                    .child(button("Check for updates", move || {
                                        app.go(Page::Updates)
                                    })),
                            ),
                    ),
            )
    }
}
#[derive(PartialEq)]
struct Hero(App);
impl Component for Hero {
    fn render(&self) -> impl IntoElement {
        let app = self.0;
        let intro = use_animation(|conf| {
            conf.on_creation(OnCreation::Run);
            AnimNum::new(0., 1.)
                .time(440)
                .ease(Ease::Out)
                .function(Function::Cubic)
        });
        let p = intro.get().value();
        let enabled = app.can_launch();
        let count = app
            .lobby
            .read()
            .as_ref()
            .map(|s| s.members.len())
            .unwrap_or(0);
        rect()
            .vertical()
            .width(Size::fill())
            .main_align(Alignment::Center)
            .cross_align(Alignment::Start)
            .offset_x((p - 1.) * 48.)
            .opacity(p)
            .child(
                label()
                    .text("26.3")
                    .width(Size::fill())
                    .max_lines(1)
                    .font_size(56.)
                    .line_height(1.1)
                    .font_weight(FontWeight::BOLD)
                    .color(Color::WHITE),
            )
            .child(
                label()
                    .text(format!("PlusMC  ·  Native client  /  {}", app.identity()))
                    .font_size(16.)
                    .font_weight(FontWeight::SEMI_BOLD)
                    .color(Color::from_argb(226, 255, 255, 255)),
            )
            .child(
                row()
                    .spacing(8.)
                    .margin(Gaps::new(8., 0., 0., 0.))
                    .child(
                        button(if (app.busy)() { "Running" } else { "Play" }, move || {
                            app.launch(Target::Title)
                        })
                        .primary()
                        .enabled(enabled),
                    )
                    .child(
                        button("Settings", move || app.go(Page::Profile))
                            .icon(include_bytes!("../assets/settings.svg")),
                    ),
            )
            .child(
                row()
                    .margin(Gaps::new(12., 0., 0., 0.))
                    .child(button(
                        if count > 0 {
                            format!("Lobby  ·  {count}")
                        } else {
                            "Lobby".into()
                        },
                        move || app.go(Page::Lobby),
                    ))
                    .child(
                        button("Multiplayer", move || app.launch(Target::Multiplayer))
                            .enabled(enabled),
                    ),
            )
    }
}
fn tile(
    scene: ImageHandle,
    title: &'static str,
    selected: bool,
    mut click: impl FnMut() + 'static,
) -> impl IntoElement {
    rect()
        .width(Size::px(360.))
        .height(Size::px(208.))
        .corner_radius(12.)
        .overflow(Overflow::Clip)
        .border(
            Border::new()
                .width(2.)
                .fill(if selected {
                    BRAND
                } else {
                    Color::from_argb(50, 255, 255, 255)
                })
                .alignment(BorderAlignment::Outer),
        )
        .a11y_focusable(true)
        .a11y_role(AccessibilityRole::Button)
        .a11y_alt(title)
        .cursor(CursorIcon::Pointer)
        .on_press(move |_| click())
        .child(fill().position(absolute()).child(art(scene)))
        .child(
            fill()
                .position(absolute())
                .layer(Layer::Relative(1))
                .padding(Gaps::new_symmetric(12., 24.))
                .main_align(Alignment::End)
                .background(
                    LinearGradient::new()
                        .angle(0.)
                        .stop((Color::TRANSPARENT, 24.519))
                        .stop((Color::from_argb(192, 17, 17, 21), 75.)),
                )
                .child(
                    label()
                        .text(title)
                        .font_weight(FontWeight::SEMI_BOLD)
                        .font_size(20.)
                        .color(Color::WHITE),
                ),
        )
}
#[derive(PartialEq)]
struct Recents {
    app: App,
    scene: ImageHandle,
}
impl Component for Recents {
    fn render(&self) -> impl IntoElement {
        let app = self.app;
        let intro = use_animation(|conf| {
            conf.on_creation(OnCreation::Run);
            AnimNum::new(0., 1.)
                .time(CARD_MS + STAGGER_MS)
                .function(Function::Linear)
        });
        let p = intro.get().value();
        let a = stagger_eased(p, 0);
        let b = stagger_eased(p, 1);
        row()
            .width(Size::fill())
            .height(Size::px(208.))
            .spacing(24.)
            .child(rect().offset_y((1. - a) * 48.).opacity(a).child(tile(
                self.scene.clone(),
                "26.3",
                true,
                move || app.go(Page::Versions),
            )))
            .child(
                rect()
                    .width(Size::px(96.))
                    .height(Size::fill())
                    .offset_y((1. - b) * 48.)
                    .opacity(b)
                    .corner_radius(12.)
                    .center()
                    .background(Color::from_argb(155, 17, 23, 28))
                    .border(
                        Border::new()
                            .width(1.)
                            .fill(Color::from_argb(50, 255, 255, 255)),
                    )
                    .a11y_role(AccessibilityRole::Button)
                    .a11y_focusable(true)
                    .cursor(CursorIcon::Pointer)
                    .on_press(move |_| app.go(Page::Versions))
                    .child(line("+", 32.))
                    .child(line("Versions", 14.)),
            )
    }
}
fn heading(text: &'static str) -> impl IntoElement {
    label()
        .text(text)
        .font_size(34.)
        .font_weight(FontWeight::BOLD)
        .color(Color::WHITE)
}
fn connect(app: App) -> Element {
    if app.online.read().is_none() {
        return rect()
            .spacing(16.)
            .child(line(
                "Sign in with your Java Edition profile to use Poly+.",
                16.,
            ))
            .child(button("Open profile", move || app.go(Page::Profile)).primary())
            .into_element();
    }
    if app.connection.read().is_some() {
        return button("Disconnect", move || app.disconnect()).into_element();
    }
    rect().spacing(16.).child(line("Poly+ verifies your Minecraft identity and shares your presence with its hosted service.",15.))
 .child(line("By connecting you accept Polyfrost’s terms and privacy policy for this session.",15.))
 .child(row().child(button("Terms",||{let _=open::that("https://polyfrost.org/legal/terms");})).child(button("Privacy",||{let _=open::that("https://polyfrost.org/legal/privacy");})).child(button("Accept and connect",move||app.connect()).primary())).into_element()
}
pub fn panel(mut app: App, day: ImageHandle, night: ImageHandle) -> impl IntoElement {
    let mut body = rect()
        .width(Size::fill())
        .spacing(18.)
        .cross_align(Alignment::Start);
    match (app.page)() {
        Page::Browse => {
            body = body.child(heading("Server mods")).child(mods::panel(app));
        }
        Page::Profile => {
            body = body.child(heading("Profile"));
            if let Some(profile) = app.online.read().as_ref() {
                body = body
                    .child(line(
                        format!("{}  ·  Online  ·  Java Edition", profile.name),
                        20.,
                    ))
                    .child(line("Your account stays signed in for this session.", 15.))
                    .child(
                        row()
                            .child(
                                button("Multiplayer", move || app.launch(Target::Multiplayer))
                                    .primary()
                                    .enabled(app.can_launch()),
                            )
                            .child(button("Sign out", move || {
                                app.disconnect();
                                app.online.set(None);
                            })),
                    );
            } else if (app.signing_in)() {
                if let Some(challenge) = app.challenge.read().clone() {
                    let native::Challenge { code, url } = challenge;
                    body = body
                        .child(line(format!("Enter this code at {url} to sign in."), 17.))
                        .child(
                            row()
                                .child(line(code.clone(), 28.))
                                .child(button("Copy code", move || {
                                    app.status.set(
                                        if Clipboard::set(code.clone()).is_ok() {
                                            "Code copied. Paste it only on the Microsoft page."
                                        } else {
                                            "Clipboard unavailable. Enter the code manually."
                                        }
                                        .into(),
                                    );
                                }))
                                .child(
                                    button("Open Microsoft", move || {
                                        if open::that(&url).is_err() {
                                            app.status.set(
                                                "Open the address above in your browser.".into(),
                                            );
                                        }
                                    })
                                    .primary(),
                                ),
                        )
                        .child(line("Waiting for Microsoft. Keep this code private.", 15.));
                } else if (app.popup)() {
                    body = body.child(line("Complete sign-in in the Microsoft window. PlusMC will verify your Java profile.", 16.));
                } else {
                    body = body.child(line("Requesting a Microsoft sign-in code…", 16.));
                }
                body = body.child(button("Cancel sign-in", move || app.disconnect()));
            } else {
                if (app.expired)() {
                    body = body.child(
                        row()
                            .child(line(
                                "Session expired. Sign in again or switch to offline play.",
                                16.,
                            ))
                            .child(button("Use offline mode", move || {
                                app.expired.set(false);
                                app.status.set(String::new());
                            })),
                    );
                }
                body = body.child(line("Microsoft sign-in  ·  Java Edition", 20.));
                let managed = native::managed_id().is_some();
                if !managed && ((app.editing_id)() || app.client_id.read().is_empty()) {
                    body = body.child(line("In Microsoft Entra, open App registrations → PlusMC → Overview. Copy the Application (client) ID.", 15.))
                        .child(line("Leave out your personal profile ID, password and client secret.", 14.))
                        .child(row().child(Input::new(app.id_draft).placeholder("Microsoft application (client) ID").width(Size::px(420.)))
                            .child(button("Save ID", move || app.save_id()).primary().enabled(!app.id_draft.read().trim().is_empty())));
                    if !app.client_id.read().is_empty() {
                        body = body.child(
                            row()
                                .child(button("Cancel", move || {
                                    let id = app.client_id.peek().clone();
                                    app.id_draft.set(id);
                                    app.editing_id.set(false);
                                }))
                                .child(button("Remove ID", move || {
                                    app.id_draft.set(String::new());
                                    app.save_id();
                                })),
                        );
                    }
                } else {
                    let mut actions = row().child(
                        button("Sign in with Microsoft", move || {
                            app.sign_in(cfg!(target_os = "macos"))
                        })
                        .primary(),
                    );
                    #[cfg(target_os = "macos")]
                    {
                        actions =
                            actions.child(button("Use device code", move || app.sign_in(false)));
                    }
                    if !managed {
                        actions = actions.child(button("Edit application ID", move || {
                            app.editing_id.set(true)
                        }));
                    }
                    body = body.child(actions).child(line(
                        "Microsoft handles sign-in. PlusMC will open your Java Edition profile automatically.",
                        15.,
                    ));
                }
                body = body.child(line("Offline player", 18.)).child(
                    row()
                        .child(
                            Input::new(app.draft)
                                .placeholder("Player name")
                                .width(Size::px(220.)),
                        )
                        .child(button("Save name", move || {
                            app.save(app.draft.peek().clone(), (app.night)())
                        })),
                );
            }
            body = body.child(line("Background", 20.)).child(
                row()
                    .spacing(24.)
                    .child(tile(day, "Autumn", !(app.night)(), move || {
                        let name = app.name.peek().clone();
                        app.save(name, false)
                    }))
                    .child(tile(night, "Twilight", (app.night)(), move || {
                        let name = app.name.peek().clone();
                        app.save(name, true)
                    })),
            );
        }
        Page::Updates => {
            body = body
                .child(heading("Updates"))
                .child(line(concat!("PlusMC  ", env!("CARGO_PKG_VERSION")), 20.))
                .child(line(
                    "Check for a signed PlusMC installer. Your game installation stays untouched.",
                    16.,
                ))
                .child(
                    button("Check for updates", move || app.check())
                        .primary()
                        .enabled(!(app.checking)()),
                );
        }
        Page::Wardrobe => {
            body=body.child(heading("Wardrobe")).child(line("Manage your Poly+ outfits. PlusMC does not render Polyfrost cosmetics in game.",16.)).child(connect(app));
            if let Some(s) = app.lobby.read().as_ref() {
                body = body.child(button("Refresh outfits", move || app.send(Action::Outfits)));
                for (id, name) in s.outfits.clone() {
                    body = body.child(
                        row()
                            .child(line(name, 16.))
                            .child(button("Apply on Poly+", move || {
                                app.send(Action::Apply(id))
                            })),
                    );
                }
            }
        }
        Page::Lobby => {
            body = body
                .child(heading("Lobby"))
                .child(
                    row()
                        .child(
                            button("Multiplayer", move || app.launch(Target::Multiplayer))
                                .primary()
                                .enabled(app.can_launch()),
                        )
                        .child(line("Open the in-game server list", 15.)),
                )
                .child(connect(app));
            if let Some(s) = app.lobby.read().as_ref() {
                let has_party = !s.members.is_empty();
                body = body.child(
                    row()
                        .child(button(
                            if has_party {
                                "Leave party"
                            } else {
                                "Create party"
                            },
                            move || {
                                app.send(if has_party {
                                    Action::Leave
                                } else {
                                    Action::Create
                                })
                            },
                        ))
                        .child(button("Refresh", move || app.send(Action::Refresh)))
                        .child(line(s.members.join(", "), 16.)),
                );
                for (id, name) in s.invites.clone() {
                    body = body.child(
                        row()
                            .child(line(format!("Invite from {name}"), 16.))
                            .child(button("Accept", move || app.send(Action::Accept(id))))
                            .child(button("Decline", move || app.send(Action::Decline(id)))),
                    );
                }
                body = body
                    .child(
                        row()
                            .child(
                                Input::new(app.player)
                                    .width(Size::px(220.))
                                    .placeholder("Player name"),
                            )
                            .child(
                                button("Invite", move || {
                                    app.send(Action::Invite(app.player.peek().clone()))
                                })
                                .enabled(s.can_invite),
                            )
                            .child(button("Add friend", move || {
                                app.send(Action::Friend(app.player.peek().clone()))
                            })),
                    )
                    .child(line(format!("Friends  ·  {}", s.friends.join(", ")), 16.));
                for (id, name) in s.outgoing.clone() {
                    body = body.child(
                        row()
                            .child(line(format!("Invitation sent to {name}"), 16.))
                            .child(button("Cancel invite", move || {
                                app.send(Action::CancelInvite(id))
                            })),
                    );
                }
                for (id, name) in s.requests.clone() {
                    body = body.child(
                        row()
                            .child(line(format!("Friend request from {name}"), 16.))
                            .child(button("Accept", move || {
                                app.send(Action::Respond(id, true))
                            }))
                            .child(button("Decline", move || {
                                app.send(Action::Respond(id, false))
                            })),
                    );
                }
                if let Some(group) = s.chat {
                    body = body
                        .child(line("Party chat", 20.))
                        .child(
                            row()
                                .child(
                                    Input::new(app.message)
                                        .width(Size::px(420.))
                                        .placeholder("Message"),
                                )
                                .child(button("Send", move || {
                                    let msg = app.message.peek().clone();
                                    app.send(Action::Chat(group, msg));
                                    app.message.set(String::new())
                                })),
                        )
                        .children(
                            s.messages
                                .iter()
                                .map(|m| line(m.clone(), 14.).into_element()),
                        );
                }
            }
        }
        _ => {}
    }
    fill()
        .padding(Gaps::new(106., 48., 62., 48.))
        .child(ScrollView::new().child(body))
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn spring_is_frame_rate_independent_and_reversible() {
        let mut a = Motion {
            position: 0.,
            velocity: 0.,
        };
        let mut b = a;
        for _ in 0..6 {
            a.step(1., 1. / 60., 18.);
        }
        b.step(1., 0.1, 18.);
        assert!((a.position - b.position).abs() < 1e-5 && (a.velocity - b.velocity).abs() < 1e-5);
        assert!(a.position > 0. && a.position < 1. && a.velocity > 0.);
        for _ in 0..60 {
            a.step(0., 1. / 60., 18.);
            assert!((0.0..=1.).contains(&a.position));
        }
        assert_eq!((a.position, a.velocity), (0., 0.));
    }
    #[test]
    fn wheel_and_trackpad_work_in_both_directions() {
        for open in [true, false] {
            let sign = if open { 1. } else { -1. };
            assert_eq!(scroll_distance(0., open, sign, 760., true), 1.);
            assert_eq!(scroll_distance(0., open, -sign, 760., true), 0.);
            let d = scroll_distance(0., open, sign * 48., 760., false);
            assert!(d > 0. && d < 1.);
            assert_eq!(scroll_distance(d, open, sign * 48., 760., false), 1.);
            assert_eq!(scroll_distance(d, open, -sign * 48., 760., false), 0.);
            let now = Instant::now();
            let drag = Drag {
                open,
                distance: d,
                last: now,
            };
            assert!(drag.current(open, now) && !drag.current(!open, now));
            assert!(!drag.current(open, now + Duration::from_millis(101)));
        }
    }
}
