//! The engine: this program run again as host/engine.c's machine, so a DOS
//! program that crashes the emulator doesn't take the app with it.
use std::io::{BufRead, BufReader, Read, Write};
use std::path::PathBuf;
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::atomic::{AtomicU32, Ordering};
use std::sync::{Arc, Mutex};

use serde::Serialize;

use crate::source::{Program, Source};
use crate::Result;

const FLAG: &str = "--frank-engine";

extern "C" {
    fn frank_engine_main(argc: i32, argv: *mut *mut std::ffi::c_char) -> i32;
}

/// First thing in main(): when this process is the engine, it never returns.
pub fn run_if_engine() {
    let mut it = std::env::args_os();
    if it.len() < 2 || it.nth(1).as_deref() != Some(FLAG.as_ref()) {
        return;
    }
    let mut args = vec![std::ffi::CString::new("engine").unwrap()];
    args.extend(it.map(|a| std::ffi::CString::new(a.to_string_lossy().into_owned()).unwrap_or_default()));
    let mut ptrs: Vec<_> = args.iter().map(|a| a.as_ptr() as *mut _).collect();
    ptrs.push(std::ptr::null_mut());
    std::process::exit(unsafe { frank_engine_main(args.len() as i32, ptrs.as_mut_ptr()) });
}

#[derive(Serialize, Clone, Debug, Default)]
pub struct Status {
    /// blocks of code translated so far
    pub blocks: u32,
    /// million guest instructions a second
    pub mips: f32,
    /// the program is running (and recorded)
    pub running: bool,
}

pub enum Event {
    /// 16-bit width and height, then RGB565 pixels (all little endian)
    Picture(Vec<u8>),
    /// 16-bit stereo, 44.1 kHz
    Sound(Vec<u8>),
    Status(Status),
    /// It ended: the sidecar, or why there is none
    Done(Result<Vec<u8>>),
}

pub struct Session {
    child: Arc<Mutex<Child>>,
    stdin: Mutex<ChildStdin>,
    cancelled: Arc<AtomicU32>,
}

static WORK: AtomicU32 = AtomicU32::new(0);

/// A work folder, gone with its owner.
struct Work(PathBuf);
impl Drop for Work {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

impl Session {
    /// Starts `prog` with `args`; `on` gets the events on a thread of its own.
    pub fn start(src: &Source, prog: &Program, args: &str, mut on: impl FnMut(Event) + Send + 'static) -> Result<Session> {
        let work = Work(std::env::temp_dir().join(format!(
            "frank-sidecar-{}-{}",
            std::process::id(),
            WORK.fetch_add(1, Ordering::Relaxed)
        )));
        let out = work.0.join("out");
        std::fs::create_dir_all(&out).map_err(|e| format!("{}: {e}", out.display()))?;
        let mut a = src.prepare(prog, args, &work.0)?;
        a.extend(["-frk".into(), "out".into(), "-frkonly".into(), prog.name().to_uppercase()]);
        let exe = std::env::current_exe().map_err(|e| format!("this program's file: {e}"))?;
        let mut cmd = Command::new(exe);
        // (in the work folder: C's file calls would not take a Cyrillic path to it on Windows)
        cmd.arg(FLAG).args(&a).current_dir(&work.0).stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::piped());
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            cmd.creation_flags(0x0800_0000); // CREATE_NO_WINDOW
        }
        let mut child = cmd.spawn().map_err(|e| format!("engine: {e}"))?;
        let stdin = child.stdin.take().unwrap();
        let mut stdout = BufReader::with_capacity(1 << 20, child.stdout.take().unwrap());
        let stderr = child.stderr.take().unwrap();

        // (its log: the last lines say why nothing was written)
        let log = Arc::new(Mutex::new(Vec::<String>::new()));
        let keep = log.clone();
        let logger = std::thread::spawn(move || {
            let echo = std::env::var_os("FRANK_SIDECAR_LOG").is_some();
            let mut r = BufReader::new(stderr);
            let mut line = Vec::new();
            while matches!(r.read_until(b'\n', &mut line), Ok(n) if n > 0) {
                let l = String::from_utf8_lossy(&line).trim_end().to_string();
                line.clear();
                if echo {
                    eprintln!("engine: {l}");
                }
                let mut k = keep.lock().unwrap();
                if k.len() > 200 {
                    k.drain(..100);
                }
                k.push(l);
            }
        });

        let child = Arc::new(Mutex::new(child));
        let cancelled = Arc::new(AtomicU32::new(0));
        let (c2, x2) = (child.clone(), cancelled.clone());
        let file = out.join(prog.sidecar_name());
        std::thread::spawn(move || {
            let mut h = [0u8; 5];
            while stdout.read_exact(&mut h).is_ok() {
                let n = u32::from_le_bytes(h[1..].try_into().unwrap()) as usize;
                if n > 16 << 20 {
                    break;
                }
                let mut b = vec![0u8; n];
                if stdout.read_exact(&mut b).is_err() {
                    break;
                }
                on(match h[0] {
                    b'F' => Event::Picture(b),
                    b'A' => Event::Sound(b),
                    b'S' if n >= 8 => Event::Status(Status {
                        blocks: u32::from_le_bytes(b[0..4].try_into().unwrap()),
                        mips: u32::from_le_bytes(b[4..8].try_into().unwrap()) as f32 / 10.0,
                        running: n > 8,
                    }),
                    _ => continue,
                });
            }
            let _ = c2.lock().unwrap().wait();
            let _ = logger.join();
            let log = log.lock().unwrap();
            let end = if x2.load(Ordering::Relaxed) != 0 {
                Err("cancelled".into())
            } else if let Ok(data) = std::fs::read(&file) {
                Ok(data)
            } else if let Some(l) = log.iter().find(|l| l.starts_with("host: signal") || l.starts_with("PANIC")) {
                Err(format!("the machine crashed ({l})"))
            } else {
                Err("the program didn't start, so nothing was recorded".into())
            };
            drop(log);
            drop(work); // (before the last event: main() may end on it)
            on(Event::Done(end));
        });
        Ok(Session { child, stdin: Mutex::new(stdin), cancelled })
    }

    fn line(&self, l: &str) {
        let mut s = self.stdin.lock().unwrap();
        let _ = s.write_all(l.as_bytes()).and_then(|_| s.write_all(b"\n")).and_then(|_| s.flush());
    }

    /// A key by its Linux code (what the firmware's keyboard takes).
    pub fn key(&self, code: u16, down: bool) {
        self.line(&format!("{} {code}", if down { "down" } else { "up" }));
    }

    pub fn mouse(&self, dx: i32, dy: i32, buttons: u8) {
        self.line(&format!("mouse {dx} {dy} {buttons}"));
    }

    /// Text typed at the keyboard: \r is Enter, {N} a key code, {M+N} N with M held.
    pub fn text(&self, t: &str) {
        self.line(&format!("type {}", t.replace('\r', "\\r").replace('\n', "\\r")));
    }

    /// The sidecar as it is now; the program ends.
    pub fn finish(&self) {
        self.line("frk");
        self.line("quit");
    }

    pub fn cancel(&self) {
        self.cancelled.store(1, Ordering::Relaxed);
        let _ = self.child.lock().unwrap().kill();
    }
}

impl Drop for Session {
    fn drop(&mut self) {
        self.line("quit");
    }
}
