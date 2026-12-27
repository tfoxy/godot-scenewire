//! Keeps the module that holds this code loaded for the life of the process. A name lookup cannot be
//! stopped, so its thread may still be running when its session and the owner are gone, and it
//! returns into this code.

use std::sync::Once;

/// Pins the module, once. A failure is ignored: code linked into an executable is never unloaded.
pub(super) fn module() {
    static PINNED: Once = Once::new();
    PINNED.call_once(pin);
}

#[cfg(unix)]
fn pin() {
    let mut info = std::mem::MaybeUninit::<libc::Dl_info>::zeroed();
    // SAFETY: dladdr fills `info` when it answers non-zero, and its file name is the loader's own
    // string, which lasts as long as the module. The handle dlopen gives is never closed.
    unsafe {
        if libc::dladdr(module as *const libc::c_void, info.as_mut_ptr()) == 0 {
            return;
        }
        let name = info.assume_init().dli_fname;
        if !name.is_null() {
            libc::dlopen(name, libc::RTLD_NOW | libc::RTLD_NOLOAD | libc::RTLD_NODELETE);
        }
    }
}

#[cfg(windows)]
fn pin() {
    const PIN: u32 = 0x1;
    const FROM_ADDRESS: u32 = 0x4;
    #[link(name = "kernel32")]
    extern "system" {
        fn GetModuleHandleExW(flags: u32, address: *const u16, module: *mut *mut std::ffi::c_void) -> i32;
    }
    let mut handle = std::ptr::null_mut();
    // SAFETY: with FROM_ADDRESS the second argument is an address in the module, not a string.
    unsafe { GetModuleHandleExW(FROM_ADDRESS | PIN, module as *const u16, &mut handle) };
}
