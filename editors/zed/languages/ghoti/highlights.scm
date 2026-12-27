; Comments
(comment) @comment
(doc_comment) @comment.documentation
(module_doc_comment) @comment.documentation

; Literals
(string_literal) @string
(escape_sequence) @string.escape
(multiline_string_literal) @string
(char_literal) @string
(integer_literal) @number
(float_literal) @number
(boolean_literal) @boolean
(undefined_literal) @constant.builtin
(unreachable_literal) @constant.builtin
(nullptr_literal) @constant.builtin
(underscore) @variable.special

; Types
(primitive_type) @type.builtin
(identifier) @type
  (#match? @type "^[A-Z]")

; Functions
(call_expression function: (identifier) @function)
(builtin_identifier) @function.builtin

; `@[name(args)]` attribute lists
(attribute name: (identifier) @attribute)
(decl_statement name: (identifier) @function
  value: (function_expression))
(function_expression) @function
(interface_method name: (identifier) @function)
(self_parameter) @variable.builtin

; Struct/union/enum field & member names
(field_declaration name: (identifier) @property)
(field_initializer name: (identifier) @property)
(enumerator name: (identifier) @property)
(dot_expression member: (identifier) @property)
(dot_expression member: (element_index) @number)
(implicit_access_expression member: (identifier) @property)

; Interface associated items and dyn associated-type bindings
(associated_type name: (identifier) @property)
(associated_const name: (identifier) @property)
(dyn_assoc_binding name: (identifier) @property)
(dyn_assoc_binding type: (identifier) @type)

; Declarations
; A `const` whose value is spelled as a type is a type alias
(decl_statement
  name: (identifier) @type
  value: [
    (pointer_type)
    (reference_type)
    (array_type)
    (dyn_type)
    (function_type)
    (struct_expression)
    (opaque_expression)
    (union_expression)
    (enum_expression)
    (interface_expression)
  ])
(decl_statement name: (identifier) @variable)
(parameter name: (identifier) @variable.parameter)
(impl_parameter name: (identifier) @variable.parameter)
(import_statement alias: (identifier) @type)
(import_statement language: (identifier) @keyword)
(capture (identifier) @variable.parameter)
(field_shorthand_pattern name: (identifier) @variable.parameter)
(closure_capture name: (identifier) @variable)
(closure_capture mode: _ @keyword)

; Types used in position
(decl_statement type: (identifier) @type)
(parameter type: (identifier) @type)
(field_declaration type: (identifier) @type)
(tuple_type element: (identifier) @type)
(function_expression return_type: (identifier) @type)
(function_type return_type: (identifier) @type)
(interface_method return_type: (identifier) @type)
(impl_statement type: (identifier) @type)
(impl_statement target: (identifier) @type)
(negated_bound interface: (identifier) @type)
(impl_parameter type: (identifier) @type)
(dyn_type interface: (identifier) @type)
(dyn_type interface: (dot_expression member: (identifier) @type))
(bound_type interface: (identifier) @type)
(bound_type interface: (dot_expression member: (identifier) @type))
(interface_requirements (identifier) @type)
(where_item subject: (identifier) @type)
(where_item interface: (identifier) @type)
(where_item interface: (dot_expression member: (identifier) @type))
(interface_requirements (dot_expression member: (identifier) @type))
(dyn_function_type name: (identifier) @type.builtin)
(dyn_function_type return_type: (identifier) @type)
(impl_function_type name: (identifier) @type.builtin)
(impl_function_type return_type: (identifier) @type)
(pointer_type inner: (identifier) @type)
(reference_type inner: (identifier) @type)
(array_type inner: (identifier) @type)
(modified_type inner: (identifier) @type)
(calling_convention) @constant.builtin

; Regions
(region) @lifetime
(region_arguments) @lifetime
(region_type name: (identifier) @type)
(region_type name: (dot_expression member: (identifier) @type))

; Labels
(labeled_statement label: (identifier) @label)
(labeled_expression label: (identifier) @label)
(comptime_expression label: (identifier) @label)
(break_statement label: (identifier) @label)
(continue_statement label: (identifier) @label)

; `union(enum)` spells its inferred tag with the keyword
(inferred_tag) @keyword

; Keywords
[
  "fn"
  "let"
  "const"
  "comptime"
  "struct"
  "enum"
  "union"
  "if"
  "else"
  "do"
  "match"
  "return"
  "defer"
  "errdefer"
  "yield"
  "await"
  "loop"
  "for"
  "while"
  "unroll"
  "continue"
  "break"
  "import"
  "as"
  "pub"
  "extern"
  "export"
  "volatile"
  "mut"
  "packed"
  "test"
  "weak"
  "threadlocal"
  "interface"
  "impl"
  "dyn"
  "where"
  "callconv"
  "asm"
] @keyword

; `async fn` and `gen fn`
(function_kind) @keyword

; `move x`, and a `|move x|` capture
(move_keyword) @keyword

; `mod` and `package` in `pub(mod)`
(access_level) @keyword

; Boolean/logical operators spelled as words
["and" "or" "with"] @keyword

; `asm { ... }` clause keys and options
[
  "template"
  "outputs"
  "inputs"
  "clobbers"
  "options"
] @keyword

["noreturn" "intel" "att" "align_stack"] @keyword

; Operators
[
  "="
  "+"
  "+="
  "+%"
  "+%="
  "+|"
  "+|="
  "-"
  "-="
  "-%"
  "-%="
  "-|"
  "-|="
  "*"
  "*="
  "*%"
  "*%="
  "*|"
  "*|="
  "/"
  "/="
  "%"
  "%="
  "!"
  "&"
  "&="
  "|"
  "|="
  "<<"
  "<<="
  "<<%"
  "<<%="
  "<<|"
  "<<|="
  ">>"
  ">>="
  "~"
  "~="
  "^"
  "^="
  "<"
  "<="
  ">"
  ">="
  "=="
  "!="
  "."
  ".."
  "..="
  "=>"
  "..."
] @operator

; Punctuation
["(" ")" "[" "@[" "]" "{" "}"] @punctuation.bracket
["," ";" ":"] @punctuation.delimiter
