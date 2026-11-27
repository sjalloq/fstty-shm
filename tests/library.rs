//! Tests of locating and loading the library.

use std::path::PathBuf;

use fstty_shm::{Error, Session};

fn dump() -> PathBuf {
    let dir = PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join("library.shm");
    std::fs::create_dir_all(&dir).unwrap();
    for name in ["library.dsn", "library.trn"] {
        std::fs::write(dir.join(name), b"").unwrap();
    }
    dir
}

fn library_error() -> String {
    match Session::open(dump()) {
        Err(Error::Library(message)) => message,
        other => panic!("expected a library error, got {:?}", other.err()),
    }
}

/// One test function: the steps change the environment in order.
#[test]
fn lookup_failures() {
    // SAFETY: the only test in this process; no other thread reads the env.
    unsafe {
        std::env::remove_var("SST2_LIB");
        std::env::remove_var("XCELIUM_HOME");
    }
    let message = library_error();
    assert!(
        message.contains("SST2_LIB") && message.contains("XCELIUM_HOME"),
        "{message}"
    );

    // SAFETY: as above.
    unsafe { std::env::set_var("XCELIUM_HOME", "/nonexistent/xcelium") };
    let message = library_error();
    assert!(
        message.contains("/nonexistent/xcelium/tools/lib/64bit/libsst2.so"),
        "{message}"
    );

    // SAFETY: as above.
    unsafe { std::env::set_var("SST2_LIB", "/nonexistent/libsst2.so") };
    let message = library_error();
    assert!(
        message.contains("cannot load /nonexistent/libsst2.so"),
        "{message}"
    );
}
