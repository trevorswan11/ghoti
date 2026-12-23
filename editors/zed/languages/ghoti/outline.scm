; Declarations, with what they're written as in front of their name
(decl_statement
  kind: _ @context
  name: (identifier) @name) @item

(test_statement
  "test" @context
  subject: (test_subject)? @name
  description: (string_literal)? @name) @item

(impl_statement
  "impl" @context
  "!"? @context
  type: (_) @name
  "for"? @context
  target: (_)? @name) @item

(field_declaration
  name: (identifier) @name) @item

(enumerator
  name: (identifier) @name) @item

(interface_method
  name: (identifier) @name) @item
