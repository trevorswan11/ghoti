; A function literal, its body's statements inside
(function_expression
  body: (block
    "{"
    (_)* @function.inside
    "}")) @function.around

; A struct, union, enum, interface or impl, its members inside
(struct_expression) @class.around
(opaque_expression) @class.around
(union_expression) @class.around
(enum_expression) @class.around
(interface_expression) @class.around
(impl_statement
  body: (impl_body
    "{"
    (_)* @class.inside
    "}")) @class.around

; A test block reads as a function
(test_statement
  body: (block
    "{"
    (_)* @function.inside
    "}")) @function.around

(comment) @comment.around
(doc_comment)+ @comment.around
