//! Small safe wrappers around the OS calls the launcher makes directly.

#[cfg(unix)]
mod imp {
    use std::ffi::{c_char, c_int, CStr};

    extern "C" {
        fn dlopen(filename: *const c_char, flags: c_int) -> *mut std::ffi::c_void;
        fn dlsym(handle: *mut std::ffi::c_void, symbol: *const c_char) -> *mut std::ffi::c_void;
        fn dlclose(handle: *mut std::ffi::c_void) -> c_int;
        fn dlerror() -> *const c_char;
        fn kill(pid: c_int, sig: c_int) -> c_int;
        #[link_name = "unlink"]
        fn c_unlink(path: *const c_char) -> c_int;
        fn access(path: *const c_char, mode: c_int) -> c_int;
        fn geteuid() -> u32;
    }

    /// A dynamic library handle; dropping it calls `dlclose`.
    pub struct LoadedLib(*mut std::ffi::c_void);

    // SAFETY: a dynamic-loader handle is process-wide and dlclose is thread-safe.
    unsafe impl Send for LoadedLib {}
    // SAFETY: symbol lookup only reads the loader's process-wide tables.
    unsafe impl Sync for LoadedLib {}

    impl LoadedLib {
        pub fn open(name: &CStr) -> Option<Self> {
            let h = unsafe { dlopen(name.as_ptr(), 2) };
            if h.is_null() { None } else { Some(Self(h)) }
        }

        pub fn sym(&self, name: &CStr) -> *mut std::ffi::c_void {
            unsafe { dlsym(self.0, name.as_ptr()) }
        }
    }

    impl Drop for LoadedLib {
        fn drop(&mut self) {
            if !self.0.is_null() {
                unsafe { dlclose(self.0) };
            }
        }
    }

    pub fn dl_error() -> String {
        let p = unsafe { dlerror() };
        if p.is_null() {
            "dynamic loader error".to_string()
        } else {
            unsafe { CStr::from_ptr(p) }.to_string_lossy().into_owned()
        }
    }

    pub fn is_root() -> bool { unsafe { geteuid() == 0 } }
    pub fn writable(path: &CStr) -> bool { unsafe { access(path.as_ptr(), 2) == 0 } }
    pub fn send_signal(pid: i32, sig: i32) -> i32 { unsafe { kill(pid as c_int, sig as c_int) as i32 } }
    pub fn unlink(path: &CStr) -> i32 { unsafe { c_unlink(path.as_ptr()) as i32 } }
}

#[cfg(windows)]
mod imp {
    use std::ffi::{c_void, CStr};
    use std::os::windows::ffi::OsStrExt;
    use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle, RawHandle};
    use std::path::{Path, PathBuf};

    #[link(name = "kernel32")]
    extern "system" {
        fn LoadLibraryA(name: *const u8) -> *mut c_void;
        fn LoadLibraryW(name: *const u16) -> *mut c_void;
        fn GetProcAddress(module: *mut c_void, name: *const u8) -> *mut c_void;
        fn FreeLibrary(module: *mut c_void) -> i32;
        fn OpenProcess(access: u32, inherit: i32, pid: u32) -> *mut c_void;
        fn WaitForSingleObject(h: *mut c_void, ms: u32) -> u32;
        fn TerminateProcess(process: *mut c_void, exit_code: u32) -> i32;
        fn CreateJobObjectW(attrs: *const c_void, name: *const u16) -> *mut c_void;
        fn SetInformationJobObject(job: *mut c_void, class: u32, info: *const c_void, len: u32) -> i32;
        fn AssignProcessToJobObject(job: *mut c_void, process: *mut c_void) -> i32;
        fn GetSystemDirectoryW(buf: *mut u16, len: u32) -> u32;
    }

    #[link(name = "iphlpapi")]
    extern "system" {
        fn GetExtendedTcpTable(
            table: *mut c_void,
            size: *mut u32,
            order: i32,
            af: u32,
            class: u32,
            reserved: u32,
        ) -> u32;
    }

    pub struct LoadedLib(*mut c_void);

    // SAFETY: a DLL module handle is process-wide and FreeLibrary is thread-safe.
    unsafe impl Send for LoadedLib {}
    // SAFETY: GetProcAddress only reads the module's exports.
    unsafe impl Sync for LoadedLib {}

    impl LoadedLib {
        pub fn open(name: &CStr) -> Option<Self> {
            let h = unsafe { LoadLibraryA(name.as_ptr().cast()) };
            if h.is_null() { None } else { Some(Self(h)) }
        }

        pub fn open_path(path: &Path) -> Option<Self> {
            let wide: Vec<u16> = path.as_os_str().encode_wide().chain(Some(0)).collect();
            let h = unsafe { LoadLibraryW(wide.as_ptr()) };
            if h.is_null() { None } else { Some(Self(h)) }
        }

        pub fn sym(&self, name: &CStr) -> *mut c_void {
            unsafe { GetProcAddress(self.0, name.as_ptr().cast()) }
        }
    }

    impl Drop for LoadedLib {
        fn drop(&mut self) {
            if !self.0.is_null() {
                unsafe { FreeLibrary(self.0) };
            }
        }
    }

    fn owned(h: *mut c_void) -> Option<OwnedHandle> {
        if h.is_null() {
            None
        } else {
            Some(unsafe { OwnedHandle::from_raw_handle(h as RawHandle) })
        }
    }

    /// A Windows job object with `KILL_ON_JOB_CLOSE`; dropping it kills the tree.
    pub struct JobObject(OwnedHandle);

    impl JobObject {
        fn new(job: OwnedHandle) -> Self { Self(job) }

        fn raw(&self) -> *mut c_void { self.0.as_raw_handle() as *mut c_void }
    }

    pub fn kill_on_close_job(child: &std::process::Child) -> Option<JobObject> {
        #[repr(C)]
        #[derive(Default)]
        struct Basic {
            per_process_user_time: i64,
            per_job_user_time: i64,
            limit_flags: u32,
            minimum_working_set_size: usize,
            maximum_working_set_size: usize,
            active_process_limit: u32,
            affinity_mask: usize,
            priority_class: u32,
            scheduling_class: u32,
        }
        #[repr(C)]
        #[derive(Default)]
        struct Limit {
            basic: Basic,
            io_info: [u64; 6],
            process_memory_limit: usize,
            job_memory_limit: usize,
            peak_process_memory_used: usize,
            peak_job_memory_used: usize,
        }
        let job = owned(unsafe { CreateJobObjectW(std::ptr::null(), std::ptr::null()) })?;
        let mut info = Limit::default();
        info.basic.limit_flags = 0x2000;
        let obj = JobObject::new(job);
        let ok = unsafe {
            SetInformationJobObject(
                obj.raw(),
                9,
                &info as *const Limit as *const c_void,
                std::mem::size_of::<Limit>() as u32,
            )
        } != 0;
        if !ok {
            return None;
        }
        let ok = unsafe { AssignProcessToJobObject(obj.raw(), child.as_raw_handle() as *mut c_void) } != 0;
        if ok { Some(obj) } else { None }
    }

    pub fn wait_process_short(pid: u32) -> Option<bool> {
        const SYNCHRONIZE: u32 = 0x0010_0000;
        const WAIT_TIMEOUT: u32 = 0x0000_0102;
        let raw = unsafe { OpenProcess(SYNCHRONIZE, 0, pid) };
        if raw.is_null() {
            return Some(false);
        }
        let h = owned(raw).unwrap();
        Some(unsafe { WaitForSingleObject(h.as_raw_handle() as *mut c_void, 0) } == WAIT_TIMEOUT)
    }

    pub fn terminate_process(pid: u32) {
        const PROCESS_TERMINATE: u32 = 0x0001;
        if let Some(h) = owned(unsafe { OpenProcess(PROCESS_TERMINATE, 0, pid) }) {
            unsafe { TerminateProcess(h.as_raw_handle() as *mut c_void, 1) };
        }
    }

    pub fn listening_tcp(port: u16) -> bool {
        const AF_INET: u32 = 2;
        const TCP_TABLE_OWNER_PID_LISTENER: u32 = 3;
        let mut size: u32 = 0;
        unsafe {
            GetExtendedTcpTable(std::ptr::null_mut(), &mut size, 0, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
        }
        let mut buf = vec![0u8; size as usize + 16384];
        let mut size = buf.len() as u32;
        let rc = unsafe {
            GetExtendedTcpTable(buf.as_mut_ptr().cast(), &mut size, 0, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0)
        };
        if rc != 0 {
            return false;
        }
        let n = u32::from_le_bytes([buf[0], buf[1], buf[2], buf[3]]) as usize;
        for i in 0..n {
            let at = 4 + i * 24;
            if at + 24 > buf.len() {
                break;
            }
            let row = &buf[at..at + 24];
            let addr = u32::from_le_bytes([row[4], row[5], row[6], row[7]]);
            let port16 = u16::from_be_bytes([row[8], row[9]]);
            let is_loop = (addr & 0xff) == 127 || addr == 0;
            if port16 == port && is_loop {
                return true;
            }
        }
        false
    }

    pub fn windows_system_dir() -> PathBuf {
        use std::os::windows::ffi::OsStringExt;
        let mut buf = vec![0u16; 260];
        let n = unsafe { GetSystemDirectoryW(buf.as_mut_ptr(), buf.len() as u32) } as usize;
        if n > 0 && n < buf.len() {
            return PathBuf::from(std::ffi::OsString::from_wide(&buf[..n]));
        }
        PathBuf::from("C:\\Windows\\System32")
    }
}

pub use imp::*;
