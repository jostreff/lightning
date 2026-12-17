fn main() {
    // cfg! here is the host's; a Windows cross build runs this script on Linux.
    if std::env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("linux") {
        println!("cargo:rustc-link-arg-bins=-Wl,-z,noexecstack");
    }
}
