//! Reader for SHM waveform dumps.
//!
//! ```no_run
//! # fn main() -> fstty_shm::Result<()> {
//! use fstty_shm::{Session, WalkControl, WalkEvent};
//! let session = Session::open("waves.shm")?;
//! let meta = session.meta()?;
//! // Collect a handle for every variable below tb.
//! let mut handles = Vec::new();
//! session.walk("tb", |event| {
//!     if let WalkEvent::Var(var) = event {
//!         handles.push(var.handle());
//!     }
//!     WalkControl::Continue
//! })?;
//! // Read each variable over the whole dump.
//! for handle in handles {
//!     let mut cursor = session.cursor_handle(&handle?, meta.first..=meta.last)?;
//!     while let Some(chunk) = cursor.next_chunk()? {
//!         println!("{} records", chunk.ticks.len());
//!     }
//!     cursor.close()?;
//! }
//! session.close()?;
//! # Ok(()) }
//! ```

mod ffi;
pub mod path;

use std::{
    any::Any,
    borrow::Cow,
    cell::Cell,
    ffi::{CStr, CString, c_char, c_int, c_void},
    fmt,
    marker::PhantomData,
    ops::RangeInclusive,
    os::unix::ffi::OsStrExt,
    panic::{AssertUnwindSafe, catch_unwind, resume_unwind},
    path::Path,
    ptr::{self, NonNull},
    sync::atomic::{AtomicBool, AtomicU64, Ordering},
};

/// Default number of records a cursor reads from the shim at a time.
///
/// Each `Cursor::next_chunk` makes one `shm_cursor_read` call, which fills the
/// cursor's tick and value buffers with up to one batch of records. A larger
/// batch means fewer calls into C per record. A wide variable gets a smaller
/// batch than `DEFAULT_BATCH`, as described at `BATCH_BYTES`.
const DEFAULT_BATCH: usize = 4096;
/// Upper limit on the size of a cursor's value buffer, in bytes.
///
/// `open_cursor` reduces the batch until `batch * stride` fits in
/// `BATCH_BYTES`, where `stride` is the number of value bytes per record. A
/// signal 4096 bits wide gets 256 records per batch.
const BATCH_BYTES: usize = 1 << 20;
/// Size of the buffer the shim writes an error message into.
const ERROR_CAP: usize = 1024;

/// Errors from this crate.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Error {
    /// `libsst2.so` could not be located, loaded or initialised.
    Library(String),
    /// A session is already open in this process.
    AlreadyOpen,
    /// Reading the dump failed. The text is usually the message built by the
    /// shim. A few come from checks in this crate.
    Sdk(String),
    /// The path text is not valid syntax.
    BadPath { path: String, reason: String },
    /// Component `index` (`component`) of `path` does not exist.
    NotFound {
        path: String,
        index: usize,
        component: String,
    },
    /// Component `index` of `path` is a variable where a scope is needed.
    NotAScope {
        path: String,
        index: usize,
        component: String,
    },
    /// The variable's values cannot be read because of its type. The cases
    /// are `Encoding::String`, `Encoding::Unsupported`, `Encoding::TooWide`
    /// and `Encoding::NoWidth`.
    Unsupported,
    /// The handle came from a session that has since been closed.
    StaleSignal,
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Error::Library(m) => write!(f, "libsst2: {m}"),
            Error::AlreadyOpen => f.write_str("an SHM session is already open in this process"),
            Error::Sdk(m) => f.write_str(m),
            Error::BadPath { path, reason } => write!(f, "invalid path {path:?}: {reason}"),
            Error::NotFound {
                path,
                index,
                component,
            } => {
                write!(f, "{path}: component {index} ({component:?}) not found")
            }
            Error::NotAScope {
                path,
                index,
                component,
            } => {
                write!(
                    f,
                    "{path}: component {index} ({component:?}) is a variable, not a scope"
                )
            }
            Error::Unsupported => f.write_str("value kind cannot be read"),
            Error::StaleSignal => f.write_str("signal belongs to a closed session"),
        }
    }
}

impl std::error::Error for Error {}

pub type Result<T> = std::result::Result<T, Error>;

// REVISIT: ondas only calls `exponent` the timescale exponent. Confirm that
// it is a power of ten in seconds against a dump with a known timescale.
/// The time range of a dump.
///
/// `first` and `last` are the first and last times of the dump, in ticks.
/// `exponent` is the timescale as a power of ten in seconds. At -9 a tick is
/// 1 ns, and a time in seconds is `tick * 10^exponent`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Meta {
    pub first: u64,
    pub last: u64,
    pub exponent: i32,
}

/// The layout of a variable's values in a [`Chunk`].
///
/// `shm_describe` chooses it from the variable's type kind and width. It
/// fixes how many bytes each record takes in the cursor's value buffer.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Encoding {
    /// Text, one ASCII character per bit, so a record takes `width` bytes.
    Bits { width: u32 },
    /// One `f64` per record.
    Real,
    /// No value bytes. Each record marks one occurrence of the event.
    Event,
    /// A string variable. `open_cursor` rejects it with `Error::Unsupported`.
    String,
    /// A type the shim has no encoding for. That is any type kind not listed
    /// at [`VarInfo::type_kind`]. `open_cursor` rejects it with
    /// `Error::Unsupported`.
    Unsupported,
    /// Bits wider than the shim reads (`SHM_MAX_WIDTH` in shim.h).
    /// `open_cursor` rejects it with `Error::Unsupported`.
    TooWide { width: u32 },
    /// A bits type for which the library gave no positive width.
    /// `open_cursor` rejects it with `Error::Unsupported`.
    NoWidth,
}

/// The declaration of a variable, returned by [`WalkVar::info`]. It gives the
/// encoding of the variable's values, the library's type code and the
/// declared range.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct VarInfo {
    pub encoding: Encoding,
    /// The library's code for the variable's type. `describe` in shim.c maps
    /// `type_kind` to `encoding`: 1 is an event, 2 and 4 are bits, 5 is real
    /// and 7 is a string. The numbers are the ones `ondas` uses. `type_kind`
    /// is kept so that a caller can report the code of a type the shim has
    /// no encoding for.
    pub type_kind: i32,
    /// The declared range as `(msb, lsb)`, or `None` if the variable has none.
    pub range: Option<(i64, i64)>,
}

impl VarInfo {
    fn from_raw(v: &ffi::ShmVar) -> Self {
        let encoding = match v.encoding {
            ffi::ENC_BITS => Encoding::Bits { width: v.width },
            ffi::ENC_REAL => Encoding::Real,
            ffi::ENC_EVENT => Encoding::Event,
            ffi::ENC_STRING => Encoding::String,
            ffi::ENC_TOO_WIDE => Encoding::TooWide { width: v.width },
            ffi::ENC_NO_WIDTH => Encoding::NoWidth,
            _ => Encoding::Unsupported,
        };
        let range = (v.has_range != 0).then_some((v.msb, v.lsb));
        VarInfo {
            encoding,
            type_kind: v.type_kind,
            range,
        }
    }
}

/// A lightweight handle used to open a cursor on a variable.
///
/// Keeps the library handle and encoding of a variable but not its path
/// or declaration, which makes it cheap to copy and free of heap
/// allocation. Only valid within the session that created it.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Handle {
    var: u64,
    encoding: Encoding,
    generation: u64,
}

impl Handle {
    fn from_raw(raw: &ffi::ShmVar, generation: u64) -> Self {
        Handle {
            var: raw.handle,
            encoding: VarInfo::from_raw(raw).encoding,
            generation,
        }
    }

    /// Rebuilds the shim's variable record from the handle.
    ///
    /// Only `handle`, `encoding` and `width` are set, which are the fields
    /// `shm_cursor_open` reads. The rest stay zero.
    fn raw(&self) -> ffi::ShmVar {
        let (encoding, width) = match self.encoding {
            Encoding::Bits { width } => (ffi::ENC_BITS, width),
            Encoding::Real => (ffi::ENC_REAL, 0),
            Encoding::Event => (ffi::ENC_EVENT, 0),
            Encoding::String => (ffi::ENC_STRING, 0),
            Encoding::TooWide { width } => (ffi::ENC_TOO_WIDE, width),
            Encoding::NoWidth => (ffi::ENC_NO_WIDTH, 0),
            Encoding::Unsupported => (-1, 0),
        };
        ffi::ShmVar {
            handle: self.var,
            encoding,
            width,
            ..Default::default()
        }
    }
}

/// The event passed to the visitor callback of [`Session::walk`]. It holds
/// the variable the walk has reached, or the name of the scope it is
/// entering, or marks that it has left the scope it was in. A variable
/// carries only its own name, so the `Enter` and `Leave` events are how the
/// visitor knows which scope each variable belongs to.
///
/// Walking a scope that holds a scope `u0` and a variable `clk`, where `u0`
/// holds a variable `q`:
///
/// ```text
/// Enter("u0")  Var(q)  Leave  Var(clk)
/// ```
///
/// Within a scope the events come in the library's own order, so don't rely
/// on scopes coming before variables.
#[derive(Debug)]
pub enum WalkEvent<'a> {
    /// The walk is entering a child scope, and this is its name. Return
    /// `WalkControl::Skip` to pass over its contents.
    Enter(&'a str),
    /// A variable in the scope the walk is currently in.
    Var(WalkVar<'a>),
    /// The walk has finished with the scope it was in and is back in the
    /// parent. A skipped scope still produces its `Leave`, so every `Enter`
    /// is followed by a `Leave` unless the walk ends early.
    Leave,
}

/// The visitor's answer to each event, which tells the walk what to do next.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum WalkControl {
    /// Carry on with the next event.
    Continue,
    /// Don't visit the contents of the scope just entered. Its `Leave` still
    /// follows. In answer to a `Var` or a `Leave`, `Skip` acts as `Continue`.
    Skip,
    /// End the walk now. No more events follow, not even a `Leave`, and
    /// `walk` returns `Ok`.
    Stop,
}

/// A variable reached by a walk.
///
/// The walk itself reads only the variable's name. The declaration is fetched
/// with `Session::describe` the first time [`info`](Self::info) or
/// [`handle`](Self::handle) is called and then kept in `raw`, so a walk that
/// only needs names never pays for it.
#[derive(Debug)]
pub struct WalkVar<'a> {
    name: &'a str,
    handle: u64,
    session: &'a Session,
    raw: Cell<Option<ffi::ShmVar>>,
}

impl<'a> WalkVar<'a> {
    pub fn name(&self) -> &'a str {
        self.name
    }

    /// The declaration of this variable.
    pub fn info(&self) -> Result<VarInfo> {
        self.raw().map(|raw| VarInfo::from_raw(&raw))
    }

    /// The lightweight [`Handle`] of this variable.
    pub fn handle(&self) -> Result<Handle> {
        Ok(Handle::from_raw(&self.raw()?, self.session.generation))
    }

    /// Walks what the library lists inside this variable, as
    /// [`Session::walk`] walks a scope: the members of a variable that is
    /// made of others, such as a structure. Each member comes as a `Var`
    /// with its own name, and can be described and read like any other.
    /// A variable with nothing inside gives no event.
    pub fn members(&self, mut visit: impl FnMut(WalkEvent<'_>) -> WalkControl) -> Result<()> {
        self.session.walk_with("", Some(self.handle), &mut visit)
    }

    /// The identity of the history this variable shows. Variables that
    /// show one signal, such as the two sides of a port, have the same
    /// identity, so each signal need be read only once. `None` when the
    /// library does not say, and then every variable has to be taken as a
    /// signal of its own. An identity is good only within the session.
    pub fn identity(&self) -> Result<Option<std::num::NonZeroU64>> {
        let (mut key, mut err) = (0u64, ErrBuf::new());
        // SAFETY: the out pointers are valid, and the handle is one this
        // session's walk supplied.
        let status = unsafe { ffi::shm_identity(self.handle, &mut key, err.ptr(), ERROR_CAP) };
        if status != ffi::OK {
            return Err(err.error(status));
        }
        Ok(std::num::NonZeroU64::new(key))
    }

    fn raw(&self) -> Result<ffi::ShmVar> {
        if let Some(raw) = self.raw.get() {
            return Ok(raw);
        }
        let raw = self.session.describe(self.handle)?;
        self.raw.set(Some(raw));
        Ok(raw)
    }
}

/// The values of a [`Chunk`], in the same order as its ticks.
#[derive(Debug, Clone, Copy)]
pub enum Values<'a> {
    /// `bytes` holds every record back to back, `width` bytes each. With a
    /// width of 4, record 0 is `bytes[0..4]` and record 1 is `bytes[4..8]`.
    Bits { width: u32, bytes: &'a [u8] },
    Real(&'a [f64]),
    /// Events have no values. Only `Chunk::ticks` carries information.
    Event,
}

/// A run of consecutive records from one cursor.
///
/// `ticks[i]` is the time of record `i` and `values` holds the matching value.
/// Both borrow the cursor's buffers, which the next call to
/// `Cursor::next_chunk` overwrites.
#[derive(Debug, Clone, Copy)]
pub struct Chunk<'a> {
    pub ticks: &'a [u64],
    pub values: Values<'a>,
}

/// True while a session is open. `Session::open` fails if `OPEN` is already
/// set.
static OPEN: AtomicBool = AtomicBool::new(false);
/// Counts the sessions opened so far. Each session takes the next value as its
/// `generation`.
static GENERATION: AtomicU64 = AtomicU64::new(0);

/// The buffer a shim call writes its error message into.
struct ErrBuf([c_char; ERROR_CAP]);

impl ErrBuf {
    fn new() -> Self {
        ErrBuf([0; ERROR_CAP])
    }
    fn ptr(&mut self) -> *mut c_char {
        self.0.as_mut_ptr()
    }
    fn message(&self) -> String {
        // SAFETY: the shim always NUL terminates within the buffer, and the
        // buffer starts zeroed.
        unsafe { CStr::from_ptr(self.0.as_ptr()) }
            .to_string_lossy()
            .into_owned()
    }
    /// Converts a non-zero status to an error that has no path.
    fn error(&self, status: c_int) -> Error {
        match status {
            ffi::E_LIBRARY => Error::Library(self.message()),
            ffi::E_BUSY => Error::AlreadyOpen,
            _ => Error::Sdk(self.message()),
        }
    }
}

// REVISIT: is `_not_send` needed? Nothing shows the library is tied to the
// thread that opened the dump. Only overlapping calls are known to be unsafe.
/// An open SHM dump.
///
/// The shim keeps the open dump in process-wide state with no locking, so
/// only one `Session` can exist at a time and calls into it must not overlap.
/// `OPEN` stops a second session being opened. The `_not_send` marker keeps
/// the session on the thread that opened it. That is a precaution: nothing
/// shows the library needs it.
#[derive(Debug)]
pub struct Session {
    generation: u64,
    _not_send: PhantomData<*const ()>,
}

/// Converts path components to C strings for the shim.
fn c_components(path: &str, components: &[String]) -> Result<Vec<CString>> {
    components
        .iter()
        .map(|c| CString::new(c.as_str()))
        .collect::<std::result::Result<_, _>>()
        .map_err(|_| Error::BadPath {
            path: path.into(),
            reason: "contains NUL".into(),
        })
}

/// Parses a path, turning a syntax error into `Error::BadPath`.
fn parse(path: &str) -> Result<Vec<String>> {
    path::parse(path).map_err(|reason| Error::BadPath {
        path: path.into(),
        reason,
    })
}

impl Session {
    /// Opens a dump from a `.shm` directory or a single `.trn` file.
    /// Only one session may be open per process.
    pub fn open(path: impl AsRef<Path>) -> Result<Session> {
        if OPEN.swap(true, Ordering::Acquire) {
            return Err(Error::AlreadyOpen);
        }
        let result = (|| {
            let path = CString::new(path.as_ref().as_os_str().as_bytes())
                .map_err(|_| Error::Sdk("dump path contains NUL".into()))?;
            let mut err = ErrBuf::new();
            // SAFETY: valid C string and error buffer.
            let status = unsafe { ffi::shm_open(path.as_ptr(), err.ptr(), ERROR_CAP) };
            if status != ffi::OK {
                return Err(err.error(status));
            }
            let generation = GENERATION.fetch_add(1, Ordering::Relaxed) + 1;
            Ok(Session {
                generation,
                _not_send: PhantomData,
            })
        })();
        if result.is_err() {
            OPEN.store(false, Ordering::Release);
        }
        result
    }

    /// Closes the session and returns any error from the shim.
    ///
    /// Dropping a session closes it too, but discards the error.
    pub fn close(self) -> Result<()> {
        let result = self.close_inner();
        std::mem::forget(self);
        result
    }

    fn close_inner(&self) -> Result<()> {
        let mut err = ErrBuf::new();
        // SAFETY: the session is open and no cursor can outlive `self`.
        let status = unsafe { ffi::shm_close(err.ptr(), ERROR_CAP) };
        OPEN.store(false, Ordering::Release);
        if status == ffi::OK {
            Ok(())
        } else {
            Err(err.error(status))
        }
    }

    /// Reads the time range and timescale of the dump. See [`Meta`].
    pub fn meta(&self) -> Result<Meta> {
        let (mut first, mut last, mut exponent) = (0, 0, 0);
        let mut err = ErrBuf::new();
        // SAFETY: valid out pointers.
        let status =
            unsafe { ffi::shm_meta(&mut first, &mut last, &mut exponent, err.ptr(), ERROR_CAP) };
        if status != ffi::OK {
            return Err(err.error(status));
        }
        Ok(Meta {
            first,
            last,
            exponent,
        })
    }

    /// Maps a failed `shm_walk` status to an error. `failed_at`
    /// is the index of the path component at which the shim stopped.
    fn path_error(
        path: &str,
        components: &[String],
        status: c_int,
        failed_at: usize,
        err: &ErrBuf,
    ) -> Error {
        let component = components.get(failed_at).cloned().unwrap_or_default();
        match status {
            ffi::E_NOT_FOUND => Error::NotFound {
                path: path.into(),
                index: failed_at,
                component,
            },
            ffi::E_NOT_SCOPE => Error::NotAScope {
                path: path.into(),
                index: failed_at,
                component,
            },
            _ => err.error(status),
        }
    }

    /// Fetches the declaration of the variable with library handle `handle`.
    fn describe(&self, handle: u64) -> Result<ffi::ShmVar> {
        let (mut raw, mut err) = (ffi::ShmVar::default(), ErrBuf::new());
        // SAFETY: the out pointers are valid. The caller passes a handle that
        // this session's walk supplied.
        let status = unsafe { ffi::shm_describe(handle, &mut raw, err.ptr(), ERROR_CAP) };
        if status != ffi::OK {
            return Err(err.error(status));
        }
        Ok(raw)
    }

    /// Visits every scope and variable below `scope`, calling `visit` with a
    /// [`WalkEvent`] for each. An empty `scope` walks the whole dump.
    ///
    /// Everything inside a child scope is visited before the walk moves on
    /// to whatever sits beside that scope. `scope` itself produces no `Enter`
    /// or `Leave`, only the scopes inside it do.
    ///
    /// The walk builds no list of what it finds, so memory use stays flat
    /// however large the subtree is.
    pub fn walk(
        &self,
        scope: &str,
        mut visit: impl FnMut(WalkEvent<'_>) -> WalkControl,
    ) -> Result<()> {
        self.walk_with(scope, None, &mut visit)
    }

    /// Runs `shm_walk` with `visitor`.
    ///
    /// The callbacks cross the C boundary, so a panic in the visitor is
    /// caught there. The walk is stopped and the panic is resumed once
    /// `shm_walk` has returned.
    ///
    /// With `inside` it walks what the library lists inside that variable
    /// instead, and `scope` is not used.
    fn walk_with(
        &self,
        scope: &str,
        inside: Option<u64>,
        visitor: &mut dyn FnMut(WalkEvent<'_>) -> WalkControl,
    ) -> Result<()> {
        let components = parse(scope)?;
        let c = c_components(scope, &components)?;
        let pointers: Vec<*const c_char> = c.iter().map(|s| s.as_ptr()).collect();
        struct Ctx<'a> {
            session: &'a Session,
            visitor: &'a mut dyn FnMut(WalkEvent<'_>) -> WalkControl,
            panic: Option<Box<dyn Any + Send>>,
            /// An event code the shim does not define, which ends the walk.
            unknown_event: Option<c_int>,
        }
        /// # Safety
        /// `text` is NULL or a valid C string for `'a`.
        unsafe fn str_of<'a>(text: *const c_char) -> Option<Cow<'a, str>> {
            // SAFETY: as documented.
            (!text.is_null()).then(|| unsafe { CStr::from_ptr(text) }.to_string_lossy())
        }
        unsafe extern "C" fn on_event(
            ctx: *mut c_void,
            event: c_int,
            name: *const c_char,
            handle: u64,
        ) -> c_int {
            // SAFETY: ctx is the `Ctx` below and name is valid during the call.
            let (ctx, name) = unsafe { (&mut *(ctx as *mut Ctx), str_of(name)) };
            if ctx.panic.is_some() || ctx.unknown_event.is_some() {
                return ffi::WALK_STOP;
            }
            let name = name.unwrap_or_default();
            let event = match event {
                ffi::EVENT_ENTER => WalkEvent::Enter(&name),
                ffi::EVENT_VAR => WalkEvent::Var(WalkVar {
                    name: &name,
                    handle,
                    session: ctx.session,
                    raw: Cell::new(None),
                }),
                ffi::EVENT_LEAVE => WalkEvent::Leave,
                code => {
                    ctx.unknown_event = Some(code);
                    return ffi::WALK_STOP;
                }
            };
            match catch_unwind(AssertUnwindSafe(|| (ctx.visitor)(event))) {
                Ok(WalkControl::Continue) => ffi::WALK_CONTINUE,
                Ok(WalkControl::Skip) => ffi::WALK_SKIP,
                Ok(WalkControl::Stop) => ffi::WALK_STOP,
                Err(panic) => {
                    ctx.panic = Some(panic);
                    ffi::WALK_STOP
                }
            }
        }
        let mut ctx = Ctx {
            session: self,
            visitor,
            panic: None,
            unknown_event: None,
        };
        let (mut failed_at, mut err) = (0, ErrBuf::new());
        // SAFETY: the pointers outlive the call and the callbacks match the shim
        // types.
        let status = unsafe {
            match inside {
                Some(handle) => ffi::shm_members(
                    handle,
                    on_event,
                    &mut ctx as *mut Ctx as *mut c_void,
                    err.ptr(),
                    ERROR_CAP,
                ),
                None => ffi::shm_walk(
                    pointers.as_ptr(),
                    pointers.len(),
                    on_event,
                    &mut ctx as *mut Ctx as *mut c_void,
                    &mut failed_at,
                    err.ptr(),
                    ERROR_CAP,
                ),
            }
        };
        if let Some(panic) = ctx.panic {
            resume_unwind(panic);
        }
        if let Some(code) = ctx.unknown_event {
            return Err(Error::Sdk(format!("unknown walk event {code}")));
        }
        if status != ffi::OK {
            return Err(Self::path_error(
                scope,
                &components,
                status,
                failed_at,
                &err,
            ));
        }
        Ok(())
    }

    /// Opens a cursor that reads the records of the variable `handle` over
    /// the ticks in `range`.
    ///
    /// When `range.start()` is above zero the shim seeks to it, and the
    /// library's seek lands on the last record at or before that tick. So the
    /// first record's tick may be earlier than `range.start()`. Records
    /// follow in the order the library returns them, up to `range.end()`, and
    /// several may share a tick.
    ///
    /// A record the library marks unavailable is skipped. So is an event
    /// record with state 1, as `ondas` does.
    ///
    /// An error from the cursor does not say which variable it was reading,
    /// so add the variable's path yourself if you report it.
    pub fn cursor_handle(&self, handle: &Handle, range: RangeInclusive<u64>) -> Result<Cursor<'_>> {
        self.open_cursor(handle, range)
    }

    /// Opens a shim cursor and allocates the buffers it reads into.
    fn open_cursor(&self, handle: &Handle, range: RangeInclusive<u64>) -> Result<Cursor<'_>> {
        if handle.generation != self.generation {
            return Err(Error::StaleSignal);
        }
        // `stride` is the number of value bytes per record.
        let stride = match handle.encoding {
            Encoding::Bits { width } => width as usize,
            Encoding::Real => 8,
            Encoding::Event => 0,
            Encoding::String
            | Encoding::Unsupported
            | Encoding::TooWide { .. }
            | Encoding::NoWidth => {
                return Err(Error::Unsupported);
            }
        };
        let batch = DEFAULT_BATCH.clamp(1, (BATCH_BYTES / stride.max(1)).max(1));
        let mut raw = ptr::null_mut();
        let mut err = ErrBuf::new();
        let var = handle.raw();
        // SAFETY: the handle belongs to this open session and the out pointers
        // are valid.
        let status = unsafe {
            ffi::shm_cursor_open(
                &var,
                *range.start(),
                *range.end(),
                &mut raw,
                err.ptr(),
                ERROR_CAP,
            )
        };
        if status == ffi::E_UNSUPPORTED {
            return Err(Error::Unsupported);
        }
        if status != ffi::OK {
            return Err(Error::Sdk(err.message()));
        }
        let raw = NonNull::new(raw).ok_or_else(|| Error::Sdk("null cursor".into()))?;
        // Values are stored in u64 words, which lets a chunk be viewed as `[f64]`.
        let words = (batch * stride).div_ceil(8).max(1);
        Ok(Cursor {
            raw,
            encoding: handle.encoding,
            ticks: vec![0; batch],
            values: vec![0; words],
            stats: None,
            done: false,
            closed: false,
            _session: PhantomData,
        })
    }
}

impl Drop for Session {
    fn drop(&mut self) {
        let _ = self.close_inner();
    }
}

/// Reads the records of one variable over a tick range, one batch at a time.
///
/// The cursor owns the tick and value buffers that each [`Chunk`] borrows.
/// The shim keeps the variable's history loaded until the cursor is closed or
/// dropped.
pub struct Cursor<'s> {
    raw: NonNull<ffi::ShmCursor>,
    encoding: Encoding,
    /// The tick of each record in the current batch. Its length is the batch
    /// size.
    ticks: Vec<u64>,
    /// The value bytes of the current batch, held as `u64` words.
    values: Vec<u64>,
    /// `Some` once [`Cursor::time_reads`] is called.
    stats: Option<CursorStats>,
    /// Set when the shim reports the end of the range, and after an error.
    done: bool,
    /// Set by `close`, so that `Drop` does not close the cursor again.
    closed: bool,
    _session: PhantomData<&'s Session>,
}

/// Time spent inside `shm_cursor_read`, collected once
/// [`Cursor::time_reads`] has been called.
///
/// For each record the shim steps the library on to that record and copies
/// its value out, so the time covers both and cannot be split between them.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct CursorStats {
    /// Number of `shm_cursor_read` calls.
    pub reads: u64,
    /// Total time inside those calls, in nanoseconds.
    pub read_nanos: u64,
}

impl Cursor<'_> {
    /// Starts timing each read call, at a cost of two clock reads per chunk.
    pub fn time_reads(&mut self) {
        self.stats.get_or_insert_default();
    }

    /// The timings since [`Cursor::time_reads`] was called, or `None` if it
    /// was not.
    pub fn stats(&self) -> Option<CursorStats> {
        self.stats
    }

    /// Returns the next chunk, or `None` at the end of the range. A chunk
    /// always holds at least one record.
    pub fn next_chunk(&mut self) -> Result<Option<Chunk<'_>>> {
        if self.done {
            return Ok(None);
        }
        let (mut count, mut done, mut err) = (0usize, 0 as c_int, ErrBuf::new());
        let t = self.stats.map(|_| std::time::Instant::now());
        // SAFETY: the buffers hold `ticks.len()` records, as sized in
        // `open_cursor`.
        let status = unsafe {
            ffi::shm_cursor_read(
                self.raw.as_ptr(),
                self.ticks.as_mut_ptr(),
                self.values.as_mut_ptr() as *mut c_void,
                self.ticks.len(),
                &mut count,
                &mut done,
                err.ptr(),
                ERROR_CAP,
            )
        };
        if let (Some(t), Some(st)) = (t, self.stats.as_mut()) {
            st.reads += 1;
            st.read_nanos += t.elapsed().as_nanos() as u64;
        }
        if status != ffi::OK {
            self.done = true;
            return Err(Error::Sdk(err.message()));
        }
        self.done = done != 0;
        if count == 0 {
            return Ok(None);
        }
        let values = match self.encoding {
            Encoding::Bits { width } => {
                // SAFETY: `values` holds at least count*width initialised bytes.
                let bytes = unsafe {
                    std::slice::from_raw_parts(
                        self.values.as_ptr() as *const u8,
                        count * width as usize,
                    )
                };
                Values::Bits { width, bytes }
            }
            // SAFETY: u64 storage is aligned for f64 and holds `count` values.
            Encoding::Real => Values::Real(unsafe {
                std::slice::from_raw_parts(self.values.as_ptr() as *const f64, count)
            }),
            _ => Values::Event,
        };
        Ok(Some(Chunk {
            ticks: &self.ticks[..count],
            values,
        }))
    }

    /// Closes the cursor and unloads the history, reporting any error.
    pub fn close(mut self) -> Result<()> {
        self.closed = true;
        close_raw(self.raw).map_err(Error::Sdk)
    }
}

/// Closes a shim cursor. Shared by `Cursor::close` and `Drop`.
fn close_raw(raw: NonNull<ffi::ShmCursor>) -> std::result::Result<(), String> {
    let mut err = ErrBuf::new();
    // SAFETY: `raw` is an open cursor, closed exactly once.
    let status = unsafe { ffi::shm_cursor_close(raw.as_ptr(), err.ptr(), ERROR_CAP) };
    if status == ffi::OK {
        Ok(())
    } else {
        Err(err.message())
    }
}

impl Drop for Cursor<'_> {
    fn drop(&mut self) {
        if !self.closed {
            let _ = close_raw(self.raw);
        }
    }
}
