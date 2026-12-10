use std::env;
use std::fs;
use std::path::Path;
use std::process::Command;

fn compress_asset(rel_src: &str, out_name: &str) {
    println!("cargo:rerun-if-changed={rel_src}");
    let out_dir = env::var("OUT_DIR").expect("OUT_DIR");
    let dst = Path::new(&out_dir).join(out_name);
    let output = Command::new("gzip")
        .args(["-9", "-n", "-c", rel_src])
        .output()
        .expect("run gzip to compress solver asset");
    assert!(
        output.status.success(),
        "gzip failed for {rel_src}: {}",
        String::from_utf8_lossy(&output.stderr)
    );
    fs::write(dst, output.stdout).expect("write compressed asset");
}

fn main() {
    println!("cargo:rerun-if-changed=src/pw_shim.c");
    println!("cargo:rerun-if-changed=src/mpris_shim.c");

    compress_asset("assets/ejs/yt.solver.lib.min.js", "yt.solver.lib.min.js.gz");
    compress_asset(
        "assets/ejs/yt.solver.core.min.js",
        "yt.solver.core.min.js.gz",
    );

    let mut build = cc::Build::new();
    build
        .file("src/pw_shim.c")
        .file("src/mpris_shim.c")
        .flag_if_supported("-Os")
        .flag_if_supported("-fno-asynchronous-unwind-tables")
        .flag_if_supported("-fno-unwind-tables")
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
}
