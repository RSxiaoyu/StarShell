//! Unified session transport abstraction (`SoftPTY` / `SSH` / `Mosh` / `vsock`).

#[cfg(feature = "softpty")]
use core::ffi::{c_char, c_int, c_void};
#[cfg(feature = "softpty")]
use std::ffi::CString;

use thiserror::Error;

/// Errors emitted by a session transport driver.
#[derive(Debug, Error)]
pub enum TransportError {
    #[error("transport closed")]
    Closed,
    #[error("failed to spawn session: {0}")]
    SpawnFailed(String),
    #[error("i/o failure: {0}")]
    Io(#[from] std::io::Error),
}

/// Backend-agnostic terminal session driver trait.
pub trait SessionDriver: Send {
    fn write_input(&mut self, data: &[u8]) -> Result<usize, TransportError>;
    fn read_output(&mut self, buf: &mut [u8]) -> Result<usize, TransportError>;
    fn resize(&mut self, cols: u16, rows: u16) -> Result<(), TransportError>;
    fn send_signal(&mut self, sig: i32) -> Result<(), TransportError>;
    /// Reaps an already-exited child without blocking. Returns true when the child was collected.
    fn try_reap(&mut self) -> bool {
        false
    }
}

#[cfg(feature = "softpty")]
unsafe extern "C" {
    fn starshell_set_files_dir(files_dir: *const c_char);
    fn starshell_session_spawn(
        so_path: *const c_char,
        symbol_name: *const c_char,
        argv: *const *const c_char,
        cols: u16,
        rows: u16,
    ) -> *mut c_void;
    fn starshell_session_spawn_elf(
        elf_path: *const c_char,
        argv: *const *const c_char,
        cols: u16,
        rows: u16,
    ) -> *mut c_void;
    fn starshell_session_read(sess: *mut c_void, buf: *mut u8, cap: usize) -> isize;
    fn starshell_session_write(sess: *mut c_void, buf: *const u8, len: usize) -> isize;
    fn starshell_session_resize(sess: *mut c_void, cols: u16, rows: u16) -> c_int;
    fn starshell_session_signal(sess: *mut c_void, sig: c_int) -> c_int;
    fn starshell_session_fd(sess: *mut c_void) -> c_int;
    fn starshell_session_reap(sess: *mut c_void) -> c_int;
    fn starshell_session_close(sess: *mut c_void);
}

/// Injects the app-private `filesDir` from ArkTS into `procmgr`.
#[cfg(feature = "softpty")]
pub fn set_files_dir(files_dir: &str) {
    if let Ok(c_dir) = CString::new(files_dir) {
        unsafe { starshell_set_files_dir(c_dir.as_ptr()) };
    }
}

/// Local `SoftPTY` session driver backed by C11 `procmgr` (`socketpair` + `fork` + `dlopen`).
#[cfg(feature = "softpty")]
pub struct SoftPtyDriver {
    raw: *mut c_void,
}

// SAFETY: `SoftPtyDriver` owns its `starshell_session_t*` exclusively and is guarded by `Mutex`.
#[cfg(feature = "softpty")]
unsafe impl Send for SoftPtyDriver {}

#[cfg(feature = "softpty")]
impl SoftPtyDriver {
    /// Spawns a bundled `.so` applet (e.g. `libmksh.so` / `starshell_mksh_main`).
    pub fn spawn(
        so_name: &str,
        symbol_name: &str,
        args: &[&str],
        cols: u16,
        rows: u16,
    ) -> Result<Self, TransportError> {
        let c_so = CString::new(so_name).map_err(|e| TransportError::SpawnFailed(e.to_string()))?;
        let c_sym =
            CString::new(symbol_name).map_err(|e| TransportError::SpawnFailed(e.to_string()))?;
        let c_args: Vec<CString> = args
            .iter()
            .filter_map(|s| CString::new(*s).ok())
            .collect();
        let mut ptrs: Vec<*const c_char> = c_args.iter().map(|s| s.as_ptr()).collect();
        ptrs.push(core::ptr::null());

        let raw = unsafe {
            starshell_session_spawn(
                c_so.as_ptr(),
                c_sym.as_ptr(),
                if args.is_empty() {
                    core::ptr::null()
                } else {
                    ptrs.as_ptr()
                },
                cols,
                rows,
            )
        };
        if raw.is_null() {
            return Err(TransportError::SpawnFailed(format!(
                "fork/socketpair failed for {so_name}:{symbol_name}"
            )));
        }
        Ok(Self { raw })
    }

    /// Spawns a staged guest ELF (e.g. the rootfs `/usr/bin/bash`) through the
    /// elfloader + patched glibc, keeping the same SoftPTY / env setup.
    pub fn spawn_elf(
        elf_path: &str,
        args: &[&str],
        cols: u16,
        rows: u16,
    ) -> Result<Self, TransportError> {
        let c_path =
            CString::new(elf_path).map_err(|e| TransportError::SpawnFailed(e.to_string()))?;
        let c_args: Vec<CString> = args
            .iter()
            .filter_map(|s| CString::new(*s).ok())
            .collect();
        let mut ptrs: Vec<*const c_char> = c_args.iter().map(|s| s.as_ptr()).collect();
        ptrs.push(core::ptr::null());

        let raw = unsafe {
            starshell_session_spawn_elf(
                c_path.as_ptr(),
                if args.is_empty() {
                    core::ptr::null()
                } else {
                    ptrs.as_ptr()
                },
                cols,
                rows,
            )
        };
        if raw.is_null() {
            return Err(TransportError::SpawnFailed(format!(
                "fork/elfload failed for {elf_path}"
            )));
        }
        Ok(Self { raw })
    }

    /// Returns the underlying SoftPTY master fd for `poll()`/`epoll()` event-driven wakeup.
    pub fn raw_fd(&self) -> Option<i32> {
        let fd = unsafe { starshell_session_fd(self.raw) };
        if fd >= 0 { Some(fd) } else { None }
    }
}

#[cfg(feature = "softpty")]
impl SessionDriver for SoftPtyDriver {
    fn write_input(&mut self, data: &[u8]) -> Result<usize, TransportError> {
        let n = unsafe { starshell_session_write(self.raw, data.as_ptr(), data.len()) };
        if n < 0 {
            Err(TransportError::Closed)
        } else {
            Ok(n as usize)
        }
    }

    fn read_output(&mut self, buf: &mut [u8]) -> Result<usize, TransportError> {
        let n = unsafe { starshell_session_read(self.raw, buf.as_mut_ptr(), buf.len()) };
        if n < 0 {
            Err(TransportError::Closed)
        } else {
            Ok(n as usize)
        }
    }

    fn resize(&mut self, cols: u16, rows: u16) -> Result<(), TransportError> {
        let rc = unsafe { starshell_session_resize(self.raw, cols, rows) };
        if rc == 0 {
            Ok(())
        } else {
            Err(TransportError::Closed)
        }
    }

    fn send_signal(&mut self, sig: i32) -> Result<(), TransportError> {
        let rc = unsafe { starshell_session_signal(self.raw, sig) };
        if rc == 0 {
            Ok(())
        } else {
            Err(TransportError::Closed)
        }
    }

    fn try_reap(&mut self) -> bool {
        unsafe { starshell_session_reap(self.raw) > 0 }
    }
}

#[cfg(feature = "softpty")]
impl Drop for SoftPtyDriver {
    fn drop(&mut self) {
        if !self.raw.is_null() {
            unsafe { starshell_session_close(self.raw) };
        }
    }
}
