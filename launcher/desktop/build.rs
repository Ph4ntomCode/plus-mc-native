// SPDX-License-Identifier: GPL-3.0-only
fn main() {
    for file in [
        "native.cpp",
        "../servers.cpp",
        "../servers.h",
        "../../src/converter/report_json.h",
        "../woodland.h",
        "../fox.h",
        "../account.cpp",
        "../account.h",
        "../settings.cpp",
        "../settings.h",
        "../../tools/vanilla-data/src/json.hpp",
    ] {
        println!("cargo:rerun-if-changed={file}");
    }
    cc::Build::new()
        .cpp(true)
        .std("c++20")
        .include("..")
        .include("../../client")
        .include("../../tools/vanilla-data/src")
        .define("HAVE_LIBCURL", "1")
        .files([
            "native.cpp",
            "../account.cpp",
            "../settings.cpp",
            "../servers.cpp",
        ])
        .compile("plusmc_native");
    if std::env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("macos") {
        println!("cargo:rerun-if-changed=macos.m");
        cc::Build::new()
            .flag("-fobjc-arc")
            .flag("-fblocks")
            .file("macos.m")
            .compile("plusmc_macos");
        println!("cargo:rustc-link-lib=framework=AuthenticationServices");
        println!("cargo:rustc-link-lib=framework=AppKit");
    }
    println!("cargo:rustc-link-lib=curl");
}
