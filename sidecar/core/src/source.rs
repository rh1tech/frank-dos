//! Where a DOS program comes from and where its sidecar goes back to: a
//! folder on this computer (or on the SD card), or a hard disk image
//! (frank-dos's 386/*.img). The original files are only read; the engine
//! gets a copy, and the one file written is NAME.FRK beside NAME.EXE.
use std::fs::{self, File, OpenOptions};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};

use fscommon::{BufStream, StreamSlice};
use serde::Serialize;

use crate::frk::{self, Info};
use crate::Result;

type Fat = fatfs::FileSystem<BufStream<StreamSlice<File>>>;

#[derive(Serialize, Clone, Debug)]
pub struct Program {
    /// from the source's root, '/' between the names
    pub path: String,
    pub size: u64,
    pub sidecar: Option<Info>,
}

impl Program {
    pub fn name(&self) -> &str {
        self.path.rsplit('/').next().unwrap()
    }
    fn dir(&self) -> &str {
        self.path.rsplit_once('/').map_or("", |(d, _)| d)
    }
    pub fn sidecar_name(&self) -> String {
        format!("{}.FRK", self.name().rsplit_once('.').map_or(self.name(), |(b, _)| b).to_uppercase())
    }
    pub fn sidecar_path(&self) -> String {
        if self.dir().is_empty() { self.sidecar_name() } else { format!("{}/{}", self.dir(), self.sidecar_name()) }
    }
}

pub enum Source {
    Folder(PathBuf),
    Image(PathBuf),
}

fn is_program(name: &str) -> bool {
    let n = name.to_ascii_uppercase();
    !n.starts_with('.') && (n.ends_with(".EXE") || n.ends_with(".COM"))
}

/// A name as DOS takes it: 8.3, upper case, its own characters.
fn dos_name(name: &str) -> String {
    let up = name.to_uppercase();
    let (b, e) = up.rsplit_once('.').unwrap_or((&up, ""));
    let ok = |s: &str, n: usize| -> String {
        s.chars().filter(|c| c.is_ascii_alphanumeric() || "_-~!@#$%^&(){}'`".contains(*c)).take(n).collect()
    };
    let (b, e) = (ok(b, 8), ok(e, 3));
    let b = if b.is_empty() { "GAME".into() } else { b };
    if e.is_empty() { b } else { format!("{b}.{e}") }
}

fn err<T, E: std::fmt::Display>(what: impl std::fmt::Display, r: std::result::Result<T, E>) -> Result<T> {
    r.map_err(|e| format!("{what}: {e}"))
}

/// The whole path, so that a folder has its name even as "."
fn full(path: &Path) -> Result<PathBuf> {
    let p = err(path.display(), fs::canonicalize(path))?;
    // (Windows's own spelling of it, \\?\C:\..., is for nobody to read)
    Ok(p.to_str().and_then(|s| s.strip_prefix(r"\\?\")).filter(|s| !s.starts_with("UNC")).map(PathBuf::from).unwrap_or(p))
}

impl Source {
    /// A folder, a disk image, or a program (its folder; the program's path
    /// in it is the second value).
    pub fn open(path: &Path) -> Result<(Source, Option<String>)> {
        let meta = err(path.display(), fs::metadata(path))?;
        if meta.is_dir() {
            return Ok((Source::Folder(full(path)?), None));
        }
        let name = path.file_name().unwrap_or_default().to_string_lossy().into_owned();
        if is_program(&name) {
            let dir = full(path)?;
            return Ok((Source::Folder(dir.parent().unwrap().to_owned()), Some(name)));
        }
        open_fat(path, false)?;
        Ok((Source::Image(path.to_owned()), None))
    }

    pub fn path(&self) -> &Path {
        match self {
            Source::Folder(p) | Source::Image(p) => p,
        }
    }

    pub fn programs(&self) -> Result<Vec<Program>> {
        let mut v = Vec::new();
        match self {
            Source::Folder(p) => scan_folder(p, "", 0, &mut v)?,
            Source::Image(p) => {
                let fat = open_fat(p, false)?;
                scan_fat(&fat.root_dir(), "", 0, &mut v)?;
            }
        }
        v.sort_by_key(|p: &Program| p.path.to_lowercase());
        Ok(v)
    }

    pub fn find(&self, path: &str) -> Result<Program> {
        let want = path.replace('\\', "/").to_lowercase();
        let want = want.trim_start_matches("c:").trim_start_matches('/');
        let all = self.programs()?;
        let mut hit: Vec<_> = all.iter().filter(|p| p.path.to_lowercase() == want).collect();
        if hit.is_empty() {
            hit = all.iter().filter(|p| p.name().to_lowercase() == want).collect();
        }
        match hit.len() {
            1 => Ok(hit[0].clone()),
            0 => Err(format!("{path}: not in {}", self.path().display())),
            _ => Err(format!("{path}: more than one, give its folder too")),
        }
    }

    /// The machine's disk for `prog` in `work`: the engine's arguments. DOS
    /// starts the program by itself (AUTOEXEC.BAT) and the engine stops when
    /// it ends.
    pub fn prepare(&self, prog: &Program, args: &str, work: &Path) -> Result<Vec<String>> {
        let sd = work.join("sd");
        err("work folder", fs::create_dir_all(&sd))?;
        let mut a = vec!["-sd".to_string(), "sd".to_string()];
        let dir;
        match self {
            Source::Folder(root) => {
                // (the program's top folder, not everything beside it)
                let (from, to, below) = match prog.path.split_once('/') {
                    Some((top, rest)) => (root.join(top), dos_name(top), rest.rsplit_once('/').map(|x| x.0)),
                    None => {
                        let n = root.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
                        (root.clone(), dos_name(&n), None)
                    }
                };
                copy_dir(&from, &sd.join(&to), 0)?;
                dir = match below {
                    Some(b) => format!("{to}\\{}", b.split('/').map(dos_name).collect::<Vec<_>>().join("\\")),
                    None => to,
                };
                err("AUTOEXEC.BAT", fs::write(sd.join("AUTOEXEC.BAT"), autoexec(&dir, prog, args)))?;
                a.push("-sdboot".into());
            }
            Source::Image(img) => {
                err("work folder", fs::create_dir_all(sd.join("386")))?;
                let copy = sd.join("386/disk.img");
                err(img.display(), fs::copy(img, &copy))?;
                dir = prog.dir().replace('/', "\\");
                let fat = open_fat(&copy, true)?;
                write_fat(&fat, "AUTOEXEC.BAT", autoexec(&dir, prog, args).as_bytes())?;
                err("disk copy", fat.unmount())?;
                a.extend(["-hda".into(), "386/disk.img".into()]);
            }
        }
        Ok(a)
    }

    /// The sidecar beside its program.
    pub fn save(&self, prog: &Program, data: &[u8]) -> Result<String> {
        match self {
            Source::Folder(root) => {
                let p = root.join(prog.sidecar_path());
                err(p.display(), fs::write(&p, data))?;
                Ok(p.display().to_string())
            }
            Source::Image(img) => {
                let fat = open_fat(img, true)?;
                write_fat(&fat, &prog.sidecar_path(), data)?;
                err(img.display(), fat.unmount())?;
                Ok(format!("{} in {}", prog.sidecar_path().replace('/', "\\"), img.display()))
            }
        }
    }
}

fn autoexec(dir: &str, prog: &Program, args: &str) -> String {
    let go = if dir.is_empty() { String::new() } else { format!("cd \\{dir}\r\n") };
    format!(
        "@echo off\r\nprompt $p$g\r\npath C:\\;C:\\DOS\r\nset BLASTER=A220 I5 D1 H5 T6\r\nc:\r\n{go}{} {}\r\n",
        dos_name(prog.name()),
        args.trim()
    )
}

const DEPTH: usize = 3;

fn scan_folder(dir: &Path, at: &str, depth: usize, v: &mut Vec<Program>) -> Result<()> {
    for e in err(dir.display(), fs::read_dir(dir))?.flatten() {
        let name = e.file_name().to_string_lossy().into_owned();
        let path = if at.is_empty() { name.clone() } else { format!("{at}/{name}") };
        let Ok(meta) = fs::metadata(e.path()) else { continue };
        if meta.is_dir() {
            if depth < DEPTH && !name.starts_with('.') {
                // (a folder that can't be read is left out, not the end of it)
                let _ = scan_folder(&e.path(), &path, depth + 1, v);
            }
        } else if is_program(&name) {
            let mut p = Program { path, size: meta.len(), sidecar: None };
            p.sidecar = File::open(dir.join(p.sidecar_name())).ok().and_then(|f| head(f));
            v.push(p);
        }
    }
    Ok(())
}

fn head(mut f: impl Read + Seek) -> Option<Info> {
    let mut h = [0u8; 40];
    f.read_exact(&mut h).ok()?;
    let mut i = frk::info(&h).ok()?;
    i.bytes = f.seek(SeekFrom::End(0)).ok()?;
    Some(i)
}

fn copy_dir(from: &Path, to: &Path, depth: usize) -> Result<()> {
    err(to.display(), fs::create_dir_all(to))?;
    for e in err(from.display(), fs::read_dir(from))?.flatten() {
        let name = e.file_name().to_string_lossy().into_owned();
        if name.starts_with('.') || name.to_uppercase().ends_with(".FRK") {
            continue;
        }
        let Ok(meta) = fs::metadata(e.path()) else { continue };
        let dst = to.join(dos_name(&name));
        if meta.is_dir() {
            if depth < 8 {
                copy_dir(&e.path(), &dst, depth + 1)?;
            }
        } else {
            err(e.path().display(), fs::copy(e.path(), &dst))?;
            // (the game writes into its copy, whatever the original allows)
            #[allow(clippy::permissions_set_readonly_false)]
            if meta.permissions().readonly() {
                let mut p = meta.permissions();
                p.set_readonly(false);
                let _ = fs::set_permissions(&dst, p);
            }
        }
    }
    Ok(())
}

// ---------------------------------------------------------------- disk images

/// The first FAT partition of an image (or an image that is one FAT volume).
fn open_fat(path: &Path, write: bool) -> Result<Fat> {
    let mut f = err(path.display(), OpenOptions::new().read(true).write(write).open(path))?;
    let len = err(path.display(), f.seek(SeekFrom::End(0)))?;
    let mut b = [0u8; 512];
    err(path.display(), f.seek(SeekFrom::Start(0)).and_then(|_| f.read_exact(&mut b)))?;
    let bad = || format!("{}: not a disk image with a FAT partition", path.display());
    if b[510..] != [0x55, 0xaa] {
        return Err(bad());
    }
    let w32 = |at: usize| u32::from_le_bytes(b[at..at + 4].try_into().unwrap()) as u64;
    let mut range = None;
    for k in 0..4 {
        let e = 446 + 16 * k;
        if matches!(b[e + 4], 0x01 | 0x04 | 0x06 | 0x0b | 0x0c | 0x0e) && (b[e] & 0x7f) == 0 {
            let (at, n) = (w32(e + 8) * 512, w32(e + 12) * 512);
            if at > 0 && n > 0 && at < len {
                range = Some((at, (at + n).min(len)));
                break;
            }
        }
    }
    // (no partition table: the FAT volume itself)
    let volume = matches!(b[0], 0xeb | 0xe9) && b[11..13] == [0, 2];
    let (from, to) = range.or(volume.then_some((0, len))).ok_or_else(bad)?;
    let s = err(path.display(), StreamSlice::new(f, from, to))?;
    err(path.display(), fatfs::FileSystem::new(BufStream::new(s), fatfs::FsOptions::new()))
}

type FatDir<'a> = fatfs::Dir<'a, BufStream<StreamSlice<File>>>;

fn scan_fat(dir: &FatDir, at: &str, depth: usize, v: &mut Vec<Program>) -> Result<()> {
    for e in dir.iter().flatten() {
        // (DOS's name: what the machine will call it)
        let name = e.short_file_name();
        if name == "." || name == ".." || name.starts_with('.') {
            continue;
        }
        let path = if at.is_empty() { name.clone() } else { format!("{at}/{name}") };
        if e.is_dir() {
            if depth < DEPTH {
                scan_fat(&e.to_dir(), &path, depth + 1, v)?;
            }
        } else if is_program(&name) {
            let mut p = Program { path, size: e.len(), sidecar: None };
            p.sidecar = dir.open_file(&p.sidecar_name()).ok().and_then(|f| head(f));
            v.push(p);
        }
    }
    Ok(())
}

fn write_fat(fat: &Fat, path: &str, data: &[u8]) -> Result<()> {
    let free = err("disk image", fat.stats())?;
    let old = fat.root_dir().open_file(path).ok().and_then(|mut f| f.seek(SeekFrom::End(0)).ok()).unwrap_or(0);
    if (free.free_clusters() as u64) * free.cluster_size() as u64 + old < data.len() as u64 {
        return Err(format!("{path}: no room on the disk image ({} KB needed)", data.len() / 1024));
    }
    let mut f = err(path, fat.root_dir().create_file(path))?;
    err(path, f.truncate())?;
    err(path, f.write_all(data))?;
    err(path, f.flush())
}
