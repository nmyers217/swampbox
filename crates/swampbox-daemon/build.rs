use std::process::Command;

fn main() {
    println!("cargo:rerun-if-changed=src/pw_shim.c");
    println!("cargo:rerun-if-changed=src/mpris_shim.c");
    println!("cargo:rerun-if-changed=src/curl_shim.c");

    let mut build = cc::Build::new();
    build
        .file("src/pw_shim.c")
        .file("src/mpris_shim.c")
        .file("src/curl_shim.c")
        .warnings(true);

    if let Ok(output) = Command::new("pkg-config")
        .args(["--cflags", "libpipewire-0.3"])
        .output()
        && output.status.success()
    {
        let stdout = String::from_utf8_lossy(&output.stdout);
        for flag in stdout.split_whitespace() {
            if let Some(inc) = flag.strip_prefix("-I") {
                build.include(inc);
            } else if flag.starts_with("-D") {
                build.flag(flag);
            }
        }
    } else {
        build.include("/usr/include/pipewire-0.3");
        build.include("/usr/include/spa-0.2");
    }

    build.compile("swampbox_pw");

    println!("cargo:rustc-link-lib=pipewire-0.3");
    println!("cargo:rustc-link-lib=opus");
    println!("cargo:rustc-link-lib=systemd");
    println!("cargo:rustc-link-lib=curl");
}
