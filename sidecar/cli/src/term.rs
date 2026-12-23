//! The game in a terminal: half blocks in 24-bit colour, two pixels a cell.
use std::io::{IsTerminal, Write};
use std::time::{Duration, Instant};

use crossterm::event::{
    self, Event, KeyCode, KeyEventKind, KeyModifiers, KeyboardEnhancementFlags as Kitty, PopKeyboardEnhancementFlags,
    PushKeyboardEnhancementFlags,
};
use crossterm::{cursor, execute, terminal};

use sidecar_core::engine::{Session, Status};

pub fn is_tty() -> bool {
    std::io::stdout().is_terminal() && std::io::stdin().is_terminal()
}

pub enum Input {
    None,
    Save,
    Cancel,
}

pub struct Screen {
    name: String,
    /// the terminal reports a key's release
    releases: bool,
    /// keys to let go by themselves, and when
    held: Vec<(u16, Instant)>,
    last: Vec<u8>,
}

impl Screen {
    pub fn new(name: &str) -> Result<Self, String> {
        let go = || -> std::io::Result<bool> {
            terminal::enable_raw_mode()?;
            let releases = terminal::supports_keyboard_enhancement().unwrap_or(false);
            let mut o = std::io::stdout();
            execute!(o, terminal::EnterAlternateScreen, cursor::Hide, terminal::Clear(terminal::ClearType::All))?;
            if releases {
                execute!(o, PushKeyboardEnhancementFlags(Kitty::REPORT_EVENT_TYPES | Kitty::DISAMBIGUATE_ESCAPE_CODES))?;
            }
            Ok(releases)
        };
        let releases = go().map_err(|e| format!("terminal: {e}"))?;
        Ok(Screen { name: name.into(), releases, held: Vec::new(), last: Vec::new() })
    }

    pub fn draw(&mut self, p: &[u8], st: &Status, t: Duration) {
        let (w, h) = (u16::from_le_bytes([p[0], p[1]]) as usize, u16::from_le_bytes([p[2], p[3]]) as usize);
        let Ok((cols, rows)) = terminal::size() else { return };
        let (cols, rows) = (cols as usize, (rows as usize).saturating_sub(1));
        if rows == 0 || p.len() < 4 + 2 * w * h {
            return;
        }
        // (4:3 whatever the terminal's shape; a cell is two square pixels)
        let ph = (rows * 2).min(cols * 3 / 4);
        let pw = (ph * 4 / 3).min(cols);
        let px = |x: usize, y: usize| -> (u8, u8, u8) {
            // (an average of the source pixels, so thin text stays readable)
            let (x0, x1) = (x * w / pw, ((x + 1) * w / pw).max(x * w / pw + 1));
            let (y0, y1) = (y * h / ph, ((y + 1) * h / ph).max(y * h / ph + 1));
            let (mut r, mut g, mut b, mut n) = (0u32, 0u32, 0u32, 0u32);
            for yy in y0..y1.min(h) {
                for xx in x0..x1.min(w) {
                    let at = 4 + 2 * (yy * w + xx);
                    let v = u16::from_le_bytes([p[at], p[at + 1]]) as u32;
                    r += (v >> 11) * 255 / 31;
                    g += (v >> 5 & 63) * 255 / 63;
                    b += (v & 31) * 255 / 31;
                    n += 1;
                }
            }
            let n = n.max(1);
            ((r / n) as u8, (g / n) as u8, (b / n) as u8)
        };
        let mut o = Vec::with_capacity(pw * ph * 12);
        let left = (cols - pw) / 2;
        o.extend_from_slice(b"\x1b[?2026h"); // (the whole picture at once, where the terminal can)
        for r in 0..ph / 2 {
            let _ = write!(o, "\x1b[{};{}H", r + 1, left + 1);
            let mut was = None;
            for x in 0..pw {
                let c = (px(x, 2 * r), px(x, 2 * r + 1));
                if was != Some(c) {
                    let ((a, b, d), (e, f, g)) = c;
                    let _ = write!(o, "\x1b[38;2;{a};{b};{d};48;2;{e};{f};{g}m");
                    was = Some(c);
                }
                o.extend_from_slice("▀".as_bytes());
            }
        }
        let line = format!(
            " {}  {}:{:02}  {} blocks  {:.0} MIPS   Ctrl+] save and end   Ctrl+\\ cancel",
            self.name,
            t.as_secs() / 60,
            t.as_secs() % 60,
            st.blocks,
            st.mips
        );
        let _ = write!(o, "\x1b[0m\x1b[{};1H\x1b[7m{:cols$.cols$}\x1b[0m\x1b[?2026l", rows + 1, line);
        if o != self.last {
            let mut out = std::io::stdout().lock();
            let _ = out.write_all(&o).and_then(|_| out.flush());
            self.last = o;
        }
    }

    pub fn input(&mut self, s: &Session) -> Input {
        let now = Instant::now();
        self.held.retain(|&(k, until)| {
            if now >= until {
                s.key(k, false);
            }
            now < until
        });
        while event::poll(Duration::ZERO).unwrap_or(false) {
            let Ok(Event::Key(k)) = event::read() else { continue };
            let down = k.kind != KeyEventKind::Release;
            if down && k.modifiers.contains(KeyModifiers::CONTROL) {
                match k.code {
                    KeyCode::Char(']' | '5') => return Input::Save,
                    KeyCode::Char('\\' | '4') => return Input::Cancel,
                    _ => {}
                }
            }
            let Some((code, shift)) = linux_key(k.code) else { continue };
            let mut mods = Vec::new();
            if shift || k.modifiers.contains(KeyModifiers::SHIFT) {
                mods.push(42);
            }
            if k.modifiers.contains(KeyModifiers::CONTROL) {
                mods.push(29);
            }
            if k.modifiers.contains(KeyModifiers::ALT) {
                mods.push(56);
            }
            if self.releases {
                for m in mods {
                    s.key(m, down);
                }
                s.key(code, down);
            } else {
                // (no release is told: held a moment, and on while it repeats)
                for m in mods.into_iter().chain([code]) {
                    let until = now + Duration::from_millis(if m == code { 120 } else { 160 });
                    match self.held.iter_mut().find(|h| h.0 == m) {
                        Some(h) => h.1 = until,
                        None => {
                            s.key(m, true);
                            self.held.push((m, until));
                        }
                    }
                }
            }
        }
        Input::None
    }
}

impl Drop for Screen {
    fn drop(&mut self) {
        let mut o = std::io::stdout();
        if self.releases {
            let _ = execute!(o, PopKeyboardEnhancementFlags);
        }
        let _ = execute!(o, cursor::Show, terminal::LeaveAlternateScreen);
        let _ = terminal::disable_raw_mode();
    }
}

/// The Linux key code (and whether it takes Shift) of a terminal's key.
fn linux_key(k: KeyCode) -> Option<(u16, bool)> {
    Some(match k {
        KeyCode::Char(c) => {
            const ROWS: [(&str, &str, u16); 4] = [
                ("1234567890-=", "!@#$%^&*()_+", 2),
                ("qwertyuiop[]", "QWERTYUIOP{}", 16),
                ("asdfghjkl;'`", "ASDFGHJKL:\"~", 30),
                ("\\zxcvbnm,./", "|ZXCVBNM<>?", 43),
            ];
            if c == ' ' {
                return Some((57, false));
            }
            for (low, up, at) in ROWS {
                if let Some(i) = low.find(c) {
                    return Some((at + i as u16, false));
                }
                if let Some(i) = up.find(c) {
                    return Some((at + i as u16, true));
                }
            }
            return None;
        }
        KeyCode::Enter => (28, false),
        KeyCode::Esc => (1, false),
        KeyCode::Backspace => (14, false),
        KeyCode::Tab => (15, false),
        KeyCode::Up => (103, false),
        KeyCode::Down => (108, false),
        KeyCode::Left => (105, false),
        KeyCode::Right => (106, false),
        KeyCode::Home => (102, false),
        KeyCode::End => (107, false),
        KeyCode::PageUp => (104, false),
        KeyCode::PageDown => (109, false),
        KeyCode::Insert => (110, false),
        KeyCode::Delete => (111, false),
        KeyCode::F(n @ 1..=10) => (58 + n as u16, false),
        KeyCode::F(n @ 11..=12) => (76 + n as u16, false),
        _ => return None,
    })
}
