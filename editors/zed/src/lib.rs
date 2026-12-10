use zed_extension_api::{
    self as zed,
    lsp::{Completion, CompletionKind, Symbol, SymbolKind},
    serde_json::{self, Value},
    settings::LspSettings,
    CodeLabel, CodeLabelSpan, LanguageServerId,
};

/// The name the user's `lsp` settings are found under
const SERVER_NAME: &str = "ghoti-lsp";

struct GhotiExtension;

impl GhotiExtension {
    fn settings(worktree: &zed::Worktree) -> LspSettings {
        LspSettings::for_worktree(SERVER_NAME, worktree).unwrap_or_default()
    }
}

/// `code` highlighted as the ghoti it is, showing `shown` of it and filtering by its first `filter` bytes
fn label(code: String, shown: std::ops::Range<usize>, filter: usize) -> CodeLabel {
    CodeLabel {
        spans: vec![CodeLabelSpan::code_range(shown)],
        filter_range: (0..filter).into(),
        code,
    }
}

impl zed::Extension for GhotiExtension {
    fn new() -> Self {
        GhotiExtension
    }

    fn language_server_command(
        &mut self,
        _language_server_id: &LanguageServerId,
        worktree: &zed::Worktree,
    ) -> zed::Result<zed::Command> {
        // `lsp.ghoti-lsp.binary` in the settings names the binary and its arguments
        let binary = Self::settings(worktree).binary;
        let configured = binary.as_ref().and_then(|binary| binary.path.clone());
        let path = match configured {
            Some(path) => path,
            None => worktree.which("ghoti").ok_or_else(|| {
                "ghoti was not found on PATH. Install ghoti and make sure it's available on your \
                 PATH, or set `lsp.ghoti-lsp.binary.path`, then reload the language server."
                    .to_string()
            })?,
        };
        let args = binary
            .as_ref()
            .and_then(|binary| binary.arguments.clone())
            .unwrap_or_else(|| vec!["lsp".to_string()]);
        let mut env = worktree.shell_env();
        if let Some(extra) = binary.and_then(|binary| binary.env) {
            env.extend(extra);
        }
        Ok(zed::Command {
            command: path,
            args,
            env,
        })
    }

    fn language_server_initialization_options(
        &mut self,
        _language_server_id: &LanguageServerId,
        worktree: &zed::Worktree,
    ) -> zed::Result<Option<Value>> {
        Ok(Self::settings(worktree).initialization_options)
    }

    fn language_server_workspace_configuration(
        &mut self,
        _language_server_id: &LanguageServerId,
        worktree: &zed::Worktree,
    ) -> zed::Result<Option<Value>> {
        // The server asks for the `ghoti` section
        let settings = Self::settings(worktree)
            .settings
            .unwrap_or_else(|| Value::Object(serde_json::Map::new()));
        Ok(Some(serde_json::json!({ "ghoti": settings })))
    }

    fn label_for_completion(
        &self,
        _language_server_id: &LanguageServerId,
        completion: Completion,
    ) -> Option<CodeLabel> {
        completion_label(completion)
    }

    fn label_for_symbol(
        &self,
        _language_server_id: &LanguageServerId,
        symbol: Symbol,
    ) -> Option<CodeLabel> {
        symbol_label(symbol)
    }
}

/// A completion as the ghoti it names: `name: type`, or a builtin's whole signature
fn completion_label(completion: Completion) -> Option<CodeLabel> {
    let name = completion.label;
    let detail = completion.detail.filter(|detail| !detail.is_empty())?;

    // A builtin's detail is its whole signature, `@as(comptime T: type, ...): T`
    if name.starts_with('@') {
        let shown = 0..detail.len();
        return Some(label(detail, shown, name.len()));
    }
    match completion.kind? {
        CompletionKind::Keyword | CompletionKind::Snippet | CompletionKind::Module => None,
        _ => {
            // `name: type`, or `name: type = value` for a constant
            let prefix = "const ";
            let written = format!("{name}: {detail}");
            let ending = if detail.contains(" = ") {
                ";"
            } else {
                " = undefined;"
            };
            let code = format!("{prefix}{written}{ending}");
            Some(label(
                code,
                prefix.len()..prefix.len() + written.len(),
                name.len(),
            ))
        }
    }
}

/// A symbol's name, written where the grammar highlights a name of its kind
fn symbol_label(symbol: Symbol) -> Option<CodeLabel> {
    let name = symbol.name;
    let (before, after) = match symbol.kind {
        SymbolKind::Function | SymbolKind::Method => ("const ", " = fn(): void {};"),
        SymbolKind::Struct | SymbolKind::Class => ("const ", " = struct {};"),
        SymbolKind::Enum => ("const ", " = enum {};"),
        SymbolKind::Interface => ("const ", " = interface {};"),
        SymbolKind::Field | SymbolKind::Property => ("const S = struct { ", ": i32 };"),
        SymbolKind::EnumMember => ("const E = enum { ", " };"),
        SymbolKind::Constant | SymbolKind::Variable => ("const ", " = undefined;"),
        _ => return None,
    };
    let code = format!("{before}{name}{after}");
    Some(label(
        code,
        before.len()..before.len() + name.len(),
        name.len(),
    ))
}

zed::register_extension!(GhotiExtension);

#[cfg(test)]
mod tests {
    use super::*;

    fn completion(label: &str, detail: Option<&str>, kind: CompletionKind) -> Completion {
        Completion {
            label: label.to_string(),
            label_details: None,
            detail: detail.map(str::to_string),
            kind: Some(kind),
            insert_text_format: None,
        }
    }

    /// The text a label shows, from its code ranges
    fn shown(label: &CodeLabel) -> String {
        label
            .spans
            .iter()
            .map(|span| match span {
                CodeLabelSpan::CodeRange(range) => {
                    label.code[range.start as usize..range.end as usize].to_string()
                }
                CodeLabelSpan::Literal(literal) => literal.text.clone(),
            })
            .collect()
    }

    #[test]
    fn a_constant_shows_its_type_and_value() {
        let label = completion_label(completion(
            "LIMIT",
            Some("i32 = 3"),
            CompletionKind::Constant,
        ))
        .unwrap();
        assert_eq!(label.code, "const LIMIT: i32 = 3;");
        assert_eq!(shown(&label), "LIMIT: i32 = 3");
        assert_eq!(label.filter_range.end, 5);
    }

    #[test]
    fn a_function_shows_its_type() {
        let label = completion_label(completion(
            "add",
            Some("fn(a: i32, b: i32): i32"),
            CompletionKind::Function,
        ))
        .unwrap();
        assert_eq!(
            label.code,
            "const add: fn(a: i32, b: i32): i32 = undefined;"
        );
        assert_eq!(shown(&label), "add: fn(a: i32, b: i32): i32");
    }

    #[test]
    fn a_builtin_shows_its_signature_and_a_keyword_is_left_alone() {
        let builtin = completion_label(completion(
            "@as",
            Some("@as(comptime T: type, expression: auto): T"),
            CompletionKind::Function,
        ))
        .unwrap();
        assert_eq!(
            shown(&builtin),
            "@as(comptime T: type, expression: auto): T"
        );
        assert_eq!(builtin.filter_range.end, 3);
        assert!(
            completion_label(completion("while", Some("x"), CompletionKind::Keyword)).is_none()
        );
        assert!(completion_label(completion("x", None, CompletionKind::Variable)).is_none());
    }

    #[test]
    fn a_symbol_shows_its_name_where_its_kind_is_highlighted() {
        let label = symbol_label(Symbol {
            kind: SymbolKind::Struct,
            name: "Box".to_string(),
        })
        .unwrap();
        assert_eq!(label.code, "const Box = struct {};");
        assert_eq!(shown(&label), "Box");
        assert!(symbol_label(Symbol {
            kind: SymbolKind::File,
            name: "f".to_string(),
        })
        .is_none());
    }
}
