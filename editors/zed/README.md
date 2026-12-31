# ghoti-zed-extension

A [Zed](https://zed.dev) editor extension for the [ghoti](https://github.com/trevorswan11/ghoti) programming language: syntax highlighting (via tree-sitter) plus wiring for `ghoti lsp` (`ghoti` must be in path).

## Building

```sh
rustup target add wasm32-wasip2
cargo build --target wasm32-wasip2 --release
```

## Installing locally

In Zed: `zed: install dev extension` from the command palette, then select this directory (`ghoti-zed-extension/`).

## Running tests and `main`

`languages/ghoti/runnables.scm` puts a run button beside each `test` block that has a description or a subject, and beside a top-level `main`. The tasks in `languages/ghoti/tasks.json` run them: a test through `ghoti test <file> --filter <its description or subject>`, `main` through `ghoti run <file>`.

A test's description is passed to the shell with its quotes, so the shell removes them. If your Zed doesn't pick up the extension's tasks, put the same entries in `.zed/tasks.json`:

```json
[
  {
    "label": "ghoti test $ZED_STEM: $ZED_CUSTOM_ghoti_test_filter",
    "command": "ghoti test \"$ZED_FILE\" --filter $ZED_CUSTOM_ghoti_test_filter",
    "tags": ["ghoti-test"]
  },
  {
    "label": "ghoti run $ZED_STEM",
    "command": "ghoti",
    "args": ["run", "$ZED_FILE"],
    "tags": ["ghoti-main"]
  }
]
```

## Settings

The server is `ghoti-lsp` in Zed's `lsp` settings. Everything under `settings` reaches it as its `ghoti` configuration, read again whenever it changes:

```json
{
  "lsp": {
    "ghoti-lsp": {
      "binary": { "path": "C:/tools/ghoti.exe", "arguments": ["lsp", "--log-file", "C:/tmp/ghoti-lsp.log"] },
      "settings": {
        "target": "x86_64-linux-gnu",
        "mode": "release_safe",
        "modules": { "mylib": "libs/mylib.gh" },
        "warnings": { "all": "error", "unused-mut": "ignore" },
        "c": { "includeDirs": ["vendor/include"], "defines": ["NDEBUG"] },
        "features": ["fast"],
        "inlayHints": { "parameterNames": false, "implicitTypes": true, "defaultedTypes": true, "drops": true },
        "workspace": { "exclude": ["build"], "fileCap": 2000 },
        "format": { "maxWidth": 120 }
      }
    }
  }
}
```

- `binary.path` and `binary.arguments` replace `ghoti` from `PATH` and its `lsp` argument; `binary.env` adds environment variables.
- `initialization_options` takes the same keys as `settings`, read once when the server starts.
- `c` says how the headers `import c` names are read: `includeDirs`, `systemIncludeDirs`, `defines`, `undefines`, `std` and `noSystemIncludes`, as the build commands' `-I`, `--isystem`, `-D`, `-U`, `--std` and `--no-system-includes`.
- A `ghoti.gh` at or above the first workspace folder is loaded as a build loads it: its dependencies resolve by the names it gives them, and its artifacts' include folders and macros are added to `c`. `features` turns features of that package on and `defaultFeatures: false` turns its defaults off, as `--feature` and `--no-default-features` do. The manifest is read again when it changes on disk.
- The other keys are `cpu`, `stdPath`, `comptimeStepLimit`, `comptimeHeapLimit` (bytes of compile-time allocations not yet freed, 256 MiB by default, `0` for no limit) `cRuntime` (the C runtime `@cfg (link_libc)` assumes: `detect`, `none`, `libc` or `mingw`; left out, the workspace `ghoti.gh`'s `link.c_runtime`), `comptimeSeed` (the seed `@comptimeSeed()` gives; left out, the workspace `ghoti.gh`'s `comptime_seed` or the default) and `analysisTimeoutSeconds`. Relative paths are read from the first workspace folder.

Completion items and symbols are highlighted as ghoti: a constant shows `LIMIT: i32 = 3`, a function its type, and a builtin its signature.
