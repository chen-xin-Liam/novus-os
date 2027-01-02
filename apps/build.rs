use std::{env, path::PathBuf, process::Command};

fn main() {
    // A release build pins the ID to the source revision. Ordinary
    // incremental builds do not invalidate every app on each git commit.
    println!("cargo:rerun-if-env-changed=NOVUS_BUILD_REVISION");
    let revision = env::var("NOVUS_BUILD_REVISION").unwrap_or_default();
    let id = if revision.is_empty() {
        "local"
    } else if matches!(revision.len(), 40 | 64) && revision.bytes().all(|b| b.is_ascii_hexdigit()) {
        &revision[..12]
    } else {
        fail("NOVUS_BUILD_REVISION must be a full Git commit ID");
    };
    println!("cargo:rustc-env=NOVUS_BUILD_ID={id}");
    println!("cargo:rerun-if-env-changed=NOVU_RELEASE_PUBKEY");
    println!("cargo:rustc-env=NOVU_RELEASE_PUBKEY={}",
             env::var("NOVU_RELEASE_PUBKEY").unwrap_or_default());
    // The root VERSION file is the only version source. Cargo needs an
    // explicit rerun rule so a version bump rebuilds every app that reads
    // env!("NOVUS_VERSION") / env!("NOVUS_VERSION_NAME").
    let version_file = std::fs::read_to_string("../VERSION")
        .expect("cannot read ../VERSION");
    let mut version = None;
    let mut version_name = None;
    for line in version_file.lines() {
        let line = line.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        if let Some((key, value)) = line.split_once('=') {
            match key.trim() {
                "NOVUS_VERSION" => version = Some(value.trim().trim_matches('"')),
                "NOVUS_VERSION_NAME" => version_name = Some(value.trim().trim_matches('"')),
                _ => {}
            }
        }
    }
    println!("cargo:rerun-if-changed=../VERSION");
    println!("cargo:rerun-if-changed=../security/novu/carrier.rs");
    println!("cargo:rerun-if-changed=../components.toml");
    println!("cargo:rerun-if-changed=../assets/terms.toml");
    println!(
        "cargo:rustc-env=NOVUS_VERSION={}",
        version.expect("VERSION: missing NOVUS_VERSION")
    );
    println!(
        "cargo:rustc-env=NOVUS_VERSION_NAME={}",
        version_name.expect("VERSION: missing NOVUS_VERSION_NAME")
    );
    for input in [
        "imgview_jpeg.c",
        "imgview_gif.c",
        "imgview_png.c",
        "imgview_bmp.c",
        "imgview_pnm.c",
        "imgview_tga.c",
        "imgview_qoi.c",
        "imgview_ico.c",
        "imgview_avi.c",
        "player_codecs.c",
        "third_party/minimp3.h",
        "third_party/dr_flac.h",
        "third_party/compat/stdlib.h",
        "third_party/compat/string.h",
        "../graphics/nd_jpeg.c",
        "../graphics/nd_jpeg.h",
        "../graphics/nd.h",
        "../kernel/kernel.h",
        "../kernel/heap.h",
        "../arch/x86_64/include/uefi.h",
        "src/py/py.h",
        "src/py/arena.c",
        "src/py/obj.c",
        "src/py/gc.c",
        "src/py/vm.c",
        "src/py/stdlib/math_impl.c",
        "src/py/stdlib/json_impl.c",
        "src/py/stdlib/time_impl.c",
        "src/py/stdlib/sys_impl.c",
        "src/py/stdlib/io_impl.c",
    ] {
        println!("cargo:rerun-if-changed={input}");
    }
    println!("cargo:rerun-if-env-changed=CLANG");
    if env::var("TARGET").as_deref() != Ok("x86_64-unknown-none") {
        return;
    }
    let out_dir = PathBuf::from(env::var_os("OUT_DIR").unwrap());
    let clang = env::var_os("CLANG").unwrap_or_else(|| "clang".into());
    let cc_flags = [
        "--target=x86_64-unknown-none",
        "-Os", "-ffreestanding", "-fno-builtin",
        "-fno-stack-protector", "-fno-pic", "-mno-red-zone", "-fwrapv",
        "-I../kernel", "-I../arch/x86_64/include",
        "-Isrc/py", "-Isrc/py/stdlib",
    ];
    let py_srcs = [
        ("src/py/arena.c", "py_arena.o"),
        ("src/py/obj.c", "py_obj.o"),
        ("src/py/gc.c", "py_gc.o"),
        ("src/py/vm.c", "py_vm.o"),
        ("src/py/stdlib/math_impl.c", "py_math.o"),
        ("src/py/stdlib/json_impl.c", "py_json.o"),
        ("src/py/stdlib/time_impl.c", "py_time.o"),
        ("src/py/stdlib/sys_impl.c", "py_sys.o"),
        ("src/py/stdlib/io_impl.c", "py_io.o"),
    ];

    // imgview JPEG decoder
    let imgview_object = out_dir.join("imgview_jpeg.o");
    let clang_res = Command::new(&clang)
        .args(cc_flags)
        .args(["-c", "imgview_jpeg.c", "-o", imgview_object.to_str().unwrap()])
        .status();
    match clang_res {
        Ok(s) if s.success() => {
            println!("cargo:rustc-link-arg-bin=imgview={}", imgview_object.display());
            println!("cargo:rustc-link-arg-bin=player={}", imgview_object.display());
        }
        // Failing here is the only honest answer: imgview.rs calls
        // imgview_decode() unconditionally, so skipping the object only moves
        // the error to the linker, where it reads "undefined symbol:
        // imgview_decode" and says nothing about clang or the missing tool.
        other => fail(&format!(
            "imgview JPEG decoder did not compile: {:?} (clang = {}); \
             install clang and retry",
            other, clang.to_string_lossy()
        )),
    }

    // Native media player audio codecs: minimp3 (MP3) + dr_flac (FLAC).
    let player_object = out_dir.join("player_codecs.o");
    let player_res = Command::new(&clang)
        .args(cc_flags)
        .args(["-Ithird_party/compat", "-c", "player_codecs.c", "-o",
               player_object.to_str().unwrap()])
        .status();
    match player_res {
        Ok(s) if s.success() => {
            println!("cargo:rustc-link-arg-bin=player={}", player_object.display());
        }
        other => fail(&format!(
            "player audio decoders did not compile: {:?} (clang = {})",
            other, clang.to_string_lossy()
        )),
    }

    // nus-python C core
    for (src, obj_name) in py_srcs {
        let object = out_dir.join(obj_name);
        let status = Command::new(&clang)
            .args(cc_flags)
            .args(["-c", src, "-o", object.to_str().unwrap()])
            .status();
        match status {
            Ok(s) if s.success() => {
                println!("cargo:rustc-link-arg-bin=nuspython={}", object.display());
            }
            // A source that is not written yet may be skipped; one that is
            // present and does not compile is an error, for the same reason
            // as above: nuspython.rs links py_vm_init/py_vm_exec openly.
            _ if !std::path::Path::new(src).exists() => {
                println!("cargo:warning=nus-python C source {src} not present yet; skipping");
            }
            other => fail(&format!(
                "nus-python C source {src} did not compile: {:?} (clang = {})",
                other, clang.to_string_lossy()
            )),
        }
    }
}

fn fail(msg: &str) -> ! {
    println!("cargo:warning={msg}");
    panic!("{msg}");
}
