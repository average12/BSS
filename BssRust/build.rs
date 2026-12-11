use std::env;
use std::path::PathBuf;
use std::process::Command;

fn main() {
    let manifest_dir = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
    let engine_release = manifest_dir
        .parent()
        .unwrap()
        .join("BssAudioEngine")
        .join("build")
        .join("Release");

    println!("cargo:rustc-link-search=native={}", engine_release.display());
    println!("cargo:rustc-link-lib=dylib=BssAudioEngine");
    println!("cargo:rerun-if-changed={}", engine_release.join("BssAudioEngine.lib").display());

    // Embed Windows application icon (assets/app.ico) into BettterSoundSystem.exe via rc.exe
    let ico_path = manifest_dir.parent().unwrap().join("assets").join("app.ico");
    if ico_path.exists() {
        let out_dir = PathBuf::from(env::var("OUT_DIR").unwrap());
        let rc_file = out_dir.join("app_icon.rc");
        let res_file = out_dir.join("app_icon.res");
        let ico_escaped = ico_path.to_string_lossy().replace('\\', "\\\\");
        std::fs::write(&rc_file, format!("1 ICON \"{}\"\n", ico_escaped)).ok();

        let rc_candidates = [
            r"C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\rc.exe",
            r"C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\rc.exe",
            "rc.exe",
        ];
        for rc in rc_candidates {
            if let Ok(st) = Command::new(rc)
                .arg("/nologo")
                .arg("/fo")
                .arg(&res_file)
                .arg(&rc_file)
                .status()
            {
                if st.success() && res_file.exists() {
                    println!("cargo:rustc-link-arg={}", res_file.display());
                    break;
                }
            }
        }
    }
}
