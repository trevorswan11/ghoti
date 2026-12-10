; A test with a description runs by it
(
  (test_statement
    description: (string_literal) @run @ghoti_test_filter)
  (#set! tag ghoti-test)
)

; A test about a declaration and nothing more runs by that declaration's name
(
  (test_statement
    subject: (test_subject) @run @ghoti_test_filter
    !description)
  (#set! tag ghoti-test)
)

; The program's `main`
(
  (source_file
    (decl_statement
      name: (identifier) @run @_main
      (#eq? @_main "main")))
  (#set! tag ghoti-main)
)
