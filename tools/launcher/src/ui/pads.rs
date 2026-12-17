//! The controller check window: live controllers,
//! the game reads, the buttons and sticks right now, and the keys.
//!
//! stick axes, and button/key state driven by `PadsBackend`. This
//! file polls it, draws it and closes on the timer or the button.

use std::cell::RefCell;
use std::rc::Rc;
use std::time::{Duration, Instant};

use gpui::prelude::*;
use gpui::*;
use gpui_component::{
    ActiveTheme as _,
    button::{Button, ButtonVariants as _},
    scroll::ScrollableElement as _,
    tag::Tag,
    v_flex,
};

use super::state::*;
use super::theme;

/// The controller check's view.
pub struct PadsView {
    pub model: PadCheckModel,
    /// The controls come from afterglow_options.ini (the keys card says which).
    from_file: bool,
    backend: Rc<RefCell<Box<dyn PadsBackend>>>,
    lines: LogBuffer,
    /// `--seconds <n>`: closes the controller check automatically after `n` seconds.
    seconds: Option<u64>,
    started: Instant,
    elapsed: Duration,
    closed: bool,
    log_scroll: ScrollHandle,
}

impl PadsView {
    pub fn new(
        window: &mut Window,
        cx: &mut Context<Self>,
        backend: Box<dyn PadsBackend>,
        seconds: Option<u64>,
    ) -> Self {
        let mut model = PadCheckModel::new();
        model.start();
        let from_file = backend.from_file();
        cx.spawn_in(window, async move |this, cx| {
            loop {
                cx.background_executor().timer(Duration::from_millis(100)).await;
                match this.update_in(cx, |view, window, cx| view.poll(window, cx)) {
                    Ok(true) => {}
                    _ => return,
                }
            }
        })
        .detach();
        let mut view = PadsView {
            model,
            from_file,
            backend: Rc::new(RefCell::new(backend)),
            lines: LogBuffer::with_cap(200),
            seconds,
            started: Instant::now(),
            elapsed: Duration::ZERO,
            closed: false,
            log_scroll: ScrollHandle::default(),
        };
        view.sync(); // (the controllers that are already on show at once)
        view
    }

    /// One reading: the model names what changed, the log keeps the presses.
    fn poll(&mut self, window: &mut Window, cx: &mut Context<Self>) -> bool {
        if self.closed {
            return false;
        }
        self.sync();
        self.elapsed = self.started.elapsed();
        if let Some(seconds) = self.seconds {
            if self.elapsed >= Duration::from_secs(seconds) {
                self.close(window);
                return false;
            }
        }
        cx.notify(); // (a fresh reading: GPUI draws it on the next frame)
        true
    }

    /// One reading, in the one order that loses nothing: the snapshot first (the
    /// check queues its lines as it polls), then the lines, then the model.
    fn sync(&mut self) {
        let mut backend = self.backend.borrow_mut();
        let snapshot = backend.snapshot();
        for line in backend.take_lines() {
            self.lines.push(line);
        }
        let repeat = !backend.owns_log(); // (a backend that writes the log itself needs no repeat)
        drop(backend);
        let lines = self.model.tick(snapshot);
        if repeat {
            for line in lines {
                self.lines.push(line);
            }
        }
    }

    fn close(&mut self, window: &mut Window) {
        if !self.closed {
            self.closed = true;
            self.backend.borrow_mut().log_line(&format!(
                "pad check: closed; {} press(es) seen",
                self.model.press_count()
            ));
            window.remove_window();
        }
    }

    fn header(&self, cx: &Context<Self>) -> AnyElement {
        let muted = cx.theme().muted_foreground;
        let mut right = gpui_component::h_flex().gap_2().items_center();
        right = right.child(Tag::secondary().child(format!("{} press(es)", self.model.press_count())));
        if let Some(seconds) = self.seconds {
            let left = seconds.saturating_sub(self.elapsed.as_secs());
            right = right.child(Tag::info().child(format!("closes in {left}s")));
        }
        theme::header_band()
            .child(
                gpui_component::h_flex()
                    .justify_between()
                    .items_center()
                    .child(
                        gpui_component::h_flex()
                            .gap_2()
                            .items_center()
                            .child(theme::sigil(px(28.)))
                            .child(
                                v_flex()
                                    .gap_1()
                                    .child(theme::title("Test my controller"))
                                    .child(
                                        div()
                                            .text_xs()
                                            .text_color(muted)
                                            .child("The controllers and keys the game reads, live."),
                                    ),
                            ),
                    )
                    .child(right),
            )
            .into_any_element()
    }

    fn live_block(&self, _cx: &Context<Self>) -> AnyElement {
        let mut lines: Vec<AnyElement> = Vec::new();
        for line in self.model.live_text().split('\n') {
            let is_summary = line == self.model.snapshot.summary().as_str();
            let el = if is_summary {
                div().text_sm().font_weight(FontWeight::SEMIBOLD).child(line.to_string())
            } else {
                div().text_xs().child(line.to_string())
            };
            lines.push(el.into_any_element());
        }
        v_flex().gap_1().children(lines).into_any_element()
    }

    /// Formats active controllers (XInput slots first, then SDL controllers).
    fn pads_block(&self, cx: &Context<Self>) -> AnyElement {
        let muted = cx.theme().muted_foreground;
        let names = self.model.snapshot.pad_names();
        let mut rows: Vec<AnyElement> = Vec::new();
        if names.is_empty() {
            rows.push(
                div()
                    .text_xs()
                    .text_color(muted)
                    .child("No controller found. Plug one in or switch it on: it shows within a second or two.")
                    .into_any_element(),
            );
        }
        for name in names {
            rows.push(div().text_sm().child(format!("\u{2022} {name}")).into_any_element());
        }
        v_flex().gap_1().children(rows).into_any_element()
    }

    fn keys_block(&self, cx: &Context<Self>) -> AnyElement {
        let muted = cx.theme().muted_foreground;
        v_flex()
            .gap_1()
            .child(div().text_xs().child(self.model.head_text(self.from_file)))
            .child(div().text_xs().text_color(muted).child(self.model.foot_text()))
            .into_any_element()
    }

    fn log_box(&self, cx: &Context<Self>) -> AnyElement {
        let muted = cx.theme().muted_foreground;
        let lines: Vec<AnyElement> = self
            .lines
            .iter()
            .map(|line| div().child(line.clone()).into_any_element())
            .collect();
        theme::log_box("pads-log", &self.log_scroll, px(100.), px(200.), muted, lines, cx)
    }

    fn footer(&self, cx: &mut Context<Self>) -> AnyElement {
        let muted = cx.theme().muted_foreground;
        let last: Vec<String> = self.model.last_presses().cloned().collect();
        let last_text = if last.is_empty() {
            "Last presses: (none yet)".to_string()
        } else {
            format!("Last presses: {}", last.join(";  "))
        };
        gpui_component::h_flex()
            .gap_2()
            .items_center()
            .child(div().flex_1().text_xs().text_color(muted).child(last_text))
            .child(
                Button::new("close")
                    .label("Close")
                    .ghost()
                    .on_click(cx.listener(|this, _: &ClickEvent, window, _cx| this.close(window))),
            )
            .into_any_element()
    }
}

impl Render for PadsView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        theme::page()
            .overflow_hidden()
            .child(
                v_flex()
                    .size_full()
                    .id("pads-scroll")
                    .overflow_y_scrollbar()
                    .p_5()
                    .gap_3()
                    .text_sm()
                    .child(self.header(cx))
                    .child(theme::card().child(self.live_block(cx)))
                    .child(theme::card().child(self.pads_block(cx)).child(self.keys_block(cx)))
                    .child(self.log_box(cx))
                    .child(self.footer(cx)),
            )
    }
}
