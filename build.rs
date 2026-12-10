use std::env;
use std::path::PathBuf;
use std::process::Command;

fn main() {
    for file in [
        "native/completion.c",
        "native/editor_internal.h",
        "native/hooks.c",
        "native/display.c",
        "native/picker.c",
        "native/complete.c",
        "native/suggest.c",
        "native/history.c",
        "native/abbr.c",
        "native/shell_parse.c",
        "native/shell_parse.h",
        "native/menu.c",
        "native/menu.h",
        "native/effects.c",
        "native/effects.h",
        "native/layout.c",
        "native/worker.c",
        "native/worker.h",
        "native/prompt_worker.c",
        "native/prompt_worker.h",
        "native/layout.h",
        "native/highlight.c",
        "native/highlight.h",
        "native/syntax-probe/tree-source.json",
    ] {
        println!("cargo:rerun-if-changed={file}");
    }
    for name in [
        "CC",
        "BINIT_BASH_INCLUDE",
        "BINIT_READLINE_INCLUDE",
        "BINIT_BASH_52_INCLUDE",
        "BINIT_READLINE_82_INCLUDE",
        "BINIT_SYNTAX_SOURCE",
        "BINIT_SYNTAX_RUNTIME",
        "BINIT_NO_HIGHLIGHT",
    ] {
        println!("cargo:rerun-if-env-changed={name}");
    }
    println!("cargo:rustc-check-cfg=cfg(binit_dual_native)");
    if env::var_os("CARGO_FEATURE_COMPLETION_MENU").is_none() {
        return;
    }
    assert_eq!(env::var("CARGO_CFG_TARGET_OS").as_deref(), Ok("linux"));
    let headers = env::var_os("BINIT_BASH_INCLUDE")
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("/usr/include/bash"));
    let readline = env::var_os("BINIT_READLINE_INCLUDE")
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("/usr/include"));
    let bash_52 = env::var_os("BINIT_BASH_52_INCLUDE").map(PathBuf::from);
    let readline_82 = env::var_os("BINIT_READLINE_82_INCLUDE").map(PathBuf::from);
    let companion = match (bash_52, readline_82) {
        (Some(bash), Some(readline)) => Some((bash, readline)),
        (None, None) => None,
        _ => panic!("set BINIT_BASH_52_INCLUDE and BINIT_READLINE_82_INCLUDE together"),
    };
    let out = PathBuf::from(env::var_os("OUT_DIR").unwrap());
    let mut primary = module_command(&headers, &readline);
    let mut secondary = companion.as_ref().map(|(bash, readline)| {
        primary.arg("-DBINIT_EXPECTED_BASH=53");
        let mut command = module_command(bash, readline);
        command.arg("-DBINIT_EXPECTED_BASH=52");
        command
    });
    if let Some((source_args, archives)) = syntax_inputs(&out) {
        for command in std::iter::once(&mut primary).chain(secondary.iter_mut()) {
            command.args(&source_args).args(&archives);
        }
    }
    build_module(&mut primary, out.join("completion.so"));
    if let Some(mut command) = secondary {
        build_module(&mut command, out.join("completion-5.2.so"));
        println!("cargo:rustc-cfg=binit_dual_native");
    }
}

fn module_command(headers: &std::path::Path, readline: &std::path::Path) -> Command {
    assert!(
        headers.join("config.h").is_file(),
        "Bash development headers are required for the completion menu. Set BINIT_BASH_INCLUDE or build with --no-default-features."
    );
    for file in ["config.h", "version.h"] {
        println!("cargo:rerun-if-changed={}", headers.join(file).display());
    }
    println!(
        "cargo:rerun-if-changed={}",
        readline.join("readline/readline.h").display()
    );
    let mut command = Command::new(env::var_os("CC").unwrap_or_else(|| "cc".into()));
    command
        .args([
            "-std=c17",
            "-O2",
            "-g",
            "-Wall",
            "-Wextra",
            "-Wpedantic",
            "-Wconversion",
            "-Wshadow",
            "-Werror",
            "-fPIC",
            "-fvisibility=hidden",
            "-fstack-protector-strong",
            "-D_FORTIFY_SOURCE=3",
            "-shared",
            "-Wl,-z,relro,-z,now,-z,noexecstack",
        ])
        // Bash's own headers keep pre-C23 declarations; as system headers their warnings do not fail -Werror.
        .arg("-isystem")
        .arg(headers)
        .arg("-isystem")
        .arg(readline)
        .arg("-isystem")
        .arg(headers.join("include"))
        .arg("-isystem")
        .arg(headers.join("builtins"))
        .args([
            "native/completion.c",
            "native/hooks.c",
            "native/display.c",
            "native/picker.c",
            "native/complete.c",
            "native/suggest.c",
            "native/history.c",
            "native/abbr.c",
            "native/shell_parse.c",
            "native/menu.c",
            "native/effects.c",
            "native/layout.c",
            "native/worker.c",
            "native/prompt_worker.c",
        ]);
    command
}

/// Checks the prepared grammar and tree-sitter runtime against the pins in the grammar manifest
/// before either is compiled into the module.
fn verify_syntax(source: &std::path::Path, runtime: &std::path::Path) {
    use sha2::{Digest, Sha256};
    const LIMIT: u64 = 16 * 1024 * 1024;
    let read_json = |path: &std::path::Path| -> serde_json::Value {
        let text = std::fs::read_to_string(path)
            .unwrap_or_else(|error| panic!("cannot read {}: {error}", path.display()));
        serde_json::from_str(&text)
            .unwrap_or_else(|error| panic!("cannot parse {}: {error}", path.display()))
    };
    let digest = |path: &std::path::Path| -> String {
        let metadata = std::fs::symlink_metadata(path)
            .unwrap_or_else(|_| panic!("missing pinned syntax file: {}", path.display()));
        assert!(
            metadata.is_file() && metadata.len() <= LIMIT,
            "pinned syntax file is not a regular file within its size limit: {}",
            path.display()
        );
        let bytes = std::fs::read(path).expect("read pinned syntax file");
        Sha256::digest(&bytes)
            .iter()
            .map(|byte| format!("{byte:02x}"))
            .collect()
    };
    let manifest = read_json(std::path::Path::new("native/syntax-probe/tree-source.json"));
    let mut files = std::collections::BTreeMap::new();
    for section in ["files", "upstream", "prepared"] {
        for (name, hash) in manifest[section]
            .as_object()
            .expect("grammar manifest section")
        {
            files.insert(
                name.clone(),
                hash.as_str().expect("grammar hash").to_owned(),
            );
        }
    }
    for (name, expected) in &files {
        assert_eq!(
            &digest(&source.join(name)),
            expected,
            "grammar checksum mismatch: {name}"
        );
    }
    let receipt = read_json(&runtime.join("runtime.json"));
    assert_eq!(
        receipt["archive_sha256"], manifest["runtime"]["archive_sha256"],
        "runtime archive receipt mismatch"
    );
    for (key, file) in [
        ("archive_sha256", "source.tar.gz"),
        ("library_sha256", "lib/libtree-sitter.a"),
        ("header_sha256", "source/lib/include/tree_sitter/api.h"),
    ] {
        assert_eq!(
            receipt[key].as_str(),
            Some(digest(&runtime.join(file)).as_str()),
            "runtime verification failed: {key}"
        );
    }
}

fn syntax_inputs(out: &std::path::Path) -> Option<(Vec<String>, Vec<PathBuf>)> {
    if env::var_os("BINIT_NO_HIGHLIGHT").is_some_and(|v| v == "1") {
        return None;
    }
    let (source, runtime) = match env::var_os("BINIT_SYNTAX_SOURCE") {
        Some(source) => {
            let runtime = PathBuf::from(
                env::var_os("BINIT_SYNTAX_RUNTIME")
                    .expect("set BINIT_SYNTAX_RUNTIME to the prepared pinned runtime"),
            );
            (PathBuf::from(source), runtime)
        }
        None => {
            let default_source = PathBuf::from(".cache/syntax-prepared-v4");
            let default_runtime = PathBuf::from(".cache/syntax-runtime-v4");
            if default_source.join("src/parser.c").is_file()
                && default_runtime.join("runtime.json").is_file()
            {
                (default_source, default_runtime)
            } else {
                return None;
            }
        }
    };
    verify_syntax(&source, &runtime);
    for file in [
        "src/parser.c",
        "src/scanner.c",
        "src/tree_sitter/parser.h",
        "src/tree_sitter/array.h",
        "src/tree_sitter/alloc.h",
        "LICENSE",
    ] {
        println!("cargo:rerun-if-changed={}", source.join(file).display());
    }
    let sources = vec![
        "-DBINIT_HIGHLIGHT=1".into(),
        "native/highlight.c".into(),
        format!("-I{}", runtime.join("source/lib/include").display()),
    ];
    for file in [
        "source.tar.gz",
        "runtime.json",
        "source/lib/include/tree_sitter/api.h",
        "lib/libtree-sitter.a",
    ] {
        println!("cargo:rerun-if-changed={}", runtime.join(file).display());
    }
    let mut archives = Vec::new();
    for unit in ["parser", "scanner"] {
        let object = out.join(format!("syntax-{unit}.o"));
        let status = Command::new(env::var_os("CC").unwrap_or_else(|| "cc".into()))
            .args(["-std=c11", "-O2", "-fPIC", "-w", "-c"])
            .arg(format!("-I{}", source.join("src").display()))
            .arg(source.join(format!("src/{unit}.c")))
            .arg("-o")
            .arg(&object)
            .status()
            .expect("could not compile pinned syntax grammar");
        assert!(
            status.success(),
            "could not compile pinned syntax grammar: {unit}"
        );
        archives.push(object);
    }
    archives.push(runtime.join("lib/libtree-sitter.a"));
    Some((sources, archives))
}

fn build_module(command: &mut Command, output: PathBuf) {
    let result = command
        .args(["-ldl", "-o"])
        .arg(&output)
        .output()
        .expect("could not run the C compiler; set CC or install a compiler");
    assert!(
        result.status.success(),
        "native completion build failed ({}):\n{}",
        output.display(),
        String::from_utf8_lossy(&result.stderr)
    );
}
