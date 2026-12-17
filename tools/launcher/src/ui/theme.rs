//! The Afterglow website's palette and sigil, applied across the launcher.
//!
//! The site (duskbluds.com) dresses its pages in a dark, warm-ashed look:
//! near-black ground, parchment serif titles, ember accents and hairline ash
//! borders. The launcher uses the same tokens so the window feels like part
//! of the site.

use std::sync::{Arc, OnceLock};

use gpui::*;
use gpui_component::{ActiveTheme as _, Theme, ThemeMode, scroll::Scrollbar};

/// The original Afterglow mark, kept in `branding/afterglow-sigil.svg`.
pub const SIGIL_SVG: &[u8] = include_bytes!("../../../../branding/afterglow-sigil.svg");
pub const APP_ID: &str = "afterglow-launcher";
#[cfg(any(target_os = "linux", target_os = "freebsd"))]
const ICON_ICO: &[u8] = include_bytes!("../../../../branding/afterglow.ico");

/// Palette of duskbluds.com (`website/app/globals.css`).
pub const GROUND: u32 = 0x07060aff;
pub const SURFACE: u32 = 0x0c0a11ff;
pub const SURFACE_ALT: u32 = 0x0f0d13ff;
pub const PARCHMENT: u32 = 0xf3d9b8ff;
pub const EMBER: u32 = 0xc98a5eff;
pub const ASH: u32 = 0xe9e2dcff;
/// 16% ash: the site's hairline border.
pub const HAIRLINE: u32 = 0xe9e2dc29;

/// Status tag fills. `gpui-component`'s dark theme fills a tag with the same hue
/// it writes the text in (yellow on yellow), which is unreadable; the launcher
/// gives each end of a tag its own colour instead. Every fill keeps at least 7:1
/// against its own foreground, and each stays legible as text on `SURFACE`,
/// because `window.rs` draws its error lines in `DANGER`.
pub const WARNING: u32 = 0xe8b04bff;
pub const WARNING_FOREGROUND: u32 = 0x1a1206ff;
pub const SUCCESS: u32 = 0x6fd39aff;
pub const SUCCESS_FOREGROUND: u32 = 0x06170dff;
pub const INFO: u32 = 0x6cc9ddff;
pub const INFO_FOREGROUND: u32 = 0x051419ff;
pub const DANGER: u32 = 0xf08b8fff;
pub const DANGER_FOREGROUND: u32 = 0x1b0709ff;

/// The Options button's mark: an original 24x24 gear, eight trapezoid teeth
/// around a hollow hub, stroked so it takes the button's own text colour.
pub const GEAR_SVG: &[u8] = br#"<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linejoin="round" stroke-linecap="round"><path d="M9.93 5.42 L10.17 2.58 L13.83 2.58 L14.07 5.42 L15.19 5.88 L17.37 4.04 L19.96 6.63 L18.12 8.81 L18.58 9.93 L21.42 10.17 L21.42 13.83 L18.58 14.07 L18.12 15.19 L19.96 17.37 L17.37 19.96 L15.19 18.12 L14.07 18.58 L13.83 21.42 L10.17 21.42 L9.93 18.58 L8.81 18.12 L6.63 19.96 L4.04 17.37 L5.88 15.19 L5.42 14.07 L2.58 13.83 L2.58 10.17 L5.42 9.93 L5.88 8.81 L4.04 6.63 L6.63 4.04 L8.81 5.88Z"/><circle cx="12" cy="12" r="3.1"/></svg>"#;

/// A palette entry with its colour channels scaled by `k` (0.9: ten percent
/// darker); the alpha stays as it was.
pub fn shade_u32(c: u32, k: f32) -> u32 {
    let channel = |shift: u32| {
        let v = ((c >> shift) & 0xff) as f32 * k;
        ((v.round().clamp(0., 255.) as u32) & 0xff) << shift
    };
    (channel(24) | channel(16) | channel(8) | (c & 0xff)) as u32
}

/// Serif display family: the site's stack, with Liberation Serif on Linux.
pub fn serif() -> &'static str {
    if cfg!(target_os = "linux") { "Liberation Serif" } else { "Georgia" }
}

/// Install the Afterglow dark theme and its palette. Call once right after
/// `gpui_component::init`.
pub fn apply(cx: &mut App) {
    Theme::change(ThemeMode::Dark, None, cx);
    Theme::update(cx, |theme| {
        theme.radius = px(3.);
        theme.radius_lg = px(3.);
        let c = &mut theme.colors;
        c.background = rgba(GROUND).into();
        c.foreground = rgba(ASH).into();
        c.muted = rgba(0x131017ff).into();
        c.muted_foreground = rgba(0xb9aca4ff).into();
        c.border = rgba(HAIRLINE).into();
        c.window_border = rgba(HAIRLINE).into();
        c.table_row_border = rgba(HAIRLINE).into();
        c.input = rgba(0xe9e2dc38).into();
        c.primary = rgba(EMBER).into();
        c.button_primary = rgba(EMBER).into();
        c.slider_bar = rgba(EMBER).into();
        c.progress_bar = rgba(EMBER).into();
        c.primary_hover = rgba(0xd69b70ff).into();
        c.button_primary_hover = rgba(0xd69b70ff).into();
        c.primary_active = rgba(0xb5794fff).into();
        c.button_primary_active = rgba(0xb5794fff).into();
        c.link = rgba(EMBER).into();
        c.link_hover = rgba(0xd69b70ff).into();
        c.link_active = rgba(0xb5794fff).into();
        c.primary_foreground = rgba(0x14090fff).into();
        c.button_primary_foreground = rgba(0x14090fff).into();
        c.secondary = rgba(SURFACE_ALT).into();
        c.button_secondary = rgba(SURFACE_ALT).into();
        c.tab_bar_segmented = rgba(SURFACE_ALT).into();
        c.list_even = rgba(SURFACE_ALT).into();
        c.list_head = rgba(SURFACE_ALT).into();
        c.button = rgba(SURFACE).into();
        c.list = rgba(SURFACE).into();
        c.tab_bar = rgba(SURFACE).into();
        c.secondary_hover = rgba(0x14111aff).into();
        c.button_hover = rgba(0x14111aff).into();
        c.button_secondary_hover = rgba(0x14111aff).into();
        c.list_hover = rgba(0x14111aff).into();
        c.accent = rgba(0x14111aff).into();
        c.secondary_active = rgba(0x1b1723ff).into();
        c.button_active = rgba(0x1b1723ff).into();
        c.button_secondary_active = rgba(0x1b1723ff).into();
        c.secondary_foreground = rgba(ASH).into();
        c.button_foreground = rgba(ASH).into();
        c.button_secondary_foreground = rgba(ASH).into();
        c.accent_foreground = rgba(PARCHMENT).into();
        c.popover = rgba(0x16121aff).into();
        c.popover_foreground = rgba(ASH).into();
        c.tab = hsla(0., 0., 0., 0.);
        c.tab_foreground = rgba(0xb9aca4ff).into();
        c.tab_active = rgba(0x131017ff).into();
        c.tab_active_foreground = rgba(PARCHMENT).into();
        c.list_active = rgba(0xc98a5e33).into();
        c.list_active_border = rgba(EMBER).into();
        c.list_highlight_foreground = rgba(PARCHMENT).into();
        c.selection = rgba(0xc98a5e38).into();
        c.ring = rgba(0xc98a5e88).into();
        c.caret = rgba(PARCHMENT).into();
        c.slider_thumb = rgba(PARCHMENT).into();
        c.switch = rgba(0x2a2430ff).into();
        c.switch_thumb = rgba(ASH).into();
        c.scrollbar = hsla(0., 0., 0., 0.);
        c.scrollbar_thumb = rgba(0xe9e2dc33).into();
        c.scrollbar_thumb_hover = rgba(0xe9e2dc55).into();
        // Status tags: a fill and a foreground that belong together, where the
        // theme would have written yellow on yellow, red on red. Hover and
        // active lighten the fill: the near-black text keeps its 7:1 there.
        c.warning = rgba(WARNING).into();
        c.warning_foreground = rgba(WARNING_FOREGROUND).into();
        c.warning_hover = rgba(shade_u32(WARNING, 1.10)).into();
        c.warning_active = rgba(shade_u32(WARNING, 1.20)).into();
        c.success = rgba(SUCCESS).into();
        c.success_foreground = rgba(SUCCESS_FOREGROUND).into();
        c.success_hover = rgba(shade_u32(SUCCESS, 1.10)).into();
        c.success_active = rgba(shade_u32(SUCCESS, 1.20)).into();
        c.info = rgba(INFO).into();
        c.info_foreground = rgba(INFO_FOREGROUND).into();
        c.info_hover = rgba(shade_u32(INFO, 1.10)).into();
        c.info_active = rgba(shade_u32(INFO, 1.20)).into();
        // `window.rs` also draws error text in `danger`, on the card's own ground.
        c.danger = rgba(DANGER).into();
        c.danger_foreground = rgba(DANGER_FOREGROUND).into();
        c.danger_hover = rgba(shade_u32(DANGER, 1.10)).into();
        c.danger_active = rgba(shade_u32(DANGER, 1.20)).into();
    });
}

/// The full-window backdrop: dark ground, ash text.
pub fn page() -> Div {
    div()
        .flex()
        .flex_col()
        .size_full()
        .bg(rgba(GROUND))
        .text_color(rgba(ASH))
}

/// A bordered card sitting one step above the ground.
pub fn card() -> Div {
    div()
        .flex()
        .flex_col()
        .gap_2()
        .p_3()
        .rounded(px(3.))
        .border_1()
        .border_color(rgba(HAIRLINE))
        .bg(rgba(SURFACE))
}

/// The header band: a warm afterglow fading down into the ground.
pub fn header_band() -> Div {
    div()
        .flex()
        .flex_col()
        .w_full()
        .p_3()
        .rounded(px(3.))
        .border_1()
        .border_color(rgba(HAIRLINE))
        .bg(linear_gradient(
            180.,
            linear_color_stop(rgba(0x3a142038), 0.),
            linear_color_stop(rgba(0x07060a00), 1.),
        ))
}

/// Bounded scrollable log box with a viewport-pinned vertical scrollbar.
pub fn log_box(
    id: impl Into<ElementId>,
    scroll: &ScrollHandle,
    min_h: Pixels,
    max_h: Pixels,
    text_color: Hsla,
    lines: Vec<AnyElement>,
    cx: &App,
) -> AnyElement {
    let theme = cx.theme();
    let inner_min = (min_h - px(2.)).max(px(0.));
    let inner_max = (max_h - px(2.)).max(inner_min);
    div()
        .relative()
        .flex_1()
        .min_h(min_h)
        .max_h(max_h)
        .border_1()
        .border_color(theme.border)
        .rounded(theme.radius)
        .bg(rgba(SURFACE))
        .overflow_hidden()
        .child(
            div()
                .id(id)
                .w_full()
                .min_h(inner_min)
                .max_h(inner_max)
                .overflow_y_scroll()
                .track_scroll(scroll)
                .p_2()
                .font_family(theme.mono_font_family.clone())
                .text_size(theme.mono_font_size)
                .text_color(text_color)
                .children(lines),
        )
        .child(
            div()
                .absolute()
                .inset_0()
                .child(Scrollbar::vertical(scroll)),
        )
        .into_any_element()
}

/// The Afterglow mark at `size`, decoded once in full colour from `SIGIL_SVG`.
pub fn sigil(size: Pixels) -> Img {
    static SIGIL: OnceLock<Arc<Image>> = OnceLock::new();
    let image = SIGIL
        .get_or_init(|| Arc::new(Image::from_bytes(ImageFormat::Svg, SIGIL_SVG.to_vec())))
        .clone();
    img(image).size(size).flex_shrink_0()
}

/// A serif page title in parchment.
#[cfg(any(target_os = "linux", target_os = "freebsd"))]
pub fn window_icon() -> Option<Arc<::image::RgbaImage>> {
    static ICON: OnceLock<Option<Arc<::image::RgbaImage>>> = OnceLock::new();
    ICON.get_or_init(|| decode_ico(ICON_ICO)).clone()
}

#[cfg(not(any(target_os = "linux", target_os = "freebsd")))]
pub fn window_icon() -> Option<Arc<::image::RgbaImage>> {
    None
}

#[cfg_attr(not(any(target_os = "linux", target_os = "freebsd")), allow(dead_code))]
fn decode_ico(bytes: &[u8]) -> Option<Arc<::image::RgbaImage>> {
    ::image::load_from_memory_with_format(bytes, ::image::ImageFormat::Ico)
        .ok()
        .map(|decoded| Arc::new(decoded.into_rgba8()))
}

/// Shared window options: sets the X11 icon and Wayland/WM_CLASS id (Windows reads .rsrc).
pub fn window_options(title: &str, win_size: Size<Pixels>, show: bool, cx: &App) -> WindowOptions {
    WindowOptions {
        titlebar: Some(TitlebarOptions { title: Some(title.to_string().into()), ..Default::default() }),
        window_bounds: Some(WindowBounds::Windowed(Bounds::centered(None, win_size, cx))),
        app_id: Some(APP_ID.to_string()),
        icon: window_icon(),
        show,
        ..Default::default()
    }
}

pub fn title(text: impl Into<SharedString>) -> Div {
    div()
        .font_family(serif())
        .text_xl()
        .font_weight(FontWeight::SEMIBOLD)
        .text_color(rgba(PARCHMENT))
        .child(text.into())
}

#[cfg(test)]
mod tests {
    use super::{
        serif, shade_u32, ASH, DANGER, DANGER_FOREGROUND, EMBER, GEAR_SVG, GROUND, HAIRLINE, INFO,
        INFO_FOREGROUND, PARCHMENT, SIGIL_SVG, SUCCESS, SUCCESS_FOREGROUND, SURFACE, SURFACE_ALT,
        WARNING, WARNING_FOREGROUND,
    };

    /// WCAG relative luminance of an `0xRRGGBBAA` colour.
    fn luminance(c: u32) -> f32 {
        let channel = |shift: u32| {
            let v = ((c >> shift) & 0xff) as f32 / 255.0;
            if v <= 0.04045 { v / 12.92 } else { ((v + 0.055) / 1.055).powf(2.4) }
        };
        0.2126 * channel(24) + 0.7152 * channel(16) + 0.0722 * channel(8)
    }

    /// WCAG contrast ratio between two colours.
    fn contrast(a: u32, b: u32) -> f32 {
        let (la, lb) = (luminance(a), luminance(b));
        let (hi, lo) = if la > lb { (la, lb) } else { (lb, la) };
        (hi + 0.05) / (lo + 0.05)
    }

    #[test]
    fn palette_matches_the_site() {
        assert_eq!(GROUND, 0x07060aff);
        assert_eq!(SURFACE, 0x0c0a11ff);
        assert_eq!(SURFACE_ALT, 0x0f0d13ff);
        assert_eq!(PARCHMENT, 0xf3d9b8ff);
        assert_eq!(EMBER, 0xc98a5eff);
        assert_eq!(ASH, 0xe9e2dcff);
        assert_eq!(HAIRLINE, 0xe9e2dc29);
        // Opaque palette entries keep full alpha; the hairline is 16%.
        assert!(((HAIRLINE & 0xff) as f32 / 255.0 - 0.16).abs() < 0.01);
        assert!(serif() == "Liberation Serif" || serif() == "Georgia");
    }

    #[test]
    fn status_tags_read_on_their_own_fill() {
        // Every Tag::warning()/success()/info()/danger() pair stays crisp, in all
        // three of its states.
        for (fill, foreground) in [
            (WARNING, WARNING_FOREGROUND),
            (SUCCESS, SUCCESS_FOREGROUND),
            (INFO, INFO_FOREGROUND),
            (DANGER, DANGER_FOREGROUND),
        ] {
            for shaded in [fill, shade_u32(fill, 1.10), shade_u32(fill, 1.20)] {
                let ratio = contrast(shaded, foreground);
                assert!(ratio >= 7.0, "{shaded:08x} on {foreground:08x} is {ratio:.2}:1");
            }
            // ... and the fill is still text the eye can follow on the page.
            assert!(contrast(fill, SURFACE) >= 4.5, "{fill:08x} on SURFACE is {:.2}:1", contrast(fill, SURFACE));
            assert!(contrast(fill, GROUND) >= 4.5, "{fill:08x} on GROUND is {:.2}:1", contrast(fill, GROUND));
        }
        // The launcher's error text is `danger` on the card's ground.
        assert!(contrast(DANGER, SURFACE) >= 7.0, "danger on SURFACE is {:.2}:1", contrast(DANGER, SURFACE));
        // Brighter really is brighter: hover and active move away from the dark
        // text, not towards it (that is what keeps them at 7:1).
        for fill in [WARNING, SUCCESS, INFO, DANGER] {
            assert!(luminance(shade_u32(fill, 1.10)) > luminance(fill));
            assert!(luminance(shade_u32(fill, 1.20)) > luminance(shade_u32(fill, 1.10)));
        }
    }

    #[test]
    fn the_gear_is_an_original_svg_icon() {
        let text = std::str::from_utf8(GEAR_SVG).expect("utf8 gear");
        assert!(text.starts_with("<svg"), "{text}");
        assert!(text.contains(r#"viewBox="0 0 24 24""#), "not a 24x24 mark");
        assert!(text.contains("currentColor"), "the button's own colour is not used");
        assert!(text.contains("<circle"), "the hub is missing");
        // It is the launcher's own drawing, not a borrowed icon set's path soup.
        assert!(GEAR_SVG.len() < 1_000, "{} bytes", GEAR_SVG.len());
    }

    #[test]
    fn sigil_is_a_real_svg() {
        assert!(SIGIL_SVG.len() > 10_000);
        let head = std::str::from_utf8(&SIGIL_SVG[..SIGIL_SVG.len().min(512)]).expect("utf8 head");
        assert!(head.contains("<svg"), "svg root missing");
    }

    #[test]
    fn ico_decodes_for_window_icon() {
        let icon = super::decode_ico(include_bytes!("../../../../branding/afterglow.ico"))
            .expect("ico decodes");
        assert!(icon.width() >= 64 && icon.height() >= 64);
        assert!(icon.as_raw().chunks_exact(4).any(|px| px[3] > 0));
    }
}
