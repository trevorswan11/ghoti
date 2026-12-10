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
