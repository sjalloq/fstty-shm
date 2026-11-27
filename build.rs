//! Builds the C shim.

fn main() {
    for file in ["native/shim.c", "native/shim.h"] {
        println!("cargo:rerun-if-changed={file}");
    }
    cc::Build::new()
        .file("native/shim.c")
        .std("c11")
        .warnings(true)
        .extra_warnings(true)
        // Warnings stay warnings: compilers differ in what they flag, and a
        // new one must not break the build.
        .compile("fstty_shm_shim");
    println!("cargo:rustc-link-lib=dl");
}
