//! On macOS: links the cdylib with the install name `@rpath/libreims_vgpu_c.dylib`.
//!
//! Without it the linker gives the dylib its output path as its install name (`LC_ID_DYLIB`), an
//! absolute path in the build directory, which a host linked to it records and dyld then loads,
//! whatever the host's rpaths. kache restores a cached link's output in another target directory
//! with the bytes it was first linked with, so the C harness of a new worktree linked to a dylib
//! that named the worktree it came from, and failed to load once that worktree was removed. With
//! `@rpath/` a host finds the dylib through its own rpaths, wherever the build ran. `cargo xtask
//! dist` names the dylib it installs `@rpath/libreims_vgpu.dylib` (`xtask/src/dist/macos.rs`).
//! Linux needs nothing: a cdylib built here has no soname, and a host linked to it records its
//! file name.
//!
//! On every host: stamps the library with the commit its tree is at (`src/build_stamp.rs`).

#[path = "src/build_stamp.rs"]
mod build_stamp;

/// The library's crates and the workspace's manifest, whose change the stamp is read again for
/// (`src/build_stamp.rs`): a tree changed since the last read is marked dirty.
const SOURCES: [&str; 7] = [
    "Cargo.toml",
    "crates/reims-vgpu",
    "crates/reims-vgpu-c",
    "crates/reims-vgpu-graphics",
    "crates/reims-vgpu-video",
    "crates/reims-vgpu-vulkan",
    "crates/reims-vgpu-window",
];

fn main() -> Result<(), String> {
    println!("cargo:rerun-if-changed=build.rs");
    stamp();
    if std::env::var("CARGO_CFG_TARGET_OS").is_ok_and(|os| os == "macos") {
        println!("cargo:rustc-cdylib-link-arg=-Wl,-install_name,@rpath/libreims_vgpu_c.dylib");
    }
    if std::env::var("CARGO_CFG_TARGET_OS").is_ok_and(|os| os == "android")
        && std::env::var("CARGO_CFG_TARGET_ARCH")
            .is_ok_and(|arch| matches!(arch.as_str(), "x86_64" | "aarch64"))
    {
        android_libgcc_compat()?;
    }
    Ok(())
}

/// Provides a `libgcc.a` linker-script shim for Android NDK r23+, where `libgcc.a` was removed
/// in favour of `libunwind` and compiler-rt builtins while `tikv-jemalloc-sys` still emits
/// `-lgcc`. Rust passes `-nodefaultlibs`, so the shim must also pull in compiler-rt builtins
/// for C outline-atomic helpers (`__aarch64_*`) referenced by jemalloc.
fn android_libgcc_compat() -> Result<(), String> {
    let out_dir = std::env::var_os("OUT_DIR")
        .filter(|v| !v.is_empty())
        .ok_or_else(|| "android_libgcc_compat: OUT_DIR is not set".to_owned())?;
    let target = std::env::var("TARGET")
        .map_err(|e| format!("android_libgcc_compat: TARGET is not set: {e}"))?;
    if target.is_empty() {
        return Err("android_libgcc_compat: TARGET is empty".to_owned());
    }
    let target_under = target.replace('-', "_");
    let target_upper = target_under.to_ascii_uppercase();
    let cc_keys = [
        format!("CC_{target}"),
        format!("CC_{target_under}"),
        "TARGET_CC".to_owned(),
        format!("CARGO_TARGET_{target_upper}_LINKER"),
        "CC".to_owned(),
    ];
    for key in &cc_keys {
        println!("cargo:rerun-if-env-changed={key}");
    }
    let Some((cc_key, cc)) = cc_keys.iter().find_map(|key| {
        std::env::var_os(key)
            .filter(|v| !v.is_empty())
            .map(|v| (key.as_str(), v))
    }) else {
        return Err(format!(
            "android_libgcc_compat: no Android C compiler found in {}",
            cc_keys.join(", ")
        ));
    };

    let cc_display = std::path::Path::new(&cc).display();
    let output = std::process::Command::new(&cc)
        .arg("--print-libgcc-file-name")
        .output()
        .map_err(|e| {
            format!(
                "android_libgcc_compat: failed to run {cc_display} ({cc_key}) \
                 --print-libgcc-file-name: {e}"
            )
        })?;
    if !output.status.success() {
        let stderr = String::from_utf8_lossy(&output.stderr);
        return Err(format!(
            "android_libgcc_compat: {cc_display} ({cc_key}) --print-libgcc-file-name failed \
             ({}): {}",
            output.status,
            stderr.trim()
        ));
    }
    let stdout = String::from_utf8(output.stdout).map_err(|e| {
        format!(
            "android_libgcc_compat: {cc_display} ({cc_key}) --print-libgcc-file-name returned \
             non-UTF-8 output: {e}"
        )
    })?;
    let builtins = stdout.trim().replace('\\', "/");
    if builtins.is_empty() {
        return Err(format!(
            "android_libgcc_compat: {cc_display} ({cc_key}) --print-libgcc-file-name returned \
             an empty path"
        ));
    }
    let builtins_path = std::path::Path::new(&builtins);
    if !builtins_path.is_file() {
        return Err(format!(
            "android_libgcc_compat: {cc_display} ({cc_key}) --print-libgcc-file-name returned \
             non-existent archive {builtins:?}"
        ));
    }

    // Older NDKs that still ship a real `libgcc.a` need no shim.
    if builtins_path
        .file_name()
        .is_some_and(|name| name == "libgcc.a")
    {
        return Ok(());
    }

    let compat = std::path::PathBuf::from(out_dir).join("android-libgcc-compat");
    std::fs::create_dir_all(&compat).map_err(|e| {
        format!(
            "android_libgcc_compat: failed to create {}: {e}",
            compat.display()
        )
    })?;
    let shim = compat.join("libgcc.a");
    let script = format!("INPUT(-lunwind \"{builtins}\")\n");
    std::fs::write(&shim, script).map_err(|e| {
        format!(
            "android_libgcc_compat: failed to write {}: {e}",
            shim.display()
        )
    })?;
    println!("cargo:rerun-if-changed={builtins}");
    println!("cargo:rustc-link-search=native={}", compat.display());
    Ok(())
}

/// Stamps the library with the commit its tree is at (`src/build_stamp.rs`), as
/// `RVG_BUILD_STAMP`, read again where the checkout's HEAD or index moves or a source of the
/// library changes.
fn stamp() {
    let crate_dir =
        std::path::PathBuf::from(std::env::var_os("CARGO_MANIFEST_DIR").unwrap_or_default());
    let root = crate_dir.join("../..");
    println!(
        "cargo:rustc-env=RVG_BUILD_STAMP={}",
        build_stamp::read(&root)
    );
    for file in build_stamp::git_files(&root) {
        println!("cargo:rerun-if-changed={}", file.display());
    }
    for source in SOURCES {
        let path = root.join(source);
        if path.exists() {
            println!("cargo:rerun-if-changed={}", path.display());
        }
    }
}
