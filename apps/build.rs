use std::{env, path::PathBuf, process::Command};

fn main() {
    for input in [
        "imgview_jpeg.c",
        "../graphics/nd_jpeg.c",
        "../graphics/nd_jpeg.h",
        "../graphics/nd.h",
        "../kernel/kernel.h",
        "../kernel/heap.h",
        "../arch/x86_64/include/uefi.h",
    ] {
        println!("cargo:rerun-if-changed={input}");
    }
    println!("cargo:rerun-if-env-changed=CLANG");
    if env::var("TARGET").as_deref() != Ok("x86_64-unknown-none") {
        return;
    }
    let object = PathBuf::from(env::var_os("OUT_DIR").unwrap()).join("imgview_jpeg.o");
    let clang = env::var_os("CLANG").unwrap_or_else(|| "clang".into());
    let status = Command::new(clang)
        .args([
            "--target=x86_64-unknown-none", "-Os", "-ffreestanding", "-fno-builtin",
            "-fno-stack-protector", "-fno-pic", "-mno-red-zone", "-fwrapv",
            "-I../kernel", "-I../arch/x86_64/include", "-c", "imgview_jpeg.c", "-o",
        ])
        .arg(&object)
        .status()
        .expect("run clang for imgview JPEG decoder");
    assert!(status.success(), "imgview JPEG decoder compilation failed");
    println!("cargo:rustc-link-arg-bin=imgview={}", object.display());
}
