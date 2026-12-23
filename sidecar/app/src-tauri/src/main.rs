// No console window on Windows, in debug builds either (a GUI app)
#![cfg_attr(windows, windows_subsystem = "windows")]

//! FRANK Sidecar: play a DOS game once in the window, get its .FRK sidecar.

use std::path::{Path, PathBuf};
use std::sync::Mutex;

use serde::Serialize;
use sidecar_core::engine::{self, Event, Session};
use sidecar_core::frk;
use sidecar_core::source::{Program, Source};
use tauri::ipc::{Channel, InvokeResponseBody};
use tauri::{AppHandle, Emitter, Manager, State};
use tauri_plugin_dialog::DialogExt;

/// What the running program (or the last one) leaves.
struct Job {
    source: Source,
    program: Program,
    session: Option<Session>,
    data: Option<Vec<u8>>,
}

#[derive(Default)]
struct App(Mutex<Option<Job>>);

#[derive(Serialize)]
struct Place {
    path: String,
    name: String,
    image: bool,
    programs: Vec<Program>,
    preset: Option<String>,
}

#[derive(Serialize, Clone)]
struct Done {
    sidecar: Option<frk::Info>,
    error: Option<String>,
}

#[tauri::command]
async fn open_place(path: PathBuf) -> Result<Place, String> {
    let (src, preset) = Source::open(&path)?;
    let programs = src.programs()?;
    let at = src.path();
    Ok(Place {
        name: at.file_name().map_or_else(|| at.display().to_string(), |n| n.to_string_lossy().into_owned()),
        path: at.display().to_string(),
        image: matches!(src, Source::Image(_)),
        programs,
        preset,
    })
}

/// The system's dialog: a folder, or a program or disk image.
#[tauri::command]
async fn choose(app: AppHandle, folder: bool) -> Option<String> {
    let d = app.dialog().file();
    let f = if folder {
        d.blocking_pick_folder()
    } else {
        d.add_filter("DOS programs and disk images", &["exe", "com", "img", "ima", "vhd", "EXE", "COM", "IMG"])
            .add_filter("All files", &["*"])
            .blocking_pick_file()
    };
    Some(f?.into_path().ok()?.display().to_string())
}

/// Runs a program; `media` gets its pictures and sound, a type byte ahead.
#[tauri::command]
async fn start(
    app: AppHandle,
    state: State<'_, App>,
    place: PathBuf,
    program: String,
    args: String,
    media: Channel<InvokeResponseBody>,
) -> Result<(), String> {
    let mut job = state.0.lock().unwrap();
    if let Some(s) = job.take().and_then(|j| j.session) {
        s.cancel();
    }
    let (source, _) = Source::open(&place)?;
    let program = source.find(&program)?;
    let session = Session::start(&source, &program, &args, move |e| {
        let raw = |t: u8, mut b: Vec<u8>| {
            b.push(t); // (behind the data: the pixels stay aligned)
            let _ = media.send(InvokeResponseBody::Raw(b));
        };
        match e {
            Event::Picture(b) => raw(b'F', b),
            Event::Sound(b) => raw(b'A', b),
            Event::Status(s) => drop(app.emit("status", s)),
            Event::Done(Err(e)) if e == "cancelled" => {}
            Event::Done(r) => {
                let info = r.as_ref().map_err(String::clone).and_then(|d| frk::info(d));
                if let Some(j) = app.state::<App>().0.lock().unwrap().as_mut() {
                    j.session = None;
                    j.data = r.ok();
                }
                let _ = app.emit("done", Done { sidecar: info.clone().ok(), error: info.err() });
            }
        }
    })?;
    *job = Some(Job { source, program, session: Some(session), data: None });
    Ok(())
}

fn with_session(state: &State<App>, f: impl FnOnce(&Session)) {
    if let Some(s) = state.0.lock().unwrap().as_ref().and_then(|j| j.session.as_ref()) {
        f(s);
    }
}

#[tauri::command]
fn key(state: State<App>, code: u16, down: bool) {
    with_session(&state, |s| s.key(code, down));
}

#[tauri::command]
fn mouse(state: State<App>, dx: i32, dy: i32, buttons: u8) {
    with_session(&state, |s| s.mouse(dx, dy, buttons));
}

#[tauri::command]
fn finish(state: State<App>) {
    with_session(&state, |s| s.finish());
}

#[tauri::command]
fn cancel(state: State<App>) {
    if let Some(s) = state.0.lock().unwrap().take().and_then(|j| j.session) {
        s.cancel();
    }
}

/// The recorded sidecar beside its program, or where the user says.
#[tauri::command]
async fn save(app: AppHandle, state: State<'_, App>, elsewhere: bool) -> Result<Option<String>, String> {
    let name = match state.0.lock().unwrap().as_ref() {
        Some(j) => j.program.sidecar_name(),
        None => return Err("nothing recorded".into()),
    };
    let to = if elsewhere {
        match app.dialog().file().set_file_name(&name).blocking_save_file().and_then(|f| f.into_path().ok()) {
            Some(p) => Some(p),
            None => return Ok(None),
        }
    } else {
        None
    };
    let job = state.0.lock().unwrap();
    let j = job.as_ref().ok_or("nothing recorded")?;
    let data = j.data.as_ref().ok_or("nothing recorded")?;
    match to {
        Some(p) => write(&p, data).map(Some),
        None => j.source.save(&j.program, data).map(Some),
    }
}

fn write(p: &Path, data: &[u8]) -> Result<String, String> {
    std::fs::write(p, data).map_err(|e| format!("{}: {e}", p.display()))?;
    Ok(p.display().to_string())
}

#[tauri::command]
fn about() -> String {
    format!("{} · translator {:08x}", env!("CARGO_PKG_VERSION"), frk::translator())
}

/// The self-test (feature selftest): its script for the page.
#[tauri::command]
fn selftest() -> Option<String> {
    if cfg!(feature = "selftest") { std::fs::read_to_string(std::env::var_os("SIDECAR_TEST")?).ok() } else { None }
}

/// What the self-test found, into the script's folder.
#[tauri::command]
fn selftest_put(name: String, text: String, app: AppHandle) {
    if let (true, Some(t)) = (cfg!(feature = "selftest"), std::env::var_os("SIDECAR_TEST")) {
        let _ = std::fs::write(Path::new(&t).with_file_name(&name), text);
        if name == "end" {
            app.exit(0);
        }
    }
}

fn main() {
    engine::run_if_engine();
    tauri::Builder::default()
        .plugin(tauri_plugin_dialog::init())
        .manage(App::default())
        .invoke_handler(tauri::generate_handler![
            open_place, choose, start, key, mouse, finish, cancel, save, about, selftest, selftest_put
        ])
        .run(tauri::generate_context!())
        .expect("the window can't be opened");
}
