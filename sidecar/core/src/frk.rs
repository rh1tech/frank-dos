//! A .FRK sidecar's header (src/xjit/xj_frk.inc: struct frk_hdr).
use serde::Serialize;

use crate::Result;

pub const MAGIC: &[u8; 4] = b"FRK1";

extern "C" {
    fn frk_host_translator() -> u32;
}

/// The translator this program was built with. The board uses a sidecar only
/// if its firmware has the same one.
pub fn translator() -> u32 {
    unsafe { frk_host_translator() }
}

#[derive(Serialize, Clone, Debug)]
pub struct Info {
    pub blocks: u32,
    pub bytes: u64,
    pub com: bool,
    pub translator: u32,
    /// made by this build's translator
    pub current: bool,
}

pub fn info(data: &[u8]) -> Result<Info> {
    let w = |at: usize| u32::from_le_bytes(data[at..at + 4].try_into().unwrap());
    if data.len() < 40 || !data.starts_with(MAGIC) || data[6] as usize != 40 {
        return Err("not a .FRK sidecar".into());
    }
    Ok(Info {
        blocks: w(28),
        bytes: data.len() as u64,
        com: data[9] == 1,
        translator: w(20),
        current: w(20) == translator(),
    })
}
