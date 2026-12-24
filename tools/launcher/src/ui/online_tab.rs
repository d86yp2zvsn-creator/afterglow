//! The Online tab's first part, the home of the Duskbluds multiplayer (duskbluds.rs): sign in (which installs the online
//! plugin), play online or not, and the plugin's own pages (plugin_menu.rs), named and filled by the plugin.
//! Unlike the other settings a change here is written at once: the plugin keeps its settings in files of its own.
use gpui::prelude::*;
use gpui::*;
use gpui_component::{
    ActiveTheme as _, Disableable as _, IndexPath, Sizable as _,
    button::{Button, ButtonVariants as _},
    input::{Input, InputEvent, InputState},
    searchable_list::SearchableVec,
    select::{Select, SelectEvent, SelectState},
    separator::Separator,
    slider::{Slider, SliderEvent, SliderState, SliderValue},
    switch::Switch,
    tag::Tag,
    v_flex,
};

use super::backend::Event;
use super::options_tab::{dropdown_width, ChoiceItem, OptionsView};
use super::state::OptionsTab;
use crate::duskbluds;
use crate::plugin_menu::{self, Change, Item, Kind, Menu};

/// The control of one item, made again with every page the plugin answers.
enum Control {
    Select(Entity<SelectState<SearchableVec<ChoiceItem>>>, Pixels),
    Slider(Entity<SliderState>),
    Text(Entity<InputState>),
}

pub struct Home {
    menu: Option<Menu>,
    problem: String,
    controls: Vec<(u32, Control)>,
    subscriptions: Vec<Subscription>,
    task: Option<Task<()>>,
    /// Changes made while one is being written, in order.
    waiting: Vec<Change>,
    secret: Entity<InputState>,
    user: Entity<InputState>,
    use_secret: bool,
    /// The name it is signed in with.
    name: Option<String>,
    /// The installed version; None: there is no multiplayer here yet, or files of one's own.
    version: Option<String>,
    status: Option<Result<String, String>>,
    signin: Option<Task<()>>,
    /// Whether the other ways online are shown.
    pub(super) other_ways: bool,
}

impl Home {
    pub fn new(l: &crate::layout::Layout, window: &mut Window, cx: &mut Context<OptionsView>) -> Self {
        let online = duskbluds::folder(l);
        let kept = online.join("user").join("beta");
        let name = crate::online::line_of(&kept.join("name.txt"))
            .filter(|s| !s.is_empty())
            .filter(|_| kept.join("pass.txt").is_file());
        Home {
            menu: None,
            problem: String::new(),
            controls: Vec::new(),
            subscriptions: Vec::new(),
            task: None,
            waiting: Vec::new(),
            secret: cx.new(|cx| InputState::new(window, cx).placeholder("Invite code").masked(true)),
            user: cx.new(|cx| InputState::new(window, cx).placeholder("Your player name (blank: a guest name)")),
            use_secret: false,
            name,
            version: duskbluds::installed(&online),
            status: None,
            signin: None,
            // (someone who already uses another way finds it open)
            other_ways: l.online.as_ref().is_some_and(|o| o.package != online),
        }
    }

    /// One of the plugin's pages below the first is open: it has the tab to itself.
    pub(super) fn on_a_page(&self) -> bool {
        self.menu.as_ref().is_some_and(|m| m.page != 0)
    }
}

impl OptionsView {
    /// Write one change (or none), then show a page as the plugin has it now.
    pub(super) fn load_page(&mut self, page: u32, change: Option<Change>, window: &mut Window, cx: &mut Context<Self>) {
        let Some(file) = plugin_menu::plugin_file(&self.backend.layout) else { return };
        if self.home.task.is_some() {
            self.home.waiting.extend(change);
            return;
        }
        let layout = self.backend.layout.clone();
        let answer = cx.background_executor().spawn(async move { plugin_menu::ask(&layout, &file, page, change.as_ref()) });
        self.home.task = Some(cx.spawn_in(window, async move |this, cx| {
            let answer = answer.await;
            let _ = this.update_in(cx, |view, window, cx| {
                view.home.task = None;
                if !view.home.waiting.is_empty() {
                    let next = view.home.waiting.remove(0);
                    if let Err(e) = answer {
                        view.home.problem = e;
                    }
                    view.load_page(page, Some(next), window, cx);
                    return;
                }
                match answer {
                    Ok(menu) => {
                        view.home.problem.clear();
                        view.show_page(menu, window, cx);
                    }
                    Err(e) => {
                        view.home.problem = e;
                        // (a refused change: the controls go back to what the plugin has)
                        if let Some(menu) = view.home.menu.clone() {
                            view.show_page(menu, window, cx);
                        }
                    }
                }
                cx.notify();
            });
        }));
    }

    fn show_page(&mut self, menu: Menu, window: &mut Window, cx: &mut Context<Self>) {
        self.home.controls.clear();
        self.home.subscriptions.clear();
        for item in &menu.items {
            let id = item.id;
            match item.kind {
                Kind::Choice if !is_on_off(item) => {
                    let items: Vec<ChoiceItem> =
                        item.choices.iter().enumerate().map(|(n, c)| ChoiceItem::new(item.lo + n as i32, c.clone())).collect();
                    let width = dropdown_width(&items);
                    let at = Some(IndexPath::new((item.value - item.lo).max(0) as usize));
                    let state = cx.new(|cx| SelectState::new(SearchableVec::new(items), at, window, cx));
                    self.home.subscriptions.push(cx.subscribe_in(
                        &state,
                        window,
                        move |this: &mut Self, _state, event: &SelectEvent<SearchableVec<ChoiceItem>>, window, cx| {
                            let SelectEvent::Confirm(Some(value)) = event else { return };
                            this.set_plugin(id, *value, String::new(), window, cx);
                        },
                    ));
                    self.home.controls.push((id, Control::Select(state, width)));
                }
                Kind::Slider => {
                    let state = cx.new(|_| {
                        SliderState::new()
                            .min(item.lo as f32)
                            .max(item.hi as f32)
                            .step(item.step as f32)
                            .default_value(SliderValue::Single(item.value as f32))
                    });
                    self.home.subscriptions.push(cx.subscribe_in(
                        &state,
                        window,
                        move |this: &mut Self, _state, event: &SliderEvent, window, cx| {
                            if let SliderEvent::Release(SliderValue::Single(v)) = event {
                                this.set_plugin(id, v.round() as i32, String::new(), window, cx);
                            }
                        },
                    ));
                    self.home.controls.push((id, Control::Slider(state)));
                }
                Kind::Text => {
                    let now = item.text.clone();
                    let state = cx.new(|cx| InputState::new(window, cx).default_value(now.clone()));
                    self.home.subscriptions.push(cx.subscribe_in(
                        &state,
                        window,
                        move |this: &mut Self, input: &Entity<InputState>, event: &InputEvent, window, cx| {
                            if matches!(event, InputEvent::PressEnter { .. } | InputEvent::Blur) {
                                let text = input.read(cx).value().trim().to_string();
                                if text != now {
                                    this.set_plugin(id, 0, text, window, cx);
                                }
                            }
                        },
                    ));
                    self.home.controls.push((id, Control::Text(state)));
                }
                _ => {}
            }
        }
        self.home.menu = Some(menu);
    }

    fn set_plugin(&mut self, id: u32, value: i32, text: String, window: &mut Window, cx: &mut Context<Self>) {
        let page = self.home.menu.as_ref().map(|m| m.page).unwrap_or(0);
        self.load_page(page, Some(Change { id, value, text }), window, cx);
        cx.notify();
    }

    pub(super) fn home_rows(&mut self, rows: &mut Vec<AnyElement>, cx: &mut Context<Self>) {
        let menu = self.home.menu.clone();
        if let Some(m) = menu.as_ref().filter(|m| m.page != 0) {
            let parent = m.parent;
            rows.push(
                gpui_component::h_flex()
                    .gap_3()
                    .items_center()
                    .py_2()
                    .child(
                        Button::new("plugin-back")
                            .label("Back")
                            .small()
                            .on_click(cx.listener(move |this, _: &ClickEvent, window, cx| this.load_page(parent, None, window, cx))),
                    )
                    .child(div().text_sm().font_weight(FontWeight::SEMIBOLD).child(m.title.clone()))
                    .into_any_element(),
            );
            rows.push(Separator::horizontal().into_any_element());
        } else {
            let note = match (&self.home.version, duskbluds::SUPPORTED) {
                (_, false) => "Not available for this system.".to_string(),
                (Some(v), _) => format!("Version {v}. Matches, lobbies, text and voice chat with everyone on the Duskbluds server."),
                (None, _) => "Matches, lobbies, text and voice chat with everyone on the Duskbluds server. Without it the game plays offline.".to_string(),
            };
            rows.push(self.heading(cx, "Duskbluds multiplayer", note));
            if duskbluds::SUPPORTED {
                self.signin_rows(rows, cx);
            }
        }
        if !self.home.problem.is_empty() {
            rows.push(div().py_2().text_xs().text_color(cx.theme().danger).child(self.home.problem.clone()).into_any_element());
        }
        for item in menu.iter().flat_map(|m| &m.items).filter(|i| i.kind != Kind::Signin) {
            self.plugin_row(item, rows, cx);
        }
    }

    pub(super) fn other_ways_row(&mut self, rows: &mut Vec<AnyElement>, cx: &mut Context<Self>) {
        let open = self.home.other_ways;
        let button = Button::new("other-ways")
            .label(if open { "Hide" } else { "Show" })
            .small()
            .on_click(cx.listener(move |this, _: &ClickEvent, _window, cx| {
                this.home.other_ways = !open;
                cx.notify();
            }));
        rows.push(self.setting_row(
            cx,
            "other-ways",
            "Other ways online",
            "A tester package, the built-in offline server, or a server of your own.",
            1.0,
            button.into_any_element(),
        ));
        rows.push(Separator::horizontal().into_any_element());
    }

    fn plugin_row(&mut self, item: &Item, rows: &mut Vec<AnyElement>, cx: &mut Context<Self>) {
        let id = item.id;
        let off = self.model.running || item.disabled;
        let name = |what: &str| ElementId::Name(format!("plugin-{what}-{id}").into());
        let control = self.home.controls.iter().find(|(i, _)| *i == id).map(|(_, c)| c);
        let element = match (item.kind, control) {
            (Kind::Choice, None) => Switch::new(name("switch"))
                .checked(item.value != item.lo)
                .disabled(off)
                .on_change(cx.listener(move |this, on: &bool, window, cx| {
                    this.set_plugin(id, i32::from(*on), String::new(), window, cx);
                }))
                .into_any_element(),
            (_, Some(Control::Select(state, width))) => Select::new(state)
                .small()
                .w((*width).min(px(280.)))
                .menu_width((*width).min(px(440.)))
                .disabled(off)
                .into_any_element(),
            (_, Some(Control::Slider(state))) => v_flex()
                .w(px(200.))
                .px(px(10.))
                .gap_1()
                .child(div().w_full().text_xs().text_right().child(item.text.clone()))
                .child(Slider::new(state).disabled(off))
                .into_any_element(),
            (_, Some(Control::Text(state))) => Input::new(state).small().w(px(200.)).disabled(off).into_any_element(),
            (Kind::Action, _) => Button::new(name("do"))
                .label(if item.text.is_empty() { item.name.clone() } else { item.text.clone() })
                .small()
                .disabled(off)
                .on_click(cx.listener(move |this, _: &ClickEvent, window, cx| this.set_plugin(id, 1, String::new(), window, cx)))
                .into_any_element(),
            (Kind::Page, _) => {
                let page = item.value.max(0) as u32;
                Button::new(name("page"))
                    .label("Open")
                    .small()
                    .on_click(cx.listener(move |this, _: &ClickEvent, window, cx| this.load_page(page, None, window, cx)))
                    .into_any_element()
            }
            (Kind::Link, _) => {
                let url = item.url.clone();
                Button::new(name("link"))
                    .label("Open")
                    .small()
                    .primary()
                    .disabled(url.is_empty())
                    .on_click(move |_: &ClickEvent, _window, cx| cx.open_url(&url))
                    .into_any_element()
            }
            _ => div().text_sm().child(item.text.clone()).into_any_element(),
        };
        let dim = if item.disabled { 0.45 } else { 1.0 };
        rows.push(self.setting_row(cx, &format!("plugin-{id}"), item.name.clone(), item.help.clone(), dim, element));
        rows.push(Separator::horizontal().into_any_element());
    }

    // ---- the sign-in ----

    fn signin_rows(&mut self, rows: &mut Vec<AnyElement>, cx: &mut Context<Self>) {
        let muted = cx.theme().muted_foreground;
        let busy = self.home.signin.is_some();
        let off = self.model.running || busy;
        let mut form = v_flex().gap_2().items_end();
        match &self.home.name {
            Some(who) => {
                form = form.child(
                    gpui_component::h_flex()
                        .gap_2()
                        .items_center()
                        .child(Tag::success().child(format!("Signed in as {who}")))
                        .child(
                            Button::new("plugin-sync")
                                .label(if busy { "Updating..." } else { "Update" })
                                .small()
                                .disabled(off)
                                .on_click(cx.listener(|this, _: &ClickEvent, window, cx| this.start_signin(window, cx))),
                        )
                        .child(
                            Button::new("plugin-signout")
                                .label("Sign out")
                                .ghost()
                                .small()
                                .disabled(off)
                                .on_click(cx.listener(|this, _: &ClickEvent, window, cx| this.sign_out(window, cx))),
                        ),
                );
            }
            None => {
                form = form.child(Input::new(&self.home.user).small().w(px(300.)).disabled(off));
                if self.home.use_secret {
                    form = form.child(Input::new(&self.home.secret).small().w(px(300.)).disabled(off));
                }
                form = form.child(
                    gpui_component::h_flex()
                        .gap_2()
                        .items_center()
                        .child(div().text_xs().text_color(muted).child("I have an invite code"))
                        .child(
                            Switch::new(ElementId::Name("plugin-use-secret".into()))
                                .checked(self.home.use_secret)
                                .disabled(off)
                                .on_change(cx.listener(|this, on: &bool, _window, cx| {
                                    this.home.use_secret = *on;
                                    cx.notify();
                                })),
                        )
                        .child(
                            Button::new("plugin-signin")
                                .primary()
                                .small()
                                .label(if busy { "Setting up..." } else { "Sign in" })
                                .disabled(off)
                                .on_click(cx.listener(|this, _: &ClickEvent, window, cx| this.start_signin(window, cx))),
                        ),
                );
            }
        }
        if let Some(res) = &self.home.status {
            let (msg, color) = match res {
                Ok(s) => (s.clone(), cx.theme().success),
                Err(e) => (e.clone(), cx.theme().danger),
            };
            form = form.child(div().max_w(px(360.)).text_xs().text_color(color).child(msg));
        }
        rows.push(self.setting_row(
            cx,
            "plugin-signin",
            if self.home.name.is_some() { "Account" } else { "Sign in" },
            if self.home.name.is_some() {
                "Every start checks for a new version first."
            } else {
                "Downloads the multiplayer and signs you in. A name is all you need."
            },
            1.0,
            form.into_any_element(),
        ));
        rows.push(Separator::horizontal().into_any_element());

        let signed_in = self.home.name.is_some();
        let ours = self.model.online_package() == Some(&duskbluds::folder(&self.backend.layout));
        let play = Switch::new(ElementId::Name("plugin-play-online".into()))
            .checked(signed_in && ours && self.model.online_use())
            .disabled(off || !signed_in)
            .on_change(cx.listener(|this, on: &bool, window, cx| this.play_online(*on, window, cx)));
        rows.push(self.setting_row(
            cx,
            "plugin-play-online",
            "Play online",
            if signed_in { "Off: the next start is offline, and you stay signed in." } else { "Sign in first." },
            if signed_in { 1.0 } else { 0.45 },
            play.into_any_element(),
        ));
        rows.push(Separator::horizontal().into_any_element());
    }

    /// Whether the next start goes online with `<game>/online`; written at once.
    fn play_online(&mut self, on: bool, window: &mut Window, cx: &mut Context<Self>) {
        let dir = duskbluds::folder(&self.backend.layout);
        let ok = if on {
            // (the sign-in is the player's own yes to servers that are not on this PC)
            crate::envfile::remember(&self.backend.layout, "AG_ONLINE_REAL", "1")
                && self.backend.set_online_package(&dir)
        } else {
            self.backend.set_online_use(false)
        };
        if ok {
            let package = if on { Some(dir) } else { self.model.online_package().cloned() };
            self.model.adopt_online(package, on);
        } else {
            self.home.status = Some(Err("config/launcher_env.txt could not be written.".to_string()));
        }
        self.sync_controls(window, cx, true);
        let _ = self.tx.send(Event::OptionsSaved);
        cx.notify();
    }

    /// Sign in, bring the plugin's files up to date, then play online from the next start on.
    fn start_signin(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let dir = duskbluds::folder(&self.backend.layout);
        let user = self.home.user.read(cx).value().trim().to_string();
        let code = if self.home.use_secret { self.home.secret.read(cx).value().trim().to_string() } else { String::new() };
        self.home.status = None;
        let was_in = self.home.name.is_some();
        let task = cx
            .background_executor()
            .spawn(async move { duskbluds::sign_in(&dir, &code, &user, &mut Vec::new()).map(|ci| (ci, duskbluds::installed(&dir))) });
        self.home.signin = Some(cx.spawn_in(window, async move |this, cx| {
            let outcome = task.await;
            let _ = this.update_in(cx, |view, window, cx| {
                view.home.signin = None;
                match outcome {
                    Ok((ci, version)) => {
                        view.home.status = Some(Ok(match &version {
                            Some(v) => format!("Up to date (version {v})."),
                            None => "Signed in with files of your own.".to_string(),
                        }));
                        view.home.version = version;
                        view.home.name = Some(ci.name);
                        if !was_in {
                            view.play_online(true, window, cx);
                        }
                        view.load_page(0, None, window, cx); // (the update may have brought new settings)
                    }
                    Err(e) => view.home.status = Some(Err(e)),
                }
                cx.notify();
            });
        }));
        cx.notify();
    }

    fn sign_out(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let kept = duskbluds::folder(&self.backend.layout).join("user").join("beta");
        for f in ["pass.txt", "console.txt", "name.txt"] {
            let _ = std::fs::remove_file(kept.join(f));
        }
        self.home.name = None;
        self.home.status = Some(Ok("Signed out. The next start is offline.".to_string()));
        self.play_online(false, window, cx);
    }

    /// AFTERGLOW_TEST_SETTINGS=<n>: the tests' way to a tab, and from there to one of the plugin's pages (`4/1`).
    pub fn test_open(&mut self, what: &str, window: &mut Window, cx: &mut Context<Self>) {
        let mut parts = what.split('/').filter_map(|p| p.parse::<usize>().ok());
        if let Some(t) = parts.next().and_then(|n| OptionsTab::ALL.get(n)) {
            self.model.tab = *t;
        }
        if let Some(page) = parts.next() {
            self.home.waiting.clear();
            self.home.task = None;
            self.load_page(page as u32, None, window, cx);
        }
    }
}

fn is_on_off(item: &Item) -> bool {
    item.lo == 0 && item.choices.len() == 2 && item.choices[0] == "Off" && item.choices[1] == "On"
}
