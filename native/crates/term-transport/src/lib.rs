//! Unified session transport abstraction (`SoftPTY` / `SSH` / `Mosh` / `vsock`).

#[cfg(feature = "softpty")]
use core::ffi::{c_char, c_int, c_void};
#[cfg(feature = "softpty")]
use std::ffi::CString;

use thiserror::Error;

/// Input accepted from the UI but not yet written to the session. Pasted text that the
/// guest is not reading yet is buffered here instead of blocking the calling thread.
#[cfg(feature = "softpty")]
const MAX_PENDING_INPUT: usize = 8 * 1024 * 1024;

/// Errors emitted by a session transport driver.
#[derive(Debug, Error)]
pub enum TransportError {
    #[error("transport closed")]
    Closed,
    #[error("failed to spawn session: {0}")]
    SpawnFailed(String),
    #[error("i/o failure: {0}")]
    Io(#[from] std::io::Error),
    /// The output side cannot accept more buffered input right now.
    #[error("input backlog full")]
    Backpressure,
}

/// Backend-agnostic terminal session driver trait.
pub trait SessionDriver: Send {
    /// Accepts input for the session. Implementations must not block the caller:
    /// bytes that cannot be written immediately are queued.
    fn write_input(&mut self, data: &[u8]) -> Result<usize, TransportError>;
    fn read_output(&mut self, buf: &mut [u8]) -> Result<usize, TransportError>;
    fn resize(&mut self, cols: u16, rows: u16) -> Result<(), TransportError>;
    fn send_signal(&mut self, sig: i32) -> Result<(), TransportError>;
    /// Reaps an already-exited child without blocking. Returns true when the child was collected.
    fn try_reap(&mut self) -> bool {
        false
    }
    /// True while accepted input is still waiting for the pty to become writable.
    fn has_pending_input(&self) -> bool {
        false
    }
    /// Number of buffered input bytes not yet written to the session.
    fn pending_input_len(&self) -> usize {
        0
    }
    /// Best-effort flush of queued input. Must never block.
    fn flush_pending(&mut self) -> Result<(), TransportError> {
        Ok(())
    }
    /// Pollable descriptor for the render loop, when the backend has a local fd.
    fn raw_fd(&self) -> Option<i32> {
        None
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
    /// Returns the number of input bytes consumed (0 when the pty is currently not writable),
    /// or a negative value with `errno` set for fatal errors. Never blocks.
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
    /// Input the guest has not accepted yet; flushed from the render thread via `POLLOUT`.
    pending: Vec<u8>,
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
        Ok(Self {
            raw,
            pending: Vec::new(),
        })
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
        Ok(Self {
            raw,
            pending: Vec::new(),
        })
    }

    /// Returns the underlying SoftPTY master fd for `poll()`/`epoll()` event-driven wakeup.
    pub fn raw_fd(&self) -> Option<i32> {
        let fd = unsafe { starshell_session_fd(self.raw) };
        if fd >= 0 { Some(fd) } else { None }
    }

    /// Accepts input for the session without ever blocking the caller: tries a direct
    /// write first, then queues the remainder for the render thread to flush on `POLLOUT`.
    pub fn write_bytes(&mut self, data: &[u8]) -> Result<usize, TransportError> {
        if self.pending.is_empty() {
            let written = unsafe {
                starshell_session_write(self.raw, data.as_ptr(), data.len())
            };
            if written < 0 {
                return Err(TransportError::Closed);
            }
            let written = written as usize;
            if written >= data.len() {
                return Ok(written);
            }
            return self.queue_input(&data[written..]).map(|queued| written + queued);
        }
        self.flush_pending()?;
        self.queue_input(data)
    }

    /// Flushes queued input without blocking. Returns `true` when the queue is drained.
    pub fn flush_pending(&mut self) -> Result<bool, TransportError> {
        while !self.pending.is_empty() {
            let written = unsafe {
                starshell_session_write(self.raw, self.pending.as_ptr(), self.pending.len())
            };
            if written < 0 {
                self.pending.clear();
                return Err(TransportError::Closed);
            }
            let written = written as usize;
            if written == 0 {
                return Ok(false);
            }
            if written >= self.pending.len() {
                self.pending.clear();
                return Ok(true);
            }
            self.pending.drain(..written);
        }
        Ok(true)
    }

    fn queue_input(&mut self, data: &[u8]) -> Result<usize, TransportError> {
        let free = MAX_PENDING_INPUT.saturating_sub(self.pending.len());
        if data.len() > free {
            return Err(TransportError::Backpressure);
        }
        self.pending.extend_from_slice(data);
        Ok(data.len())
    }
}

#[cfg(feature = "softpty")]
impl SessionDriver for SoftPtyDriver {
    fn raw_fd(&self) -> Option<i32> {
        SoftPtyDriver::raw_fd(self)
    }

    fn write_input(&mut self, data: &[u8]) -> Result<usize, TransportError> {
        self.write_bytes(data)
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

    fn has_pending_input(&self) -> bool {
        !self.pending.is_empty()
    }

    fn pending_input_len(&self) -> usize {
        self.pending.len()
    }

    fn flush_pending(&mut self) -> Result<(), TransportError> {
        SoftPtyDriver::flush_pending(self).map(|_| ())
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