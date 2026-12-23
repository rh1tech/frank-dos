//! What the sidecar app and the console tool share: finding DOS programs in
//! folders and disk images (`source`), running one in the engine while its
//! code is recorded (`engine`), the .FRK file's header (`frk`).

pub mod engine;
pub mod frk;
pub mod source;

pub type Result<T> = std::result::Result<T, String>;
