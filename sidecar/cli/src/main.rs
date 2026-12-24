//! frank-sidecar: FRANK DOS sidecars from the console.
mod term;

use std::path::Path;
use std::process::ExitCode;
use std::sync::mpsc;
use std::time::{Duration, Instant};

use sidecar_core::engine::{self, Event, Session, Status};
use sidecar_core::frk;
use sidecar_core::source::{Program, Source};

const HELP: &str = "\
frank-sidecar - makes .FRK sidecars for FRANK DOS

A sidecar is a DOS program's code, translated for the board beforehand.
The program runs here once and what it uses is recorded, so play the parts
that should be fast. NAME.FRK then goes beside NAME.EXE on the card.

  frank-sidecar list PLACE               the programs there, and their sidecars
  frank-sidecar make PLACE [PROGRAM] [options] [-- ARGUMENTS]
  frank-sidecar info FILE.FRK            what a sidecar has in it

PLACE is a folder, an .EXE or .COM, or a hard disk image (386/hdd1.img of the
SD card). PROGRAM is its name, with its folder if there is more than one.
ARGUMENTS go to the program (wolf3d: tedlevel 1).

  -p, --play          show the game in this terminal and play it: Ctrl+] saves
                      the sidecar and ends, Ctrl+\\ ends without it (needs 24-bit
                      colour; best at 160x50 or more). The default on a terminal
                      when neither --time nor --keys is given
  -t, --time SECS     end after SECS and save (default 60 without --play)
  -k, --keys KEYS     type by itself: 'SECS:TEXT|SECS:TEXT|...', SECS after the
                      start; \\r is Enter, {N} a Linux key code ({103} up,
                      {108} down, {105} left, {106} right, {1} Esc, {57} Space)
  -o, --output FILE   write the sidecar there, not beside the program

The board needs Sidecars On in Setup (Ctrl+Alt+F12; the default), and firmware with the same
translator (this one's: ";

fn main() -> ExitCode {
    engine::run_if_engine();
    let args: Vec<String> = std::env::args().skip(1).collect();
    let r = match args.first().map(String::as_str) {
        Some("list") if args.len() == 2 => list(&args[1]),
        Some("info") if args.len() == 2 => info(&args[1]),
        Some("make") if args.len() >= 2 => make(&args[1..]),
        Some("-V" | "--version") => {
            println!("frank-sidecar {} (translator {:08x})", env!("CARGO_PKG_VERSION"), frk::translator());
            Ok(())
        }
        Some("-h" | "--help") | None => {
            println!("{HELP}{:08x}).", frk::translator());
            Ok(())
        }
        _ => Err("see frank-sidecar --help".into()),
    };
    match r {
        Ok(()) => ExitCode::SUCCESS,
        Err(e) => {
            eprintln!("frank-sidecar: {e}");
            ExitCode::FAILURE
        }
    }
}

fn describe(i: &frk::Info) -> String {
    let old = if i.current { "" } else { ", for other firmware: make it again" };
    format!("{} blocks, {} KB{old}", i.blocks, i.bytes / 1024)
}

fn list(place: &str) -> Result<(), String> {
    let (src, _) = Source::open(Path::new(place))?;
    let all = src.programs()?;
    let w = all.iter().map(|p| p.path.len()).max().unwrap_or(0);
    for p in &all {
        let s = p.sidecar.as_ref().map(|i| format!("  sidecar: {}", describe(i))).unwrap_or_default();
        println!("{:w$}  {:>7} KB{s}", p.path, p.size.div_ceil(1024));
    }
    if all.is_empty() {
        return Err(format!("{place}: no .EXE or .COM there"));
    }
    Ok(())
}

fn info(file: &str) -> Result<(), String> {
    let i = frk::info(&std::fs::read(file).map_err(|e| format!("{file}: {e}"))?)?;
    println!("{file}: {}, translator {:08x}", describe(&i), i.translator);
    Ok(())
}

fn make(args: &[String]) -> Result<(), String> {
    let (mut words, mut dos_args) = (Vec::new(), String::new());
    let (mut play, mut secs, mut keys, mut output) = (false, None, String::new(), None);
    let mut it = args.iter();
    while let Some(a) = it.next() {
        let mut value = || it.next().cloned().ok_or(format!("{a}: what?"));
        match a.as_str() {
            "-p" | "--play" => play = true,
            "-t" | "--time" => secs = Some(value()?.parse::<f64>().map_err(|e| format!("{a}: {e}"))?),
            "-k" | "--keys" => keys = value()?,
            "-o" | "--output" => output = Some(value()?),
            "--" => {
                dos_args = it.by_ref().cloned().collect::<Vec<_>>().join(" ");
            }
            _ if a.starts_with('-') => return Err(format!("{a}? see frank-sidecar --help")),
            _ => words.push(a.clone()),
        }
    }
    let (src, preset) = Source::open(Path::new(&words[0]))?;
    let prog = match words.get(1).cloned().or(preset) {
        Some(name) => src.find(&name)?,
        None => {
            let mut all = src.programs()?;
            match all.len() {
                1 => all.remove(0),
                0 => return Err(format!("{}: no .EXE or .COM there", words[0])),
                _ => return Err(format!("which program? see frank-sidecar list {}", words[0])),
            }
        }
    };
    let mut script = parse_keys(&keys)?;
    let tty = term::is_tty();
    if play && !tty {
        return Err("--play needs a terminal".into());
    }
    play |= tty && secs.is_none() && keys.is_empty();
    let limit = secs.or(if play { None } else { Some(60.0) });

    let (tx, rx) = mpsc::sync_channel(8);
    let session = Session::start(&src, &prog, &dos_args, move |e| {
        // (pictures and status may be dropped, the end not)
        match e {
            Event::Done(_) => drop(tx.send(e)),
            Event::Sound(_) => {}
            _ => drop(tx.try_send(e)),
        }
    })?;
    if !play {
        eprintln!("{}: running, {} s", prog.path, limit.unwrap_or(0.0));
    }
    let mut screen = if play { Some(term::Screen::new(&prog.path)?) } else { None };
    let t0 = Instant::now();
    let (mut finishing, mut shown) = (false, Instant::now());
    let mut status = Status::default();
    let data = loop {
        match rx.recv_timeout(Duration::from_millis(5)) {
            Ok(Event::Done(r)) => break r,
            Ok(Event::Status(s)) => status = s,
            Ok(Event::Picture(p)) => {
                if let Some(s) = &mut screen {
                    s.draw(&p, &status, t0.elapsed());
                }
            }
            Ok(Event::Sound(_)) | Err(mpsc::RecvTimeoutError::Timeout) => {}
            Err(mpsc::RecvTimeoutError::Disconnected) => break Err("the engine is gone".into()),
        }
        let t = t0.elapsed().as_secs_f64();
        while script.first().is_some_and(|k| k.0 <= t) {
            session.text(&script.remove(0).1);
        }
        if let Some(s) = &mut screen {
            match s.input(&session) {
                term::Input::None => {}
                term::Input::Save if !finishing => {
                    finishing = true;
                    session.finish();
                }
                term::Input::Save => {}
                term::Input::Cancel => session.cancel(),
            }
        } else if shown.elapsed().as_secs() >= 10 {
            shown = Instant::now();
            eprintln!("  {t:.0} s, {} blocks, {:.1} MIPS", status.blocks, status.mips);
        }
        if !finishing && limit.is_some_and(|l| t >= l) {
            finishing = true;
            session.finish();
        }
    };
    drop(screen);
    let data = data?;
    let info = frk::info(&data)?;
    let at = match output {
        Some(f) => std::fs::write(&f, &data).map(|_| f.clone()).map_err(|e| format!("{f}: {e}"))?,
        None => save(&src, &prog, &data)?,
    };
    println!("{at}: {}", describe(&info));
    if info.bytes > 1534 * 1024 {
        println!("(more than the board's 1534 KB store: the code that ran most is what it loads)");
    }
    Ok(())
}

/// Beside the program; if that can't be written, here.
fn save(src: &Source, prog: &Program, data: &[u8]) -> Result<String, String> {
    src.save(prog, data).or_else(|e| {
        let here = prog.sidecar_name();
        std::fs::write(&here, data).map_err(|_| e.clone())?;
        eprintln!("frank-sidecar: {e}; written here instead");
        Ok(here)
    })
}

fn parse_keys(s: &str) -> Result<Vec<(f64, String)>, String> {
    let mut v = s
        .split('|')
        .filter(|x| !x.is_empty())
        .map(|x| {
            let (t, k) = x.split_once(':').ok_or(format!("--keys: '{x}' is not SECS:TEXT"))?;
            Ok((t.trim().parse().map_err(|_| format!("--keys: '{t}' is not a number of seconds"))?, k.to_string()))
        })
        .collect::<Result<Vec<(f64, String)>, String>>()?;
    v.sort_by(|a, b| a.0.total_cmp(&b.0));
    Ok(v)
}
